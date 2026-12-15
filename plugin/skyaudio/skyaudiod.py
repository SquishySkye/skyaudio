#!/usr/bin/env python3
"""SkyAudio-Dienst für Noctalia: findet Empfänger im Netz und betreibt die PipeWire-Senke.

Aufruf:
  skyaudiod.py daemon              Dienst starten (schreibt Zustands-JSON zeilenweise auf stdout)
  skyaudiod.py enable | disable    Senden ein-/ausschalten
  skyaudiod.py select <IP>         Empfänger wählen
  skyaudiod.py scan                Geräte neu suchen
  skyaudiod.py volume <0-100>      Lautstärke des Empfängers
  skyaudiod.py mute <0|1>          Empfänger stumm schalten
  skyaudiod.py open-web            Weboberfläche des Empfängers öffnen
  skyaudiod.py pause-on-loss <0|1> Bei Verbindungsverlust laufende Videos und Musik pausieren
  skyaudiod.py status | shutdown

Nur Python-Standardbibliothek. Die eigentliche Tonübertragung erledigt bin/skyaudio-send.
"""
import fcntl
import ipaddress
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

RUNTIME_DIR = os.environ.get("XDG_RUNTIME_DIR", "/tmp")
SOCKET_PATH = os.path.join(RUNTIME_DIR, "skyaudio-plugin.sock")
LOCK_PATH = os.path.join(RUNTIME_DIR, "skyaudio-plugin.lock")
CONFIG_PATH = os.path.expanduser(
    os.path.join(os.environ.get("XDG_CONFIG_HOME", "~/.config"), "skyaudio", "config.json")
)
SENDER_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "bin", "skyaudio-send")

UDP_PORT = int(os.environ.get("SKYAUDIO_PORT", "7355"))
HTTP_PORT = int(os.environ.get("SKYAUDIO_HTTP_PORT", "80"))
SINK_NAME = "skyaudio_sink"
MAGIC_QUERY = struct.pack("<I", 0x51594B53)
MAGIC_REPLY = struct.pack("<I", 0x52594B53)
HOTSPOT_ADDRESS = "192.168.4.1"

TICK_SECONDS = 1.0
POLL_SECONDS = 2.0
# Ohne Ton und ohne Bedienung nur alle 30 s nachfragen: Jede Anfrage weckt einen Akku-Empfänger aus dem
# Leichtschlaf (gemessen hielt die 2-s-Abfrage seinen Funk einen guten Teil der Ruhezeit wach).
IDLE_POLL_SECONDS = 30.0
BUSY_AFTER_COMMAND_SECONDS = 60.0  # nach einer Bedienung (Panel, Lautstärke) so lange wieder schnell
AUTO_SCAN_SECONDS = 30.0
HEARTBEAT_SECONDS = 5.0
OFFLINE_RESTORE_SECONDS = 10.0  # So lange darf das Gerät fehlen, bevor der alte Ausgang zurückkommt
# Akku-Empfänger schlafen zwischen kurzen Wachphasen (Weckabstand meldet er in power.sleepLog.nextIntervalS).
# So lange nach dem letzten Kontakt gilt er als "schläft" statt "weg": Ziel und Ausgang bleiben, damit er beim
# nächsten Aufwachen den Ton bekommt und wach bleibt. Drei Abstände, weil eine Abfrage eine Wachphase verpassen kann.
SLEEP_MISSED_WAKES = 3
SLEEP_GRACE_SECONDS = 30.0

# MPRIS-Player, die nicht auf diesem PC spielen und darum nie pausiert werden: KDE Connect spiegelt die Player des
# Handys hierher. Pausieren hieße, die Musik am Handy anzuhalten, obwohl nur der PC-Empfänger weg ist.
FOREIGN_PLAYERS = ("org.mpris.MediaPlayer2.kdeconnect", "org.mpris.MediaPlayer2.playerctld")


def gdbus(*args: str) -> str:
    """Ein gdbus-Aufruf auf dem Sitzungsbus; leer bei Fehlern (Player beendet, kein Bus)."""
    try:
        return subprocess.run(["gdbus", "call", "--session", *args], capture_output=True, text=True, timeout=2).stdout
    except (OSError, subprocess.SubprocessError):
        return ""


