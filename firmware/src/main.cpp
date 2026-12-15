// SkyAudio: WLAN-Audioempfänger auf dem ESP32-S3.
// Die Audiotasks laufen eigenständig; die Hauptschleife kümmert sich um WLAN, Speichern, LED und BOOT-Taste.
#include <algorithm>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <driver/gpio.h>

#include "audio_engine.h"
#include "battery.h"
#include "power.h"
#include "safe_mode.h"
#include "settings.h"
#include "web_server.h"
#include "wifi_manager.h"

using namespace skyaudio;

namespace {

constexpr int kBootButtonPin = 0;
constexpr uint32_t kHoldToggleHotspotMs = 3000;
constexpr uint32_t kHoldFactoryResetMs = 10000;
constexpr uint32_t kDiscoveryRefreshMs = 2000;

SettingsStore store;
AudioEngine audio;
WifiManager wifi;
Battery battery;
PowerManager power;
WebServer web;

int ledPin = -1;

// Setzt die Status-LED. Einfarbige LEDs (XIAO) leuchten bei LOW und zeigen nur an/aus.
void writeLed(uint8_t r, uint8_t g, uint8_t b) {
#ifdef SKYAUDIO_LED_MONO
  pinMode(ledPin, OUTPUT);
  digitalWrite(ledPin, (r | g | b) != 0 ? LOW : HIGH);
  // Pegel auch im Leichtschlaf halten: Sonst schwebt der Pin dort, und die LED glimmt (frisst Akku)
  gpio_sleep_sel_dis(static_cast<gpio_num_t>(ledPin));
#else
  rgbLedWrite(ledPin, r, g, b);
#endif
}

// LED zeigt den Zustand auf einen Blick; auch ohne PC erkennbar, ob der Hotspot läuft.
void updateStatusLed() {
  if (ledPin < 0) return;
  static uint32_t lastUpdateMs = 0;
  const uint32_t now = millis();
  if (now - lastUpdateMs < 100) return;
  lastUpdateMs = now;

  const bool blink = (now / 500) % 2 == 0;
  const StreamState state = audio.core().stats().state;
  uint8_t r = 0, g = 0, b = 0;

  int ledMode;
  {
    auto guard = store.lock();
    ledMode = store.settings().ledMode;
  }
  if (ledMode == 0) {
    writeLed(0, 0, 0);
    return;
  }
  if (ledMode == 1) {
    // Nur ohne Verbindung: weder im WLAN noch ein Gerät am eigenen Hotspot. Dann langsam blinken (im Dunkeln
    // gut zu sehen, aber nicht störend); sonst bleibt die LED aus.
    const bool on = !wifi.hasLink() && (now / 1000) % 2 == 0;
    writeLed(on ? 25 : 0, 0, 0);  // einfarbig: an; RGB: rot = Problem
    return;
  }
#ifdef SKYAUDIO_LED_MONO
  // Ohne Farben über das Muster: an = spielt, schnell = verbindet, langsam = Hotspot, aus = im WLAN bereit.
  bool on = false;
  if (state == StreamState::Playing) {
    on = true;
  } else if (wifi.mode() == WifiManager::Mode::Connecting) {
    on = (now / 125) % 2 == 0;
  } else if (wifi.mode() == WifiManager::Mode::Hotspot) {
    on = (now / 1000) % 2 == 0;
  }
  (void)blink;
  g = on ? 1 : 0;
#else
  if (state == StreamState::Playing) {
    g = 10; b = 25;                       // Türkis: spielt
  } else {
    switch (wifi.mode()) {
      case WifiManager::Mode::Connecting: b = blink ? 25 : 0; break;  // blinkt blau: verbindet
      case WifiManager::Mode::Station: g = 15; break;                 // grün: im WLAN, bereit
      case WifiManager::Mode::Hotspot: r = 25; g = 10; break;         // orange: eigener Hotspot
    }
  }
#endif
  writeLed(r, g, b);
}

// BOOT-Taste: 3 s halten schaltet "Immer Hotspot" um, 10 s setzt alles zurück.
void handleBootButton() {
  static uint32_t pressedSinceMs = 0;
  const bool pressed = digitalRead(kBootButtonPin) == LOW;
  const uint32_t now = millis();

  if (pressed) {
    if (pressedSinceMs == 0) pressedSinceMs = now;
    // Rückmeldung beim Halten, damit man weiß, wann man loslassen muss.
    if (ledPin >= 0 && now - pressedSinceMs >= kHoldToggleHotspotMs) {
      const bool factory = now - pressedSinceMs >= kHoldFactoryResetMs;
      const uint8_t others = factory ? 0 : 40;  // weiß: Hotspot umschalten, rot: Werkszustand
      writeLed(40, others, others);
    }
    return;
  }
  if (pressedSinceMs == 0) return;

  const uint32_t held = now - pressedSinceMs;
  pressedSinceMs = 0;
  if (held >= kHoldFactoryResetMs) {
    store.factoryReset();
    delay(200);
    ESP.restart();
  } else if (held >= kHoldToggleHotspotMs) {
    {
      auto guard = store.lock();
      store.settings().forceAp = !store.settings().forceAp;
    }
    store.saveNow();
    wifi.requestApply();
  }
}

// Antwort auf die Geräte-Suche der Sender aktuell halten.
void refreshDiscoveryReply() {
  static uint32_t lastRefreshMs = 0;
  if (lastRefreshMs != 0 && millis() - lastRefreshMs < kDiscoveryRefreshMs) return;
  lastRefreshMs = millis();

  JsonDocument document;
  {
    auto guard = store.lock();
    document["name"] = store.settings().name;
    document["hostname"] = store.settings().hostname;
  }
  document["id"] = deviceSuffix();
  document["ip"] = wifi.localIp();
  document["http"] = 80;
  document["audio"] = kUdpPort;
  document["protocol"] = kProtocolVersion;
  document["firmware"] = SKYAUDIO_VERSION;
  // Sender sehen so schon bei der Suche, dass sie ein Passwort brauchen (kein Geheimnis, nur ein Hinweis).
  document["encrypted"] = audio.encryptionRequired();
  // Verfahren, die dieses Gerät entschlüsselt: chacha20 (SKYX) ist auf dem ESP deutlich schneller, nötig für Hi-Res
  JsonArray ciphers = document["ciphers"].to<JsonArray>();
  ciphers.add("aes-gcm");
  ciphers.add("chacha20");
  document["maxRate"] = 96000;
  String reply;
  serializeJson(document, reply);
  audio.setDiscoveryReply(reply);
}

}  // namespace

