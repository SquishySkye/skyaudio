--!nonstrict
-- Panel für SkyAudio. Fließt als angeheftetes Panel wie alle Leisten-Menüs aus der Taskleiste; das
-- Wasserdesign kommt vom Panel-Rahmen, hier stehen nur Noctalia-Farbrollen und -Radien.

local script = noctalia.pluginDir() .. "/skyaudiod.py"
local snapshot = noctalia.state.get("skyaudio_snapshot") or {}
local isOpen = false
local render

local view = {
  host = "",     -- manuell eingegebene Adresse
  key = "",      -- Eingabe im Feld Audio-Passwort
  error = "",    -- letzte Fehlermeldung eines Befehls
}
local volumeDraft = nil      -- Reglerwert während des Ziehens
local lastVolumeSend = 0     -- beim Ziehen gedrosselt mitschicken

-- Befehl an den Dienst; Fehler werden sichtbar im Panel angezeigt statt still verloren zu gehen.
local function run(args)
  local argv = { "python3", script }
  for _, a in ipairs(args) do table.insert(argv, tostring(a)) end
  noctalia.runAsync(argv, function(result)
    local reply = noctalia.json.decode((type(result) == "table" and result.stdout) or tostring(result or ""))
    local message = (type(reply) == "table" and reply.ok == false and reply.error) or ""
    if message ~= view.error then
      view.error = message
      if isOpen then render() end
    end
  end)
end

local function hint(text, color)
  return ui.label({ text = text, fontSize = 11, color = color or "on_surface_variant", maxLines = 4 })
end

-- App-Symbol als Glyphen-Schrift (siehe bar.luau): a = an, b = aus
local iconFont = noctalia.loadFont("fonts/skyaudio3.otf")

local function card(title, children, glyph)
  local head = {}
  if glyph then table.insert(head, ui.glyph({ name = glyph, size = 16, color = "primary" })) end
  table.insert(head, ui.label({ text = title, fontWeight = "bold", fontSize = 14 }))
  local rows = { ui.row({ gap = 6, align = "center" }, head) }
  for _, c in ipairs(children) do table.insert(rows, c) end
  return ui.column({ gap = 8, padding = 12, radius = 12, fill = "surface_variant/0.5", align = "stretch" }, rows)
end

local function infoRow(label, value)
  return ui.row({ gap = 8, align = "center" }, {
    ui.label({ text = label, fontSize = 12, color = "on_surface_variant", flexGrow = 1 }),
    ui.label({ text = value, fontSize = 12 }),
  })
end

-- ------------------------------------------------------------------ Bereiche ---

local function volumeCard(device)
  local muted = device.muted == true
  local shown = volumeDraft or tonumber(device.volume) or 0
  return card("Lautstärke am Empfänger", {
    ui.row({ gap = 8, align = "center" }, {
      ui.button({ glyph = muted and "volume-3" or "volume", variant = muted and "primary" or "ghost",
        tooltip = muted and "Ton einschalten" or "Stumm schalten",
        onClick = function()
          device.muted = not muted
          run({ "mute", muted and "0" or "1" })
          render()
        end }),
      ui.slider({ min = 0, max = 100, step = 1, value = shown, flexGrow = 1,
        onChange = function(value)
          volumeDraft = value
          local now = noctalia.nowMs()
          if now - lastVolumeSend > 120 then
            lastVolumeSend = now
            run({ "volume", math.floor(value + 0.5) })
          end
        end,
        onCommit = function(value)
          volumeDraft = nil
          device.volume = value
          run({ "volume", math.floor(value + 0.5) })
        end }),
      ui.row({ width = 44, minWidth = 44, justify = "end" }, { ui.label({ text = math.floor(shown + 0.5) .. " %", fontSize = 12 }) }),
    }),
  }, "volume")
end

