#include "resampler.h"

#include <cmath>
#include <cstring>

namespace skyaudio {

namespace {

constexpr double kPi = 3.14159265358979323846;
// Kaiser-Beta: mit 32 Stützstellen bester Kompromiss aus Genauigkeit bis 20 kHz und Fehler durch das Fenster
// (auf dem Host mit testChainSinad ausgemessen)
constexpr double kKaiserBeta = 9.0;

// Modifizierte Besselfunktion erster Art, 0. Ordnung (Reihenentwicklung).
double besselI0(double x) {
  double sum = 1.0;
  double term = 1.0;
  for (int k = 1; k < 32; ++k) {
    term *= (x / (2.0 * k)) * (x / (2.0 * k));
    sum += term;
    if (term < 1e-12 * sum) break;
  }
  return sum;
}

double sinc(double x) {
  if (std::fabs(x) < 1e-12) return 1.0;
  return std::sin(kPi * x) / (kPi * x);
}

}  // namespace

float SincResampler::table_[SincResampler::kPhases + 1][SincResampler::kTaps];
bool SincResampler::tableReady_ = false;

SincResampler::SincResampler() {
  // Nur einmal rechnen (alle Spuren teilen die Tabelle); Konstruktoren laufen beim Start, nicht parallel.
  if (tableReady_) {
    reset();
    return;
  }
  tableReady_ = true;
  // Mittelpunkt: Position zwischen den Stützstellen kTaps/2 - 1 und kTaps/2.
  const double center = static_cast<double>(kTaps / 2 - 1);  // bewusst ganzzahlig
  const double halfWidth = kTaps / 2.0;
  const double windowNorm = besselI0(kKaiserBeta);

  for (int phase = 0; phase <= kPhases; ++phase) {
    const double frac = static_cast<double>(phase) / kPhases;
    double sum = 0.0;
    double row[kTaps];
    for (int k = 0; k < kTaps; ++k) {
      const double t = static_cast<double>(k) - center - frac;
      const double normalized = t / halfWidth;
      const double inside = 1.0 - normalized * normalized;
      const double window = inside > 0.0 ? besselI0(kKaiserBeta * std::sqrt(inside)) / windowNorm : 0.0;
      row[k] = sinc(t) * window;
      sum += row[k];
    }
    // Auf Gleichanteil 1 normieren, sonst schwankt die Lautstärke minimal mit der Teilposition.
    for (int k = 0; k < kTaps; ++k) table_[phase][k] = static_cast<float>(row[k] / sum);
  }
  reset();
}

void SincResampler::reset() {
  std::memset(history_, 0, sizeof(history_));
  head_ = 0;
  phase_ = 0;
}

}  // namespace skyaudio
