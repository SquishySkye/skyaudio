#!/usr/bin/env bash
# Prüft Leistensymbol und Panel in einer echten, aber unsichtbaren Noctalia:
#   Xvfb -> verschachtelter niri -> isolierte Noctalia mit eigenem Konfigurations- und Statusordner.
# Weder Bildschirm noch Einstellungen des Nutzers werden berührt. Ergebnis: panel.png im Arbeitsordner.
#
#   tools/test_panel_invisible.sh <kurzer Arbeitsordner>   (Pfad muss kurz sein, sonst sprengt er SUN_LEN)
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
work="$1"
projects="$(cd "$root/.." && pwd)"
niri_bin="$projects/niri-liquid-compositor/target/release/niri"
noctalia_bin="$projects/noctalia-video-lockscreen/bin/noctalia"
display_number="${SKYAUDIO_TEST_DISPLAY:-:95}"

rm -rf "$work"
mkdir -p "$work/run" "$work/conf/noctalia" "$work/state/noctalia" "$work/data/noctalia/plugins" "$work/skyaudioconf"
chmod 700 "$work/run"
ln -s "$root/plugin/skyaudio" "$work/data/noctalia/plugins/skyaudio"

cat >"$work/state/noctalia/settings.toml" <<'TOML'
[plugins]
enabled = ["skye/skyaudio"]

[bar.main]
position = "top"
start = ["skyaudio"]

[widget.skyaudio]
type = "skye/skyaudio:bar"
TOML
: >"$work/conf/noctalia/config.toml"

cat >"$work/niri.kdl" <<'KDL'
hotkey-overlay { skip-at-startup; }
output "winit" { scale 1; }
KDL

export XDG_RUNTIME_DIR="$work/run"
export GIO_USE_VFS=local GVFS_DISABLE_FUSE=1
# Kein Zugang zum System-Bus: Sonst würde die Test-Noctalia z. B. echte Bluetooth-Geräte verbinden wollen.
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$work/kein-system-bus"
unset WAYLAND_DISPLAY WAYLAND_SOCKET NIRI_SOCKET SWAYSOCK

pids=()
cleanup() {
  # Der Dienst des Plugins hängt nicht an der Prozessgruppe, also gezielt über seinen Socket beenden.
  XDG_RUNTIME_DIR="$work/run" python3 "$root/plugin/skyaudio/skyaudiod.py" shutdown >/dev/null 2>&1 || true
  for p in "${pids[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
}
trap cleanup EXIT
trap "exit 130" INT TERM

Xvfb "$display_number" -screen 0 1280x900x24 >"$work/xvfb.log" 2>&1 & pids+=($!)
sleep 0.5
DISPLAY="$display_number" "$niri_bin" -c "$work/niri.kdl" >"$work/niri.log" 2>&1 & pids+=($!)
sleep 2
socket="$(basename "$(ls "$work"/run/wayland-* | grep -v lock | head -1)")"
export WAYLAND_DISPLAY="$socket"

# Attrappe statt ESP: Der Dienst in der Noctalia spricht über die Umgebungsvariablen mit ihr.
python3 "$root/tools/fake_device.py" --port 18083 >"$work/fake.log" 2>&1 & pids+=($!)
mkdir -p "$work/skyaudioconf/skyaudio"
cat >"$work/skyaudioconf/skyaudio/config.json" <<'JSON'
{"enabled": false, "host": "127.0.0.1", "bits": 16, "rate": 48000, "previous_sink": ""}
JSON

dbus-run-session -- env NOCTALIA_CONFIG_HOME="$work/conf" NOCTALIA_STATE_HOME="$work/state" XDG_DATA_HOME="$work/data" \
  XDG_CONFIG_HOME="$work/skyaudioconf" SKYAUDIO_HTTP_PORT=18083 "$noctalia_bin" >"$work/noctalia.log" 2>&1 &
pids+=($!)
sleep 6

"$noctalia_bin" msg plugins list >"$work/plugins.txt" 2>&1 || true
"$noctalia_bin" msg panel-open skye/skyaudio:panel >"$work/panelopen.txt" 2>&1 || true
sleep 4
NIRI_SOCKET="$(ls "$work"/run/niri.*.sock | head -1)" "$niri_bin" msg action screenshot-screen --path "$work/panel.png" >"$work/shot.txt" 2>&1 || true
sleep 1.5
ls -la "$work/panel.png" 2>/dev/null || echo "Kein Bild, siehe $work/shot.txt"
grep -iE "skyaudio|luau|error" "$work/noctalia.log" | tail -15 || true
