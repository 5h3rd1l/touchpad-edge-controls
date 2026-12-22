-- Only a constant marker is written. Key codes and typed text are not stored.
local runtime = os.getenv("XDG_RUNTIME_DIR")
if runtime then
  local marker = runtime .. "/edgepad-typing"
  hl.on("input.keyboard.key", function(_, _, state)
    if state == 1 or state == 2 then
      local f = io.open(marker, "w")
      if f then f:write("1"); f:close() end
    end
  end)
  -- Closing a window ends typing in that window. Do not let Super+W's
  -- typing pause discard the first double tap in the newly focused window.
  hl.on("window.close", function()
    os.remove(marker)
  end)
  -- Replace the stock Close window binding with the same action plus an
  -- immediate guard reset, before the application/closing animation finishes.
  --
  -- When the spaceview overview (three-finger-up) is open, hand SUPER+W to
  -- it first: it closes every window on the hovered/selected workspace and
  -- reports "handled". Hyprland keybinds are consumed by the compositor
  -- before any client sees the keypress, even one with exclusive keyboard
  -- focus, so this is the only place that can route SUPER+W differently
  -- while the overview is open; anything else ("skip", overview not
  -- loaded/open) falls back to the normal single-window close below.
  hl.unbind("SUPER + W")
  o.bind("SUPER + W", "Close window", function()
    os.remove(marker)
    local pipe = io.popen("omarchy-shell shell call ecylmz.spaceview closeSelectedWorkspaceOrSkip ''")
    local result = pipe and pipe:read("*a") or ""
    if pipe then pipe:close() end
    if result:find("handled", 1, true) then return end
    hl.dispatch(hl.dsp.window.close())
  end)
end
