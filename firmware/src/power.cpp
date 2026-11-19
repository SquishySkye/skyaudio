#include "power.h"

#include <driver/rtc_io.h>
#include <esp_sleep.h>

#include "wifi_manager.h"

namespace skyaudio {

namespace {
constexpr uint32_t kIdleToEcoMs = 30000;
constexpr uint32_t kTimerWakeStayMs = 60000;     // nach dem Aufwachen per Zeitgeber: 1 min suchen, dann wieder schlafen
constexpr uint64_t kSleepCheckUs = 120ULL * 1000000;  // alle 2 min aufwachen und nachsehen
constexpr gpio_num_t kWakeButton = GPIO_NUM_0;   // BOOT-Taste, gedrückt = LOW
constexpr uint32_t kEcoCpuMhz = 80;              // reicht für WLAN, Webserver und den ruhenden Audio-Task
constexpr uint32_t kFullCpuMhz = 240;
}  // namespace

void PowerManager::begin() {
  wokeByTimer_ = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
}

void PowerManager::enterEco(WifiManager& wifi) {
  eco_ = true;
  wifi.setEcoRadio(true);
  setCpuFrequencyMhz(kEcoCpuMhz);
}

void PowerManager::leaveEco(WifiManager& wifi) {
  eco_ = false;
  setCpuFrequencyMhz(kFullCpuMhz);  // zuerst: Die Audiokette braucht die volle Rechenleistung
  wifi.setEcoRadio(false);
}

void PowerManager::loop(bool streaming, bool link, bool ecoAllowed, int sleepNoLinkMin, WifiManager& wifi) {
  const uint32_t now = millis();

  // --- Ruhemodus ---
  if (streaming || !ecoAllowed) {
    idleSinceMs_ = 0;
    if (eco_) leaveEco(wifi);
  } else {
    if (idleSinceMs_ == 0) idleSinceMs_ = now;
    if (!eco_ && now - idleSinceMs_ >= kIdleToEcoMs) enterEco(wifi);
  }

  // --- Tiefschlaf ohne jede Verbindung ---
  if (link || streaming || sleepNoLinkMin <= 0) {
    noLinkSinceMs_ = 0;
    wokeByTimer_ = false;  // Verbindung gefunden: ab jetzt wieder die normale Wartezeit
    return;
  }
  if (noLinkSinceMs_ == 0) noLinkSinceMs_ = now;
  const uint32_t limit = wokeByTimer_ ? kTimerWakeStayMs : static_cast<uint32_t>(sleepNoLinkMin) * 60000u;
  if (now - noLinkSinceMs_ < limit) return;

  log_i("Keine Verbindung seit %u s: Tiefschlaf", (now - noLinkSinceMs_) / 1000);
  esp_sleep_enable_timer_wakeup(kSleepCheckUs);
  // Taste hält den Pin im Schlaf nur mit Pull-up im RTC-Bereich sicher auf HIGH.
  rtc_gpio_pullup_en(kWakeButton);
  rtc_gpio_pulldown_dis(kWakeButton);
  esp_sleep_enable_ext0_wakeup(kWakeButton, 0);
  esp_deep_sleep_start();
}

void PowerManager::statusJson(JsonObject root) const {
  root["eco"] = eco_;
  root["cpuMhz"] = getCpuFrequencyMhz();
  root["wokeByTimer"] = wokeByTimer_;
}

}  // namespace skyaudio
