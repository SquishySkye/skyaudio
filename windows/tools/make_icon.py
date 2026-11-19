#!/usr/bin/env python3
"""Erzeugt Assets/skyaudio.ico (16-256 px) aus der gemeinsamen Vorlage design/skyaudio-icon.svg.
   python3 windows/tools/make_icon.py design/skyaudio-icon.svg windows/src/SkyAudio.App/Assets/skyaudio.ico
Braucht rsvg-convert (librsvg). Jede Größe wird eigens aus dem SVG gerechnet, damit auch 16 px scharf bleiben.
"""
import struct
import subprocess
import sys


def main() -> None:
    source, target = sys.argv[1], sys.argv[2]
    sizes = [16, 24, 32, 48, 64, 256]
    images = [subprocess.run(["rsvg-convert", "-w", str(s), "-h", str(s), source], check=True, capture_output=True).stdout
              for s in sizes]
    header = struct.pack("<HHH", 0, 1, len(sizes))
    offset = 6 + 16 * len(sizes)
    entries = b""
    for size, data in zip(sizes, images):
        # Breite/Höhe 0 bedeutet 256; PNG-Daten sind seit Windows Vista in .ico erlaubt
        entries += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    with open(target, "wb") as file:
        file.write(header + entries + b"".join(images))


if __name__ == "__main__":
    main()
