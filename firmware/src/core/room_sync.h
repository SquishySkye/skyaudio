// Mehrere Räume synchron: ein Empfänger führt die Gruppe ("Leiter"), die anderen folgen ihm taktgenau.
//
//   Sender ─► Leiter: Mischer ─► RoomTap ─┬─► eigene Ausgabe, um delay verzögert
//                                         └─► SKYM-Pakete (PCM + "spielen bei Leiterzeit T") ─► Folger
//   Folger: ClockSync (Uhrabgleich per SKYT) + SyncLane (spielt Frame F zur Leiterzeit T(F)) ─► eigene Ausgabe
//
// Der Leiter verschickt sein fertig gemischtes Signal (vor Raumklang, EQ und Lautstärke: die stellt jeder Raum
// selbst ein) zusammen mit dem Zeitpunkt, an dem jeder Frame erklingen soll. Alle Räume, auch der Leiter selbst,
// spielen jeden Frame genau delay nach dem Mischen: Die Zeit braucht das WLAN, um ihn überall hinzubringen.
// Ein Folger rechnet die Leiterzeit mit ClockSync in seine eigene Uhr um und regelt seinen Resampler so nach,
// dass er immer genau den Frame spielt, der gerade dran ist. Fehler ≥ 20 ms: neu einrasten.
//
// Sender (PC, Handy) ändern sich dafür nicht: Sie schicken wie gewohnt an den Leiter.
//
// Kennt weder Arduino noch FreeRTOS: dieselben Zeilen laufen in den Host-Tests (Synchronität messbar).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "jitter_buffer.h"
#include "protocol.h"
#include "resampler.h"

namespace skyaudio {

constexpr uint32_t kMagicRoomAudio = 0x4D594B53;  // "SKYM": Leiter → Folger, Ton mit Spielzeitpunkt
constexpr uint32_t kMagicRoomTime = 0x54594B53;   // "SKYT": Uhrabgleich Folger ↔ Leiter
constexpr uint32_t kMagicRoomGroup = 0x47594B53;  // "SKYG": Gruppe beitreten/verlassen
constexpr uint32_t kMagicRoomNack = 0x4C594B53;   // "SKYL": Folger → Leiter, fehlende Tonpakete nachfordern
constexpr uint8_t kRoomFlagSealed = 1;            // Rest des Pakets ist AES-GCM-verschlüsselt (Audio-Passwort)
// 200 Frames (4,2 ms bei 48 kHz): 240 statt 400 Pakete pro Sekunde und Raum schonen Funk und Prozessor; mit Kopf und
// Verschlüsselung 1260 Byte, also noch ohne Aufteilung im WLAN.
constexpr uint32_t kRoomFramesPerPacket = 200;

// Kopf eines Tonpakets des Leiters. Danach PCM (format, channels), bei kRoomFlagSealed verschlüsselt.
struct RoomAudioHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t format;       // SampleFormat (S24 im Normalfall: der PCM5102A löst real ~19 Bit auf)
  uint8_t channels;
  uint8_t flags;
  uint32_t sampleRate;
  uint32_t groupId;     // zufällig je Gruppe; Folger nehmen nur Pakete ihrer Gruppe an
  uint32_t frameIndex;  // laufende Nummer des ersten Frames im Signal des Leiters
  int64_t playAtUs;     // Leiteruhr (µs seit dessen Start): dann erklingt frameIndex überall
};
static_assert(sizeof(RoomAudioHeader) == 32, "Wire-Format: Raum-Tonpaket");

// Uhrabgleich wie bei NTP: Folger schickt t1 (seine Uhr), Leiter antwortet mit t2 (seine Uhr beim Empfang).
// Der Folger misst t3 beim Empfang der Antwort; offset = t2 − (t1 + t3) / 2. Unverschlüsselt: Eine gefälschte
// Antwort könnte höchstens einen Raum kurz versetzen, keinen Ton einschleusen.
struct RoomTimePacket {
  uint32_t magic;
  uint8_t version;
  uint8_t type;         // 0 = Anfrage, 1 = Antwort
  uint16_t reserved;
  uint32_t groupId;
  int32_t errorUs;      // Anfrage: aktuelle Abweichung des Folgers (Anzeige beim Leiter)
  int64_t t1;
  int64_t t2;
};
static_assert(sizeof(RoomTimePacket) == 32, "Wire-Format: Uhrabgleich");

