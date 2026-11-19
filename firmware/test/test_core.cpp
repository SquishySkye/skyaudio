// Host-Tests des Audiokerns. Bauen und starten: firmware/test/run.sh
//
// Geprüft wird das Verhalten, das man später hört: Pegel, Frequenzgang, Reaktion auf Paketverlust,
// vertauschte Pakete, Taktabweichung und konkurrierende Sender.
#include <cassert>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <random>
#include <string>
#include <vector>
#include <cstring>

#include "../src/core/audio_core.h"
#include "../src/core/chachapoly.h"
#include "../src/core/rate_policy.h"

using namespace skyaudio;

namespace {

int failures = 0;

#define CHECK(condition, ...)              \
  do {                                     \
    if (!(condition)) {                    \
      ++failures;                          \
      std::printf("  FEHLER %s: ", #condition); \
      std::printf(__VA_ARGS__);            \
      std::printf("\n");                   \
    }                                      \
  } while (0)

constexpr uint32_t kRate = 48000;
constexpr uint32_t kBlock = 128;
constexpr double kPi = 3.14159265358979;

// Baut Audiopakete wie ein echter Sender; das Signal liefert signal(frameIndex).
class FakeSender {
 public:
  explicit FakeSender(uint32_t id, SampleFormat format = SampleFormat::S16) : id_(id), format_(format) {}

  template <typename Signal>
  std::vector<uint8_t> packet(uint32_t frameIndex, uint32_t frames, Signal&& signal) const {
    const size_t sampleBytes = bytesPerSample(format_);
    std::vector<uint8_t> bytes(sizeof(PacketHeader) + frames * sampleBytes * 2);
    PacketHeader header{kMagicAudio, kProtocolVersion, 0, static_cast<uint8_t>(format_), 2, kRate, id_, frameIndex};
    std::memcpy(bytes.data(), &header, sizeof(header));
    uint8_t* p = bytes.data() + sizeof(header);
    const double scale = format_ == SampleFormat::S32 ? 2147483647.0 : (format_ == SampleFormat::S24 ? 8388607.0 : 32767.0);
    for (uint32_t n = 0; n < frames; ++n) {
      const auto value = static_cast<int32_t>(std::llround(signal(frameIndex + n) * scale));
      for (int channel = 0; channel < 2; ++channel) {
        for (size_t b = 0; b < sampleBytes; ++b) *p++ = static_cast<uint8_t>(value >> (8 * b));
      }
    }
    return bytes;
  }

 private:
  uint32_t id_;
  SampleFormat format_;
};

// Kern mit Speicher und neutralen Einstellungen.
struct Fixture {
  std::vector<StereoFrame> ring = std::vector<StereoFrame>(1 << 16);
  AudioCore core;

  explicit Fixture(DspParams params = neutral()) {
    core.init(ring.data(), static_cast<uint32_t>(ring.size()));
    core.setParams(params);
  }

  static DspParams neutral() {
    DspParams p;
    p.volume = 1.f;
    p.limiter = false;
    p.autoLatency = false;  // Tests mit festem Puffer sollen nicht von der Automatik abhängen
    p.latencyMs = 40;
    return p;
  }
};

// Spielt seconds Sekunden Stream ab und liefert das Ausgangssignal des linken Kanals.
// driftPpm simuliert einen schneller laufenden Sender, dropEvery verwirft jedes n-te Paket.
struct RunOptions {
  double seconds = 2.0;
  double driftPpm = 0.0;
  uint32_t dropEvery = 0;
  uint32_t burstPackets = 1;  // so viele Pakete kommen je Ankunft (wie bei einem PipeWire-Quantum)
};

template <typename Signal>
std::vector<float> runStream(Fixture& f, const FakeSender& sender, const RunOptions& options, Signal&& signal) {
  std::vector<float> output;
  std::vector<float> block(kBlock * 2);
  uint32_t sentFrames = 0;
  uint64_t renderedFrames = 0;
  uint32_t packetCount = 0;
  const uint32_t totalFrames = static_cast<uint32_t>(options.seconds * kRate);
  const double senderRate = kRate * (1.0 + options.driftPpm * 1e-6);

  while (renderedFrames < totalFrames) {
    const double t = static_cast<double>(renderedFrames) / kRate;
    const uint32_t nowMs = static_cast<uint32_t>(t * 1000.0);
    const auto due = static_cast<uint32_t>(t * senderRate);
    // Pakete erst losschicken, wenn ein ganzer Burst fällig ist.
    while (sentFrames + options.burstPackets * kFramesPerPacket <= due) {
      for (uint32_t b = 0; b < options.burstPackets; ++b) {
        ++packetCount;
        if (options.dropEvery == 0 || packetCount % options.dropEvery != 0) {
          const auto bytes = sender.packet(sentFrames, kFramesPerPacket, signal);
          f.core.onPacket(bytes.data(), bytes.size(), nowMs);
        }
        sentFrames += kFramesPerPacket;
      }
    }
    f.core.render(block.data(), kBlock, nowMs);
    for (uint32_t n = 0; n < kBlock; ++n) output.push_back(block[2 * n]);
    renderedFrames += kBlock;
  }
  return output;
}

double rms(const std::vector<float>& x, size_t from, size_t to) {
  double sum = 0.0;
  for (size_t i = from; i < to; ++i) sum += x[i] * x[i];
  return std::sqrt(sum / static_cast<double>(to - from));
}

auto sineAt(double hz, double amplitude = 0.5) {
  return [hz, amplitude](uint32_t frame) {
    return amplitude * std::sin(2.0 * kPi * hz * frame / kRate);
  };
}

// --------------------------------------------------------------------------------------------- Tests

void testTransparentLevel() {
  std::printf("Pegel bleibt erhalten\n");
  Fixture f;
  FakeSender sender(1);
  const auto output = runStream(f, sender, {}, sineAt(1000.0));
  const double level = rms(output, kRate, output.size());
  const double expected = 0.5 / std::sqrt(2.0);
  CHECK(std::fabs(level - expected) / expected < 0.01, "rms=%f erwartet=%f", level, expected);
}

void testFormat24Bit() {
  std::printf("24-Bit-Pakete\n");
  Fixture f;
  FakeSender sender(1, SampleFormat::S24);
  const auto output = runStream(f, sender, {}, sineAt(1000.0));
  const double level = rms(output, kRate, output.size());
  const double expected = 0.5 / std::sqrt(2.0);
  CHECK(std::fabs(level - expected) / expected < 0.01, "rms=%f erwartet=%f", level, expected);
}

void testResamplerQuality() {
  std::printf("Resampler: Durchlassbereich bei Taktabweichung\n");
  // Bei maximalem Ausgleich muss 15 kHz nahezu unverändert durchkommen.
  for (const double hz : {100.0, 1000.0, 10000.0, 15000.0}) {
    Fixture f;
    FakeSender sender(1);
    RunOptions options;
    options.driftPpm = 300.0;
    options.seconds = 3.0;
    const auto output = runStream(f, sender, options, sineAt(hz));
    const double level = rms(output, kRate, output.size());
    const double expected = 0.5 / std::sqrt(2.0);
    const double db = 20.0 * std::log10(level / expected);
    std::printf("  %6.0f Hz: %+.2f dB\n", hz, db);
    CHECK(std::fabs(db) < 0.5, "%.0f Hz weicht um %.2f dB ab", hz, db);
  }
}

void testDriftTracking() {
  std::printf("Taktausgleich: Puffer bleibt stabil\n");
  for (const double ppm : {-200.0, 200.0}) {
    Fixture f;
    FakeSender sender(1);
    RunOptions options;
    options.driftPpm = ppm;
    options.seconds = 300.0;  // 5 Minuten; ohne Ausgleich würden 200 ppm 60 ms verschieben
    runStream(f, sender, options, sineAt(440.0));
    const StreamStats s = f.core.stats();
    const double fillMs = s.fillFrames * 1000.0 / kRate;
    std::printf("  Sender %+.0f ppm: Regler %+.1f ppm, Puffer %.1f ms, Aussetzer %u, Sprünge %u\n", ppm, s.clockPpm,
                fillMs, s.underruns, s.resyncs);
    CHECK(s.underruns == 0, "Aussetzer: %u", s.underruns);
    CHECK(s.resyncs == 0, "Sprünge: %u", s.resyncs);
    CHECK(std::fabs(s.clockPpm - ppm) < 30.0, "Regler bei %.1f ppm", s.clockPpm);
    CHECK(std::fabs(fillMs - 40.0) < 15.0, "Puffer bei %.1f ms", fillMs);
  }
}

void testBurstyArrival() {
  std::printf("Bursts wie PipeWire-Quantum\n");
  Fixture f;
  FakeSender sender(1);
  RunOptions options;
  options.burstPackets = 10;  // 25 ms auf einmal
  options.seconds = 30.0;
  runStream(f, sender, options, sineAt(440.0));
  const StreamStats s = f.core.stats();
  CHECK(s.underruns == 0, "Aussetzer: %u", s.underruns);
  CHECK(s.concealedFrames == 0, "verdeckt: %u", s.concealedFrames);
}

void testNoPitchShiftAtStart() {
  std::printf("Start ohne Tonhöhenversatz: Regler bleibt bei gleichem Takt ruhig\n");
  Fixture f;
  FakeSender sender(1);
  RunOptions options;
  options.burstPackets = 8;  // ~20 ms je Ankunft
  options.seconds = 6.0;
  runStream(f, sender, options, sineAt(440.0));
  const StreamStats s = f.core.stats();
  std::printf("  nach 6 s: %+.1f ppm\n", s.clockPpm);
  CHECK(std::fabs(s.clockPpm) < 20.0, "Regler bei %.1f ppm", s.clockPpm);
}

void testLowLatencyTarget() {
  std::printf("Ziel 20 ms: läuft stabil bei gleichmäßiger Ankunft\n");
  DspParams params = Fixture::neutral();
  params.latencyMs = 20;
  Fixture f(params);
  FakeSender sender(1);
  RunOptions options;
  options.burstPackets = 2;  // 5 ms je Ankunft, wie der Linux-Sender bei Quantum 256 schlimmstenfalls
  options.seconds = 60.0;
  options.driftPpm = 100.0;
  runStream(f, sender, options, sineAt(440.0));
  const StreamStats s = f.core.stats();
  const double fillMs = s.fillFrames * 1000.0 / kRate;
  std::printf("  Puffer %.1f ms, Aussetzer %u\n", fillMs, s.underruns);
  CHECK(s.underruns == 0, "Aussetzer: %u", s.underruns);
  CHECK(s.concealedFrames == 0, "verdeckt: %u", s.concealedFrames);
  CHECK(fillMs < 25.0, "Puffer bei %.1f ms", fillMs);
}

// Netz-Attrappe für den automatischen Puffer: wie auf dem ESP 48er-Blöcke, Pakete in Schüben.
struct AutoScenario {
  double seconds = 120.0;
  uint32_t chunkFrames = 128;      // so viel kommt je Ankunft (Linux 128, Windows 480, Handy 960)
  double jitterMs = 0.5;           // zufällige Verspätung jeder Ankunft, 0..jitterMs
  double spikeMs = 0.0;            // gelegentliche große Verspätung
  double spikeEverySeconds = 0.0;
  double pauseAtSeconds = 0.0;     // ab hier schweigt der Sender pauseSeconds lang
  double pauseSeconds = 0.0;
  double driftPpm = 100.0;
};

struct AutoResult {
  double finalTargetMs = 0.0;
  double finalFillMs = 0.0;
  uint32_t underruns = 0;
  uint32_t underrunsSecondHalf = 0;
  uint32_t concealed = 0;
  double maxStep = 0.0;   // größter Sprung zwischen zwei Ausgangswerten, zeigt Knackser
  double maxPpm = 0.0;
};

AutoResult runAutoScenario(Fixture& f, const AutoScenario& scenario, const FakeSender& sender) {
  constexpr uint32_t kEspBlock = 48;
  const auto signal = sineAt(440.0);
  std::mt19937 random(1234);
  std::uniform_real_distribution<double> jitter(0.0, scenario.jitterMs);
  std::vector<float> block(kEspBlock * 2);

  AutoResult result;
  uint32_t sentFrames = 0;
  double nextSpike = scenario.spikeEverySeconds;
  double arrival = scenario.chunkFrames / static_cast<double>(kRate);  // Ankunft des nächsten Schubs
  float previous = 0.f;
  const uint64_t total = static_cast<uint64_t>(scenario.seconds * kRate);

  for (uint64_t rendered = 0; rendered < total; rendered += kEspBlock) {
    const double t = static_cast<double>(rendered) / kRate;
    const auto nowMs = static_cast<uint32_t>(t * 1000.0);
    while (arrival <= t) {
      const bool paused = scenario.pauseSeconds > 0.0 && arrival >= scenario.pauseAtSeconds &&
                          arrival < scenario.pauseAtSeconds + scenario.pauseSeconds;
      if (!paused) {
        for (uint32_t sent = 0; sent < scenario.chunkFrames; sent += 120) {
          const uint32_t frames = std::min<uint32_t>(120, scenario.chunkFrames - sent);
          const auto bytes = sender.packet(sentFrames, frames, signal);
          f.core.onPacket(bytes.data(), bytes.size(), nowMs);
          sentFrames += frames;
        }
      }  // In einer Pause läuft der Index wie beim echten Sender nicht weiter.
      // Sollzeit des nächsten Schubs plus Zufall; ein Spike verzögert ihn, danach kommt alles geballt nach.
      double due = (sentFrames + scenario.chunkFrames) / (kRate * (1.0 + scenario.driftPpm * 1e-6));
      if (scenario.pauseSeconds > 0.0 && arrival >= scenario.pauseAtSeconds) due += scenario.pauseSeconds;
      due += jitter(random) * 1e-3;
      if (scenario.spikeEverySeconds > 0.0 && t >= nextSpike) {
        due += scenario.spikeMs * 1e-3;
        nextSpike += scenario.spikeEverySeconds;
      }
      arrival = std::max(arrival + 1e-6, due);
    }

    f.core.render(block.data(), kEspBlock, nowMs);
    // Die erste Sekunde (Einblenden) zählt nicht. Der Vorwert läuft aber mit, sonst wäre der erste Vergleich falsch.
    for (uint32_t n = 0; n < kEspBlock; ++n) {
      if (rendered > static_cast<uint64_t>(kRate)) {
        result.maxStep = std::max(result.maxStep, static_cast<double>(std::fabs(block[2 * n] - previous)));
      }
      previous = block[2 * n];
    }
    const StreamStats s = f.core.stats();
    result.maxPpm = std::max(result.maxPpm, std::fabs(s.clockPpm));
    if (t < scenario.seconds / 2.0) result.underrunsSecondHalf = s.underruns;  // Stand zur Halbzeit
  }

  const StreamStats s = f.core.stats();
  result.underrunsSecondHalf = s.underruns - result.underrunsSecondHalf;
  result.underruns = s.underruns;
  result.concealed = s.concealedFrames;
  result.finalTargetMs = s.targetFrames * 1000.0 / kRate;
  result.finalFillMs = s.fillFrames * 1000.0 / kRate;
  return result;
}

DspParams autoParams() {
  DspParams p = Fixture::neutral();
  p.autoLatency = true;
  return p;
}

void testAutoLatencyGoesDownOnGoodNetwork() {
  std::printf("Automatik: Sinkt bei gutem Netz, ohne Knacken\n");
  Fixture f(autoParams());
  FakeSender sender(1);
  AutoScenario scenario;
  const AutoResult r = runAutoScenario(f, scenario, sender);
  std::printf("  Ziel %.0f ms, Puffer %.1f ms, Aussetzer %u, größter Schritt %.4f, höchstens %.0f ppm\n", r.finalTargetMs,
              r.finalFillMs, r.underruns, r.maxStep, r.maxPpm);
  CHECK(r.finalTargetMs <= 9.0, "Ziel blieb bei %.0f ms", r.finalTargetMs);
  CHECK(r.underruns == 0, "Aussetzer: %u", r.underruns);
  CHECK(r.concealed == 0, "verdeckt: %u", r.concealed);
  // Sinus 440 Hz, Amplitude 0,5: mehr als dieser Schritt wäre ein Sprung im Ton.
  CHECK(r.maxStep < 0.032, "Sprung im Ton: %.4f", r.maxStep);
  CHECK(r.maxPpm < 800.0, "Tonhöhe: %.0f ppm", r.maxPpm);
}

void testAutoLatencyAdaptsToSpikes() {
  std::printf("Automatik: Geht bei wiederkehrenden Funkhängern hoch und bleibt stabil\n");
  Fixture f(autoParams());
  FakeSender sender(1);
  AutoScenario scenario;
  scenario.seconds = 600.0;
  scenario.spikeMs = 14.0;
  scenario.spikeEverySeconds = 7.0;
  const AutoResult r = runAutoScenario(f, scenario, sender);
  std::printf("  Ziel %.0f ms, Aussetzer gesamt %u, in der zweiten Hälfte %u\n", r.finalTargetMs, r.underruns,
              r.underrunsSecondHalf);
  CHECK(r.finalTargetMs >= 14.0, "Ziel zu niedrig: %.0f ms", r.finalTargetMs);
  CHECK(r.finalTargetMs <= 30.0, "Ziel unnötig hoch: %.0f ms", r.finalTargetMs);
  CHECK(r.underrunsSecondHalf == 0, "immer noch Aussetzer: %u", r.underrunsSecondHalf);
}

void testAutoLatencyFindsBurstySenders() {
  std::printf("Automatik: Findet die Grenze für Sender mit großen Schüben\n");
  for (const uint32_t chunk : {480u, 960u}) {
    Fixture f(autoParams());
    FakeSender sender(1);
    AutoScenario scenario;
    scenario.chunkFrames = chunk;
    const AutoResult r = runAutoScenario(f, scenario, sender);
    const double chunkMs = chunk * 1000.0 / kRate;
    std::printf("  Schub %.0f ms: Ziel %.0f ms, Aussetzer %u\n", chunkMs, r.finalTargetMs, r.underruns);
    CHECK(r.finalTargetMs >= chunkMs, "Ziel %.0f ms unter der Schubgröße", r.finalTargetMs);
    CHECK(r.finalTargetMs <= chunkMs + 10.0, "Ziel %.0f ms unnötig hoch", r.finalTargetMs);
    CHECK(r.underrunsSecondHalf == 0, "Aussetzer in Hälfte zwei: %u", r.underrunsSecondHalf);
  }
}

void testAutoLatencyIgnoresSenderPause() {
  std::printf("Automatik: Musikpause ist kein Aussetzer\n");
  Fixture f(autoParams());
  FakeSender sender(1);
  AutoScenario scenario;
  scenario.seconds = 90.0;
  scenario.pauseAtSeconds = 70.0;
  scenario.pauseSeconds = 1.0;  // kurz genug, dass der Sender aktiv bleibt
  const AutoResult r = runAutoScenario(f, scenario, sender);
  std::printf("  Ziel %.0f ms, Aussetzer %u\n", r.finalTargetMs, r.underruns);
  CHECK(r.underruns == 0, "Pause als Aussetzer gezählt: %u", r.underruns);
  CHECK(r.finalTargetMs <= 9.0, "Pause hat das Ziel erhöht: %.0f ms", r.finalTargetMs);
}

void testAutoLatencyStartsOverForNewSender() {
  std::printf("Automatik: Neuer Sender beginnt wieder sicher\n");
  Fixture f(autoParams());
  AutoScenario scenario;
  scenario.seconds = 90.0;
  const AutoResult first = runAutoScenario(f, scenario, FakeSender(1));
  CHECK(first.finalTargetMs <= 9.0, "Vorlauf blieb bei %.0f ms", first.finalTargetMs);

  // Der erste Sender meldet sich ab, damit der zweite sofort übernehmen darf.
  PacketHeader header{kMagicAudio, kProtocolVersion, 1, 0, 2, kRate, 1, 0};
  f.core.onPacket(reinterpret_cast<const uint8_t*>(&header), sizeof(header), 90000);
  std::vector<float> block(96);
  f.core.render(block.data(), 48, 90001);

  const auto bytes = FakeSender(2).packet(0, 120, sineAt(440.0));
  f.core.onPacket(bytes.data(), bytes.size(), 90002);
  f.core.render(block.data(), 48, 90003);
  const double targetMs = f.core.stats().targetFrames * 1000.0 / kRate;
  std::printf("  Ziel danach %.0f ms\n", targetMs);
  CHECK(std::fabs(targetMs - 20.0) < 0.5, "Ziel %.0f ms statt 20 ms", targetMs);
}

void testManualLatencyStaysFixed() {
  std::printf("Fester Puffer bleibt fest\n");
  DspParams params = autoParams();
  params.autoLatency = false;
  params.latencyMs = 25;
  Fixture f(params);
  FakeSender sender(1);
  AutoScenario scenario;
  scenario.seconds = 30.0;
  const AutoResult r = runAutoScenario(f, scenario, sender);
  CHECK(std::fabs(r.finalTargetMs - 25.0) < 0.5, "Ziel %.0f ms", r.finalTargetMs);
}

void testLatencyChangeWhilePlaying() {
  std::printf("Latenz im Betrieb ändern\n");
  DspParams params = Fixture::neutral();
  Fixture f(params);
  FakeSender sender(1);
  const auto signal = sineAt(440.0);
  std::vector<float> block(kBlock * 2);
  uint32_t sent = 0;
  for (uint64_t rendered = 0; rendered < 4 * kRate; rendered += kBlock) {
    const auto nowMs = static_cast<uint32_t>(rendered * 1000 / kRate);
    if (rendered >= 2 * kRate && params.latencyMs == 40) {
      params.latencyMs = 150;
      f.core.setParams(params);
    }
    while (sent + kFramesPerPacket <= rendered) {
      const auto bytes = sender.packet(sent, kFramesPerPacket, signal);
      f.core.onPacket(bytes.data(), bytes.size(), nowMs);
      sent += kFramesPerPacket;
    }
    f.core.render(block.data(), kBlock, nowMs);
  }
  const StreamStats s = f.core.stats();
  const double fillMs = s.fillFrames * 1000.0 / kRate;
  std::printf("  Puffer nach Umstellung: %.1f ms\n", fillMs);
  CHECK(s.state == StreamState::Playing, "Zustand %d", static_cast<int>(s.state));
  CHECK(std::fabs(fillMs - 150.0) < 10.0, "Puffer bei %.1f ms", fillMs);
}

void testPacketLossConcealment() {
  std::printf("Paketverlust wird verdeckt, ohne Sprung im Signal\n");
  Fixture f;
  FakeSender sender(1);
  RunOptions options;
  options.dropEvery = 100;
  options.seconds = 5.0;
  const auto output = runStream(f, sender, options, sineAt(200.0));
  const StreamStats s = f.core.stats();
  std::printf("  verdeckte Frames: %u, Aussetzer: %u\n", s.concealedFrames, s.underruns);
  CHECK(s.concealedFrames > 0, "Verlust wurde nicht bemerkt");
  CHECK(s.underruns == 0, "Einzelverlust darf kein Rebuffering auslösen");
  // Größter Sprung von Sample zu Sample. Ein 200-Hz-Sinus mit 0,5 Amplitude macht höchstens 0,013;
  // Ein harter Abriss auf Null wäre bis zu 0,5.
  float largestStep = 0.f;
  for (size_t i = kRate; i + 1 < output.size(); ++i) {
    largestStep = std::max(largestStep, std::fabs(output[i + 1] - output[i]));
  }
  std::printf("  größter Sprung: %.3f\n", largestStep);
  CHECK(largestStep < 0.1f, "Sprung %.3f klingt wie ein Knacken", largestStep);
}

void testReordering() {
  std::printf("Vertauschte und doppelte Pakete\n");
  Fixture f;
  FakeSender sender(1);
  std::vector<float> block(kBlock * 2);
  const auto signal = sineAt(440.0);
  uint32_t sent = 0;
  uint32_t nowMs = 0;
  // Immer zwei Pakete vertauscht, außerdem jedes doppelt.
  for (uint64_t rendered = 0; rendered < 2 * kRate; rendered += kBlock) {
    nowMs = static_cast<uint32_t>(rendered * 1000 / kRate);
    while (sent + 2 * kFramesPerPacket <= rendered) {
      const auto second = sender.packet(sent + kFramesPerPacket, kFramesPerPacket, signal);
      const auto first = sender.packet(sent, kFramesPerPacket, signal);
      f.core.onPacket(second.data(), second.size(), nowMs);
      f.core.onPacket(first.data(), first.size(), nowMs);
      f.core.onPacket(first.data(), first.size(), nowMs);
      sent += 2 * kFramesPerPacket;
    }
    f.core.render(block.data(), kBlock, nowMs);
  }
  const StreamStats s = f.core.stats();
  CHECK(s.concealedFrames == 0, "verdeckt: %u", s.concealedFrames);
  CHECK(s.underruns == 0, "Aussetzer: %u", s.underruns);
}

void testSenderArbitration() {
  std::printf("Zwei Sender: Der erste behält das Gerät\n");
  Fixture f;
  FakeSender first(11);
  FakeSender second(22);
  const auto signal = sineAt(440.0);
  std::vector<float> block(kBlock * 2);

  auto a = first.packet(0, kFramesPerPacket, signal);
  f.core.onPacket(a.data(), a.size(), 0);
  f.core.render(block.data(), kBlock, 0);  // Audio-Task quittiert den Sitzungswechsel
  CHECK(f.core.stats().senderId == 11, "aktiv: %u", f.core.stats().senderId);

  auto b = second.packet(0, kFramesPerPacket, signal);
  const auto rejected = f.core.onPacket(b.data(), b.size(), 100);
  CHECK(rejected == AudioCore::PacketResult::Ignored, "zweiter Sender wurde angenommen");
  CHECK(f.core.stats().rejectedPackets == 1, "abgewiesen: %u", f.core.stats().rejectedPackets);

  // Nach dem Timeout darf der zweite übernehmen.
  f.core.onPacket(b.data(), b.size(), 700);
  f.core.render(block.data(), kBlock, 700);
  CHECK(f.core.stats().senderId == 22, "aktiv: %u", f.core.stats().senderId);

  // Stop gibt sofort frei.
  PacketHeader stop{kMagicAudio, kProtocolVersion, 1, 0, 2, kRate, 22, 240};
  const auto result = f.core.onPacket(reinterpret_cast<const uint8_t*>(&stop), sizeof(stop), 710);
  CHECK(result == AudioCore::PacketResult::Stopped, "Stop nicht erkannt");
  auto c = first.packet(0, kFramesPerPacket, signal);
  f.core.onPacket(c.data(), c.size(), 711);
  f.core.render(block.data(), kBlock, 711);
  CHECK(f.core.stats().senderId == 11, "aktiv: %u", f.core.stats().senderId);
}

void testMalformedPackets() {
  std::printf("Kaputte Pakete werden sicher verworfen\n");
  Fixture f;
  std::vector<uint8_t> junk(100, 0xAB);
  f.core.onPacket(junk.data(), junk.size(), 0);
  f.core.onPacket(junk.data(), 3, 0);

  // Falsche Abtastrate, ungerade Nutzdatenlänge, ungültiges Format
  PacketHeader header{kMagicAudio, kProtocolVersion, 0, 0, 2, 12345, 1, 0};
  std::vector<uint8_t> packet(sizeof(header) + 8);
  std::memcpy(packet.data(), &header, sizeof(header));
  f.core.onPacket(packet.data(), packet.size(), 0);
  header.sampleRate = kRate;
  std::memcpy(packet.data(), &header, sizeof(header));
  f.core.onPacket(packet.data(), sizeof(header) + 3, 0);
  header.format = 9;
  std::memcpy(packet.data(), &header, sizeof(header));
  f.core.onPacket(packet.data(), packet.size(), 0);
  header.format = 0;
  header.channels = 7;
  std::memcpy(packet.data(), &header, sizeof(header));
  f.core.onPacket(packet.data(), packet.size(), 0);

  CHECK(f.core.stats().malformedPackets == 6, "gezählt: %u", f.core.stats().malformedPackets);
  CHECK(f.core.stats().senderId == 0, "kaputtes Paket hat das Gerät belegt");
}

void testFrameIndexWraparound() {
  std::printf("Überlauf von frameIndex\n");
  Fixture f;
  FakeSender sender(1);
  const auto signal = sineAt(440.0);
  std::vector<float> block(kBlock * 2);
  uint32_t index = 0xFFFFFFFFu - 48000u;  // läuft nach 1 s über
  uint32_t sentTotal = 0;
  for (uint64_t rendered = 0; rendered < 3 * kRate; rendered += kBlock) {
    const uint32_t nowMs = static_cast<uint32_t>(rendered * 1000 / kRate);
    while (sentTotal + kFramesPerPacket <= rendered) {
      const auto bytes = sender.packet(index, kFramesPerPacket, signal);
      f.core.onPacket(bytes.data(), bytes.size(), nowMs);
      index += kFramesPerPacket;
      sentTotal += kFramesPerPacket;
    }
    f.core.render(block.data(), kBlock, nowMs);
  }
  const StreamStats s = f.core.stats();
  CHECK(s.state == StreamState::Playing, "Zustand %d", static_cast<int>(s.state));
  CHECK(s.underruns == 0 && s.resyncs == 0, "Aussetzer %u, Sprünge %u", s.underruns, s.resyncs);
}

void testEqualizerResponse() {
  std::printf("EQ trifft die eingestellten Pegel\n");
  // +6 dB bei 1 kHz: Mittenfrequenz muss etwa 6 dB gewinnen, 100 Hz nahezu unverändert bleiben.
  DspParams params = Fixture::neutral();
  params.eqGainsDb[5] = 6.f;
  params.limiter = false;

  auto measure = [&](double hz) {
    Fixture f(params);
    FakeSender sender(1);
    const auto output = runStream(f, sender, {}, sineAt(hz, 0.25));
    return 20.0 * std::log10(rms(output, kRate, output.size()) / (0.25 / std::sqrt(2.0)));
  };
  const double at1k = measure(1000.0);
  const double at100 = measure(100.0);
  std::printf("  1 kHz: %+.2f dB, 100 Hz: %+.2f dB\n", at1k, at100);
  CHECK(std::fabs(at1k - 6.0) < 0.3, "1 kHz bei %.2f dB", at1k);
  CHECK(std::fabs(at100) < 0.3, "100 Hz bei %.2f dB", at100);
}

void testLimiter() {
  std::printf("Limiter verhindert Übersteuerung\n");
  DspParams params = Fixture::neutral();
  params.limiter = true;
  params.preampDb = 12.f;  // Sinus mit 0,9 wird rechnerisch 3,6
  Fixture f(params);
  FakeSender sender(1);
  const auto output = runStream(f, sender, {}, sineAt(440.0, 0.9));
  float peak = 0.f;
  for (const float value : output) peak = std::max(peak, std::fabs(value));
  CHECK(peak <= 0.971f, "Spitze %.3f", peak);
  CHECK(peak > 0.9f, "Spitze %.3f: Limiter drückt zu stark", peak);
}

void testVolumeAndMute() {
  std::printf("Lautstärke, Stumm, Balance, Mono\n");
  DspParams params = Fixture::neutral();
  params.volume = 0.5f;
  {
    Fixture f(params);
    FakeSender sender(1);
    const auto output = runStream(f, sender, {}, sineAt(1000.0));
    const double ratio = rms(output, kRate, output.size()) / (0.5 / std::sqrt(2.0));
    CHECK(std::fabs(ratio - 0.125) < 0.005, "Faktor %.4f statt 0,125", ratio);
  }
  params.volume = 1.f;
  params.muted = true;
  {
    Fixture f(params);
    FakeSender sender(1);
    const auto output = runStream(f, sender, {}, sineAt(1000.0));
    CHECK(rms(output, kRate, output.size()) < 1e-6, "Stumm ist nicht stumm");
  }
  params.muted = false;
  params.balance = 1.f;  // ganz rechts: linker Kanal aus
  {
    Fixture f(params);
    FakeSender sender(1);
    const auto output = runStream(f, sender, {}, sineAt(1000.0));
    CHECK(rms(output, kRate, output.size()) < 1e-6, "Balance rechts: links nicht aus");
  }
}

void testTestTone() {
  std::printf("Testton erst links, dann rechts\n");
  Fixture f;
  f.core.startTestTone();
  std::vector<float> block(kBlock * 2);
  double energyLeftFirst = 0.0, energyRightFirst = 0.0, energyLeftSecond = 0.0, energyRightSecond = 0.0;
  for (uint32_t rendered = 0; rendered < 2 * kRate + kRate / 5; rendered += kBlock) {
    f.core.render(block.data(), kBlock, rendered / 48);
    for (uint32_t n = 0; n < kBlock; ++n) {
      const bool first = rendered < kRate;
      (first ? energyLeftFirst : energyLeftSecond) += block[2 * n] * block[2 * n];
      (first ? energyRightFirst : energyRightSecond) += block[2 * n + 1] * block[2 * n + 1];
    }
  }
  CHECK(energyLeftFirst > 100.0 * (energyRightFirst + 1e-9), "Links zuerst: L=%f R=%f", energyLeftFirst, energyRightFirst);
  CHECK(energyRightSecond > 100.0 * (energyLeftSecond + 1e-9), "Rechts danach: L=%f R=%f", energyLeftSecond, energyRightSecond);
}

void testPacketClockAheadOfRenderClock() {
  std::printf("Paketzeit minimal neuer als die Zeit des Audio-Tasks\n");
  Fixture f;
  FakeSender sender(1);
  const auto bytes = sender.packet(0, kFramesPerPacket, sineAt(440.0));
  std::vector<float> block(kBlock * 2);
  f.core.onPacket(bytes.data(), bytes.size(), 5000);
  f.core.render(block.data(), kBlock, 5000);
  f.core.onPacket(bytes.data(), bytes.size(), 5001);
  f.core.render(block.data(), kBlock, 5000);  // Audio-Task hat die Uhr vor dem Paket gelesen
  CHECK(f.core.stats().senderId == 1, "Stream fälschlich beendet");
  CHECK(f.core.stats().state == StreamState::Buffering, "Zustand %d", static_cast<int>(f.core.stats().state));
}

void testSilentSenderReleasesDevice() {
  std::printf("Schweigender Sender gibt das Gerät wieder frei\n");
  Fixture f;
  FakeSender sender(1);
  runStream(f, sender, {}, sineAt(440.0));
  CHECK(f.core.stats().state == StreamState::Playing, "spielt nicht");
  std::vector<float> block(kBlock * 2);
  // Runde 5 s ohne Pakete. Der Stream begann bei 0 ms, 2 s Stream sind schon gelaufen.
  for (uint32_t ms = 2000; ms < 7000; ms += 3) f.core.render(block.data(), kBlock, ms);
  const StreamStats s = f.core.stats();
  CHECK(s.state == StreamState::Idle, "Zustand %d", static_cast<int>(s.state));
  CHECK(s.senderId == 0, "Sender %u noch aktiv", s.senderId);
  // Schweigt der Sender lange, pausiert er nur. Das darf den Aussetzer-Zähler nicht hochtreiben.
  CHECK(s.underruns == 0, "Pause als Aussetzer gezählt: %u", s.underruns);
}

}  // namespace


// --- Virtueller Raumklang ---

// Pegel (RMS) eines Kanals aus verschachtelten Stereo-Frames.
double channelRms(const std::vector<float>& samples, int channel, size_t fromFrame = 0) {
  double energy = 0.0;
  size_t count = 0;
  for (size_t n = fromFrame; n < samples.size() / 2; ++n, ++count) energy += samples[2 * n + channel] * samples[2 * n + channel];
  return count ? std::sqrt(energy / static_cast<double>(count)) : 0.0;
}

// Ausgeschaltet muss der Raumklang das Signal unverändert lassen: Bit für Bit.
void testSurroundOffIsTransparent() {
  std::printf("Raumklang aus: Signal bleibt unverändert\n");
  VirtualSurround surround;
  surround.configure(kRate, 0.3f);
  std::vector<float> block(2 * kBlock);
  for (uint32_t n = 0; n < kBlock; ++n) {
    block[2 * n] = static_cast<float>(std::sin(n * 0.1));
    block[2 * n + 1] = static_cast<float>(std::cos(n * 0.07));
  }
  const std::vector<float> original = block;
  surround.process(block.data(), kBlock, false);
  CHECK(block == original, "Ausgeschalteter Raumklang hat das Signal verändert");
  CHECK(!surround.active(), "Raumklang meldet sich aktiv, obwohl er aus ist");
}

// Ein Signal nur links soll links lauter ankommen als rechts, rechts aber nicht stumm (wie echte Lautsprecher).
// Und ein mittiges Signal muss an beiden Ohren gleich ankommen.
void testSurroundPlacement() {
  std::printf("Raumklang: Richtung links/rechts und Mitte\n");
  const uint32_t frames = kRate;  // 1 s
  std::mt19937 random(7);
  std::uniform_real_distribution<float> noise(-0.3f, 0.3f);

  VirtualSurround surround;
  surround.configure(kRate, 0.f);  // ohne Hall, damit nur die Richtung zählt
  std::vector<float> leftOnly(2 * frames);
  for (uint32_t n = 0; n < frames; ++n) leftOnly[2 * n] = noise(random);
  for (uint32_t i = 0; i < frames; i += kBlock) surround.process(leftOnly.data() + 2 * i, std::min(kBlock, frames - i), true);
  const double left = channelRms(leftOnly, 0, kRate / 10);
  const double right = channelRms(leftOnly, 1, kRate / 10);
  CHECK(left > right * 1.5, "links %.3f soll deutlich lauter sein als rechts %.3f", left, right);
  CHECK(right > left * 0.05, "rechts %.4f soll nicht stumm sein (Übersprechen wie bei Boxen)", right);

  VirtualSurround centered;
  centered.configure(kRate, 0.f);
  std::vector<float> mono(2 * frames);
  for (uint32_t n = 0; n < frames; ++n) mono[2 * n] = mono[2 * n + 1] = noise(random);
  for (uint32_t i = 0; i < frames; i += kBlock) centered.process(mono.data() + 2 * i, std::min(kBlock, frames - i), true);
  double maxDiff = 0.0;
  for (uint32_t n = kRate / 10; n < frames; ++n) maxDiff = std::max(maxDiff, static_cast<double>(std::fabs(mono[2 * n] - mono[2 * n + 1])));
  CHECK(maxDiff < 1e-5, "Mitte soll an beiden Ohren gleich sein, Abweichung %.6f", maxDiff);

  // Pegel etwa wie ohne Raumklang (±6 dB), damit das Einschalten nicht erschreckt.
  const double inRms = 0.3 / std::sqrt(3.0);
  const double outRms = channelRms(mono, 0, kRate / 10);
  CHECK(outRms > inRms * 0.5 && outRms < inRms * 2.0, "Pegel Mitte %.3f statt etwa %.3f", outRms, inRms);

  // Klangbalance: Bass (< 500 Hz) und Höhen (> 4 kHz) gegenüber dem Eingang höchstens ±4 dB verschoben.
  const auto bandLevels = [](const std::vector<float>& samples, int stride, int channel) {
    const float lowCoeff = 1.f - std::exp(-2.f * static_cast<float>(kPi) * 500.f / kRate);
    const float highCoeff = 1.f - std::exp(-2.f * static_cast<float>(kPi) * 4000.f / kRate);
    float low = 0.f, highLp = 0.f;
    double lowEnergy = 0.0, highEnergy = 0.0;
    const size_t frames = samples.size() / stride;
    for (size_t n = 0; n < frames; ++n) {
      const float x = samples[stride * n + channel];
      low += lowCoeff * (x - low);
      highLp += highCoeff * (x - highLp);
      if (n < kRate / 10) continue;
      lowEnergy += low * low;
      highEnergy += (x - highLp) * (x - highLp);
    }
    return std::pair<double, double>(lowEnergy, highEnergy);
  };
  std::vector<float> input(2 * frames);
  std::mt19937 again(11);
  for (uint32_t n = 0; n < frames; ++n) input[2 * n] = input[2 * n + 1] = noise(again);
  std::vector<float> processed = input;
  VirtualSurround tilt;
  tilt.configure(kRate, 0.f);
  for (uint32_t i = 0; i < frames; i += kBlock) tilt.process(processed.data() + 2 * i, std::min(kBlock, frames - i), true);
  const auto [inLow, inHigh] = bandLevels(input, 2, 0);
  const auto [outLow, outHigh] = bandLevels(processed, 2, 0);
  const double tiltDb = 10.0 * std::log10((outHigh / outLow) / (inHigh / inLow));
  std::printf("  Höhen gegenüber Bass: %+.1f dB\n", tiltDb);
  CHECK(std::fabs(tiltDb) < 4.0, "Klang um %.1f dB verbogen", tiltDb);
}

// Vollaussteuerung mit Hall: nichts darf explodieren, kein NaN, und nach dem Signal klingt der Hall aus.
void testSurroundStableAndDecays() {
  std::printf("Raumklang: stabil bei Vollaussteuerung, Hall klingt aus\n");
  VirtualSurround surround;
  surround.configure(kRate, 1.f);
  std::mt19937 random(3);
  std::uniform_real_distribution<float> noise(-1.f, 1.f);
  std::vector<float> block(2 * kBlock);
  float peak = 0.f;
  bool finite = true;
  for (uint32_t i = 0; i < kRate * 2; i += kBlock) {
    for (auto& sample : block) sample = noise(random);
    surround.process(block.data(), kBlock, true);
    for (float sample : block) {
      finite = finite && std::isfinite(sample);
      peak = std::max(peak, std::fabs(sample));
    }
  }
  CHECK(finite, "NaN oder unendlich im Ausgang");
  CHECK(peak < 4.f, "Spitze %.2f, der Hall schaukelt sich auf", peak);

  // 1 s Stille: Der Hall (RT60 0,35 s) muss danach praktisch weg sein.
  float tail = 0.f;
  for (uint32_t i = 0; i < kRate; i += kBlock) {
    std::fill(block.begin(), block.end(), 0.f);
    surround.process(block.data(), kBlock, true);
    if (i >= kRate * 3 / 4) for (float sample : block) tail = std::max(tail, std::fabs(sample));
  }
  CHECK(tail < 0.01f, "Hall nach 1 s noch bei %.4f", tail);
}

// Umschalten blendet über: kein Sprung größer als das Signal selbst hergibt.
void testSurroundToggleIsSmooth() {
  std::printf("Raumklang: Umschalten ohne Knacken\n");
  VirtualSurround surround;
  surround.configure(kRate, 0.3f);
  const double step = 2.0 * kPi * 200.0 / kRate;  // 200 Hz, ändert sich je Frame höchstens um 0,013
  float previous = 0.f;
  float maxJump = 0.f;
  uint32_t frame = 0;
  std::vector<float> block(2 * kBlock);
  for (int b = 0; b < 200; ++b) {
    for (uint32_t n = 0; n < kBlock; ++n, ++frame) block[2 * n] = block[2 * n + 1] = 0.5f * static_cast<float>(std::sin(frame * step));
    surround.process(block.data(), kBlock, (b / 50) % 2 == 1);  // alle 50 Blöcke umschalten
    for (uint32_t n = 0; n < kBlock; ++n) {
      maxJump = std::max(maxJump, std::fabs(block[2 * n] - previous));
      previous = block[2 * n];
    }
  }
  CHECK(maxJump < 0.05f, "Sprung %.3f beim Umschalten (Knacken)", maxJump);
}

// Rechenzeit grob messen: Auf dem Host ist das nur ein Anhaltspunkt, die echte Last zeigt der ESP selbst an.
void testSurroundCost() {
  std::printf("Raumklang: Rechenzeit\n");
  VirtualSurround surround;
  surround.configure(kRate, 0.3f);
  std::vector<float> block(2 * 48, 0.1f);
  const auto start = std::chrono::steady_clock::now();
  const int blocks = 20000;  // 20 s Audio
  for (int b = 0; b < blocks; ++b) surround.process(block.data(), 48, true);
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::printf("  %.2f %% eines Host-Kerns (ohne Optimierung, mit Prüfern)\n", seconds / (blocks * 48.0 / kRate) * 100.0);
}


// Weggehen und zurückkommen: weit weg schwaches Signal mit Funkstaus von 200 ms, bei denen danach alle gestauten
// Pakete auf einmal ankommen (so sah es am echten Router aus). Danach wieder direkt am Router.
// 32 Bit kommen unverändert an (bis auf die Wandlung in Float), und ein Wechsel der Bittiefe mitten im
// Stream (so schalten die Sender bei schwachem Funk herunter) stört den Ton nicht.
void testFormat32BitAndSwitching() {
  std::printf("32 Bit und Wechsel 32 → 16 → 24 Bit im laufenden Stream\n");
  Fixture f(Fixture::neutral());
  const auto signal = sineAt(1000.0);
  std::vector<float> block(kBlock * 2);
  uint32_t sent = 0;
  double energy = 0;
  uint64_t frames = 0;
  for (int i = 0; i < 1200; ++i) {
    const SampleFormat format = i < 400 ? SampleFormat::S32 : (i < 800 ? SampleFormat::S16 : SampleFormat::S24);
    FakeSender sender(1, format);
    const auto bytes = sender.packet(sent, 128, signal);
    f.core.onPacket(bytes.data(), bytes.size(), i * 128 * 1000 / kRate);
    sent += 128;
    f.core.render(block.data(), kBlock, i * 128 * 1000 / kRate);
    if (i > 100) for (uint32_t n = 0; n < kBlock; ++n, ++frames) energy += block[2 * n] * block[2 * n];
  }
  const StreamStats s = f.core.stats();
  const double rms = std::sqrt(energy / frames);
  CHECK(s.underruns == 0 && s.concealedFrames == 0, "Wechsel hat gestört: %u Aussetzer, %u verdeckt", s.underruns, s.concealedFrames);
  CHECK(s.malformedPackets == 0, "32-Bit-Pakete verworfen: %u", s.malformedPackets);
  CHECK(std::fabs(rms - 0.5 / std::sqrt(2.0)) < 0.01, "Pegel %.4f", rms);
  CHECK(s.format == static_cast<uint8_t>(SampleFormat::S24), "Format zuletzt %u", s.format);
}

void testWalkAwayAndBack() {
  std::printf("Funk: Weggehen (schwach, 200-ms-Staus) und zurück an den Router\n");
  Fixture f(autoParams());
  FakeSender sender(1);
  const auto signal = sineAt(440.0);
  constexpr uint32_t kEspBlock = 48;
  std::vector<float> block(kEspBlock * 2);
  uint32_t sentFrames = 0;
  double nextPacket = 0.0;
  double stallUntil = -1.0;
  double nextStall = 5.0;
  uint32_t underrunsAtWeakStart = 0, underrunsWeakLate = 0, underrunsAtReturn = 0;
  uint8_t packWeak = 0, packGood = 0;
  double targetWeak = 0, targetBack = 0, fillBack = 0, worstExcessBack = 0;

  const double weakFrom = 20.0, weakUntil = 140.0, end = 260.0;
  for (uint64_t rendered = 0; rendered < static_cast<uint64_t>(end * kRate); rendered += kEspBlock) {
    const double t = static_cast<double>(rendered) / kRate;
    const auto nowMs = static_cast<uint32_t>(t * 1000.0);
    const bool weak = t >= weakFrom && t < weakUntil;
    // Signalstärke wie vom ESP gemeldet, einmal je Sekunde.
    if (rendered % kRate < kEspBlock) f.core.setLinkRssi(weak ? -74 : -50);

    if (weak && t >= nextStall) {
      stallUntil = t + 0.2;
      nextStall = t + 9.0;
    }
    // Pakete gehen pünktlich los; während eines Staus hängen sie im Router und kommen danach alle zugleich an.
    while (nextPacket <= t && t >= stallUntil) {
      const auto bytes = sender.packet(sentFrames, 120, signal);
      f.core.onPacket(bytes.data(), bytes.size(), nowMs);
      sentFrames += 120;
      nextPacket += 120.0 / kRate;
    }
    f.core.render(block.data(), kEspBlock, nowMs);

    const StreamStats s = f.core.stats();
    if (t < weakFrom) underrunsAtWeakStart = s.underruns;
    if (t < weakFrom + 30.0) underrunsWeakLate = s.underruns;  // ab 30 s im Schwachen sollte es gelernt sein
    if (t < weakUntil) underrunsAtReturn = s.underruns;
    if (t > weakFrom + 30.0 && t < weakUntil) { packWeak = s.packMultiplier; targetWeak = s.targetFrames * 1000.0 / kRate; }
    if (t > end - 1.0) { packGood = s.packMultiplier; targetBack = s.targetFrames * 1000.0 / kRate; fillBack = s.fillFrames * 1000.0 / kRate; }
    // Zurück am Router: Puffer darf nach 60 s nicht mehr weit über dem Ziel hängen (der alte 230-ms-Fehler).
    if (t > weakUntil + 60.0) worstExcessBack = std::max(worstExcessBack, (s.fillFrames - static_cast<double>(s.targetFrames)) * 1000.0 / kRate);
  }
  const StreamStats s = f.core.stats();
  const uint32_t weakLate = underrunsAtReturn - underrunsWeakLate;
  std::printf("  schwach: Ziel %.0f ms, Paketfaktor %u, Aussetzer gesamt %u (davon nach dem Lernen %u)\n", targetWeak,
              packWeak, underrunsAtReturn - underrunsAtWeakStart, weakLate);
  std::printf("  zurück:  Ziel %.0f ms, Puffer %.0f ms, Paketfaktor %u, Aussetzer %u, größter Überstand %.0f ms\n",
              targetBack, fillBack, packGood, s.underruns - underrunsAtReturn, worstExcessBack);
  CHECK(underrunsAtWeakStart == 0, "Aussetzer schon am Router: %u", underrunsAtWeakStart);
  CHECK(underrunsAtReturn - underrunsAtWeakStart <= 2, "zu viele Aussetzer beim Weggehen: %u", underrunsAtReturn - underrunsAtWeakStart);
  CHECK(weakLate == 0, "nach dem Lernen weiter Aussetzer: %u", weakLate);
  CHECK(targetWeak >= 200.0, "Ziel %.0f ms deckt die 200-ms-Staus nicht", targetWeak);
  CHECK(packWeak == 2, "bei schwachem Funk Paketfaktor %u statt 2", packWeak);
  CHECK(targetBack <= 15.0, "zurück am Router noch %.0f ms Ziel", targetBack);
  CHECK(packGood == 1, "am Router Paketfaktor %u statt 1", packGood);
  CHECK(s.underruns - underrunsAtReturn == 0, "Aussetzer nach der Rückkehr: %u", s.underruns - underrunsAtReturn);
  CHECK(worstExcessBack < 25.0, "Puffer hing %.0f ms über dem Ziel", worstExcessBack);
}


// Nachfordern: Eine Lücke wird erkannt und genau einmal gemeldet, nach 30 ms erneut, wenn sie noch offen ist.
// Kommt das Paket nach, ist der Ton vollständig (keine Verdeckung).
void testNackRecoversLoss() {
  std::printf("Nachfordern: Lücke erkennen, nachliefern, kein hörbarer Verlust\n");
  DspParams params = Fixture::neutral();
  params.latencyMs = 60;  // genug Zeit für eine Nachlieferung
  Fixture f(params);
  FakeSender sender(1);
  const auto signal = sineAt(440.0);
  std::vector<float> block(kBlock * 2);
  uint32_t ms = 0, sent = 0, retried = 0;
  uint32_t senderId = 0;
  NackRange ranges[kMaxNackRanges];
  std::vector<std::pair<uint32_t, uint32_t>> requested;
  for (int i = 0; i < 800; ++i, sent += 120) {
    const bool lost = i % 50 == 25;  // jedes 50. Paket geht verloren
    if (!lost) {
      const auto bytes = sender.packet(sent, 120, signal);
      f.core.onPacket(bytes.data(), bytes.size(), ms);
    }
    const size_t count = f.core.collectNacks(ranges, kMaxNackRanges, ms, senderId);
    for (size_t k = 0; k < count; ++k) {
      requested.emplace_back(ranges[k].start, ranges[k].frames);
      // Sender liefert nach (eine Runde später, wie über das Netz)
      const auto again = sender.packet(ranges[k].start, ranges[k].frames, signal);
      f.core.onPacket(again.data(), again.size(), ms + 3);
    }
    ms = static_cast<uint32_t>((sent + 120) * 1000ull / kRate);
    f.core.render(block.data(), kBlock, ms);
  }
  // Gegenprobe: eine Lücke ohne Nachlieferung wird nach 30 ms noch einmal angefragt, höchstens 3-mal.
  for (int i = 0; i < 3; ++i, sent += 120) {
    if (i == 1) continue;
    const auto bytes = sender.packet(sent, 120, signal);
    f.core.onPacket(bytes.data(), bytes.size(), ms);
  }
  for (uint32_t t = 0; t < 200; t += 5) {
    const size_t count = f.core.collectNacks(ranges, kMaxNackRanges, ms + t, senderId);
    retried += static_cast<uint32_t>(count);
  }
  const StreamStats s = f.core.stats();
  std::printf("  %zu Lücken gemeldet, verdeckt %u Frames, Wiederholungen ohne Antwort %u\n", requested.size(), s.concealedFrames, retried);
  CHECK(requested.size() == 16, "statt 16 Lücken %zu gemeldet", requested.size());
  bool exact = true;
  for (const auto& r : requested) {
    if (!(r.second == 120 && r.first % 6000 == 3000)) std::printf("  unerwartet: ab %u, %u Frames\n", r.first, r.second);
    exact = exact && r.second == 120 && r.first % 6000 == 3000;
  }
  CHECK(exact, "Lückengrenzen falsch");
  CHECK(senderId == 1, "Senderkennung %u", senderId);
  CHECK(s.concealedFrames == 0, "trotz Nachlieferung %u Frames verdeckt", s.concealedFrames);
  CHECK(retried >= 2 && retried <= 3, "offene Lücke %u-mal angefragt statt 2–3", retried);
}


// --------------------------------------------------------------------------------- Mehrere Sender

// Kern mit mehreren Spuren (wie auf dem ESP mit PSRAM).
struct MultiFixture {
  std::vector<std::vector<StereoFrame>> rings;
  std::vector<StereoFrame*> pointers;
  AudioCore core;

