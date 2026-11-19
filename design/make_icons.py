#!/usr/bin/env python3
"""Erzeugt ALLE SkyAudio-Symbole aus einer gemeinsamen Geometrie, damit sie überall gleich aussehen.

Motiv: ein runder Lautsprecher (Vorderansicht: Gehäuse, Membran, Staubkappe), von dem WLAN-Wellen ausgehen. Die
Wellen sind konzentrisch zum Lautsprecher, er ist also zugleich der „Punkt“ des WLAN-Zeichens: Ton per WLAN.

Zwei Detailstufen auf demselben 108er-Raster (wie Android-Adaptive-Icons, Wichtiges im Kreis r = 33 um die Mitte):
  groß  (ab 48 px): drei Wellen
  klein (bis 32 px, Leiste, Tab, Benachrichtigung): zwei kräftigere Wellen mit mehr Luft, damit nichts verschwimmt

Ausgaben (Pfade relativ zum Projektordner):
  design/skyaudio-icon.svg, design/skyaudio-icon-small.svg     Vorlagen in Farbe
  linux/de.skye.SkyAudio.svg                                   GTK-App (hicolor/scalable)
  android/.../drawable/ic_launcher_{foreground,background,monochrome}.xml, ic_notification.xml
  firmware/web/index.html                                      Favicon (data-URI im <link rel="icon">)
  windows/src/SkyAudio.App/Assets/skyaudio.ico                 16–32 px aus „klein“, 48–256 px aus „groß“
  plugin/skyaudio/fonts/skyaudio<N>.otf                        Glyphen-Schrift für die Noctalia-Leiste

Aufruf (Schrift braucht fonttools + skia-pathops, z. B. die venv des Waschbär-Projekts):
  ~/Coding/Dateien/raccoon-runner/venv/bin/python design/make_icons.py
"""
from __future__ import annotations

import math
import os
import re
import struct
import subprocess
import sys
import urllib.parse
from dataclasses import dataclass

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Noctalia-Palette (Catppuccin Mocha, wie die übrige SkyOS-Oberfläche)
SKY_TOP = "#89B4FA"     # blue
SKY_BOTTOM = "#74C7EC"  # sapphire
INK = "#1E1E2E"         # base: Lautsprecher und Wellen
CONE = "#B4E3F5"        # helle Membran auf dunklem Gehäuse

# Schriftversion: bei Änderungen an den Glyphen hochzählen (Noctalia cacht Schriften nach Pfad + Familienname)
FONT_VERSION = 3


@dataclass
class Variant:
    """Maße einer Detailstufe im 108er-Raster."""
    center: tuple[float, float]     # Mitte des Lautsprechers = Mitte der Wellen
    speaker: tuple[float, float, float]  # Radien: Gehäuse, Membran, Staubkappe
    wave_radii: tuple[float, ...]
    wave_width: float
    wave_half_angle: float          # Öffnung der Wellen: ± Grad gegen die Senkrechte


LARGE = Variant(center=(54, 68), speaker=(15, 11, 4.5), wave_radii=(23, 32, 41), wave_width=5.5, wave_half_angle=42)
# Klein: Lücken (5–6) fast so breit wie die Wellen (8), sonst verschwimmen sie bei 16 px
SMALL = Variant(center=(54, 68), speaker=(16, 11, 4.5), wave_radii=(26, 39), wave_width=8, wave_half_angle=42)

# Vergrößerung um die Mitte, wo kein Android-Sicherheitsrand gilt (Inhalt füllt dann ~80 % statt ~60 %)
STANDALONE_SCALE = 1.22
NOTIFICATION_SCALE = 1.5   # Benachrichtigung: Silhouette soll die 24 dp fast ganz füllen
GLYPH_SCALE = 1.55         # Leiste: Symbol so groß wie ein Tabler-Glyph gleicher Schriftgröße


# ---------------------------------------------------------------------------------------------- Pfade (SVG-d)

def fmt(value: float) -> str:
    text = f"{value:.2f}".rstrip("0").rstrip(".")
    return text if text != "-0" else "0"


def circle(cx: float, cy: float, r: float) -> str:
    """Kreis als zwei Halbbögen (geht in SVG, Android-pathData und fontTools)."""
    return (f"M{fmt(cx - r)},{fmt(cy)}A{fmt(r)},{fmt(r)} 0 1 1 {fmt(cx + r)},{fmt(cy)}"
            f"A{fmt(r)},{fmt(r)} 0 1 1 {fmt(cx - r)},{fmt(cy)}Z")