local function streamCard(device)
  local stream = device.stream or {}
  local stateText = ({ playing = "Spielt", buffering = "Puffert", idle = "Wartet auf Ton" })[stream.state] or "–"
  local rows = { infoRow("Zustand", stateText) }
  if stream.state ~= "idle" and stream.state ~= nil then
    table.insert(rows, infoRow("Format", string.format("%.1f kHz · %d Bit", (stream.rate or 0) / 1000, stream.bits or 16)))
    table.insert(rows, infoRow("Puffer", string.format("%.0f / %.0f ms", stream.fillMs or 0, stream.targetMs or 0)))
  end
  table.insert(rows, infoRow("Aussetzer", tostring(stream.underruns or 0)))
  -- Akku nur mit Spannungsteiler an BAT+ messbar; ohne ihn bleibt die Zeile weg.
  local battery = device.battery or {}
  if battery.present == true then
    table.insert(rows, infoRow("Akku", string.format("%d %% · %.2f V", battery.percent or 0, battery.volts or 0)))
  end
  local wifi = device.wifi or {}
  if wifi.mode == "sta" then
    table.insert(rows, infoRow("WLAN", string.format("%s · %d dBm", wifi.ssid or "?", wifi.rssi or 0)))
  elseif wifi.mode == "ap" then
    table.insert(rows, infoRow("WLAN", "Hotspot " .. (wifi.apSsid or "")))
  end
  table.insert(rows, ui.button({ text = "Equalizer und Einstellungen im Browser", glyph = "adjustments", controlSize = "sm",
    onClick = function() run({ "open-web" }) end }))
  -- Wie beim Abziehen von Kopfhörern: Reißt die Verbindung ab, halten Videos und Musik an, statt ins Leere zu laufen.
  table.insert(rows, ui.row({ gap = 8, align = "center" }, {
    ui.label({ text = "Bei Verbindungsverlust pausieren", flexGrow = 1 }),
    ui.toggle({ checked = snapshot.pauseOnLoss ~= false, onChange = function(value)
      local on = value == true or value == "true"
      snapshot.pauseOnLoss = on
      run({ "pause-on-loss", on and "1" or "0" })
      render()
    end }),
  }))
  -- Hi-Res: Senke mit 96 kHz, bis 24 Bit verlustfrei. Die Bittiefe bestimmt der Empfänger (Priorität "Qualität"
  -- in seiner Weboberfläche gibt 24 Bit auch bei mittlerem Funk).
  table.insert(rows, ui.row({ gap = 8, align = "center" }, {
    ui.column({ flexGrow = 1, gap = 0 }, {
      ui.label({ text = "Hi-Res (96 kHz)" }),
      hint(snapshot.hires == true and string.format("Senke läuft mit %d kHz", math.floor((snapshot.senderRate or 96000) / 1000))
           or "Standard: 48 kHz"),
    }),
    ui.toggle({ checked = snapshot.hires == true, onChange = function(value)
      local on = value == true or value == "true"
      snapshot.hires = on
      run({ "hires", on and "1" or "0" })
      render()
    end }),
  }))
  return card("Stream", rows, "activity")
end

local function devicesCard()
  local rows = {}
  local currentHost = snapshot.host or ""
  for _, found in ipairs(snapshot.found or {}) do
    local selected = found.ip == currentHost
    table.insert(rows, ui.button({
      text = (found.name or found.ip) .. " · " .. found.ip,
      glyph = selected and "check" or "device-speaker",
      variant = selected and "primary" or "ghost",
      onClick = function()
        snapshot.host = found.ip
        run({ "select", found.ip })
        render()
      end,
    }))
  end
  if #rows == 0 then
    table.insert(rows, hint(snapshot.scanning == true and "Suche läuft …"
      or "Kein Gerät gefunden. Unterwegs: erst mit dem WLAN „SkyAudio-…“ verbinden."))
  end
  table.insert(rows, ui.row({ gap = 6, align = "center" }, {
    ui.input({ value = view.host, placeholder = "Adresse von Hand, z. B. 192.168.4.1", flexGrow = 1, submitOnEnter = true,
      onChange = function(v) view.host = v end,
      onSubmit = function(v) run({ "select", v }); view.host = "" end }),
    ui.button({ glyph = "refresh", variant = "ghost", tooltip = "Neu suchen", onClick = function()
      snapshot.scanning = true
      run({ "scan" })
      render()
    end }),
  }))
  return card("Geräte", rows, "wifi")
end

