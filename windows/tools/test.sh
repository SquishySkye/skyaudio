#!/usr/bin/env bash
# Testet den Kern der Windows-App unter Linux: Unit-Tests plus ein echter Strom gegen den Empfänger-Simulator
# (derselbe Audiokern wie auf dem ESP32). Die WinUI-Oberfläche selbst baut und startet nur der Windows-Bauserver
# (.github/workflows/windows.yml).
#   windows/tools/test.sh <Arbeitsordner>     SKYAUDIO_TEST_KEY=Passwort: verschlüsselt senden
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
root="$(cd "$here/.." && pwd)"
work="$1"
mkdir -p "$work"
dotnet_bin="${SKYAUDIO_DOTNET:-/home/skye/Coding/Dateien/dotnet-sdk/dotnet}"
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_CLI_HOME="$work/dotnet-home"
export NUGET_PACKAGES="${NUGET_PACKAGES:-/home/skye/Coding/Dateien/dotnet-sdk/nuget}"

g++ -std=c++17 -O2 -pthread "$root/tools/sim_receiver.cpp" "$root"/firmware/src/core/*.cpp -lcrypto -o "$work/sim_receiver"
nice -n 10 "$dotnet_bin" build "$here/tests/SkyAudio.Core.Tests" -c Release -v quiet -nologo >"$work/build.log" 2>&1 \
  || { grep -E "error" "$work/build.log" | sort -u | head -20; exit 1; }

# Erst nach dem Bauen starten: Der Simulator endet mit dem ersten abgeschlossenen Strom.
port=47358
"$work/sim_receiver" --port "$port" --seconds 40 --until-stop 1 ${SKYAUDIO_TEST_KEY:+--key "$SKYAUDIO_TEST_KEY"} \
  --pack 1 --bits 32 --latency 80 >"$work/result.json" & sim=$!
trap 'kill $sim 2>/dev/null || true' EXIT
sleep 0.3
SKYAUDIO_SIM_PORT="$port" SKYAUDIO_SIM_KEY="${SKYAUDIO_TEST_KEY:-}" nice -n 10 "$dotnet_bin" test "$here/tests/SkyAudio.Core.Tests" \
  -c Release --no-build -v quiet -nologo --logger "console;verbosity=minimal" >"$work/test.log" 2>&1 \
  || { grep -E "Failed|Fehler|Assert|error" "$work/test.log" | head -30; exit 1; }
grep -E "Bestanden|Passed|Total|Gesamt" "$work/test.log" | tail -2

wait "$sim" || true
python3 - "$work/result.json" "${SKYAUDIO_TEST_KEY:+1}" <<'PY'
import json, math, sys
result = json.load(open(sys.argv[1]))
encrypted = sys.argv[2] == "1"
expected = 0.5 / math.sqrt(2)
checks = {
    "Verschlüsselung wie erwartet": (result["decrypted"] > 500 and result["authFailed"] == 0) if encrypted else result["decrypted"] == 0,
    "Bittiefe folgt dem Gerät (32 Bit)": result["lastBits"] == 32,
    "Pakete angekommen": result["packets"] > 500,
    "keine Fehlpakete": result["malformed"] == 0,
    "Pegel stimmt (+-1 dB)": abs(20 * math.log10(max(result["rms"], 1e-9) / expected)) < 1.0,
    "Tonhöhe 1 kHz": abs(result["toneHz"] - 1000) < 15,
    "kein Aussetzer während des Stroms": result["midUnderruns"] == 0,
}
for name, ok in checks.items():
    print(("OK    " if ok else "FEHLER"), name)
sys.exit(0 if all(checks.values()) else 1)
PY
