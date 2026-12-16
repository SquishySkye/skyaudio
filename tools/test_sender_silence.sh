#!/usr/bin/env bash
# Prüft, dass der Linux-Sender bei Stille aufhört zu senden, beim nächsten Ton sofort weitermacht und dabei kein
# falsches "link down" meldet. Läuft in einem eigenen PipeWire, der echte Ton des Nutzers bleibt unberührt.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
work="$(mktemp -d)"; mkdir -m 700 "$work/run"
make -s -C "$root/sender-linux"
export XDG_RUNTIME_DIR="$work/run" PIPEWIRE_RUNTIME_DIR="$work/run" PIPEWIRE_REMOTE=pipewire-0
export XDG_CONFIG_HOME="$work/conf" XDG_STATE_HOME="$work/state"
unset PULSE_SERVER DBUS_SESSION_BUS_ADDRESS
pids=()
trap 'for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; rm -rf "$work"' EXIT

# WirePlumber ohne Hardware (siehe test_linux_sender.sh)
mkdir -p "$work/conf/wireplumber/wireplumber.conf.d"
cat >"$work/conf/wireplumber/wireplumber.conf.d/90-test.conf" <<'CONF'
wireplumber.profiles = { main = {
  monitor.alsa = disabled, monitor.alsa-midi = disabled, monitor.bluez = disabled, monitor.bluez-midi = disabled
  monitor.libcamera = disabled, monitor.v4l2 = disabled, support.dbus = disabled, support.logind = disabled
  support.portal-permissionstore = disabled, support.reserve-device = disabled
} }
CONF
pipewire -c /usr/share/pipewire/pipewire.conf >/dev/null 2>&1 & pids+=($!)
sleep 1
wireplumber >/dev/null 2>&1 & pids+=($!)
sleep 1

python3 - "$root/plugin/skyaudio/bin/skyaudio-send" "$work" <<'PY'
import math, socket, struct, subprocess, sys, time
sender_path, work = sys.argv[1:]
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(("127.0.0.1", 0)); sock.settimeout(0.1)
port = sock.getsockname()[1]
log = open(f"{work}/sender.log", "w+")
sender = subprocess.Popen([sender_path, "--port", str(port), "--description", "Test"],
                          stdin=subprocess.PIPE, stdout=log, stderr=log, text=True)
time.sleep(0.5)
sender.stdin.write("host 127.0.0.1\n"); sender.stdin.flush()
# 2 s Sinus mit 1 kHz
with open(f"{work}/tone.raw", "wb") as tone:
    for n in range(96000):
        v = int(16000 * math.sin(2 * math.pi * n / 48)); tone.write(struct.pack("<hh", v, v))

def count(seconds, answer=True):
    """Empfängt so lange und zählt Pakete; antwortet wie das Gerät jede Sekunde mit SKYF, solange Ton kommt."""
    packets, last, end = 0, 0.0, time.time() + seconds
    while time.time() < end:
        try: data, source = sock.recvfrom(2048)
        except TimeoutError: continue
        packets += 1
        if answer and time.time() - last > 1:
            last = time.time()
            # Aufbau: Kennung, Version, Paketfaktor, Reserve, Bittiefe, Sendernummer (aus dem Audiokopf)
            sock.sendto(b"SKYF" + bytes([1, 1, 0, 24]) + data[12:16], source)
    return packets

def play():
    return subprocess.Popen(["pw-cat", "--playback", "--raw", "--target", "skyaudio_sink", "--rate", "48000",
                             "--channels", "2", "--format", "s16", f"{work}/tone.raw"])
# Stummer, aber offener Stream über die ganze Laufzeit (wie ein Browser-Tab): Ohne ihn liefert PipeWire gar nichts.
open(f"{work}/silence.raw", "wb").write(bytes(192000 * 60))
quiet = subprocess.Popen(["pw-cat", "--playback", "--raw", "--target", "skyaudio_sink", "--rate", "48000",
                          "--channels", "2", "--format", "s16", f"{work}/silence.raw"])
start = count(2)
count(3); silent = count(8)
player = play(); tone = count(2); player.wait()
count(4); silent_again = count(6)
log.flush(); falsely_down = "link down" in open(log.name).read()
# Echter Ausfall: Gerät antwortet erst, dann mitten im Ton nicht mehr. Danach muss "link up" trotz Stille kommen.
data = open(f"{work}/tone.raw", "rb").read()
open(f"{work}/tone.raw", "wb").write(data * 4)
player = play(); count(2); count(7, answer=False)
lost = "link down" in open(log.name).read()
player.wait(); count(5, answer=False); count(3)
recovered = "link up" in open(log.name).read()
count(1); after = count(3)
quiet.terminate()
sender.stdin.write("quit\n"); sender.stdin.flush(); sender.wait(5)
print(f"Pakete: Beginn {start}, Stille {silent}, Ton {tone}, wieder Stille {silent_again}, nach Ausfall {after}")
checks = {"sendet am Anfang": start > 100, "Stille: nichts gesendet": silent == 0, "Ton kommt sofort": tone > 400,
          "danach wieder still": silent_again == 0, "kein falsches link down": not falsely_down,
          "echter Ausfall erkannt": lost, "link up trotz Stille": recovered, "nach Ausfall wieder still": after == 0}
for name, ok in checks.items(): print("OK    " if ok else "FEHLER", name)
if not all(checks.values()): print(open(log.name).read())
sys.exit(not all(checks.values()))
PY
