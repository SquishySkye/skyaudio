#include <esp_core_dump.h>
#include "web_server.h"

#include <lwip/sockets.h>

#include "battery.h"
#include "power.h"

#include <Update.h>
#include <esp_heap_caps.h>
#include <mbedtls/base64.h>

#include <memory>

#include "web_page.h"
#include "safe_mode.h"

namespace skyaudio {

namespace {

constexpr size_t kMaxJsonBody = 8192;
constexpr size_t kUploadChunk = 4096;

WebServer* activeServer = nullptr;

esp_err_t sendJson(httpd_req_t* request, const JsonDocument& document, const char* status = "200 OK") {
  String body;
  serializeJson(document, body);
  httpd_resp_set_status(request, status);
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(request, body.c_str(), body.length());
}

esp_err_t sendError(httpd_req_t* request, const char* status, const char* message) {
  JsonDocument document;
  document["ok"] = false;
  document["error"] = message;
  return sendJson(request, document, status);
}

esp_err_t sendOk(httpd_req_t* request, bool restartNeeded = false) {
  JsonDocument document;
  document["ok"] = true;
  if (restartNeeded) document["restartNeeded"] = true;
  return sendJson(request, document);
}

// Liest den JSON-Körper einer Anfrage. false heißt: Fehlerantwort wurde schon geschickt.
bool readJsonBody(httpd_req_t* request, JsonDocument& document) {
  if (request->content_len == 0 || request->content_len > kMaxJsonBody) {
    sendError(request, "400 Bad Request", "Ungültige Länge");
    return false;
  }
  std::unique_ptr<char[]> body(new char[request->content_len + 1]);
  size_t received = 0;
  while (received < request->content_len) {
    const int chunk = httpd_req_recv(request, body.get() + received, request->content_len - received);
    if (chunk == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (chunk <= 0) {
      sendError(request, "400 Bad Request", "Übertragung abgebrochen");
      return false;
    }
    received += static_cast<size_t>(chunk);
  }
  if (deserializeJson(document, body.get(), request->content_len) != DeserializationError::Ok ||
      !document.is<JsonObject>()) {
    sendError(request, "400 Bad Request", "Ungültiges JSON");
    return false;
  }
  return true;
}

const char* streamStateName(StreamState state) {
  switch (state) {
    case StreamState::Playing: return "playing";
    case StreamState::Buffering: return "buffering";
    default: return "idle";
  }
}

// Vergleich in konstanter Zeit: Die Antwortdauer verrät nichts über das Passwort.
bool safeEquals(const String& a, const String& b) {
  if (a.length() != b.length()) return false;
  uint8_t difference = 0;
  for (size_t i = 0; i < a.length(); ++i) difference |= static_cast<uint8_t>(a[i] ^ b[i]);
  return difference == 0;
}

}  // namespace

// --- Wächter ---

// HTTP-Basic-Prüfung, falls ein Web-Passwort gesetzt ist. Der Benutzername ist egal.
bool WebServer::checkAuthorized(httpd_req_t* request) {
  String password;
  {
    auto guard = store_->lock();
    password = store_->settings().webPassword;
  }
  if (password.isEmpty()) return true;

  char header[160] = "";
  bool valid = false;
  if (httpd_req_get_hdr_value_str(request, "Authorization", header, sizeof(header)) == ESP_OK &&
      strncmp(header, "Basic ", 6) == 0) {
    unsigned char decoded[120];
    size_t decodedLength = 0;
    if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &decodedLength,
                              reinterpret_cast<const unsigned char*>(header + 6), strlen(header + 6)) == 0) {
      decoded[decodedLength] = 0;
      const char* colon = strchr(reinterpret_cast<const char*>(decoded), ':');
      valid = colon != nullptr && safeEquals(String(colon + 1), password);
    }
  }
  if (!valid) {
    httpd_resp_set_status(request, "401 Unauthorized");
    httpd_resp_set_hdr(request, "WWW-Authenticate", "Basic realm=\"SkyAudio\"");
    httpd_resp_send(request, "Passwort erforderlich", HTTPD_RESP_USE_STRLEN);
  }
  return valid;
}

