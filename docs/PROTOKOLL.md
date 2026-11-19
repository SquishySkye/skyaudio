# Protokoll

## UDP, Port 7355

Alle Zahlen Little Endian. Die Quelle der Wahrheit für das Format ist `firmware/src/core/protocol.h`.

### Audio (Sender → Gerät)

| Byte | Feld | Inhalt |
|---|---|---|
| 0–3 | magic | `SKYA` |
| 4 | version | 1 |
| 5 | type | 0 = Audio, 1 = Stream-Ende (ohne Nutzdaten) |
| 6 | format | 0 = 16 Bit, 1 = 24 Bit gepackt |
| 7 | channels | 1 oder 2 |
| 8–11 | sampleRate | 44100 oder 48000 |
| 12–15 | senderId | zufällig je Stream, nie 0 |
| 16–19 | frameIndex | laufende Nummer des ersten Frames, darf überlaufen |
| 20… | PCM | verschachtelt, Länge ein Vielfaches der Framegröße |

Empfohlen: 120–128 Frames je Paket (rund 2,5 ms), höchstens 1472 Byte, möglichst IP-TOS `0xC0` für die
WLAN-Voice-Warteschlange. Der Linux-Sender nutzt 128 Frames, genau ein PipeWire-Quantum. Der `frameIndex` bestimmt den
Platz im Puffer, darum sind vertauschte, doppelte und fehlende Pakete kein Problem.

Es sendet immer nur einer. Der aktive Sender behält das Gerät, bis er ein Stream-Ende schickt oder 500 ms schweigt.

### Verschlüsselt (`SKYE`)

Ist am Gerät ein Audio-Passwort gesetzt, nimmt es nur noch verschlüsselte Pakete an (auch das Stream-Ende).
Offene `SKYA`-Pakete und Pakete mit falscher Prüfsumme zählen als `stream.authFailed`.

| Bytes | Inhalt |
|---|---|
| 0–19 | Kopf wie oben, aber `magic` = `SKYE` (`0x45594B53`). Unverschlüsselt, über GCM aber mitgeprüft (AAD) |
| 20–27 | Nonce, Teil 1: 8 Byte Zufall, neu bei jedem Start des Senders |
| 28–31 | Nonce, Teil 2: Paketzähler (uint32 LE), läuft je Paket hoch |
| 32–… | PCM, verschlüsselt mit AES-256-GCM |
| letzte 16 | GCM-Prüfsumme |

Schlüssel = `PBKDF2-HMAC-SHA256(Passwort, "SkyAudio-Schluessel-v1", 10000 Runden, 32 Byte)`. Der Salt ist fest,
damit dasselbe Passwort auf mehreren Empfängern gilt. Das Gerät verwirft Pakete, deren Zähler mehr als 64 hinter dem
höchsten gesehenen liegt oder schon da war (Schutz gegen Wiedereinspielen).

### Verschlüsselt mit ChaCha20-Poly1305 (`SKYX`)

Gleicher Aufbau wie `SKYE` (Kopf als AAD mit `magic` = `SKYX` = `0x58594B53`, Nonce 12, Chiffrat, Prüfsumme 16),
aber ChaCha20-Poly1305 nach RFC 8439 mit eigenem Schlüssel:
`PBKDF2-HMAC-SHA256(Passwort, "SkyAudio-ChaCha-v1", 10000 Runden, 32 Byte)`. Gleicher Wiedereinspielschutz.

Grund: Auf dem ESP32-S3 in Software gemessen 1 KB in 276 µs statt 888 µs (AES-GCM, dessen GHASH ohne 64-Bit-
Befehle teuer ist). Bei 96 kHz/24 Bit hätte AES-GCM Kern 0 fast voll belegt. Der Empfänger nimmt beide Formate;
Sender nehmen `SKYX`, wenn die Suche `"ciphers": ["aes-gcm", "chacha20"]` meldet, sonst `SKYE`.

### Hi-Res

Abtastraten 44,1 / 48 / 88,2 / 96 kHz, Formate S16/S24/S32. Die Suche meldet `"maxRate": 96000`. Beginnt nach Ruhe
ein Stream, stellt der Empfänger den DAC auf dessen Rate (kein Umrechnen); weitere Sender mit anderer Rate rechnet
ihre Spur um. Über 48 kHz fordert der Empfänger immer große Pakete an (Paketfaktor 2). 192 kHz geht nicht: Kern 0
lief dabei voll (Task-Watchdog). Gemessen bei 96 kHz/24 Bit mit `SKYX`: Kern 0 ~30 % frei, Kern 1 ~40 % frei.
Die Bittiefe richtet sich wie bisher nach Funk und Priorität (24 Bit bei mittlerem Funk nur mit „Qualität“).

### Dynamische Rate

