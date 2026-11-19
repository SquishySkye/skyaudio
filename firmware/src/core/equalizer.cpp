#include "equalizer.h"
#include "hot_path.h"

#include <cmath>

namespace skyaudio {

void Equalizer::configure(uint32_t sampleRate, const float gainsDb[kEqBands], bool enabled) {
  constexpr double kTwoPi = 6.283185307179586;
  activeCount_ = 0;
  if (!enabled) return;

  for (int band = 0; band < kEqBands; ++band) {
    const float gain = gainsDb[band];
    if (std::fabs(gain) < 0.05f) {
      // Band ruht: Beim späteren Wiedereinschalten soll es nicht mit altem Zustand starten.
      state_[band][0] = State{};
      state_[band][1] = State{};
      continue;
    }
    const double a = std::pow(10.0, gain / 40.0);
    const double omega = kTwoPi * kEqFrequencies[band] / sampleRate;
    const double alpha = std::sin(omega) / (2.0 * kEqQ);
    const double cosOmega = std::cos(omega);
    const double a0 = 1.0 + alpha / a;

    Coefficients& c = coefficients_[band];
    c.b0 = static_cast<float>((1.0 + alpha * a) / a0);
    c.b1 = static_cast<float>((-2.0 * cosOmega) / a0);
    c.b2 = static_cast<float>((1.0 - alpha * a) / a0);
    c.a1 = c.b1;
    c.a2 = static_cast<float>((1.0 - alpha / a) / a0);
    activeBands_[activeCount_++] = band;
  }
}

void Equalizer::reset() {
  for (auto& band : state_) {
    band[0] = State{};
    band[1] = State{};
  }
}

SKYAUDIO_HOT void Equalizer::process(float* samples, uint32_t frames) {
  // Direktform II transponiert: numerisch am gutmütigsten für Gleitkomma.
  for (int active = 0; active < activeCount_; ++active) {
    const int band = activeBands_[active];
    const Coefficients c = coefficients_[band];
    for (int channel = 0; channel < 2; ++channel) {
      float z1 = state_[band][channel].z1;
      float z2 = state_[band][channel].z2;
      float* p = samples + channel;
      for (uint32_t n = 0; n < frames; ++n, p += 2) {
        const float in = *p;
        const float out = c.b0 * in + z1;
        z1 = c.b1 * in - c.a1 * out + z2;
        z2 = c.b2 * in - c.a2 * out;
        *p = out;
      }
      state_[band][channel].z1 = z1;
      state_[band][channel].z2 = z2;
    }
  }
}

}  // namespace skyaudio
