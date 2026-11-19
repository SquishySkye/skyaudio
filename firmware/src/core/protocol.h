// SkyAudio-Netzwerkprotokoll (Version 1). Beschreibung für Menschen: docs/PROTOKOLL.md
//
// Alles läuft über einen einzigen UDP-Port. Das erste 32-Bit-Wort unterscheidet die Pakete:
//   SKYA  Audio oder Stream-Ende (Header + PCM)
//   SKYQ  Geräte-Suche eines Senders
//   SKYR  Antwort des Geräts (JSON)
// Alle Zahlen sind Little Endian – das ist auf ESP32, PC und Android ohnehin die native Reihenfolge.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace skyaudio {

constexpr uint16_t kUdpPort = 7355;
constexpr uint8_t kProtocolVersion = 1;

constexpr uint32_t kMagicAudio = 0x41594B53;  // "SKYA"
constexpr uint32_t kMagicQuery = 0x51594B53;  // "SKYQ"
constexpr uint32_t kMagicReply = 0x52594B53;  // "SKYR"
// Verschlüsseltes Audio- oder Stop-Paket (AES-256-GCM). Aufbau:
//   [20 Byte PacketHeader, magic = SKYE, unverschlüsselt aber mitgeprüft (AAD)]
//   [12 Byte Nonce: 8 Byte Zufall je Stream + 4 Byte Paketzähler, Little Endian]
//   [verschlüsselte PCM-Daten][16 Byte GCM-Prüfsumme]
// Der Empfänger prüft, entschlüsselt und reicht danach ein gewöhnliches SKYA-Paket an den Audiokern weiter.
constexpr uint32_t kMagicEncrypted = 0x45594B53;  // "SKYE"
// Wie SKYE (gleicher Aufbau: Kopf, Nonce 12, Chiffrat, Prüfsumme 16), aber ChaCha20-Poly1305 statt AES-256-GCM.
// Auf dem ESP32-S3 in Software rund 3× schneller (1 KB: 304 statt 888 µs), erst damit reicht Kern 0 für Hi-Res
// (96 kHz/24 Bit). Der Empfänger nimmt beide an; Sender nehmen SKYX, wenn die Suche "chacha20" meldet.
constexpr uint32_t kMagicEncryptedChaCha = 0x58594B53;  // "SKYX"

// Rückmeldung Gerät → Sender, etwa einmal je Sekunde an den aktiven Sender (an dessen Absenderadresse):
//   [SKYF][u8 Version][u8 Paketfaktor 1|2][u8 Funkstufe 0..2][u8 höchste Bittiefe 16|24|32][u32 senderId]
// Paketfaktor 2: Der Sender soll je zwei Grundpakete zu einem zusammenfassen. Das halbiert die Zahl der
// Funkübertragungen, wenn das Signal schwach ist. Ein Sender, der die Meldung nicht kennt, ignoriert sie.
// Unverschlüsselt: Eine gefälschte Meldung kann nur die Pakete vergrößern, also ein paar ms Latenz kosten.
constexpr uint32_t kMagicFeedback = 0x46594B53;  // "SKYF"
struct FeedbackPacket {
  uint32_t magic;
  uint8_t version;
  uint8_t packMultiplier;
  uint8_t linkLevel;
  uint8_t maxBits;  // Sender sollen höchstens so viele Bit schicken (früher "frei", 0 = keine Angabe)
  uint32_t senderId;
  // Höchste Rate, die der Sender gerade schicken soll (48000 oder 96000, siehe core/rate_policy.h; Familie
  // 44,1 kHz entsprechend 44100/88200). Neu angehängt: Ältere Sender lesen nur die ersten 12 Byte.
  uint32_t maxRate;
};
static_assert(sizeof(FeedbackPacket) == 16, "Wire-Format: Rückmeldung muss genau 16 Byte groß sein");
constexpr size_t kFeedbackLegacyBytes = 12;  // Länge ohne maxRate (ältere Firmware)

// Nachforderung Gerät → Sender: Diese Frames fehlen, bitte die Pakete dazu noch einmal schicken.
//   [SKYN][u8 Version][u8 Anzahl 1..8][u16 frei][u32 senderId] + Anzahl × [u32 erster Frame][u32 Frames]
// Der Sender schickt die gespeicherten Pakete Byte für Byte erneut (auch verschlüsselt: gleiche Nonce, gleicher
// Inhalt, also kein Sicherheitsproblem). Sender ohne Unterstützung ignorieren die Meldung.
constexpr uint32_t kMagicNack = 0x4E594B53;  // "SKYN"
constexpr size_t kMaxNackRanges = 8;
struct NackRange {
  uint32_t start;
  uint32_t frames;
};
struct NackHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t count;
  uint16_t reserved;
  uint32_t senderId;
};
static_assert(sizeof(NackHeader) == 12 && sizeof(NackRange) == 8, "Wire-Format: Nachforderung");
constexpr size_t kNonceBytes = 12;
constexpr size_t kTagBytes = 16;
constexpr size_t kCryptoOverhead = kNonceBytes + kTagBytes;

