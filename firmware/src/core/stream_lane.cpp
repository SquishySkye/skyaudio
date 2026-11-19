#include "stream_lane.h"
#include "hot_path.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace skyaudio {

// Alle Funktionen, die je Audio-Block laufen, liegen im IRAM (SKYAUDIO_HOT), auch die Verwaltung (Latenz,
// Funkstufe, Zustand). Im Flash verdrängte sie der WLAN-Treiber ständig aus dem gemeinsamen Cache: gemessen
// ~40 µs je Block für ein paar Zustandsprüfungen.

namespace {

constexpr float kSampleScale = 1.0f / 2147483648.0f;

// Verdeckung bei fehlenden Frames: Der letzte Wert klingt in rund 1 ms aus, statt hart auf 0 zu springen.
constexpr float kHoldDecay = 0.98f;
// Rückkehr zum echten Signal: Überblendung über rund 2 ms.
constexpr float kResumeStep = 1.0f / 96.0f;

}  // namespace

void StreamLane::init(StereoFrame* ringStorage, uint32_t ringCapacity) {
  buffer_.init(ringStorage, ringCapacity);
  resampler_.reset();
  clock_.resetAll();
}

SKYAUDIO_HOT uint32_t StreamLane::maxLatencyMs() const {
  // Etwas Abstand zum Ringende, weil Sender paketweise und in Bursts liefern.
  // Ring in Frames: Bei 96 kHz reicht er nur halb so lange wie bei 48 kHz
  const uint64_t rate = std::max<uint32_t>(sourceRate(), 44100);
  return static_cast<uint32_t>(static_cast<uint64_t>(buffer_.capacity()) * 700 / rate);
}

SKYAUDIO_HOT uint32_t StreamLane::autoCeilingMs() const {
  return std::min(kAutoCeilingMs[priority_.load(std::memory_order_relaxed)], maxLatencyMs());
}

SKYAUDIO_HOT uint32_t StreamLane::targetFrames() const {
  const uint32_t ms = autoLatency_.load(std::memory_order_relaxed) ? autoTargetMs_.load(std::memory_order_relaxed)
                                                                    : latencyMs_.load(std::memory_order_relaxed);
  return static_cast<uint32_t>(static_cast<uint64_t>(ms) * ratePlaying_ / 1000);
}

