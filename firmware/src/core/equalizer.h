// 10-Band-Equalizer (Oktavbänder nach ISO) aus Peaking-Biquads, Formeln nach RBJ Audio EQ Cookbook.
#pragma once

#include <cstdint>

namespace skyaudio {

constexpr int kEqBands = 10;
constexpr float kEqFrequencies[kEqBands] = {31.25f, 62.5f, 125.f, 250.f, 500.f,
                                            1000.f, 2000.f, 4000.f, 8000.f, 16000.f};
constexpr float kEqQ = 1.41f;  // Bandbreite: eine Oktave
constexpr float kEqMaxDb = 12.f;

class Equalizer {
 public:
  // Berechnet die Koeffizienten neu. Der Filterzustand bleibt erhalten, damit Änderungen während der
  // Wiedergabe nicht knacken. Bänder mit 0 dB werden übersprungen und kosten keine Rechenzeit.
  void configure(uint32_t sampleRate, const float gainsDb[kEqBands], bool enabled);

  void reset();

  // Verarbeitet verschachtelte Stereo-Frames direkt im Puffer.
  void process(float* samples, uint32_t frames);

 private:
  struct Coefficients {
    float b0, b1, b2, a1, a2;
  };
  struct State {
    float z1 = 0.f;
    float z2 = 0.f;
  };

  Coefficients coefficients_[kEqBands];
  State state_[kEqBands][2];
  int activeBands_[kEqBands];
  int activeCount_ = 0;
};

}  // namespace skyaudio
