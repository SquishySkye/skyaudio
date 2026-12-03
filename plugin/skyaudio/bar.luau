--!nonstrict
-- Leistensymbol: Akzentfarbe, solange an das Gerät gesendet wird. Klick öffnet das Panel, Mausrad regelt die
-- Lautstärke des Empfängers.

local PANEL_ID = "skye/skyaudio:panel"
local script = noctalia.pluginDir() .. "/skyaudiod.py"
local snapshot = noctalia.state.get("skyaudio_snapshot") or {}
-- Eigenes Symbol als Glyphen-Schrift (aus design/make_icons.py), damit es wie Text die Theme-Farbe annimmt:
-- a = sendet (runder Lautsprecher mit WLAN-Wellen), b = aus (durchgestrichen), c = stumm (X statt Wellen)
local iconFont = noctalia.loadFont("fonts/skyaudio3.otf")

local function render()
  local device = snapshot.device or {}
  local sending = snapshot.enabled == true and snapshot.reachable == true
  local glyph = snapshot.enabled == true and "a" or "b"
  if sending and device.muted == true then glyph = "c" end
  barWidget.render(ui.row({ gap = 4, align = "center", paddingH = 4, paddingV = 2 }, {
    -- inkCentered: mittig nach sichtbarer Tinte wie die Tabler-Glyphen (sonst sitzt es auf der Grundlinie, ~5 px tief)
    ui.label({ text = glyph, fontFamily = iconFont, fontSize = 16, baseline = "inkCentered",
               color = sending and "primary" or "on_surface" }),
  }))

  local lines = { device.name or "SkyAudio" }
  if snapshot.enabled ~= true then
    table.insert(lines, "Senden ist aus")
  elseif snapshot.asleep == true then
    -- Akku-Tiefschlaf: Ton geht trotzdem hin; beim nächsten Aufwachen hört das Gerät ihn und bleibt wach
    table.insert(lines, "Gerät schläft (Akku) – Ton weckt es in höchstens " .. tostring(snapshot.sleepIntervalS or "?") .. " s")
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
