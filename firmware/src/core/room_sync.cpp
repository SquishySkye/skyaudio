#include "room_sync.h"
#include "hot_path.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace skyaudio {

namespace {
constexpr float kSampleScale = 1.0f / 2147483648.0f;
constexpr float kHoldDecay = 0.98f;  // Verdeckung: fehlender Frame klingt in ~1 ms aus
constexpr float kFadeSeconds = 0.005f;
}  // namespace

// ------------------------------------------------------------------------------------------- ClockSync

void ClockSync::reset() {
  for (Sample& sample : samples_) sample = Sample{};
  next_ = 0;
  count_ = 0;
  driftNext_ = 0;
  driftCount_ = 0;
  fitValid_ = false;
  lastDriftPointUs_ = INT64_MIN / 2;
  driftPpm_.store(0.0, std::memory_order_relaxed);
  valid_.store(false, std::memory_order_release);
}

void ClockSync::addSample(int64_t t1, int64_t t2, int64_t t3) {
  const int64_t rtt = t3 - t1;
  if (rtt < 0 || rtt > 500000) return;  // unplausibel (Uhr gesprungen oder Antwort uralt)
  lastRtt_.store(rtt, std::memory_order_relaxed);
  samples_[next_] = Sample{t3, t2 - (t1 + t3) / 2, rtt};
  next_ = (next_ + 1) % kWindow;
  count_ = std::min(count_ + 1, kWindow);

  // Die Messung mit der kürzesten Laufzeit ist die genaueste: Bei ihr war der Weg hin und zurück am
  // gleichmäßigsten, Verzögerungen im WLAN treffen meist nur eine Richtung.
  const Sample* best = &samples_[0];
  for (int i = 0; i < count_; ++i) {
    if (samples_[i].rtt < best->rtt) best = &samples_[i];
  }

  // Gangabweichung: alle 2 s den aktuellen Bestwert als Punkt merken, Steigung per Ausgleichsgerade.
  if (best->localUs - lastDriftPointUs_ >= 2000000) {
    lastDriftPointUs_ = best->localUs;
    drift_[driftNext_] = DriftPoint{best->localUs, best->offset};
    driftNext_ = (driftNext_ + 1) % kDriftPoints;
    driftCount_ = std::min(driftCount_ + 1, kDriftPoints);
    if (driftCount_ >= 3) {
      // Relativ zum ersten Punkt rechnen, damit double genau bleibt
      const DriftPoint& origin = drift_[(driftNext_ + kDriftPoints - driftCount_) % kDriftPoints];
      double sumX = 0, sumY = 0, sumXX = 0, sumXY = 0;
      for (int i = 0; i < driftCount_; ++i) {
        const DriftPoint& p = drift_[(driftNext_ + kDriftPoints - driftCount_ + i) % kDriftPoints];
        const double x = static_cast<double>(p.localUs - origin.localUs);
        const double y = static_cast<double>(p.offset - origin.offset);
        sumX += x; sumY += y; sumXX += x * x; sumXY += x * y;
      }
      const double n = driftCount_;
      const double denominator = n * sumXX - sumX * sumX;
      if (denominator > 0) {
        const double slope = (n * sumXY - sumX * sumY) / denominator;
        // Quarze weichen höchstens ~±200 ppm ab; mehr ist ein Messfehler
        // Erst ab genug Messzeit verlassen: über wenige Sekunden ist die Steigung vom WLAN-Rauschen bestimmt.
        const int64_t span = best->localUs - origin.localUs;
        if (std::fabs(slope * 1e6) < 300.0 && span >= 10000000) {
          driftPpm_.store(slope * 1e6, std::memory_order_relaxed);
        }
        if (std::fabs(slope * 1e6) < 300.0 && span >= 20000000) {
          // Bezug für toLeader: Punkt auf der Geraden beim neuesten Messpunkt. Die Gerade glättet das Springen
          // zwischen einzelnen Messungen (sonst regelte der Folger jedem Ausreißer hinterher, ±1 ms).
          const double intercept = (sumY - slope * sumX) / n;
          const double newestX = static_cast<double>(best->localUs - origin.localUs);
          fitLocal_ = best->localUs;
          fitOffset_ = origin.offset + static_cast<int64_t>(intercept + slope * newestX);
          fitValid_ = true;
        }
      }
    }
  }

  seq_.fetch_add(1, std::memory_order_acq_rel);  // ungerade: wird gerade geschrieben
  // Bezug: die geglättete Gerade, sobald es sie gibt; vorher die beste Einzelmessung
  refLocal_ = fitValid_ ? fitLocal_ : best->localUs;
  refOffset_ = fitValid_ ? fitOffset_ : best->offset;
  seq_.fetch_add(1, std::memory_order_acq_rel);
  if (count_ >= 3) valid_.store(true, std::memory_order_release);
}