SKYAUDIO_HOT StreamLane::PacketResult StreamLane::onPacket(const uint8_t* data, size_t length, uint32_t nowMs) {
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

  const bool known = senderActive_.load(std::memory_order_relaxed) && header.senderId == activeSender_;

  if (header.type == static_cast<uint8_t>(PacketType::Stop)) {
    if (!known) return PacketResult::Ignored;
    senderActive_.store(false, std::memory_order_relaxed);
    return PacketResult::Stopped;
  }
  if (header.type != static_cast<uint8_t>(PacketType::Audio)) {
    statMalformed_.fetch_add(1, std::memory_order_relaxed);
    return PacketResult::Ignored;
  }

  // Format prüfen, bevor irgendetwas aus dem Paket verwendet wird.
  const auto format = static_cast<SampleFormat>(header.format);
  const bool formatOk = (format == SampleFormat::S16 || format == SampleFormat::S24 || format == SampleFormat::S32) &&
                        (header.channels == 1 || header.channels == 2) &&
                        isSupportedRate(header.sampleRate);
  if (!formatOk) {
    statMalformed_.fetch_add(1, std::memory_order_relaxed);
    return PacketResult::Ignored;
  }
  const size_t frameBytes = bytesPerSample(format) * header.channels;
  const size_t payloadBytes = length - sizeof(PacketHeader);
  if (payloadBytes == 0 || payloadBytes % frameBytes != 0) {
    statMalformed_.fetch_add(1, std::memory_order_relaxed);
    return PacketResult::Ignored;
  }
  const uint32_t frames = static_cast<uint32_t>(payloadBytes / frameBytes);

  // Wer darf senden? Immer nur einer: Der aktive Sender behält das Gerät, bis er stoppt oder schweigt.
  if (!known) {
    const uint32_t silentFor = nowMs - lastPacketMs_.load(std::memory_order_relaxed);
    if (senderActive_.load(std::memory_order_relaxed) && silentFor < kSenderTimeoutMs) {
      statRejected_.fetch_add(1, std::memory_order_relaxed);
      return PacketResult::Ignored;
    }
    activeSender_ = header.senderId;
    publicSender_.store(header.senderId, std::memory_order_relaxed);
    senderActive_.store(true, std::memory_order_relaxed);
    pendingStartIndex_ = header.frameIndex;
    pendingRate_ = header.sampleRate;
    format_.store(header.format, std::memory_order_relaxed);
    requestedEpoch_.fetch_add(1, std::memory_order_release);
  }

  // Bekannter Sender mit neuer Rate (dynamische Rate, rate_policy.h): wie ein Neustart behandeln. Der Ring
  // wird für die neue Rate vorbereitet, die Ausgabe zieht mit (AudioCore::render), Frame-Nummern beginnen neu.
  if (known && header.sampleRate != pendingRate_) {
    pendingStartIndex_ = header.frameIndex;
    pendingRate_ = header.sampleRate;
    requestedEpoch_.fetch_add(1, std::memory_order_release);
  }

  lastPacketMs_.store(nowMs, std::memory_order_relaxed);
  format_.store(header.format, std::memory_order_relaxed);  // Sender wechseln die Bittiefe mitten im Stream

  // Der Audio-Task hat den Ring noch nicht für diesen Sender vorbereitet.
  if (ackEpoch_.load(std::memory_order_acquire) != requestedEpoch_.load(std::memory_order_relaxed)) {
    return PacketResult::Ignored;
  }

  // Lücke vor diesem Paket? Dann fehlen Pakete dazwischen: zum Nachfordern vormerken.
  const uint32_t highBefore = buffer_.writeHigh();
  const int32_t gap = static_cast<int32_t>(header.frameIndex - highBefore);
  // Nicht direkt nach dem Sitzungsstart: Dort fehlen gewollt die Pakete, die vor dem Leeren des Rings kamen.
  const bool sessionStart = highBefore == pendingStartIndex_;
  if (known && !sessionStart && gap > 0 && static_cast<uint32_t>(gap) <= kNackMaxGapFrames) {
    noteGap(highBefore, static_cast<uint32_t>(gap));
  }

  const auto result = buffer_.write(header.frameIndex, data + sizeof(PacketHeader), frames, format,
                                    header.channels);
  if (result == JitterBuffer::WriteResult::TooLate) {
    statLate_.fetch_add(1, std::memory_order_relaxed);
    return PacketResult::Ignored;
  }
  if (result == JitterBuffer::WriteResult::TooFar) {
    // Der Stream ist gesprungen (z. B. Sender war lange weg). Wie ein Neustart behandeln.
    pendingStartIndex_ = header.frameIndex;
    pendingRate_ = header.sampleRate;
    requestedEpoch_.fetch_add(1, std::memory_order_release);
    return PacketResult::Ignored;
  }

  statPackets_.fetch_add(1, std::memory_order_relaxed);
  statBytes_.fetch_add(static_cast<uint32_t>(length), std::memory_order_relaxed);
  return PacketResult::Accepted;
}

SKYAUDIO_HOT void StreamLane::noteGap(uint32_t start, uint32_t frames) {
  for (PendingNack& slot : nacks_) {
    if (slot.tries != 0) continue;
    slot = PendingNack{start, frames, 0, 1, true};
    statNacked_.fetch_add(frames, std::memory_order_relaxed);
    return;
  }
  // Alle Plätze belegt: Das Netz verliert gerade sehr viel, dann hilft Nachfordern ohnehin wenig.
}

