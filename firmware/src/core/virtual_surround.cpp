#include "virtual_surround.h"

#include "hot_path.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace skyaudio {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kHeadRadius = 0.0875f;  // m, Durchschnittskopf
constexpr float kSoundSpeed = 343.f;    // m/s

// Lage der virtuellen Lautsprecher nach ITU-R BS.775 (7.1), Winkel in Grad, positiv = links.
// gain: Pegel des Kanals im Upmix; shade: wie stark hohe Töne von hinten gedämpft werden (Ohrmuschel).
struct SpeakerSpec {
  float azimuth;
  float shade;
};
constexpr SpeakerSpec kLayout[VirtualSurround::kSpeakers] = {
    {30.f, 0.f},     // FL
    {-30.f, 0.f},    // FR
    {0.f, 0.f},      // C
    {100.f, 0.3f},   // SL
    {-100.f, 0.3f},  // SR
    {150.f, 0.6f},   // BL
    {-150.f, 0.6f},  // BR
};
enum { kFL, kFR, kC, kSL, kSR, kBL, kBR };

// Upmix-Pegel. Mittensignal M geht zu 70 % in die Fronts und zu 60 % in den Center, Seitensignal S in den Raum.
constexpr float kFrontCenterCut = 0.3f;
constexpr float kCenterGain = 0.6f;
constexpr float kSideGain = 0.5f;
constexpr float kBackGain = 0.35f;

// Zeitversatz der Raumkanäle in ms. Je Seite anders, damit SL/SR und BL/BR nicht gleich klingen.
constexpr float kAmbienceDelayMs[4] = {11.f, 13.f, 17.f, 19.f};  // SL SR BL BR
constexpr float kAmbienceCutoffHz = 7000.f;  // wie die Surroundkanäle bei Pro Logic
constexpr float kShadeCutoffHz = 5000.f;

// Hall: Leitungslängen teilerfremd, damit sich keine Resonanzen stapeln. Nachhallzeit eines kleinen Raums.
constexpr float kRoomLineMs[4] = {23.3f, 29.1f, 34.7f, 41.3f};
constexpr float kRoomRt60S = 0.35f;
constexpr float kRoomDampHz = 5000.f;  // Wände schlucken Höhen
constexpr float kRoomSend = 0.25f;

// Ausgangspegel: Ein mittiges Vollaussteuerungssignal kommt an jedem Ohr über drei Lautsprecher an.
// Dieser Wert hält den Pegel etwa gleich laut wie ohne Raumklang; Spitzen fängt der Limiter danach.
constexpr float kOutputGain = 0.5f;

// Diffusfeld-Ausgleich: Im Mittel über alle Lautsprecher kommen die Höhen etwa 5 dB leiser an als der Bass
// (bei Bass addieren sich alle Wege, in den Höhen schattet der Kopf ab). Ein Kuhschwanz ab 2 kHz hebt sie an.
constexpr float kTiltHz = 2000.f;
constexpr float kTiltGain = 0.78f;  // 10^(5/20) - 1

constexpr float kMixSeconds = 0.02f;

float onePoleCoeff(float cutoffHz, float sampleRate) {
  return 1.f - std::exp(-2.f * kPi * cutoffHz / sampleRate);
}

// Winkel zwischen Schallrichtung und Ohrachse, 0..180°.
float incidenceDeg(float sourceDeg, float earDeg) {
  float diff = std::fmod(sourceDeg - earDeg + 540.f, 360.f) - 180.f;
  return std::fabs(diff);
}

}  // namespace

