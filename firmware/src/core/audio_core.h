// Herz des Empfängers: mehrere Sender gleichzeitig, gemischt zu einem Ausgangssignal.
//
//   Sender A ─► StreamLane ─┐
//   Sender B ─► StreamLane ─┼─► Lautstärke je Gerät × Vorrang-Regel (mit Überblendung) ─► Summe
//   Sender C ─► StreamLane ─┘        ─► Raumklang ─► EQ ─► Lautstärke ─► Limiter ─► render()
//
// Vorrang: Hat ein Gerät Vorrang (DspParams::priorityDevice) und spielt hörbar, oder gibt es keins und ein Gerät
// fängt neu an zu spielen, werden alle anderen je nach DspParams::mixMode leiser, stumm oder zusätzlich um eine
// Pause gebeten. Hört das vorrangige Gerät auf, blenden die anderen wieder ein. Jeder Wechsel wird überblendet.
//
// Kennt weder Arduino noch FreeRTOS: Dieselben Zeilen laufen in den Host-Tests und im Simulator.
// Threading: onPacket() im Netzwerk-Task, render() im Audio-Task, setParams() und Abfragen aus beliebigen Tasks.
#pragma once

#include <atomic>
#include <cstdint>

#include "equalizer.h"
#include "room_sync.h"
#include "stream_lane.h"
#include "virtual_surround.h"

namespace skyaudio {

// Was die Weboberfläche je laufendem Stream zeigt.
struct LaneInfo {
  uint32_t senderId = 0;           // 0 = Spur frei
  uint64_t deviceId = 0;           // aus dem Hello-Paket, 0 = Sender meldet sich nicht (ältere Version)
  char name[kDeviceNameBytes + 1] = {};
  StreamState state = StreamState::Idle;
  uint32_t sampleRate = 0;
  uint8_t format = 0;
  float level = 0.f;               // Spitzenpegel vor der Lautstärke
  float gain = 0.f;                // gerade wirksame Verstärkung der Spur (nach Überblendung)
  uint8_t role = 0;                // 0 = spielt normal, 1 = hat Vorrang, 2 = leiser, 3 = stumm, 4 = pausiert
  uint32_t fillFrames = 0;
  uint32_t targetFrames = 0;
  uint32_t underruns = 0;
};

class AudioCore {
 public:
  static constexpr int kMaxLanes = 4;  // je etwa 512 KB PSRAM-Puffer und ~10 % eines Kerns

  using PacketResult = StreamLane::PacketResult;

  // Eine Spur (ohne PSRAM oder in Tests): Verhalten wie früher, ein Sender zur Zeit.
  void init(StereoFrame* ringStorage, uint32_t ringCapacity) { init(&ringStorage, ringCapacity, 1); }
  // rings[i] muss ringCapacity Frames groß sein (Zweierpotenz). lanes = 1..kMaxLanes.
  void init(StereoFrame* const* rings, uint32_t ringCapacity, int lanes);

  // Netzwerk-Task: verarbeitet ein Paket und reicht es der Spur seines Senders weiter (oder einer freien).
  PacketResult onPacket(const uint8_t* data, size_t length, uint32_t nowMs);

  // Audio-Task: erzeugt frames verschachtelte Stereo-Frames im Bereich -1..1. heardAtUs = eigene Uhrzeit (µs), zu
  // der der erste Frame dieses Blocks aus dem DAC kommt; nur für mehrere Räume nötig (sonst 0).
  void render(float* out, uint32_t frames, uint32_t nowMs, int64_t heardAtUs = 0);

  // --- Mehrere Räume (siehe room_sync.h) ---
  enum class RoomMode : uint8_t { Solo, Leader, Follower };
  // Speicher für Raumbetrieb: Puffer des Folgers, Verzögerung und Paketring des Leiters.
  void initRooms(StereoFrame* syncRing, uint32_t syncCapacity, float* delayLine, uint32_t delayFrames,
                 uint8_t* packetRing, uint32_t packetSlots);
  bool roomsAvailable() const { return roomsReady_; }
  void setRoomMode(RoomMode mode);
  RoomMode roomMode() const { return static_cast<RoomMode>(roomMode_.load(std::memory_order_relaxed)); }
  RoomTap& roomTap() { return tap_; }
  SyncLane& syncLane() { return sync_; }
  ClockSync& clockSync() { return clock_; }

