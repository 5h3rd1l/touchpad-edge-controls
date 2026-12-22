/* Fast edgepad actions: native persistent audio/logind connections, no shell
 * commands in the adjustment path. OSD runs independently and keeps only the
 * newest value, so rendering cannot queue or delay volume/brightness changes.
 * Build: cc -O2 -Wall -Wextra -Werror edgepad-control.c -o edgepad-control
 *        $(pkg-config --cflags --libs libpulse libsystemd) -lm
 */
#define _GNU_SOURCE
#include <pulse/pulseaudio.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <signal.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <math.h>

extern char **environ;
static volatile sig_atomic_t stopping;
static pa_mainloop *audio_loop;
static pa_context *audio;
static char audio_sink[512];
static bool route_dirty = true;
static sd_bus *system_bus;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool pending, stop;
    char kind;
    double percent;
} osd = { .lock = PTHREAD_MUTEX_INITIALIZER,
          .changed = PTHREAD_COND_INITIALIZER };

typedef struct { uint32_t magic; int32_t delta; char kind; } Packet;
#define MAGIC 0x45444745u
#define FINE_MAGIC 0x45444732u

static double adjustment(const Packet *packet) {
    return packet->delta / (packet->magic == FINE_MAGIC ? 1000.0 : 1.0);
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1000000.0;
}
static void stop_signal(int signum) { (void)signum; stopping = 1; }

static int socket_address(struct sockaddr_un *addr) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime) return -1;
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    int n = snprintf(addr->sun_path, sizeof(addr->sun_path),
                     "%s/edgepad-control.sock", runtime);
    return n > 0 && n < (int)sizeof(addr->sun_path) ? 0 : -1;
}

static void osd_update(char kind, double percent) {
    pthread_mutex_lock(&osd.lock);
    osd.kind = kind;
    osd.percent = percent;
    osd.pending = true;
    pthread_cond_signal(&osd.changed);
    pthread_mutex_unlock(&osd.lock);
}

