--!nonstrict
-- Hintergrunddienst: startet skyaudiod.py und veröffentlicht dessen Zustand als "skyaudio_snapshot".
-- Bleibt der Dienst 20 s stumm (er meldet sich sonst alle 5 s), wird er neu gestartet.

local STATE_KEY = "skyaudio_snapshot"
local script = noctalia.pluginDir() .. "/skyaudiod.py"
local started = false
local lastLineAt = 0

local function nowSeconds() return math.floor(noctalia.nowMs() / 1000) end

local function start()
  if started then return end
  started = noctalia.runStream("python3 '" .. script:gsub("'", "'\\''") .. "' daemon", function(line)
    lastLineAt = nowSeconds()
    local event = noctalia.json.decode(line)
    if type(event) == "table" and event.type == "snapshot" then
      event.type = nil
      noctalia.state.set(STATE_KEY, event)
    end
  end)
  lastLineAt = nowSeconds()
end

noctalia.setUpdateInterval(5000)
start()

function update()
  if not started or nowSeconds() - lastLineAt > 20 then
    started = false
    start()
  end
end

function onExit(_signal, reason)
  if reason == "disable" or reason == "uninstall" or reason == "shutdown" then
    noctalia.runAsync({ "python3", script, "shutdown" })
  end
end