void VirtualSurround::configure(uint32_t sampleRate, float room) {
  room_ = std::clamp(room, 0.f, 1.f);
  if (sampleRate == sampleRate_) return;  // nur der Hallanteil hat sich geändert
  sampleRate_ = sampleRate;
  const float fs = static_cast<float>(sampleRate);

  // Kopfschatten nach Brown & Duda: H(s) = (1 + α·s/2ω0) / (1 + s/2ω0), ω0 = c/a.
  // α = 2 (Schall von vorn aufs Ohr, +6 dB in den Höhen) bis 0,1 (Ohr im Schatten, −20 dB).
  const float omega0 = kSoundSpeed / kHeadRadius;
  const float tau = 1.f / (2.f * omega0);
  const float k = 2.f * fs;  // bilineare Transformation
  const float headDelay = kHeadRadius / kSoundSpeed * fs;  // a/c in Frames

  for (int s = 0; s < kSpeakers; ++s) {
    shade_[s] = kLayout[s].shade;
    for (int ear = 0; ear < 2; ++ear) {
      const float theta = incidenceDeg(kLayout[s].azimuth, ear == 0 ? 90.f : -90.f);
      const float alpha = 1.05f + 0.95f * std::cos(theta / 150.f * kPi);
      const float a0 = 1.f + tau * k;
      EarPath& path = paths_[s][ear];
      path.b0 = (1.f + alpha * tau * k) / a0;
      path.b1 = (1.f - alpha * tau * k) / a0;
      path.a1 = (1.f - tau * k) / a0;
      // Laufzeit um den Kopf herum (Woodworth): bis 90° gerade, dahinter um die Kugel.
      const float radians = theta * kPi / 180.f;
      const float delay = radians < kPi / 2 ? headDelay * (1.f - std::cos(radians)) : headDelay * (radians - kPi / 2 + 1.f);
      // Lesen bei writePos − delay: zwischen den Frames (writePos − n − 1) und (writePos − n) interpolieren.
      const float whole = std::ceil(delay);
      path.delayFrames = static_cast<uint32_t>(whole);
      path.delayFrac = whole - delay;  // Gewicht des neueren Frames
    }
  }
  speakerGain_[kFL] = speakerGain_[kFR] = 1.f;
  speakerGain_[kC] = kCenterGain;
  speakerGain_[kSL] = speakerGain_[kSR] = kSideGain;
  speakerGain_[kBL] = speakerGain_[kBR] = kBackGain;

  shadeCoeff_ = onePoleCoeff(kShadeCutoffHz, fs);
  ambienceCoeff_ = onePoleCoeff(kAmbienceCutoffHz, fs);
  for (int i = 0; i < 4; ++i) {
    ambienceTap_[i] = std::min<uint32_t>(static_cast<uint32_t>(kAmbienceDelayMs[i] * fs / 1000.f), kAmbienceRing - 1);
  }

  roomDampCoeff_ = onePoleCoeff(kRoomDampHz, fs);
  tiltCoeff_ = onePoleCoeff(kTiltHz, fs);
  for (int i = 0; i < kRoomLines; ++i) {
    roomLength_[i] = std::min<uint32_t>(static_cast<uint32_t>(kRoomLineMs[i] * fs / 1000.f), kRoomRing - 1);
    // Pro Umlauf so viel leiser, dass nach RT60 Sekunden −60 dB erreicht sind.
    roomFeedback_[i] = std::pow(10.f, -3.f * (static_cast<float>(roomLength_[i]) / fs) / kRoomRt60S);
  }

  mixStep_ = 1.f / (kMixSeconds * fs);
  reset();
}

void VirtualSurround::reset() {
  std::memset(itd_, 0, sizeof(itd_));
  std::memset(ambience_, 0, sizeof(ambience_));
  std::memset(roomLine_, 0, sizeof(roomLine_));
  std::memset(shadeState_, 0, sizeof(shadeState_));
  std::memset(roomDamp_, 0, sizeof(roomDamp_));
  for (auto& speaker : paths_) {
    for (auto& path : speaker) path.x1 = path.y1 = 0.f;
  }
  ambienceLow_ = 0.f;
  tiltLow_[0] = tiltLow_[1] = 0.f;
  itdPos_ = ambiencePos_ = roomPos_ = 0;
}

// Ein Lautsprecher an einem Ohr: verzögert lesen (linear interpoliert) und durch den Kopfschatten filtern.
inline float VirtualSurround::renderEar(int speaker, int ear, uint32_t writePos) {
  EarPath& path = paths_[speaker][ear];
  const float* line = itd_[speaker];
  const uint32_t older = (writePos - path.delayFrames) & (kItdRing - 1);
  const float x = line[older] + path.delayFrac * (line[(older + 1) & (kItdRing - 1)] - line[older]);
  const float y = path.b0 * x + path.b1 * path.x1 - path.a1 * path.y1;
  path.x1 = x;
  path.y1 = y;
  return y;
}