SKYAUDIO_HOT size_t StreamLane::collectNacks(NackRange* out, size_t max, uint32_t nowMs, uint32_t& senderId) {
  senderId = activeSender_;
  size_t count = 0;
  for (PendingNack& slot : nacks_) {
    if (slot.tries == 0) continue;
    if (!senderActive_.load(std::memory_order_relaxed)) {
      slot.tries = 0;
      continue;
    }
    bool send = slot.due;
    if (!send && nowMs - slot.lastSentMs >= kNackRetryMs) {
      // Noch offen? Nur dann erneut fragen. Fertig, verloren oder schon gespielt: Platz freigeben.
      if (slot.tries < kNackTries && buffer_.missingAny(slot.start, slot.frames)) {
        ++slot.tries;
        send = true;
      } else {
        slot.tries = 0;
      }
    }
    if (send && count < max) {
      out[count++] = NackRange{slot.start, slot.frames};
      slot.due = false;
      slot.lastSentMs = nowMs;
    }
  }
  return count;
}

SKYAUDIO_HOT void StreamLane::handleSessionChange() {
  const uint32_t requested = requestedEpoch_.load(std::memory_order_acquire);
  if (requested == ackEpoch_.load(std::memory_order_relaxed)) return;

  buffer_.clear(pendingStartIndex_);
  clock_.resetAll();
  state_.store(StreamState::Buffering, std::memory_order_relaxed);
  underrunPending_ = false;
  // Ein neuer Sender kann ganz andere Schübe liefern (Windows 10 ms, Handy 20 ms): Gelerntes gilt nicht mehr.
  // Springt derselbe Stream nur, bleibt es erhalten.
  const uint32_t sender = publicSender_.load(std::memory_order_relaxed);
  if (sender != autoSender_) {
    autoSender_ = sender;
    resetAutoLatency();
  }
  if (pendingRate_ != ratePlaying_) {
    // Filter hängen an der Abtastrate.
    ratePlaying_ = pendingRate_;
    outputRate_.store(ratePlaying_, std::memory_order_relaxed);
  }
  ackEpoch_.store(requested, std::memory_order_release);
}

void StreamLane::setParams(const DspParams& params) {
  adaptivePackets_.store(params.adaptivePackets, std::memory_order_relaxed);  // sofort, für die Rückmeldung
  priority_.store(params.linkPriority > 2 ? 1 : params.linkPriority, std::memory_order_relaxed);
  const uint8_t limit = params.maxBitsLimit;
  bitsLimit_.store(limit == 16 || limit == 24 ? limit : 32, std::memory_order_relaxed);
  while (paramsLock_.test_and_set(std::memory_order_acquire)) {
    // Sperre wird nur für einen kurzen Kopiervorgang gehalten.
  }
  pendingParams_ = params;
  paramsLock_.clear(std::memory_order_release);
  latencyMs_.store(params.latencyMs, std::memory_order_relaxed);
  autoLatency_.store(params.autoLatency, std::memory_order_relaxed);
  paramsDirty_.store(true, std::memory_order_release);
}

SKYAUDIO_HOT void StreamLane::applyPendingParams() {
  if (paramsDirty_.load(std::memory_order_acquire)) {
    if (!paramsLock_.test_and_set(std::memory_order_acquire)) {
      params_ = pendingParams_;
      paramsDirty_.store(false, std::memory_order_relaxed);
      paramsLock_.clear(std::memory_order_release);
    }
  }
}

void StreamLane::resetAutoLatency() {
  autoTargetMs_.store(kAutoStartMs, std::memory_order_relaxed);
  autoIncidents_ = 0;
  autoWindowSeconds_ = kAutoLearnWindowS;
  resetAutoWindow();
}

void StreamLane::resetAutoWindow() {
  autoWindowFrames_ = 0;
  autoWindowMinFill_ = UINT32_MAX;
}