def pause_playing_media() -> list[str]:
    """Pausiert alle gerade spielenden MPRIS-Player dieses PCs (Browser-Videos, Spotify, mpv …).

    Nur Player mit PlaybackStatus "Playing": Pause ist zwar meist harmlos, manche Player wechseln aber bei Pause auf
    einen gestoppten Titel zurück. Gibt die Namen der pausierten Player zurück (für das Protokoll).
    """
    names = gdbus("--dest", "org.freedesktop.DBus", "--object-path", "/org/freedesktop/DBus",
                  "--method", "org.freedesktop.DBus.ListNames")
    paused = []
    for name in sorted(set(part.strip(" '[](),\n") for part in names.split(","))):
        if not name.startswith("org.mpris.MediaPlayer2.") or name.startswith(FOREIGN_PLAYERS):
            continue
        status = gdbus("--dest", name, "--object-path", "/org/mpris/MediaPlayer2", "--method",
                       "org.freedesktop.DBus.Properties.Get", "org.mpris.MediaPlayer2.Player", "PlaybackStatus")
        if "Playing" not in status:
            continue
        gdbus("--dest", name, "--object-path", "/org/mpris/MediaPlayer2", "--method",
              "org.mpris.MediaPlayer2.Player.Pause")
        paused.append(name)
    return paused


def local_networks() -> list[ipaddress.IPv4Interface]:
    """Alle eigenen IPv4-Netze außer Loopback, sonst würden wir im Docker-Netz o. Ä. nur Zeit verlieren."""
    try:
        output = subprocess.run(["ip", "-j", "-4", "addr"], capture_output=True, text=True, timeout=3).stdout
        interfaces = []
        for link in json.loads(output or "[]"):
            if link.get("ifname", "").startswith(("lo", "docker", "br-", "veth", "virbr")):
                continue
            for info in link.get("addr_info", []):
                interfaces.append(ipaddress.IPv4Interface(f"{info['local']}/{info['prefixlen']}"))
        return interfaces
    except (OSError, ValueError, KeyError, subprocess.SubprocessError):
        return []


def discovery_targets(extra: list[str]) -> list[str]:
    """Adressen für die Suche. Immer das eigene /24 einzeln anschreiben, nie nur per Broadcast.

    Hintergrund: ufw lässt Antworten nur durch, wenn sie zu einer Anfrage an genau diese Adresse gehören.
    Auf Broadcasts gibt es keinen solchen Bezug, die Antwort des ESP würde verworfen. Bei Einzelanfragen
    erkennt die Firewall sie als Rückweg, ohne dass ein Port freigegeben werden muss.
    """
    targets: list[str] = list(extra)
    for interface in local_networks():
        network = ipaddress.ip_network(f"{interface.ip}/24", strict=False)
        # Rückt das Gerät unterwegs per Hotspot aus, liegt es immer auf dieser festen Adresse.
        if interface.ip in ipaddress.ip_network("192.168.4.0/24"):
            targets.insert(0, HOTSPOT_ADDRESS)
        targets.extend(str(host) for host in network.hosts() if host != interface.ip)
    seen = set()
    return [t for t in targets if not (t in seen or seen.add(t))]


def discover(extra: list[str], wait_seconds: float = 1.2) -> list[dict]:
    """Fragt alle Adressen an und sammelt die Antworten der Empfänger."""
    found: dict[str, dict] = {}
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        # Nicht blockierend: Das Einsammeln zwischendurch darf das Verschicken nicht ausbremsen.
        sock.setblocking(False)

        def collect() -> None:
            try:
                while True:
                    data, source = sock.recvfrom(1024)
                    if not data.startswith(MAGIC_REPLY):
                        continue
                    try:
                        info = json.loads(data[len(MAGIC_REPLY):].decode())
                    except ValueError:
                        continue
                    info["ip"] = source[0]
                    found[source[0]] = info
            except OSError:
                pass

        for index, target in enumerate(discovery_targets(extra)):
            try:
                sock.sendto(MAGIC_QUERY, (target, UDP_PORT))
            except OSError:
                continue
            # Sanft verteilen: 254 Pakete auf einmal würden das WLAN für einen Moment fluten.
            if index % 16 == 15:
                time.sleep(0.01)
                collect()

        deadline = time.monotonic() + wait_seconds
        while time.monotonic() < deadline:
            collect()
            time.sleep(0.02)
    return sorted(found.values(), key=lambda device: str(device.get("name", "")))