SKYAUDIO_HOT void VirtualSurround::process(float* samples, uint32_t frames, bool enabled) {
  if (sampleRate_ == 0) return;
  if (!enabled && mix_ <= 0.f) return;

  for (uint32_t n = 0; n < frames; ++n) {
    mix_ = enabled ? std::min(1.f, mix_ + mixStep_) : std::max(0.f, mix_ - mixStep_);
    const float left = samples[2 * n];
    const float right = samples[2 * n + 1];

    // --- Upmix ---
    const float mid = 0.5f * (left + right);
    const float side = 0.5f * (left - right);
    ambienceLow_ += ambienceCoeff_ * (side - ambienceLow_);
    ambience_[ambiencePos_] = ambienceLow_;
    const auto tap = [&](int i) { return ambience_[(ambiencePos_ - ambienceTap_[i]) & (kAmbienceRing - 1)]; };

    float feed[kSpeakers];
    feed[kFL] = left - kFrontCenterCut * mid;
    feed[kFR] = right - kFrontCenterCut * mid;
    feed[kC] = mid;
    // Gegenphasig links/rechts: Mittiges (L = R) erzeugt keinen Raumanteil, breite Aufnahmen schon.
    feed[kSL] = tap(0);
    feed[kSR] = -tap(1);
    feed[kBL] = tap(2);
    feed[kBR] = -tap(3);
    ambiencePos_ = (ambiencePos_ + 1) & (kAmbienceRing - 1);

    // --- Lautsprecher in die Laufzeit-Leitungen schreiben (mit Höhendämpfung für hinten) ---
    float roomInput = 0.f;
    for (int s = 0; s < kSpeakers; ++s) {
      float value = feed[s] * speakerGain_[s];
      if (shade_[s] > 0.f) {
        shadeState_[s] += shadeCoeff_ * (value - shadeState_[s]);
        value += shade_[s] * (shadeState_[s] - value);
      }
      itd_[s][itdPos_] = value;
      roomInput += value;
    }

    float earLeft = 0.f;
    float earRight = 0.f;
    for (int s = 0; s < kSpeakers; ++s) {
      earLeft += renderEar(s, 0, itdPos_);
      earRight += renderEar(s, 1, itdPos_);
    }
    itdPos_ = (itdPos_ + 1) & (kItdRing - 1);

    // --- Raumhall: vier Leitungen, Hadamard-Matrix verteilt jede auf alle ---
    if (room_ > 0.f) {
      float out[kRoomLines];
      for (int i = 0; i < kRoomLines; ++i) {
        const float delayed = roomLine_[i][(roomPos_ - roomLength_[i]) & (kRoomRing - 1)];
        roomDamp_[i] += roomDampCoeff_ * (delayed - roomDamp_[i]);
        out[i] = roomDamp_[i];
      }
      const float h0 = 0.5f * (out[0] + out[1] + out[2] + out[3]);
      const float h1 = 0.5f * (out[0] - out[1] + out[2] - out[3]);
      const float h2 = 0.5f * (out[0] + out[1] - out[2] - out[3]);
      const float h3 = 0.5f * (out[0] - out[1] - out[2] + out[3]);
      const float send = roomInput * kRoomSend;
      roomLine_[0][roomPos_] = send + h0 * roomFeedback_[0];
      roomLine_[1][roomPos_] = send + h1 * roomFeedback_[1];
      roomLine_[2][roomPos_] = send + h2 * roomFeedback_[2];
      roomLine_[3][roomPos_] = send + h3 * roomFeedback_[3];
      roomPos_ = (roomPos_ + 1) & (kRoomRing - 1);
      // Links und rechts aus verschiedenen Leitungen: Der Hall ist zwischen den Ohren unkorreliert.
      earLeft += room_ * (out[0] + out[2]);
      earRight += room_ * (out[1] + out[3]);
    }

    // Höhen anheben: x + g·(x − Tiefpass(x)), der Bass bleibt dabei unverändert.
    tiltLow_[0] += tiltCoeff_ * (earLeft - tiltLow_[0]);
    tiltLow_[1] += tiltCoeff_ * (earRight - tiltLow_[1]);
    const float wetLeft = (earLeft + kTiltGain * (earLeft - tiltLow_[0])) * kOutputGain;
    const float wetRight = (earRight + kTiltGain * (earRight - tiltLow_[1])) * kOutputGain;
    samples[2 * n] = left + mix_ * (wetLeft - left);
    samples[2 * n + 1] = right + mix_ * (wetRight - right);
  }

  if (mix_ <= 0.f) reset();  // ganz ausgeblendet: beim nächsten Einschalten ohne alten Hall starten
}

}  // namespace skyaudio