static void *osd_worker(void *unused) {
    (void)unused;
    int connection = -1;
    double last_sent = 0;
    for (;;) {
        pthread_mutex_lock(&osd.lock);
        while (!osd.pending && !osd.stop)
            pthread_cond_wait(&osd.changed, &osd.lock);
        bool stop = osd.stop;
        pthread_mutex_unlock(&osd.lock);
        if (stop) break;
        /* At most one latest-value update per display frame. */
        double remaining = 16.0 - (now_ms() - last_sent);
        if (remaining > 0) {
            struct timespec delay = { .tv_nsec = (long)(remaining * 1000000) };
            nanosleep(&delay, NULL);
        }
        pthread_mutex_lock(&osd.lock);
        char kind = osd.kind;
        double percent = osd.percent;
        osd.pending = false;
        stop = osd.stop;
        pthread_mutex_unlock(&osd.lock);
        if (stop) break;
        char payload[256];
        const char *icon = kind == 'b' ? "brightness" :
                           percent ? "volume-high" : "volume-muted";
        int length = snprintf(payload, sizeof(payload),
                 "{\"icon\":\"%s\",\"value\":\"%.4f\","
                 "\"progressText\":\"%.0f%%\",\"max\":\"100\",\"direct\":true}\n",
                 icon, percent, percent);
        for (int attempt = 0; attempt < 2; attempt++) {
          if (connection < 0) {
            struct sockaddr_un addr;
            const char *runtime = getenv("XDG_RUNTIME_DIR");
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            int n = snprintf(addr.sun_path, sizeof(addr.sun_path),
                             "%s/edgepad-osd.sock", runtime ? runtime : "");
            if (n <= 0 || n >= (int)sizeof(addr.sun_path)) break;
            connection = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (connection >= 0 && connect(connection, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
                close(connection);
                connection = -1;
            }
          }
          if (connection < 0) break;
          if (send(connection, payload, (size_t)length,
                   MSG_NOSIGNAL | MSG_DONTWAIT) == length) break;
          close(connection);
          connection = -1;
        }
        last_sent = now_ms();
    }
    if (connection >= 0) close(connection);
    return NULL;
}

static void audio_pump(void) {
    if (pa_mainloop_prepare(audio_loop, 5) >= 0 &&
        pa_mainloop_poll(audio_loop) >= 0)
        pa_mainloop_dispatch(audio_loop);
}
static bool audio_wait(pa_operation *op) {
    if (!op) return false;
    double deadline = now_ms() + 250;
    while (pa_operation_get_state(op) == PA_OPERATION_RUNNING &&
           pa_context_get_state(audio) == PA_CONTEXT_READY &&
           now_ms() < deadline && !stopping)
        audio_pump();
    bool ok = pa_operation_get_state(op) == PA_OPERATION_DONE;
    if (!ok) pa_operation_cancel(op);
    pa_operation_unref(op);
    return ok;
}
static void audio_event(pa_context *ctx, pa_subscription_event_type_t event,
                        uint32_t index, void *data) {
    (void)ctx; (void)index; (void)data;
    if ((event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER)
        route_dirty = true;
}
static void audio_close(void) {
    if (audio) { pa_context_disconnect(audio); pa_context_unref(audio); audio = NULL; }
    if (audio_loop) { pa_mainloop_free(audio_loop); audio_loop = NULL; }
}
static bool audio_open(void) {
    if (audio && pa_context_get_state(audio) == PA_CONTEXT_READY) return true;
    audio_close();
    audio_loop = pa_mainloop_new();
    if (!audio_loop) return false;
    audio = pa_context_new(pa_mainloop_get_api(audio_loop), "Touchpad edge controls");
    if (!audio || pa_context_connect(audio, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0)
        return false;
    double deadline = now_ms() + 500;
    while (pa_context_get_state(audio) != PA_CONTEXT_READY) {
        if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(audio)) ||
            now_ms() >= deadline || stopping) return false;
        audio_pump();
    }
    pa_context_set_subscribe_callback(audio, audio_event, NULL);
    if (!audio_wait(pa_context_subscribe(audio, PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL)))
        return false;
    route_dirty = true;
    return true;
}
static bool resolve_audio_route(void) {
    if (!route_dirty && audio_sink[0]) return true;
    /* Preserve Omarchy's physical-output routing through speaker DSP or
     * EasyEffects. Resolve at startup and on output changes, not every step. */
    FILE *p = popen("/usr/bin/timeout 1s /usr/bin/omarchy-audio-output-sink", "r");
    char name[sizeof(audio_sink)] = "";
    if (!p) return false;
    bool read_ok = fgets(name, sizeof(name), p) != NULL;
    int status = pclose(p);
    name[strcspn(name, "\r\n")] = 0;
    if (!read_ok || status != 0 || !name[0]) return false;
    snprintf(audio_sink, sizeof(audio_sink), "%s", name);
    route_dirty = false;
    return true;
}
typedef struct { pa_cvolume volume; bool found, muted; } SinkState;
static void sink_info(pa_context *ctx, const pa_sink_info *info, int eol, void *data) {
    (void)ctx;
    SinkState *s = data;
    if (eol == 0 && info) {
        s->volume = info->volume;
        s->found = true;
        s->muted = info->mute;
    }
}
static void audio_success(pa_context *ctx, int success, void *data) {
    (void)ctx;
    *(bool *)data = success != 0;
}
static bool volume_change(const Packet *packets, size_t count, double *percent) {
    if (!audio_open()) return false;
    /* Dispatch output-switch notifications already received by the connection. */
    pa_mainloop_iterate(audio_loop, 0, NULL);
    if (!resolve_audio_route()) return false;
    SinkState s = {0};
    if (!audio_wait(pa_context_get_sink_info_by_name(audio, audio_sink, sink_info, &s)) || !s.found) {
        route_dirty = true;
        return false;
    }
    double target = pa_cvolume_max(&s.volume);
    /* Apply every step's clamp in order. Summing deltas would mishandle a
     * reversal at a limit: down/up at zero must increase the volume. */
    for (size_t i = 0; i < count; i++) {
        target += adjustment(&packets[i]) * PA_VOLUME_NORM / 100.0;
        if (target < 0) target = 0;
        if (target > PA_VOLUME_NORM) target = PA_VOLUME_NORM;
    }
    pa_cvolume_scale(&s.volume, (pa_volume_t)lround(target));
    bool ok = false;
    if (!audio_wait(pa_context_set_sink_volume_by_name(audio, audio_sink,
                    &s.volume, audio_success, &ok)) || !ok) return false;
    if (s.muted) {
        ok = false;
        if (!audio_wait(pa_context_set_sink_mute_by_name(audio, audio_sink,
                        0, audio_success, &ok)) || !ok) return false;
    }
    *percent = target * 100.0 / PA_VOLUME_NORM;
    return true;
}
static int backlight_read(const char *attribute) {
    char path[160];
    snprintf(path, sizeof(path), "/sys/class/backlight/intel_backlight/%s", attribute);
    FILE *f = fopen(path, "r");
    int value = -1;
    if (f) { if (fscanf(f, "%d", &value) != 1) value = -1; fclose(f); }
    return value;
}
static bool brightness_change(const Packet *packets, size_t count, double *percent) {
    int max = backlight_read("max_brightness");
    int current = backlight_read("brightness");
    if (max <= 0 || current < 0) return false;
    int target = current;
    int minimum = (max + 99) / 100;
    for (size_t i = 0; i < count; i++) {
        target += (int)lround(adjustment(&packets[i]) * max / 100.0);
        if (target < minimum) target = minimum;
        if (target > max) target = max;
    }
    int rc = -ENOTCONN;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!system_bus && sd_bus_open_system(&system_bus) < 0) continue;
        sd_bus_set_method_call_timeout(system_bus, 250000);
        sd_bus_error error = SD_BUS_ERROR_NULL;
        rc = sd_bus_call_method(system_bus, "org.freedesktop.login1",
            "/org/freedesktop/login1/session/auto", "org.freedesktop.login1.Session",
            "SetBrightness", &error, NULL, "ssu", "backlight", "intel_backlight",
            (uint32_t)target);
        if (rc < 0 && attempt == 1)
            fprintf(stderr, "brightness: %s\n", error.message ? error.message : strerror(-rc));
        sd_bus_error_free(&error);
        if (rc >= 0) break;
        /* Setting an absolute target makes reconnect-and-retry idempotent. */
        system_bus = sd_bus_unref(system_bus);
    }
    *percent = target * 100.0 / max;
    return rc >= 0;
}

