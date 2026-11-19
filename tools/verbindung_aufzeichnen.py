#!/usr/bin/env python3
"""Zeichnet die WLAN-Verbindung des SkyAudio-Empfängers auf (z. B. beim Herumgehen mit dem Gerät).

Alle 0,5 s: /api/status abfragen (Signal, Kanal, Puffer, Aussetzer, Paketzähler) + Antwortzeit messen.
Parallel ICMP-Ping alle 0,2 s (Verlust und Laufzeit). Ergebnis als CSV, Zusammenfassung mit
  verbindung_aufzeichnen.py auswerten DATEI.csv

  verbindung_aufzeichnen.py [--host 192.168.2.161] [--minuten 20] [--datei pfad.csv]
"""

import argparse
import csv
import json
import re
import subprocess
import sys
import threading
import time
import urllib.request

FIELDS = ["zeit", "sek", "erreichbar", "http_ms", "ping_ms", "ping_verlust", "rssi", "kanal",
          "zustand", "pakete_neu", "zu_spaet", "aussetzer_neu", "verdeckt_neu", "resyncs_neu",
          "puffer_ms", "ziel_ms", "dsp_last"]


class Pinger(threading.Thread):
    """Ping alle 0,2 s; merkt sich Laufzeiten und Verluste seit der letzten Abholung."""

    def __init__(self, host):
        super().__init__(daemon=True)
        self.host = host
        self.lock = threading.Lock()
        self.times, self.lost = [], 0

    def run(self):
        proc = subprocess.Popen(["ping", "-n", "-i", "0.2", "-W", "1", "-O", self.host],
                                stdout=subprocess.PIPE, text=True)
        for line in proc.stdout:
            m = re.search(r"time=([\d.]+)", line)
            with self.lock:
                if m:
                    self.times.append(float(m.group(1)))
                elif "no answer" in line:
                    self.lost += 1

    def take(self):
        with self.lock:
            times, lost = self.times, self.lost
            self.times, self.lost = [], 0
        return (max(times) if times else None), lost


def record(args):
    pinger = Pinger(args.host)
    pinger.start()
    previous = None
    start = time.time()
    end = start + args.minuten * 60
    with open(args.datei, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=FIELDS)
        writer.writeheader()
        while time.time() < end:
            tick = time.time()
            row = {"zeit": time.strftime("%H:%M:%S"), "sek": round(tick - start, 1)}
            try:
                t0 = time.monotonic()
                with urllib.request.urlopen(f"http://{args.host}/api/status", timeout=2) as r:
                    status = json.load(r)
                row["http_ms"] = round((time.monotonic() - t0) * 1000, 1)
                row["erreichbar"] = 1
                wifi, stream = status.get("wifi", {}), status.get("stream", {})
                row.update(rssi=wifi.get("rssi"), kanal=wifi.get("channel"), zustand=stream.get("state"),
                           zu_spaet=stream.get("late"), puffer_ms=round(stream.get("fillMs", 0), 1),
                           ziel_ms=stream.get("targetMs"), dsp_last=round(status.get("dspLoad", 0), 1))
                # Zähler als Zuwachs seit der letzten Abfrage (Neustart des ESP = Zähler kleiner)
                if previous:
                    for key, col in (("packets", "pakete_neu"), ("underruns", "aussetzer_neu"),
                                     ("concealedFrames", "verdeckt_neu"), ("resyncs", "resyncs_neu")):
                        row[col] = max(0, stream.get(key, 0) - previous.get(key, 0))
                previous = stream
            except Exception:
                row["erreichbar"] = 0
            row["ping_ms"], row["ping_verlust"] = pinger.take()
            writer.writerow(row)
            f.flush()
            time.sleep(max(0, 0.5 - (time.time() - tick)))


def summarize(path):
    rows = list(csv.DictReader(open(path)))
    if not rows:
        print("leer"); return
    num = lambda r, k: float(r[k]) if r.get(k) not in (None, "") else None
    rssi = [num(r, "rssi") for r in rows if num(r, "rssi") is not None]
    pings = [num(r, "ping_ms") for r in rows if num(r, "ping_ms") is not None]
    lost = sum(int(r["ping_verlust"] or 0) for r in rows)
    print(f"Dauer {rows[-1]['sek']} s, {len(rows)} Messungen, nicht erreichbar: "
          f"{sum(r['erreichbar'] == '0' for r in rows)}")
    if rssi:
        print(f"Signal: bestes {max(rssi):.0f} dBm, schlechtestes {min(rssi):.0f} dBm, Mittel {sum(rssi)/len(rssi):.0f} dBm")
    if pings:
        print(f"Ping (Spitze je 0,5 s): Median {sorted(pings)[len(pings)//2]:.1f} ms, max {max(pings):.0f} ms, verloren {lost}")
    for col, name in (("aussetzer_neu", "Aussetzer"), ("verdeckt_neu", "verdeckte Frames"), ("resyncs_neu", "Resyncs")):
        print(f"{name}: {sum(int(r[col] or 0) for r in rows)}")
    # Problemstellen mit Uhrzeit und Signal
    print("\nProblemstellen:")
    for r in rows:
        bad = []
        if r["erreichbar"] == "0": bad.append("nicht erreichbar")
        if int(r["aussetzer_neu"] or 0): bad.append(f"{r['aussetzer_neu']} Aussetzer")
        if int(r["ping_verlust"] or 0): bad.append(f"{r['ping_verlust']} Pings verloren")
        if (num(r, "ping_ms") or 0) > 100: bad.append(f"Ping {r['ping_ms']} ms")
        if bad:
            print(f"  {r['zeit']}  Signal {r['rssi'] or '?'} dBm  Puffer {r['puffer_ms'] or '?'} ms  – {', '.join(bad)}")


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "auswerten":
        summarize(sys.argv[2]); sys.exit()
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="192.168.2.161")
    p.add_argument("--minuten", type=float, default=20)
    p.add_argument("--datei", default=time.strftime("skyaudio-verbindung-%Y%m%d-%H%M%S.csv"))
    record(p.parse_args())