// Gruppe: Leiter lädt jede Sekunde ein (beitreten = Herzschlag), Folger meldet "verlassen" an den Leiter.
constexpr uint8_t kRoomJoin = 1;
constexpr uint8_t kRoomLeave = 2;
struct RoomGroupPacket {
  uint32_t magic;
  uint8_t version;
  uint8_t command;
  uint8_t flags;        // kRoomFlagSealed: die ersten kRoomGroupClear Byte bleiben lesbar (geprüft), leaderName
                        // wird verschlüsselt; dazwischen die Nonce, am Ende die Prüfsumme (AudioCrypto::sealRoom)
  uint8_t reserved;
  uint32_t groupId;
  uint32_t delayMs;     // Verzögerung der Gruppe (Leiter gibt sie vor)
  char leaderName[kDeviceNameBytes];
};
static_assert(sizeof(RoomGroupPacket) == 48, "Wire-Format: Gruppe");
// Lesbarer Teil einer Einladung; der Name dahinter ist der verschlüsselte Inhalt. Nie leer verschlüsseln: Die
// AES-Hardware des ESP32-S3 (mit DMA) wartet bei Länge 0 sonst endlos (Task-Watchdog, Neustart).
constexpr size_t kRoomGroupClear = 16;

// Nachforderung eines Folgers: Frame-Bereiche, deren Pakete fehlen. Der Leiter schickt sie aus seinem Paketring
// noch einmal (neu verschlüsselt, frische Nonce). Ohne Inhalt, der geheim wäre; der Leiter nimmt sie nur von
// Mitgliedern seiner Gruppe an und begrenzt die Menge.
struct RoomNackPacket {
  uint32_t magic;
  uint8_t version;
  uint8_t count;       // gültige Einträge in ranges
  uint16_t reserved;
  uint32_t groupId;
  NackRange ranges[kMaxNackRanges];
};
static_assert(sizeof(RoomNackPacket) == 76, "Wire-Format: Raum-Nachforderung");

// --- Folger: merkt sich Lücken im Paketstrom und sagt, wann sie nachgefordert werden sollen ---
// Netzwerk-Task: onPacket für jedes Tonpaket, collect regelmäßig. Ein Paket fehlt, wenn nach ihm schon ein
// späteres kam. Nachgefordert wird nach kFirstDelayMs (vertauscht ankommende Pakete sollen keine Nachforderung
// auslösen; in der Simulation waren das sonst 9 von 10) und dann noch zweimal im Abstand von kRetryMs, solange
// es im Puffer fehlt (isMissing). Bei 150 ms Gruppenverzögerung bleiben dafür ~140 ms.
class RoomGapTracker {
 public:
  static constexpr int kMaxGaps = 16;
  static constexpr uint32_t kFirstDelayMs = 15;
  static constexpr uint32_t kRetryMs = 25;
  static constexpr int kMaxTries = 3;

  void reset() { haveExpected_ = false; count_ = 0; }
  void onPacket(uint32_t frameIndex, uint32_t frames, uint32_t sampleRate, uint32_t nowMs);
  // Schreibt fällige Bereiche nach out (höchstens max) und liefert ihre Anzahl.
  template <typename IsMissing>
  size_t collect(NackRange* out, size_t max, uint32_t nowMs, IsMissing&& isMissing) {
    size_t written = 0;
    for (int i = 0; i < count_;) {
      Gap& gap = gaps_[i];
      const bool missing = isMissing(gap.start, gap.frames);
      const bool expired = gap.tries >= kMaxTries && nowMs - gap.lastSentMs >= kRetryMs;
      if (!missing || expired) {
        gaps_[i] = gaps_[--count_];  // erledigt (angekommen) oder aufgegeben
        continue;
      }
      const bool due = gap.tries == 0 ? nowMs - gap.createdMs >= kFirstDelayMs
                                      : gap.tries < kMaxTries && nowMs - gap.lastSentMs >= kRetryMs;
      if (written < max && due) {
        out[written++] = NackRange{gap.start, gap.frames};
        gap.lastSentMs = nowMs;
        ++gap.tries;
      }
      ++i;
    }
    return written;
  }
  uint32_t requested() const { return requested_; }

