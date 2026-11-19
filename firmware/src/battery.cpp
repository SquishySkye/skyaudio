#include "battery.h"

#include <esp_sleep.h>

#include <cmath>

namespace skyaudio {

namespace {

constexpr float kDividerFactor = 2.0f;      // 2 × 100 kΩ
constexpr int kSamples = 16;
constexpr float kMinPlausible = 2.8f;       // darunter: kein Akku bzw. kein Teiler
constexpr float kMaxPlausible = 4.45f;
constexpr float kMaxSpreadVolts = 0.08f;    // offener Pin streut viel stärker
constexpr float kShutdownVolts = 3.30f;     // tiefer schadet der Zelle; die Schutzschaltung greift erst bei ~2,5 V
constexpr uint32_t kShutdownHoldMs = 30000; // erst nach 30 s darunter, ein Lastspitzen-Einbruch zählt nicht
constexpr uint64_t kSleepCheckUs = 10ULL * 60 * 1000000;  // im Schlaf alle 10 min nachsehen (z. B. wieder geladen)

// Entladekurve einer typischen LiPo-Zelle unter leichter Last (Volt → Prozent).
struct CurvePoint {
  float volts;
  uint8_t percent;
};
constexpr CurvePoint kCurve[] = {{4.20f, 100}, {4.10f, 90}, {4.00f, 80}, {3.92f, 70}, {3.86f, 60}, {3.82f, 50},
                                 {3.79f, 40},  {3.76f, 30}, {3.73f, 20}, {3.69f, 10}, {3.60f, 5},  {3.30f, 0}};

uint8_t percentFor(float volts) {
  if (volts >= kCurve[0].volts) return 100;
  for (size_t i = 1; i < sizeof(kCurve) / sizeof(kCurve[0]); ++i) {
    if (volts >= kCurve[i].volts) {
      const float span = kCurve[i - 1].volts - kCurve[i].volts;
      const float t = (volts - kCurve[i].volts) / span;
      return static_cast<uint8_t>(kCurve[i].percent + t * (kCurve[i - 1].percent - kCurve[i].percent) + 0.5f);
    }
  }
  return 0;
}

}  // namespace

void Battery::begin(int pin) {
  pin_ = pin;
  if (pin_ < 0) return;
  analogSetPinAttenuation(pin_, ADC_11db);  // Messbereich bis ~3,1 V
}

void Battery::loop() {
  if (pin_ < 0 || millis() - lastMeasureMs_ < 2000) return;
  lastMeasureMs_ = millis();

  float sum = 0.f, minV = 10.f, maxV = 0.f;
  for (int i = 0; i < kSamples; ++i) {
    const float v = analogReadMilliVolts(pin_) / 1000.f * kDividerFactor;
    sum += v;
    minV = std::min(minV, v);
    maxV = std::max(maxV, v);
  }
  const float volts = sum / kSamples;
  const bool plausible = volts >= kMinPlausible && volts <= kMaxPlausible && (maxV - minV) <= kMaxSpreadVolts;
  if (!plausible) {
    present_ = false;
    lowSinceMs_ = 0;
    return;
  }
  // Glätten: Die Spannung sackt bei jedem WLAN-Sendestoß kurz ab.
  volts_ = present_ ? volts_ + 0.2f * (volts - volts_) : volts;
  present_ = true;
  percent_ = percentFor(volts_);

  if (volts_ < kShutdownVolts) {
    if (lowSinceMs_ == 0) lowSinceMs_ = millis();
    if (millis() - lowSinceMs_ > kShutdownHoldMs) {
      log_w("Akku leer (%.2f V): Tiefschlaf", volts_);
      esp_sleep_enable_timer_wakeup(kSleepCheckUs);
      esp_deep_sleep_start();
    }
  } else {
    lowSinceMs_ = 0;
  }
}

void Battery::statusJson(JsonObject root) const {
  root["present"] = present_;
  if (!present_) return;
  root["volts"] = std::round(volts_ * 100.f) / 100.f;
  root["percent"] = percent_;
  // Am USB lädt der XIAO den Akku; die Spannung steht dann bei ~4,2 V. Unterscheiden lässt sich das hier nicht.
  root["fullOrCharging"] = volts_ >= 4.15f;
}

}  // namespace skyaudio
