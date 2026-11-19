#include "jitter_buffer.h"

namespace skyaudio {

namespace {

// Dekodiert ein Sample auf volle 32 Bit, damit der Rest der Kette nur ein Format kennt.
inline int32_t decodeSample(const uint8_t* p, SampleFormat format) {
  if (format == SampleFormat::S32) {
    const uint32_t raw = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    const auto value = static_cast<int32_t>(raw);
    // INT32_MIN markiert im Ring einen fehlenden Frame; der echte Wert ist 1 LSB daneben unhörbar.
    return value == INT32_MIN ? INT32_MIN + 1 : value;
  }
  if (format == SampleFormat::S24) {
    const uint32_t raw = (static_cast<uint32_t>(p[0]) << 8) | (static_cast<uint32_t>(p[1]) << 16) |
                         (static_cast<uint32_t>(p[2]) << 24);
    return static_cast<int32_t>(raw);
  }
  const uint32_t raw = (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 24);
  return static_cast<int32_t>(raw);
}

}  // namespace

void JitterBuffer::init(StereoFrame* storage, uint32_t capacity) {
  ring_ = storage;
  capacity_ = capacity;
  mask_ = capacity - 1;
  clear(0);
}

void JitterBuffer::clear(uint32_t startIndex) {
  for (uint32_t i = 0; i < capacity_; ++i) {
    ring_[i].left = kEmpty;
    ring_[i].right = 0;
  }
  read_.store(startIndex, std::memory_order_relaxed);
  writeHigh_.store(startIndex, std::memory_order_release);
}

JitterBuffer::WriteResult JitterBuffer::write(uint32_t frameIndex, const uint8_t* pcm,
                                              uint32_t frames, SampleFormat format,
                                              uint8_t channels) {
  const size_t sampleBytes = bytesPerSample(format);
  const size_t frameBytes = sampleBytes * channels;
  const uint32_t readPos = read_.load(std::memory_order_relaxed);

  // Abstände werden vorzeichenbehaftet gerechnet, damit der Überlauf von frameIndex nach
  // rund 24 Stunden Dauerbetrieb nichts ausmacht.
  const int32_t endDistance = static_cast<int32_t>(frameIndex + frames - readPos);
  if (endDistance <= 0) return WriteResult::TooLate;
  if (endDistance > static_cast<int32_t>(capacity_)) return WriteResult::TooFar;

  for (uint32_t i = 0; i < frames; ++i, pcm += frameBytes) {
    const uint32_t index = frameIndex + i;
    if (static_cast<int32_t>(index - readPos) < 0) continue;  // dieser Teil ist schon vorbei

    int32_t left = decodeSample(pcm, format);
    if (left == kEmpty) left = kEmpty + 1;  // Sonderwert darf nie als echtes Sample auftauchen
    const int32_t right = channels == 2 ? decodeSample(pcm + sampleBytes, format) : left;

    StereoFrame& slot = ring_[index & mask_];
    slot.right = right;
    slot.left = left;  // zuletzt: left != kEmpty heißt "Frame ist vollständig"
  }

  const uint32_t newEnd = frameIndex + frames;
  if (static_cast<int32_t>(newEnd - writeHigh_.load(std::memory_order_relaxed)) > 0) {
    writeHigh_.store(newEnd, std::memory_order_release);
  }
  return WriteResult::Stored;
}

bool JitterBuffer::take(StereoFrame& frame) {
  const uint32_t pos = read_.load(std::memory_order_relaxed);
  StereoFrame& slot = ring_[pos & mask_];
  const bool present = slot.left != kEmpty;
  if (present) {
    frame = slot;
    slot.left = kEmpty;
  }
  read_.store(pos + 1, std::memory_order_relaxed);
  return present;
}

void JitterBuffer::skipTo(uint32_t newRead) {
  uint32_t pos = read_.load(std::memory_order_relaxed);
  // Mehr als einen Ringumlauf muss nie freigegeben werden.
  uint32_t remaining = static_cast<uint32_t>(static_cast<int32_t>(newRead - pos) > 0 ? newRead - pos : 0);
  if (remaining > capacity_) remaining = capacity_;
  for (uint32_t i = 0; i < remaining; ++i, ++pos) ring_[pos & mask_].left = kEmpty;
  read_.store(newRead, std::memory_order_relaxed);
}

bool JitterBuffer::missingAny(uint32_t start, uint32_t frames) const {
  const uint32_t readPos = read_.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < frames; ++i) {
    const uint32_t index = start + i;
    if (static_cast<int32_t>(index - readPos) < 0) continue;  // schon vorbei, Nachliefern zwecklos
    if (ring_[index & mask_].left == kEmpty) return true;
  }
  return false;
}

void JitterBuffer::skipLeadingGap() {
  uint32_t pos = read_.load(std::memory_order_relaxed);
  const uint32_t high = writeHigh();
  while (static_cast<int32_t>(high - pos) > 0 && ring_[pos & mask_].left == kEmpty) ++pos;
  read_.store(pos, std::memory_order_relaxed);
}

}  // namespace skyaudio