void setup() {
  const uint32_t setupStartMs = millis();  // fürs Schlafprotokoll: wie lange der Start bis hier dauerte
  Serial.begin(115200);
  pinMode(kBootButtonPin, INPUT_PULLUP);
  SafeMode::begin();

  store.begin();

  PinConfig pins;
  DspParams dsp;
  {
    auto guard = store.lock();
    pins = store.settings().pins;
    dsp = store.settings().dsp;
  }
  ledPin = pins.led;
  battery.begin(pins.battery);
  // Pins, die im Tiefschlaf festgelegt werden (siehe SleepPins): I2S zum DAC und die Status-LED
  SleepPins sleepPins;
  sleepPins.bck = pins.bck;
  sleepPins.lrck = pins.lrck;
  sleepPins.dout = pins.dout;
  sleepPins.mclk = pins.mclk;
  sleepPins.led = pins.led;
  sleepPins.dacPower = pins.dacPower;
  sleepPins.dacPower2 = pins.dacPower2;
  sleepPins.dacPowerActiveLow = pins.dacPowerActiveLow;
#ifdef SKYAUDIO_LED_MONO
  sleepPins.ledActiveLow = true;  // XIAO-LED leuchtet bei LOW
#endif
  power.begin(sleepPins);
  power.noteSetupStart(setupStartMs);

  // Im abgesicherten Modus kein Audio: Dort lag bisher der wahrscheinlichste Absturzgrund.
  if (SafeMode::active()) {
    Serial.println("Audio übersprungen, Firmware über die Weboberfläche neu aufspielen");
  } else if (!audio.begin(pins, dsp)) {
    // Ohne Audio bleibt das Gerät trotzdem erreichbar, damit sich falsche Pins korrigieren lassen.
    Serial.println("Audio-Start fehlgeschlagen, Pins in der Weboberfläche prüfen");
  }

  // Neustart wegen Brownout = Akku so leer, dass die Spannung bei den Sendestößen einbricht. Dann bis zum
  // nächsten normalen Start mit 15 statt 20 dBm senden (kleinere Stromspitzen) und in der Oberfläche warnen.
  if (esp_reset_reason() == ESP_RST_BROWNOUT) wifi.setTxCapDbm(15);
  power.noteWifiStart(millis());
  wifi.begin(store, [] { return audio.core().stats().state != StreamState::Idle; });
  {
    // Schlüssel vor dem ersten Paket setzen: Sonst würde kurz offener Ton angenommen.
    String audioKey;
    {
      auto guard = store.lock();
      audioKey = store.settings().audioKey;
    }
    audio.setAudioKey(audioKey);
  }
  audio.startNetwork();  // braucht den Netzwerk-Stack, den wifi.begin() gerade gestartet hat
  web.begin(store, wifi, audio);
  web.setBattery(&battery);
  web.setPower(&power);

  Serial.printf("SkyAudio %s bereit, PSRAM: %s\n", SKYAUDIO_VERSION, audio.hasPsram() ? "ja" : "nein");
}