Die Rückmeldung `SKYF` ist jetzt 16 Byte lang: Byte 12–15 = `maxRate` (u32). Ältere Sender lesen nur die ersten 12
Byte, ältere Firmware schickt nur 12 (dann gilt keine Grenze). Der Empfänger wählt nach `core/rate_policy.h`:
48 kHz bei schwachem Funk, bei mittlerem Funk außer mit Priorität „Qualität“, mit mehreren Sendern gleichzeitig,
als Leiter mehrerer Räume oder bei über 75 % Last im Ton-Task; sonst 96 kHz (wieder hoch erst nach 20 s ohne
Grund). Sender über `maxRate` halbieren ihre Rate (Linux: eigener Halbband-Tiefpass, 127 Stützstellen, flach bis
21 kHz, ab 27 kHz über 117 dB gedämpft; Windows: neuer Umrechner). Ein Ratenwechsel ist für den Empfänger ein
Neubeginn des Streams; ist die Spur die einzige, zieht die Ausgaberate mit (kurzes Neupuffern).

### Klangqualität der Empfänger-Software (Host-Test `testChainSinad`)

SINAD (Abstand Ton zu Klirren + Rauschen), 32 Bit rein, 48 kHz, 100 ppm Taktausgleich:

| | 1 kHz | 10 kHz | 15 kHz | 20 kHz |
|---|---|---|---|---|
| vorher (Resampler 16 Stützstellen, Regler einstufig geglättet) | 97 dB | 77 dB | 74 dB | 57 dB |
| jetzt (32 Stützstellen/256 Teilpositionen, zweistufig geglättet) | 134 dB | 118 dB | 112 dB | 96 dB |

Haupttreiber war nicht der Resampler, sondern der Taktregler: Der Sägezahn des Pufferstands (Pakete 120, Blöcke
128 Frames → Schwebung ~25 Hz) ließ die Tonhöhe um ~1 ppm wackeln, also Jitter, der mit der Frequenz wächst.
Damit liegt die Software deutlich unter dem DAC (PCM5102A: THD+N −93 dB, Dynamik 112 dB). Der Folger mehrerer
Räume regelt jetzt mit gefilterter Abweichung (zwei Stufen à 0,3 s, Nachziehen in 2 s) und ist ohne Paketverlust
so gut wie der Leiter (Simulation 92,8 dB, Grenze dort der 16-Bit-Testsender). Rechenzeit bei 96 kHz: Ton-Task
~35 % von Kern 1 (vorher 61–66 %: Resampler 16 statt 32 Stützstellen bei gleicher Qualität, Blöcke 1 ms statt
0,5 ms, alle Funktionen je Block und je Paket im IRAM statt im Flash; Verwaltung je Block 40 → 3,5 µs).

Grenze: Hi-Res als Leiter mehrerer Räume. Bei 96 kHz/24 Bit gehen 4,6 Mbit/s vom Sender herein und noch einmal
so viel an jeden Folger hinaus; im Test war Kern 0 (Funk, lwIP) damit überlastet (Weboberfläche 40 s ohne Antwort,
eigener Ton mit Lücken). Für mehrere Räume 48 kHz verwenden.

Auf dem ESP32-S3 rechnet AES-GCM in Software (`core/aes_gcm`), nicht in der AES-Hardware: Deren DMA-Weg blieb unter
Last (Leiter mehrerer Räume) endlos hängen, der Task-Watchdog startete das Gerät neu. Das Paketformat ist unverändert.

Grenzen: Die Kopfdaten (Abtastrate, Senderkennung, Position) sind lesbar, nur der Ton ist verborgen. Wer einen
ganzen früheren Stream mitgeschnitten hat, kann ihn als Ganzes erneut abspielen lassen, solange niemand sonst sendet.
Ändern, mitlesen oder eigenen Ton unterschieben geht ohne das Passwort nicht. Die Weboberfläche ist davon getrennt
und hat ihr eigenes Web-Passwort (HTTP ohne TLS).

### Rückmeldung (`SKYF`, Gerät → Sender)

Etwa einmal je Sekunde an die Absenderadresse des aktiven Senders, sofort auch bei einer Änderung:
`SKYF`, u8 Version, u8 Paketfaktor (1 oder 2), u8 Funkstufe (0 gut, 1 mittel, 2 schwach), u8 höchste Bittiefe
(16, 24, 32; 0 = keine Angabe), u32 `senderId`. Sender wählen die Bittiefe je Paket (Format 0 = S16, 1 = S24,
2 = S32 Little Endian); bis zur ersten Rückmeldung 24 Bit, das versteht auch ältere Firmware.
Die Bittiefe hängt von Funkstufe, Priorität (Verbindung/ausgewogen/Qualität) und der Obergrenze „Höchstens“ ab.
IP-TOS ist 0 (Best Effort): Die Voice-Klasse 0xC0 brachte am Router des Nutzers Ping-Spitzen bis 350 ms.
Bei Faktor 2 fasst der Sender je zwei Grundpakete zu einem zusammen (höchstens 1440 Byte PCM). Das halbiert die
Zahl der Funkübertragungen, wenn das Signal schwach ist; nah am Router bleibt es bei kleinen Paketen.
Sender nehmen die Meldung nur von ihrem Ziel und mit ihrer eigenen Kennung an. Sie ist unverschlüsselt, denn eine
Fälschung könnte nur die Pakete vergrößern (wenige ms Latenz).

