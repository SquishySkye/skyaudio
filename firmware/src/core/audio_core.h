// Herz des Empfängers: vom UDP-Paket bis zum fertigen Ausgangssignal.
//
//   onPacket() ─► JitterBuffer ─► Verdeckung ─► Resampler ─► Raumklang ─► EQ ─► Lautstärke ─► Limiter ─► render()
//
// Diese Klasse kennt weder Arduino noch FreeRTOS. Dadurch laufen dieselben Zeilen auch in den Host-Tests
// und im Simulator (tools/sim_receiver.cpp), mit denen die Sender ohne ESP geprüft werden.
//
// Threading: onPacket() und render() laufen in je einem eigenen Task. setParams() und alle Abfragen
// dürfen aus beliebigen Tasks kommen.
#pragma once

#include <atomic>
#include <cstdint>

#include "clock_tracker.h"
#include "equalizer.h"
#include "jitter_buffer.h"
#include "protocol.h"
#include "resampler.h"
#include "virtual_surround.h"

namespace skyaudio {

// Alles, was der Nutzer zur Laufzeit ändern kann.
struct DspParams {
  float volume = 0.6f;      // 0..1, wahrgenommene Lautstärke (intern kubische Kurve)
  bool muted = false;
  float balance = 0.f;      // -1 links .. +1 rechts
  bool mono = false;
  bool swapChannels = false;
  bool limiter = true;
  bool eqEnabled = true;
  float preampDb = 0.f;     // -24..+12 dB, wirkt vor dem EQ
  float eqGainsDb[kEqBands] = {0.f};
  bool autoLatency = true;  // Puffer lernt selbst, wie wenig das Netz verträgt
  uint32_t latencyMs = 20;  // feste Ziel-Latenz des Jitter-Puffers, gilt nur ohne autoLatency
  bool surround = false;    // virtueller 7.1-Raumklang für Kopfhörer
  float surroundRoom = 0.3f;  // 0..1, Raumhall-Anteil des Raumklangs
  bool adaptivePackets = true;  // bei schwachem Funk den Sender um doppelt große Pakete bitten
  // Was bei schlechterem Funk zuerst nachgibt: 0 = Verbindung (früh auf 16 Bit, größerer Puffer),
  // 1 = ausgewogen, 2 = Qualität (32 Bit so lange wie möglich, kleinerer Puffer).
  uint8_t linkPriority = 1;
  uint8_t maxBitsLimit = 32;  // Obergrenze des Nutzers (16, 24, 32); bei schlechtem Funk geht es trotzdem tiefer
};

enum class StreamState : uint8_t {
  Idle,       // kein Sender aktiv
  Buffering,  // Sender aktiv, Puffer füllt sich
  Playing,
};

// Zähler für die Weboberfläche; dürfen minimal veraltet sein.
struct StreamStats {
  StreamState state = StreamState::Idle;
  uint32_t sampleRate = 48000;
  uint8_t format = 0;
  uint32_t senderId = 0;
  uint32_t packets = 0;
  uint32_t bytes = 0;
  uint32_t latePackets = 0;
  uint32_t rejectedPackets = 0;  // von einem anderen Sender, während einer aktiv ist
  uint32_t malformedPackets = 0;
  uint32_t concealedFrames = 0;  // Frames, die durch Verlust fehlten
  uint32_t underruns = 0;
  uint32_t resyncs = 0;
  uint32_t fillFrames = 0;
  uint32_t targetFrames = 0;
  double clockPpm = 0.0;
  float peakLeft = 0.f;
  float peakRight = 0.f;
  uint8_t linkLevel = 0;       // 0 = gutes Funksignal, 1 = mittel, 2 = schwach (siehe AudioCore::linkLevel)
  uint8_t packMultiplier = 1;  // so viele Grundpakete soll der Sender zu einem zusammenfassen
  uint8_t maxBits = 32;        // höchste Bittiefe, um die das Gerät die Sender gerade bittet
  int8_t linkRssi = 0;         // geglättete Signalstärke in dBm, 0 = unbekannt
};

class AudioCore {
 public:
  enum class PacketResult {
    Accepted,
    Ignored,  // fremdes Paket oder Sitzungswechsel läuft gerade
    Stopped,  // Stream-Ende des aktiven Senders
  };

  // ringStorage muss ringCapacity Frames groß sein (Zweierpotenz).
  void init(StereoFrame* ringStorage, uint32_t ringCapacity);