  explicit MultiFixture(DspParams params, int lanes = 3) {
    for (int i = 0; i < lanes; ++i) rings.emplace_back(1 << 15);
    for (auto& ring : rings) pointers.push_back(ring.data());
    core.init(pointers.data(), 1 << 15, lanes);
    core.setParams(params);
  }
};

// Ein Sender im Zeitplan: schickt zwischen startS und endS ein Sinussignal (endS < 0 = bis zum Schluss).
struct Scheduled {
  uint32_t id;
  uint64_t deviceId;
  double hz;
  double startS;
  double endS;
  uint32_t rate = kRate;
  double amplitude = 0.4;
  uint32_t sent = 0;
};

std::vector<uint8_t> helloPacket(uint32_t senderId, uint64_t deviceId, const char* name) {
  std::vector<uint8_t> bytes(sizeof(PacketHeader) + sizeof(HelloPayload));
  PacketHeader header{kMagicAudio, kProtocolVersion, static_cast<uint8_t>(PacketType::Hello), 0, 2, kRate, senderId, 0};
  HelloPayload hello{};
  hello.deviceId = deviceId;
  std::strncpy(hello.name, name, kDeviceNameBytes);
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), &hello, sizeof(hello));
  return bytes;
}

// Spielt alle Sender nach Zeitplan ab; Ausgabe = linker Kanal, onBlock(nowMs) für Prüfungen zwischendurch.
template <typename OnBlock>
std::vector<float> runSchedule(MultiFixture& f, std::vector<Scheduled>& senders, double seconds, OnBlock&& onBlock) {
  std::vector<float> output;
  std::vector<float> block(kBlock * 2);
  for (uint64_t rendered = 0; rendered < static_cast<uint64_t>(seconds * kRate); rendered += kBlock) {
    const double t = static_cast<double>(rendered) / kRate;
    const uint32_t nowMs = static_cast<uint32_t>(t * 1000.0);
    for (auto& s : senders) {
      if (t < s.startS || (s.endS >= 0 && t >= s.endS)) continue;
      // Hello wie ein echter Sender: am Anfang und dann etwa alle 2 s
      if (s.sent == 0 || (nowMs % 2000) < 3) {
        const auto hello = helloPacket(s.id, s.deviceId, ("Gerät " + std::to_string(s.id)).c_str());
        f.core.onPacket(hello.data(), hello.size(), nowMs);
      }
      const auto due = static_cast<uint32_t>((t - s.startS) * s.rate);
      while (s.sent + kFramesPerPacket <= due) {
        std::vector<uint8_t> bytes(sizeof(PacketHeader) + kFramesPerPacket * 4);
        PacketHeader header{kMagicAudio, kProtocolVersion, 0, 0, 2, s.rate, s.id, s.sent};
        std::memcpy(bytes.data(), &header, sizeof(header));
        auto* p = reinterpret_cast<int16_t*>(bytes.data() + sizeof(header));
        for (uint32_t n = 0; n < kFramesPerPacket; ++n) {
          const auto v = static_cast<int16_t>(std::lround(s.amplitude * 32767.0 * std::sin(2.0 * kPi * s.hz * (s.sent + n) / s.rate)));
          p[2 * n] = v;
          p[2 * n + 1] = v;
        }
        f.core.onPacket(bytes.data(), bytes.size(), nowMs);
        s.sent += kFramesPerPacket;
      }
    }
    f.core.render(block.data(), kBlock, nowMs);
    for (uint32_t n = 0; n < kBlock; ++n) output.push_back(block[2 * n]);
    onBlock(nowMs);
  }
  return output;
}