void loop() {
  SafeMode::loop();
  wifi.loop();
  store.loop();
  refreshDiscoveryReply();
  handleBootButton();

  // Mehrere Räume: Gruppe aus den Einstellungen an die Engine (nur bei Änderung) und Austritte zurückschreiben.
  static uint32_t lastRoomMs = 0;
  if (millis() - lastRoomMs >= 1000) {
    lastRoomMs = millis();
    static String lastRoomKey;
    std::vector<String> members;
    uint32_t groupId;
    uint32_t delayMs;
    String name;
    const String left = audio.takeLeftMember();
    {
      auto guard = store.lock();
      Settings& settings = store.settings();
      if (left.length() > 0) {
        // Ein Raum hat die Gruppe selbst verlassen: aus der Liste streichen und speichern
        settings.roomMembers.erase(std::remove(settings.roomMembers.begin(), settings.roomMembers.end(), left),
                                   settings.roomMembers.end());
        store.markDirty();
      }
      members = settings.roomMembers;
      groupId = settings.roomGroupId;
      delayMs = static_cast<uint32_t>(settings.roomDelayMs);
      name = settings.name;
    }
    String key = String(groupId) + "/" + String(delayMs) + "/" + name;
    for (const String& member : members) key += "/" + member;
    if (key != lastRoomKey) {
      lastRoomKey = key;
      audio.setRoomGroup(members, groupId, delayMs, name);
    }
  }

  // Signalstärke an den Audiokern: Danach richten sich Puffer und Paketgröße (nah am Router = kleinste Latenz).
  static uint32_t lastRssiMs = 0;
  if (millis() - lastRssiMs >= 1000) {
    lastRssiMs = millis();
    audio.core().setLinkRssi(wifi.linkRssi());
  }
  updateStatusLed();
  battery.loop();
  web.loop();  // Pegel an offene Weboberflächen

  // Energiesparen: Ruhemodus ohne Ton, Tiefschlaf ganz ohne Verbindung.
  bool ecoIdle;
  int sleepNoLinkMin;
  int lightSleepMin;
  {
    auto guard = store.lock();
    ecoIdle = store.settings().ecoIdle;
    sleepNoLinkMin = store.settings().sleepNoLinkMin;
    lightSleepMin = store.settings().lightSleepMin;
  }
  // "Dabei" ist, wer am Hotspot hängt oder die Weboberfläche bedient. Nur im Heim-WLAN zu sein reicht nicht mehr,
  // sonst schläft der ESP zu Hause nie (über Nacht leer).
  // Ton zählt fürs Schlafen nur, wenn er hörbar ist: nach dem Wecken muss er gleich hörbar sein, sonst darf ein
  // Strom aus reiner Stille (Handy schneidet weiter mit) höchstens sleepNoLinkMin Minuten wach halten.
  const bool streamRunning = audio.core().stats().state != StreamState::Idle;
  const uint32_t nowMs = millis();
  const uint32_t audibleWindowMs = power.wokeByTimer() ? nowMs + 1 : static_cast<uint32_t>(std::max(sleepNoLinkMin, 1)) * 60000u;
  const bool audible = streamRunning && audio.core().audibleWithin(nowMs, audibleWindowMs);
  const bool hotspot = wifi.hasHotspotClients();
  const bool ui = web.uiActive();
  const char* reason = audible ? "Ton" : (hotspot ? "Hotspot-Gerät" : (ui ? "Weboberfläche" : nullptr));
  power.loop(audible, hotspot || ui, ecoIdle, sleepNoLinkMin, wifi, reason, streamRunning, lightSleepMin);
#ifdef SKYAUDIO_LIGHT_SLEEP
  // Ein offener Hotspot neben dem WLAN verhindert den Leichtschlaf (Funk muss dauernd senden). Darum nur in den
  // ersten 10 Minuten nach dem Einschalten, zum Einrichten, und nur bis zum ersten Ruhemodus (danach nicht wieder
  // starten: Das Umschalten des Funks mitten in einem Stream-Start gäbe einen Aussetzer). Unterwegs ohne WLAN
  // startet der Hotspot ohnehin.
  static bool sideHotspotOver = false;
  if (power.eco() || nowMs >= 10u * 60000u) sideHotspotOver = true;
  wifi.setSideHotspotAllowed(!power.wokeByTimer() && !sideHotspotOver);
#else
  wifi.setSideHotspotAllowed(!power.wokeByTimer());
#endif

  if (web.restartDue()) ESP.restart();
  delay(power.loopDelayMs());  // im Ruhemodus 100 ms: weniger Aufwachen aus dem Leichtschlaf
}
