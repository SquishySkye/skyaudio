#!/usr/bin/env bash
# Baut den Windows-Sender unter Linux und testet ihn unter Wine gegen den Simulator.
# Wine läuft in einem eigenen Präfix und einem eigenen X-Server, also unsichtbar.
#   tools/test_windows_sender.sh <Arbeitsordner>
# Mit SKYAUDIO_TEST_KEY=Passwort sendet die App verschlüsselt und der Simulator verlangt dasselbe Passwort.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
work="$1"
mkdir -p "$work"
dotnet_bin="${SKYAUDIO_DOTNET:-/home/skye/Coding/Dateien/dotnet-sdk/dotnet}"
output="${SKYAUDIO_WINDOWS_OUT:-/home/skye/Coding/Dateien/skyaudio/windows}"

export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
export DOTNET_CLI_HOME="$work/dotnet-home" NUGET_PACKAGES="/home/skye/Coding/Dateien/dotnet-sdk/nuget"
nice -n 10 "$dotnet_bin" build "$root/sender-windows/SkyAudio.csproj" -c Release -o "$output" -p:BaseIntermediateOutputPath="$work/obj/" \
  -p:EnableWindowsTargeting=true -v quiet -nologo >"$work/build.log" 2>&1 || { tail -30 "$work/build.log"; exit 1; }
grep -E "Warn|warn|Fehler|error" "$work/build.log" | sort -u | head -20 || true
ls -la "$output/SkyAudio.exe"

g++ -std=c++17 -O2 -pthread "$root/tools/sim_receiver.cpp" "$root"/firmware/src/core/*.cpp -lcrypto -o "$work/sim_receiver"

export WINEPREFIX="$work/wine" WINEDEBUG=-all WINEDLLOVERRIDES="winemenubuilder.exe=d"
unset WAYLAND_DISPLAY
display_number="${SKYAUDIO_TEST_DISPLAY:-:94}"
Xvfb "$display_number" -screen 0 1024x768x24 >/dev/null 2>&1 &
xvfb=$!
pids=("$xvfb")
cleanup() { WINEPREFIX="$work/wine" wineserver -k 2>/dev/null || true; for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; }
trap cleanup EXIT
trap "exit 130" INT TERM
export DISPLAY="$display_number"
wineboot -i >/dev/null 2>&1 || true

run_test() {
  SKYAUDIO_TEST_OUT="$work/test.txt" wine "$output/SkyAudio.exe" "$@" >/dev/null 2>&1 || echo "Rückgabewert $?"
  cat "$work/test.txt"
  rm -f "$work/test.txt"
}

echo "--- Umwandlung"
run_test --test-convert
echo "--- AES-GCM"
gcm=$(run_test --test-gcm); echo "$gcm"
[[ "$gcm" == *"Testvektor stimmt"* ]] || { echo "FEHLER eigene GCM-Umsetzung"; exit 1; }
echo "--- Verbindungswächter"
link=$(run_test --test-linkloss); echo "$link"
# Genau einmal und nach 4-6 s (1 s Antworten + 4 s Schweigen + bis 200 ms Prüfabstand).
[[ "$link" =~ LinkLost\ 1x\ nach\ ([0-9]+)\ ms ]] && (( BASH_REMATCH[1] >= 4500 && BASH_REMATCH[1] <= 6500 )) \
  || { echo "FEHLER Verbindungswächter"; exit 1; }

port=47356
"$work/sim_receiver" --port "$port" --seconds 12 ${SKYAUDIO_TEST_KEY:+--key "$SKYAUDIO_TEST_KEY"} --pack "${SKYAUDIO_TEST_PACK:-1}" --bits "${SKYAUDIO_TEST_BITS:-32}" --drop "${SKYAUDIO_TEST_DROP:-0}" --latency 80 >"$work/result.json" & sim=$!; pids+=("$sim")
sleep 0.3
echo "--- Geräte-Suche"
run_test --test-discover 127.0.0.1 "$port"
echo "--- Audio"
SKYAUDIO_KEY="${SKYAUDIO_TEST_KEY:-}" run_test --test-tone 127.0.0.1 "$port" 8
wait "$sim"
cat "$work/result.json"
python3 - "$work/result.json" "${SKYAUDIO_TEST_KEY:+1}" "${SKYAUDIO_TEST_PACK:-1}" "${SKYAUDIO_TEST_BITS:-32}" <<'PY'
import json, math, sys
result = json.load(open(sys.argv[1]))
encrypted, pack, bits = sys.argv[2] == "1", int(sys.argv[3]), int(sys.argv[4])
print(f"verworfen {result['dropped']} Pakete, nachgefordert {result['nackedFrames']} Frames, verdeckt {result['concealedFrames']} Frames")
frames_expected = min(120 * pack, 1440 // (bits // 8 * 2) // 120 * 120)
expected = 0.5 / math.sqrt(2)
checks = {
    "Verschlüsselung wie erwartet": (result["decrypted"] > 500 and result["authFailed"] == 0) if encrypted else result["decrypted"] == 0,
    f"Paketgröße folgt der Rückmeldung ({frames_expected} Frames)": abs(result["framesPerPacket"] - frames_expected) < 1,
    f"Bittiefe folgt dem Gerät ({bits} Bit)": result["lastBits"] == bits,
    "Pakete angekommen": result["packets"] > 500,
    "keine Fehlpakete": result["malformed"] == 0,
    "Nachfordern rettet Verluste": result["dropped"] == 0 or result["concealedFrames"] < 0.05 * result["dropped"] * 120,
    "Pegel stimmt (+-1 dB)": abs(20 * math.log10(max(result["rms"], 1e-9) / expected)) < 1.0,
    "Tonhöhe 1 kHz": abs(result["toneHz"] - 1000) < 15,
    "kein Aussetzer während des Stroms": result["midUnderruns"] == 0,
}
for name, ok in checks.items():
    print(("OK    " if ok else "FEHLER"), name)
sys.exit(0 if all(checks.values()) else 1)
PY
