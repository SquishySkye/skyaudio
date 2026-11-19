#include "safe_mode.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_ota_ops.h>
#include <esp_system.h>

// Arduino bestätigt eine neue Firmware sonst sofort beim Start. Mit true übernimmt SafeMode::loop() das,
// und zwar erst, wenn sie eine Weile stabil lief. Bis dahin bleibt der Rollback scharf.
extern "C" bool verifyRollbackLater() { return true; }

namespace skyaudio {

namespace {

constexpr uint32_t kMagic = 0x53414645;  // "SAFE": erkennt, ob der RTC-Speicher gültige Werte hält

// Überlebt Software-Neustarts und Abstürze, nicht aber Stromlos. Nach dem Einstecken beginnt also alles neu.
RTC_NOINIT_ATTR uint32_t rtcMagic;
RTC_NOINIT_ATTR uint32_t rtcCrashes;

bool safeActive = false;
bool confirmed = false;

bool wasCrash(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_BROWNOUT:  // Unterspannung beim Start: Ohne Audio braucht das Gerät weniger Strom
      return true;
    default:
      return false;
  }
}

}  // namespace

void SafeMode::begin() {
  if (rtcMagic != kMagic) {
    rtcMagic = kMagic;
    rtcCrashes = 0;
  }
  if (wasCrash(esp_reset_reason())) {
    ++rtcCrashes;
  } else {
    rtcCrashes = 0;  // gewollter Neustart (Einstellungen, Update) oder frisch eingesteckt
  }
  safeActive = rtcCrashes >= kCrashLimit;
  if (safeActive) {
    Serial.printf("Abgesicherter Modus: %u Abstürze in Folge, Audio bleibt aus\n", static_cast<unsigned>(rtcCrashes));
  }
}

void SafeMode::loop() {
  if (confirmed || millis() < kStableMs) return;
  confirmed = true;
  // Stabil gelaufen: Firmware gilt als gut. Im abgesicherten Modus aber nicht, denn dort lief Audio gar nicht.
  if (!safeActive) {
    esp_ota_mark_app_valid_cancel_rollback();
    rtcCrashes = 0;
  }
}

bool SafeMode::active() { return safeActive; }
uint32_t SafeMode::crashCount() { return rtcCrashes; }

}  // namespace skyaudio