// Fremde Webseiten dürfen das Gerät nicht über den Browser des Nutzers steuern (CSRF). Ein eigener
// Header zwingt den Browser zu einer Vorabfrage, die wir nie beantworten. Unsere Seite und die Sender
// setzen ihn einfach mit.
bool WebServer::checkPostGuard(httpd_req_t* request) {
  char value[4] = "";
  if (httpd_req_get_hdr_value_str(request, "X-SkyAudio", value, sizeof(value)) != ESP_OK) {
    sendError(request, "403 Forbidden", "Header X-SkyAudio fehlt");
    return false;
  }
  return true;
}

// --- Seiten ---

esp_err_t WebServer::handleIndex(httpd_req_t* request) {
  lastUiMs_ = millis();  // Bedienung: wach bleiben (siehe uiActive)
  if (!checkAuthorized(request)) return ESP_OK;
  httpd_resp_set_type(request, "text/html; charset=utf-8");
  httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
  return httpd_resp_send(request, reinterpret_cast<const char*>(kWebPage), kWebPageSize);
}

// Alles Unbekannte: Im Hotspot leitet das Handys und Laptops auf die Oberfläche um (Anmeldeseite).
esp_err_t WebServer::handleNotFound(httpd_req_t* request) {
  if (strncmp(request->uri, "/api/", 5) == 0) {
    return sendError(request, "404 Not Found", "Unbekannte Route");
  }
  // Umleiten auf die Adresse, auf der die Anfrage ankam: Im Hotspot ist das 192.168.4.1, im Heimnetz die
  // dortige Adresse. Läuft beides gleichzeitig (Hotspot im Heim-WLAN), käme ein Handy am Hotspot an die
  // Heimnetz-Adresse sonst gar nicht heran.
  String host = wifi_->localIp();
  sockaddr_storage local = {};
  socklen_t length = sizeof(local);
  if (getsockname(httpd_req_to_sockfd(request), reinterpret_cast<sockaddr*>(&local), &length) == 0) {
    char text[INET6_ADDRSTRLEN] = "";
    if (local.ss_family == AF_INET) {
      inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&local)->sin_addr, text, sizeof(text));
    } else if (local.ss_family == AF_INET6) {
      // lwIP meldet IPv4 teils als IPv4-gemappte IPv6-Adresse (::ffff:a.b.c.d): die IPv4-Hälfte nehmen
      const auto* v6 = reinterpret_cast<sockaddr_in6*>(&local);
      const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&v6->sin6_addr);
      snprintf(text, sizeof(text), "%u.%u.%u.%u", bytes[12], bytes[13], bytes[14], bytes[15]);
    }
    if (text[0] != 0 && strcmp(text, "0.0.0.0") != 0) host = text;
  }
  const String target = "http://" + host + "/";
  httpd_resp_set_status(request, "302 Found");
  httpd_resp_set_hdr(request, "Location", target.c_str());
  return httpd_resp_send(request, nullptr, 0);
}

// --- Abfragen ---