static int serve(void) {
    struct sockaddr_un addr;
    if (socket_address(&addr) < 0) return 1;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return 1;
    umask(0077);
    unlink(addr.sun_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    struct sigaction sa = { .sa_handler = stop_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    pthread_t worker;
    if (pthread_create(&worker, NULL, osd_worker, NULL) != 0) return 1;
    if (audio_open()) resolve_audio_route();
    sd_bus_open_system(&system_bus);
    fprintf(stderr, "Ready: persistent audio/logind; asynchronous latest-value OSD\n");
    sd_notify(0, "READY=1");
    unsigned handled = 0, batches = 0;
    double total = 0, slowest = 0;
    while (!stopping) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (poll(&pfd, 1, 500) <= 0) continue;
        Packet packets[256];
        size_t count = 0;
        while (count < 256) {
            Packet p = {0};
            ssize_t n = recv(fd, &p, sizeof(p), MSG_DONTWAIT);
            if (n < 0) break;
            int bound = p.magic == FINE_MAGIC ? 100000 : 100;
            if (n != sizeof(p) || (p.magic != MAGIC && p.magic != FINE_MAGIC) ||
                (p.kind != 'v' && p.kind != 'b') || p.delta < -bound || p.delta > bound) continue;
            packets[count++] = p;
        }
        for (size_t first = 0; first < count;) {
            size_t end = first + 1;
            char kind = packets[first].kind;
            while (end < count && packets[end].kind == kind) end++;
            double start = now_ms();
            double percent = 0;
            bool ok = kind == 'v' ? volume_change(packets + first, end - first, &percent) :
                                    brightness_change(packets + first, end - first, &percent);
            double elapsed = now_ms() - start;
            if (ok) osd_update(kind, percent);
            else fprintf(stderr, "Action batch failed: %c (%zu steps)\n", kind, end - first);
            handled += end - first;
            batches++;
            total += elapsed;
            if (elapsed > slowest) slowest = elapsed;
            if (elapsed > 25) fprintf(stderr, "Slow batch %c: %.2f ms\n", kind, elapsed);
            first = end;
        }
    }
    fprintf(stderr, "Actions=%u batches=%u mean_batch=%.3f ms max_batch=%.3f ms\n",
            handled, batches, batches ? total / batches : 0, slowest);
    pthread_mutex_lock(&osd.lock);
    osd.stop = true;
    pthread_cond_signal(&osd.changed);
    pthread_mutex_unlock(&osd.lock);
    pthread_join(worker, NULL);
    audio_close();
    sd_bus_unref(system_bus);
    close(fd);
    unlink(addr.sun_path);
    return 0;
}
int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "serve") == 0) return serve();
    if (argc != 3 || (strcmp(argv[1], "volume") && strcmp(argv[1], "brightness"))) {
        fprintf(stderr, "Usage: edgepad-control serve | {volume|brightness} <delta-percent>\n");
        return 2;
    }
    char *end;
    long delta = strtol(argv[2], &end, 10);
    if (!*argv[2] || *end || delta < -100 || delta > 100) return 2;
    struct sockaddr_un addr;
    if (socket_address(&addr) < 0) return 1;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return 1;
    Packet p = { .magic = MAGIC, .delta = (int32_t)delta,
                 .kind = argv[1][0] == 'v' ? 'v' : 'b' };
    ssize_t n = sendto(fd, &p, sizeof(p), MSG_DONTWAIT,
                       (struct sockaddr *)&addr, sizeof(addr));
    if (n != sizeof(p)) perror("edgepad-control");
    close(fd);
    return n == sizeof(p) ? 0 : 1;
}
