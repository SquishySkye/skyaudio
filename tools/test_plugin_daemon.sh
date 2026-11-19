#!/usr/bin/env bash
# Prüft den Plugin-Dienst komplett: Suche, Senke an/aus, Standard-Ausgang umstellen und zurückgeben, Lautstärke.
# Läuft isoliert in einem eigenen PipeWire, die echte Sitzung des Nutzers merkt davon nichts.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
work="${1:-$(mktemp -d)}"
mkdir -p "$work/run" "$work/config" "$work/wpconf/wireplumber/wireplumber.conf.d"
chmod 700 "$work/run"

g++ -std=c++17 -O2 -pthread "$root/tools/sim_receiver.cpp" "$root"/firmware/src/core/*.cpp -lcrypto -o "$work/sim_receiver"
make -s -C "$root/sender-linux"

export XDG_RUNTIME_DIR="$work/run" PIPEWIRE_RUNTIME_DIR="$work/run" PIPEWIRE_REMOTE=pipewire-0
export XDG_CONFIG_HOME="$work/config" SKYAUDIO_PORT=47355 SKYAUDIO_HTTP_PORT=18080
export PULSE_RUNTIME_PATH="$work/run/pulse"
unset PULSE_SERVER DBUS_SESSION_BUS_ADDRESS

pids=()
cleanup() { for p in "${pids[@]:-}"; do kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; }
trap cleanup EXIT
trap "exit 130" INT TERM

cat >"$work/wpconf/wireplumber/wireplumber.conf.d/90-test.conf" <<'CONF'
wireplumber.profiles = {
  main = {
    monitor.alsa = disabled
    monitor.alsa-midi = disabled
    monitor.bluez = disabled
    monitor.bluez-midi = disabled
    monitor.libcamera = disabled
    monitor.v4l2 = disabled
    support.dbus = disabled
    support.portal-permissionstore = disabled
    support.reserve-device = disabled
    support.logind = disabled
  }
}
CONF

pipewire -c /usr/share/pipewire/pipewire.conf >"$work/pipewire.log" 2>&1 & pids+=($!)
sleep 0.7
XDG_CONFIG_HOME="$work/wpconf" XDG_STATE_HOME="$work/wpstate" wireplumber >"$work/wireplumber.log" 2>&1 & pids+=($!)
pipewire-pulse >"$work/pulse.log" 2>&1 & pids+=($!)
sleep 1

# "Echter" Ausgang des Testsystems, auf den am Ende zurückgeschaltet werden muss.
pactl load-module module-null-sink sink_name=testausgang >/dev/null
pactl set-default-sink testausgang

python3 "$root/tools/fake_device.py" --port 18080 >"$work/fake.log" 2>&1 & pids+=($!)
# Empfänger mit Audio-Passwort: Der Ton kommt nur an, wenn der Dienst das Passwort an den Sender weitergibt.
"$work/sim_receiver" --port 47355 --seconds 18 --key testpasswort1 >"$work/result.json" & sim=$!

daemon="$root/plugin/skyaudio/skyaudiod.py"
python3 "$daemon" daemon >"$work/daemon.log" 2>&1 & daemon_pid=$!; pids+=($daemon_pid)
sleep 1

failures=0
check() {
  if [ "$2" = "$3" ]; then echo "OK     $1"; else echo "FEHLER $1: erwartet '$3', ist '$2'"; failures=$((failures + 1)); fi
}
field() { python3 "$daemon" status | python3 -c "import json,sys; d=json.load(sys.stdin); print(eval(sys.argv[1]))" "$1"; }

check "Ausgang vor dem Einschalten" "$(pactl get-default-sink)" "testausgang"
python3 "$daemon" select 127.0.0.1 >/dev/null
sleep 0.5
check "Gerät erreichbar" "$(field "d['reachable']")" "True"
check "Name des Geräts" "$(field "d['device']['name']")" "Küche"

python3 "$daemon" scan >/dev/null
sleep 0.2
for _ in $(seq 40); do [ "$(field "d['scanning']")" = "False" ] && break; sleep 0.2; done
echo "       Suchlauf: $(field "len(d['found'])") Gerät(e)"
check "Suche findet den Empfänger" "$(field "[f['name'] for f in d['found'] if f['ip']=='127.0.0.1']")" "['Simulator']"

check "Zu kurzes Passwort abgelehnt" "$(python3 "$daemon" set-key kurz | python3 -c "import json,sys;print(json.load(sys.stdin)['ok'])")" "False"
python3 "$daemon" set-key testpasswort1 >/dev/null
check "Passwort gespeichert" "$(field "d['keySet']")" "True"
check "Konfiguration nur für den Nutzer lesbar" "$(stat -c %a "$work/config/skyaudio/config.json")" "600"

python3 "$daemon" enable >/dev/null
sleep 2
check "Senke ist Standard-Ausgang" "$(pactl get-default-sink)" "skyaudio_sink"

# Ton über den Standard-Ausgang, ohne ein Ziel zu nennen: genau so spielen normale Anwendungen ab.
python3 - "$work/tone.raw" <<'PY'
import math, struct, sys
data = bytearray()
for n in range(48000 * 4):
    value = int(32767 * 0.5 * math.sin(2 * math.pi * 1000 * n / 48000))
    data += struct.pack("<hh", value, value)
open(sys.argv[1], "wb").write(data)
PY
pw-cat --playback --raw --rate 48000 --channels 2 --format s16 "$work/tone.raw" >/dev/null 2>&1 || true

python3 "$daemon" volume 35 >/dev/null
sleep 2.5
check "Lautstärke kommt am Gerät an" "$(field "d['device']['volume']")" "35"
python3 "$daemon" mute 1 >/dev/null
sleep 0.2
check "Stumm kommt am Gerät an" "$(field "d['device']['muted']")" "True"
python3 "$daemon" mute 0 >/dev/null

python3 "$daemon" disable >/dev/null
sleep 1
check "Alter Ausgang ist zurück" "$(pactl get-default-sink)" "testausgang"
check "Senke ist verschwunden" "$(pactl list short sinks | grep -c skyaudio_sink || true)" "0"
check "Schalter ist gespeichert" "$(python3 -c "import json;print(json.load(open('$work/config/skyaudio/config.json'))['enabled'])")" "False"

# Nutzer stellt selbst um: Das Plugin darf ihm den Ausgang nicht zurückdrehen.
python3 "$daemon" enable >/dev/null
sleep 2
pactl set-default-sink testausgang
sleep 2.5
check "Eigene Wahl des Nutzers bleibt" "$(pactl get-default-sink)" "testausgang"
python3 "$daemon" disable >/dev/null

# Gerät fällt aus: Nach der Karenzzeit muss der Ton zurück auf den alten Ausgang.
python3 "$daemon" enable >/dev/null
sleep 2
python3 "$daemon" select 127.0.0.2 >/dev/null  # dort antwortet niemand
sleep 12.5
check "Bei Geräteausfall zurück zum alten Ausgang" "$(pactl get-default-sink)" "testausgang"

python3 "$daemon" shutdown >/dev/null
wait "$daemon_pid" || true
wait "$sim" || true
python3 - "$work/result.json" <<'PY'
import json, sys
result = json.load(open(sys.argv[1]))
print("Empfänger:", {k: result[k] for k in ("packets", "malformed", "concealedFrames", "toneHz", "decrypted", "authFailed")})
sys.exit(0 if result["packets"] > 500 and result["malformed"] == 0 and result["decrypted"] > 500 and result["authFailed"] == 0 else 1)
PY
exit "$failures"