 private:
  struct Gap {
    uint32_t start;
    uint32_t frames;
    uint32_t createdMs;
    uint32_t lastSentMs;
    int tries;
  };
  Gap gaps_[kMaxGaps];
  int count_ = 0;
  bool haveExpected_ = false;
  uint32_t expected_ = 0;  // nächster erwarteter Frame (Ende des neuesten Pakets)
  uint32_t requested_ = 0; // Statistik: so viele Lücken erkannt
};

// --- Uhrabgleich des Folgers ---
class ClockSync {
 public:
  void reset();
  // t1: eigene Uhr beim Senden, t2: Leiteruhr, t3: eigene Uhr beim Empfang (alles µs).
  void addSample(int64_t t1, int64_t t2, int64_t t3);
  bool valid() const { return valid_.load(std::memory_order_acquire); }
  // Eigene Uhrzeit → Leiterzeit (mit geschätzter Gangabweichung zwischen den Quarzen).
  int64_t toLeader(int64_t localUs) const;
  // Gangabweichung Leiter gegen eigene Uhr in ppm (für den Resampler).
  double driftPpm() const { return driftPpm_.load(std::memory_order_relaxed); }
  int64_t lastRttUs() const { return lastRtt_.load(std::memory_order_relaxed); }

 private:
  static constexpr int kWindow = 16;  // Bestwert (kürzeste Laufzeit) aus den letzten 16 Messungen (4 s)
  struct Sample {
    int64_t localUs = 0;
    int64_t offset = 0;
    int64_t rtt = INT64_MAX;
  };
  Sample samples_[kWindow];
  int next_ = 0;
  int count_ = 0;
  // Gültiger Bezug, von toLeader() aus einem anderen Task gelesen: Sequenzzähler statt Sperre.
  std::atomic<uint32_t> seq_{0};
  int64_t refLocal_ = 0;
  int64_t refOffset_ = 0;
  std::atomic<double> driftPpm_{0.0};
  std::atomic<bool> valid_{false};
  std::atomic<int64_t> lastRtt_{0};
  // Gangabweichung: Ausgleichsgerade durch Bestwerte der letzten ~60 s (je einer alle 2 s). Über so eine lange
  // Strecke mittelt sich das Rauschen der WLAN-Laufzeiten heraus (über 4 s lag es bei ±100 ppm).
  static constexpr int kDriftPoints = 30;
  struct DriftPoint {
    int64_t localUs = 0;
    int64_t offset = 0;
  };
  DriftPoint drift_[kDriftPoints];
  int driftNext_ = 0;
  int driftCount_ = 0;
  int64_t lastDriftPointUs_ = INT64_MIN / 2;
  int64_t fitLocal_ = 0;    // geglätteter Bezugspunkt (Ausgleichsgerade)
  int64_t fitOffset_ = 0;
  bool fitValid_ = false;
};

// --- Folger: spielt das Signal des Leiters zeitgenau ---
class SyncLane {
 public:
  void init(StereoFrame* ring, uint32_t capacity);

  // Netzwerk-Task: entschlüsseltes Tonpaket des Leiters.
  void onPacket(const RoomAudioHeader& header, const uint8_t* pcm, size_t bytes, uint32_t nowMs);

  // Audio-Task: frames Ausgabe-Frames, deren erster zur eigenen Zeit heardAtUs zu hören ist.
  void render(float* out, uint32_t frames, int64_t heardAtUs, uint32_t outRate, const ClockSync& clock, uint32_t nowMs);