  // Beliebiger Task: übernimmt neue Einstellungen zum nächsten Audio-Block (für alle Spuren).
  void setParams(const DspParams& params);

  // Beliebiger Task: spielt zur Verdrahtungsprüfung 1 s links, dann 1 s rechts einen 1-kHz-Ton.
  void startTestTone() { toneRequest_.store(true, std::memory_order_relaxed); }

  // Beliebiger Task, etwa einmal je Sekunde: Signalstärke in dBm (0 = unbekannt), gilt für alle Spuren.
  void setLinkRssi(int rssiDbm);

  // Rückmeldung an den Sender senderId (Paketgröße, Bittiefe); ohne eigene Spur gelten die Werte der ersten.
  uint8_t packMultiplier(uint32_t senderId = 0) const { return laneOf(senderId).packMultiplier(); }
  uint8_t maxBits(uint32_t senderId = 0) const { return laneOf(senderId).maxBits(); }
  uint8_t linkLevel(uint32_t senderId = 0) const { return laneOf(senderId).stats().linkLevel; }
  // Für die Ratenwahl (RatePolicy): Priorität aus den Einstellungen und Zahl der Spuren mit laufendem Stream
  uint8_t linkPriority() const { return linkPriority_.load(std::memory_order_relaxed); }
  int activeLaneCount() const {
    int count = 0;
    for (int i = 0; i < laneCount_; ++i) count += lanes_[i].state() != StreamState::Idle ? 1 : 0;
    return count;
  }

  // Abtastrate, mit der der I2S-Ausgang gerade laufen muss.
  uint32_t outputRate() const { return outputRate_.load(std::memory_order_relaxed); }

  // Zusammenfassung für Anzeige und Energiesparen: Zustand und Puffer der wichtigsten Spur (die gerade Vorrang
  // hat, sonst die zuletzt aktive), Zähler über alle Spuren summiert, Pegel des Ausgangs.
  StreamStats stats() const;

  // Einzelne Spuren für die Weboberfläche; liefert die Anzahl belegter Einträge.
  int lanes(LaneInfo* out, int max) const;
  int laneCount() const { return laneCount_; }

  // Netzwerk-Task: offene Lücken der Spur lane zum Nachfordern; senderId = ihr Sender.
  size_t collectNacks(int lane, NackRange* out, size_t max, uint32_t nowMs, uint32_t& senderId);
  // Wie oben für alle Spuren der Reihe nach (für Tests und Simulator mit einem Sender).
  size_t collectNacks(NackRange* out, size_t max, uint32_t nowMs, uint32_t& senderId) {
    return collectNacks(0, out, max, nowMs, senderId);
  }

  // Netzwerk-Task: Sender, die gerade um eine Pause gebeten werden sollen (Modus 3). Jeder nur einmal je
  // Unterdrückung. Liefert die Anzahl.
  int takePauseRequests(uint32_t* senderIds, int max);

  uint32_t maxLatencyMs() const { return lanes_[0].maxLatencyMs(); }
  uint32_t nackedFrames() const;

 private:
  static constexpr int kMaxIdentities = 8;
  // Ab diesem Spitzenpegel (−60 dBFS) "spielt" ein Gerät hörbar. Stille schicken z. B. Linux-Senken weiter.
  static constexpr float kAudibleLevel = 0.001f;
 public:
  // Fürs Energiesparen: Lief in den letzten ms Millisekunden hörbarer Ton (über kAudibleLevel)? Ein Sender, der
  // nur Stille schickt (Handy schneidet nach dem Musikhören weiter mit), soll den ESP nicht die Nacht wach halten.
  bool audibleWithin(uint32_t nowMs, uint32_t ms) const {
    const uint32_t last = lastAudibleMs_.load(std::memory_order_relaxed);
    return last != 0 && nowMs - last < ms;
  }
 private:
  std::atomic<uint32_t> lastAudibleMs_{0};
  // So lange muss ein Gerät hörbar spielen, bevor es als "neu" anderen den Vorrang nimmt (kein Klick-Geräusch
  // einer App soll die Musik verdrängen), und so lange still sein, bevor es ihn wieder abgibt (Liedwechsel).
  static constexpr uint32_t kTakeoverMs = 300;
  static constexpr uint32_t kReleaseMs = 1500;
  static constexpr float kDuckGain = 0.2f;  // "leiser": −14 dB

