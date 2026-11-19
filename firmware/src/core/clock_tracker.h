// Regler für den Taktausgleich: Hält den Pufferstand im Mittel auf der Ziel-Latenz.
//
// Der Pufferstand schwankt wegen paketweiser Ankunft sägezahnartig, deshalb wird er zuerst zweistufig über je
// etwa eine Sekunde geglättet. Ein PI-Regler rechnet die Abweichung dann in eine kleine Korrektur um.
//
// Warum zweistufig: Paketgröße und Blockgröße passen nicht zusammen (120 gegen 128 Frames), der Sägezahn hat
// dadurch langsame Anteile um 25 Hz. Einstufig blieben davon Reste, die die Tonhöhe minimal wackeln ließen
// (Frequenzmodulation = Jitter, steigt mit der Frequenz). Die zweite Stufe drückt den Rest weiter.
//
// Auslegung bei 48 kHz: Ein ppm verschiebt den Pufferstand um 0,048 Frames/s. Mit kP = 2 ppm/Frame
// ergibt das eine Zeitkonstante von rund 10 s – langsam genug, um nicht hörbar zu sein, und schnell
// genug, um jede reale Quarzabweichung auszugleichen. Dämpfung mit kI = 0,02: etwa 1,5 (kein Überschwingen).
//
// Sollwert: Beim Start wird der Lesezeiger im Moment einer Paketankunft gesetzt, der Mittelwert liegt danach
// einige Millisekunden darunter. Diese Differenz ist harmlos, der Regler würde sie aber sekundenlang mit
// voller Stärke nachziehen und so die Tonhöhe verschieben. Deshalb wird in der ersten Sekunde nur gemessen
// und der Mittelwert als Sollwert übernommen. Ab dann gleicht der Regler wirklich nur noch die Drift aus.
#pragma once

#include <cmath>
#include <cstdint>

namespace skyaudio {

class ClockTracker {
 public:
  static constexpr double kProportional = 2.0;   // ppm je Frame Abweichung
  static constexpr double kIntegral = 0.02;      // ppm je Frame und Sekunde
  static constexpr double kMaxIntegralPpm = 400.0;
  static constexpr double kMaxTotalPpm = 800.0;  // Regelanteil: bleibt unhörbar, reicht für jeden Quarz
  static constexpr double kSmoothingSeconds = 1.0;
  static constexpr double kSettleSeconds = 1.0;
  // Tempo beim gewollten Verschieben des Pufferstands: 500 ppm sind etwa 0,9 Cent Tonhöhe, also unhörbar,
  // und verschieben den Stand um 0,5 ms je Sekunde.
  static constexpr double kShiftPpm = 500.0;
  // Bei größeren Verschiebungen (Funk wird plötzlich schlechter) dreimal so schnell: 1500 ppm sind 2,6 Cent,
  // für die meisten Ohren noch unter der Hörschwelle, und schaffen 1,5 ms je Sekunde.
  static constexpr double kFastShiftPpm = 1500.0;
  static constexpr double kFastShiftMs = 20.0;  // erst ab so viel offener Verschiebung

  // Beginnt neu, z. B. nach einem Rebuffering. Der gelernte Anteil bleibt bewusst erhalten, weil die
  // Quarzabweichung derselben Geräte sich nicht ändert.
  void restart() {
    settleSum_ = 0.0;
    settleCount_ = 0;
    settleElapsed_ = 0.0;
    settled_ = false;
    pendingShift_ = 0.0;
  }

  // Verschiebt den Pufferstand um frames (negativ = weniger Latenz), ohne Sprung im Ton: Sollwert und Mittel
  // wandern in update() gemeinsam, darum sieht der PI-Regler keine Abweichung und lernt nichts Falsches.
  void shiftSetpoint(double frames) { pendingShift_ += frames; }

  // Eingeschwungen und keine Verschiebung offen? Nur dann sagt der gemessene Pufferstand etwas über das Netz.
  bool steady() const { return settled_ && pendingShift_ == 0.0; }

  // Wie weit das geglättete Mittel noch über dem Sollwert liegt.
  double fillError() const { return smoothFill_ - setpoint_; }

  // Vollständiger Reset bei einem neuen Sender.
  void resetAll() {
    restart();
    integralPpm_ = 0.0;
    currentPpm_ = 0.0;
  }

  // Wird je Audio-Block aufgerufen und liefert das Umrechnungsverhältnis für diesen Block.
  double update(uint32_t fillFrames, uint32_t blockFrames, uint32_t sampleRate) {
    const double dt = static_cast<double>(blockFrames) / sampleRate;
    if (!settled_) {
      // Messphase: echtes Mittel statt Glättung. Die Glättung startet beim Spitzenwert und wäre nach
      // einer Sekunde erst zu 63 % eingeschwungen, der Sollwert läge also zu hoch.
      settleElapsed_ += dt;
      settleSum_ += fillFrames;
      ++settleCount_;
      if (settleElapsed_ < kSettleSeconds) {
        currentPpm_ = integralPpm_;  // bereits gelernte Quarzabweichung gilt weiter
        return 1.0 + currentPpm_ * 1e-6;
      }
      setpoint_ = settleSum_ / settleCount_;
      averageFill_ = setpoint_;
      smoothFill_ = setpoint_;
      settled_ = true;
    }
    // Offene Verschiebung abarbeiten: Mehr lesen senkt den Stand, weniger lesen hebt ihn.
    double shiftPpm = 0.0;
    if (pendingShift_ != 0.0) {
      const bool fast = std::fabs(pendingShift_) > kFastShiftMs * sampleRate / 1000.0;
      const double rate = fast ? kFastShiftPpm : kShiftPpm;
      const double limit = rate * 1e-6 * sampleRate * dt;
      const double step = clamp(pendingShift_, limit);
      setpoint_ += step;
      averageFill_ += step;
      smoothFill_ += step;
      pendingShift_ -= step;
      shiftPpm = step > 0.0 ? -rate : rate;
    }

    averageFill_ += (static_cast<double>(fillFrames) - averageFill_) * dt / kSmoothingSeconds;
    smoothFill_ += (averageFill_ - smoothFill_) * dt / kSmoothingSeconds;  // zweite Stufe, siehe oben

    const double error = smoothFill_ - setpoint_;
    integralPpm_ += kIntegral * error * dt;
    integralPpm_ = clamp(integralPpm_, kMaxIntegralPpm);
    // Verschiebung kommt oben drauf, damit eine schnelle Verschiebung nicht vom Regel-Limit geschluckt wird.
    currentPpm_ = clamp(kProportional * error + integralPpm_, kMaxTotalPpm) + shiftPpm;
    return 1.0 + currentPpm_ * 1e-6;
  }

  double ppm() const { return currentPpm_; }
  double averageFill() const { return averageFill_; }

 private:
  static double clamp(double value, double limit) {
    return value > limit ? limit : (value < -limit ? -limit : value);
  }

  double averageFill_ = 0.0;
  double smoothFill_ = 0.0;  // zweite Glättungsstufe
  double settleSum_ = 0.0;
  uint32_t settleCount_ = 0;
  bool settled_ = false;
  double settleElapsed_ = 0.0;
  double setpoint_ = 0.0;
  double pendingShift_ = 0.0;
  double integralPpm_ = 0.0;
  double currentPpm_ = 0.0;
};

}  // namespace skyaudio
