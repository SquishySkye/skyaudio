// Energiesparen, zwei Stufen:
//
// 1. Ruhemodus: verbunden, aber seit 30 s kein Ton. Funk im Modem-Sleep, Prozessor auf 80 MHz. Der ESP bleibt
//    im WLAN und per Ping, Suche und Weboberfläche erreichbar; das erste Audiopaket weckt ihn sofort auf
//    (Funk ohne Sleep, 240 MHz), der Start dauert dabei nur etwa 0,1–0,3 s länger.
// 2. Tiefschlaf: sleepNoLinkMin Minuten lang niemand dabei, also kein Ton, niemand am Hotspot und keine offene
//    Weboberfläche. Gilt auch im Heimnetz: Bloß im WLAN zu hängen hielt den ESP früher die ganze Nacht wach
//    (rund 100 mA). Regelmäßige Statusabfragen von PC und Handy zählen bewusst nicht, sonst schliefe er nie.
//    Im Tiefschlaf regelmäßig kurz wach: schnell beim letzten Router anmelden (Kanal und Adresse im RTC-Speicher),
//    3 s lauschen, ob jemand senden will, sonst weiterschlafen. Abstand erst 30 s, nach 30 min Ruhe 1 min, nach
//    1,5 h 2 min. Sofort wach mit der BOOT-Taste. Ein Sender, der nur Stille schickt, hält ihn nicht wach.
//
// Ganz aus und trotzdem jederzeit per Netz weckbar geht nicht: Im Tiefschlaf ist auch der Funk aus, und den
// Leichtschlaf mit gehaltener WLAN-Verbindung bietet das vorgebaute Arduino-Framework nicht an.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

namespace skyaudio {

// Pins, die im Tiefschlaf auf einen festen Pegel gezogen werden. Ohne das schweben sie: Der DAC (PCM5102A) sieht
// dann Störungen auf Takt- und Wortleitung als Takt und bleibt halb wach, und eine LED gegen 3,3 V kann glimmen.
// Beides zieht über Stunden mehr Strom als der schlafende ESP selbst. -1 = nicht benutzt.
struct SleepPins {
  int bck = -1, lrck = -1, dout = -1, mclk = -1;  // I2S zum DAC: im Schlaf auf LOW (DAC erkennt "Takt steht")
  int led = -1;                                   // Status-LED: im Schlaf aus
  bool ledActiveLow = false;                      // einfarbige XIAO-LED leuchtet bei LOW, also dann HIGH halten
  int dacPower = -1, dacPower2 = -1;              // schaltbare DAC-Versorgung: im Schlaf aus
  bool dacPowerActiveLow = false;                 // P-MOSFET: aus = HIGH
};

class PowerManager {
 public:
  void begin(const SleepPins& pins);
  // Hauptschleife. streaming = ein Sender schickt Ton; engaged = jemand ist sonst dabei (Hotspot, Weboberfläche).
  // reason: kurz, was gerade wach hält (fürs Schlafprotokoll), nullptr = nichts
  // streamRunning: irgendein Stream läuft (auch leise), hält in der Leichtschlaf-Firmware die volle Leistung.
  // lightSleepMin: nur Leichtschlaf-Firmware, so lange Leichtschlaf vor dem Tiefschlaf (0 = sleepNoLinkMin gilt).
  void loop(bool streaming, bool engaged, bool ecoAllowed, int sleepNoLinkMin, class WifiManager& wifi,
            const char* reason = nullptr, bool streamRunning = false, int lightSleepMin = 0);
  // Wartezeit der Hauptschleife: im Ruhemodus länger, damit der Prozessor zwischendurch schlafen kann
  uint32_t loopDelayMs() const { return eco_ ? 100 : 10; }
  void statusJson(JsonObject root) const;
  bool eco() const { return eco_; }
  bool wokeByTimer() const { return wokeByTimer_; }
  // Zeitmarken des Starts (millis), um zu sehen, wo die Wachzeit nach dem Wecken bleibt: Beginn von setup()
  // (davor: Bootloader-Rest, PSRAM-Prüfung) und Start des WLANs (davor: Einstellungen, Audio-Aufbau).
  void noteSetupStart(uint32_t ms) { setupStartMs_ = ms; }
  void noteWifiStart(uint32_t ms) { wifiStartMs_ = ms; }

 private:
  void enterEco(class WifiManager& wifi);
  void leaveEco(class WifiManager& wifi);

  bool eco_ = false;
  uint32_t idleSinceMs_ = 0;
  uint32_t noLinkSinceMs_ = 0;   // seit wann niemand dabei ist
  uint32_t linkUpSinceMs_ = 0;   // im Wachfenster: seit wann die WLAN-Anmeldung steht
  bool wokeByTimer_ = false;
  uint32_t setupStartMs_ = 0;
  uint32_t wifiStartMs_ = 0;
};

}  // namespace skyaudio
