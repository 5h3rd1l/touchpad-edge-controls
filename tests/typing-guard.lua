-- Run: lua typing-guard.lua <temporary runtime dir> <edge-controls.lua>
local getenv = os.getenv
os.getenv = function(key)
  if key == "XDG_RUNTIME_DIR" then return arg[1] end
  return getenv(key)
end
local callbacks, shortcut, unbound, closed = {}, nil, false, false
hl = {
  on = function(name, fn) callbacks[name] = fn end,
  unbind = function(key) assert(key == "SUPER + W"); unbound = true end,
  dsp = { window = { close = function() return "close-focused" end } },
  dispatch = function(action) assert(action == "close-focused"); closed = true end,
}
o = { bind = function(key, title, fn)
  assert(unbound and key == "SUPER + W" and title == "Close window")
  shortcut = fn
end }
dofile(arg[2])
local marker = arg[1] .. "/edgepad-typing"
local function marked()
  local file = io.open(marker)
  if not file then return false end
  assert(file:read("*a") == "1")
  file:close()
  return true
end
local key = callbacks["input.keyboard.key"]
key(25, 0, 1); assert(marked())
shortcut(); assert(closed and not marked(), "close shortcut must clear synchronously")
key(25, 0, 0); assert(not marked(), "releasing shortcut must not restart guard")
key(38, 0, 1); assert(marked(), "normal typing must remain protected")
key(38, 0, 2); assert(marked(), "repeated typing must remain protected")
callbacks["window.close"](); assert(not marked(), "other close paths must also clear")
key(38, 0, 1); assert(marked(), "typing after closing must still be protected")
os.remove(marker)
print("Typing guard regression tests passed")