// Amplitude einer Frequenz im Ausschnitt [fromS, toS) (Goertzel), unabhängig von anderen Tönen im Signal.
double toneAmplitude(const std::vector<float>& x, double hz, double fromS, double toS) {
  const size_t from = static_cast<size_t>(fromS * kRate), to = std::min(x.size(), static_cast<size_t>(toS * kRate));
  double re = 0.0, im = 0.0;
  for (size_t i = from; i < to; ++i) {
    re += x[i] * std::cos(2.0 * kPi * hz * i / kRate);
    im -= x[i] * std::sin(2.0 * kPi * hz * i / kRate);
  }
  return 2.0 * std::hypot(re, im) / static_cast<double>(to - from);
}

DspParams mixParams(uint8_t mode, uint64_t priority = 0) {
  DspParams p = Fixture::neutral();
  p.mixMode = mode;
  p.priorityDevice = priority;
  p.fadeMs = 300;
  return p;
}

void testMixAllDevices() {
  std::printf("Mehrere Geräte: Mischen spielt alle gleichzeitig\n");
  MultiFixture f(mixParams(0));
  std::vector<Scheduled> senders = {{101, 0xA, 500.0, 0.0, -1}, {102, 0xB, 1300.0, 0.5, -1}};
  const auto out = runSchedule(f, senders, 3.0, [](uint32_t) {});
  const double a = toneAmplitude(out, 500.0, 2.0, 3.0), b = toneAmplitude(out, 1300.0, 2.0, 3.0);
  std::printf("  500 Hz: %.3f, 1300 Hz: %.3f\n", a, b);
  CHECK(std::fabs(a - 0.4) < 0.03 && std::fabs(b - 0.4) < 0.03, "a=%.3f b=%.3f", a, b);
  LaneInfo lanes[4];
  const int count = f.core.lanes(lanes, 4);
  CHECK(count == 2, "Spuren: %d", count);
  CHECK(count == 2 && std::string(lanes[0].name) == "Gerät 101" && lanes[1].deviceId == 0xB, "Name/Kennung fehlen");
}

