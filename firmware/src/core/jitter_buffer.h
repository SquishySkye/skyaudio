// Jitter-Puffer: nimmt UDP-Pakete in beliebiger Reihenfolge an und gibt Frames gleichmäßig aus.
//
// Jeder Frame hat dank frameIndex einen festen Platz im Ring. Dadurch sind vertauschte und doppelte
// Pakete automatisch kein Problem, und eine Lücke bleibt als Lücke erkennbar.
// Ein leerer Platz ist durch den Sonderwert kEmpty im linken Kanal markiert; so braucht die Erkennung
// verlorener Frames keinen zusätzlichen Speicher.
//
// Threading: genau ein Schreiber (Netzwerk-Task) und ein Leser (Audio-Task). Beide arbeiten im
// Normalbetrieb mindestens die Ziel-Latenz voneinander entfernt, berühren also nicht denselben Platz.
// clear() darf nur laufen, während der Schreiber pausiert (siehe Handshake in AudioCore).
#pragma once

#include <atomic>
#include <cstdint>

#include "protocol.h"

namespace skyaudio {

struct StereoFrame {
  int32_t left;
  int32_t right;
};

class JitterBuffer {
 public:
  static constexpr int32_t kEmpty = INT32_MIN;

  enum class WriteResult {
    Stored,    // mindestens ein Frame wurde abgelegt
    TooLate,   // Paket liegt komplett hinter der Leseposition
    TooFar,    // Paket liegt außerhalb des Rings: Der Stream ist gesprungen
  };

  // storage muss capacity Frames groß sein; capacity muss eine Zweierpotenz sein.
  void init(StereoFrame* storage, uint32_t capacity);

  // Leert den Ring und setzt Lese- und Schreibposition auf startIndex.
  void clear(uint32_t startIndex);

  WriteResult write(uint32_t frameIndex, const uint8_t* pcm, uint32_t frames, SampleFormat format,
                    uint8_t channels);

  // Entnimmt den Frame an der Leseposition. false = dieser Frame fehlt (Paket verloren).
  // Im Header (inline): Läuft für jeden Frame aus dem Resampler heraus. Als eigene Funktion in der .cpp lag sie
  // im Flash und wurde nie eingebettet; auf dem ESP kostete das spürbar Rechenzeit (Messfassung, audioUs).
  bool take(StereoFrame& frame) {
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

  // Überspringt Frames bis zur Position newRead und gibt ihre Plätze wieder frei.
  void skipTo(uint32_t newRead);

  // Rückt die Leseposition bis zum ersten vorhandenen Frame vor. Beim Puffern zählt so nur, was wirklich
  // angekommen ist: Beim Sitzungswechsel verworfene Pakete würden sonst als Lücke mitgezählt.
  void skipLeadingGap();

  uint32_t capacity() const { return capacity_; }

  // Fehlt in [start, start + frames) noch mindestens ein Frame, der nicht schon gespielt ist?
  bool missingAny(uint32_t start, uint32_t frames) const;
  uint32_t readPosition() const { return read_.load(std::memory_order_relaxed); }
  uint32_t writeHigh() const { return writeHigh_.load(std::memory_order_acquire); }

  // Frames zwischen Leseposition und dem neuesten geschriebenen Frame (kann bei Lücken mehr sein,
  // als wirklich vorhanden ist). Negative Differenzen werden zu 0.
  uint32_t fill() const {
    const int32_t diff = static_cast<int32_t>(writeHigh() - readPosition());
    return diff > 0 ? static_cast<uint32_t>(diff) : 0;
  }

 private:
  StereoFrame* ring_ = nullptr;
  uint32_t capacity_ = 0;
  uint32_t mask_ = 0;
  std::atomic<uint32_t> read_{0};       // nur der Leser schreibt
  std::atomic<uint32_t> writeHigh_{0};  // nur der Schreiber schreibt (außer in clear)
};

}  // namespace skyaudio
