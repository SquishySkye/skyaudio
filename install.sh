#!/usr/bin/env bash
# Baut den PipeWire-Sender und meldet das Plugin bei Noctalia an. Darf mehrfach laufen.
# Aktivieren: noctalia msg plugins enable skye/skyaudio. Mit --gtk zusätzlich die GTK-App (andere Desktops). Senden bleibt aus, bis es im Panel eingeschaltet wird.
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

# --gtk: zusätzlich die GTK4/libadwaita-App ins Anwendungsmenü (für Desktops ohne Noctalia)
if [ "${1:-}" = "--gtk" ]; then
  data="${XDG_DATA_HOME:-$HOME/.local/share}"
  mkdir -p "$data/applications" "$data/icons/hicolor/scalable/apps"
  cp "$root/linux/de.skye.SkyAudio.svg" "$data/icons/hicolor/scalable/apps/de.skye.SkyAudio.svg"
  cat >"$data/applications/de.skye.SkyAudio.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=SkyAudio
Comment=Ton per WLAN an den SkyAudio-Empfänger senden
Exec=python3 "$root/linux/skyaudio-gtk.py"
Icon=de.skye.SkyAudio
Categories=AudioVideo;Audio;
StartupNotify=true
DESKTOP
  echo "GTK-App eingetragen: $data/applications/de.skye.SkyAudio.desktop"
fi
