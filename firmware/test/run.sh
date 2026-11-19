#!/usr/bin/env bash
# Baut und startet die Host-Tests des Audiokerns mit Fehlerprüfern (ASan/UBSan).
set -euo pipefail
cd "$(dirname "$0")/.."
build="${SKYAUDIO_BUILD_DIR:-/tmp/skyaudio-test-$$}"
mkdir -p "$build"
g++ -std=c++17 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    src/core/audio_core.cpp src/core/stream_lane.cpp src/core/room_sync.cpp src/core/chachapoly.cpp src/core/aes_gcm.cpp src/core/equalizer.cpp src/core/jitter_buffer.cpp src/core/resampler.cpp src/core/virtual_surround.cpp \
    test/test_core.cpp -o "$build/test_core"
"$build/test_core"