def rounded_rect(x: float, y: float, w: float, h: float, r: float) -> str:
    return (f"M{fmt(x + r)},{fmt(y)}H{fmt(x + w - r)}A{fmt(r)},{fmt(r)} 0 0 1 {fmt(x + w)},{fmt(y + r)}"
            f"V{fmt(y + h - r)}A{fmt(r)},{fmt(r)} 0 0 1 {fmt(x + w - r)},{fmt(y + h)}"
            f"H{fmt(x + r)}A{fmt(r)},{fmt(r)} 0 0 1 {fmt(x)},{fmt(y + h - r)}"
            f"V{fmt(y + r)}A{fmt(r)},{fmt(r)} 0 0 1 {fmt(x + r)},{fmt(y)}Z")


def wave(cx: float, cy: float, r: float, width: float, half_angle: float) -> str:
    """Eine WLAN-Welle als gefüllte Fläche (Ringstück mit runden Enden) statt als Strich:
    so ist sie in jeder Ausgabe gleich, auch in der Schrift, die keine Striche kennt."""
    outer, inner, cap = r + width / 2, r - width / 2, width / 2
    a = math.radians(half_angle)

    def point(angle: float, radius: float) -> str:  # Winkel gegen die Senkrechte nach oben, y zeigt nach unten
        return f"{fmt(cx + radius * math.sin(angle))},{fmt(cy - radius * math.cos(angle))}"

    return (f"M{point(-a, outer)}A{fmt(outer)},{fmt(outer)} 0 0 1 {point(a, outer)}"
            f"A{fmt(cap)},{fmt(cap)} 0 0 1 {point(a, inner)}"
            f"A{fmt(inner)},{fmt(inner)} 0 0 0 {point(-a, inner)}"
            f"A{fmt(cap)},{fmt(cap)} 0 0 1 {point(-a, outer)}Z")


def waves(v: Variant) -> list[str]:
    return [wave(*v.center, r, v.wave_width, v.wave_half_angle) for r in v.wave_radii]


def speaker_paths(v: Variant) -> dict[str, str]:
    housing, cone, cap = v.speaker
    return {"housing": circle(*v.center, housing), "cone": circle(*v.center, cone), "cap": circle(*v.center, cap)}


def silhouette_evenodd(v: Variant, with_waves: bool = True) -> str:
    """Einfarbig mit „evenodd“: Gehäuse, darin die Membran als Loch, darin die Staubkappe wieder gefüllt."""
    s = speaker_paths(v)
    body = s["housing"] + s["cone"] + s["cap"]
    return body + ("".join(waves(v)) if with_waves else "")


# ---------------------------------------------------------------------------------------------- SVG (Farbe)

def color_svg(v: Variant, comment: str, scale: float = STANDALONE_SCALE) -> str:
    s = speaker_paths(v)
    wave_paths = "\n".join(f'    <path d="{d}"/>' for d in waves(v))
    return f"""<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 108 108">
  <!-- {comment}
       Erzeugt von design/make_icons.py – dort ändern, nicht hier. -->
  <defs>
    <linearGradient id="sky" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="{SKY_TOP}"/>
      <stop offset="1" stop-color="{SKY_BOTTOM}"/>
    </linearGradient>
    <radialGradient id="glanz" cx="0.3" cy="0.15" r="0.75">
      <stop offset="0" stop-color="#FFFFFF" stop-opacity="0.28"/>
      <stop offset="1" stop-color="#FFFFFF" stop-opacity="0"/>
    </radialGradient>
  </defs>
  <rect width="108" height="108" rx="24" fill="url(#sky)"/>
  <rect width="108" height="108" rx="24" fill="url(#glanz)"/>
  <g transform="translate(54 54) scale({fmt(scale)}) translate(-54 -54)">
  <!-- WLAN-Wellen, die vom Lautsprecher ausgehen -->
  <g fill="{INK}">
{wave_paths}
  </g>
  <!-- Runder Lautsprecher von vorn: Gehäuse, Membran, Staubkappe -->
  <path d="{s["housing"]}" fill="{INK}"/>
  <path d="{s["cone"]}" fill="{CONE}"/>
  <path d="{s["cap"]}" fill="{INK}"/>
  </g>
</svg>
"""


# ---------------------------------------------------------------------------------------------- Android

def android_vector(paths: list[tuple[str, str, bool]], comment: str, size_dp: int = 108, scale: float = 1.0) -> str:
    body = "\n".join(
        f'    <path android:fillColor="{color}"{" android:fillType=\"evenOdd\"" if evenodd else ""}\n'
        f'        android:pathData="{d}" />' for d, color, evenodd in paths)
    if scale != 1.0:
        body = (f'    <group android:pivotX="54" android:pivotY="54" android:scaleX="{fmt(scale)}" '
                f'android:scaleY="{fmt(scale)}">\n{body}\n    </group>')
    return f"""<?xml version="1.0" encoding="utf-8"?>
<!-- {comment} Erzeugt von design/make_icons.py. -->
<vector xmlns:android="http://schemas.android.com/apk/res/android"
    android:width="{size_dp}dp"
    android:height="{size_dp}dp"
    android:viewportWidth="108"
    android:viewportHeight="108">
{body}
</vector>
"""


