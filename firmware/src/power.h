// Energiesparen, zwei Stufen:
//
// 1. Ruhemodus: verbunden, aber seit 30 s kein Ton. Funk im Modem-Sleep, Prozessor auf 80 MHz. Der ESP bleibt
//    im WLAN und per Ping, Suche und Weboberfläche erreichbar; das erste Audiopaket weckt ihn sofort auf
//    (Funk ohne Sleep, 240 MHz), der Start dauert dabei nur etwa 0,1–0,3 s länger.
// 2. Tiefschlaf: sleepNoLinkMin Minuten lang niemand dabei, also kein Ton, niemand am Hotspot und keine offene
//    Weboberfläche. Gilt auch im Heimnetz: Bloß im WLAN zu hängen hielt den ESP früher die ganze Nacht wach
//    (rund 100 mA). Regelmäßige Statusabfragen von PC und Handy zählen bewusst nicht, sonst schliefe er nie.
//    Im Tiefschlaf alle 30 s kurz wach: schnell beim letzten Router anmelden (Kanal und Adresse im RTC-Speicher),
//    ein paar Sekunden lauschen, ob jemand senden will, sonst weiterschlafen. Sender finden ihn so in höchstens
//    etwa 40 s. Sofort wach mit der BOOT-Taste.
//
// Ganz aus und trotzdem jederzeit per Netz weckbar geht nicht: Im Tiefschlaf ist auch der Funk aus, und den
// Leichtschlaf mit gehaltener WLAN-Verbindung bietet das vorgebaute Arduino-Framework nicht an.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

namespace skyaudio {

class PowerManager {
 public:
  void begin();
  // Hauptschleife. streaming = ein Sender schickt Ton; engaged = jemand ist sonst dabei (Hotspot, Weboberfläche).
  void loop(bool streaming, bool engaged, bool ecoAllowed, int sleepNoLinkMin, class WifiManager& wifi);
  void statusJson(JsonObject root) const;
  bool eco() const { return eco_; }

 private:
  void enterEco(class WifiManager& wifi);
  void leaveEco(class WifiManager& wifi);

  bool eco_ = false;
  uint32_t idleSinceMs_ = 0;
  uint32_t noLinkSinceMs_ = 0;   // seit wann niemand dabei ist
  uint32_t linkUpSinceMs_ = 0;   // im Wachfenster: seit wann die WLAN-Anmeldung steht
  bool wokeByTimer_ = false;
};

}  // namespace skyaudio
