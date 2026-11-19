#!/usr/bin/env bash
# Baut die Android-App und lässt Protokoll und Sendeschleife gegen den Simulator laufen.
# Was hier NICHT geprüft wird, weil es ein echtes Handy braucht: das Abgreifen des Tons per MediaProjection.
#   tools/test_android_sender.sh <Arbeitsordner> [record]    (record = Referenzbilder neu aufnehmen)
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
work="$1"
mode="${2:-verify}"
mkdir -p "$work"
tools=/home/skye/Coding/Dateien/android-sdk
export JAVA_HOME="$tools/jdk17" ANDROID_HOME="$tools/sdk" GRADLE_USER_HOME="$tools/gradle-home"

g++ -std=c++17 -O2 -pthread "$root/tools/sim_receiver.cpp" "$root"/firmware/src/core/*.cpp -lcrypto -o "$work/sim_receiver"

cd "$root/android"
if [ "$mode" = "record" ]; then
  nice -n 10 ./gradlew --console=plain recordPaparazziDebug >"$work/record.log" 2>&1 || { tail -30 "$work/record.log"; exit 1; }
fi

# Erst nach dem Aufnehmen starten: Der Simulator endet mit dem ersten abgeschlossenen Stream.
port=47357
# SKYAUDIO_TEST_KEY=Passwort: Simulator und App verschlüsseln (prüft PacketSealer gegen OpenSSL).
"$work/sim_receiver" --port "$port" --seconds 400 --latency 80 --until-stop 1 ${SKYAUDIO_TEST_KEY:+--key "$SKYAUDIO_TEST_KEY"} --pack "${SKYAUDIO_TEST_PACK:-1}" --drop "${SKYAUDIO_TEST_DROP:-0}" >"$work/result.json" &
sim=$!
trap 'kill $sim 2>/dev/null || true' EXIT
export SKYAUDIO_SIM_PORT="$port" SKYAUDIO_SIM_KEY="${SKYAUDIO_TEST_KEY:-}"
nice -n 10 ./gradlew --console=plain cleanTestDebugUnitTest testDebugUnitTest assembleRelease >"$work/gradle.log" 2>&1 || { grep -E "FAILED|error:|e: |Exception" "$work/gradle.log" | head -30; tail -5 "$work/gradle.log"; exit 1; }
tail -2 "$work/gradle.log"

# Der Live-Test ist vorbei, der Simulator endet von selbst und schreibt sein Ergebnis.
wait "$sim" || true
cat "$work/result.json"
python3 - "$work/result.json" "${SKYAUDIO_TEST_KEY:+1}" "${SKYAUDIO_TEST_PACK:-1}" <<'PY'
import json, math, sys
result = json.load(open(sys.argv[1]))
encrypted, pack = sys.argv[2] == "1", int(sys.argv[3])
print(f"verworfen {result['dropped']} Pakete, nachgefordert {result['nackedFrames']} Frames, verdeckt {result['concealedFrames']} Frames")
expected = 0.5 / math.sqrt(2)
checks = {
    "Verschlüsselung wie erwartet": (result["decrypted"] > 1000 and result["authFailed"] == 0) if encrypted else result["decrypted"] == 0,
    f"Paketgröße folgt der Rückmeldung ({120 * pack} Frames)": abs(result["framesPerPacket"] - 120 * pack) < 1,
    "Pakete angekommen": result["packets"] > 1000,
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

apk="$root/android/app/build/outputs/apk/release/app-release.apk"
target=/home/skye/Coding/Dateien/skyaudio/android
mkdir -p "$target"
version=$(sed -n 's/.*versionName = "\(.*\)".*/\1/p' "$root/android/app/build.gradle.kts")
cp "$apk" "$target/SkyAudio-$version.apk"
ls -la "$target/SkyAudio-$version.apk"
