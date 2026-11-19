// Virtueller 7.1-Raumklang für Kopfhörer: Stereo wird auf sieben virtuelle Lautsprecher verteilt und jeder
// davon so gefiltert, wie ein echter Lautsprecher an dieser Stelle an beiden Ohren ankäme.
//
//   L/R ─► Upmix (FL FR C SL SR BL BR) ─► je Lautsprecher und Ohr: Laufzeit + Kopfschatten ─► Summe ─┐
//                └─────────────────────► kleiner Raumhall (FDN) ─────────────────────────────────────┴► L/R
//
// Kopfmodell nach Brown & Duda (1998, "A structural model for binaural sound synthesis"): Kugelkopf mit
// Laufzeitunterschied (ITD) und einem Filter erster Ordnung für die Abschattung hoher Töne (ILD). Das kostet
// je Lautsprecher und Ohr nur eine Verzögerung und einen Filter erster Ordnung, also wenige Prozent eines
// ESP32-S3-Kerns. Messdaten-HRTFs (FIR mit Hunderten Taps) wären genauer, aber rund 20-mal teurer.
//
// Plattformunabhängig wie der übrige Kern, damit die Host-Tests genau diesen Code prüfen.
#pragma once

#include <cstdint>

namespace skyaudio {

class VirtualSurround {
 public:
  static constexpr int kSpeakers = 7;  // FL FR C SL SR BL BR (der Bass bleibt in den Frontkanälen)

  // room: 0..1, Anteil des Raumhalls. Etwas Hall lässt den Klang "vor dem Kopf" statt im Kopf erscheinen.
  void configure(uint32_t sampleRate, float room);

  void reset();

  // Verarbeitet verschachtelte Stereo-Frames im Puffer. enabled blendet in ~20 ms ein bzw. aus, damit das
  // Umschalten nicht knackt. Ausgeschaltet und ausgeblendet kostet der Aufruf nichts.
  void process(float* samples, uint32_t frames, bool enabled);

  bool active() const { return mix_ > 0.f; }

 private:
  // ITD höchstens ~0,66 ms = 32 Frames bei 48 kHz; 64 lässt Platz für die Interpolation.
  static constexpr uint32_t kItdRing = 64;
  // Verzögerung der Raumkanäle (Haas-Effekt): bis 19 ms bei 48 kHz = 912 Frames.
  static constexpr uint32_t kAmbienceRing = 1024;
  static constexpr int kRoomLines = 4;
  static constexpr uint32_t kRoomRing = 2048;  // längste Hall-Leitung 41,3 ms = 1983 Frames bei 48 kHz

  struct EarPath {
    // Laufzeit in Frames, einmal in configure() zerlegt: ganzzahliger Teil + Bruchteil für die Interpolation.
    // Pro Sample neu gerechnet (floor, float→int) kostete das auf dem ESP ein Vielfaches des Filters selbst.
    uint32_t delayFrames = 0;
    float delayFrac = 0.f;
    float b0 = 1.f, b1 = 0.f, a1 = 0.f;  // Kopfschatten, Filter erster Ordnung
    float x1 = 0.f, y1 = 0.f;
  };

  inline float renderEar(int speaker, int ear, uint32_t writePos);

  uint32_t sampleRate_ = 0;
  float room_ = 0.3f;
  float mix_ = 0.f;          // 0 = nur trocken, 1 = nur Raumklang
  float mixStep_ = 0.f;

  // Je Lautsprecher: Pegel, Dämpfung hoher Töne für hinten (Ohrmuschel-Schatten), Verlauf für die ITD.
  float speakerGain_[kSpeakers] = {};
  float shade_[kSpeakers] = {};
  float shadeState_[kSpeakers] = {};
  float shadeCoeff_ = 0.f;
  float itd_[kSpeakers][kItdRing] = {};
  uint32_t itdPos_ = 0;
  EarPath paths_[kSpeakers][2];

  // Raumanteil des Upmix: tiefpassgefiltertes Seitensignal, zeitversetzt auf Seiten- und Rücklautsprecher.
  float ambience_[kAmbienceRing] = {};
  uint32_t ambiencePos_ = 0;
  float ambienceLow_ = 0.f;
  float ambienceCoeff_ = 0.f;
  uint32_t ambienceTap_[4] = {};

  // Raumhall: Feedback-Delay-Netz mit vier Leitungen und Hadamard-Mischung.
  float roomLine_[kRoomLines][kRoomRing] = {};
  uint32_t roomLength_[kRoomLines] = {};
  uint32_t roomPos_ = 0;
  float roomFeedback_[kRoomLines] = {};
  float roomDamp_[kRoomLines] = {};
  float roomDampCoeff_ = 0.f;

  // Ausgleich am Ausgang: Kopfschatten und Kammfilter durch die Laufzeiten machen den Klang dumpfer.
  float tiltLow_[2] = {};
  float tiltCoeff_ = 0.f;
};

}  // namespace skyaudio
