#include "power.h"

#include <driver/rtc_io.h>
#include <esp_sleep.h>
#ifdef SKYAUDIO_LIGHT_SLEEP
#include <esp_pm.h>
#include <cstdio>
#endif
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
// 1,5 s: Ein spielender Sender schickt alle 2,5 ms ein Paket, das kommt praktisch sofort. Vorher 3 s.
constexpr uint32_t kWindowAfterLinkMs = 1500;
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
RTC_DATA_ATTR uint32_t rtcLinkMsSum = 0;     // Summe der Zeit vom Aufwachen bis zur WLAN-Anmeldung
RTC_DATA_ATTR uint32_t rtcLinkCount = 0;     // so oft kam die Anmeldung zustande (für den Mittelwert)
RTC_DATA_ATTR uint32_t rtcSetupMsSum = 0;    // Summe: Aufwachen bis setup() beginnt
RTC_DATA_ATTR uint32_t rtcWifiStartMsSum = 0;  // Summe: Aufwachen bis das WLAN gestartet wird
RTC_DATA_ATTR uint32_t rtcAssocMsSum = 0;    // Summe: Aufwachen bis die Anmeldung am Router steht (vor der IP)
RTC_DATA_ATTR uint32_t rtcFailSum = 0;       // Summe der Trennungen/Fehlversuche vor der Anmeldung
RTC_DATA_ATTR uint8_t rtcLastAuth = 0;       // zuletzt ausgehandeltes Verfahren (wifi_auth_mode_t)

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

SleepPins sleepPins;

#ifdef SKYAUDIO_LIGHT_SLEEP
// Leichtschlaf-Firmware: Solange einer dieser Sperren gehalten wird, läuft der Prozessor voll und schläft nicht.
// Ruhemodus = beide frei: Der Leerlauf schläft dann automatisch (Funk bleibt im WLAN angemeldet und wacht zu den
// Beacons des Routers auf; ein ankommendes Paket weckt den ESP in Millisekunden).
esp_pm_lock_handle_t awakeLock = nullptr;  // ESP_PM_NO_LIGHT_SLEEP
esp_pm_lock_handle_t cpuLock = nullptr;    // ESP_PM_CPU_FREQ_MAX
constexpr int kLightSleepMinMhz = 40;      // Quarztakt: Untergrenze im Leerlauf
#endif

// RTC-Pins behalten ihre Schlaf-Einstellung über das Aufwachen hinaus. Darum vor dem Start von I2S und LED wieder
// auf normale Pins zurückstellen, sonst bliebe der Ausgang am Pull-Widerstand hängen.
void releasePin(int pin) {
  if (pin >= 0 && rtc_gpio_is_valid_gpio(static_cast<gpio_num_t>(pin))) rtc_gpio_deinit(static_cast<gpio_num_t>(pin));
}

// Pin im Tiefschlaf über den RTC-Pull-Widerstand auf festen Pegel legen (zieht praktisch keinen Strom).
void parkPin(int pin, bool high) {
  if (pin < 0 || !rtc_gpio_is_valid_gpio(static_cast<gpio_num_t>(pin))) return;
  const auto gpio = static_cast<gpio_num_t>(pin);
  rtc_gpio_init(gpio);
  rtc_gpio_set_direction(gpio, RTC_GPIO_MODE_DISABLED);  // kein Treiber, nur der Pull-Widerstand
  if (high) {
    rtc_gpio_pulldown_dis(gpio);
    rtc_gpio_pullup_en(gpio);
  } else {
    rtc_gpio_pullup_dis(gpio);
    rtc_gpio_pulldown_en(gpio);
  }
}
}  // namespace

void PowerManager::begin(const SleepPins& pins) {
  sleepPins = pins;
  for (int pin : {pins.bck, pins.lrck, pins.dout, pins.mclk, pins.led, pins.dacPower, pins.dacPower2}) releasePin(pin);
#ifdef SKYAUDIO_LIGHT_SLEEP
  esp_pm_config_t config = {};
  config.max_freq_mhz = kFullCpuMhz;
  config.min_freq_mhz = kLightSleepMinMhz;
  config.light_sleep_enable = true;
  if (esp_pm_configure(&config) != ESP_OK) log_e("Energieverwaltung (Leichtschlaf) nicht verfügbar");
  esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "sky-awake", &awakeLock);
  esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "sky-cpu", &cpuLock);
  // Beim Start wach und schnell (Anmeldung, Einrichtung); der Ruhemodus gibt die Sperren frei.
  if (awakeLock != nullptr) esp_pm_lock_acquire(awakeLock);
  if (cpuLock != nullptr) esp_pm_lock_acquire(cpuLock);
#endif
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
    rtcQuietCycles = rtcWakes = rtcAwakeMs = rtcSleptS = rtcKeptAwake = rtcLinkMsSum = rtcLinkCount = 0;
    rtcSetupMsSum = rtcWifiStartMsSum = rtcAssocMsSum = rtcFailSum = 0;
    rtcLastReason[0] = 0;
  }
}

void PowerManager::enterEco(WifiManager& wifi) {
  eco_ = true;
  wifi.setEcoRadio(true);
#ifdef SKYAUDIO_LIGHT_SLEEP
  // Sperren frei: Takt und Leichtschlaf regelt ab jetzt die Energieverwaltung (setCpuFrequencyMhz verträgt
  // sich nicht mit ihr)
  if (cpuLock != nullptr) esp_pm_lock_release(cpuLock);
  if (awakeLock != nullptr) esp_pm_lock_release(awakeLock);
  return;
#endif
  setCpuFrequencyMhz(kEcoCpuMhz);
}

