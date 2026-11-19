// Dynamische Abtastrate: Welche Rate soll ein Sender gerade schicken?
//
// Hi-Res (96 kHz/24 Bit) braucht 4,6 Mbit/s Funk und rund doppelt so viel Rechenzeit wie 48 kHz. Der Empfänger
// sagt jedem Sender deshalb in seiner Rückmeldung (SKYF, Feld maxRate), was gerade sinnvoll ist; der Sender
// rechnet bei Bedarf selbst 2:1 herunter (sauberer Halbband-Filter, ohne Neustart). Gründe für 48 kHz:
//   - Funk schwach (Stufe 2), oder mittel (Stufe 1) und nicht Priorität "Qualität"
//   - mehrere Sender gleichzeitig (Mischen kostet je Spur)
//   - Leiter mehrerer Räume (der Strom geht zusätzlich an jeden Folger hinaus; mit 96 kHz war im Test Kern 0
//     überlastet)
//   - Ton-Task über 75 % ausgelastet
// Herunter sofort, wieder herauf erst nach kRaiseAfterMs ohne Grund: Jeder Wechsel heißt kurz neu puffern.
#pragma once

#include <cstdint>

namespace skyaudio {

class RatePolicy {
 public:
  static constexpr uint32_t kHighRate = 96000;  // Familie 44,1 kHz: Sender nimmt dann 88,2 bzw. 44,1 kHz
  static constexpr uint32_t kLowRate = 48000;
  static constexpr uint32_t kRaiseAfterMs = 20000;
  static constexpr float kMaxAudioLoad = 75.f;

  struct Inputs {
    uint8_t linkLevel = 0;     // 0 gut, 1 mittel, 2 schwach
    uint8_t priority = 1;      // 0 Verbindung, 1 ausgewogen, 2 Qualität
    int activeLanes = 1;       // Spuren mit laufendem Stream
    bool roomLeader = false;   // Leiter mit mindestens einem Folger
    float audioLoad = 0.f;     // Ton-Task in % (geglättet)
  };

  // Liefert die erlaubte Höchstrate für den nächsten Zeitpunkt.
  uint32_t update(const Inputs& in, uint32_t nowMs) {
    const bool lowNeeded = in.linkLevel >= 2 || (in.linkLevel == 1 && in.priority != 2) || in.activeLanes > 1 ||
                           in.roomLeader || in.audioLoad > kMaxAudioLoad;
    if (lowNeeded) {
      current_ = kLowRate;
      lastReasonMs_ = nowMs;
      haveReason_ = true;
    } else if (current_ == kLowRate && (!haveReason_ || nowMs - lastReasonMs_ >= kRaiseAfterMs)) {
      current_ = kHighRate;
    }
    return current_;
  }

  uint32_t current() const { return current_; }

 private:
  uint32_t current_ = kHighRate;
  uint32_t lastReasonMs_ = 0;
  bool haveReason_ = false;
};

}  // namespace skyaudio