void testNewestStreamWins() {
  std::printf("Mehrere Geräte: Neuer Stream schaltet den alten stumm, danach kommt er zurück\n");
  MultiFixture f(mixParams(2));
  // A spielt von Anfang an, B von 1,0 bis 3,0 s
  std::vector<Scheduled> senders = {{201, 0xA, 500.0, 0.0, -1}, {202, 0xB, 1300.0, 1.0, 3.0}};
  const auto out = runSchedule(f, senders, 6.0, [](uint32_t) {});
  const double aBefore = toneAmplitude(out, 500.0, 0.6, 1.0);
  const double aDuring = toneAmplitude(out, 500.0, 2.0, 3.0), bDuring = toneAmplitude(out, 1300.0, 2.0, 3.0);
  const double aAfter = toneAmplitude(out, 500.0, 5.3, 6.0);
  std::printf("  A vorher %.3f, während B %.3f (B %.3f), danach %.3f\n", aBefore, aDuring, bDuring, aAfter);
  CHECK(aBefore > 0.37 && aDuring < 0.01 && bDuring > 0.37 && aAfter > 0.37, "Vorrang-Wechsel stimmt nicht");
  // Überblendung statt Sprung: kein Sample-Sprung größer als bei zwei gemischten Sinustönen möglich
  float jump = 0.f;
  for (size_t i = 1; i < out.size(); ++i) jump = std::max(jump, std::fabs(out[i] - out[i - 1]));
  CHECK(jump < 0.12f, "Sprung %.3f", jump);
}