void PowerManager::leaveEco(WifiManager& wifi) {
  eco_ = false;
#ifdef SKYAUDIO_LIGHT_SLEEP
  if (awakeLock != nullptr) esp_pm_lock_acquire(awakeLock);
  if (cpuLock != nullptr) esp_pm_lock_acquire(cpuLock);
#else
  setCpuFrequencyMhz(kFullCpuMhz);  // zuerst: Die Audiokette braucht die volle Rechenleistung
#endif
  wifi.setEcoRadio(false);
}

void PowerManager::loop(bool streaming, bool engaged, bool ecoAllowed, int sleepNoLinkMin, WifiManager& wifi,
                        const char* reason, bool streamRunning, int lightSleepMin) {
  const uint32_t now = millis();

  // --- Ruhemodus ---
#ifdef SKYAUDIO_LIGHT_SLEEP
  // Leichtschlaf nur ohne jeden Stream und ohne jemanden an der Oberfläche: Beides braucht sofortige Antwort.
  const bool keepFull = streaming || streamRunning || engaged || !ecoAllowed;
  // Wie lange Leichtschlaf, bevor der Tiefschlaf-Rhythmus beginnt (Tiefschlaf ganz aus bleibt aus)
  if (sleepNoLinkMin > 0 && lightSleepMin > 0) sleepNoLinkMin = lightSleepMin;
#else
  const bool keepFull = streaming || !ecoAllowed;
  (void)streamRunning;
  (void)lightSleepMin;
#endif
  if (keepFull) {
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
      if (linkUpSinceMs_ == 0) {
        linkUpSinceMs_ = now;
        rtcLinkMsSum += now;  // millis zählt ab dem Aufwachen: so lange dauerte die Anmeldung
        rtcSetupMsSum += setupStartMs_;
        rtcWifiStartMsSum += wifiStartMs_;
        rtcAssocMsSum += wifi.associatedAtMs();
        rtcFailSum += wifi.disconnectCount();
        rtcLastAuth = wifi.associatedAuth();
        ++rtcLinkCount;
      }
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
  // DAC-Leitungen auf LOW: Der PCM5102A geht bei stehendem Takt in den Stromsparzustand. LED sicher aus.
  for (int pin : {sleepPins.bck, sleepPins.lrck, sleepPins.dout, sleepPins.mclk}) parkPin(pin, false);
  parkPin(sleepPins.led, sleepPins.ledActiveLow);
  // DAC-Strom aus: direkt gespeist = LOW, P-MOSFET = HIGH (sein Pull-up hält ihn auch ohne den ESP aus)
  for (int pin : {sleepPins.dacPower, sleepPins.dacPower2}) parkPin(pin, sleepPins.dacPowerActiveLow);
  esp_deep_sleep_start();
}

void PowerManager::statusJson(JsonObject root) const {
  root["eco"] = eco_;
#ifdef SKYAUDIO_LIGHT_SLEEP
  root["lightSleep"] = true;
  // Zeit je Energiezustand seit dem Start (SLEEP = Leichtschlaf) und wer gerade Sperren hält. Ersetzt das
  // fehlende Strommessgerät: Der SLEEP-Anteil zeigt, wie viel der Ruhezeit wirklich geschlafen wird.
  static char dump[1600];
  FILE* stream = fmemopen(dump, sizeof(dump) - 1, "w");
  if (stream != nullptr) {
    esp_pm_dump_locks(stream);
    const long length = ftell(stream);
    fclose(stream);
    dump[length > 0 && length < static_cast<long>(sizeof(dump)) ? length : 0] = 0;
    // Rechenzeit je Task (Zähler in µs seit dem Start): Differenz zweier Abfragen zeigt, wer im Ruhemodus rechnet
    static TaskStatus_t tasks[32];
    uint32_t total = 0;
    const UBaseType_t count = uxTaskGetSystemState(tasks, 32, &total);
    JsonObject taskTimes = root["tasks"].to<JsonObject>();
    for (UBaseType_t i = 0; i < count; ++i) taskTimes[tasks[i].pcTaskName] = tasks[i].ulRunTimeCounter;
    JsonArray lines = root["pmStats"].to<JsonArray>();
    char* save = nullptr;
    for (char* line = strtok_r(dump, "\n", &save); line != nullptr; line = strtok_r(nullptr, "\n", &save)) {
      lines.add(line);
    }
  }
#endif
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
  // Wo die Zeit nach dem Wecken bleibt, im Mittel ab Aufwachen (millis): setup() beginnt, WLAN startet, WLAN steht
  log["setupAvgMs"] = rtcLinkCount ? rtcSetupMsSum / rtcLinkCount : 0;
  log["wifiStartAvgMs"] = rtcLinkCount ? rtcWifiStartMsSum / rtcLinkCount : 0;
  log["assocAvgMs"] = rtcLinkCount ? rtcAssocMsSum / rtcLinkCount : 0;  // am Router angemeldet (vor der IP)
  log["linkAvgMs"] = rtcLinkCount ? rtcLinkMsSum / rtcLinkCount : 0;
  log["failsPerWake"] = rtcLinkCount ? static_cast<float>(rtcFailSum) / rtcLinkCount : 0.f;  // Fehlversuche
  log["auth"] = rtcLastAuth;  // 3 = WPA2-PSK, 6 = WPA3-SAE, 7 = WPA2/WPA3 gemischt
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
