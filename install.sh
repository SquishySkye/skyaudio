#!/usr/bin/env bash
# Baut den PipeWire-Sender und meldet das Plugin bei Noctalia an. Darf mehrfach laufen.
# Aktivieren: noctalia msg plugins enable skye/skyaudio. Senden bleibt aus, bis es im Panel eingeschaltet wird.
set -euo pipefail
root="$(cd "$(dirname "$0")" && pwd)"
plugins="${XDG_DATA_HOME:-$HOME/.local/share}/noctalia/plugins"
link="$plugins/skyaudio"

make -s -C "$root/sender-linux"

mkdir -p "$plugins"
if [ -e "$link" ] && [ ! -L "$link" ]; then
  echo "Abbruch: $link existiert und ist kein Verweis. Bitte erst von Hand prüfen." >&2
  exit 1
fi
ln -sfn "$root/plugin/skyaudio" "$link"
echo "Plugin verlinkt: $link"