void testPriorityDeviceDucksOthers() {
  std::printf("Mehrere Geräte: Vorranggerät macht die anderen leiser, auch wenn sie neuer sind\n");
  MultiFixture f(mixParams(1, 0xA));
  std::vector<Scheduled> senders = {{301, 0xA, 500.0, 0.0, -1}, {302, 0xB, 1300.0, 0.5, -1}};
  const auto out = runSchedule(f, senders, 3.0, [](uint32_t) {});
  const double a = toneAmplitude(out, 500.0, 2.0, 3.0), b = toneAmplitude(out, 1300.0, 2.0, 3.0);
  std::printf("  Vorrang %.3f, anderes %.3f (erwartet 0,4 und 0,08)\n", a, b);
  CHECK(std::fabs(a - 0.4) < 0.03 && std::fabs(b - 0.08) < 0.02, "a=%.3f b=%.3f", a, b);
  LaneInfo lanes[4];
  const int count = f.core.lanes(lanes, 4);
  CHECK(count == 2 && lanes[0].role == 1 && lanes[1].role == 2, "Rollen %d/%d", lanes[0].role, lanes[1].role);
}

void testPauseRequestOnce() {
  std::printf("Mehrere Geräte: Pausieren bittet den alten Sender genau einmal\n");
  MultiFixture f(mixParams(3));
  std::vector<Scheduled> senders = {{401, 0xA, 500.0, 0.0, -1}, {402, 0xB, 1300.0, 1.0, -1}};
  std::vector<uint32_t> requests;
  runSchedule(f, senders, 4.0, [&](uint32_t) {
    uint32_t ids[4];
    const int n = f.core.takePauseRequests(ids, 4);
    for (int i = 0; i < n; ++i) requests.push_back(ids[i]);
  });
  CHECK(requests.size() == 1 && requests[0] == 401, "Pausenbitten: %zu", requests.size());
}

