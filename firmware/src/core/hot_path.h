// Markierung für Funktionen, die in jedem Audio-Block laufen.
//
// Auf dem ESP32-S3 liegt Code normalerweise im Flash und wird über einen Cache gelesen, den sich beide Kerne
// teilen. Der WLAN-Treiber auf Kern 0 verdrängt dort ständig den Audio-Code, und jeder Fehlzugriff kostet
// Dutzende Takte. Im IRAM liegt der Code direkt im schnellen internen Speicher. Auf dem Host (Tests,
// Simulator) hat die Markierung keine Wirkung.
#pragma once

#if defined(ESP_PLATFORM)
#include <esp_attr.h>
#define SKYAUDIO_HOT IRAM_ATTR
#else
#define SKYAUDIO_HOT
#endif
