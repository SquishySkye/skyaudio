#include "settings.h"

#include <Preferences.h>
#include <esp_mac.h>
#include <esp_random.h>

namespace skyaudio {

namespace {

// 64-Bit-Gerätekennung als 16 Hex-Zeichen (für JSON und die Weboberfläche).
String deviceIdText(uint64_t id) {
  char text[17];
  snprintf(text, sizeof(text), "%08lx%08lx", static_cast<unsigned long>(id >> 32), static_cast<unsigned long>(id & 0xFFFFFFFFu));
  return String(text);
}

uint64_t parseDeviceId(const char* text) {
  if (text == nullptr) return 0;
  return strtoull(text, nullptr, 16);
}

// "mix": {"mode", "priority", "fadeMs", "devices": [...] (ersetzt alle) | "device": {...} (eines ändern/anlegen)}
void applyMixChanges(JsonObjectConst mix, DspParams& dsp) {
  if (mix.isNull()) return;
  if (mix["mode"].is<int>()) dsp.mixMode = static_cast<uint8_t>(constrain(mix["mode"].as<int>(), 0, 3));
  if (mix["priority"].is<const char*>()) dsp.priorityDevice = parseDeviceId(mix["priority"].as<const char*>());
  if (mix["fadeMs"].is<int>()) dsp.fadeMs = static_cast<uint16_t>(constrain(mix["fadeMs"].as<int>(), 0, 3000));

  const auto store = [&dsp](JsonObjectConst entry) {
    const uint64_t id = parseDeviceId(entry["id"].as<const char*>());
    if (id == 0) return;
    // Vorhandenen Eintrag ändern, sonst einen freien nehmen, sonst den ersten überschreiben.
    DspParams::DeviceVolume* slot = nullptr;
    for (auto& device : dsp.deviceVolumes) {
      if (device.deviceId == id) slot = &device;
    }
    for (auto& device : dsp.deviceVolumes) {
      if (slot == nullptr && device.deviceId == 0) slot = &device;
    }
    if (slot == nullptr) slot = &dsp.deviceVolumes[0];
    slot->deviceId = id;
    if (entry["volume"].is<float>()) slot->volume = constrain(entry["volume"].as<float>(), 0.f, 1.f);
    if (entry["name"].is<const char*>()) {
      strncpy(slot->name, entry["name"].as<const char*>(), kDeviceNameBytes);
      slot->name[kDeviceNameBytes] = 0;
    }
    if (entry["forget"].is<bool>() && entry["forget"].as<bool>()) *slot = DspParams::DeviceVolume{};
  };
  JsonArrayConst devices = mix["devices"];
  if (!devices.isNull()) {
    for (auto& device : dsp.deviceVolumes) device = DspParams::DeviceVolume{};
    for (JsonObjectConst entry : devices) store(entry);
  }
  if (!mix["device"].isNull()) store(mix["device"]);
}

}  // namespace

namespace {

constexpr const char* kNvsNamespace = "skyaudio";
constexpr const char* kNvsKey = "config";

float clampFloat(float value, float low, float high) {
  return value < low ? low : (value > high ? high : value);
}

// GPIOs, die auf dem S3 nicht frei sind. 26–32 gehören zum Flash, 33–37 zum Octal-PSRAM,
// 19/20 zu USB. Mit -1 lässt sich eine optionale Leitung abschalten.
bool isUsablePin(int pin, bool optional) {
  if (pin == -1) return optional;
  if (pin < 0 || pin > 48) return false;
  if (pin >= 22 && pin <= 25) return false;  // gibt es auf dem S3 nicht
  if (pin >= 26 && pin <= 37) return false;
  if (pin == 19 || pin == 20) return false;
  return true;
}

// Kürzt auf höchstens maxBytes, ohne ein mehrbytiges UTF-8-Zeichen (z. B. "ü") zu zerschneiden.
String truncateUtf8(const String& input, size_t maxBytes) {
  if (input.length() <= maxBytes) return input;
  size_t end = maxBytes;
  while (end > 0 && (static_cast<uint8_t>(input[end]) & 0xC0) == 0x80) --end;
  return input.substring(0, end);
}

// Hostnamen dürfen nur Buchstaben, Ziffern und Bindestriche enthalten.
String sanitizeHostname(const String& input) {
  String out;
  for (const char c : input) {
    if (isalnum(static_cast<unsigned char>(c))) {
      out += static_cast<char>(tolower(static_cast<unsigned char>(c)));
    } else if ((c == '-' || c == ' ' || c == '_') && !out.isEmpty() && !out.endsWith("-")) {
      out += '-';
    }
    if (out.length() >= 31) break;
  }
  while (out.endsWith("-")) out.remove(out.length() - 1);
  return out.isEmpty() ? String("skyaudio") : out;
}

}  // namespace

String deviceSuffix() {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char text[5];
  snprintf(text, sizeof(text), "%02X%02X", mac[4], mac[5]);
  return String(text);
}

void SettingsStore::begin() {
  mutex_ = xSemaphoreCreateRecursiveMutex();
  applyDefaults();
  load();
}

void SettingsStore::applyDefaults() {
  settings_ = Settings{};
  const String suffix = deviceSuffix();
  settings_.name = "SkyAudio " + suffix;
  settings_.apSsid = "SkyAudio-" + suffix;
}

void SettingsStore::serialize(JsonObject root, bool includeSecrets) {
  root["name"] = settings_.name;
  root["hostname"] = settings_.hostname;

  const DspParams& dsp = settings_.dsp;
  root["volume"] = dsp.volume;
  root["muted"] = dsp.muted;
  root["balance"] = dsp.balance;
  root["mono"] = dsp.mono;
  root["swap"] = dsp.swapChannels;
  root["limiter"] = dsp.limiter;
  root["autoLatency"] = dsp.autoLatency;
  root["latencyMs"] = dsp.latencyMs;
  root["surround"] = dsp.surround;
  root["surroundRoom"] = dsp.surroundRoom;
  root["adaptivePackets"] = dsp.adaptivePackets;
  root["linkPriority"] = dsp.linkPriority;
  root["maxBits"] = dsp.maxBitsLimit;

  // Mehrere Geräte: Verhalten, Vorranggerät und gemerkte Geräte mit eigener Lautstärke.
  // Kennungen als Hex-Text: 64 Bit passen nicht verlustfrei in eine JavaScript-Zahl.
  JsonObject mix = root["mix"].to<JsonObject>();
  mix["mode"] = dsp.mixMode;
  mix["priority"] = dsp.priorityDevice == 0 ? String("") : deviceIdText(dsp.priorityDevice);
  mix["fadeMs"] = dsp.fadeMs;
  JsonArray devices = mix["devices"].to<JsonArray>();
  for (const auto& device : dsp.deviceVolumes) {
    if (device.deviceId == 0) continue;
    JsonObject entry = devices.add<JsonObject>();
    entry["id"] = deviceIdText(device.deviceId);
    entry["name"] = device.name;
    entry["volume"] = device.volume;
  }

  JsonObject eq = root["eq"].to<JsonObject>();
  eq["on"] = dsp.eqEnabled;
  eq["preamp"] = dsp.preampDb;
  JsonArray bands = eq["bands"].to<JsonArray>();
  for (const float gain : dsp.eqGainsDb) bands.add(gain);

  JsonArray presets = root["eqPresets"].to<JsonArray>();
  for (const EqPreset& preset : settings_.eqPresets) {
    JsonObject item = presets.add<JsonObject>();
    item["name"] = preset.name;
    JsonArray gains = item["bands"].to<JsonArray>();
    for (const float gain : preset.gains) gains.add(gain);
  }

  JsonObject wifi = root["wifi"].to<JsonObject>();
  wifi["apSsid"] = settings_.apSsid;
  wifi["apChannel"] = settings_.apChannel;
  wifi["forceAp"] = settings_.forceAp;
  wifi["apWithSta"] = settings_.apWithSta;
  wifi["txPower"] = settings_.txPowerDbm;
  root["ecoIdle"] = settings_.ecoIdle;
  root["sleepNoLinkMin"] = settings_.sleepNoLinkMin;
  root["lightSleepMin"] = settings_.lightSleepMin;
#ifdef SKYAUDIO_LIGHT_SLEEP
  root["lightSleepBuild"] = true;  // Oberfläche zeigt die Leichtschlaf-Einstellung nur dann
#endif
  root["ledMode"] = settings_.ledMode;
  JsonObject rooms = root["rooms"].to<JsonObject>();
  JsonArray members = rooms["members"].to<JsonArray>();
  for (const String& member : settings_.roomMembers) members.add(member);
  rooms["delayMs"] = settings_.roomDelayMs;
  rooms["groupId"] = settings_.roomGroupId;
  wifi["apDefaultPassword"] = settings_.apPassword == "skyaudio";
  JsonArray networks = wifi["networks"].to<JsonArray>();
  for (const SavedNetwork& network : settings_.networks) {
    if (includeSecrets) {
      JsonObject item = networks.add<JsonObject>();
      item["ssid"] = network.ssid;
      item["password"] = network.password;
    } else {
      networks.add(network.ssid);
    }
  }

  JsonObject pins = root["pins"].to<JsonObject>();
  pins["bck"] = settings_.pins.bck;
  pins["lrck"] = settings_.pins.lrck;
  pins["dout"] = settings_.pins.dout;
  pins["mclk"] = settings_.pins.mclk;
  pins["mute"] = settings_.pins.mute;
  pins["led"] = settings_.pins.led;
  pins["battery"] = settings_.pins.battery;
  pins["dacPower"] = settings_.pins.dacPower;
  pins["dacPower2"] = settings_.pins.dacPower2;
  pins["dacPowerActiveLow"] = settings_.pins.dacPowerActiveLow;

  root["webPasswordSet"] = !settings_.webPassword.isEmpty();
  root["audioKeySet"] = !settings_.audioKey.isEmpty();
  if (includeSecrets) {
    root["audioKey"] = settings_.audioKey;  // nur für den Flash, nie über die Weboberfläche
    wifi["apPassword"] = settings_.apPassword;
    root["webPassword"] = settings_.webPassword;
  }
}

void SettingsStore::toJson(JsonObject root) {
  auto guard = lock();
  serialize(root, false);
}

bool SettingsStore::mergeJson(JsonObjectConst changes) {
  auto guard = lock();
  bool restartNeeded = false;
  DspParams& dsp = settings_.dsp;

  if (changes["name"].is<const char*>()) {
    String name = changes["name"].as<const char*>();
    name.trim();
    if (!name.isEmpty()) settings_.name = truncateUtf8(name, 40);
  }
  if (changes["hostname"].is<const char*>()) {
    const String hostname = sanitizeHostname(changes["hostname"].as<const char*>());
    if (hostname != settings_.hostname) {
      settings_.hostname = hostname;
      restartNeeded = true;
    }
  }

  if (changes["volume"].is<float>()) dsp.volume = clampFloat(changes["volume"].as<float>(), 0.f, 1.f);
  if (changes["muted"].is<bool>()) dsp.muted = changes["muted"].as<bool>();
  if (changes["balance"].is<float>()) dsp.balance = clampFloat(changes["balance"].as<float>(), -1.f, 1.f);
  if (changes["mono"].is<bool>()) dsp.mono = changes["mono"].as<bool>();
  if (changes["swap"].is<bool>()) dsp.swapChannels = changes["swap"].as<bool>();
  if (changes["limiter"].is<bool>()) dsp.limiter = changes["limiter"].as<bool>();
  if (changes["autoLatency"].is<bool>()) dsp.autoLatency = changes["autoLatency"].as<bool>();
  if (changes["surround"].is<bool>()) dsp.surround = changes["surround"].as<bool>();
  if (changes["adaptivePackets"].is<bool>()) dsp.adaptivePackets = changes["adaptivePackets"].as<bool>();
  if (changes["linkPriority"].is<int>()) dsp.linkPriority = static_cast<uint8_t>(constrain(changes["linkPriority"].as<int>(), 0, 2));
  if (changes["maxBits"].is<int>()) {
    const int bits = changes["maxBits"].as<int>();
    dsp.maxBitsLimit = static_cast<uint8_t>(bits <= 16 ? 16 : (bits <= 24 ? 24 : 32));
  }
  applyMixChanges(changes["mix"], dsp);
  if (changes["surroundRoom"].is<float>()) dsp.surroundRoom = clampFloat(changes["surroundRoom"].as<float>(), 0.f, 1.f);
  if (changes["latencyMs"].is<int>()) {
    dsp.latencyMs = static_cast<uint32_t>(constrain(changes["latencyMs"].as<int>(), 5, 800));
  }

  JsonObjectConst eq = changes["eq"];
  if (!eq.isNull()) {
    if (eq["on"].is<bool>()) dsp.eqEnabled = eq["on"].as<bool>();
    if (eq["preamp"].is<float>()) dsp.preampDb = clampFloat(eq["preamp"].as<float>(), -24.f, 12.f);
    JsonArrayConst bands = eq["bands"];
    if (bands.size() == kEqBands) {
      for (int i = 0; i < kEqBands; ++i) {
        dsp.eqGainsDb[i] = clampFloat(bands[i].as<float>(), -kEqMaxDb, kEqMaxDb);
      }
    }
  }

  JsonArrayConst presets = changes["eqPresets"];
  if (!presets.isNull()) {
    settings_.eqPresets.clear();
    for (JsonObjectConst item : presets) {
      if (settings_.eqPresets.size() >= kMaxEqPresets) break;
      JsonArrayConst gains = item["bands"];
      if (!item["name"].is<const char*>() || gains.size() != kEqBands) continue;
      EqPreset preset;
      preset.name = truncateUtf8(item["name"].as<const char*>(), 24);
      for (int i = 0; i < kEqBands; ++i) preset.gains[i] = clampFloat(gains[i].as<float>(), -kEqMaxDb, kEqMaxDb);
      settings_.eqPresets.push_back(preset);
    }
  }

  JsonObjectConst wifi = changes["wifi"];
  if (!wifi.isNull()) {
    if (wifi["apSsid"].is<const char*>()) {
      String ssid = wifi["apSsid"].as<const char*>();
      ssid.trim();
      if (!ssid.isEmpty() && ssid.length() <= 32 && ssid != settings_.apSsid) {
        settings_.apSsid = ssid;
        restartNeeded = true;
      }
    }
    if (wifi["apPassword"].is<const char*>()) {
      const String password = wifi["apPassword"].as<const char*>();
      // WPA2 verlangt 8 bis 63 Zeichen. Kürzere Eingaben würden den Hotspot unbrauchbar machen.
      if (password.length() >= 8 && password.length() <= 63 && password != settings_.apPassword) {
        settings_.apPassword = password;
        restartNeeded = true;
      }
    }
    if (wifi["apChannel"].is<int>()) {
      const int channel = constrain(wifi["apChannel"].as<int>(), 1, 13);
      if (channel != settings_.apChannel) {
        settings_.apChannel = channel;
        restartNeeded = true;
      }
    }
    if (wifi["forceAp"].is<bool>()) settings_.forceAp = wifi["forceAp"].as<bool>();
    if (wifi["apWithSta"].is<bool>()) settings_.apWithSta = wifi["apWithSta"].as<bool>();
    if (wifi["txPower"].is<int>()) {
      const int power = constrain(wifi["txPower"].as<int>(), 8, 20);
      if (power != settings_.txPowerDbm) {
        settings_.txPowerDbm = power;
        restartNeeded = true;
      }
    }
    // Nur beim Laden aus dem Flash: Liste samt Passwörtern. Die Weboberfläche nutzt /api/wifi/*.
    JsonArrayConst networks = wifi["networks"];
    if (!networks.isNull() && networks.size() > 0 && networks[0].is<JsonObjectConst>()) {
      settings_.networks.clear();
      for (JsonObjectConst item : networks) {
        if (settings_.networks.size() >= kMaxSavedNetworks) break;
        if (!item["ssid"].is<const char*>()) continue;
        settings_.networks.push_back({item["ssid"].as<const char*>(), item["password"] | ""});
      }
    }
  }

  JsonObjectConst pins = changes["pins"];
  if (!pins.isNull()) {
    // Ungültige Pins werden stillschweigend verworfen; die Oberfläche bietet nur gültige an.
    const auto updatePin = [&](const char* key, int& field, bool optional) {
      if (!pins[key].is<int>()) return;
      const int pin = pins[key].as<int>();
      if (pin != field && isUsablePin(pin, optional)) {
        field = pin;
        restartNeeded = true;
      }
    };
    updatePin("bck", settings_.pins.bck, false);
    updatePin("lrck", settings_.pins.lrck, false);
    updatePin("dout", settings_.pins.dout, false);
    updatePin("mclk", settings_.pins.mclk, true);
    updatePin("mute", settings_.pins.mute, true);
    updatePin("led", settings_.pins.led, true);
    updatePin("battery", settings_.pins.battery, true);
    updatePin("dacPower", settings_.pins.dacPower, true);
    updatePin("dacPower2", settings_.pins.dacPower2, true);
    if (pins["dacPowerActiveLow"].is<bool>() && pins["dacPowerActiveLow"].as<bool>() != settings_.pins.dacPowerActiveLow) {
      settings_.pins.dacPowerActiveLow = pins["dacPowerActiveLow"].as<bool>();
      restartNeeded = true;
    }
  }

  if (changes["audioKey"].is<const char*>()) {
    settings_.audioKey = String(changes["audioKey"].as<const char*>()).substring(0, 63);
  }
  if (changes["ecoIdle"].is<bool>()) settings_.ecoIdle = changes["ecoIdle"].as<bool>();
  if (changes["sleepNoLinkMin"].is<int>()) settings_.sleepNoLinkMin = constrain(changes["sleepNoLinkMin"].as<int>(), 0, 120);
  if (changes["lightSleepMin"].is<int>()) settings_.lightSleepMin = constrain(changes["lightSleepMin"].as<int>(), 0, 1440);
  if (changes["ledMode"].is<int>()) settings_.ledMode = constrain(changes["ledMode"].as<int>(), 0, 2);
  JsonObjectConst rooms = changes["rooms"];
  if (!rooms.isNull()) {
    JsonArrayConst members = rooms["members"];
    if (!members.isNull()) {
      settings_.roomMembers.clear();
      for (JsonVariantConst member : members) {
        // Nur gültige IPv4-Adressen, höchstens 6 Räume (Funkzeit: je Raum ~2,3 Mbit/s vom Leiter)
        IPAddress address;
        if (member.is<const char*>() && address.fromString(member.as<const char*>()) && settings_.roomMembers.size() < 6) {
          settings_.roomMembers.push_back(address.toString());
        }
      }
    }
    if (rooms["delayMs"].is<int>()) settings_.roomDelayMs = constrain(rooms["delayMs"].as<int>(), 60, 400);
    if (rooms["groupId"].is<uint32_t>()) settings_.roomGroupId = rooms["groupId"].as<uint32_t>();
  }
  if (settings_.roomGroupId == 0) settings_.roomGroupId = esp_random() | 1;
  if (changes["webPassword"].is<const char*>()) {
    settings_.webPassword = String(changes["webPassword"].as<const char*>()).substring(0, 63);
  }

  markDirty();
  return restartNeeded;
}

void SettingsStore::load() {
  Preferences preferences;
  if (!preferences.begin(kNvsNamespace, true)) return;  // erster Start: Namensraum gibt es noch nicht
  const String text = preferences.getString(kNvsKey, "");
  preferences.end();
  if (text.isEmpty()) return;

  JsonDocument document;
  if (deserializeJson(document, text) != DeserializationError::Ok) {
    log_e("Gespeicherte Einstellungen sind beschädigt, nutze Standardwerte");
    return;
  }
  mergeJson(document.as<JsonObjectConst>());
  dirty_ = false;  // Gerade erst geladen, nichts zu schreiben.
}

void SettingsStore::markDirty() {
  auto guard = lock();
  dirty_ = true;
  lastChangeMs_ = millis();
}

void SettingsStore::saveNow() {
  auto guard = lock();
  JsonDocument document;
  serialize(document.to<JsonObject>(), true);
  String text;
  serializeJson(document, text);

  Preferences preferences;
  if (preferences.begin(kNvsNamespace, false)) {
    if (preferences.putString(kNvsKey, text) == 0) log_e("Einstellungen konnten nicht gespeichert werden");
    preferences.end();
  }
  dirty_ = false;
}

void SettingsStore::loop() {
  auto guard = lock();
  if (dirty_ && millis() - lastChangeMs_ >= kSaveDelayMs) saveNow();
}

void SettingsStore::factoryReset() {
  auto guard = lock();
  Preferences preferences;
  if (preferences.begin(kNvsNamespace, false)) {
    preferences.clear();
    preferences.end();
  }
  applyDefaults();
  dirty_ = false;
}

}  // namespace skyaudio