void testDeviceVolumeAndMixedRates() {
  std::printf("Mehrere Geräte: Lautstärke je Gerät und 44,1 kHz neben 48 kHz\n");
  DspParams p = mixParams(0);
  p.deviceVolumes[0].deviceId = 0xB;
  p.deviceVolumes[0].volume = 0.5f;  // kubisch: 0,125
  MultiFixture f(p);
  Scheduled b{502, 0xB, 1000.0, 0.3, -1};
  b.rate = 44100;
  std::vector<Scheduled> senders = {{501, 0xA, 500.0, 0.0, -1}, b};
  const auto out = runSchedule(f, senders, 3.0, [](uint32_t) {});
  const double a = toneAmplitude(out, 500.0, 2.0, 3.0), quiet = toneAmplitude(out, 1000.0, 2.0, 3.0);
  std::printf("  48 kHz voll %.3f, 44,1 kHz halb (kubisch) %.3f, Ausgaberate %u\n", a, quiet, f.core.outputRate());
  CHECK(f.core.outputRate() == 48000, "Rate %u", f.core.outputRate());
  CHECK(std::fabs(a - 0.4) < 0.03 && std::fabs(quiet - 0.05) < 0.01, "a=%.3f leise=%.4f", a, quiet);
}

void testMoreSendersThanLanes() {
  std::printf("Mehrere Geräte: Mehr Sender als Spuren werden abgewiesen, ohne die anderen zu stören\n");
  MultiFixture f(mixParams(0), 2);
  std::vector<Scheduled> senders = {{601, 1, 400.0, 0.0, -1}, {602, 2, 900.0, 0.2, -1}, {603, 3, 1700.0, 0.4, -1}};
  const auto out = runSchedule(f, senders, 2.0, [](uint32_t) {});
  CHECK(toneAmplitude(out, 1700.0, 1.0, 2.0) < 0.01, "dritter Sender hörbar");
  CHECK(toneAmplitude(out, 400.0, 1.0, 2.0) > 0.37 && toneAmplitude(out, 900.0, 1.0, 2.0) > 0.37, "erste zwei fehlen");
  CHECK(f.core.stats().rejectedPackets > 0, "keine Abweisung gezählt");
}


// --------------------------------------------------------------------------------- Mehrere Räume

// Zwei Empfänger: Leiter (bekommt den Ton vom Sender) und Folger. Die Uhr des Folgers geht anders (Versatz und
// 80 ppm schneller), das WLAN verzögert unregelmäßig (2–25 ms) und verliert Pakete. Geprüft wird, wie genau beide
// Räume in echter Zeit dasselbe spielen.
double spectrumSinad(const std::vector<float>& out, double rate);