  struct Identity {
    uint32_t senderId = 0;
    uint64_t deviceId = 0;
    char name[kDeviceNameBytes + 1] = {};
    uint32_t lastMs = 0;
  };

  // Audio-Task: Zustand je Spur für die Vorrang-Regel.
  struct LaneMix {
    uint32_t owner = 0;            // Sender, für den audibleSince gilt
    uint32_t audibleSinceMs = 0;   // Beginn der aktuellen hörbaren Phase, 0 = gerade still
    uint32_t quietSinceMs = 0;     // Beginn der aktuellen Stille
    float gain = 0.f;              // aktuelle Verstärkung (wird zur Zielverstärkung überblendet)
    bool pauseSent = false;        // in dieser Unterdrückung schon um Pause gebeten
  };

  const StreamLane& laneOf(uint32_t senderId) const;
  int findLane(uint32_t senderId, uint32_t nowMs);
  void rememberIdentity(uint32_t senderId, const uint8_t* payload, size_t length, uint32_t nowMs);
  bool identityOf(uint32_t senderId, uint64_t& deviceId, char* name) const;
  void applyPendingParams();
  void updatePolicy(uint32_t nowMs, float* targets);
  float deviceVolume(uint64_t deviceId) const;
  void renderTone(float* out, uint32_t frames);
  void applyOutputStage(float* out, uint32_t frames);
  int focusLane() const;

  StreamLane lanes_[kMaxLanes];
  int laneCount_ = 1;
  // Eine Spur nach der anderen wird hier hinein gerechnet und dann aufaddiert; größere Blöcke in Stücken.
  static constexpr uint32_t kMaxBlockFrames = 256;
  float scratch_[kMaxBlockFrames * 2] = {};

  // --- Netzwerk-Task schreibt, andere lesen unter der kurzen Sperre ---
  mutable std::atomic_flag identityLock_ = ATOMIC_FLAG_INIT;
  Identity identities_[kMaxIdentities];
  std::atomic<uint32_t> statRejected_{0};
  std::atomic<uint32_t> statMalformed_{0};

  // --- Audio-Task ---
  LaneMix mix_[kMaxLanes];
  std::atomic<uint8_t> roles_[kMaxLanes] = {};
  std::atomic<float> gains_[kMaxLanes] = {};
  std::atomic<int> focus_{0};
  int leader_ = -1;               // Spur mit Vorrang, -1 = keine
  bool anyActive_ = false;        // lief im letzten Block irgendeine Spur (für die Wahl der Ausgaberate)
  std::atomic<uint32_t> outputRate_{48000};
  std::atomic<uint8_t> linkPriority_{1};  // aus setParams, für linkPriority()
  uint32_t ratePlaying_ = 48000;
  // Pausenbitten an den Netzwerk-Task: je Spur der Sender, 0 = keine offen
  std::atomic<uint32_t> pauseRequest_[kMaxLanes] = {};

  // Mehrere Räume
  RoomTap tap_;
  SyncLane sync_;
  ClockSync clock_;
  bool roomsReady_ = false;
  std::atomic<uint8_t> roomMode_{0};
  uint8_t roomModeSeen_ = 0;   // Audio-Task: zuletzt angewandter Modus (Wechsel = Verzögerung neu füllen)

  Equalizer equalizer_;
  VirtualSurround surround_;
  float outputGainLeft_ = 0.f;
  float outputGainRight_ = 0.f;
  float limiterGain_ = 1.f;
  std::atomic<float> peakLeft_{0.f};
  std::atomic<float> peakRight_{0.f};
  uint32_t toneFrame_ = 0;
  bool toneActive_ = false;
  double tonePhase_ = 0.0;
  std::atomic<bool> toneRequest_{false};

  // --- Einstellungen: wie in StreamLane, der Audio-Task wartet nie auf die Sperre ---
  mutable std::atomic_flag paramsLock_ = ATOMIC_FLAG_INIT;
  DspParams pendingParams_;
  std::atomic<bool> paramsDirty_{false};
  DspParams params_;
  bool eqNeedsConfigure_ = true;
};

}  // namespace skyaudio