// Eine Störung: Puffer vergrößern und das nächste Absenken immer länger hinauszögern. So pendelt der Puffer
// bei einem seltenen, wiederkehrenden Funkaussetzer nicht ständig erneut in denselben Fehler.
//
// outageMs: wie lange der Puffer leer war. Um so viel war er zu klein, also wächst er auch um so viel (plus
// Reserve). Bei einem 200-ms-Funkstau reicht so ein einziger Aussetzer statt fünfzig kleiner Schritte.
void StreamLane::noteAutoIncident(uint32_t outageMs) {
  const uint32_t ceiling = autoCeilingMs();
  const uint32_t current = autoTargetMs_.load(std::memory_order_relaxed);
  const uint32_t raise = std::max(kAutoRaiseMs, outageMs + kAutoRaiseMs);
  autoTargetMs_.store(std::min(current + raise, ceiling), std::memory_order_relaxed);
  ++autoIncidents_;
  ++recentIncidents_;
  framesSinceIncident_ = 0;
  const uint32_t doublings = std::min<uint32_t>(autoIncidents_ - 1, 10);
  autoWindowSeconds_ = std::min(kAutoCalmWindowS << doublings, kAutoMaxHoldS);
  resetAutoWindow();
}

// Leer gelaufen: Kommen bald wieder Pakete, war es ein Aussetzer. Kommt lange nichts, pausiert der Sender nur
// (unter Linux und Windows liefert das Abgreifen ohne laufenden Ton einfach nichts). Das ist kein Fehler.
SKYAUDIO_HOT void StreamLane::resolveUnderrun(uint32_t blockFrames) {
  if (!underrunPending_) return;
  if (buffer_.fill() > 0) {
    underrunPending_ = false;
    statUnderruns_.fetch_add(1, std::memory_order_relaxed);
    if (autoLatency_.load(std::memory_order_relaxed)) {
      noteAutoIncident(static_cast<uint32_t>(static_cast<uint64_t>(outageFrames_) * 1000 / ratePlaying_));
    }
    return;
  }
  outageFrames_ += blockFrames;
  if (outageFrames_ > kOutageLimitMs * ratePlaying_ / 1000) underrunPending_ = false;
}