  bool active(uint32_t nowMs) const;
  uint32_t sourceRate() const { return rate_.load(std::memory_order_relaxed); }
  // Geschätzte echte Frame-Rate des Leiters (Hz, in Leiterzeit); 0 = noch keine Schätzung.
  double measuredRate() const { return rateEstimate_.load(std::memory_order_relaxed); }
  int32_t errorUs() const { return errorUs_.load(std::memory_order_relaxed); }  // + = zu spät
  bool locked() const { return locked_.load(std::memory_order_relaxed); }
  // Fehlt im Puffer ein Frame aus diesem Bereich (für die Nachforderung, aus dem Netzwerk-Task)?
  bool missing(uint32_t start, uint32_t frames) const { return buffer_.missingAny(start, frames); }
  uint32_t relocks() const { return relocks_.load(std::memory_order_relaxed); }
  uint32_t concealed() const { return concealed_.load(std::memory_order_relaxed); }

 private:
  static constexpr uint32_t kTimeoutMs = 500;     // so lange ohne Paket: Ton ausblenden
  static constexpr double kRelockSeconds = 0.020; // größere Abweichung: springen statt nachregeln
  // P-Anteil: Restabweichung in etwa 2 s ausregeln. Die gemessene Abweichung springt mit jedem Uhrabgleich und
  // jedem Paket um einige 100 µs; direkt nachgeregelt (vorher 0,5 s, ungefiltert) wackelte die Wiedergabe mit
  // 86 µs Jitter (Simulation), das sind Verzerrungen bei hohen Tönen. Deshalb gefiltert (kErrorFilterSeconds,
  // zwei Stufen) und ruhiger geregelt. Phasenreserve des Regelkreises so rund 60°.
  static constexpr double kPullSeconds = 2.0;
  static constexpr double kErrorFilterSeconds = 0.3;
  double errorFilter1_ = 0.0, errorFilter2_ = 0.0;  // geglättete Abweichung in s (nur Audio-Task)
  // I-Anteil: zieht eine bleibende Ratenabweichung (Leiter-Takt, Fehler der Gang-Schätzung) in ~10 s heraus.
  // Gemessen schwankte die echte Rate des Leiters zwischen Läufen (−1338 / −2246 ppm), die Schätzung allein
  // braucht ~30 s; ohne I-Anteil lief die Abweichung in der Zeit bis zum Neu-Einrasten (20 ms).
  static constexpr double kIntegralSeconds = 10.0;
  static constexpr double kMaxCorrectionPpm = 3000.0;  // ±3000 ppm = ±5 Cent, unhörbar
  double integral_ = 0.0;  // ∫ Abweichung dt in Sekunden² (nur Audio-Task)

  bool pullFrame(float& left, float& right);

  JitterBuffer buffer_;
  SincResampler resampler_;
  // Bezugspunkt aus dem letzten Paket: Frame anchorFrame_ erklingt zur Leiterzeit anchorPlayAt_.
  // Geschrieben vom Netzwerk-Task, gelesen vom Audio-Task; der Sequenzzähler verhindert halbe Werte.
  std::atomic<uint32_t> anchorSeq_{0};
  uint32_t anchorFrame_ = 0;
  int64_t anchorPlayAt_ = 0;
  std::atomic<uint32_t> rate_{48000};
  // Echte Frame-Rate des Leiters in Leiterzeit, geschätzt aus Frame-Nummer gegen Spielzeit der Pakete (0 = noch
  // keine). Der I2S-Takt des ESP32-S3 liegt gemessen 2246 ppm unter 48 kHz, die Regelung darf nur ±1000 ppm
  // nachziehen: Ohne diese Schätzung lief der Folger langsam weg und musste alle ~80 s neu einrasten.
  static constexpr int kRatePoints = 32;   // je ein Punkt pro Sekunde Spielzeit → Schätzung über ~30 s
  struct RatePoint {
    uint32_t frame = 0;
    int64_t playAtUs = 0;
  };
  RatePoint ratePoints_[kRatePoints];
  int rateNext_ = 0;
  int rateCount_ = 0;
  std::atomic<double> rateEstimate_{0.0};
  std::atomic<uint32_t> lastPacketMs_{0};
  std::atomic<bool> haveAnchor_{false};
  std::atomic<uint32_t> resetRequest_{0};  // Netzwerk-Task bittet den Audio-Task, neu einzurasten
  std::atomic<uint32_t> resetAck_{0};      // Audio-Task hat den Puffer geleert (Netzwerk-Task darf schreiben)
  uint32_t resetSeen_ = 0;
  uint32_t pendingStart_ = 0;              // ab diesem Frame neu beginnen

