#include "audio_core.h"
#include "hot_path.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace skyaudio {

namespace {

constexpr float kLimiterThreshold = 0.97f;
constexpr float kToneLevel = 0.25f;  // -12 dBFS
constexpr float kToneHz = 1000.f;

float dbToGain(float db) { return std::pow(10.f, db / 20.f); }

// Kurze Sperre für die Gerätenamen: wird nur für ein paar Byte Kopieren gehalten.
struct SpinGuard {
  explicit SpinGuard(std::atomic_flag& flag) : flag_(flag) {
    while (flag_.test_and_set(std::memory_order_acquire)) {
    }
  }
  ~SpinGuard() { flag_.clear(std::memory_order_release); }
  std::atomic_flag& flag_;
};

}  // namespace

void AudioCore::initRooms(StereoFrame* syncRing, uint32_t syncCapacity, float* delayLine, uint32_t delayFrames,
                          uint8_t* packetRing, uint32_t packetSlots) {
  sync_.init(syncRing, syncCapacity);
  tap_.init(delayLine, delayFrames, packetRing, packetSlots);
  roomsReady_ = true;
}

void AudioCore::setRoomMode(RoomMode mode) {
  if (!roomsReady_) mode = RoomMode::Solo;
  if (mode == RoomMode::Follower && roomMode() != RoomMode::Follower) clock_.reset();
  roomMode_.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
}

void AudioCore::init(StereoFrame* const* rings, uint32_t ringCapacity, int lanes) {
  laneCount_ = std::max(1, std::min(lanes, kMaxLanes));
  for (int i = 0; i < laneCount_; ++i) lanes_[i].init(rings[i], ringCapacity);
  equalizer_.reset();
}

// --- Netzwerk-Task ---

SKYAUDIO_HOT int AudioCore::findLane(uint32_t senderId, uint32_t nowMs) {
  // 1. Der Sender hat schon eine Spur.
  for (int i = 0; i < laneCount_; ++i) {
    if (lanes_[i].owner() == senderId) return i;
  }
  // 2. Eine freie Spur, sonst die am längsten verstummte, die ihr Sender nach StreamLane-Regeln abgeben würde
  //    (über 500 ms nichts mehr). Spuren, deren Sender noch schickt, bleiben unangetastet.
  int best = -1;
  int32_t bestSilence = -1;
  for (int i = 0; i < laneCount_; ++i) {
    const uint32_t owner = lanes_[i].owner();
    const int32_t silence = owner == 0 ? INT32_MAX : lanes_[i].silentForMs(nowMs);
    if (owner != 0 && silence < 500) continue;
    if (silence > bestSilence) {
      best = i;
      bestSilence = silence;
    }
  }
  return best;
}

SKYAUDIO_HOT AudioCore::PacketResult AudioCore::onPacket(const uint8_t* data, size_t length, uint32_t nowMs) {
  if (length < sizeof(PacketHeader)) {
    statMalformed_.fetch_add(1, std::memory_order_relaxed);
    return PacketResult::Ignored;
  }
  PacketHeader header;
  std::memcpy(&header, data, sizeof(header));
  if (header.magic != kMagicAudio || header.version != kProtocolVersion || header.senderId == 0) {
    statMalformed_.fetch_add(1, std::memory_order_relaxed);
    return PacketResult::Ignored;
  }

  // Als Folger spielt der Raum nur, was der Leiter schickt; eigene Sender kommen nicht dazwischen.
  if (roomMode() == RoomMode::Follower) return PacketResult::Ignored;

  // Gerätekennung und Name: nur merken, belegt keine Spur.
  if (header.type == static_cast<uint8_t>(PacketType::Hello)) {
    rememberIdentity(header.senderId, data + sizeof(PacketHeader), length - sizeof(PacketHeader), nowMs);
    return PacketResult::Ignored;
  }

  int lane = -1;
  if (header.type == static_cast<uint8_t>(PacketType::Stop)) {
    // Ein Stop belegt nie eine neue Spur.
    for (int i = 0; i < laneCount_; ++i) {
      if (lanes_[i].owner() == header.senderId) lane = i;
    }
    if (lane < 0) return PacketResult::Ignored;
  } else {
    lane = findLane(header.senderId, nowMs);
    if (lane < 0) {
      // Alle Spuren spielen: Mehr Geräte gleichzeitig gehen nicht.
      statRejected_.fetch_add(1, std::memory_order_relaxed);
      return PacketResult::Ignored;
    }
  }
  return lanes_[lane].onPacket(data, length, nowMs);
}