def android_files() -> dict[str, str]:
    s = speaker_paths(LARGE)
    foreground = [("".join(waves(LARGE)), INK, False), (s["housing"], INK, False), (s["cone"], CONE, False),
                  (s["cap"], INK, False)]
    background = f"""<?xml version="1.0" encoding="utf-8"?>
<!-- Hintergrund des App-Symbols: Himmelsverlauf der Noctalia-Palette. Erzeugt von design/make_icons.py. -->
<vector xmlns:android="http://schemas.android.com/apk/res/android"
    xmlns:aapt="http://schemas.android.com/aapt"
    android:width="108dp"
    android:height="108dp"
    android:viewportWidth="108"
    android:viewportHeight="108">
    <path android:pathData="M0,0h108v108h-108z">
        <aapt:attr name="android:fillColor">
            <gradient android:type="linear" android:startX="0" android:startY="0" android:endX="108" android:endY="108">
                <item android:offset="0" android:color="#FF{SKY_TOP[1:]}" />
                <item android:offset="1" android:color="#FF{SKY_BOTTOM[1:]}" />
            </gradient>
        </aapt:attr>
    </path>
</vector>
"""
    base = os.path.join(ROOT, "android/app/src/main/res/drawable")
    return {
        os.path.join(base, "ic_launcher_foreground.xml"):
            android_vector(foreground, "App-Symbol: runder Lautsprecher, von dem WLAN-Wellen ausgehen (Vordergrund)."),
        os.path.join(base, "ic_launcher_background.xml"): background,
        os.path.join(base, "ic_launcher_monochrome.xml"):
            android_vector([(silhouette_evenodd(LARGE), "#FF000000", True)], "Einfarbiges Symbol (Android 13+)."),
        os.path.join(base, "ic_notification.xml"):
            android_vector([(silhouette_evenodd(SMALL), "#FFFFFFFF", True)],
                           "Benachrichtigungssymbol: weiße Silhouette, kleine Detailstufe.", size_dp=24,
                           scale=NOTIFICATION_SCALE),
    }


# ---------------------------------------------------------------------------------------------- Favicon (Web)

def update_favicon(small_svg: str) -> None:
    path = os.path.join(ROOT, "firmware/web/index.html")
    with open(path, encoding="utf-8") as file:
        html = file.read()
    # Kommentare raus, Leerraum zusammen: kleiner data-URI
    compact = re.sub(r"<!--.*?-->", "", small_svg, flags=re.S)
    compact = re.sub(r">\s+<", "><", compact).strip()
    uri = "data:image/svg+xml," + urllib.parse.quote(compact, safe=":/=,; ")
    uri = uri.replace(" ", "%20")
    new, count = re.subn(r'<link rel="icon" href="[^"]*"', f'<link rel="icon" href="{uri}"', html, count=1)
    if count != 1:
        sys.exit("index.html: <link rel=\"icon\"> nicht gefunden")
    with open(path, "w", encoding="utf-8") as file:
        file.write(new)


# ---------------------------------------------------------------------------------------------- Windows (.ico)

def write_ico(large_svg: str, small_svg: str, target: str) -> None:
    """PNG-Einträge (seit Vista erlaubt); jede Größe eigens gerechnet, kleine aus der kleinen Detailstufe."""
    images = []
    for size in (16, 24, 32, 48, 64, 128, 256):
        source = small_svg if size <= 32 else large_svg
        images.append((size, subprocess.run(["rsvg-convert", "-w", str(size), "-h", str(size), source],
                                            check=True, capture_output=True).stdout))
    header = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries = b""
    for size, data in images:
        entries += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    with open(target, "wb") as file:
        file.write(header + entries + b"".join(data for _, data in images))


# ---------------------------------------------------------------------------------------------- Leisten-Schrift