  // Audio-Task
  uint32_t readFrame_ = 0;   // nächster Frame, den pullFrame liefert
  std::atomic<bool> locked_{false};
  float gain_ = 0.f;         // Ein-/Ausblenden
  float heldLeft_ = 0.f;     // letzter Wert (Verdeckung, Ausblenden)
  float heldRight_ = 0.f;
  float resumeBlend_ = 1.f;  // nach einer Lücke weich zurück ins echte Signal
  std::atomic<int32_t> errorUs_{0};
  std::atomic<uint32_t> relocks_{0};
  std::atomic<uint32_t> concealed_{0};
};

// --- Leiter: verzögert die eigene Ausgabe und packt das Signal für die Folger ---
class RoomTap {
 public:
  // delayStorage: capacity Stereo-Frames (float, verschachtelt), packetStorage: packetSlots × kRoomPacketBytes.
  static constexpr size_t kRoomPacketBytes = sizeof(RoomAudioHeader) + kRoomFramesPerPacket * 3 * 2;  // S24 Stereo
  void init(float* delayStorage, uint32_t capacityFrames, uint8_t* packetStorage, uint32_t packetSlots);
  void setGroup(uint32_t groupId) { groupId_.store(groupId, std::memory_order_relaxed); }
  void setDelayMs(uint32_t ms) { delayMs_.store(ms, std::memory_order_relaxed); }
  uint32_t delayMs() const { return delayMs_.load(std::memory_order_relaxed); }

  // Audio-Task: nimmt das gemischte Signal (frames Frames, erster Frame "jetzt" zu hören bei heardAtUs) auf,
  // packt es in Pakete mit Spielzeit heardAt + delay und ersetzt den Block durch das um delay verzögerte Signal.
  void process(float* inout, uint32_t frames, int64_t heardAtUs, uint32_t rate);
  // Noch hörbares Signal in der Verzögerung (nach dem Ende des Tons noch so lange weiter füttern).
  bool draining() const { return silentFrames_ < delayFrames_ + kRoomFramesPerPacket; }
  // Nur beim Einrichten (noch kein Netzwerk-Task): leert alles, auch den Paketring.
  void reset();
  // Audio-Task beim Rollenwechsel: leert nur die Verzögerung und das angefangene Paket. Die Zeiger des Paketrings
  // gehören zur Hälfte dem Netzwerk-Task und bleiben deshalb unangetastet (sonst Wettlauf, siehe takePacket).
  void restartAudio();

  // Netzwerk-Task: nächstes fertiges Paket; false = keins da. Bleibt bis zum nächsten Aufruf gültig.
  bool takePacket(const uint8_t*& data, size_t& length);
  // Netzwerk-Task, für Nachforderungen: kopiert das schon verschickte Paket, das frame enthält, nach out
  // (kRoomPacketBytes). false = nicht mehr im Ring (zu alt) oder noch nicht fertig.
  bool copyPacketWith(uint32_t frame, uint8_t* out) const;

 private:
  float* delay_ = nullptr;
  uint32_t capacity_ = 0;
  uint32_t write_ = 0;
  uint32_t delayFrames_ = 0;
  uint32_t silentFrames_ = UINT32_MAX / 2;
  std::atomic<uint32_t> delayMs_{120};
  std::atomic<uint32_t> groupId_{0};

  // Paketring: Audio-Task schreibt (head_), Netzwerk-Task liest (tail_).
  uint8_t* packets_ = nullptr;
  uint32_t slots_ = 0;
  std::atomic<uint32_t> head_{0};
  std::atomic<uint32_t> tail_{0};
  uint32_t fill_ = 0;        // Frames im angefangenen Paket
  bool pendingTake_ = false; // Netzwerk-Task verschickt gerade das Paket an tail_
  uint32_t frameIndex_ = 0;  // laufende Nummer des nächsten Frames
};

}  // namespace skyaudio