SKYAUDIO_HOT void StreamLane::updateAutoLatency(StreamState state, uint32_t blockFrames) {
  // Immer mitlesen, damit beim Einschalten keine alten verspäteten Pakete als neue Störung zählen.
  const uint32_t late = statLate_.load(std::memory_order_relaxed);
  const bool latePacket = late != seenLate_;
  seenLate_ = late;

  if (!autoLatency_.load(std::memory_order_relaxed) || state != StreamState::Playing || !clock_.steady()) {
    // Während einer Verschiebung sinkt der Stand gewollt, das sagt nichts über das Netz.
    resetAutoWindow();
    if (!latePacket || state != StreamState::Playing || !autoLatency_.load(std::memory_order_relaxed)) return;
  }

  const uint32_t msToFrames = ratePlaying_ / 1000;
  const uint32_t before = autoTargetMs_.load(std::memory_order_relaxed);

  // Verspätetes Paket: Es ist schon eine Lücke entstanden, aber der Puffer lief nicht leer. Ohne Neupuffern
  // anheben, sonst käme zur kleinen Lücke noch eine größere dazu.
  if (latePacket) {
    noteAutoIncident();
    const uint32_t after = autoTargetMs_.load(std::memory_order_relaxed);
    clock_.shiftSetpoint(static_cast<double>(after - before) * msToFrames);
    lastTarget_ = targetFrames();
    return;
  }

  // Funk schlechter geworden: Mindestpuffer der Stufe sofort herstellen, per (schneller) Taktverschiebung.
  // Vorbeugend, damit nicht erst der nächste Funkstau einen Aussetzer braucht, um ihn zu vergrößern.
  const uint8_t level = linkLevel_.load(std::memory_order_relaxed);
  const uint32_t floorMs = kLevelFloorMs[priority_.load(std::memory_order_relaxed)][level];
  if (before < floorMs) {
    autoTargetMs_.store(floorMs, std::memory_order_relaxed);
    clock_.shiftSetpoint(static_cast<double>(floorMs - before) * msToFrames);
    lastTarget_ = targetFrames();
    resetAutoWindow();
    return;
  }

  autoWindowMinFill_ = std::min(autoWindowMinFill_, buffer_.fill());
  autoWindowFrames_ += blockFrames;
  // Bei gutem, gemessenem Funk kurze Fenster: Zurück am Router soll die Latenz schnell wieder sinken.
  // Ohne Signalstärke (Simulator, Tests) bleibt es beim vorsichtigen Lernen mit wachsender Sperre.
  const bool goodRadio = level == 0 && linkRssi_.load(std::memory_order_relaxed) != 0;
  const uint32_t windowSeconds = goodRadio ? std::min(autoWindowSeconds_, kGoodWindowS) : autoWindowSeconds_;
  if (autoWindowFrames_ < windowSeconds * ratePlaying_) return;

  // Reserve über dem Tiefststand des Fensters. Der Rest der laufenden Regelung wird herausgerechnet.
  const double spareFrames = static_cast<double>(autoWindowMinFill_) - clock_.fillError();
  const auto spareMs = static_cast<int32_t>(std::floor(spareFrames / msToFrames));
  const uint32_t ceiling = autoCeilingMs();

  // Gutes Funksignal: große Schritte. Ohne Störung bisher zügig, danach vorsichtig in 1-ms-Schritten.
  const int32_t maxStepMs = goodRadio && framesSinceIncident_ > kRecentIncidentS * ratePlaying_
                                ? static_cast<int32_t>(kGoodMaxStepMs)
                                : (autoIncidents_ == 0 ? 4 : 1);
  int32_t changeMs = 0;
  if (spareMs > kAutoMarginMs) {
    changeMs = -std::min(spareMs - kAutoMarginMs, maxStepMs);
  } else if (spareMs < 1) {
    changeMs = 1;  // knapp vorbei: vorbeugend etwas Luft schaffen, bevor es knackt
  }
  const int64_t wanted = static_cast<int64_t>(before) + changeMs;
  const uint32_t after = static_cast<uint32_t>(
      std::max<int64_t>(std::max(kAutoFloorMs, floorMs), std::min<int64_t>(wanted, ceiling)));
  if (after != before) {
    autoTargetMs_.store(after, std::memory_order_relaxed);
    if (before - std::min(before, after) >= kSkipStepMs) {
      // Großer Schritt abwärts: einmal überspringen statt minutenlang verschieben.
      skipFrames((before - after) * msToFrames);
    } else {
      clock_.shiftSetpoint((static_cast<double>(after) - before) * msToFrames);
    }
    lastTarget_ = targetFrames();  // gewollte Änderung, kein Neupuffern
  }
  autoWindowSeconds_ = autoIncidents_ == 0 ? kAutoLearnWindowS : kAutoCalmWindowS;
  resetAutoWindow();
}

void StreamLane::setLinkRssi(int rssiDbm) {
  // Glätten (etwa 3 Werte), ein einzelner schlechter Messwert soll keine Stufe auslösen. 0 = unbekannt.
  const int previous = linkRssi_.load(std::memory_order_relaxed);
  const int smoothed = (rssiDbm == 0 || previous == 0) ? rssiDbm : (previous * 2 + rssiDbm) / 3;
  linkRssi_.store(smoothed, std::memory_order_relaxed);
}

// Funkstufe aus Signalstärke und Aussetzern der letzten Zeit. Ohne Signalstärke (Simulator) zählen nur Aussetzer.
SKYAUDIO_HOT void StreamLane::updateLinkLevel(uint32_t blockFrames) {
  if (framesSinceIncident_ < UINT32_MAX - blockFrames) framesSinceIncident_ += blockFrames;
  if (framesSinceIncident_ > kRecentIncidentS * ratePlaying_) recentIncidents_ = 0;

  const uint8_t current = linkLevel_.load(std::memory_order_relaxed);
  uint8_t fromRssi = 0;
  const int rssi = linkRssi_.load(std::memory_order_relaxed);
  if (rssi != 0) {
    // Hysterese: Eine Stufe verlassen erst, wenn das Signal deutlich jenseits der Grenze liegt.
    const int good = kRssiGood - (current == 0 ? kRssiHysteresis : 0);
    const int weak = kRssiWeak + (current == 2 ? kRssiHysteresis : 0);
    fromRssi = rssi >= good ? 0 : (rssi >= weak ? 1 : 2);
  }
  const uint8_t fromIncidents = recentIncidents_ >= 3 ? 2 : (recentIncidents_ >= 1 ? 1 : 0);
  linkLevel_.store(std::max(fromRssi, fromIncidents), std::memory_order_relaxed);
}

