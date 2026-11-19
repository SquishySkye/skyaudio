// Fraktionaler Resampler für den Taktausgleich.
//
// Die Uhr des Senders und die I2S-Uhr des ESP laufen nie exakt gleich schnell (typisch 10–200 ppm).
// Ohne Ausgleich läuft der Puffer irgendwann leer oder über. Der ESP32-S3 hat keine APLL, mit der man
// den I2S-Takt fein nachziehen könnte, deshalb wird das Signal minimal in der Software umgerechnet.
//
// Verfahren: Kaiser-gefensterter Sinc (Beta 9) mit 16 Stützstellen. Die Koeffizienten liegen für 256
// Teilpositionen in einer Tabelle (einmal für alle Spuren, 16 KB), dazwischen wird linear interpoliert. Das
// Verhältnis liegt immer sehr nah bei 1, ein Tiefpass ist also nicht nötig. Bei Teilposition 0 ist das Filter
// exakt ein Einheitsimpuls.
//
// Auslegung (gemessen, Resampler allein bei 100 ppm): Entscheidend ist die feine Tabelle. Mit 64 Teilpositionen
// blieb der Fehler der linearen Interpolation bei 85–90 dB; mit 256 sind es 109–130 dB bis 20 kHz, bei 48 und
// 96 kHz. 32 Stützstellen brachten kaum mehr (+1–2 dB), kosteten auf dem ESP aber doppelt so viel
// (2,8 µs je Frame und Spur, bei 96 kHz ein Viertel von Kern 1). Der DAC (PCM5102A, ~93 dB) bleibt die Grenze.
#pragma once

#include <cstdint>

namespace skyaudio {

class SincResampler {
 public:
  static constexpr int kTaps = 16;
  static constexpr int kPhases = 256;

  SincResampler();

  // Löscht den Verlauf (z. B. beim Start eines neuen Streams).
  void reset();

  // Erzeugt frames Stereo-Frames (verschachtelt). ratio > 1 verbraucht die Eingabe schneller.
  // pull(float& left, float& right) liefert den jeweils nächsten Eingabe-Frame.
  template <typename PullFn>
  void process(float* out, uint32_t frames, double ratio, PullFn&& pull) {
    // Schrittweite in Q32: Ganzzahlig, damit über Tage kein Rundungsfehler aufläuft.
    const uint64_t step = static_cast<uint64_t>(ratio * 4294967296.0);
    for (uint32_t n = 0; n < frames; ++n) {
      const float frac = static_cast<float>(phase_) * (static_cast<float>(kPhases) / 4294967296.0f);
      int index = static_cast<int>(frac);
      if (index >= kPhases) index = kPhases - 1;  // Rundung von float kann genau kPhases ergeben
      const float blend = frac - static_cast<float>(index);

      const float* lowRow = table_[index];
      const float* highRow = table_[index + 1];
      const float* left = &history_[0][head_];
      const float* right = &history_[1][head_];
      float sumLeft = 0.0f;
      float sumRight = 0.0f;
      for (int k = 0; k < kTaps; ++k) {
        const float coefficient = lowRow[k] + (highRow[k] - lowRow[k]) * blend;
        sumLeft += coefficient * left[k];
        sumRight += coefficient * right[k];
      }
      out[2 * n] = sumLeft;
      out[2 * n + 1] = sumRight;

      const uint64_t next = static_cast<uint64_t>(phase_) + step;
      phase_ = static_cast<uint32_t>(next);
      for (uint32_t advance = static_cast<uint32_t>(next >> 32); advance > 0; --advance) {
        float newLeft = 0.0f;
        float newRight = 0.0f;
        pull(newLeft, newRight);
        pushFrame(newLeft, newRight);
      }
    }
  }

 private:
  // Der Verlauf liegt doppelt hintereinander, damit die Faltung ohne Modulo auskommt.
  inline void pushFrame(float left, float right) {
    history_[0][head_] = left;
    history_[0][head_ + kTaps] = left;
    history_[1][head_] = right;
    history_[1][head_ + kTaps] = right;
    head_ = (head_ + 1) % kTaps;
  }

  // Für alle Instanzen gemeinsam (einmal berechnet): 257 × 16 Float = 16 KB statt 16 KB je Spur
  static float table_[kPhases + 1][kTaps];
  static bool tableReady_;
  float history_[2][kTaps * 2];
  int head_ = 0;
  uint32_t phase_ = 0;
};

}  // namespace skyaudio