void testRoomsPlayInSync() {
  std::printf("Mehrere Räume: Folger spielt synchron zum Leiter\n");
  DspParams params = Fixture::neutral();
  MultiFixture leader(params, 1);
  MultiFixture follower(params, 1);
  // Raumspeicher wie auf dem ESP (Verzögerung bis 0,5 s, Paketring 128 × 2,5 ms)
  std::vector<StereoFrame> syncRing(1 << 15), unusedRing(1 << 15);
  std::vector<float> delayLine(24000 * 2), unusedDelay(24000 * 2);
  std::vector<uint8_t> packets(128 * RoomTap::kRoomPacketBytes), unusedPackets(128 * RoomTap::kRoomPacketBytes);
  leader.core.initRooms(unusedRing.data(), 1 << 15, delayLine.data(), 24000, packets.data(), 128);
  follower.core.initRooms(syncRing.data(), 1 << 15, unusedDelay.data(), 24000, unusedPackets.data(), 128);
  leader.core.roomTap().setGroup(42);
  leader.core.roomTap().setDelayMs(150);
  leader.core.setRoomMode(AudioCore::RoomMode::Leader);
  follower.core.setRoomMode(AudioCore::RoomMode::Follower);

  // Uhren: Leiterzeit ist die "echte" Zeit. Folger-Uhr = echte Zeit × (1 + 80 ppm) + 3,7 s.
  constexpr double kDrift = 80e-6;
  constexpr int64_t kOffset = 3700000;
  const auto followerClock = [&](double realUs) { return static_cast<int64_t>(realUs * (1.0 + kDrift)) + kOffset; };
  const auto realFromFollower = [&](double localUs) { return (localUs - kOffset) / (1.0 + kDrift); };

  std::mt19937 random(7);
  std::uniform_real_distribution<double> netDelayUs(2000, 25000);
  std::uniform_real_distribution<double> syncDelayUs(1000, 6000);
  std::uniform_int_distribution<int> lossPercent(0, 99);

  struct InFlight { double arriveRealUs; std::vector<uint8_t> bytes; };
  std::vector<InFlight> network;
  // Nachforderung wie auf dem ESP: Folger meldet Lücken, Leiter schickt aus seinem Paketring nach
  RoomGapTracker gaps;
  struct NackInFlight { double arriveRealUs; NackRange range; };
  std::vector<NackInFlight> nacks;
  uint32_t resent = 0;
  struct TimeRequest { double arriveRealUs; int64_t t1; };
  std::vector<TimeRequest> timeRequests;
  struct TimeReply { double arriveRealUs; int64_t t1; int64_t t2; };
  std::vector<TimeReply> timeReplies;

  const double seconds = 32.0;  // eingeschwungen nach ~20 s Uhrabgleich
  Scheduled source{901, 0xA, 100.0, 0.0, -1};
  source.amplitude = 0.5;
  std::vector<Scheduled> senders = {source};
  std::vector<float> block(kBlock * 2);
  // Für die Auswertung: was jeder Raum zu welcher echten Zeit ausgibt (nur das Ende, nach dem Einrasten)
  std::vector<std::pair<double, float>> leaderOut, followerOut;

  // Der Folger rendert in seinem eigenen Takt: Seine 48 kHz laufen nach seiner (schnelleren) Uhr.
  double followerLocalUs = static_cast<double>(followerClock(0));
  double nextSyncLocalUs = followerLocalUs;
  // Der Leiter-DAC läuft wie gemessen 2246 ppm zu langsam (I2S-Takt des ESP32-S3): Seine Blöcke dauern länger.
  constexpr double kLeaderDac = -2246e-6;
  const double leaderStepUs = kBlock * 1e6 / (kRate * (1.0 + kLeaderDac));
  for (double realUs = 0; realUs < seconds * 1e6; realUs += leaderStepUs) {
    const uint32_t nowMs = static_cast<uint32_t>(realUs / 1000);
    // Sender → Leiter (wie runSchedule, aber Schritt für Schritt)
    for (auto& s : senders) {
      const auto due = static_cast<uint32_t>(realUs / 1e6 * s.rate);
      while (s.sent + kFramesPerPacket <= due) {
        std::vector<uint8_t> bytes(sizeof(PacketHeader) + kFramesPerPacket * 4);
        PacketHeader header{kMagicAudio, kProtocolVersion, 0, 0, 2, s.rate, s.id, s.sent};
        std::memcpy(bytes.data(), &header, sizeof(header));
        auto* p = reinterpret_cast<int16_t*>(bytes.data() + sizeof(header));
        for (uint32_t n = 0; n < kFramesPerPacket; ++n) {
          const auto v = static_cast<int16_t>(std::lround(s.amplitude * 32767.0 * std::sin(2.0 * kPi * s.hz * (s.sent + n) / s.rate)));
          p[2 * n] = v;
          p[2 * n + 1] = v;
        }
        leader.core.onPacket(bytes.data(), bytes.size(), nowMs);
        s.sent += kFramesPerPacket;
      }
    }
    // Leiter spielt (seine Uhr = echte Zeit) und verschickt Raumpakete
    leader.core.render(block.data(), kBlock, nowMs, static_cast<int64_t>(realUs));
    if (realUs > 26e6) for (uint32_t n = 0; n < kBlock; ++n) leaderOut.emplace_back(realUs + n * leaderStepUs / kBlock, block[2 * n]);
    const uint8_t* data;
    size_t length;
    while (leader.core.roomTap().takePacket(data, length)) {
      if (lossPercent(random) < 3) continue;  // 3 % Verlust
      network.push_back({realUs + netDelayUs(random), std::vector<uint8_t>(data, data + length)});
    }

    // Folger: Uhrabgleich alle 250 ms (seine Uhr), Laufzeiten im WLAN zufällig
    const double localNow = static_cast<double>(followerClock(realUs));
    if (localNow >= nextSyncLocalUs) {
      timeRequests.push_back({realUs + syncDelayUs(random), static_cast<int64_t>(localNow)});
      nextSyncLocalUs += 250000;
    }
    for (auto it = timeRequests.begin(); it != timeRequests.end();) {
      if (it->arriveRealUs > realUs) { ++it; continue; }
      timeReplies.push_back({it->arriveRealUs + syncDelayUs(random), it->t1, static_cast<int64_t>(it->arriveRealUs)});
      it = timeRequests.erase(it);
    }
    for (auto it = timeReplies.begin(); it != timeReplies.end();) {
      if (it->arriveRealUs > realUs) { ++it; continue; }
      follower.core.clockSync().addSample(it->t1, it->t2, followerClock(it->arriveRealUs));
      it = timeReplies.erase(it);
    }
    for (auto it = network.begin(); it != network.end();) {
      if (it->arriveRealUs > realUs) { ++it; continue; }
      RoomAudioHeader header;
      std::memcpy(&header, it->bytes.data(), sizeof(header));
      follower.core.syncLane().onPacket(header, it->bytes.data() + sizeof(header), it->bytes.size() - sizeof(header), nowMs);
      gaps.onPacket(header.frameIndex, static_cast<uint32_t>((it->bytes.size() - sizeof(header)) / 6), header.sampleRate, nowMs);
      it = network.erase(it);
    }
    // Folger fordert fehlende Pakete nach (Weg zum Leiter wie die Tonpakete: verzögert, kann verloren gehen)
    NackRange ranges[kMaxNackRanges];
    const size_t wanted = gaps.collect(ranges, kMaxNackRanges, nowMs, [&](uint32_t start, uint32_t frames) {
      return follower.core.syncLane().missing(start, frames);
    });
    for (size_t i = 0; i < wanted; ++i) {
      if (lossPercent(random) < 3) continue;
      nacks.push_back({realUs + netDelayUs(random), ranges[i]});
    }
    for (auto it = nacks.begin(); it != nacks.end();) {
      if (it->arriveRealUs > realUs) { ++it; continue; }
      std::vector<uint8_t> copy(RoomTap::kRoomPacketBytes);
      for (uint32_t f = it->range.start; static_cast<int32_t>(f - (it->range.start + it->range.frames)) < 0;) {
        if (!leader.core.roomTap().copyPacketWith(f, copy.data())) break;
        RoomAudioHeader header;
        std::memcpy(&header, copy.data(), sizeof(header));
        ++resent;
        if (lossPercent(random) >= 3) network.push_back({realUs + netDelayUs(random), copy});
        f = header.frameIndex + kRoomFramesPerPacket;
      }
      it = nacks.erase(it);
    }

    // Folger rendert so viele Blöcke, wie seine eigene (schnellere) DAC-Uhr in dieser Zeit verlangt
    while (realFromFollower(followerLocalUs) < realUs + leaderStepUs) {
      follower.core.render(block.data(), kBlock, nowMs, static_cast<int64_t>(followerLocalUs));
      for (uint32_t n = 0; n < kBlock; ++n) {
        const double local = followerLocalUs + n * 1e6 / kRate;
        if (realFromFollower(local) > 26e6) followerOut.emplace_back(realFromFollower(local), block[2 * n]);
      }
      followerLocalUs += kBlock * 1e6 / kRate;
    }
  }

  // Phase des 100-Hz-Tons in echter Zeit: gleiche Phase = gleicher Moment im Lied
  const auto phase = [](const std::vector<std::pair<double, float>>& x) {
    double re = 0, im = 0;
    for (const auto& [t, v] : x) {
      re += v * std::cos(2.0 * kPi * 100.0 * t / 1e6);
      im += v * std::sin(2.0 * kPi * 100.0 * t / 1e6);
    }
    return std::atan2(im, re);
  };
  // Klangqualität im Spektrum (100-Hz-Ton, Sender 16 Bit = Obergrenze ~93 dB). Beim Folger kosten die 3 %
  // simulierten Paketverluste viel (jede Lücke wird überbrückt); ohne Verluste ist er so gut wie der Leiter.
  std::vector<float> lv, fv;
  for (const auto& [t, v] : leaderOut) lv.push_back(v);
  for (const auto& [t, v] : followerOut) fv.push_back(v);
  if (lv.size() > (1u << 16) && fv.size() > (1u << 16)) {
    const double leaderSinad = spectrumSinad(lv, kRate), followerSinad = spectrumSinad(fv, kRate);
    std::printf("  SINAD im Spektrum: Leiter %.1f dB, Folger %.1f dB (Lücken %u, nachgeschickt %u, verdeckt %u Frames)\n",
                leaderSinad, followerSinad, gaps.requested(), resent, follower.core.syncLane().concealed());
    // Mit Nachforderung darf der Folger trotz 3 % Verlust kaum schlechter sein als der Leiter
    CHECK(followerSinad > leaderSinad - 6.0, "Folger %.1f dB statt ~%.1f dB", followerSinad, leaderSinad);
  }
  double diff = phase(followerOut) - phase(leaderOut);
  while (diff > kPi) diff -= 2 * kPi;
  while (diff < -kPi) diff += 2 * kPi;
  const double offsetUs = diff / (2.0 * kPi * 100.0) * 1e6;
  // Effektivwert statt Spitze: einzelne verdeckte Lücken (3 % Verlust) sollen nicht den Pegel bestimmen
  double energy = 0;
  for (const auto& [t, v] : followerOut) energy += static_cast<double>(v) * v;
  const double level = std::sqrt(energy / static_cast<double>(followerOut.size())) * std::sqrt(2.0);
  std::printf("  Versatz Folger gegen Leiter: %+.0f µs, Pegel %.2f, Abweichung laut Folger %+d µs, Einrasten %u×, Gang %+.1f ppm\n",
              offsetUs, level, follower.core.syncLane().errorUs(), follower.core.syncLane().relocks(),
              follower.core.clockSync().driftPpm());
  // Grenze 1 ms: Was bleibt, ist der Anteil ungleich langer Hin- und Rückwege im WLAN (hier 1–6 ms je Richtung), den
  // kein Uhrabgleich ohne gemeinsame Hardware-Uhr herausrechnen kann. Zwischen Räumen unhörbar (Schall: 34 cm/ms).
  CHECK(std::fabs(offsetUs) < 1000.0, "Versatz %.0f µs", offsetUs);
  CHECK(std::abs(follower.core.syncLane().errorUs()) < 500, "Regelung weicht ab: %d µs", follower.core.syncLane().errorUs());
  CHECK(level > 0.45 && level < 0.55, "Pegel %.2f", level);
  CHECK(follower.core.syncLane().relocks() <= 2, "zu oft neu eingerastet: %u", follower.core.syncLane().relocks());
}



// Hi-Res: Nach einem beendeten 48-kHz-Stream stellt ein 96-kHz-Stream die Ausgabe auf 96 kHz um (spielt also ohne
// Herunterrechnen) und klingt sauber. Früher blieb die Rate stehen, solange der alte Sender die Spur belegte.
void testHiResRateSwitch() {
  std::printf("Hi-Res: 96-kHz-Stream nach 48-kHz-Stream stellt die Ausgabe um\n");
  MultiFixture f(mixParams(0));
  std::vector<float> block(kBlock * 2), out96;
  double t = 0.0;
  uint32_t sent48 = 0, sent96 = 0;
  const auto audio = [&](uint32_t id, uint32_t rate, uint32_t index, double hz) {
    std::vector<uint8_t> bytes(sizeof(PacketHeader) + kFramesPerPacket * 4);
    PacketHeader header{kMagicAudio, kProtocolVersion, 0, 0, 2, rate, id, index};
    std::memcpy(bytes.data(), &header, sizeof(header));
    auto* p = reinterpret_cast<int16_t*>(bytes.data() + sizeof(header));
    for (uint32_t n = 0; n < kFramesPerPacket; ++n) {
      const auto v = static_cast<int16_t>(std::lround(0.4 * 32767.0 * std::sin(2.0 * kPi * hz * (index + n) / rate)));
      p[2 * n] = p[2 * n + 1] = v;
    }
    return bytes;
  };
  while (t < 6.0) {
    const uint32_t nowMs = static_cast<uint32_t>(t * 1000.0);
    if (t < 1.5) {
      while (sent48 + kFramesPerPacket <= static_cast<uint32_t>(t * 48000)) {
        const auto bytes = audio(1, 48000, sent48, 440.0);
        f.core.onPacket(bytes.data(), bytes.size(), nowMs);
        sent48 += kFramesPerPacket;
      }
    } else if (sent48 != UINT32_MAX) {
      PacketHeader stop{kMagicAudio, kProtocolVersion, 1, 0, 2, 48000, 1, sent48};  // Stream-Ende
      f.core.onPacket(reinterpret_cast<const uint8_t*>(&stop), sizeof(stop), nowMs);
      sent48 = UINT32_MAX;
    }
    if (t >= 2.5) {
      while (sent96 + kFramesPerPacket <= static_cast<uint32_t>((t - 2.5) * 96000)) {
        const auto bytes = audio(2, 96000, sent96, 1000.0);
        f.core.onPacket(bytes.data(), bytes.size(), nowMs);
        sent96 += kFramesPerPacket;
      }
    }
    const uint32_t rate = f.core.outputRate();  // der DAC läuft mit der aktuellen Ausgaberate
    f.core.render(block.data(), kBlock, nowMs);
    if (t > 4.0 && rate == 96000) for (uint32_t n = 0; n < kBlock; ++n) out96.push_back(block[2 * n]);
    t += static_cast<double>(kBlock) / rate;
  }
  CHECK(f.core.outputRate() == 96000, "Ausgaberate %u statt 96000", f.core.outputRate());
  // Pegel des 1-kHz-Tons in der 96-kHz-Ausgabe (Goertzel mit 96 kHz)
  double re = 0, im = 0;
  for (size_t i = 0; i < out96.size(); ++i) {
    re += out96[i] * std::cos(2.0 * kPi * 1000.0 * i / 96000.0);
    im -= out96[i] * std::sin(2.0 * kPi * 1000.0 * i / 96000.0);
  }
  const double level = out96.empty() ? 0.0 : 2.0 * std::hypot(re, im) / static_cast<double>(out96.size());
  std::printf("  Ausgabe %u Hz, 1-kHz-Pegel %.3f (erwartet ~0,4), %zu Frames bei 96 kHz\n", f.core.outputRate(), level, out96.size());
  CHECK(level > 0.36 && level < 0.44, "Pegel %.3f", level);
}


