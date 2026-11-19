#!/usr/bin/env python3
"""Erzeugt Assets/skyaudio.ico (16-256 px) ohne Zusatzpakete: Punkt mit zwei Funkbögen, wie das Linux-Leistensymbol.
   python3 windows/tools/make_icon.py windows/src/SkyAudio.App/Assets/skyaudio.ico
"""
import math
import struct
import sys
import zlib

COLOR = (0x74, 0xC7, 0xEC)  # Primärfarbe der SkyAudio-Oberflächen


def coverage(x: float, y: float) -> float:
    """Wie stark ein Punkt (0..1-Koordinaten) zum Symbol gehört, 0..1 (weiche Kanten über Abstand)."""
    cx, cy = 0.5, 0.78
    d = math.hypot(x - cx, y - cy)
    angle = math.degrees(math.atan2(cx - x, cy - y))  # 0 = senkrecht nach oben
    value = max(0.0, min(1.0, (0.075 - d) / 0.02 + 0.5))  # Punkt
    if abs(angle) <= 48:
        for radius in (0.28, 0.48):  # zwei Bögen
            value = max(value, max(0.0, min(1.0, (0.045 - abs(d - radius)) / 0.02 + 0.5)))
    return value


def png(size: int) -> bytes:
    rows = bytearray()
    for py in range(size):
        rows.append(0)  # Filter "None"
        for px in range(size):
            # 4x4 Unterabtastung je Pixel für glatte Kanten auch bei 16 px
            a = sum(coverage((px + (i + 0.5) / 4) / size, (py + (j + 0.5) / 4) / size) for i in range(4) for j in range(4)) / 16
            rows += bytes((*COLOR, round(a * 255)))

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))


def main() -> None:
    sizes = [16, 24, 32, 48, 64, 256]
    images = [png(s) for s in sizes]
    header = struct.pack("<HHH", 0, 1, len(sizes))
    offset = 6 + 16 * len(sizes)
    entries = b""
    for size, data in zip(sizes, images):
        entries += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    with open(sys.argv[1], "wb") as file:
        file.write(header + entries + b"".join(images))


if __name__ == "__main__":
    main()