esp_err_t WebServer::handleStatus(httpd_req_t* request) {
  const StreamStats stats = audio_->core().stats();
  JsonDocument document;

  {
    auto guard = store_->lock();
    document["name"] = store_->settings().name;
    document["hostname"] = store_->settings().hostname;
    document["volume"] = store_->settings().dsp.volume;
    document["muted"] = store_->settings().dsp.muted;
  }
  document["firmware"] = SKYAUDIO_VERSION;
  document["uptimeS"] = millis() / 1000;
  document["safeMode"] = SafeMode::active();
  document["resetReason"] = static_cast<int>(esp_reset_reason());  // 4 = Panic, 5/6/7 = Watchdog, 9 = Brownout
  document["lowBattery"] = esp_reset_reason() == ESP_RST_BROWNOUT;  // Brownout: Akku fast leer, Sendeleistung begrenzt
  document["heapFree"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  document["psram"] = audio_->hasPsram();
  document["maxLatencyMs"] = audio_->core().maxLatencyMs();
  document["dspLoad"] = audio_->dspLoadPercent();
  document["outputPaused"] = audio_->outputPaused();  // I2S und DAC ruhen (kein Ton)
  document["dspLoadPeak"] = audio_->takeDspLoadPeak();
  wifi_->statusJson(document["wifi"].to<JsonObject>());
  if (battery_ != nullptr) battery_->statusJson(document["battery"].to<JsonObject>());
  if (power_ != nullptr) power_->statusJson(document["power"].to<JsonObject>());

  JsonObject stream = document["stream"].to<JsonObject>();
  stream["state"] = streamStateName(stats.state);
  stream["rate"] = stats.sampleRate;
  stream["bits"] = stats.format == static_cast<uint8_t>(SampleFormat::S32) ? 32
                   : stats.format == static_cast<uint8_t>(SampleFormat::S24) ? 24 : 16;
  stream["maxBits"] = stats.maxBits;
  stream["sender"] = stats.senderId;
  stream["packets"] = stats.packets;
  stream["bytes"] = stats.bytes;
  stream["late"] = stats.latePackets;
  stream["rejected"] = stats.rejectedPackets;
  stream["malformed"] = stats.malformedPackets;
  stream["concealedFrames"] = stats.concealedFrames;
  stream["underruns"] = stats.underruns;
  stream["resyncs"] = stats.resyncs;
  stream["fillMs"] = stats.fillFrames * 1000.0 / stats.sampleRate;
  stream["targetMs"] = stats.targetFrames * 1000.0 / stats.sampleRate;
  stream["clockPpm"] = stats.clockPpm;
  stream["peakL"] = stats.peakLeft;
  stream["peakR"] = stats.peakRight;
  stream["encrypted"] = audio_->encryptionRequired();
  stream["linkLevel"] = stats.linkLevel;        // 0 gut, 1 mittel, 2 schwach
  stream["packMultiplier"] = stats.packMultiplier;
  stream["nackedFrames"] = audio_->core().nackedFrames();  // nachgeforderte Frames (fehlende Pakete)

  // Alle gerade belegten Spuren (mehrere Geräte gleichzeitig), für die Karte "Quellen".
  LaneInfo lanes[AudioCore::kMaxLanes];
  const int laneCount = audio_->core().lanes(lanes, AudioCore::kMaxLanes);
  JsonArray sources = document["sources"].to<JsonArray>();
  static const char* const kRoles[] = {"normal", "vorrang", "leiser", "stumm", "pausiert"};
  for (int i = 0; i < laneCount; ++i) {
    const LaneInfo& lane = lanes[i];
    JsonObject source = sources.add<JsonObject>();
    char id[17];
    snprintf(id, sizeof(id), "%08lx%08lx", static_cast<unsigned long>(lane.deviceId >> 32),
             static_cast<unsigned long>(lane.deviceId & 0xFFFFFFFFu));
    source["id"] = lane.deviceId == 0 ? "" : id;  // leer: Sender ohne Gerätekennung (ältere Version)
    source["name"] = lane.name[0] != 0 ? lane.name : "Unbekanntes Gerät";
    source["state"] = lane.state == StreamState::Playing ? "playing" : (lane.state == StreamState::Buffering ? "buffering" : "idle");
    source["rate"] = lane.sampleRate;
    source["bits"] = lane.format == static_cast<uint8_t>(SampleFormat::S32) ? 32
                     : lane.format == static_cast<uint8_t>(SampleFormat::S24) ? 24 : 16;
    source["level"] = lane.level;
    source["gain"] = lane.gain;
    source["role"] = kRoles[lane.role < 5 ? lane.role : 0];
    source["fillMs"] = lane.fillFrames * 1000.0 / (lane.sampleRate ? lane.sampleRate : 48000);
    source["underruns"] = lane.underruns;
  }
  document["maxSources"] = audio_->core().laneCount();
  audio_->roomStatusJson(document["room"].to<JsonObject>());  // mehrere Räume: Rolle, Mitglieder, Synchronität
  stream["authFailed"] = audio_->authFailures();
  return sendJson(request, document);
}

esp_err_t WebServer::handleGetConfig(httpd_req_t* request) {
  if (!checkAuthorized(request)) return ESP_OK;
  JsonDocument document;
  store_->toJson(document.to<JsonObject>());
  return sendJson(request, document);
}

// --- Absturz-Diagnose ---
// Bei einem Absturz legt ESP-IDF ein Speicherabbild in die coredump-Partition. Hier nur die Zusammenfassung:
// Task, Programmzähler und Aufrufkette. Die Adressen lassen sich mit addr2line und der passenden firmware.elf
// in Datei und Zeile übersetzen.
esp_err_t WebServer::handleCrash(httpd_req_t* request) {
  if (!checkAuthorized(request)) return ESP_OK;
  JsonDocument document;
  document["resetReason"] = static_cast<int>(esp_reset_reason());
  esp_core_dump_summary_t summary = {};
  if (esp_core_dump_image_check() == ESP_OK && esp_core_dump_get_summary(&summary) == ESP_OK) {
    document["task"] = summary.exc_task;
    document["pc"] = String(summary.exc_pc, HEX);
    document["cause"] = summary.ex_info.exc_cause;
    document["vaddr"] = String(summary.ex_info.exc_vaddr, HEX);
    document["corrupted"] = summary.exc_bt_info.corrupted;
    JsonArray trace = document["backtrace"].to<JsonArray>();
    for (uint32_t i = 0; i < summary.exc_bt_info.depth && i < 16; ++i) trace.add(String(summary.exc_bt_info.bt[i], HEX));
  } else {
    document["dump"] = false;
  }
  return sendJson(request, document);
}

esp_err_t WebServer::handleCrashClear(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  esp_core_dump_image_erase();
  return sendOk(request, false);
}

// --- Änderungen ---

void WebServer::pushDspToAudio() {
  DspParams params;
  {
    auto guard = store_->lock();
    params = store_->settings().dsp;
  }
  params.latencyMs = min(params.latencyMs, audio_->core().maxLatencyMs());
  audio_->core().setParams(params);
}

esp_err_t WebServer::handlePostConfig(httpd_req_t* request) {
  lastUiMs_ = millis();  // Bedienung: wach bleiben (siehe uiActive)
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  JsonDocument document;
  if (!readJsonBody(request, document)) return ESP_OK;

  // Listen mit Passwörtern kommen nur aus dem eigenen Speicher, nicht über das Netz.
  if (document["wifi"].is<JsonObject>()) document["wifi"].remove("networks");

  const bool restartNeeded = store_->mergeJson(document.as<JsonObjectConst>());
  pushDspToAudio();
  if (document["audioKey"].is<const char*>()) {
    String key;
    {
      auto guard = store_->lock();
      key = store_->settings().audioKey;
    }
    audio_->setAudioKey(key);  // sofort wirksam, ohne Neustart
  }
  if (document["wifi"]["forceAp"].is<bool>() || document["wifi"]["apWithSta"].is<bool>()) wifi_->requestApply();
  return sendOk(request, restartNeeded);
}

// Eigene Route ohne Passwort: So können Sender die Lautstärke regeln, ohne das Web-Passwort zu kennen.
esp_err_t WebServer::handleVolume(httpd_req_t* request) {
  lastUiMs_ = millis();  // Bedienung: wach bleiben (siehe uiActive)
  if (!checkPostGuard(request)) return ESP_OK;
  JsonDocument document;
  if (!readJsonBody(request, document)) return ESP_OK;

  JsonDocument allowed;
  if (document["volume"].is<float>()) allowed["volume"] = document["volume"];
  if (document["muted"].is<bool>()) allowed["muted"] = document["muted"];
  store_->mergeJson(allowed.as<JsonObjectConst>());
  pushDspToAudio();
  return sendOk(request);
}

esp_err_t WebServer::handleScanStart(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  wifi_->requestScan();
  return sendOk(request);
}

esp_err_t WebServer::handleScanResults(httpd_req_t* request) {
  if (!checkAuthorized(request)) return ESP_OK;
  JsonDocument document;
  document["running"] = wifi_->scanRunning();
  JsonArray networks = document["networks"].to<JsonArray>();
  for (const ScanResult& result : wifi_->scanResults()) {
    JsonObject item = networks.add<JsonObject>();
    item["ssid"] = result.ssid;
    item["rssi"] = result.rssi;
    item["channel"] = result.channel;
    item["secure"] = result.secure;
    item["known"] = result.known;
  }
  return sendJson(request, document);
}

esp_err_t WebServer::handleWifiAdd(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  JsonDocument document;
  if (!readJsonBody(request, document)) return ESP_OK;

  const String ssid = document["ssid"] | "";
  const String password = document["password"] | "";
  if (ssid.isEmpty() || ssid.length() > 32 || password.length() > 63 ||
      (!password.isEmpty() && password.length() < 8)) {
    return sendError(request, "400 Bad Request", "SSID 1–32 Zeichen, Passwort leer oder 8–63 Zeichen");
  }
  {
    auto guard = store_->lock();
    auto& networks = store_->settings().networks;
    bool updated = false;
    for (SavedNetwork& network : networks) {
      if (network.ssid == ssid) {
        network.password = password;
        updated = true;
      }
    }
    if (!updated) {
      if (networks.size() >= kMaxSavedNetworks) return sendError(request, "400 Bad Request", "Maximal 8 Netze");
      networks.push_back({ssid, password});
    }
  }
  // Sofort speichern: Zugangsdaten sollen einen Neustart auch dann überleben, wenn er gleich passiert.
  store_->saveNow();
  wifi_->requestConnect(ssid);
  return sendOk(request);
}

esp_err_t WebServer::handleWifiRemove(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  JsonDocument document;
  if (!readJsonBody(request, document)) return ESP_OK;
  const String ssid = document["ssid"] | "";
  {
    auto guard = store_->lock();
    auto& networks = store_->settings().networks;
    for (auto it = networks.begin(); it != networks.end(); ++it) {
      if (it->ssid == ssid) {
        networks.erase(it);
        break;
      }
    }
  }
  store_->saveNow();
  return sendOk(request);
}

esp_err_t WebServer::handleWifiConnect(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  JsonDocument document;
  if (!readJsonBody(request, document)) return ESP_OK;
  wifi_->requestConnect(document["ssid"] | "");
  return sendOk(request);
}

esp_err_t WebServer::handleTestTone(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  audio_->startTestTone();
  return sendOk(request);
}

// Verdrahtung prüfen (POST, weil der DAC-Strom beim Messen kurz aussetzt). Optional {"pin": n}: zusätzlich horchen,
// ob an diesem nicht eingetragenen Pin schon Spannung von außen liegt.
esp_err_t WebServer::handlePinCheck(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  JsonDocument body;
  if (!readJsonBody(request, body)) return ESP_OK;
  const PinConfig& pins = audio_->pins();
  JsonDocument document;
  const std::pair<const char*, int> lines[] = {{"bck", pins.bck}, {"lrck", pins.lrck}, {"dout", pins.dout}};
  for (const auto& [name, pin] : lines) {
    const auto activity = audio_->probePin(pin);
    JsonObject line = document[name].to<JsonObject>();
    line["pin"] = activity.pin;
    line["highShare"] = activity.highShare;
    line["transitions"] = activity.transitions;
  }
  const int powerPin = body["pin"] | pins.dacPower;
  const bool used = powerPin == pins.bck || powerPin == pins.lrck || powerPin == pins.dout;
  // Nur echte Messpins des ADC1 (GPIO1–10), keine Tonleitung und nicht den Akku-Messpin umstellen
  if (powerPin >= 1 && powerPin <= 10 && !used && powerPin != pins.battery) {
    const auto power = audio_->probePower(powerPin);
    JsonObject line = document["power"].to<JsonObject>();
    line["pin"] = power.pin;
    line["external"] = power.externallyPowered;
    line["minMv"] = power.minMv;
    line["avgMv"] = power.avgMv;
    line["maxMv"] = power.maxMv;
  }
  return sendJson(request, document);
}

esp_err_t WebServer::handleRestart(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  store_->saveNow();
  restartAtMs_ = millis() + 500;
  return sendOk(request);
}

esp_err_t WebServer::handleFactoryReset(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  store_->factoryReset();
  restartAtMs_ = millis() + 500;
  return sendOk(request);
}

// Firmware-Update: Die rohe .bin-Datei kommt direkt im Anfragekörper (fetch mit File bzw. curl --data-binary).
esp_err_t WebServer::handleFirmwareUpload(httpd_req_t* request) {
  if (!checkAuthorized(request) || !checkPostGuard(request)) return ESP_OK;
  if (request->content_len == 0) return sendError(request, "400 Bad Request", "Datei fehlt");

  if (!Update.begin(request->content_len, U_FLASH)) {
    return sendError(request, "500 Internal Server Error", Update.errorString());
  }
  std::unique_ptr<uint8_t[]> buffer(new uint8_t[kUploadChunk]);
  size_t remaining = request->content_len;
  while (remaining > 0) {
    lastUiMs_ = millis();  // Update läuft: nicht mittendrin in den Tiefschlaf gehen
    const int chunk = httpd_req_recv(request, reinterpret_cast<char*>(buffer.get()), min(remaining, kUploadChunk));
    if (chunk == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (chunk <= 0) {
      Update.abort();
      return sendError(request, "400 Bad Request", "Übertragung abgebrochen");
    }
    if (Update.write(buffer.get(), static_cast<size_t>(chunk)) != static_cast<size_t>(chunk)) {
      const String message = Update.errorString();
      Update.abort();
      return sendError(request, "500 Internal Server Error", message.c_str());
    }
    remaining -= static_cast<size_t>(chunk);
  }
  // Update.end prüft die Signaturlänge und den Bild-Header: Eine falsche Datei wird nicht aktiviert.
  if (!Update.end(true)) {
    return sendError(request, "400 Bad Request", Update.errorString());
  }
  store_->saveNow();
  restartAtMs_ = millis() + 800;
  return sendOk(request);
}

// --- Routing ---

// Der IDF-Server ruft freie Funktionen auf; über activeServer geht es in die jeweilige Methode.
#define ROUTE(method_name)                                                 \
  [](httpd_req_t* request) -> esp_err_t { return activeServer->method_name(request); }

esp_err_t notFoundEntry(httpd_req_t* request, httpd_err_code_t) {
  return activeServer->handleNotFound(request);
}

void WebServer::registerRoutes() {
  const auto add = [this](const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*)) {
    httpd_uri_t route = {};
    route.uri = uri;
    route.method = method;
    route.handler = handler;
    httpd_register_uri_handler(server_, &route);
  };

  add("/", HTTP_GET, ROUTE(handleIndex));
  add("/api/status", HTTP_GET, ROUTE(handleStatus));
  add("/api/config", HTTP_GET, ROUTE(handleGetConfig));
  add("/api/config", HTTP_POST, ROUTE(handlePostConfig));
  add("/api/volume", HTTP_POST, ROUTE(handleVolume));
  add("/api/wifi/scan", HTTP_POST, ROUTE(handleScanStart));
  add("/api/wifi/scan", HTTP_GET, ROUTE(handleScanResults));
  add("/api/wifi/add", HTTP_POST, ROUTE(handleWifiAdd));
  add("/api/wifi/remove", HTTP_POST, ROUTE(handleWifiRemove));
  add("/api/wifi/connect", HTTP_POST, ROUTE(handleWifiConnect));
  add("/api/test-tone", HTTP_POST, ROUTE(handleTestTone));
  add("/api/pin-check", HTTP_POST, ROUTE(handlePinCheck));
  add("/api/restart", HTTP_POST, ROUTE(handleRestart));
  add("/api/factory-reset", HTTP_POST, ROUTE(handleFactoryReset));
  add("/api/crash", HTTP_GET, ROUTE(handleCrash));
  add("/api/crash/clear", HTTP_POST, ROUTE(handleCrashClear));
  add("/update", HTTP_POST, ROUTE(handleFirmwareUpload));
  add("/api/rooms/scan", HTTP_GET, ROUTE(handleRoomScan));
  add("/api/rooms/leave", HTTP_POST, ROUTE(handleRoomLeave));

  // Pegel per WebSocket statt per Abfrage: 30 HTTP-Anfragen pro Sekunde kosteten Funkzeit und Server-Task,
  // ein offener Socket mit 2-Byte-Nachrichten fast nichts.
  httpd_uri_t levels = {};
  levels.uri = "/api/levels";
  levels.method = HTTP_GET;
  levels.handler = ROUTE(handleLevels);
  levels.is_websocket = true;
  httpd_register_uri_handler(server_, &levels);
  httpd_register_err_handler(server_, HTTPD_404_NOT_FOUND, notFoundEntry);
}

bool WebServer::begin(SettingsStore& store, WifiManager& wifi, AudioEngine& audio) {
  store_ = &store;
  wifi_ = &wifi;
  audio_ = &audio;
  activeServer = this;

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_uri_handlers = 24;
  config.stack_size = 8192;           // JSON-Bearbeitung und Update brauchen Platz
  config.core_id = 0;                 // Kern 1 gehört dem Audio
  config.task_priority = 5;
  config.lru_purge_enable = true;     // Anmeldeseiten-Prüfungen von Handys belegen sonst alle Verbindungen
  config.max_open_sockets = 7;
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;
  if (httpd_start(&server_, &config) != ESP_OK) {
    log_e("Webserver konnte nicht starten");
    return false;
  }
  registerRoutes();
  return true;
}

// --- Mehrere Räume ---

esp_err_t WebServer::handleRoomScan(httpd_req_t* request) {
  if (!checkAuthorized(request)) return ESP_OK;
  lastUiMs_ = millis();
  JsonDocument document;
  audio_->scanRooms(document["found"].to<JsonArray>());
  return sendJson(request, document);
}

esp_err_t WebServer::handleRoomLeave(httpd_req_t* request) {
  if (!checkPostGuard(request)) return ESP_OK;
  lastUiMs_ = millis();
  audio_->leaveRoomGroup();
  return sendOk(request);
}

// --- Pegel-WebSocket ---

esp_err_t WebServer::handleLevels(httpd_req_t* request) {
  // Handschlag: Dieselbe Anmeldung wie für die übrigen Seiten (Browser schicken Basic-Auth auch hier mit).
  if (request->method == HTTP_GET) return checkAuthorized(request) ? ESP_OK : ESP_FAIL;

  // Der Browser schickt nichts Nützliches; Nachrichten (z. B. Ping/Close) trotzdem lesen, sonst hängt der Socket.
  httpd_ws_frame_t frame = {};
  if (httpd_ws_recv_frame(request, &frame, 0) != ESP_OK) return ESP_FAIL;
  uint8_t scratch[16];
  while (frame.len > 0) {
    const size_t chunk = frame.len < sizeof(scratch) ? frame.len : sizeof(scratch);
    httpd_ws_frame_t part = {};
    part.payload = scratch;
    if (httpd_ws_recv_frame(request, &part, chunk) != ESP_OK) return ESP_FAIL;
    frame.len -= chunk;
  }
  return ESP_OK;
}

void WebServer::sendLevelsWork(void* context) {
  auto* self = static_cast<WebServer*>(context);
  self->levelsWorkQueued_ = false;
  int fds[8];
  size_t count = sizeof(fds) / sizeof(fds[0]);
  if (httpd_get_client_list(self->server_, &count, fds) != ESP_OK) return;
  httpd_ws_frame_t frame = {};
  frame.type = HTTPD_WS_TYPE_BINARY;
  frame.payload = self->levels_;
  frame.len = sizeof(self->levels_);
  for (size_t i = 0; i < count; i++) {
    if (httpd_ws_get_fd_info(self->server_, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET) continue;
    // Klappt das Senden nicht (Browser weg, Funk abgerissen), Socket schließen statt es weiter zu versuchen.
    if (httpd_ws_send_frame_async(self->server_, fds[i], &frame) != ESP_OK) httpd_sess_trigger_close(self->server_, fds[i]);
  }
}

void WebServer::loop() {
  // ~30 Bilder pro Sekunde bei gutem Funk. Bei mittlerem/schwachem Signal nur 10: Jede WebSocket-Nachricht kostet
  // eine eigene Funkübertragung samt TCP-Quittung, und die Sendezeit soll dann dem Ton gehören.
  const uint32_t kFrameMs = levelsSlow_ ? 100 : 33;
  const uint32_t now = millis();
  if (server_ == nullptr || now - lastLevelsTickMs_ < kFrameMs || levelsWorkQueued_) return;
  // Festes Raster statt "jetzt": Die Hauptschleife läuft in ~10-ms-Schritten, mit "= now" würden aus 33 ms
  // sonst 40 ms (25 Bilder/s). Nach einer langen Pause nicht nachholen, sondern neu ansetzen.
  lastLevelsTickMs_ = now - lastLevelsTickMs_ > 3 * kFrameMs ? now : lastLevelsTickMs_ + kFrameMs;

  // Keine offene Weboberfläche: gar nichts tun (auch keinen Auftrag an den Server-Task).
  int fds[8];
  size_t count = sizeof(fds) / sizeof(fds[0]);
  if (httpd_get_client_list(server_, &count, fds) != ESP_OK) return;
  bool anyListener = false;
  // (uiListening_ wird unten gesetzt: offene Seite mit Pegelanzeige hält den ESP wach)
  for (size_t i = 0; i < count && !anyListener; i++) {
    anyListener = httpd_ws_get_fd_info(server_, fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET;
  }
  uiListening_ = anyListener;
  if (!anyListener) {
    levelsSilent_ = false;  // Neue Seite bekommt sofort einen Wert
    return;
  }

  // Wurzelskaliert wie die Anzeige: leise Stellen bekommen mehr der 256 Stufen.
  const StreamStats stats = audio_->core().stats();
  levelsSlow_ = stats.linkLevel > 0;
  const auto toByte = [](float peak) {
    const float scaled = sqrtf(peak < 0.f ? 0.f : peak > 1.f ? 1.f : peak);
    return static_cast<uint8_t>(scaled * 255.f + 0.5f);
  };
  const uint8_t left = toByte(stats.peakLeft);
  const uint8_t right = toByte(stats.peakRight);

  // Stille nicht 30-mal pro Sekunde wiederholen: einmal genügt, danach ein Lebenszeichen pro Sekunde.
  const bool silent = left == 0 && right == 0;
  if (silent && levelsSilent_ && now - lastLevelsSentMs_ < 1000) return;
  levelsSilent_ = silent;
  lastLevelsSentMs_ = now;

  levels_[0] = left;
  levels_[1] = right;
  levelsWorkQueued_ = true;
  if (httpd_queue_work(server_, sendLevelsWork, this) != ESP_OK) levelsWorkQueued_ = false;
}

bool WebServer::restartDue() const {
  return restartAtMs_ != 0 && static_cast<int32_t>(millis() - restartAtMs_) >= 0;
}

}  // namespace skyaudio