def build_font(target: str) -> None:
    """Glyphen für die Noctalia-Leiste, damit das Symbol wie Text die Theme-Farbe annimmt:
       a = sendet (Lautsprecher + Wellen), b = aus (durchgestrichen), c = stumm (Wellen durch ein X ersetzt)."""
    import pathops
    from fontTools.fontBuilder import FontBuilder
    from fontTools.pens.t2CharStringPen import T2CharStringPen
    from fontTools.svgLib.path import parse_path

    def shape(d: str) -> pathops.Path:
        path = pathops.Path()
        parse_path(d, path.getPen())
        return pathops.simplify(path, fix_winding=True)

    def union(*paths: pathops.Path) -> pathops.Path:
        result = pathops.Path()
        for p in paths:
            result = pathops.op(result, p, pathops.PathOp.UNION)
        return result

    def minus(a: pathops.Path, b: pathops.Path) -> pathops.Path:
        return pathops.op(a, b, pathops.PathOp.DIFFERENCE)

    def stroke_line(x1, y1, x2, y2, width) -> pathops.Path:
        """Gerader Strich mit runden Enden als Fläche."""
        dx, dy = x2 - x1, y2 - y1
        length = math.hypot(dx, dy)
        nx, ny = -dy / length * width / 2, dx / length * width / 2
        r = width / 2
        return shape(f"M{fmt(x1 + nx)},{fmt(y1 + ny)}L{fmt(x2 + nx)},{fmt(y2 + ny)}"
                     f"A{fmt(r)},{fmt(r)} 0 0 0 {fmt(x2 - nx)},{fmt(y2 - ny)}"
                     f"L{fmt(x1 - nx)},{fmt(y1 - ny)}A{fmt(r)},{fmt(r)} 0 0 0 {fmt(x1 + nx)},{fmt(y1 + ny)}Z")

    s = speaker_paths(SMALL)
    speaker = union(minus(shape(s["housing"]), shape(s["cone"])), shape(s["cap"]))
    wave_shape = union(*(shape(d) for d in waves(SMALL)))
    on = union(speaker, wave_shape)
    # Aus: Schrägstrich von links oben nach rechts unten, mit Luft drumherum ausgestanzt
    slash = stroke_line(26, 26, 82, 86, 8)
    off = union(minus(on, stroke_line(26, 26, 82, 86, 16)), slash)
    # Stumm: statt der Wellen ein X über dem Lautsprecher
    cross = union(stroke_line(43, 26, 65, 46, 8), stroke_line(65, 26, 43, 46, 8))
    muted = union(speaker, cross)

    upm, ascent, descent = 1000, 500, -500
    scale = upm / 108.0 * GLYPH_SCALE  # Raster um GLYPH_SCALE vergrößert, Mitte (54, 54) → (500, 0)

    def to_font(path: pathops.Path) -> pathops.Path:
        # SVG: y nach unten → Schrift: y nach oben; Mitte des Rasters auf (500, 0)
        return path.transform(scale, 0, 0, -scale, 500 - 54 * scale, 54 * scale)

    glyphs = {"on": to_font(on), "off": to_font(off), "muted": to_font(muted)}
    order = [".notdef", "space", "on", "off", "muted"]
    charstrings, metrics = {}, {}
    for name in order:
        pen = T2CharStringPen(upm, None)
        if name in glyphs:
            glyphs[name].draw(pen)
        charstrings[name] = pen.getCharString()
        metrics[name] = (upm if name != "space" else 300, 0)
    stem = os.path.splitext(os.path.basename(target))[0]
    family = f"SkyAudio Glyphs {stem}"
    fb = FontBuilder(upm, isTTF=False)
    fb.setupGlyphOrder(order)
    fb.setupCharacterMap({32: "space", ord("a"): "on", ord("b"): "off", ord("c"): "muted"})
    fb.setupCFF(family.replace(" ", ""), {"FullName": family}, charstrings, {})
    fb.setupHorizontalMetrics(metrics)
    fb.setupHorizontalHeader(ascent=ascent, descent=descent)
    fb.setupNameTable({"familyName": family, "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=ascent, sTypoDescender=descent, usWinAscent=ascent, usWinDescent=-descent)
    fb.setupPost()
    os.makedirs(os.path.dirname(target), exist_ok=True)
    fb.save(target)


# ---------------------------------------------------------------------------------------------- Ablauf

def write(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8") as file:
        file.write(text)
    print("  ", os.path.relpath(path, ROOT))


def main() -> None:
    large = color_svg(LARGE, "SkyAudio-Symbol: runder Lautsprecher, von dem WLAN-Wellen ausgehen (ab 48 px).")
    small = color_svg(SMALL, "SkyAudio-Symbol, kleine Detailstufe (bis 32 px): zwei kräftige Wellen.")
    large_path = os.path.join(ROOT, "design/skyaudio-icon.svg")
    small_path = os.path.join(ROOT, "design/skyaudio-icon-small.svg")
    write(large_path, large)
    write(small_path, small)
    write(os.path.join(ROOT, "linux/de.skye.SkyAudio.svg"), large)
    for path, text in android_files().items():
        write(path, text)
    update_favicon(small)
    print("   firmware/web/index.html (Favicon)")
    ico = os.path.join(ROOT, "windows/src/SkyAudio.App/Assets/skyaudio.ico")
    write_ico(large_path, small_path, ico)
    print("  ", os.path.relpath(ico, ROOT))
    font = os.path.join(ROOT, f"plugin/skyaudio/fonts/skyaudio{FONT_VERSION}.otf")
    build_font(font)
    print("  ", os.path.relpath(font, ROOT))


if __name__ == "__main__":
    main()
