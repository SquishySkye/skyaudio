#!/usr/bin/env bash
# Ende-zu-Ende-Test des Linux-Senders gegen den Simulator, komplett isoliert vom echten Ton des Nutzers:
# Ein eigener PipeWire läuft mit eigenem XDG_RUNTIME_DIR. Die echte Sitzung sieht weder Senke noch Testton.
#
#   tools/test_linux_sender.sh [Arbeitsordner]
#
# SKYAUDIO_TEST_KEY=Passwort prüft die Verschlüsselung (Sender und Simulator mit demselben Passwort).
# Zusätzlich SKYAUDIO_TEST_WRONG_KEY=1: Sender nutzt ein anderes Passwort, der Ton muss abgewiesen werden.
# SKYAUDIO_TEST_PACK=2: Simulator meldet schwachen Funk, der Sender muss auf doppelt große Pakete gehen.
# SKYAUDIO_TEST_DROP=5: Simulator verliert 5 % der Pakete; mit Nachfordern (SKYAUDIO_TEST_NACK=1, Standard) muss
# der Ton trotzdem lückenlos ankommen. SKYAUDIO_TEST_NACK=0 zeigt zum Vergleich den Verlust ohne.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
work="${1:-$(mktemp -d)}"
mkdir -p "$work/run" "$work/conf"
chmod 700 "$work/run"

