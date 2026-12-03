#include "power.h"

#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <Preferences.h>

#include <cstring>

#include "wifi_manager.h"

namespace skyaudio {

namespace {
constexpr uint32_t kIdleToEcoMs = 30000;
// Wachfenster nach dem Aufwachen per Zeitgeber: nach der WLAN-Anmeldung so lange lauschen (Sender fragen alle 2 s
// nach und schicken dann Ton), höchstens aber kWindowMaxMs, falls der Router nicht antwortet.
// 3 s reichen: Sender schicken laufend Ton (und alle 2 s ein Hello), das erste Paket kommt Millisekunden nach der
// Anmeldung. Vorher 5 s; jede Sekunde wach kostet mit Funk rund 100 mA.
constexpr uint32_t kWindowAfterLinkMs = 3000;
constexpr uint32_t kWindowMaxMs = 12000;
// Weckabstand wächst mit der Ruhe: erste halbe Stunde alle 30 s, dann jede Minute, nach 1,5 h alle 2 min. Über
// Nacht sind das ~5 statt ~16 % der Zeit wach. Wer danach Musik startet, wartet schlimmstenfalls 2 min (oder
// drückt die BOOT-Taste).
uint64_t sleepIntervalUs(uint32_t quietCycles) {
  if (quietCycles < 60) return 30ULL * 1000000;   // 60 × 30 s = 30 min
  if (quietCycles < 120) return 60ULL * 1000000;  // + 60 × 1 min = 1,5 h
  return 120ULL * 1000000;
}

// Schlafprotokoll im RTC-Speicher: übersteht den Tiefschlaf (nicht aber einen leeren Akku). Damit lässt sich
// am Morgen sehen, wie oft und wie lange der ESP nachts wach war und was ihn wach gehalten hat.
RTC_DATA_ATTR uint32_t rtcQuietCycles = 0;   // Weckvorgänge in Folge ohne jemanden
RTC_DATA_ATTR uint32_t rtcWakes = 0;         // Weckvorgänge seit dem Einschalten
RTC_DATA_ATTR uint32_t rtcAwakeMs = 0;       // Summe der Wachzeit dieser Weckvorgänge
RTC_DATA_ATTR uint32_t rtcSleptS = 0;        // Summe der geplanten Schlafzeit
RTC_DATA_ATTR uint32_t rtcKeptAwake = 0;     // so oft hielt jemand den ESP nach dem Wecken wach
RTC_DATA_ATTR char rtcLastReason[24] = "";   // was ihn zuletzt wach gehalten hat

// Der RTC-Speicher geht mit leerem Akku verloren. Darum wird das Protokoll gelegentlich in den Flash (NVS)
// geschrieben (jeder 10. Schlaf, ~alle 5–20 min) und nach dem nächsten Einschalten als "previousLog" gezeigt:
// So lässt sich nachlesen, wie lange er durchhielt und was ihn wach hielt. Wenige Dutzend Schreibvorgänge am Tag
// schaden dem Flash nicht.
struct StoredLog {
  uint32_t wakes, awakeS, sleptS, keptAwake, quietCycles;
  char lastReason[24];
};

void saveLog() {
  StoredLog log = {rtcWakes, rtcAwakeMs / 1000, rtcSleptS, rtcKeptAwake, rtcQuietCycles, {}};
  memcpy(log.lastReason, rtcLastReason, sizeof(log.lastReason));
  Preferences preferences;
  if (preferences.begin("sleeplog", false)) {
    preferences.putBytes("cur", &log, sizeof(log));
    preferences.end();
  }
}

StoredLog previousLog = {};
bool havePreviousLog = false;
constexpr gpio_num_t kWakeButton = GPIO_NUM_0;   // BOOT-Taste, gedrückt = LOW
constexpr uint32_t kEcoCpuMhz = 80;              // reicht für WLAN, Webserver und den ruhenden Audio-Task
constexpr uint32_t kFullCpuMhz = 240;
}  // namespace

void PowerManager::begin() {
  wokeByTimer_ = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
  if (wokeByTimer_) {
    ++rtcWakes;
  } else if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_UNDEFINED) {
    // Echter Neustart (Strom an, Update): das zuletzt gespeicherte Protokoll aufheben, dann von vorn beginnen
    Preferences preferences;
    if (preferences.begin("sleeplog", true)) {
      havePreviousLog = preferences.getBytes("cur", &previousLog, sizeof(previousLog)) == sizeof(previousLog);
      preferences.end();
    }
    rtcQuietCycles = rtcWakes = rtcAwakeMs = rtcSleptS = rtcKeptAwake = 0;
    rtcLastReason[0] = 0;
  }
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

void PowerManager::loop(bool streaming, bool engaged, bool ecoAllowed, int sleepNoLinkMin, WifiManager& wifi,
                        const char* reason) {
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
    if (wokeByTimer_) {
      ++rtcKeptAwake;  // geweckt und jemand war da
      rtcAwakeMs += now;
    }
    if (reason != nullptr && strncmp(rtcLastReason, reason, sizeof(rtcLastReason)) != 0) {
      strncpy(rtcLastReason, reason, sizeof(rtcLastReason) - 1);
      rtcLastReason[sizeof(rtcLastReason) - 1] = 0;
      if (wokeByTimer_) saveLog();  // nach dem Wecken wach gehalten: das ist der interessante Fall
    }
    rtcQuietCycles = 0;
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

  const uint64_t intervalUs = sleepIntervalUs(rtcQuietCycles);
  log_i("Niemand dabei seit %u s: Tiefschlaf für %u s", (now - noLinkSinceMs_) / 1000,
        static_cast<unsigned>(intervalUs / 1000000));
  if (wokeByTimer_) rtcAwakeMs += now;  // Wachzeit dieses Fensters (millis zählt ab dem Aufwachen)
  ++rtcQuietCycles;
  rtcSleptS += static_cast<uint32_t>(intervalUs / 1000000);
  if (rtcQuietCycles % 10 == 1) saveLog();
  esp_sleep_enable_timer_wakeup(intervalUs);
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
  // Schlafprotokoll seit dem letzten Einschalten (siehe rtcWakes)
  JsonObject log = root["sleepLog"].to<JsonObject>();
  log["wakes"] = rtcWakes;
  log["awakeS"] = rtcAwakeMs / 1000;
  log["sleptS"] = rtcSleptS;
  log["keptAwake"] = rtcKeptAwake;
  log["lastReason"] = rtcLastReason;
  log["quietCycles"] = rtcQuietCycles;
  log["nextIntervalS"] = static_cast<uint32_t>(sleepIntervalUs(rtcQuietCycles) / 1000000);
  if (havePreviousLog) {
    // Stand vor dem letzten Einschalten (z. B. bis der Akku leer war)
    JsonObject previous = root["previousLog"].to<JsonObject>();
    previous["wakes"] = previousLog.wakes;
    previous["awakeS"] = previousLog.awakeS;
    previous["sleptS"] = previousLog.sleptS;
    previous["keptAwake"] = previousLog.keptAwake;
    previous["quietCycles"] = previousLog.quietCycles;
    previous["lastReason"] = previousLog.lastReason;
  }
}

}  // namespace skyaudio
