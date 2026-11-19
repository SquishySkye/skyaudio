# SkyAudio

WLAN-Audioempfänger auf dem ESP32-S3: PC oder Handy schicken ihren Ton per WLAN an den ESP, ein DAC macht daraus
ein analoges Signal. Ohne bekanntes WLAN öffnet der ESP einen eigenen Hotspot, so läuft es auch unterwegs.

```
Linux (PipeWire-Senke, Noctalia-Plugin/GTK) ─┐
Windows (WASAPI, WinUI-3-App)               ─┼─ UDP/PCM ─► ESP32-S3 ─ I2S ─► DAC ─► Verstärker
Android (Playback Capture, Material 3)      ─┘                 ▲
                                    Browser ── HTTP ───────┘  EQ, WLAN, Lautstärke, Update
```

- **Hardware und Verdrahtung:** [docs/HARDWARE.md](docs/HARDWARE.md)
- **Protokoll und HTTP-API:** [docs/PROTOKOLL.md](docs/PROTOKOLL.md)

## Was drin ist

**Empfänger:** 16/24/32 Bit, 44,1/48 kHz und Hi-Res 88,2/96 kHz, unkomprimiertes PCM (1,5 Mbit/s bei 48 kHz/16 Bit, 4,6 Mbit/s bei 96 kHz/24 Bit). Jitter-Puffer, der sich automatisch ans Netz
anpasst (6–120 ms, Start bei 20 ms) oder fest eingestellt wird (5–500 ms). Taktausgleich per Sinc-Resampler, Verdeckung von Paketverlusten, Ausblenden statt Knacken.

**Weboberfläche** (`http://skyaudio.local`, im Hotspot `http://192.168.4.1`): 10-Band-EQ mit Kurve und Voreinstellungen,
Vorverstärkung, Limiter, Lautstärke, Balance, Mono, Kanaltausch, Testton, Pegelanzeige, Stream-Statistik, WLAN-Suche,
bis zu 8 gespeicherte Netze, Hotspot-Einstellungen, Pinbelegung, Firmware-Update, Sicherung, Web-Passwort,
virtueller 7.1-Raumklang für Kopfhörer (mit Raum-Regler), Audio-Passwort, Audio-Last des ESP.

**Raumklang:** Stereo → 7 virtuelle Lautsprecher (ITU 7.1) → je Ohr Laufzeit und Kopfschatten (Kugelkopf-Modell
nach Brown & Duda) plus kleiner Raumhall. Gemessen am ESP: Audio-Last 15 % ohne, 33 % mit Raumklang, 40 % mit
Raumklang und allen 10 EQ-Bändern.

**Bittiefe:** bis 32 Bit (Linux, Windows; Android liefert 16 Bit). Einstellbar sind Priorität (Verbindung,
ausgewogen, Qualität) und die Obergrenze; bei schwachem Funk geht es selbst auf 24 bzw. 16 Bit (mit Dither).
Hörbar ist mehr als 24 Bit mit dem PCM5102A nicht (real etwa 19 Bit).

**Akku:** Anzeige in Weboberfläche, Panel und App, wenn ein Teiler 2 × 100 kΩ von BAT+ nach GND mit Mitte an D1
hängt. Unter 3,3 V (30 s lang) geht das Gerät in den Tiefschlaf und prüft alle 10 min erneut.

**Dynamischer Funk:** Der ESP meldet dem Sender je nach Signalstärke, wie groß die Pakete sein sollen, und passt
den Puffer an: am Router 6 ms und kleine Pakete, weit weg größere Pakete und bis 300 ms Puffer. Zurück am Router
sinkt alles wieder von selbst. Anzeige in der Weboberfläche unter „Funk / Paketgröße“.

**Verschlüsselung:** AES-256-GCM, Schlüssel aus dem Audio-Passwort (in der Weboberfläche und in jedem Sender
eintragen). Entschlüsselt wird auf dem Netzwerk-Kern mit der AES-Hardware des ESP; das Audio kostet es nichts.

**WLAN-Verhalten:** Bekanntes Netz in Reichweite → verbinden. Sonst, oder bei Verlust nach 15 s → Hotspot mit
Anmeldeseite. Aus dem Hotspot heraus sucht das Gerät jede Minute nach bekannten Netzen, aber nur, solange niemand
verbunden ist und kein Ton läuft. Sonst würde die Suche den Ton unterbrechen.

## Bauen

Firmware (PlatformIO liegt in `~/Coding/Dateien/platformio`, sonst `pip install platformio`):

```bash
export PLATFORMIO_CORE_DIR=~/Coding/Dateien/platformio/core
alias pio=~/Coding/Dateien/platformio/venv/bin/pio
cd firmware
pio run -t upload         # N16R8; andere Boards: -e n8r2 oder -e n8
pio device monitor
pio run -e ota -t upload  # später übers WLAN
```

Linux-Plugin (SkyOS/Noctalia): `./install.sh`, dann `noctalia msg plugins enable skye/skyaudio`.
Andere Linux-Desktops (GNOME, KDE …): `./install.sh --gtk` trägt zusätzlich die GTK4/libadwaita-App `linux/skyaudio-gtk.py`
ins Anwendungsmenü ein. Sie nutzt denselben Hintergrunddienst und startet ihn bei Bedarf.

