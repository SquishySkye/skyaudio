// Alle dauerhaften Einstellungen. Liegen als JSON im NVS (Flash) und werden verzögert gespeichert.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <vector>

#include "core/audio_core.h"

namespace skyaudio {

constexpr size_t kMaxSavedNetworks = 8;
constexpr size_t kMaxEqPresets = 8;

struct SavedNetwork {
  String ssid;
  String password;
};

struct EqPreset {
  String name;
  float gains[kEqBands] = {0.f};
};

// Standard-Belegung für das ESP32-S3-DevKitC-1; bewusst abseits von Strapping- und PSRAM-Pins.
// Boards mit anderer Pinleiste (XIAO) geben ihre I2S-Pins in platformio.ini vor.
#ifndef SKYAUDIO_DEFAULT_BCK
#define SKYAUDIO_DEFAULT_BCK 4
#define SKYAUDIO_DEFAULT_LRCK 5
#define SKYAUDIO_DEFAULT_DOUT 6
#endif
struct PinConfig {
  int bck = SKYAUDIO_DEFAULT_BCK;
  int lrck = SKYAUDIO_DEFAULT_LRCK;
  int dout = SKYAUDIO_DEFAULT_DOUT;
  int mclk = -1;   // -1 = aus. PCM5102A erzeugt den Takt selbst, ein UDA1334A/ES9023 kann ihn brauchen.
  int mute = -1;   // -1 = aus. Sonst HIGH während der Wiedergabe (z. B. XSMT am PCM5102A).
  // DAC-Stromversorgung schaltbar (spart im Akkubetrieb rund 20 mA): -1 = nicht verdrahtet, DAC hängt fest an 3V3.
  // Entweder der DAC hängt direkt an einem oder zwei Pins (parallel, je ~10 mA), oder ein P-MOSFET schaltet ihn
  // (dacPowerActiveLow: Gate auf LOW = an, Pull-up 100 kΩ hält ihn im Schlaf aus).
  int dacPower = -1;
  int dacPower2 = -1;
  bool dacPowerActiveLow = false;
#ifdef SKYAUDIO_DEFAULT_BATTERY
  int battery = SKYAUDIO_DEFAULT_BATTERY;  // Messpin des Akku-Spannungsteilers (platformio.ini), -1 = keiner
#else
  int battery = -1;
#endif
#ifdef SKYAUDIO_DEFAULT_LED
  int led = SKYAUDIO_DEFAULT_LED;  // vom Board vorgegeben (platformio.ini)
#else
  int led = 48;    // RGB-LED auf dem Board; ältere/neuere Revisionen: 38 (v1.1) bzw. -1 = keine
#endif
};

struct Settings {
  String name;              // Anzeigename, z. B. "Küche"
  String hostname = "skyaudio";  // erreichbar als <hostname>.local
  DspParams dsp;
  std::vector<EqPreset> eqPresets;

  std::vector<SavedNetwork> networks;
  String apSsid;
  String apPassword = "skyaudio";
  int apChannel = 6;
  bool forceAp = false;     // immer Hotspot, auch wenn ein bekanntes WLAN in Reichweite ist
  // Hotspot zusätzlich offen lassen, während das Gerät im Heim-WLAN ist (gleicher Kanal wie der Router).
  // Kostet etwas Funkzeit (Beacons alle 100 ms) und verhindert Modem-Sleep im Ruhemodus.
  bool apWithSta = true;
  int txPowerDbm = 20;      // 8..20 dBm, weniger spart Strom, wenn Sender direkt daneben liegt
  bool ecoIdle = true;      // ohne Ton nach 30 s Funk und Prozessor drosseln (bleibt erreichbar)
  int sleepNoLinkMin = 5;   // ganz ohne Verbindung nach so vielen Minuten Tiefschlaf, 0 = nie
  // Nur mit Leichtschlaf-Firmware: so lange nach dem letzten Ton im Leichtschlaf bleiben (im WLAN, Ton weckt in
  // unter einer Sekunde), erst danach in den Tiefschlaf-Rhythmus. 0 = gleich Tiefschlaf wie ohne Leichtschlaf.
  int lightSleepMin = 180;
  // Status-LED: 0 = immer aus, 1 = nur ohne Verbindung (blinkt), 2 = immer (zeigt jeden Zustand).
  // Die Lade-LED des XIAO hängt direkt am Ladechip und lässt sich nicht abschalten.
  int ledMode = 1;

  // Mehrere Räume: Dieses Gerät führt eine Gruppe, sobald roomMembers nicht leer ist (IP-Adressen der anderen
  // Empfänger). roomDelayMs = Gruppenverzögerung (Zeit, die das WLAN bekommt, um den Ton überall hinzubringen).
  std::vector<String> roomMembers;
  int roomDelayMs = 150;
  uint32_t roomGroupId = 0;   // zufällig beim ersten Gebrauch, dann fest

  String webPassword;       // leer = Weboberfläche ohne Passwort
  String audioKey;          // leer = Ton unverschlüsselt; sonst Passwort, aus dem der AES-Schlüssel entsteht
  PinConfig pins;
};

// Zugriff auf die Einstellungen aus mehreren Tasks (Web, Hauptschleife).
class SettingsStore {
 public:
  void begin();

  // Sperre für die Dauer eines Zugriffs. Alle Zugriffe auf settings() müssen darin passieren.
  class Lock {
   public:
    explicit Lock(SemaphoreHandle_t mutex) : mutex_(mutex) { xSemaphoreTakeRecursive(mutex_, portMAX_DELAY); }
    ~Lock() { xSemaphoreGiveRecursive(mutex_); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

   private:
    SemaphoreHandle_t mutex_;
  };
  Lock lock() { return Lock(mutex_); }
  Settings& settings() { return settings_; }

  // Merkt eine Änderung vor. Geschrieben wird erst nach kSaveDelayMs ohne weitere Änderung.
  // Flash-Zugriffe halten kurz die CPU an, und beim Ziehen eines Reglers kämen sonst viele davon zusammen.
  void markDirty();
  void saveNow();
  void loop();  // aus der Hauptschleife

  void factoryReset();

  // JSON für die Weboberfläche und den Import. Passwörter verlassen das Gerät nie.
  void toJson(JsonObject root);
  // Übernimmt nur die enthaltenen Felder und begrenzt alle Werte auf sinnvolle Bereiche.
  // Antwort: true, wenn eine geänderte Einstellung erst nach einem Neustart wirkt.
  bool mergeJson(JsonObjectConst changes);

 private:
  static constexpr uint32_t kSaveDelayMs = 10000;

  void applyDefaults();
  void load();
  void serialize(JsonObject root, bool includeSecrets);

  Settings settings_;
  SemaphoreHandle_t mutex_ = nullptr;
  bool dirty_ = false;
  uint32_t lastChangeMs_ = 0;
};

// Eindeutige Kennung aus der MAC-Adresse, z. B. "A1B2".
String deviceSuffix();

}  // namespace skyaudio