// SINAD der ganzen Empfängerkette (32-Bit-Eingang, Taktausgleich wie am echten ESP, dessen I2S ~2000 ppm daneben
// liegt): Abstand des Tons zu allem anderen (Klirren + Rauschen + Fehler des Resamplers), im Spektrum gemessen
// (Blackman-Harris-Fenster, Ton = ±12 Bins um die Spitze, Rest = Störung bis 20 kHz). Ergebnis in dB.
void fftInPlace(std::vector<std::complex<double>>& x) {
  const size_t n = x.size();
  for (size_t i = 1, j = 0; i < n; ++i) {
    size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(x[i], x[j]);
  }
  for (size_t len = 2; len <= n; len <<= 1) {
    const std::complex<double> step = std::polar(1.0, -2.0 * kPi / static_cast<double>(len));
    for (size_t i = 0; i < n; i += len) {
      std::complex<double> w = 1.0;
      for (size_t k = 0; k < len / 2; ++k, w *= step) {
        const auto u = x[i + k], v = x[i + k + len / 2] * w;
        x[i + k] = u + v;
        x[i + k + len / 2] = u - v;
      }
    }
  }
}

double spectrumSinad(const std::vector<float>& out, double rate) {
  constexpr size_t kN = 1 << 16;
  const size_t from = out.size() - kN;  // Ende des Laufs: eingeschwungen
  std::vector<std::complex<double>> x(kN);
  for (size_t i = 0; i < kN; ++i) {
    const double t = 2.0 * kPi * static_cast<double>(i) / (kN - 1);
    // 7-Term-Blackman-Harris: Nebenkeulen unter -180 dB, misst also weit unter die Grenze des DAC
    const double window = 0.27105140069342 - 0.43329793923448 * std::cos(t) + 0.21812299954311 * std::cos(2 * t) -
                          0.06592544638803 * std::cos(3 * t) + 0.01081174209837 * std::cos(4 * t) -
                          0.00077658482522 * std::cos(5 * t) + 0.00001388721735 * std::cos(6 * t);
    x[i] = out[from + i] * window;
  }
  fftInPlace(x);
  const size_t limit = static_cast<size_t>(20000.0 / rate * kN);
  size_t peak = 1;
  for (size_t k = 1; k < limit; ++k) if (std::norm(x[k]) > std::norm(x[peak])) peak = k;
  double signal = 0, noise = 0;
  for (size_t k = 1; k < limit; ++k) {
    (k + 16 >= peak && k <= peak + 16 ? signal : noise) += std::norm(x[k]);
  }
  return 10.0 * std::log10(signal / std::max(noise, 1e-300));
}

double chainSinad(double hz, double driftPpm) {
  Fixture f;
  FakeSender sender(1, SampleFormat::S32);
  RunOptions options;
  options.driftPpm = driftPpm;
  options.seconds = 6.0;
  return spectrumSinad(runStream(f, sender, options, sineAt(hz, 0.5)), kRate);
}

void testChainSinad() {
  // 100 ppm: typischer Quarzunterschied zwischen PC/Handy und ESP (der Regler gleicht bis ±800 ppm aus)
  std::printf("Klangqualität der Kette (SINAD, 32 Bit rein, 48 kHz, Taktausgleich 100 ppm)\n");
  double worst = 1e9;
  for (const double hz : {1000.0, 5000.0, 10000.0, 15000.0, 20000.0}) {
    const double sinad = chainSinad(hz, 100.0);
    std::printf("  %6.0f Hz: %6.1f dB\n", hz, sinad);
    if (hz <= 15000.0) worst = std::min(worst, sinad);
  }
  // Grenze: besser als der DAC (PCM5102A: THD+N -93 dB), damit die Software nie das schwächste Glied ist
  CHECK(worst > 95.0, "SINAD bis 15 kHz nur %.1f dB", worst);
}


// Dynamische Rate: Regeln der RatePolicy und Wechsel mitten im Stream (Sender schaltet 96 → 48 → 96 kHz um).
void testDynamicRate() {
  std::printf("Dynamische Rate: Regeln und Wechsel mitten im Stream\n");
  RatePolicy policy;
  RatePolicy::Inputs good;
  good.priority = 1;
  CHECK(policy.update(good, 0) == 96000, "guter Funk: 96 kHz erwartet");
  RatePolicy::Inputs medium = good;
  medium.linkLevel = 1;
  CHECK(policy.update(medium, 1000) == 48000, "mittlerer Funk, ausgewogen: 48 kHz erwartet");
  CHECK(policy.update(good, 5000) == 48000, "zu früh wieder hoch");
  CHECK(policy.update(good, 21500) == 96000, "nach 20 s ohne Grund wieder 96 kHz");
  medium.priority = 2;
  CHECK(policy.update(medium, 22000) == 96000, "Qualität hält 96 kHz bei mittlerem Funk");
  RatePolicy::Inputs leader = good;
  leader.roomLeader = true;
  CHECK(policy.update(leader, 23000) == 48000, "Leiter mehrerer Räume: 48 kHz");

  // Ein Sender wechselt seine Rate: Die Ausgabe zieht mit und der Ton bleibt sauber
  MultiFixture f(mixParams(0));
  std::vector<float> block(kBlock * 2);
  double t = 0.0;
  uint32_t sent = 0, currentRate = 96000;
  double phaseFrames = 0.0;  // Fortschritt in Sekunden, damit der Ton über den Wechsel stetig bleibt
  std::vector<uint32_t> seenRates;
  std::vector<float> lastOut;
  while (t < 9.0) {
    const uint32_t nowMs = static_cast<uint32_t>(t * 1000.0);
    const uint32_t wanted = t < 3.0 ? 96000 : (t < 6.0 ? 48000 : 96000);
    if (wanted != currentRate) {
      currentRate = wanted;
      sent = 0;  // neue Rate: Sender zählt in der neuen Rate weiter (wie skyaudio-send beim Umschalten)
      phaseFrames = t;
    }
    while (sent + kFramesPerPacket <= static_cast<uint32_t>((t - phaseFrames) * currentRate)) {
      std::vector<uint8_t> bytes(sizeof(PacketHeader) + kFramesPerPacket * 4);
      PacketHeader header{kMagicAudio, kProtocolVersion, 0, 0, 2, currentRate, 5, sent};
      std::memcpy(bytes.data(), &header, sizeof(header));
      auto* p = reinterpret_cast<int16_t*>(bytes.data() + sizeof(header));
      for (uint32_t n = 0; n < kFramesPerPacket; ++n) {
        p[2 * n] = p[2 * n + 1] = static_cast<int16_t>(std::lround(0.4 * 32767.0 * std::sin(2.0 * kPi * 1000.0 * (sent + n) / currentRate)));
      }
      f.core.onPacket(bytes.data(), bytes.size(), nowMs);
      sent += kFramesPerPacket;
    }
    const uint32_t rate = f.core.outputRate();
    if (seenRates.empty() || seenRates.back() != rate) seenRates.push_back(rate);
    f.core.render(block.data(), kBlock, nowMs);
    if (t > 7.5) for (uint32_t n = 0; n < kBlock; ++n) lastOut.push_back(block[2 * n]);
    t += static_cast<double>(kBlock) / rate;
  }
  std::printf("  Ausgaberaten nacheinander:");
  for (uint32_t r : seenRates) std::printf(" %u", r);
  std::printf("\n");
  CHECK(seenRates.size() >= 3 && seenRates[seenRates.size() - 2] == 48000 && seenRates.back() == 96000,
        "Ausgabe folgt dem Sender nicht (96 → 48 → 96)");
  double re = 0, im = 0;
  for (size_t i = 0; i < lastOut.size(); ++i) {
    re += lastOut[i] * std::cos(2.0 * kPi * 1000.0 * i / 96000.0);
    im -= lastOut[i] * std::sin(2.0 * kPi * 1000.0 * i / 96000.0);
  }
  const double level = 2.0 * std::hypot(re, im) / static_cast<double>(lastOut.size());
  std::printf("  1-kHz-Pegel nach dem Zurückschalten: %.3f (erwartet ~0,4)\n", level);
  CHECK(level > 0.36 && level < 0.44, "Pegel %.3f", level);
}

void testChaChaPolyRfc8439() {
  std::printf("Raum-Verschlüsselung: ChaCha20-Poly1305 nach RFC 8439\n");
  uint8_t key[32];
  for (int i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(0x80 + i);
  const uint8_t nonce[12] = {7, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
  const uint8_t aad[12] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
  const char* text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
  const size_t n = std::strlen(text);
  std::vector<uint8_t> cipher(n), back(n);
  uint8_t tag[16];
  chachaPolySeal(key, nonce, aad, sizeof(aad), reinterpret_cast<const uint8_t*>(text), n, cipher.data(), tag);
  const uint8_t want[16] = {0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a, 0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91};
  CHECK(std::memcmp(tag, want, 16) == 0 && cipher[0] == 0xd3 && cipher[1] == 0x1a, "Testvektor stimmt nicht");
  CHECK(chachaPolyOpen(key, nonce, aad, sizeof(aad), cipher.data(), n, tag, back.data()) && std::memcmp(back.data(), text, n) == 0,
        "Entschlüsseln falsch");
  cipher[5] ^= 1;
  CHECK(!chachaPolyOpen(key, nonce, aad, sizeof(aad), cipher.data(), n, tag, back.data()), "verändertes Paket angenommen");
}

int main() {
  testTransparentLevel();
  testFormat24Bit();
  testResamplerQuality();
  testDriftTracking();
  testBurstyArrival();
  testNoPitchShiftAtStart();
  testLowLatencyTarget();
  testAutoLatencyGoesDownOnGoodNetwork();
  testAutoLatencyAdaptsToSpikes();
  testAutoLatencyFindsBurstySenders();
  testAutoLatencyIgnoresSenderPause();
  testAutoLatencyStartsOverForNewSender();
  testManualLatencyStaysFixed();
  testLatencyChangeWhilePlaying();
  testPacketLossConcealment();
  testReordering();
  testSenderArbitration();
  testMalformedPackets();
  testFrameIndexWraparound();
  testEqualizerResponse();
  testLimiter();
  testVolumeAndMute();
  testTestTone();
  testPacketClockAheadOfRenderClock();
  testSilentSenderReleasesDevice();
  testFormat32BitAndSwitching();
  testNackRecoversLoss();
  testWalkAwayAndBack();
  testSurroundOffIsTransparent();
  testSurroundPlacement();
  testSurroundStableAndDecays();
  testSurroundToggleIsSmooth();
  testSurroundCost();
  testMixAllDevices();
  testNewestStreamWins();
  testPriorityDeviceDucksOthers();
  testPauseRequestOnce();
  testDeviceVolumeAndMixedRates();
  testMoreSendersThanLanes();
  testRoomsPlayInSync();
  testChaChaPolyRfc8439();
  testHiResRateSwitch();
  testChainSinad();
  testDynamicRate();

  if (failures > 0) {
    std::printf("\n%d Prüfungen fehlgeschlagen\n", failures);
    return 1;
  }
  std::printf("\nAlle Prüfungen bestanden\n");
  return 0;
}