g++ -std=c++17 -O2 -pthread "$root/tools/sim_receiver.cpp" "$root"/firmware/src/core/*.cpp -lcrypto -o "$work/sim_receiver"
make -s -C "$root/sender-linux"
sender="$root/plugin/skyaudio/bin/skyaudio-send"

export XDG_RUNTIME_DIR="$work/run" PIPEWIRE_RUNTIME_DIR="$work/run" PIPEWIRE_REMOTE=pipewire-0
unset PULSE_SERVER DBUS_SESSION_BUS_ADDRESS

pids=()
cleanup() { for p in "${pids[@]:-}"; do kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; }
trap cleanup EXIT
trap "exit 130" INT TERM   # sonst läuft cleanup bei einem Abbruch von außen nicht

# Die Standardkonfiguration bringt nur den Dummy-Treiber als Taktgeber mit, Hardware fasst erst WirePlumber an.
pipewire -c /usr/share/pipewire/pipewire.conf >"$work/pipewire.log" 2>&1 & pids+=($!)
sleep 0.7

# Echter WirePlumber wie in der Sitzung, damit auch das automatische Verlinken geprüft ist. Hardware bleibt
# aus: Ein zweiter Zugriff auf Soundkarte oder Bluetooth würde sonst den Ton des Nutzers stören.
mkdir -p "$work/wpconf/wireplumber/wireplumber.conf.d"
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
XDG_CONFIG_HOME="$work/wpconf" XDG_STATE_HOME="$work/wpstate" wireplumber >"$work/wireplumber.log" 2>&1 & pids+=($!)
sleep 1

port=47355
# Dauer und Puffer lassen sich vorgeben; SKYAUDIO_TEST_LATENCY=0 prüft den automatischen Puffer.
tone_seconds="${SKYAUDIO_TEST_SECONDS:-8}"
"$work/sim_receiver" --port "$port" --seconds "$((tone_seconds + 1))" --latency "${SKYAUDIO_TEST_LATENCY:-20}" ${SKYAUDIO_TEST_KEY:+--key "$SKYAUDIO_TEST_KEY"} --pack "${SKYAUDIO_TEST_PACK:-1}" --bits "${SKYAUDIO_TEST_BITS:-32}" --drop "${SKYAUDIO_TEST_DROP:-0}" --nack "${SKYAUDIO_TEST_NACK:-1}" --wav "$work/out.wav" >"$work/result.json" & sim=$!

# stdin offen halten, sonst beendet sich der Sender sofort. Ziel erst per Befehl setzen, wie der Dienst.
mkfifo "$work/cmd"
sleep 1000 >"$work/cmd" & pids+=($!)
"$sender" --port "$port" --bits "${SKYAUDIO_TEST_MAX_BITS:-32}" --description "SkyAudio Test" <"$work/cmd" >"$work/sender.log" 2>&1 & send=$!; pids+=($send)
sleep 0.5
if [[ -n "${SKYAUDIO_TEST_KEY:-}" ]]; then
  # Wie der Noctalia-Dienst: Passwort über stdin, nie als Argument.
  if [[ -n "${SKYAUDIO_TEST_WRONG_KEY:-}" ]]; then echo "key falsches-${SKYAUDIO_TEST_KEY}" >"$work/cmd"
  else echo "key ${SKYAUDIO_TEST_KEY}" >"$work/cmd"; fi
fi
echo "host 127.0.0.1" >"$work/cmd"

# 1-kHz-Sinus mit 0,5 Amplitude als Rohdaten direkt an die Senke.
python3 - "$work/tone.raw" "$tone_seconds" <<'PY'
import math, struct, sys
samples = bytearray()
for n in range(48000 * int(sys.argv[2])):
    value = int(32767 * 0.5 * math.sin(2 * math.pi * 1000 * n / 48000))
    samples += struct.pack("<hh", value, value)
open(sys.argv[1], "wb").write(samples)
PY
pw-cat --playback --raw --target skyaudio_sink --rate 48000 --channels 2 --format s16 "$work/tone.raw" >"$work/cat.log" 2>&1 &
cat_pid=$!; pids+=($cat_pid)

# Zustand für die Fehlersuche festhalten, solange alles läuft.
sleep 3
{ timeout 3 pw-link -l; timeout 3 pw-cli ls Node | grep -E "node.name|media.class|id [0-9]+"; } >"$work/diag.txt" 2>&1 || true
wait "$sim"
echo quit >"$work/cmd" || true
cat "$work/result.json"
python3 - "$work/result.json" "${SKYAUDIO_TEST_KEY:+1}" "${SKYAUDIO_TEST_WRONG_KEY:+1}" "${SKYAUDIO_TEST_PACK:-1}" "${SKYAUDIO_TEST_BITS:-32}" "${SKYAUDIO_TEST_MAX_BITS:-32}" "${SKYAUDIO_TEST_NACK:-1}" <<'PY'
import json, math, sys
result = json.load(open(sys.argv[1]))
encrypted, wrong_key, pack = sys.argv[2] == "1", sys.argv[3] == "1", int(sys.argv[4])
nack = sys.argv[7] == "1"
print(f"verworfen {result['dropped']} Pakete, nachgefordert {result['nackedFrames']} Frames, verdeckt {result['concealedFrames']} Frames")
bits = min(int(sys.argv[5]), int(sys.argv[6]))  # Gerät begrenzt, Nutzer begrenzt: das Kleinere gilt
frames_expected = min(128 * pack, 1440 // (bits // 8 * 2) // 64 * 64)
expected = 0.5 / math.sqrt(2)
if wrong_key:
    # Falsches Passwort: Nichts darf durchkommen, alles zählt als abgewiesen.
    checks = {
        "kein Ton angenommen": result["packets"] == 0 and result["rms"] == 0,
        "Pakete als falsch erkannt": result["authFailed"] > 500,
    }
    failed = [name for name, ok in checks.items() if not ok]
    for name, ok in checks.items():
        print(("OK    " if ok else "FEHLER"), name)
    sys.exit(1 if failed else 0)
checks = {
    "Verschlüsselung wie erwartet": (result["decrypted"] > 500 and result["authFailed"] == 0) if encrypted else result["decrypted"] == 0,
    f"Paketgröße folgt der Rückmeldung ({frames_expected} Frames)": abs(result["framesPerPacket"] - frames_expected) < 1,
    f"Bittiefe folgt Gerät und Obergrenze ({bits} Bit)": result["lastBits"] == bits,
    "Pakete angekommen": result["packets"] > 500,
    "keine Fehlpakete": result["malformed"] == 0,
    "Pegel stimmt (+-1 dB)": abs(20 * math.log10(max(result["rms"], 1e-9) / expected)) < 1.0,
    "Tonhöhe 1 kHz": abs(result["toneHz"] - 1000) < 15 or (result["dropped"] > 0 and not nack),
    # Mit Simulator-Verlust: Nachfordern muss fast alles retten (unter 5 % der verworfenen Frames bleiben offen).
    "kein Verlust nach dem Start": result["concealedFrames"] == 0 if result["dropped"] == 0
        else (not nack or result["concealedFrames"] < 0.05 * result["dropped"] * 128),
    "kein Aussetzer während des Stroms": result["midUnderruns"] == 0,
    "Taktregler ruhig (Mitte < 150 ppm)": abs(result["midClockPpm"]) < 150,
}
failed = [name for name, ok in checks.items() if not ok]
for name, ok in checks.items():
    print(("OK    " if ok else "FEHLER"), name)
sys.exit(1 if failed else 0)
PY