// Überspringt Frames an der Leseposition, kurz überblendet. Der Regler misst danach neu ein.
void StreamLane::skipFrames(uint32_t frames) {
  const uint32_t available = buffer_.fill();
  if (available == 0) return;
  buffer_.skipTo(buffer_.readPosition() + std::min(frames, available - 1));
  clock_.restart();
  resumeBlend_ = 0.f;
  statResyncs_.fetch_add(1, std::memory_order_relaxed);
}

// Pufferstand gegen das Ziel prüfen. Kommen nach einem Funkstau alle gestauten Pakete auf einmal, steht der
// Puffer weit über dem Ziel, und der Regler hält diesen Stand sonst als neuen Sollwert fest. Gekürzt wird
// nur so weit, dass der Tiefststand der letzten Sekunden noch über der Reserve bleibt.
SKYAUDIO_HOT void StreamLane::correctExcessFill(StreamState state, uint32_t blockFrames) {
  if (state != StreamState::Playing || !clock_.steady()) {
    excessWindowFrames_ = 0;
    excessMinFill_ = UINT32_MAX;
    return;
  }
  excessMinFill_ = std::min(excessMinFill_, buffer_.fill());
  excessWindowFrames_ += blockFrames;
  if (excessWindowFrames_ < kExcessWindowS * ratePlaying_) return;

  const uint32_t target = targetFrames();
  const double average = clock_.averageFill();
  const double excess = average - static_cast<double>(target);
  const double marginFrames = static_cast<double>(kAutoMarginMs) * ratePlaying_ / 1000.0;
  const double room = static_cast<double>(excessMinFill_) - marginFrames;
  const double cut = std::min(excess, room);
  if (cut > static_cast<double>(kExcessMs) * ratePlaying_ / 1000.0) skipFrames(static_cast<uint32_t>(cut));
  excessWindowFrames_ = 0;
  excessMinFill_ = UINT32_MAX;
}

SKYAUDIO_HOT void StreamLane::updatePlaybackState(uint32_t nowMs, uint32_t blockFrames) {
  // Zuerst: Beide können das Ziel ändern, und das Neupuffern unten soll schon das neue Ziel verwenden.
  resolveUnderrun(blockFrames);
  updateLinkLevel(blockFrames);
  updateAutoLatency(state_.load(std::memory_order_relaxed), blockFrames);
  correctExcessFill(state_.load(std::memory_order_relaxed), blockFrames);

  const uint32_t target = targetFrames();
  StreamState state = state_.load(std::memory_order_relaxed);
  // Vorzeichenbehaftet: Der Netzwerk-Task läuft auf dem anderen Kern und kann eine Zeit eintragen, die
  // minimal neuer ist als nowMs. Vorzeichenlos ergäbe das "schweigt seit 49 Tagen".
  const int32_t silentFor = static_cast<int32_t>(nowMs - lastPacketMs_.load(std::memory_order_relaxed));

  // Sender schweigt zu lange oder hat gestoppt: Sobald der Puffer leer ist, wird das Gerät wieder frei.
  const bool streamEnded = !senderActive_.load(std::memory_order_relaxed) || silentFor > static_cast<int32_t>(kIdleTimeoutMs);
  if (streamEnded && state == StreamState::Buffering) {
    senderActive_.store(false, std::memory_order_relaxed);
    state = StreamState::Idle;
  }

  if (state == StreamState::Idle && senderActive_.load(std::memory_order_relaxed)) {
    state = StreamState::Buffering;  // gleicher Sender meldet sich zurück
  }

  // Latenz im Betrieb geändert: Einmal kurz neu puffern. Der Regler bräuchte dafür sonst über eine Minute.
  if (target != lastTarget_) {
    if (state == StreamState::Playing) state = StreamState::Buffering;
    lastTarget_ = target;
  }

  if (state == StreamState::Buffering) {
    buffer_.skipLeadingGap();
    const uint32_t high = buffer_.writeHigh();
    if (buffer_.fill() >= target) {
      // Ab hier läuft der Lesezeiger. Exakt auf den Zielabstand setzen, Älteres ist überholt.
      buffer_.skipTo(high - target);
      clock_.restart();
      state = StreamState::Playing;
    }
  } else if (state == StreamState::Playing) {
    const uint32_t fill = buffer_.fill();
    // Weit überfüllt (z. B. WLAN-Hänger mit nachgelieferten Paketen): Aufholen per Sprung. Der Regler
    // allein bräuchte dafür Minuten, und die Latenz wäre die ganze Zeit zu hoch.
    const uint32_t tolerance = std::max<uint32_t>(target, ratePlaying_ / 10);
    if (fill > target + tolerance) {
      buffer_.skipTo(buffer_.writeHigh() - target);
      clock_.restart();
      resumeBlend_ = 0.f;
      statResyncs_.fetch_add(1, std::memory_order_relaxed);
    }
    clockPpm_.store(clock_.ppm(), std::memory_order_relaxed);
  }
  state_.store(state, std::memory_order_relaxed);
}

