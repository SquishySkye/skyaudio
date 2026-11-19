--!nonstrict
-- Leistensymbol: Akzentfarbe, solange an das Gerät gesendet wird. Klick öffnet das Panel, Mausrad regelt die
-- Lautstärke des Empfängers.

local PANEL_ID = "skye/skyaudio:panel"
local script = noctalia.pluginDir() .. "/skyaudiod.py"
local snapshot = noctalia.state.get("skyaudio_snapshot") or {}

local function render()
  local device = snapshot.device or {}
  local sending = snapshot.enabled == true and snapshot.reachable == true
  local glyph = snapshot.enabled == true and "device-speaker" or "device-speaker-off"  -- wie das App-Symbol: Lautsprecher
  if sending and device.muted == true then glyph = "volume-3" end
  barWidget.render(ui.row({ gap = 4, align = "center", paddingH = 4, paddingV = 2 }, {
    ui.glyph({ name = glyph, size = 16, color = sending and "primary" or "on_surface" }),
  }))

  local lines = { device.name or "SkyAudio" }
  if snapshot.enabled ~= true then
    table.insert(lines, "Senden ist aus")
  elseif snapshot.reachable ~= true then
    table.insert(lines, "Gerät nicht erreichbar")
  else
    table.insert(lines, device.muted == true and "Stumm" or ("Lautstärke " .. tostring(device.volume or "?") .. " %"))
    table.insert(lines, "Mausrad: Lautstärke")
  end
  barWidget.setTooltip(table.concat(lines, "\n"))
end

noctalia.state.watch("skyaudio_snapshot", function(value)
  if type(value) == "table" then
    snapshot = value
    render()
  end
end)

render()

function onClick()
  noctalia.togglePanel(PANEL_ID)
end

-- Mausrad: hoch = lauter. Wayland meldet "nach unten" als positive Schritte.
function onScroll(axis, steps, _startsGesture)
  local device = snapshot.device
  if axis ~= "vertical" or snapshot.reachable ~= true or device == nil then return end
  local change = -math.floor(steps + (steps > 0 and 0.5 or -0.5)) * 2
  local volume = math.max(0, math.min(100, (tonumber(device.volume) or 0) + change))
  device.volume = volume
  render()
  noctalia.runAsync({ "python3", script, "volume", tostring(volume) })
end