Funkstufe im Gerät: Signalstärke (Router bzw. im Hotspot das schwächste verbundene Gerät, geglättet, 3 dB
Hysterese) gut ab −60 dBm, schwach unter −70 dBm; Aussetzer der letzten 20 s heben die Stufe zusätzlich an.
Je Stufe gilt ein Mindestpuffer von 6 / 15 / 40 ms. Nach einem Aussetzer wächst der Puffer um die Dauer des
Hängers (bis 300 ms). Bei gutem Signal sinkt er in 15-s-Schritten wieder, große Schritte per kurzem Sprung.

### Suche

Sender schickt `SKYQ` (4 Byte) an jede Adresse im eigenen /24. Das Gerät antwortet an den Absender mit `SKYR`, gefolgt von JSON:

```json
{"name":"Küche","hostname":"skyaudio","id":"A1B2","ip":"192.168.2.77","http":80,"audio":7355,"protocol":1,"firmware":"1.0.0","encrypted":false}
```

Einzeln statt per Broadcast, weil Firewalls wie ufw nur so die Antwort als Rückweg erkennen. Es muss also nirgends
ein Port geöffnet werden. Zusätzlich meldet sich das Gerät per mDNS als `_skyaudio._udp` und `<hostname>.local`.

## HTTP, Port 80

Jeder POST braucht den Header `X-SkyAudio: 1`. Ein eigener Header zwingt Browser zu einer Vorabfrage, die das Gerät
nicht beantwortet; so können fremde Webseiten es nicht über den Browser des Nutzers steuern (CSRF).

Mit gesetztem Web-Passwort gilt HTTP Basic (Benutzername egal), außer bei den mit ○ markierten Routen. Die bleiben
frei, damit Sender auch ohne Passwort Zustand und Lautstärke sehen und ändern können.

| Route | Zweck |
|---|---|
| ○ `GET /api/status` | Zustand von Stream, WLAN und System |
| ○ `POST /api/volume` | `{"volume":0..1}` und/oder `{"muted":bool}` |
| `GET /api/config` | Einstellungen, ohne Passwörter |
| `POST /api/config` | ändert nur die enthaltenen Felder; `restartNeeded` in der Antwort, falls nötig |
| `POST /api/wifi/scan`, `GET /api/wifi/scan` | Suche starten, Ergebnis abholen |
| `POST /api/wifi/add` | `{"ssid","password"}` speichern und verbinden |
| `POST /api/wifi/remove`, `/api/wifi/connect` | `{"ssid"}` |
| `POST /api/test-tone` | 1 s links, 1 s rechts, 1 kHz |
| `POST /api/restart`, `/api/factory-reset` | |
| `POST /update` | rohe `firmware.bin` im Körper |

Ohne Audio-Passwort ist der Ton **nicht verschlüsselt**: Wer im selben Netz ist, kann mithören oder selbst senden,
sobald gerade niemand sendet. Mit Audio-Passwort ist der Ton geschützt (siehe „Verschlüsselt“ oben). HTTP bleibt
unverschlüsselt; in fremden WLANs deshalb ein Web-Passwort setzen und keine Einstellungen über fremde Netze ändern.

## Mehrere Geräte gleichzeitig

Bis zu 4 Sender spielen gleichzeitig (eine Spur je Sender, mit PSRAM). Sender melden sich alle 2 s mit einem
**Hello** (Pakettyp 2, gleicher Kopf wie Audio, mit Passwort mitverschlüsselt):

| Feld | Typ | Bedeutung |
|---|---|---|
| deviceId | u64 | bleibt über Neustarts gleich (Linux `~/.config/skyaudio/device-id`, Android/Windows in den Einstellungen) |
| name | 32 Byte UTF-8 | Anzeigename (Rechnername, Gerätename des Handys) |

**Pausenbitte** Gerät → Sender, wenn ein anderes Gerät Vorrang hat und der Modus „pausieren“ gilt:
`[SKYC][u8 Version][u8 Befehl 1 = Pause][u16 frei][u32 senderId]`, dreimal gesendet.