Windows: WinUI-3-App in `windows/` (Kern `SkyAudio.Core`, Oberfläche `SkyAudio.App`). Der XAML-Compiler läuft nur unter
Windows, darum baut GitHub Actions (`.github/workflows/windows.yml`, privates Repo `SquishySkye/skyaudio`) die App, startet
sie zur Probe und legt den fertigen Ordner als Artefakt „SkyAudio-Windows“ ab. Er enthält .NET und das Windows App SDK,
braucht also keine Installation. Der Kern wird zusätzlich unter Linux getestet: `windows/tools/test.sh <ordner>`.

Android (`~/Coding/Dateien/android-sdk`, siehe `tools/test_android_sender.sh`): `./gradlew assembleRelease`.
Die App ist Android 10 oder neuer.

## Benutzung

**Linux:** Leistensymbol → Schalter ein. Das Plugin legt die Senke „SkyAudio (WLAN)“ an und stellt sie als Ausgang ein.
Beim Ausschalten oder wenn das Gerät länger als 10 s fehlt, kommt der alte Ausgang zurück. Wer selbst umstellt, wird
nicht überstimmt.

**Linux ohne Noctalia:** App „SkyAudio“ öffnen → Schalter in der Kopfleiste. Nach dem Schließen sendet der Dienst weiter.

**Windows:** `SkyAudio.exe` starten → Empfänger wählen → Schalter „Senden“. Schließen versteckt das Fenster nur, die
App sendet im Infobereich weiter.
Der PC spielt weiter auch selbst ab. Soll der Ton nur aus dem Empfänger kommen, ein virtuelles Ausgabegerät
(z. B. VB-CABLE) als Standard setzen und in der App als Quelle wählen.

**Android:** App öffnen → Ton des Handys senden → Android-Abfrage bestätigen.
Apps können das Abgreifen für sich sperren, dann fehlt ihr Ton. Das ist eine Android-Vorgabe.

**Unterwegs:** Empfänger einschalten und das Gerät mit `SkyAudio-XXXX` verbinden. Android fragt eventuell wegen
fehlendem Internet nach; „Verbunden bleiben“ wählen. Die Einstellungen sind dann in der App erreichbar, weil der
normale Browser dort über mobile Daten gehen würde. Alternativ den Handy-Hotspot auf **2,4 GHz** stellen und als Netz
im Empfänger speichern; dann hat das Handy nebenbei weiter Internet.

## Tests

Alles läuft ohne Hardware und ohne die eigene Sitzung anzufassen:

| Befehl | Prüft |
|---|---|
| `firmware/test/run.sh` | Audiokern mit ASan/UBSan: Pegel, Drift, Bursts, Verlust, Reihenfolge, Sender-Wechsel, EQ, Limiter |
| `tools/test_linux_sender.sh [ordner]` | Sender in eigenem PipeWire + WirePlumber gegen den Simulator |
| `tools/test_plugin_daemon.sh [ordner]` | Dienst: Suche, Senke, Standard-Ausgang umstellen und zurückgeben, Geräteausfall |
| `tools/test_panel_invisible.sh <ordner>` | Panel in unsichtbarer Noctalia, ergibt ein Bild |
| `tools/test_web_ui.js` | Weboberfläche gegen `tools/fake_device.py` (braucht jsdom) |
| `windows/tools/test.sh <ordner>` | Windows-Kern (App-Logik, Senden, GCM, Umwandlung) gegen den Simulator, unter Linux |
| `tools/test_android_sender.sh <ordner>` | Build und JVM-Tests gegen den Simulator |

`tools/sim_receiver.cpp` ist ein Empfänger auf dem PC mit demselben Audiokern wie die Firmware.

## Noch nicht auf echter Hardware geprüft

Beim Bau gab es keinen ESP, kein Windows und keinen Zugriff aufs Handy. Das ist nur kompiliert, aber nie gelaufen:

- **Firmware auf dem ESP:** I2S-Ausgabe, WLAN-Logik, Hotspot und Anmeldeseite, Webserver, Update, Rechenlast mit EQ.
- **Windows:** das Abgreifen per WASAPI-Loopback und die Pause-Medientaste. Getestet sind Kern und App-Logik (Linux und
  Windows-Bauserver) und der Start der WinUI-App samt Infobereich auf dem Bauserver (ohne Soundkarte).
- **Android:** das Abgreifen per MediaProjection und das Verhalten unter HyperOS. Getestet sind Protokoll, Suche und
  Sendeschleife auf der JVM. Am Handy prüfen: läuft es bei gesperrtem Display weiter, und bleibt der Ton beim
  Stummschalter erhalten? Beides hängt von Android-Version und Hersteller ab.

## Grenzen

- Latenz unter Linux rechnerisch rund 15–30 ms: Quantum 2,7 + Funk etwa 2 + Puffer 6–20 (je nach WLAN, siehe Automatik) + Ausgang 3 + Resampler und DAC-Filter etwa 0,6 ms. Ziel ist, unter Bluetooth Low Latency (aptX LL, rund 40 ms) zu bleiben. Am echten WLAN ist das noch ungemessen.
- Verschlüsselung nur für den Ton, nicht für die Weboberfläche; Grenzen siehe [docs/PROTOKOLL.md](docs/PROTOKOLL.md).
- Nur 2,4-GHz-WLAN, das kann der ESP32-S3 nicht anders.
- Nur Android als Handy: iOS erlaubt das Abgreifen des Systemtons nicht.
