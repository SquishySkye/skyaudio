// Energiesparen, zwei Stufen:
//
// 1. Ruhemodus: verbunden, aber seit 30 s kein Ton. Funk im Modem-Sleep, Prozessor auf 80 MHz. Der ESP bleibt
//    im WLAN und per Ping, Suche und Weboberfläche erreichbar; das erste Audiopaket weckt ihn sofort auf
//    (Funk ohne Sleep, 240 MHz), der Start dauert dabei nur etwa 0,1–0,3 s länger.
// 2. Tiefschlaf: gar keine Verbindung (kein Heimnetz, niemand am Hotspot) für sleepNoLinkMin Minuten. Fast
//    stromlos; alle 2 Minuten kurz wach, um nach Netz oder Handy zu schauen, sofort wach mit der BOOT-Taste.
//
// Ganz aus und trotzdem per Netz weckbar geht nicht: Im Tiefschlaf ist auch der Funk aus.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

namespace skyaudio {

class PowerManager {
 public:
  void begin();
  // Hauptschleife. streaming = Sender aktiv; link = Verbindung vorhanden.
  void loop(bool streaming, bool link, bool ecoAllowed, int sleepNoLinkMin, class WifiManager& wifi);
  void statusJson(JsonObject root) const;
  bool eco() const { return eco_; }

 private:
  void enterEco(class WifiManager& wifi);
  void leaveEco(class WifiManager& wifi);

  bool eco_ = false;
  uint32_t idleSinceMs_ = 0;
  uint32_t noLinkSinceMs_ = 0;
  bool wokeByTimer_ = false;
};

}  // namespace skyaudio