  // Netzwerk-Task: verarbeitet ein empfangenes Paket. nowMs = monotone Uhr.
  PacketResult onPacket(const uint8_t* data, size_t length, uint32_t nowMs);

  // Audio-Task: erzeugt frames verschachtelte Stereo-Frames im Bereich -1..1.
  void render(float* out, uint32_t frames, uint32_t nowMs);

  // Beliebiger Task: übernimmt neue Einstellungen zum nächsten Audio-Block.
  void setParams(const DspParams& params);

  // Beliebiger Task: spielt zur Verdrahtungsprüfung 1 s links, dann 1 s rechts einen 1-kHz-Ton.
  void startTestTone() { toneRequest_.store(true, std::memory_order_relaxed); }

  // Beliebiger Task, etwa einmal je Sekunde: Signalstärke der WLAN-Verbindung in dBm (0 = unbekannt).
  // Daraus und aus den letzten Aussetzern ergibt sich die Funkstufe, nach der sich Puffer und Paketgröße richten.
  void setLinkRssi(int rssiDbm);

  // Wie viele Grundpakete ein Sender gerade zusammenfassen soll (1 oder 2). Größere Pakete halbieren die Zahl
  // der Funkübertragungen; bei schwachem Signal staut sich dann weniger im Router.
  uint8_t packMultiplier() const {
    if (!adaptivePackets_.load(std::memory_order_relaxed)) return 1;
    const uint8_t level = linkLevel_.load(std::memory_order_relaxed);
    // Qualität bündelt erst bei schwachem Funk, sonst schon ab "mittel".
    return level >= (priority_.load(std::memory_order_relaxed) == 2 ? 2 : 1) ? 2 : 1;
  }

  // Höchste Bittiefe, die ein Sender gerade schicken soll. Mehr Bit = mehr Daten im Funk:
  // 32 Bit sind doppelt so viel wie 16 Bit. Der PCM5102A löst real etwa 19 Bit auf.
  uint8_t maxBits() const {
    static constexpr uint8_t kBits[3][3] = {
        {24, 16, 16},  // Verbindung
        {32, 24, 16},  // ausgewogen
        {32, 32, 24},  // Qualität
    };
    const uint8_t byLink = kBits[priority_.load(std::memory_order_relaxed)][linkLevel_.load(std::memory_order_relaxed)];
    const uint8_t limit = bitsLimit_.load(std::memory_order_relaxed);
    return byLink < limit ? byLink : limit;
  }

  // Abtastrate, mit der der I2S-Ausgang gerade laufen muss.
  uint32_t outputRate() const { return outputRate_.load(std::memory_order_relaxed); }

  StreamStats stats() const;

  // Netzwerk-Task: Lücken, die jetzt beim aktiven Sender nachgefordert werden sollen (neu erkannt oder nach
  // einer Wartezeit noch immer offen). Liefert die Anzahl und die Kennung des Senders.
  size_t collectNacks(NackRange* out, size_t max, uint32_t nowMs, uint32_t& senderId);
  uint32_t maxLatencyMs() const;
  uint32_t nackedFrames() const { return statNacked_.load(std::memory_order_relaxed); }

 private:
  static constexpr uint32_t kSenderTimeoutMs = 500;  // danach darf ein anderer Sender übernehmen
  static constexpr uint32_t kIdleTimeoutMs = 2000;   // danach gilt der Stream als beendet
  static constexpr float kFadeSeconds = 0.005f;

  // Automatischer Puffer: Start sicher, dann per Messung abwärts. Zeiten in ms bzw. s.
  static constexpr uint32_t kAutoStartMs = 20;      // reicht auch für Sender, die in 20-ms-Schüben liefern
  static constexpr uint32_t kAutoFloorMs = 6;
  // Obergrenze nur für schlechten Funk (weit weg vom Router). Nah am Router bleibt der Puffer bei wenigen ms.
  // Je Priorität (Verbindung, ausgewogen, Qualität): "Verbindung" darf bis 800 ms puffern und überbrückt so
  // auch längere Funklöcher am Rand der Reichweite.
  static constexpr uint32_t kAutoCeilingMs[3] = {800, 300, 200};
  uint32_t autoCeilingMs() const;
  static constexpr uint32_t kAutoRaiseMs = 4;       // je Aussetzer oder verspätetem Paket
  static constexpr int32_t kAutoMarginMs = 3;       // diese Reserve bleibt über dem gemessenen Tiefststand
  static constexpr uint32_t kAutoLearnWindowS = 5;  // Messfenster, solange es keine Störung gab
  static constexpr uint32_t kAutoCalmWindowS = 60;  // Messfenster nach einer Störung
  static constexpr uint32_t kAutoMaxHoldS = 300;    // längste Sperre nach wiederholten Störungen

