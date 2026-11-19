// Abgesicherter Modus und Rollback: Eine kaputte Firmware darf das Gerät nie unerreichbar machen.
//
// 1. Rollback: Nach einem OTA-Update startet die neue Firmware "auf Probe". Läuft sie nicht kStableMs lang,
//    nimmt der Bootloader beim nächsten Start automatisch wieder die vorherige.
// 2. Abgesicherter Modus: Stürzt das Gerät kCrashLimit-mal in Folge ab, bevor es stabil lief, startet es nur
//    mit WLAN, Weboberfläche und Update, ohne Audio. So bleibt OTA auch bei einem Fehler im Audioteil möglich.
#pragma once

#include <cstdint>

namespace skyaudio {

class SafeMode {
 public:
  static constexpr uint32_t kCrashLimit = 3;
  static constexpr uint32_t kStableMs = 30000;

  // Ganz am Anfang von setup(): wertet den Grund des letzten Neustarts aus.
  static void begin();

  // In loop(): bestätigt nach kStableMs die laufende Firmware und setzt den Absturzzähler zurück.
  static void loop();

  static bool active();
  static uint32_t crashCount();
};

}  // namespace skyaudio