-- Ton-Verschlüsselung: dasselbe Passwort wie in der Weboberfläche des Empfängers.
local function securityCard(device)
  local stream = (device and device.stream) or {}
  local rows = {}
  local status
  if snapshot.keySet == true then
    status = "Ton wird verschlüsselt gesendet (AES-256)."
  elseif stream.encrypted == true then
    status = "Der Empfänger verlangt ein Passwort."
  else
    status = "Aus: Der Ton geht offen durchs WLAN."
  end
  table.insert(rows, hint(status, (stream.encrypted == true and snapshot.keySet ~= true) and "error" or nil))
  table.insert(rows, ui.row({ gap = 6, align = "center" }, {
    ui.input({ key = "audiokey", password = true, value = view.key, flexGrow = 1, submitOnEnter = true,
      placeholder = snapshot.keySet == true and "gespeichert, Enter ändert" or "Audio-Passwort (mind. 8 Zeichen)",
      onChange = function(v) view.key = v end,
      onSubmit = function(v)
        run({ "set-key", noctalia.string.trim(v or "") })
        view.key = ""
        render()
      end }),
    snapshot.keySet == true and ui.button({ glyph = "lock-open", variant = "ghost", tooltip = "Verschlüsselung aus",
      onClick = function()
        run({ "set-key", "" })
        snapshot.keySet = false
        render()
      end }) or nil,
  }))
  return card("Verschlüsselung", rows, "lock")
end

-- ------------------------------------------------------------------ Aufbau ---

render = function()
  if not isOpen then return end
  local device = snapshot.device
  local enabled = snapshot.enabled == true
  local reachable = snapshot.reachable == true

  local subtitle
  if not enabled then
    subtitle = "Senden ist aus"
  elseif snapshot.asleep == true then
    -- Akku-Tiefschlaf: Ton geht trotzdem hin und weckt das Gerät beim nächsten Aufwachen
    subtitle = "Gerät schläft (Akku) – Ton weckt es in höchstens " .. tostring(snapshot.sleepIntervalS or "?") .. " s"
  elseif not reachable then
    subtitle = "Gerät nicht erreichbar"
  else
    subtitle = "Ton läuft über " .. (snapshot.host or "?")
  end

  local body = {}
  if view.error ~= "" then table.insert(body, hint(view.error, "error")) end
  if type(snapshot.problem) == "string" and snapshot.problem ~= "" then table.insert(body, hint(snapshot.problem, "error")) end
  if reachable and device ~= nil then
    table.insert(body, volumeCard(device))
    table.insert(body, streamCard(device))
  end
  table.insert(body, devicesCard())
  table.insert(body, securityCard(device))

  panel.render(ui.column({ flexGrow = 1, gap = 10, align = "stretch", padding = 4 }, {
    ui.row({ gap = 8, align = "center" }, {
      ui.label({ text = enabled and "a" or "b", fontFamily = iconFont, fontSize = 22, baseline = "inkCentered",
                 color = (enabled and reachable) and "primary" or "on_surface_variant" }),
      ui.column({ flexGrow = 1, gap = 0 }, {
        ui.label({ text = (device and device.name) or "SkyAudio", fontWeight = "bold", fontSize = 18 }),
        hint(subtitle),
      }),
      ui.toggle({ checked = enabled, onChange = function(value)
        local on = value == true or value == "true"
        snapshot.enabled = on
        run({ on and "enable" or "disable" })
        render()
      end }),
      ui.button({ glyph = "close", variant = "ghost", tooltip = "Schließen", onClick = panel.close }),
    }),
    ui.scroll({ flexGrow = 1, gap = 10, align = "stretch" }, body),
  }))
end

noctalia.state.watch("skyaudio_snapshot", function(value)
  if type(value) == "table" then
    snapshot = value
    if isOpen then render() end
  end
end)

function onOpen(_context)
  isOpen = true
  snapshot = noctalia.state.get("skyaudio_snapshot") or snapshot
  view.error = ""
  -- Beim Öffnen frisch suchen: Unterwegs kann das Gerät gerade erst dazugekommen sein.
  run({ "scan" })
  render()
end

function onClose()
  isOpen = false
  volumeDraft = nil
end