  // Funkstufen. Gut: nah am Router, kleinster Puffer, schnelles Absenken. Schwach: vorbeugend größerer Puffer.
  static constexpr int kRssiGood = -60;              // dBm, ab hier "gut"
  static constexpr int kRssiWeak = -70;              // dBm, darunter "schwach"
  static constexpr int kRssiHysteresis = 3;          // dB, damit die Stufe am Rand nicht hin und her springt
  // Mindestpuffer je Priorität (Verbindung, ausgewogen, Qualität) und Funkstufe (gut, mittel, schwach).
  static constexpr uint32_t kLevelFloorMs[3][3] = {{10, 30, 80}, {6, 15, 40}, {6, 10, 25}};
  static constexpr uint32_t kRecentIncidentS = 20;   // so lange zählt ein Aussetzer als "gerade eben"
  // Messfenster bei gutem Funk: kurz, damit die Latenz am Router schnell sinkt, aber lang genug, um
  // regelmäßige kleine Hänger (z. B. alle 7 s) mitzumessen. Nur mit bekannter Signalstärke.
  static constexpr uint32_t kGoodWindowS = 15;
  // So weit darf es bei gutem Funk je Fenster sinken. Groß, damit es nach der Rückkehr zum Router in einem
  // oder zwei Sprüngen geht; die Reserve über dem gemessenen Tiefststand bleibt dabei immer erhalten.
  static constexpr uint32_t kGoodMaxStepMs = 150;
  // Große Absenkungen (zurück am Router nach 200 ms Puffer) per Sprung: einmal kurz überblendet statt
  // minutenlang per Taktverschiebung. Kleinere Schritte bleiben unhörbar per Taktverschiebung.
  static constexpr uint32_t kSkipStepMs = 40;
  // Puffer steht so weit über dem Ziel (z. B. nach einem Funkstau, dessen Pakete alle auf einmal kamen):
  // überzählige Daten verwerfen, statt die Latenz minutenlang mitzuschleppen.
  static constexpr uint32_t kExcessMs = 15;
  static constexpr uint32_t kExcessWindowS = 2;
  // Längere Pausen sind kein Jitter, sondern Stille beim Sender (Musik pausiert, Sink ruht).
  static constexpr uint32_t kOutageLimitMs = 250;

  void handleSessionChange();
  void applyPendingParams();
  void updatePlaybackState(uint32_t nowMs, uint32_t blockFrames);
  void resolveUnderrun(uint32_t blockFrames);
  void updateAutoLatency(StreamState state, uint32_t blockFrames);
  void noteAutoIncident(uint32_t outageMs = 0);
  void updateLinkLevel(uint32_t blockFrames);
  void correctExcessFill(StreamState state, uint32_t blockFrames);
  void skipFrames(uint32_t frames);
  void resetAutoLatency();
  void resetAutoWindow();
  void pullFrame(float& left, float& right);
  void renderTone(float* out, uint32_t frames);
  void applyOutputStage(float* out, uint32_t frames);
  uint32_t targetFrames() const;

  JitterBuffer buffer_;
  SincResampler resampler_;
  Equalizer equalizer_;
  VirtualSurround surround_;
  ClockTracker clock_;

  // --- Nur vom Netzwerk-Task geschrieben ---
  uint32_t activeSender_ = 0;
  // Letztes Paket wird vom Audio-Task gelesen, deshalb atomar.
  std::atomic<uint32_t> lastPacketMs_{0};
  std::atomic<bool> senderActive_{false};
  std::atomic<uint32_t> statPackets_{0};
  std::atomic<uint32_t> statBytes_{0};
  std::atomic<uint32_t> statLate_{0};
  std::atomic<uint32_t> statRejected_{0};
  std::atomic<uint32_t> statMalformed_{0};
  std::atomic<uint8_t> format_{0};
  std::atomic<uint32_t> publicSender_{0};