SKYAUDIO_HOT void StreamLane::pullFrame(float& left, float& right) {
  StereoFrame frame;
  const StreamState state = state_.load(std::memory_order_relaxed);

  bool present = false;
  if (state == StreamState::Playing) {
    if (buffer_.fill() == 0) {
      // Puffer leer: neu puffern, statt jeden einzelnen Frame als Verlust zu zählen.
      // Nach einem Stop-Paket ist das Leerlaufen gewollt und zählt nicht als Aussetzer.
      // Gezählt wird erst in resolveUnderrun(), wenn feststeht, dass es keine Pause beim Sender war.
      if (senderActive_.load(std::memory_order_relaxed)) {
        underrunPending_ = true;
        outageFrames_ = 0;
      }
      state_.store(StreamState::Buffering, std::memory_order_relaxed);
    } else {
      present = buffer_.take(frame);
      if (!present) statConcealed_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  if (!present) {
    heldLeft_ *= kHoldDecay;
    heldRight_ *= kHoldDecay;
    left = heldLeft_;
    right = heldRight_;
    resumeBlend_ = 0.f;
    return;
  }

  const float newLeft = static_cast<float>(frame.left) * kSampleScale;
  const float newRight = static_cast<float>(frame.right) * kSampleScale;
  if (resumeBlend_ < 1.f) {
    // Nach einer Lücke vom ausklingenden Wert in das echte Signal überblenden.
    heldLeft_ *= kHoldDecay;
    heldRight_ *= kHoldDecay;
    left = newLeft * resumeBlend_ + heldLeft_ * (1.f - resumeBlend_);
    right = newRight * resumeBlend_ + heldRight_ * (1.f - resumeBlend_);
    resumeBlend_ = std::min(1.f, resumeBlend_ + kResumeStep);
    heldLeft_ = left;
    heldRight_ = right;
    return;
  }
  left = newLeft;
  right = newRight;
  heldLeft_ = newLeft;
  heldRight_ = newRight;
}

#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
#include <esp_timer.h>
// Messfassung: µs in der Verwaltung je Block, im Resampler (mit Puffer-Lesen) und in ruhenden Spuren
std::atomic<uint32_t> gProfLaneAdmin{0}, gProfLaneResample{0}, gProfLaneIdle{0};
#endif

SKYAUDIO_HOT void StreamLane::renderLane(float* out, uint32_t frames, uint32_t nowMs, uint32_t outRate) {
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
  const int64_t profStart = esp_timer_get_time();
#endif
  handleSessionChange();
  applyPendingParams();
  updatePlaybackState(nowMs, frames);
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
  const int64_t profAdmin = esp_timer_get_time();
#endif

  const StreamState state = state_.load(std::memory_order_relaxed);

  // Spur ruht und ist ausgeblendet: nichts rechnen. Spart unterwegs Akku in der Powerbank.
  if (state == StreamState::Idle && streamGain_ <= 0.f) {
    std::memset(out, 0, frames * 2 * sizeof(float));
    level_.store(0.f, std::memory_order_relaxed);
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
    gProfLaneIdle.fetch_add(static_cast<uint32_t>(esp_timer_get_time() - profStart), std::memory_order_relaxed);
#endif
    return;
  }

  // Verhältnis = Taktausgleich (nahe 1) mal Ratenwandlung, falls dieser Sender eine andere Rate hat als die
  // Ausgabe (z. B. 44,1 kHz vom Handy, während der PC mit 48 kHz die Ausgaberate vorgibt).
  const double rateRatio = static_cast<double>(ratePlaying_) / static_cast<double>(outRate);
  double ratio = rateRatio;
  if (state == StreamState::Playing) {
    ratio = clock_.update(buffer_.fill(), frames, outRate) * rateRatio;
  }
  resampler_.process(out, frames, ratio, [this](float& left, float& right) { pullFrame(left, right); });
#if defined(ESP_PLATFORM) && defined(SKYAUDIO_TASK_STATS)
  const int64_t profResampled = esp_timer_get_time();
  gProfLaneAdmin.fetch_add(static_cast<uint32_t>(profAdmin - profStart), std::memory_order_relaxed);
  gProfLaneResample.fetch_add(static_cast<uint32_t>(profResampled - profAdmin), std::memory_order_relaxed);
#endif

  // Ein-/Ausblenden, wenn der Stream beginnt oder der Puffer leerläuft.
  const float targetGain = state_.load(std::memory_order_relaxed) == StreamState::Playing ? 1.f : 0.f;
  const float fadeStep = 1.f / (kFadeSeconds * static_cast<float>(outRate));
  float peak = 0.f;
  for (uint32_t n = 0; n < frames; ++n) {
    if (streamGain_ < targetGain) {
      streamGain_ = std::min(targetGain, streamGain_ + fadeStep);
    } else if (streamGain_ > targetGain) {
      streamGain_ = std::max(targetGain, streamGain_ - fadeStep);
    }
    out[2 * n] *= streamGain_;
    out[2 * n + 1] *= streamGain_;
    peak = std::max(peak, std::max(std::fabs(out[2 * n]), std::fabs(out[2 * n + 1])));
  }
  // Schnell hoch, langsam runter (etwa 1 s bei 1-ms-Blöcken): kurze Pausen im Lied gelten nicht als Stille.
  level_.store(std::max(peak, level_.load(std::memory_order_relaxed) * 0.995f), std::memory_order_relaxed);
}

StreamStats StreamLane::stats() const {
  StreamStats s;
  s.state = state_.load(std::memory_order_relaxed);
  s.sampleRate = outputRate_.load(std::memory_order_relaxed);
  s.format = format_.load(std::memory_order_relaxed);
  s.senderId = senderActive_.load(std::memory_order_relaxed) ? publicSender_.load(std::memory_order_relaxed) : 0;
  s.packets = statPackets_.load(std::memory_order_relaxed);
  s.bytes = statBytes_.load(std::memory_order_relaxed);
  s.latePackets = statLate_.load(std::memory_order_relaxed);
  s.rejectedPackets = statRejected_.load(std::memory_order_relaxed);
  s.malformedPackets = statMalformed_.load(std::memory_order_relaxed);
  s.concealedFrames = statConcealed_.load(std::memory_order_relaxed);
  s.underruns = statUnderruns_.load(std::memory_order_relaxed);
  s.resyncs = statResyncs_.load(std::memory_order_relaxed);
  s.fillFrames = buffer_.fill();
  s.targetFrames = targetFrames();
  s.clockPpm = clockPpm_.load(std::memory_order_relaxed);
  s.linkLevel = linkLevel_.load(std::memory_order_relaxed);
  s.packMultiplier = packMultiplier();
  s.maxBits = maxBits();
  s.linkRssi = static_cast<int8_t>(linkRssi_.load(std::memory_order_relaxed));
  return s;
}

}  // namespace skyaudio