int64_t ClockSync::toLeader(int64_t localUs) const {
  int64_t refLocal, refOffset;
  uint32_t before;
  do {
    before = seq_.load(std::memory_order_acquire);
    refLocal = refLocal_;
    refOffset = refOffset_;
  } while ((before & 1) != 0 || seq_.load(std::memory_order_acquire) != before);
  const double drift = driftPpm_.load(std::memory_order_relaxed) * 1e-6;
  return localUs + refOffset + static_cast<int64_t>(drift * static_cast<double>(localUs - refLocal));
}

// -------------------------------------------------------------------------------------------- SyncLane

void SyncLane::init(StereoFrame* ring, uint32_t capacity) {
  buffer_.init(ring, capacity);
  resampler_.reset();
}

void SyncLane::onPacket(const RoomAudioHeader& header, const uint8_t* pcm, size_t bytes, uint32_t nowMs) {
  const auto format = static_cast<SampleFormat>(header.format);
  if ((format != SampleFormat::S16 && format != SampleFormat::S24 && format != SampleFormat::S32) ||
      (header.channels != 1 && header.channels != 2) || !isSupportedRate(header.sampleRate)) {
    return;
  }
  const size_t frameBytes = bytesPerSample(format) * header.channels;
  const uint32_t frames = static_cast<uint32_t>(bytes / frameBytes);
  if (frames == 0) return;

  // Erstes Paket, Ratenwechsel oder großer Sprung (Leiter neu gestartet): Audio-Task leert den Puffer bei
  // diesem Frame. Bis er das quittiert hat, nichts schreiben (clear() und write() dürfen sich nicht kreuzen).
  const bool far = haveAnchor_.load(std::memory_order_relaxed) &&
                   std::abs(static_cast<int32_t>(header.frameIndex - buffer_.writeHigh())) > static_cast<int32_t>(header.sampleRate);
  if (!haveAnchor_.load(std::memory_order_relaxed) || header.sampleRate != rate_.load(std::memory_order_relaxed) || far) {
    rate_.store(header.sampleRate, std::memory_order_relaxed);
    pendingStart_ = header.frameIndex;
    resetRequest_.fetch_add(1, std::memory_order_release);
    rateCount_ = 0;  // neue Quelle bzw. Sprung: Ratenschätzung von vorn
    rateEstimate_.store(0.0, std::memory_order_relaxed);
  }

  // Ratenschätzung: einmal je Sekunde Spielzeit einen Punkt merken, Rate = Frames / Zeit vom ältesten zum neuesten.
  // Die Zeitstempel zittern um ~1–2 ms (Takt der Leiter-Wiedergabe); über 30 s sind das < 70 ppm, den Rest regelt
  // die Korrektur in render().
  const RatePoint* newest = rateCount_ > 0 ? &ratePoints_[(rateNext_ + kRatePoints - 1) % kRatePoints] : nullptr;
  if (newest == nullptr || header.playAtUs - newest->playAtUs >= 1000000) {
    ratePoints_[rateNext_] = RatePoint{header.frameIndex, header.playAtUs};
    rateNext_ = (rateNext_ + 1) % kRatePoints;
    rateCount_ = std::min(rateCount_ + 1, kRatePoints);
    const RatePoint& oldest = ratePoints_[(rateNext_ + kRatePoints - rateCount_) % kRatePoints];
    const RatePoint& latest = ratePoints_[(rateNext_ + kRatePoints - 1) % kRatePoints];
    const int64_t spanUs = latest.playAtUs - oldest.playAtUs;
    if (spanUs >= 4000000) {
      const double estimate = static_cast<double>(static_cast<int32_t>(latest.frame - oldest.frame)) * 1e6 /
                              static_cast<double>(spanUs);
      // Mehr als ±0,5 % daneben ist kein Quarz mehr, sondern ein Fehler (Leiter neu gestartet o. ä.)
      if (std::fabs(estimate / header.sampleRate - 1.0) < 0.005) rateEstimate_.store(estimate, std::memory_order_relaxed);
    }
  }

  anchorSeq_.fetch_add(1, std::memory_order_acq_rel);
  anchorFrame_ = header.frameIndex;
  anchorPlayAt_ = header.playAtUs;
  anchorSeq_.fetch_add(1, std::memory_order_acq_rel);
  haveAnchor_.store(true, std::memory_order_release);
  lastPacketMs_.store(nowMs, std::memory_order_relaxed);

  if (resetAck_.load(std::memory_order_acquire) != resetRequest_.load(std::memory_order_relaxed)) return;
  buffer_.write(header.frameIndex, pcm, frames, format, header.channels);
}