  // --- Nachfordern (nur Netzwerk-Task) ---
  // Offene Lücken: nach kNackRetryMs erneut anfordern, höchstens kNackTries-mal, dann gilt sie als verloren.
  static constexpr size_t kNackSlots = 16;
  static constexpr uint32_t kNackRetryMs = 30;
  static constexpr uint8_t kNackTries = 3;
  static constexpr uint32_t kNackMaxGapFrames = 48000;  // größere Sprünge sind kein Verlust, sondern ein Neuanfang
  struct PendingNack {
    uint32_t start = 0;
    uint32_t frames = 0;
    uint32_t lastSentMs = 0;
    uint8_t tries = 0;   // 0 = Platz frei
    bool due = false;    // gerade erkannt, noch nicht verschickt
  };
  PendingNack nacks_[kNackSlots];
  std::atomic<uint32_t> statNacked_{0};
  void noteGap(uint32_t start, uint32_t frames);

  // --- Handshake für den Sitzungswechsel ---
  // Der Netzwerk-Task bestellt (requestedEpoch), der Audio-Task leert den Ring und quittiert (ackEpoch).
  // Bis dahin verwirft der Netzwerk-Task Pakete, damit clear() nicht gleichzeitig mit write() läuft.
  std::atomic<uint32_t> requestedEpoch_{0};
  std::atomic<uint32_t> ackEpoch_{0};
  uint32_t pendingStartIndex_ = 0;
  uint32_t pendingRate_ = 48000;

  // --- Nur vom Audio-Task geschrieben ---
  std::atomic<StreamState> state_{StreamState::Idle};
  std::atomic<uint32_t> outputRate_{48000};
  std::atomic<uint32_t> statConcealed_{0};
  std::atomic<uint32_t> statUnderruns_{0};
  std::atomic<uint32_t> statResyncs_{0};
  std::atomic<float> peakLeft_{0.f};
  std::atomic<float> peakRight_{0.f};
  std::atomic<double> clockPpm_{0.0};
  uint32_t ratePlaying_ = 48000;
  uint32_t lastTarget_ = 0;

  // Automatischer Puffer. Das Ziel ist atomar, weil stats() es aus einem anderen Task liest.
  std::atomic<uint32_t> autoTargetMs_{kAutoStartMs};
  std::atomic<bool> autoLatency_{true};
  uint32_t autoSender_ = 0;        // für diesen Sender gilt das Gelernte
  uint32_t autoIncidents_ = 0;
  uint32_t autoWindowSeconds_ = kAutoLearnWindowS;
  uint32_t autoWindowFrames_ = 0;
  uint32_t autoWindowMinFill_ = UINT32_MAX;
  uint32_t seenLate_ = 0;

  // Funkstufe. Die Signalstärke schreibt ein anderer Task, darum atomar; der Rest gehört dem Audio-Task.
  std::atomic<int> linkRssi_{0};
  std::atomic<uint8_t> linkLevel_{0};
  std::atomic<bool> adaptivePackets_{true};
  std::atomic<uint8_t> priority_{1};
  std::atomic<uint8_t> bitsLimit_{32};
  uint32_t framesSinceIncident_ = UINT32_MAX;
  uint32_t recentIncidents_ = 0;
  uint32_t excessWindowFrames_ = 0;
  uint32_t excessMinFill_ = UINT32_MAX;

  // Leerlauf wird erst gewertet, wenn klar ist, ob es ein Aussetzer oder eine Pause beim Sender war.
  bool underrunPending_ = false;
  uint32_t outageFrames_ = 0;

  float heldLeft_ = 0.f;      // Verdeckung: letzter Wert, klingt bei Lücken aus
  float heldRight_ = 0.f;
  float resumeBlend_ = 1.f;   // Überblendung zurück zum echten Signal nach einer Lücke
  float streamGain_ = 0.f;    // Ein-/Ausblenden bei Start und Ende des Streams
  float outputGainLeft_ = 0.f;
  float outputGainRight_ = 0.f;
  float limiterGain_ = 1.f;
  uint32_t toneFrame_ = 0;
  bool toneActive_ = false;
  double tonePhase_ = 0.0;
  std::atomic<bool> toneRequest_{false};

  // --- Einstellungen: Der Schreiber nimmt die Sperre, der Audio-Task versucht es nur ---
  // Hat der Audio-Task sie nicht bekommen, übernimmt er die Werte eben im nächsten Block. Er wartet nie.
  mutable std::atomic_flag paramsLock_ = ATOMIC_FLAG_INIT;
  DspParams pendingParams_;
  std::atomic<bool> paramsDirty_{false};
  DspParams params_;  // Arbeitskopie des Audio-Tasks
  std::atomic<uint32_t> latencyMs_{20};
  bool eqNeedsConfigure_ = true;
};

}  // namespace skyaudio