// Schlüssel = PBKDF2-HMAC-SHA256(Passwort, kKeySalt, kKeyIterations, 32 Byte). Fester Salt, damit dasselbe
// Passwort auf mehreren Empfängern gilt. Die Iterationen bremsen nur das Durchprobieren von Passwörtern.
constexpr char kKeySalt[] = "SkyAudio-Schluessel-v1";
// Eigener Schlüssel für SKYX (gleiches Passwort, anderer Salt): AES und ChaCha teilen nie einen Schlüssel.
constexpr char kChaChaKeySalt[] = "SkyAudio-ChaCha-v1";
constexpr uint32_t kKeyIterations = 10000;
constexpr size_t kKeyBytes = 32;
// Eigener Schlüssel für die Raumpakete (ChaCha20-Poly1305, siehe chachapoly.h): gleiches Passwort, anderer Salt.
// So teilen sich AES-GCM und ChaCha20 nie einen Schlüssel.
constexpr char kRoomKeySalt[] = "SkyAudio-Raum-v1";

// Größtes Paket, das ohne IP-Fragmentierung durchs WLAN passt (MTU 1500 - IP 20 - UDP 8).
// Fragmente wären teuer: Geht eines verloren, ist das ganze Paket weg.
constexpr size_t kMaxPacketBytes = 1472;

// Empfohlene Paketgröße der Sender: 2,5 ms bei 48 kHz. Die Dauer eines Pakets ist feste Latenz, weil der
// Sender es erst voll sammeln muss. Kleiner lohnt nicht: Dann überwiegt der Kopf, und das WLAN wird unnötig belegt.
constexpr uint32_t kFramesPerPacket = 120;

enum class PacketType : uint8_t {
  Audio = 0,
  Stop = 1,   // Sender beendet den Stream; das Gerät gibt seinen Platz sofort frei
  Hello = 2,  // Gerätekennung und Name (HelloPayload), etwa alle 2 s; ältere Firmware ignoriert es
};

// Nutzdaten eines Hello-Pakets (Typ 2, gleicher Kopf wie Audio, also mit Passwort auch verschlüsselt und damit
// nicht fälschbar). Die Gerätekennung bleibt über Neustarts gleich (anders als senderId), daran hängen
// Lautstärke und Vorrang je Gerät, die der Empfänger sich merkt.
constexpr size_t kDeviceNameBytes = 32;
struct HelloPayload {
  uint64_t deviceId;               // zufällig beim ersten Start des Senders, dann gespeichert; 0 = unbekannt
  char name[kDeviceNameBytes];     // UTF-8, mit Nullen aufgefüllt (nicht zwingend nullterminiert)
};
static_assert(sizeof(HelloPayload) == 40, "Wire-Format: Hello");

// Steuerung Gerät → Sender: [SKYC][u8 Version][u8 Befehl][u16 frei][u32 senderId]
// Befehl 1 = Pause: Ein anderes Gerät hat Vorrang, der Sender soll seine Wiedergabe anhalten (Medientaste Pause).
// Sender ohne Unterstützung ignorieren die Meldung; dann bleibt es beim Stummschalten im Empfänger.
constexpr uint32_t kMagicControl = 0x43594B53;  // "SKYC"
constexpr uint8_t kControlPause = 1;
struct ControlPacket {
  uint32_t magic;
  uint8_t version;
  uint8_t command;
  uint16_t reserved;
  uint32_t senderId;
};
static_assert(sizeof(ControlPacket) == 12, "Wire-Format: Steuerung");

enum class SampleFormat : uint8_t {
  S16 = 0,  // 16 Bit, 2 Byte je Kanal
  S24 = 1,  // 24 Bit gepackt, 3 Byte je Kanal
  S32 = 2,  // 32 Bit, 4 Byte je Kanal (volle Eingangsbreite des PCM5102A)
};

// Kopf jedes Audio-Pakets. Wird per memcpy gelesen, deshalb ohne Lücken aufgebaut.
struct PacketHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t type;
  uint8_t format;
  uint8_t channels;
  uint32_t sampleRate;
  uint32_t senderId;    // zufällig je Stream, wechselt beim Neustart des Senders
  uint32_t frameIndex;  // laufende Nummer des ersten Frames im Paket (darf überlaufen)
};
static_assert(sizeof(PacketHeader) == 20, "Wire-Format: Header muss genau 20 Byte groß sein");

inline size_t bytesPerSample(SampleFormat format) {
  return format == SampleFormat::S32 ? 4 : (format == SampleFormat::S24 ? 3 : 2);
}

// Hi-Res bis 96 kHz. Der PCM5102A könnte 384 kHz, aber bei 192 kHz reicht die Rechenzeit des ESP32-S3 nicht
// (gemessen: Kern 0 voll, Task-Watchdog), und hörbar besser ist es nicht.
inline bool isSupportedRate(uint32_t rate) {
  return rate == 44100 || rate == 48000 || rate == 88200 || rate == 96000;
}

}  // namespace skyaudio