def http_json(host: str, path: str, body: dict | None = None, timeout: float = 1.5) -> dict:
    """GET oder POST an die API des Empfängers."""
    data = None if body is None else json.dumps(body).encode()
    request = urllib.request.Request(f"http://{host}:{HTTP_PORT}{path}", data=data)
    request.add_header("X-SkyAudio", "1")
    if data is not None:
        request.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(request, timeout=timeout) as response:
        return json.load(response)


def default_sink() -> str:
    try:
        return subprocess.run(["pactl", "get-default-sink"], capture_output=True, text=True, timeout=3).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def set_default_sink(name: str) -> bool:
    try:
        return subprocess.run(["pactl", "set-default-sink", name], capture_output=True, timeout=3).returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


class Service:
    def __init__(self) -> None:
        self.lock = threading.RLock()
        self.stop = threading.Event()
        self.scan_requested = threading.Event()
        self.state_changed = threading.Event()
        # audio_key: Passwort für die Ton-Verschlüsselung, muss zum Empfänger passen (leer = offen).
        # hires: Senke mit 96 kHz statt 48 kHz (Hi-Res, verlustfrei bis 24 Bit). Nur sinnvoll mit Empfängern,
        # die 96 kHz melden ("maxRate" in der Suche); sonst schickt der Dienst trotzdem 48 kHz.
        self.config = {"enabled": False, "host": "", "bits": 16, "rate": 48000, "previous_sink": "", "audio_key": "",
                       "pause_on_loss": True, "hires": False}
        self.load_config()

        self.found: list[dict] = []
        self.scanning = False
        self.device: dict | None = None     # letzte Antwort von /api/status
        self.last_seen = 0.0
        self.sleep_interval = 0.0           # zuletzt gemeldeter Weckabstand in s; 0 = Gerät schläft nicht
        self.last_command = 0.0             # letzte Bedienung (monotonic): danach eine Weile schnell abfragen
        self.problem = ""

        self.sender: subprocess.Popen | None = None
        self.sender_target = ""
        self.sender_cipher = ""             # zuletzt an den Sender gemeldetes Verfahren (aes-gcm / chacha20)
        self.sender_rate = 0                # Abtastrate der laufenden Senke
        self.we_own_default = False         # Wir haben auf SkyAudio umgestellt und merken uns, was vorher war

    # --- Einstellungen ---
    def load_config(self) -> None:
        try:
            with open(CONFIG_PATH, encoding="utf-8") as file:
                self.config.update(json.load(file))
        except (OSError, ValueError):
            pass

    def save_config(self) -> None:
        os.makedirs(os.path.dirname(CONFIG_PATH), exist_ok=True)
        temporary = CONFIG_PATH + ".tmp"
        # Nur für den Nutzer lesbar: Die Datei enthält das Audio-Passwort.
        descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as file:
            json.dump(self.config, file, indent=2)
        os.replace(temporary, CONFIG_PATH)

    # --- Senke ---
    def ensure_sender(self) -> None:
        if self.sender is not None and self.sender.poll() is None:
            return
        if not os.access(SENDER_PATH, os.X_OK):
            self.problem = "Sender fehlt. Bitte im Projekt ./install.sh ausführen."
            return
        self.sender = subprocess.Popen(
            # Immer 32 Bit als Obergrenze: Wie viel tatsächlich geht, sagt der Empfänger (Funk und Einstellung
            # "Höchstens" in seiner Weboberfläche). Der alte Wert "bits" aus der Konfiguration gilt nicht mehr.
            [SENDER_PATH, "--port", str(UDP_PORT), "--rate", str(self.wanted_rate()), "--bits", "32"],
            # stdout liefert die Meldungen des Verbindungswächters ("link down" / "link up").
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        )
        self.sender_target = ""
        self.sender_cipher = ""
        self.sender_rate = self.wanted_rate()
        self.problem = ""
        self.send_key_to_sender()
        threading.Thread(target=self.read_sender_events, args=(self.sender,), daemon=True).start()

    def read_sender_events(self, sender: subprocess.Popen) -> None:
        """Liest die Meldungen eines Sender-Prozesses, bis er endet."""
        for line in sender.stdout:
            if line.strip() == "link down":
                self.on_link_lost()
            elif line.strip() == "pause":
                self.on_pause_request()

    def on_pause_request(self) -> None:
        """Der Empfänger spielt ein anderes Gerät mit Vorrang und bittet um Pause (Einstellung "pausieren")."""
        if default_sink() != SINK_NAME:
            return  # Ton geht gerade gar nicht zum Empfänger: hier nichts anhalten
        paused = pause_playing_media()
        print("skyaudiod: Empfänger bittet um Pause, pausiert: " + (", ".join(paused) or "nichts"), file=sys.stderr, flush=True)

    def on_link_lost(self) -> None:
        """Empfänger antwortet nicht mehr, obwohl Ton läuft: Videos und Musik anhalten wie beim Kopfhörer-Abziehen.

        Nur wenn der Systemton gerade wirklich auf SkyAudio geht. Wer selbst auf einen anderen Ausgang gewechselt
        hat, hört dort weiter, und dort soll nichts pausieren.
        """
        with self.lock:
            wanted = self.config.get("pause_on_loss", True) and self.config["enabled"]
        if not wanted or default_sink() != SINK_NAME:
            return
        paused = pause_playing_media()
        print("skyaudiod: Verbindung verloren, pausiert: " + (", ".join(paused) or "nichts"),
              file=sys.stderr, flush=True)

    def send_key_to_sender(self) -> None:
        # Über stdin statt als Argument: Befehlszeilen kann jeder Nutzer per ps mitlesen.
        if self.sender is None or self.sender.poll() is not None:
            return
        try:
            self.sender.stdin.write(f"key {self.config.get('audio_key') or '-'}\n")
            self.sender.stdin.flush()
        except OSError:
            pass

    def device_info(self, host: str) -> dict:
        """Antwort des Empfängers auf die Suche (Fähigkeiten wie "ciphers", "maxRate"), leer wenn unbekannt."""
        for found in self.found:
            if found.get("ip") == host:
                return found
        return {}

    def wanted_rate(self) -> int:
        """96 kHz bei Hi-Res, wenn der Empfänger es kann (oder noch unbekannt ist), sonst 48 kHz."""
        if not self.config.get("hires"):
            return 48000
        max_rate = self.device_info(self.config.get("host", "")).get("maxRate")
        return 96000 if max_rate is None or int(max_rate) >= 96000 else 48000

    def update_sender_cipher(self, host: str) -> None:
        """ChaCha20 (SKYX), wenn der Empfänger es meldet: auf dem ESP ~3× schneller zu entschlüsseln als AES-GCM,
        nötig für Hi-Res. Ältere Firmware bekommt weiter AES-GCM."""
        if self.sender is None or self.sender.poll() is not None:
            return
        wanted = "chacha20" if "chacha20" in (self.device_info(host).get("ciphers") or []) else "aes-gcm"
        if wanted == self.sender_cipher:
            return
        try:
            self.sender.stdin.write(f"cipher {wanted}\n")
            self.sender.stdin.flush()
            self.sender_cipher = wanted
        except OSError:
            pass

    def set_sender_target(self, host: str) -> None:
        if self.sender is None or self.sender.poll() is not None or self.sender_target == host:
            return
        try:
            self.sender.stdin.write(f"host {host or '-'}\n")
            self.sender.stdin.flush()
            self.sender_target = host
        except OSError:
            pass

    def stop_sender(self) -> None:
        if self.sender is None:
            return
        try:
            self.sender.stdin.write("quit\n")
            self.sender.stdin.flush()
            self.sender.wait(timeout=2)
        except (OSError, subprocess.SubprocessError):
            self.sender.kill()
            self.sender.wait()
        self.sender = None
        self.sender_target = ""

    def take_default_sink(self) -> None:
        """Stellt den System-Ausgang einmal auf SkyAudio um. Wechselt der Nutzer danach selbst, bleibt es dabei."""
        if self.we_own_default:
            return
        current = default_sink()
        if current == SINK_NAME:
            self.we_own_default = True
            return
        if set_default_sink(SINK_NAME):
            self.config["previous_sink"] = current
            self.save_config()
            self.we_own_default = True

    def release_default_sink(self) -> None:
        """Gibt den alten Ausgang zurück, aber nur, wenn noch SkyAudio eingestellt ist."""
        if not self.we_own_default:
            return
        self.we_own_default = False
        previous = self.config.get("previous_sink", "")
        if previous and default_sink() == SINK_NAME:
            set_default_sink(previous)

    def restart_sender_keeping_output(self) -> None:
        """Neue Abtastrate heißt neue Senke. War SkyAudio der Systemausgang, ist es danach wieder einer."""
        was_default = default_sink() == SINK_NAME
        self.stop_sender()
        self.ensure_sender()
        if not was_default:
            return
        for _ in range(30):  # bis PipeWire die neue Senke kennt (meist < 1 s)
            if set_default_sink(SINK_NAME):
                return
            time.sleep(0.1)

    # --- Zustand ---
    def apply_state(self) -> None:
        """Bringt Senke und Standard-Ausgang in Einklang mit Schalter und Erreichbarkeit."""
        with self.lock:
            enabled = self.config["enabled"]
            host = self.config["host"]
            reachable = self.device is not None
            asleep = self.device_asleep()

            if not enabled:
                self.release_default_sink()
                self.stop_sender()
                return

            if self.sender is not None and self.sender_rate != self.wanted_rate():
                self.restart_sender_keeping_output()
            self.ensure_sender()
            self.update_sender_cipher(host)  # vor dem Ziel: das erste Paket geht schon mit dem richtigen Verfahren
            # Schlafendes Gerät: weiter hinschicken, damit es beim Aufwachen Ton hört und wach bleibt.
            self.set_sender_target(host if reachable or asleep else "")
            if reachable or asleep:
                self.take_default_sink()
            elif time.monotonic() - self.last_seen > OFFLINE_RESTORE_SECONDS:
                # Gerät weg: Ton zurück auf den alten Ausgang, statt ihn ins Leere zu schicken.
                self.release_default_sink()

    def poll_device(self) -> None:
        host = self.config["host"]
        if not host:
            self.device = None
            self.sleep_interval = 0.0  # kein Gerät, also auch keins, das schläft
            return
        try:
            status = http_json(host, "/api/status")
            # Lautstärke für die Anzeige in Prozent
            status["volume"] = round(float(status.get("volume", 0)) * 100)
            self.device = status
            self.last_seen = time.monotonic()
            # Weckabstand merken: Ohne Angabe (ältere Firmware, Netzteil-Betrieb ohne Schlaf) gilt Wegsein als weg.
            sleep_log = (status.get("power") or {}).get("sleepLog") or {}
            self.sleep_interval = float(sleep_log.get("nextIntervalS") or 0)
        except (OSError, ValueError, urllib.error.URLError):
            self.device = None

    def device_asleep(self) -> bool:
        """Gerät gerade nicht erreichbar, schläft aber vermutlich nur (Akku) und wacht bald von selbst auf."""
        if self.device is not None or self.sleep_interval <= 0 or self.last_seen <= 0:
            return False
        limit = self.sleep_interval * SLEEP_MISSED_WAKES + SLEEP_GRACE_SECONDS
        return time.monotonic() - self.last_seen < limit

    def run_scan(self) -> None:
        self.scanning = True
        self.state_changed.set()
        extra = [self.config["host"]] if self.config["host"] else []
        found = discover(extra)
        with self.lock:
            self.found = found
            self.scanning = False
            # Kein Gerät gewählt und genau eins gefunden: Das ist offensichtlich das richtige.
            if not self.config["host"] and len(found) == 1:
                self.config["host"] = found[0]["ip"]
                self.save_config()
        self.state_changed.set()

    def key_problem(self) -> str:
        # Häufigster Fehler nach dem Einschalten der Verschlüsselung: Passwort fehlt oder ist vertippt.
        stream = (self.device or {}).get("stream") or {}
        if stream.get("encrypted") and not self.config.get("audio_key") and self.config["enabled"]:
            return "Der Empfänger verlangt ein Audio-Passwort. Bitte unten eintragen."
        return ""

    def snapshot(self) -> dict:
        with self.lock:
            return {
                "type": "snapshot",
                "enabled": self.config["enabled"],
                "host": self.config["host"],
                "reachable": self.device is not None,
                "asleep": self.device_asleep(),  # schläft (Akku), Ton geht trotzdem hin und weckt es
                "sleepIntervalS": round(self.sleep_interval),
                "device": self.device,
                "found": self.found,
                "scanning": self.scanning,
                "problem": self.problem or self.key_problem(),
                "keySet": bool(self.config.get("audio_key")),
                "pauseOnLoss": bool(self.config.get("pause_on_loss", True)),
                "hires": bool(self.config.get("hires", False)),
                "senderRate": self.sender_rate,
                "cipher": self.sender_cipher,
            }

    # --- Schleifen ---
    def control_loop(self) -> None:
        last_poll = 0.0
        while not self.stop.is_set():
            now = time.monotonic()
            if now - last_poll >= self.poll_interval(now):
                last_poll = now
                self.poll_device()
            self.apply_state()
            self.state_changed.set()
            self.stop.wait(TICK_SECONDS)

    def poll_interval(self, now: float) -> float:
        """Schnell (2 s), solange Ton läuft, gerade bedient wurde oder das Gerät fehlt; sonst selten."""
        if now - self.last_command < BUSY_AFTER_COMMAND_SECONDS or self.device is None:
            return POLL_SECONDS
        stream = (self.device.get("stream") or {}).get("state", "idle")
        return POLL_SECONDS if stream != "idle" else IDLE_POLL_SECONDS

    def scan_loop(self) -> None:
        self.scan_requested.set()  # Beim Start einmal suchen
        last_scan = 0.0
        while not self.stop.is_set():
            auto_due = self.device is None and time.monotonic() - last_scan >= AUTO_SCAN_SECONDS
            if self.scan_requested.is_set() or auto_due:
                self.scan_requested.clear()
                last_scan = time.monotonic()
                self.run_scan()
            self.stop.wait(0.5)

    def writer_loop(self) -> None:
        last_text = ""
        last_write = 0.0
        while not self.stop.is_set():
            self.state_changed.wait(HEARTBEAT_SECONDS)
            self.state_changed.clear()
            text = json.dumps(self.snapshot(), ensure_ascii=False, separators=(",", ":"))
            now = time.monotonic()
            if text != last_text or now - last_write >= HEARTBEAT_SECONDS:
                try:
                    print(text, flush=True)
                except OSError:
                    # Noctalia liest nicht mehr: Sie wurde beendet, also beenden wir uns auch.
                    self.stop.set()
                    return
                last_text = text
                last_write = now

    # --- Befehle ---
    def command(self, name: str, args: list[str]) -> dict:
        if name != "status":  # reines Abfragen ist keine Bedienung
            self.last_command = time.monotonic()  # Bedienung: Zustand eine Weile wieder schnell abfragen
        if name == "status":
            return {"ok": True, **self.snapshot()}
        if name == "shutdown":
            self.stop.set()
            return {"ok": True}
        if name == "scan":
            self.scan_requested.set()
            return {"ok": True}
        if name in ("enable", "disable"):
            with self.lock:
                self.config["enabled"] = name == "enable"
                self.save_config()
            self.apply_state()
            self.state_changed.set()
            return {"ok": True}
        if name == "select":
            host = args[0].strip()
            try:
                ipaddress.IPv4Address(host)
            except ValueError:
                try:
                    host = socket.gethostbyname(host)
                except OSError:
                    return {"ok": False, "error": f"Adresse „{args[0]}“ nicht gefunden"}
            with self.lock:
                self.config["host"] = host
                self.save_config()
            self.sender_target = ""
            self.poll_device()
            self.apply_state()
            self.state_changed.set()
            return {"ok": True}
        if name in ("volume", "mute"):
            host = self.config["host"]
            if not host:
                return {"ok": False, "error": "Kein Gerät gewählt"}
            body = {"volume": max(0, min(100, float(args[0]))) / 100} if name == "volume" else {"muted": args[0] == "1"}
            try:
                http_json(host, "/api/volume", body)
            except (OSError, ValueError, urllib.error.URLError):
                return {"ok": False, "error": "Gerät nicht erreichbar"}
            with self.lock:
                if self.device is not None:
                    if name == "volume":
                        self.device["volume"] = round(body["volume"] * 100)
                    else:
                        self.device["muted"] = body["muted"]
            self.state_changed.set()
            return {"ok": True}
        if name == "set-key":
            key = args[0] if args else ""
            if key and len(key) < 8:
                return {"ok": False, "error": "Das Audio-Passwort braucht mindestens 8 Zeichen"}
            with self.lock:
                self.config["audio_key"] = key
                self.save_config()
                self.send_key_to_sender()
            self.state_changed.set()
            return {"ok": True}
        if name == "pause-on-loss":
            with self.lock:
                self.config["pause_on_loss"] = bool(args) and args[0] == "1"
                self.save_config()
            self.state_changed.set()
            return {"ok": True}
        if name == "hires":
            # Wirkt beim nächsten Durchlauf von apply_state: Senke wird mit der neuen Rate neu angelegt.
            with self.lock:
                self.config["hires"] = bool(args) and args[0] == "1"
                self.save_config()
            self.state_changed.set()
            return {"ok": True}
        if name == "open-web":
            if not self.config["host"]:
                return {"ok": False, "error": "Kein Gerät gewählt"}
            subprocess.Popen(["xdg-open", f"http://{self.config['host']}/"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            return {"ok": True}
        return {"ok": False, "error": f"Unbekannter Befehl: {name}"}

    def shutdown(self) -> None:
        # Der Ausgang geht zurück, der Schalter bleibt gespeichert. Beim nächsten Start läuft es wieder an.
        with self.lock:
            self.release_default_sink()
            self.stop_sender()


def send_command(command: dict) -> dict:
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(6)
            client.connect(SOCKET_PATH)
            client.sendall(json.dumps(command).encode() + b"\n")
            data = b""
            while not data.endswith(b"\n"):
                chunk = client.recv(65536)
                if not chunk:
                    break
                data += chunk
        return json.loads(data or b"{}")
    except (OSError, ValueError):
        return {"ok": False, "error": "SkyAudio-Dienst läuft nicht"}


def daemon_main() -> int:
    # Nur ein Dienst gleichzeitig. Ein neuer bittet den alten zu gehen, sonst würden sich zwei
    # Instanzen gegenseitig die Senke und den Standard-Ausgang wegnehmen.
    lock_file = open(LOCK_PATH, "w")  # noqa: SIM115 (bleibt absichtlich bis zum Prozessende offen)
    try:
        fcntl.flock(lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        send_command({"cmd": "shutdown"})
        fcntl.flock(lock_file, fcntl.LOCK_EX)

    try:
        os.unlink(SOCKET_PATH)
    except FileNotFoundError:
        pass

    service = Service()

    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(SOCKET_PATH)
    os.chmod(SOCKET_PATH, 0o600)
    server.listen(8)
    server.settimeout(1.0)

    def serve_client(connection: socket.socket) -> None:
        with connection:
            try:
                connection.settimeout(5)
                data = b""
                while not data.endswith(b"\n"):
                    chunk = connection.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                request = json.loads(data or b"{}")
                reply = service.command(str(request.get("cmd", "")), [str(a) for a in request.get("args", [])])
            except (ValueError, IndexError, TypeError) as error:
                reply = {"ok": False, "error": f"Ungültiger Befehl: {error}"}
            except OSError:
                return
            try:
                connection.sendall(json.dumps(reply, ensure_ascii=False).encode() + b"\n")
            except OSError:
                pass

    for loop in (service.control_loop, service.scan_loop, service.writer_loop):
        threading.Thread(target=loop, daemon=True).start()

    try:
        while not service.stop.is_set():
            try:
                connection, _ = server.accept()
            except socket.timeout:
                continue
            threading.Thread(target=serve_client, args=(connection,), daemon=True).start()
    except KeyboardInterrupt:
        pass
    finally:
        service.stop.set()
        service.shutdown()
        server.close()
        try:
            os.unlink(SOCKET_PATH)
        except FileNotFoundError:
            pass
    return 0


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    if sys.argv[1] == "daemon":
        return daemon_main()
    reply = send_command({"cmd": sys.argv[1], "args": sys.argv[2:]})
    print(json.dumps(reply, ensure_ascii=False))
    return 0 if reply.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
