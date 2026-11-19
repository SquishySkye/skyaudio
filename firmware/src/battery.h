// Akkuanzeige über einen Spannungsteiler: BAT+ ─ 100 kΩ ─ Messpin ─ 100 kΩ ─ GND (halbiert die Spannung,
// 4,2 V werden zu 2,1 V; der ADC des ESP32-S3 misst bis etwa 3,1 V).
//
// Der XIAO ESP32S3 hat selbst keine Akkumessung. Ohne Teiler hängt der Pin in der Luft: Dann schwanken die
// Messwerte stark oder liegen außerhalb des Akkubereichs, und die Anzeige meldet "kein Messteiler".
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

namespace skyaudio {

class Battery {
 public:
  void begin(int pin);
  // Hauptschleife: misst alle 2 s und schickt das Gerät bei leerem Akku in den Tiefschlaf (Zellenschutz).
  void loop();
  void statusJson(JsonObject root) const;

 private:
  int pin_ = -1;
  uint32_t lastMeasureMs_ = 0;
  bool present_ = false;
  float volts_ = 0.f;           // geglättet
  uint8_t percent_ = 0;
  uint32_t lowSinceMs_ = 0;     // seit wann unter der Abschaltgrenze
};

}  // namespace skyaudio
