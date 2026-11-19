#!/usr/bin/env bash
# Frühere Wine-Prüfung der WinForms-Fassung. Die Windows-App ist jetzt WinUI 3 (windows/); ihr Kern wird nativ unter
# Linux getestet, die Oberfläche auf dem Windows-Bauserver. Dieses Skript leitet nur weiter.
exec "$(cd "$(dirname "$0")/.." && pwd)/windows/tools/test.sh" "$@"
