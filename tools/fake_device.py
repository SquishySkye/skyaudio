#!/usr/bin/env python3
"""Attrappe der ESP-HTTP-API für Tests von Weboberfläche und Plugin ohne Hardware.

Liefert firmware/web/index.html aus und merkt sich Einstellungen wie das echte Gerät.
  fake_device.py [--port 8080] [--udp 7355]

Mit --udp beantwortet sie zusätzlich die Geräte-Suche der Sender.
"""
import argparse
import json
import math
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PAGE = Path(__file__).resolve().parent.parent / "firmware" / "web" / "index.html"
MAGIC_QUERY = struct.pack("<I", 0x51594B53)
MAGIC_REPLY = struct.pack("<I", 0x52594B53)

config = {
    "name": "Küche",
    "hostname": "skyaudio",
    "volume": 0.6,
    "muted": False,
    "balance": 0,
    "mono": False,
    "swap": False,
    "limiter": True,
    "autoLatency": True,
    "latencyMs": 20,
    "surround": False,
    "adaptivePackets": True,
    "linkPriority": 1,
    "maxBits": 32,
    "ecoIdle": True,
    "ledMode": 1,  # Status-LED: 0 aus, 1 nur ohne Verbindung, 2 immer
    # Mehrere Geräte: Modus 2 = andere stumm, Vorranggerät, Überblendzeit, gemerkte Geräte mit Lautstärke
    "rooms": {"members": ["192.168.2.162"], "delayMs": 150, "groupId": 12345},
    "mix": {"mode": 2, "priority": "", "fadeMs": 400,
            "devices": [{"id": "a1b2c3d4e5f60718", "name": "Arbeits-PC", "volume": 0.8},
                        {"id": "0f1e2d3c4b5a6978", "name": "Laptop", "volume": 1.0}]},
    "sleepNoLinkMin": 5,
    "surroundRoom": 0.3,
    "eq": {"on": True, "preamp": 0, "bands": [4, 3, 1, 0, 0, 0, 0, 1, 2, 3]},
    "eqPresets": [{"name": "Küche abends", "bands": [2, 1, 0, 0, 0, 0, 0, 0, 1, 1]}],
    "wifi": {"apSsid": "SkyAudio-A1B2", "apChannel": 6, "forceAp": False, "apWithSta": True, "txPower": 20,
             "apDefaultPassword": True, "networks": ["Heimnetz", "Handy-Hotspot"]},
    "pins": {"bck": 4, "lrck": 5, "dout": 6, "mclk": -1, "mute": -1, "led": 48},
    "webPasswordSet": False,
}
started = time.time()
log: list[tuple[str, dict]] = []


def status() -> dict:
    wave = 0.5 + 0.4 * math.sin(time.time() * 2)
    return {
        "name": config["name"], "hostname": config["hostname"], "volume": config["volume"], "muted": config["muted"],
        "firmware": "1.0.0-fake", "uptimeS": int(time.time() - started) + 3725, "heapFree": 182000, "psram": True,
        "maxLatencyMs": 917, "dspLoad": 33.0, "dspLoadPeak": 46.5,
        "battery": {"present": True, "volts": 3.87, "percent": 61, "fullOrCharging": False},
        "power": {"eco": False, "cpuMhz": 240},
        "maxSources": 4,
        "room": {"available": True, "mode": "leader", "delayMs": config["rooms"]["delayMs"],
                 "members": [{"ip": ip, "synced": True, "errorUs": 180} for ip in config["rooms"]["members"]]},
        "sources": [
            {"id": "a1b2c3d4e5f60718", "name": "Arbeits-PC", "state": "playing", "rate": 48000, "bits": 24, "level": wave,
             "gain": 0.0, "role": "stumm", "fillMs": 31.0, "underruns": 0},
            {"id": "9988776655443322", "name": "Pixel von Sky", "state": "playing", "rate": 48000, "bits": 16, "level": 0.4,
             "gain": 1.0, "role": "vorrang", "fillMs": 42.0, "underruns": 1},
        ],
        "wifi": {"mode": "sta", "ip": "192.168.2.77", "ssid": "Heimnetz", "rssi": -58, "channel": 6, "apActive": False},
        "stream": {"state": "playing", "rate": 48000, "bits": 16, "sender": 1234, "packets": int(time.time() * 200) % 10**8,
                   "bytes": int(time.time() * 196000) % 2**31, "late": 2, "rejected": 0, "malformed": 0, "concealedFrames": 480,
                   "underruns": 0, "resyncs": 0, "linkLevel": 1, "packMultiplier": 2, "maxBits": 24, "fillMs": 78.2, "targetMs": config["latencyMs"], "clockPpm": 41.0,
                   "peakL": wave, "peakR": wave * 0.8},
    }


def merge(target: dict, changes: dict) -> None:
    for key, value in changes.items():
        if isinstance(value, dict) and isinstance(target.get(key), dict):
            merge(target[key], value)
        else:
            target[key] = value


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_args) -> None:
        pass

    def reply(self, body: dict, code: int = 200) -> None:
        data = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self) -> None:
        if self.path == "/":
            data = PAGE.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        elif self.path == "/api/status":
            self.reply(status())
        elif self.path == "/api/rooms/scan":
            # Andere Empfänger im Netz (Karte "Räume")
            self.reply({"found": [{"ip": "192.168.2.162", "name": "Wohnzimmer"}, {"ip": "192.168.2.170", "name": "Bad"}]})
        elif self.path == "/api/config":
            self.reply(config)
        elif self.path == "/api/wifi/scan":
            self.reply({"running": False, "networks": [
                {"ssid": "Heimnetz", "rssi": -58, "channel": 6, "secure": True, "known": True},
                {"ssid": "Nachbar <b>WLAN</b>", "rssi": -80, "channel": 11, "secure": False, "known": False},
            ]})
        else:
            self.reply({"ok": False, "error": "Unbekannte Route"}, 404)

    def do_POST(self) -> None:
        if not self.headers.get("X-SkyAudio"):
            self.reply({"ok": False, "error": "Header X-SkyAudio fehlt"}, 403)
            return
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length)
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        log.append((self.path, body))
        if self.path in ("/api/config", "/api/volume"):
            # "mix": {"device": {...}} legt ein gemerktes Gerät an oder ändert es (wie die Firmware)
            device = (body.get("mix") or {}).pop("device", None)
            merge(config, body)
            if device:
                devices = config["mix"]["devices"]
                known = next((d for d in devices if d["id"] == device["id"]), None)
                if known is None:
                    devices.append(device)
                else:
                    known.update(device)
        elif self.path == "/api/wifi/add":
            if body["ssid"] not in config["wifi"]["networks"]:
                config["wifi"]["networks"].append(body["ssid"])
        elif self.path == "/api/wifi/remove":
            config["wifi"]["networks"].remove(body["ssid"])
        self.reply({"ok": True})


def udp_responder(port: int) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", port))
    while True:
        data, source = sock.recvfrom(2048)
        if data.startswith(MAGIC_QUERY):
            reply = json.dumps({"name": config["name"], "hostname": "skyaudio", "id": "A1B2", "http": 80,
                                "audio": port, "protocol": 1, "firmware": "fake"}).encode()
            sock.sendto(MAGIC_REPLY + reply, source)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--udp", type=int, default=0)
    args = parser.parse_args()
    if args.udp:
        threading.Thread(target=udp_responder, args=(args.udp,), daemon=True).start()
    ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()


if __name__ == "__main__":
    main()