bool SyncLane::active(uint32_t nowMs) const {
  return haveAnchor_.load(std::memory_order_relaxed) &&
         static_cast<int32_t>(nowMs - lastPacketMs_.load(std::memory_order_relaxed)) < static_cast<int32_t>(kTimeoutMs);
}

SKYAUDIO_HOT bool SyncLane::pullFrame(float& left, float& right) {
  StereoFrame frame;
  // Zeitgenau: Auch ein fehlender Frame "vergeht" (sonst liefe der Raum hinterher).
  const bool present = buffer_.take(frame);
  ++readFrame_;
  if (!present) {
    heldLeft_ *= kHoldDecay;
    heldRight_ *= kHoldDecay;
    left = heldLeft_;
    right = heldRight_;
    resumeBlend_ = 0.f;
    concealed_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const float newLeft = static_cast<float>(frame.left) * kSampleScale;
  const float newRight = static_cast<float>(frame.right) * kSampleScale;
  if (resumeBlend_ < 1.f) {
    // Nach einer Lücke vom ausklingenden Wert ins echte Signal überblenden (~2 ms), sonst knackt es
    heldLeft_ *= kHoldDecay;
    heldRight_ *= kHoldDecay;
    left = newLeft * resumeBlend_ + heldLeft_ * (1.f - resumeBlend_);
    right = newRight * resumeBlend_ + heldRight_ * (1.f - resumeBlend_);
    resumeBlend_ = std::min(1.f, resumeBlend_ + 1.f / 96.f);
  } else {
    left = newLeft;
    right = newRight;
  }
  heldLeft_ = left;
  heldRight_ = right;
  return true;
}

SKYAUDIO_HOT void SyncLane::render(float* out, uint32_t frames, int64_t heardAtUs, uint32_t outRate,
                                   const ClockSync& clock, uint32_t nowMs) {
  // Neu einrasten auf Wunsch des Netzwerk-Tasks (erstes Paket, Sprung).
  const uint32_t requested = resetRequest_.load(std::memory_order_acquire);
  if (requested != resetSeen_) {
    buffer_.clear(pendingStart_);
    readFrame_ = pendingStart_;
    resampler_.reset();
    locked_.store(false, std::memory_order_relaxed);
    resetSeen_ = requested;
    resetAck_.store(requested, std::memory_order_release);
  }

  const auto silence = [&] {
    // Ausblenden statt hart abbrechen
    for (uint32_t n = 0; n < frames; ++n) {
      gain_ = std::max(0.f, gain_ - 1.f / (kFadeSeconds * static_cast<float>(outRate)));
      out[2 * n] = heldLeft_ * gain_;
      out[2 * n + 1] = heldRight_ * gain_;
    }
  };
  if (!active(nowMs) || !clock.valid()) {
    locked_.store(false, std::memory_order_relaxed);
    silence();
    return;
  }

  uint32_t anchorFrame;
  int64_t anchorPlayAt;
  uint32_t before;
  do {
    before = anchorSeq_.load(std::memory_order_acquire);
    anchorFrame = anchorFrame_;
    anchorPlayAt = anchorPlayAt_;
  } while ((before & 1) != 0 || anchorSeq_.load(std::memory_order_acquire) != before);

  // Echte Rate des Leiters, sobald geschätzt (siehe onPacket), sonst die angegebene
  const double measured = rateEstimate_.load(std::memory_order_relaxed);
  const double rate = measured > 0 ? measured : static_cast<double>(rate_.load(std::memory_order_relaxed));
  // Welcher Frame des Leiters ist zu heardAtUs dran? Alles relativ zum Bezugsframe gerechnet: So bleibt double
  // genau, und der Überlauf von frameIndex (nach 24 h) stört nicht.
  const double leaderUs = static_cast<double>(clock.toLeader(heardAtUs) - anchorPlayAt);
  const double desired = leaderUs * rate / 1e6;  // Frames ab anchorFrame
  // Der Resampler gibt das Signal um seine halbe Filterlänge versetzt aus: so viele Frames weiter vorn lesen.
  constexpr double kResamplerDelay = SincResampler::kTaps / 2;

  if (!locked_.load(std::memory_order_relaxed)) {
    // Einrasten: Lesestelle auf den Frame setzen, der jetzt dran ist. Liegt er hinter dem schon Gelesenen
    // oder ist er noch nicht angekommen, eben noch warten (Stille), bis Zeit und Daten passen.
    const uint32_t target = anchorFrame + static_cast<uint32_t>(static_cast<int32_t>(std::floor(desired + kResamplerDelay)));
    const int32_t behindRead = static_cast<int32_t>(buffer_.readPosition() - target);
    const int32_t aheadOfData = static_cast<int32_t>(target - buffer_.writeHigh());
    if (behindRead > 0 || aheadOfData >= 0) {
      silence();
      return;
    }
    buffer_.skipTo(target);
    readFrame_ = target;
    resampler_.reset();
    integral_ = 0.0;
    errorFilter1_ = errorFilter2_ = 0.0;  // nach dem Einrasten stimmt die Lage, Filter von vorn
    locked_.store(true, std::memory_order_relaxed);
    relocks_.fetch_add(1, std::memory_order_relaxed);
  }

  // Abweichung: + = wir spielen schon weiter vorn als vorgesehen (zu früh), − = zu spät.
  const double position = static_cast<double>(static_cast<int32_t>(readFrame_ - anchorFrame)) - kResamplerDelay;
  const double error = position - desired;
  errorUs_.store(static_cast<int32_t>(-error * 1e6 / rate), std::memory_order_relaxed);
  if (std::fabs(error) > kRelockSeconds * rate) {
    locked_.store(false, std::memory_order_relaxed);  // nächster Block rastet neu ein
  }

  // Grundverhältnis (andere Rate, Gangabweichung der Quarze) plus PI-Korrektur der Restabweichung.
  // Abweichung zweistufig glätten (siehe kPullSeconds); Neu-Einrasten oben prüft weiter die ungefilterte
  const double blockSeconds = static_cast<double>(frames) / static_cast<double>(outRate);
  const double alpha = blockSeconds / (kErrorFilterSeconds + blockSeconds);
  errorFilter1_ += (error / rate - errorFilter1_) * alpha;
  errorFilter2_ += (errorFilter1_ - errorFilter2_) * alpha;
  const double errorSeconds = errorFilter2_;
  const double limit = kMaxCorrectionPpm * 1e-6;
  double correction = -errorSeconds / kPullSeconds - integral_ / (kPullSeconds * kIntegralSeconds);
  if (correction > limit || correction < -limit) {
    correction = std::max(-limit, std::min(limit, correction));  // am Anschlag nicht weiter aufsummieren (Windup)
  } else {
    integral_ += errorSeconds * static_cast<double>(frames) / static_cast<double>(outRate);
  }
  const double ratio = rate / static_cast<double>(outRate) * (1.0 + clock.driftPpm() * 1e-6) * (1.0 + correction);
  resampler_.process(out, frames, ratio, [this](float& left, float& right) { pullFrame(left, right); });

  for (uint32_t n = 0; n < frames; ++n) {
    gain_ = std::min(1.f, gain_ + 1.f / (kFadeSeconds * static_cast<float>(outRate)));
    out[2 * n] *= gain_;
    out[2 * n + 1] *= gain_;
  }
}

// --------------------------------------------------------------------------------------------- RoomTap

void RoomTap::init(float* delayStorage, uint32_t capacityFrames, uint8_t* packetStorage, uint32_t packetSlots) {
  delay_ = delayStorage;
  capacity_ = capacityFrames;
  packets_ = packetStorage;
  slots_ = packetSlots;
  reset();
}

void RoomTap::reset() {
  if (delay_ != nullptr) std::memset(delay_, 0, capacity_ * 2 * sizeof(float));
  write_ = 0;
  silentFrames_ = UINT32_MAX / 2;
  fill_ = 0;
  head_.store(0, std::memory_order_relaxed);
  tail_.store(0, std::memory_order_relaxed);
  pendingTake_ = false;
}

SKYAUDIO_HOT void RoomTap::process(float* inout, uint32_t frames, int64_t heardAtUs, uint32_t rate) {
  delayFrames_ = std::min(delayMs_.load(std::memory_order_relaxed) * rate / 1000, capacity_ - 1);
  const double usPerFrame = 1e6 / static_cast<double>(rate);
  const uint32_t groupId = groupId_.load(std::memory_order_relaxed);

  for (uint32_t n = 0; n < frames; ++n) {
    const float left = std::max(-1.f, std::min(1.f, inout[2 * n]));
    const float right = std::max(-1.f, std::min(1.f, inout[2 * n + 1]));

    // --- Paket für die Folger: Frame n erklingt überall zur Leiterzeit heardAt(n) + Verzögerung ---
    const uint32_t head = head_.load(std::memory_order_relaxed);
    const int32_t queued = static_cast<int32_t>(head - tail_.load(std::memory_order_acquire));
    const bool full = queued < 0 || static_cast<uint32_t>(queued) >= slots_;
    uint8_t* slot = packets_ + static_cast<size_t>(head % slots_) * kRoomPacketBytes;
    if (fill_ == 0 && !full) {
      RoomAudioHeader header{kMagicRoomAudio, kProtocolVersion, static_cast<uint8_t>(SampleFormat::S24), 2, 0, rate, groupId,
                             frameIndex_, heardAtUs + static_cast<int64_t>((n + delayFrames_) * usPerFrame)};
      std::memcpy(slot, &header, sizeof(header));
    }
    if (!full || fill_ > 0) {
      uint8_t* p = slot + sizeof(RoomAudioHeader) + fill_ * 6;
      const auto l = static_cast<int32_t>(left * 8388607.f);
      const auto r = static_cast<int32_t>(right * 8388607.f);
      p[0] = static_cast<uint8_t>(l); p[1] = static_cast<uint8_t>(l >> 8); p[2] = static_cast<uint8_t>(l >> 16);
      p[3] = static_cast<uint8_t>(r); p[4] = static_cast<uint8_t>(r >> 8); p[5] = static_cast<uint8_t>(r >> 16);
      if (++fill_ == kRoomFramesPerPacket) {
        fill_ = 0;
        head_.store(head + 1, std::memory_order_release);  // Paket fertig: Netzwerk-Task darf es holen
      }
    }
    ++frameIndex_;  // auch ohne Platz weiterzählen: Folger sehen dann eine Lücke statt verschobener Zeit

    // --- eigene Ausgabe: dasselbe Signal, um die Verzögerung später ---
    delay_[2 * write_] = left;
    delay_[2 * write_ + 1] = right;
    const uint32_t read = (write_ + capacity_ - delayFrames_) % capacity_;
    inout[2 * n] = delay_[2 * read];
    inout[2 * n + 1] = delay_[2 * read + 1];
    write_ = (write_ + 1) % capacity_;
    silentFrames_ = (std::fabs(left) < 1e-6f && std::fabs(right) < 1e-6f) ? silentFrames_ + 1 : 0;
  }
}

void RoomTap::restartAudio() {
  if (delay_ != nullptr) std::memset(delay_, 0, capacity_ * 2 * sizeof(float));
  write_ = 0;
  silentFrames_ = UINT32_MAX / 2;
  fill_ = 0;
}

bool RoomTap::copyPacketWith(uint32_t frame, uint8_t* out) const {
  const uint32_t head = head_.load(std::memory_order_acquire);
  const uint32_t available = slots_ < head ? slots_ - 1 : head;  // fertige Pakete; das in Arbeit (head) nie
  for (uint32_t back = 1; back <= available; ++back) {
    const uint32_t number = head - back;
    const uint8_t* slot = packets_ + static_cast<size_t>(number % slots_) * kRoomPacketBytes;
    RoomAudioHeader header;
    std::memcpy(&header, slot, sizeof(header));
    const int32_t offset = static_cast<int32_t>(frame - header.frameIndex);
    if (offset < 0 || offset >= static_cast<int32_t>(kRoomFramesPerPacket)) continue;
    std::memcpy(out, slot, kRoomPacketBytes);
    // Inzwischen überschrieben? Der Audio-Task schreibt nur in den Platz von head; reicht der Abstand nicht
    // mehr, könnte die Kopie halb neu sein: dann lieber verwerfen.
    const uint32_t nowHead = head_.load(std::memory_order_acquire);
    if (nowHead - number >= slots_) return false;
    std::memcpy(&header, out, sizeof(header));
    return static_cast<int32_t>(frame - header.frameIndex) >= 0 &&
           static_cast<int32_t>(frame - header.frameIndex) < static_cast<int32_t>(kRoomFramesPerPacket);
  }
  return false;
}

void RoomGapTracker::onPacket(uint32_t frameIndex, uint32_t frames, uint32_t sampleRate, uint32_t nowMs) {
  const uint32_t end = frameIndex + frames;
  if (!haveExpected_) {
    expected_ = end;
    haveExpected_ = true;
    return;
  }
  const int32_t gap = static_cast<int32_t>(frameIndex - expected_);
  if (gap > 0 && gap < static_cast<int32_t>(sampleRate)) {
    // Neue Lücke [expected_, frameIndex): merken (in Paketgröße zerlegt passt immer, eine Lücke reicht aber)
    if (count_ < kMaxGaps) {
      gaps_[count_++] = Gap{expected_, static_cast<uint32_t>(gap), nowMs, 0, 0};
      ++requested_;
    }
  } else if (gap >= static_cast<int32_t>(sampleRate) || gap < -static_cast<int32_t>(sampleRate)) {
    count_ = 0;  // Sprung (Leiter neu gestartet): alte Lücken gelten nicht mehr
  }
  if (static_cast<int32_t>(end - expected_) > 0 || gap >= static_cast<int32_t>(sampleRate) ||
      gap < -static_cast<int32_t>(sampleRate)) {
    expected_ = end;
  }
}

bool RoomTap::takePacket(const uint8_t*& data, size_t& length) {
  // Das zuletzt geholte Paket erst jetzt freigeben: Bis hierher hat der Netzwerk-Task es noch verschickt.
  if (pendingTake_) {
    tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    pendingTake_ = false;
  }
  const uint32_t tail = tail_.load(std::memory_order_relaxed);
  // Vorzeichenbehaftet: Selbst wenn die Zeiger je auseinanderliefen, nie endlos "es gibt noch Pakete" melden
  if (static_cast<int32_t>(head_.load(std::memory_order_acquire) - tail) <= 0) return false;
  data = packets_ + static_cast<size_t>(tail % slots_) * kRoomPacketBytes;
  length = kRoomPacketBytes;
  pendingTake_ = true;
  return true;
}

}  // namespace skyaudio
