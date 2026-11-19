# Hardware

## Einkaufsliste

| Teil | Genau dieses | Anmerkung |
|---|---|---|
| Mikrocontroller | **ESP32-S3-DevKitC-1 N16R8** (16 MB Flash, 8 MB PSRAM) | Darauf ist die Standard-Firmware ausgelegt. Billige Nachbauten mit zwei USB-C-Buchsen sind in Ordnung. |
| DAC | **PCM5102A-Modul** (violette Platine, oft „GY-PCM5102“) | Kein Takt vom ESP nötig, 3,5-mm-Klinke schon drauf. |
| Kabel | 6 Dupont-Kabel Buchse-Buchse, 10–15 cm | I2S verträgt keine langen Leitungen. |
| Netzteil | USB-Netzteil 5 V, mindestens 1 A, plus USB-C-Datenkabel | Unterwegs: normale Powerbank. |
| Tonausgang | Klinke-auf-Cinch oder Klinke-Klinke | An Verstärker, Aktivboxen oder AUX. |
| Werkzeug | Lötkolben und Zinn | Fürs Stiftleisten-Anlöten und die Lötbrücken, siehe unten. |

Nur der Schreibweise wegen wichtig: **N16R8** nehmen. Für N8R8 läuft dieselbe Firmware, für N8R2 und N8 gibt es
eigene Umgebungen in `firmware/platformio.ini`. Eine falsche PSRAM-Einstellung führt zu einer Boot-Schleife.

### Alternative: XIAO ESP32S3 + Adafruit PCM5102

Klein und ebenfalls passend: **Seeed XIAO ESP32S3** (8 MB Flash, 8 MB PSRAM, ohne „Sense“) und **Adafruit PCM5102
(#6250)**. Firmware-Umgebung `xiao` (`pio run -e xiao -t upload`, Update übers WLAN: `-e ota-xiao`).

```
XIAO ESP32S3            Adafruit PCM5102
3V3          ────────►  VIN   (3V3 statt 5V: 5V führt nur bei USB Spannung, nicht im Akkubetrieb)
GND          ────────►  GND   (beim violetten Modul zusätzlich SCK auf GND)
D8 (GPIO 7)  ────────►  BCK
D9 (GPIO 8)  ────────►  DIN
D10 (GPIO 9) ────────►  WSEL / LCK / LRCK
```

Alle Leitungen liegen auf der Stromseite des XIAO. D0/D1 bleiben für Temperatur und Akkustand frei. Ältere
Firmware nutzte D3/D4/D5 (GPIO 4/5/6); wer dort verkabelt hat, trägt diese Nummern unter „Anschlüsse“ ein.

MCK bleibt offen, MU, FM, FIL und DE ebenfalls. Lötbrücken wie beim violetten Modul nennt Adafruit nicht.
Beim XIAO die Antenne anstecken. LED: an = spielt, schnell blinkend = verbindet, langsam = Hotspot, aus = im WLAN bereit.
Erkennt der PC ihn beim ersten Flashen nicht: BOOT halten, einstecken, loslassen.

### Kopfhörer und Lautsprecher

Der PCM5102A liefert einen **Line-Pegel** und ist für Lasten ab 1 kΩ ausgelegt. Das passt zu Verstärkern und
Aktivboxen. Für den direkten Betrieb sind folgende Ergänzungen nötig:

- **Kopfhörer:** Kopfhörerverstärker hinter den DAC, oder statt des PCM5102A ein DAC-Modul mit eingebautem
  Kopfhörerausgang. Ohne Verstärker wird es an niederohmigen Kopfhörern leise und verzerrt.
- **Passive Lautsprecher:** statt des DAC zwei **MAX98357A**-Module (I2S mit eingebautem 3-W-Verstärker,
  einer je Kanal, Kanalwahl über den SD-Pin). Das I2S-Signal bleibt dasselbe.

## Verdrahtung

```
ESP32-S3-DevKitC-1             PCM5102A-Modul
──────────────────             ──────────────
5V / 5VIN  ─────────────────►  VIN
GND        ─────────────────►  GND
GPIO 4     ─────────────────►  BCK
GPIO 5     ─────────────────►  LCK  (auch LRCK / WS)
GPIO 6     ─────────────────►  DIN
GND        ─────────────────►  SCK  (falls die SCK-Brücke nicht geschlossen ist)
```

Die Pins lassen sich später in der Weboberfläche ändern (Gerät → Anschlüsse).
Nicht verwendbar sind GPIO 19/20 (USB), 26–37 (Flash und PSRAM).

### Lötbrücken am DAC: häufigster Grund für „kein Ton“

Viele Module kommen mit offenen Lötpads. Auf der Rückseite müssen diese Brücken geschlossen sein:

| Pad | Stellung | Funktion |
|---|---|---|
| H1L (FLT) | L | Filter: normal |
| H2L (DEMP) | L | De-Emphasis aus |
| H3L (XSMT) | **H** | Stummschaltung aus. **Steht sie auf L, bleibt der DAC stumm.** |
| H4L (FMT) | L | I2S-Format |

Auf der Vorderseite neben den Stiften die **SCK**-Brücke schließen oder SCK auf GND legen: Dann erzeugt der
PCM5102A seinen Takt selbst aus BCK. Vor dem Löten mit einem Messgerät nachsehen, was schon gebrückt ist.

Optional: XSMT statt auf H an einen freien GPIO legen und diesen in der Weboberfläche als „Mute“ eintragen.
Dann ist der DAC stumm, solange nichts läuft.

## Rauschen und Brummen

- Rauscht es erst, wenn der PC per USB am ESP hängt? Dann entsteht eine Masseschleife. Zum Hören ein eigenes
  Netzteil oder eine Powerbank nutzen.
- Ein billiges Netzteil kann stören. Der PCM5102A hat eigene Regler, aber kein Wunder erwarten.
- Im Metallgehäuse braucht der ESP die Variante mit externer Antenne (`-1U`), sonst bricht das WLAN ein.

## Inbetriebnahme

1. Verkabeln und Brücken prüfen.
2. Flashen über die Buchse **COM/UART** (siehe `README.md`).
3. Mit dem WLAN `SkyAudio-XXXX` verbinden, Passwort `skyaudio`. Die Oberfläche öffnet sich von selbst, sonst
   `http://192.168.4.1`.
4. **Testton** drücken: Erst links, dann rechts muss ein 1-kHz-Ton kommen. Damit sind DAC und Verdrahtung geprüft,
   bevor das WLAN ins Spiel kommt.
5. Eigenes WLAN eintragen und das Hotspot-Passwort ändern.

### Bedeutung der LED

| Farbe | Zustand |
|---|---|
| blinkt blau | verbindet |
| grün | im WLAN, bereit |
| orange | eigener Hotspot aktiv |
| türkis | spielt |

Bleibt sie dunkel: GPIO in der Weboberfläche auf 38 stellen (Board-Revision 1.1).

### BOOT-Taste im Betrieb

- **3 s halten** (LED weiß): „Immer Hotspot“ umschalten.
- **10 s halten** (LED rot): Werkszustand, alle Einstellungen und WLAN-Zugänge sind weg.