## Mehrere Räume synchron (Port 7356)

Ein Empfänger führt die Gruppe, die anderen folgen. Sender schicken nur an den Leiter. Eigener Socket auf 7356,
den nur der Raum-Task benutzt.

- **SKYG** Leiter → Folger jede Sekunde (Einladung + Herzschlag), Folger → Leiter beim Verlassen:
  `[SKYG][u8 Version][u8 Befehl 1 = beitreten, 2 = verlassen][u8 Flags][u8 frei][u32 Gruppe][u32 Verzögerung ms][32 Byte Name]`.
  Mit Passwort sind die ersten 16 Byte lesbar (AAD), der Name ist verschlüsselt; nur geprüft angenommen.
- **SKYT** Uhrabgleich, Folger viermal je Sekunde: `[SKYT][u8 Version][u8 0 = Frage, 1 = Antwort][u16][u32 Gruppe][i32 Abweichung µs][i64 t1][i64 t2]`.
  offset = t2 − (t1 + t3)/2; der Folger nimmt die Messung mit der kürzesten Laufzeit und eine Ausgleichsgerade
  über die letzte Minute (Gangabweichung der Quarze). Der Leiter antwortet mit `t2` = seine Uhr beim Empfang.
- **SKYM** Ton des Leiters: `[SKYM][u8 Version][u8 Format][u8 Kanäle][u8 Flags][u32 Rate][u32 Gruppe][u32 Frame][i64 Spielzeit µs]` +
  200 Frames S24 (4,2 ms, 240 Pakete/s; verschlüsselt, wenn Flags & 1: danach Nonce 12 + Chiffrat + Prüfsumme 16,
  Kopf ist AAD). Frame `Frame` erklingt in allen Räumen zur Leiterzeit `Spielzeit` (= Mischzeitpunkt +
  Gruppenverzögerung). Pakete, die weniger als 25 ms vor ihrer Spielzeit verschickt würden, verwirft der Leiter.

- **SKYL** Nachforderung, Folger → Leiter: `[SKYL][u8 Version][u8 Anzahl][u16][u32 Gruppe][8 × (u32 Start-Frame, u32 Frames)]`.
  Der Folger meldet eine Lücke 15 ms nach dem Erkennen (vertauschte Pakete lösen so keine aus) und noch zweimal
  alle 25 ms, solange sie fehlt. Der Leiter schickt die Pakete aus seinem Ring (128 × 4,2 ms ≈ 0,5 s) neu
  verschlüsselt an diesen Folger, nur an Mitglieder, höchstens 48 je 100 ms. Simulation mit 3 % Verlust: ohne
  Nachforderung SINAD 14 dB beim Folger, mit 92,8 dB = wie der Leiter, 0 überbrückte Frames.

### Verschlüsselung der Räume

ChaCha20-Poly1305 nach RFC 8439 (`core/chachapoly`, reine Software), mit eigenem Schlüssel:
`PBKDF2-HMAC-SHA256(Passwort, "SkyAudio-Raum-v1", 10000 Runden, 32 Byte)`. Nonce = 8 Byte Zufall je Start +
uint32-Zähler, Wiedereinspielschutz wie bei `SKYE`. Geprüft gegen den RFC-Testvektor (Host-Test) und gegen OpenSSL
(`tools/room_follower` entschlüsselt mit `EVP_chacha20_poly1305`).

### Folger-Regelung

Der Folger schätzt die echte Frame-Rate des Leiters aus `Frame` gegen `Spielzeit` (über ~30 s) und regelt den Rest
mit einem PI-Regler über den Resampler (±3000 ppm). Nötig, weil der I2S-Takt des ESP gemessen 1300–2250 ppm unter
48 kHz liegt. Ab 20 ms Abweichung rastet er hart neu ein.

### Messungen

- Host-Test (Folgeuhr +80 ppm, Leiter-DAC −2246 ppm, WLAN 2–25 ms, 3 % Verlust): Versatz < 0,3 ms.
- Echt (ESP-Leiter → PC-Folger `tools/room_follower`, 3 min): Abweichung nach 45 s Median 0,14 ms, 95 % < 0,6 ms;
  Reserve bis zur Spielzeit Median 143 ms bei 150 ms Verzögerung; kein Paket abgewiesen oder verworfen.
  Anlaufphase (erste ~40 s) noch bis 12 ms, bis Gang und Rate geschätzt sind.

### Aufteilung auf dem ESP32-S3

Kern 0: WLAN, lwIP, Webserver, Netzwerk-Task (Sender entschlüsseln). Kern 1: Ton-Task (Prio 20) und Raum-Task
(Prio 19, verschlüsseln und senden). Der Raum-Task lag zuerst auf Kern 0, dort fiel der Leerlauf auf 0 (Watchdog).
