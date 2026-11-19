#include "power.h"

#include <driver/rtc_io.h>
#include <esp_sleep.h>

#include "wifi_manager.h"

namespace skyaudio {

namespace {
constexpr uint32_t kIdleToEcoMs = 30000;
// Wachfenster nach dem Aufwachen per Zeitgeber: nach der WLAN-Anmeldung so lange lauschen (Sender fragen alle 2 s
// nach und schicken dann Ton), höchstens aber kWindowMaxMs, falls der Router nicht antwortet.
constexpr uint32_t kWindowAfterLinkMs = 5000;
constexpr uint32_t kWindowMaxMs = 15000;
constexpr uint64_t kSleepCheckUs = 30ULL * 1000000;  // alle 30 s kurz aufwachen und nachsehen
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

void PowerManager::loop(bool streaming, bool engaged, bool ecoAllowed, int sleepNoLinkMin, WifiManager& wifi) {
  const uint32_t now = millis();

  // --- Ruhemodus ---
  if (streaming || !ecoAllowed) {
    idleSinceMs_ = 0;
    if (eco_) leaveEco(wifi);
  } else {
    if (idleSinceMs_ == 0) idleSinceMs_ = now;
    if (!eco_ && now - idleSinceMs_ >= kIdleToEcoMs) enterEco(wifi);
  }

  // --- Tiefschlaf, wenn niemand dabei ist ---
  if (engaged || streaming || sleepNoLinkMin <= 0) {
    noLinkSinceMs_ = 0;
    wokeByTimer_ = false;  // Jemand ist da: ab jetzt wieder die normale Wartezeit
    return;
  }
  if (noLinkSinceMs_ == 0) noLinkSinceMs_ = now;
  if (wokeByTimer_) {
    // Kurzes Wachfenster: erst die Anmeldung abwarten, dann ein paar Sekunden lauschen.
    if (wifi.hasLink()) {
      if (linkUpSinceMs_ == 0) linkUpSinceMs_ = now;
      if (now - linkUpSinceMs_ < kWindowAfterLinkMs) return;
    } else if (now - noLinkSinceMs_ < kWindowMaxMs) {
      return;
    }
  } else if (now - noLinkSinceMs_ < static_cast<uint32_t>(sleepNoLinkMin) * 60000u) {
    return;
  }

  log_i("Niemand dabei seit %u s: Tiefschlaf", (now - noLinkSinceMs_) / 1000);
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