void AudioCore::rememberIdentity(uint32_t senderId, const uint8_t* payload, size_t length, uint32_t nowMs) {
  if (length < sizeof(HelloPayload)) {
    statMalformed_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  HelloPayload hello;
  std::memcpy(&hello, payload, sizeof(hello));
  SpinGuard guard(identityLock_);
  // Vorhandenen Eintrag des Senders auffrischen, sonst den ältesten überschreiben.
  Identity* slot = &identities_[0];
  for (Identity& identity : identities_) {
    if (identity.senderId == senderId) {
      slot = &identity;
      break;
    }
    if (static_cast<int32_t>(identity.lastMs - slot->lastMs) < 0 || identity.senderId == 0) slot = &identity;
  }
  slot->senderId = senderId;
  slot->deviceId = hello.deviceId;
  std::memcpy(slot->name, hello.name, kDeviceNameBytes);
  slot->name[kDeviceNameBytes] = 0;
  slot->lastMs = nowMs;
}

bool AudioCore::identityOf(uint32_t senderId, uint64_t& deviceId, char* name) const {
  if (senderId == 0) return false;
  SpinGuard guard(identityLock_);
  for (const Identity& identity : identities_) {
    if (identity.senderId != senderId) continue;
    deviceId = identity.deviceId;
    if (name != nullptr) std::memcpy(name, identity.name, kDeviceNameBytes + 1);
    return true;
  }
  return false;
}

SKYAUDIO_HOT size_t AudioCore::collectNacks(int lane, NackRange* out, size_t max, uint32_t nowMs, uint32_t& senderId) {
  if (lane < 0 || lane >= laneCount_) {
    senderId = 0;
    return 0;
  }
  return lanes_[lane].collectNacks(out, max, nowMs, senderId);
}

int AudioCore::takePauseRequests(uint32_t* senderIds, int max) {
  int count = 0;
  for (int i = 0; i < laneCount_ && count < max; ++i) {
    const uint32_t sender = pauseRequest_[i].exchange(0, std::memory_order_relaxed);
    if (sender != 0) senderIds[count++] = sender;
  }
  return count;
}

// --- Einstellungen ---

void AudioCore::setParams(const DspParams& params) {
  linkPriority_.store(params.linkPriority > 2 ? 1 : params.linkPriority, std::memory_order_relaxed);
  for (int i = 0; i < laneCount_; ++i) lanes_[i].setParams(params);
  while (paramsLock_.test_and_set(std::memory_order_acquire)) {
    // Sperre wird nur für einen kurzen Kopiervorgang gehalten.
  }
  pendingParams_ = params;
  paramsLock_.clear(std::memory_order_release);
  paramsDirty_.store(true, std::memory_order_release);
}

void AudioCore::setLinkRssi(int rssiDbm) {
  for (int i = 0; i < laneCount_; ++i) lanes_[i].setLinkRssi(rssiDbm);
}

SKYAUDIO_HOT void AudioCore::applyPendingParams() {
  if (paramsDirty_.load(std::memory_order_acquire) && !paramsLock_.test_and_set(std::memory_order_acquire)) {
    params_ = pendingParams_;
    paramsDirty_.store(false, std::memory_order_relaxed);
    paramsLock_.clear(std::memory_order_release);
    eqNeedsConfigure_ = true;
  }
  if (eqNeedsConfigure_) {
    equalizer_.configure(ratePlaying_, params_.eqGainsDb, params_.eqEnabled);
    surround_.configure(ratePlaying_, params_.surroundRoom);  // auch bei Ratenwechsel neu berechnen
    eqNeedsConfigure_ = false;
  }
}

float AudioCore::deviceVolume(uint64_t deviceId) const {
  if (deviceId == 0) return 1.f;
  for (const auto& entry : params_.deviceVolumes) {
    if (entry.deviceId == deviceId) {
      const float v = std::max(0.f, std::min(1.f, entry.volume));
      return v * v * v;  // kubisch wie die Hauptlautstärke: die Mitte klingt etwa halb so laut
    }
  }
  return 1.f;
}

// --- Audio-Task ---

// Entscheidet je Spur die Zielverstärkung: wer Vorrang hat, wer leiser, stumm oder pausiert wird.
SKYAUDIO_HOT void AudioCore::updatePolicy(uint32_t nowMs, float* targets) {
  uint64_t deviceIds[kMaxLanes] = {};
  bool candidate[kMaxLanes] = {};

  for (int i = 0; i < laneCount_; ++i) {
    LaneMix& mix = mix_[i];
    const StreamLane& lane = lanes_[i];
    const uint32_t owner = lane.owner();
    if (owner != mix.owner) {
      // Neuer Sender in dieser Spur: seine Geschichte beginnt von vorn.
      mix.owner = owner;
      mix.audibleSinceMs = 0;
      mix.quietSinceMs = nowMs;
      mix.pauseSent = false;
    }
    const bool audible = owner != 0 && lane.state() == StreamState::Playing && lane.level() > kAudibleLevel;
    if (audible) {
      mix.quietSinceMs = 0;
      if (mix.audibleSinceMs == 0) mix.audibleSinceMs = nowMs | 1;  // | 1: 0 heißt "still"
    } else {
      if (mix.quietSinceMs == 0) mix.quietSinceMs = nowMs | 1;
      // Kurze Pausen (Liedwechsel) zählen nicht: erst nach kReleaseMs Stille gibt die Spur ihren Platz ab.
      if (mix.audibleSinceMs != 0 && nowMs - mix.quietSinceMs > kReleaseMs) mix.audibleSinceMs = 0;
    }
    candidate[i] = mix.audibleSinceMs != 0;
    identityOf(owner, deviceIds[i], nullptr);
  }

  // Wer hat Vorrang? Das Vorranggerät, sobald es spielt; sonst das zuletzt hinzugekommene.
  int leader = -1;
  bool priorityLeads = false;
  const uint64_t priority = params_.priorityDevice;
  for (int i = 0; i < laneCount_; ++i) {
    if (candidate[i] && priority != 0 && deviceIds[i] == priority) {
      leader = i;
      priorityLeads = true;
    }
  }
  if (leader < 0) {
    // Neuestes hörbares Gerät, aber erst nach kTakeoverMs: Ein kurzer Systemklang verdrängt keine Musik.
    uint32_t newest = 0;
    for (int i = 0; i < laneCount_; ++i) {
      if (!candidate[i] || nowMs - mix_[i].audibleSinceMs < kTakeoverMs) continue;
      if (leader < 0 || static_cast<int32_t>(mix_[i].audibleSinceMs - newest) > 0) {
        leader = i;
        newest = mix_[i].audibleSinceMs;
      }
    }
    // Noch niemand lange genug dabei: der bisherige behält den Vorrang, wenn er noch spielt.
    if (leader < 0 && leader_ >= 0 && leader_ < laneCount_ && candidate[leader_]) leader = leader_;
  }
  leader_ = leader;

  int others = 0;
  for (int i = 0; i < laneCount_; ++i) {
    if (i != leader && candidate[i]) ++others;
  }

  for (int i = 0; i < laneCount_; ++i) {
    LaneMix& mix = mix_[i];
    float target = 1.f;
    uint8_t role = 0;
    // Gerade erst angefangen und neuer als der Vorrang-Inhaber: Ohne Vorranggerät gewinnt es gleich, also in
    // diesen kTakeoverMs weder dämpfen noch um Pause bitten (sonst würde ausgerechnet der neue Stream pausiert).
    const bool arriving = !priorityLeads && candidate[i] && leader >= 0 &&
                          static_cast<int32_t>(mix.audibleSinceMs - mix_[leader].audibleSinceMs) > 0;
    const bool suppressed = params_.mixMode != 0 && leader >= 0 && i != leader && lanes_[i].owner() != 0 && !arriving;
    if (suppressed) {
      switch (params_.mixMode) {
        case 1: target = kDuckGain; role = 2; break;
        case 2: target = 0.f; role = 3; break;
        default:
          target = 0.f;
          role = 4;
          // Nur einmal bitten, und nur, wenn das Gerät wirklich spielt (sonst gibt es nichts anzuhalten).
          if (!mix.pauseSent && candidate[i]) {
            pauseRequest_[i].store(mix.owner, std::memory_order_relaxed);
            mix.pauseSent = true;
          }
          break;
      }
    } else {
      mix.pauseSent = false;
      if (i == leader && others > 0) role = 1;
    }
    // Freie Spur: auf 0. Dadurch blendet jeder neue Stream über fadeMs ein.
    if (lanes_[i].owner() == 0) target = 0.f;
    targets[i] = target * deviceVolume(deviceIds[i]);
    roles_[i].store(role, std::memory_order_relaxed);
  }
}

void AudioCore::renderTone(float* out, uint32_t frames) {
  const uint32_t rate = ratePlaying_;
  const uint32_t toneFrames = rate;       // 1 s je Seite
  const uint32_t gapFrames = rate / 5;    // 200 ms Pause dazwischen
  const double step = 2.0 * 3.14159265358979 * kToneHz / rate;

  for (uint32_t n = 0; n < frames; ++n) {
    const uint32_t position = toneFrame_++;
    float left = 0.f;
    float right = 0.f;
    if (position < toneFrames) {
      left = static_cast<float>(std::sin(tonePhase_)) * kToneLevel;
    } else if (position >= toneFrames + gapFrames && position < 2 * toneFrames + gapFrames) {
      right = static_cast<float>(std::sin(tonePhase_)) * kToneLevel;
    } else if (position >= 2 * toneFrames + gapFrames) {
      toneActive_ = false;
    }
    tonePhase_ += step;
    if (tonePhase_ > 6.283185307179586) tonePhase_ -= 6.283185307179586;
    out[2 * n] = left;
    out[2 * n + 1] = right;
  }
}

SKYAUDIO_HOT void AudioCore::applyOutputStage(float* out, uint32_t frames) {
  // Kubische Kurve: Regler in der Mitte klingt etwa "halb so laut", nicht fast voll.
  const float base = params_.muted ? 0.f : params_.volume * params_.volume * params_.volume;
  const float preamp = dbToGain(params_.preampDb);

  // Vor dem EQ, damit angehobene Bänder per Preamp Platz bekommen.
  if (std::fabs(preamp - 1.f) > 1e-4f) {
    for (uint32_t i = 0; i < frames * 2; ++i) out[i] *= preamp;
  }
  equalizer_.process(out, frames);

  if (params_.mono) {
    for (uint32_t n = 0; n < frames; ++n) {
      const float mid = 0.5f * (out[2 * n] + out[2 * n + 1]);
      out[2 * n] = mid;
      out[2 * n + 1] = mid;
    }
  }
  if (params_.swapChannels) {
    for (uint32_t n = 0; n < frames; ++n) std::swap(out[2 * n], out[2 * n + 1]);
  }

  // Balance senkt nur die Gegenseite, damit die Mittelstellung pegelneutral ist.
  const float targetLeft = base * (params_.balance > 0.f ? 1.f - params_.balance : 1.f);
  const float targetRight = base * (params_.balance < 0.f ? 1.f + params_.balance : 1.f);

  // Lautstärke über den Block rampen, sonst knackt es beim Ziehen des Reglers.
  const float stepLeft = (targetLeft - outputGainLeft_) / static_cast<float>(frames);
  const float stepRight = (targetRight - outputGainRight_) / static_cast<float>(frames);
  float peakLeft = 0.f;
  float peakRight = 0.f;
  const float release = 1.f / (0.1f * static_cast<float>(ratePlaying_));

  for (uint32_t n = 0; n < frames; ++n) {
    outputGainLeft_ += stepLeft;
    outputGainRight_ += stepRight;
    float left = out[2 * n] * outputGainLeft_;
    float right = out[2 * n + 1] * outputGainRight_;

    if (params_.limiter) {
      // Spitzenbegrenzer: sofort absenken, in rund 100 ms wieder freigeben. Mit mehreren Geräten gleichzeitig
      // kann die Summe übersteuern; dann greift er, sonst bleibt er wirkungslos.
      const float peak = std::max(std::fabs(left), std::fabs(right));
      const float wanted = peak > kLimiterThreshold ? kLimiterThreshold / peak : 1.f;
      if (wanted < limiterGain_) {
        limiterGain_ = wanted;
      } else {
        limiterGain_ = std::min(1.f, limiterGain_ + release);
        if (limiterGain_ > wanted) limiterGain_ = wanted;
      }
      left *= limiterGain_;
      right *= limiterGain_;
    }

    left = std::max(-1.f, std::min(1.f, left));
    right = std::max(-1.f, std::min(1.f, right));
    out[2 * n] = left;
    out[2 * n + 1] = right;
    peakLeft = std::max(peakLeft, std::fabs(left));
    peakRight = std::max(peakRight, std::fabs(right));
  }

  // Pegelanzeige: schnell hoch, langsam runter.
  peakLeft_.store(std::max(peakLeft, peakLeft_.load(std::memory_order_relaxed) * 0.95f), std::memory_order_relaxed);
  peakRight_.store(std::max(peakRight, peakRight_.load(std::memory_order_relaxed) * 0.95f), std::memory_order_relaxed);
}

#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
// Messfassung: Rechenzeit je Abschnitt von render() in µs, aufsummiert (Ausgabe in roomStatusJson)
#include <esp_timer.h>
std::atomic<uint32_t> gProfLanes{0}, gProfMix{0}, gProfOutput{0}, gProfCalls{0};
#define SKY_PROF(name) const int64_t name = esp_timer_get_time()
#define SKY_PROF_ADD(counter, from, to) counter.fetch_add(static_cast<uint32_t>((to) - (from)), std::memory_order_relaxed)
#else
#define SKY_PROF(name)
#define SKY_PROF_ADD(counter, from, to)
#endif

SKYAUDIO_HOT void AudioCore::render(float* out, uint32_t frames, uint32_t nowMs, int64_t heardAtUs) {
  // Größere Blöcke (Tests) in Stücken: Die Zwischenablage je Spur ist kMaxBlockFrames groß.
  while (frames > kMaxBlockFrames) {
    render(out, kMaxBlockFrames, nowMs, heardAtUs);
    out += kMaxBlockFrames * 2;
    frames -= kMaxBlockFrames;
    heardAtUs += static_cast<int64_t>(kMaxBlockFrames) * 1000000 / ratePlaying_;
  }

  applyPendingParams();

  const RoomMode mode = roomMode();
  if (static_cast<uint8_t>(mode) != roomModeSeen_) {
    roomModeSeen_ = static_cast<uint8_t>(mode);
    tap_.restartAudio();  // neue Rolle: Verzögerung leer beginnen (kein alter Rest); Paketring bleibt
  }

  // --- Folger: das Signal des Leiters zeitgenau, dann die eigene Klangkette (Lautstärke, EQ dieses Raums) ---
  if (mode == RoomMode::Follower) {
    if (sync_.active(nowMs) && sync_.sourceRate() != ratePlaying_) {
      ratePlaying_ = sync_.sourceRate();
      outputRate_.store(ratePlaying_, std::memory_order_relaxed);
      eqNeedsConfigure_ = true;
      applyPendingParams();
    }
    sync_.render(out, frames, heardAtUs, ratePlaying_, clock_, nowMs);
    if (!sync_.active(nowMs) && !sync_.locked()) {
      peakLeft_.store(0.f, std::memory_order_relaxed);
      peakRight_.store(0.f, std::memory_order_relaxed);
    }
    surround_.process(out, frames, params_.surround);
    applyOutputStage(out, frames);
    return;
  }

  // Ausgaberate: Solange etwas läuft, bleibt sie (ein Wechsel würde den I2S-Takt umstellen und knacken).
  // Fängt nach Ruhe ein Stream an, gibt er die Rate vor (Hi-Res: 88,2/96 kHz direkt, ohne Umrechnen); andere
  // Raten rechnet ihre Spur um. Nur der Zustand zählt, nicht ob ein Sender die Spur noch belegt: Sonst blieb
  // nach einem 48-kHz-Stream die Rate stehen, und ein folgender 96-kHz-Stream wurde heruntergerechnet.
  //
  // Zweiter Fall (dynamische Rate, siehe rate_policy.h): Schaltet der einzige Sender seine Rate um (96 ↔ 48 kHz),
  // puffert seine Spur ohnehin neu und ist stumm. Dann zieht die Ausgabe mit, statt 48 kHz hochzurechnen oder
  // 96 kHz ohne Tiefpass herunterzurechnen.
  bool anyActive = false;
  int firstActive = -1;
  int activeCount = 0;
  for (int i = 0; i < laneCount_; ++i) {
    if (lanes_[i].state() != StreamState::Idle) {
      anyActive = true;
      ++activeCount;
      if (firstActive < 0) firstActive = i;
    }
  }
  const bool soleRebuffering = activeCount == 1 && lanes_[firstActive].state() == StreamState::Buffering;
  if (anyActive && (!anyActive_ || soleRebuffering) && lanes_[firstActive].sourceRate() != ratePlaying_) {
    ratePlaying_ = lanes_[firstActive].sourceRate();
    outputRate_.store(ratePlaying_, std::memory_order_relaxed);
    eqNeedsConfigure_ = true;
    applyPendingParams();
  }
  anyActive_ = anyActive;

  if (toneRequest_.exchange(false, std::memory_order_relaxed)) {
    toneActive_ = true;
    toneFrame_ = 0;
    tonePhase_ = 0.0;
  }
  if (toneActive_) {
    renderTone(out, frames);
    applyOutputStage(out, frames);
    return;
  }

  float targets[kMaxLanes] = {};
  updatePolicy(nowMs, targets);

  std::memset(out, 0, frames * 2 * sizeof(float));
  // Überblendung: in fadeMs von 0 auf 1 (bzw. umgekehrt), auch für Lautstärkeänderungen je Gerät.
  const float fadeFrames = std::max(1.f, static_cast<float>(params_.fadeMs) * static_cast<float>(ratePlaying_) / 1000.f);
  const float step = 1.f / fadeFrames;
  bool anySound = false;
  int focus = leader_;
  SKY_PROF(profStart);
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
  int64_t profLaneUs = 0;
#endif
  for (int i = 0; i < laneCount_; ++i) {
    StreamLane& lane = lanes_[i];
    SKY_PROF(laneStart);
    lane.renderLane(scratch_, frames, nowMs, ratePlaying_);
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
    profLaneUs += esp_timer_get_time() - laneStart;
#endif
    float gain = mix_[i].gain;
    const float target = targets[i];
    if (lane.state() == StreamState::Idle && gain <= 0.f && target <= 0.f) continue;
    if (lane.state() == StreamState::Playing && lane.level() > kAudibleLevel) {
      lastAudibleMs_.store(nowMs | 1, std::memory_order_relaxed);  // | 1: 0 heißt "noch nie"
    }
    if (lane.state() != StreamState::Idle && focus < 0) focus = i;
    for (uint32_t n = 0; n < frames; ++n) {
      if (gain < target) {
        gain = std::min(target, gain + step);
      } else if (gain > target) {
        gain = std::max(target, gain - step);
      }
      out[2 * n] += scratch_[2 * n] * gain;
      out[2 * n + 1] += scratch_[2 * n + 1] * gain;
    }
    mix_[i].gain = gain;
    gains_[i].store(gain, std::memory_order_relaxed);
    anySound = true;
  }
  if (focus >= 0) focus_.store(focus, std::memory_order_relaxed);

  // --- Leiter: Signal an die anderen Räume, eigene Ausgabe um die Gruppenverzögerung später ---
  // Nach dem Ende des Tons noch so lange weiter, bis die Verzögerung leer gespielt ist.
  if (mode == RoomMode::Leader && (anySound || tap_.draining())) {
    tap_.process(out, frames, heardAtUs, ratePlaying_);
    anySound = true;
  }

  // Alles ruht und ist ausgeblendet: nichts weiter rechnen (spart Akku in der Powerbank).
  if (!anySound) {
    peakLeft_.store(0.f, std::memory_order_relaxed);
    peakRight_.store(0.f, std::memory_order_relaxed);
    outputGainLeft_ = 0.f;
    outputGainRight_ = 0.f;
    return;
  }

  // Raumklang vor dem EQ: Der EQ gleicht danach den Kopfhörer selbst aus. Der Testton läuft bewusst ohne,
  // damit links und rechts eindeutig bleiben.
  SKY_PROF(profMixed);
  surround_.process(out, frames, params_.surround);
  applyOutputStage(out, frames);
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
  const int64_t profEnd = esp_timer_get_time();
  gProfLanes.fetch_add(static_cast<uint32_t>(profLaneUs), std::memory_order_relaxed);
  SKY_PROF_ADD(gProfMix, profStart + profLaneUs, profMixed);
  SKY_PROF_ADD(gProfOutput, profMixed, profEnd);
  gProfCalls.fetch_add(1, std::memory_order_relaxed);
#endif
}

// --- Abfragen ---

const StreamLane& AudioCore::laneOf(uint32_t senderId) const {
  if (senderId != 0) {
    for (int i = 0; i < laneCount_; ++i) {
      if (lanes_[i].owner() == senderId) return lanes_[i];
    }
  }
  return lanes_[focusLane()];
}

int AudioCore::focusLane() const {
  const int focus = focus_.load(std::memory_order_relaxed);
  return focus >= 0 && focus < laneCount_ ? focus : 0;
}

StreamStats AudioCore::stats() const {
  StreamStats s = lanes_[focusLane()].stats();
  if (roomMode() == RoomMode::Follower) {
    // Folger: Zustand und Rate der Raum-Spur (für Anzeige, Stummschalt-Pin und Energiesparen)
    const bool playing = sync_.locked();
    s.state = playing ? StreamState::Playing : StreamState::Idle;
    s.sampleRate = outputRate_.load(std::memory_order_relaxed);
    s.peakLeft = peakLeft_.load(std::memory_order_relaxed);
    s.peakRight = peakRight_.load(std::memory_order_relaxed);
    return s;
  }
  // Zustand des ganzen Geräts: spielt irgendwer, spielt das Gerät (für Stummschalt-Pin und Energiesparen).
  StreamState state = StreamState::Idle;
  uint32_t packets = 0, bytes = 0, late = 0, rejected = statRejected_.load(std::memory_order_relaxed);
  uint32_t malformed = statMalformed_.load(std::memory_order_relaxed), concealed = 0, underruns = 0, resyncs = 0;
  for (int i = 0; i < laneCount_; ++i) {
    const StreamStats lane = lanes_[i].stats();
    if (lane.state == StreamState::Playing) state = StreamState::Playing;
    else if (lane.state == StreamState::Buffering && state == StreamState::Idle) state = StreamState::Buffering;
    packets += lane.packets;
    bytes += lane.bytes;
    late += lane.latePackets;
    rejected += lane.rejectedPackets;
    malformed += lane.malformedPackets;
    concealed += lane.concealedFrames;
    underruns += lane.underruns;
    resyncs += lane.resyncs;
  }
  s.state = state;
  s.sampleRate = outputRate_.load(std::memory_order_relaxed);
  s.packets = packets;
  s.bytes = bytes;
  s.latePackets = late;
  s.rejectedPackets = rejected;
  s.malformedPackets = malformed;
  s.concealedFrames = concealed;
  s.underruns = underruns;
  s.resyncs = resyncs;
  s.peakLeft = peakLeft_.load(std::memory_order_relaxed);
  s.peakRight = peakRight_.load(std::memory_order_relaxed);
  return s;
}

int AudioCore::lanes(LaneInfo* out, int max) const {
  int count = 0;
  for (int i = 0; i < laneCount_ && count < max; ++i) {
    const StreamLane& lane = lanes_[i];
    const uint32_t owner = lane.owner();
    if (owner == 0 && lane.state() == StreamState::Idle) continue;
    LaneInfo& info = out[count++];
    info = LaneInfo{};
    const StreamStats stats = lane.stats();
    info.senderId = owner;
    identityOf(owner, info.deviceId, info.name);
    info.state = stats.state;
    info.sampleRate = lane.sourceRate();
    info.format = stats.format;
    info.level = lane.level();
    info.gain = gains_[i].load(std::memory_order_relaxed);
    info.role = roles_[i].load(std::memory_order_relaxed);
    info.fillFrames = stats.fillFrames;
    info.targetFrames = stats.targetFrames;
    info.underruns = stats.underruns;
  }
  return count;
}

uint32_t AudioCore::nackedFrames() const {
  uint32_t total = 0;
  for (int i = 0; i < laneCount_; ++i) total += lanes_[i].nackedFrames();
  return total;
}

}  // namespace skyaudio
