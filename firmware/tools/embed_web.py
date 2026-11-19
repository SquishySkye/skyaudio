"""PlatformIO-Vorstufe: komprimiert web/index.html und bettet sie als C-Array in die Firmware ein.

Die Seite liegt gzip-komprimiert im Flash und wird unverändert ausgeliefert: Der Browser entpackt sie,
der ESP muss dafür keinen Speicher aufwenden. Die Datei wird nur neu geschrieben, wenn sich etwas geändert
hat, damit nicht jeder Build unnötig die Webserver-Quelle neu übersetzt.
"""
import gzip
from pathlib import Path

Import("env")  # noqa: F821 (wird von PlatformIO bereitgestellt)

project = Path(env["PROJECT_DIR"])  # noqa: F821
source = project / "web" / "index.html"
target = project / "src" / "web_page.h"

# mtime=0: gleiche Eingabe ergibt byte-gleiche Ausgabe.
data = gzip.compress(source.read_bytes(), compresslevel=9, mtime=0)

lines = [
    "// Automatisch erzeugt von tools/embed_web.py aus web/index.html. Nicht von Hand ändern.",
    "#pragma once",
    "#include <cstddef>",
    "#include <cstdint>",
    f"static const size_t kWebPageSize = {len(data)};",
    "static const uint8_t kWebPage[] = {",
]
for start in range(0, len(data), 24):
    lines.append("  " + ",".join(str(byte) for byte in data[start:start + 24]) + ",")
lines.append("};")
text = "\n".join(lines) + "\n"

if not target.exists() or target.read_text() != text:
    target.write_text(text)
    print(f"Webseite eingebettet: {source.stat().st_size} -> {len(data)} Byte")
