#include "wifi_manager.h"

#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_sleep.h>

#include <algorithm>

#include "core/protocol.h"

namespace skyaudio {

namespace {

constexpr uint32_t kConnectTimeoutMs = 15000;
constexpr uint32_t kLostGraceMs = 15000;           // kurze Aussetzer übersteht das automatische Wiederverbinden
constexpr uint32_t kHotspotProbeIntervalMs = 60000;
constexpr uint32_t kHotspotLingerMs = 45000;       // Hotspot-Nachlauf nach erfolgreichem Verbinden
constexpr uint16_t kDnsPort = 53;
const IPAddress kApAddress(192, 168, 4, 1);
const IPAddress kApNetmask(255, 255, 255, 0);

}  // namespace

namespace {
// Letzter Router, im RTC-Speicher: überlebt den Tiefschlaf (nicht aber Stromausfall). Damit meldet sich der ESP
// nach dem Aufwachen ohne Suchlauf an, und jedes Wachfenster bleibt kurz.
struct LastLink {
  char ssid[33];
  uint8_t bssid[6];
  int32_t channel;
  bool valid;
  // Zuletzt per DHCP bekommene Adresse: Nach dem Tiefschlaf wird sie direkt wiederverwendet. DHCP kostete bei
  // jedem Wecken 1–3 s Funk bei voller Leistung (jede Wachphase dauerte so ~7 s). Alle kDhcpEveryWakes Weckvorgänge
  // wird trotzdem DHCP gemacht, damit der Router die Adresse nicht als frei betrachtet.
  uint32_t ip, gateway, netmask, dns;
  uint32_t wakesSinceDhcp;
};
constexpr uint32_t kDhcpEveryWakes = 30;
RTC_DATA_ATTR LastLink lastLink = {};
constexpr uint32_t kFastConnectTimeoutMs = 4000;

bool fastReconnectPossible() {
  return lastLink.valid && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER && lastLink.ssid[0] != 0;
}
}  // namespace

void WifiManager::begin(SettingsStore& store, std::function<bool()> isStreaming) {
  store_ = &store;
  isStreaming_ = std::move(isStreaming);
  mutex_ = xSemaphoreCreateMutex();

  WiFi.persistent(false);  // Zugangsdaten verwaltet SkyAudio selbst, der Treiber soll nichts im Flash ablegen.
  WiFi.setAutoReconnect(false);
  // Vor dem ersten mode(): Arduino merkt sich den Schlafwunsch und setzt ihn bei jedem Start des WLANs
  // (STA_START, Moduswechsel) selbst neu, standardmäßig auf Modem-Sleep. Ein einmaliges esp_wifi_set_ps()
  // wird dabei still überschrieben. Gemessen: Ping 90-400 ms und Aussetzer etwa alle 15 s.
  WiFi.setSleep(false);
  // Jede Trennung zählen. Läuft im Event-Task des Treibers, darum nur atomare Zähler.
  WiFi.onEvent([this](arduino_event_id_t, arduino_event_info_t info) {
    disconnects_.fetch_add(1, std::memory_order_relaxed);
    lastDisconnectReason_.store(info.wifi_sta_disconnected.reason, std::memory_order_relaxed);
    lastDisconnectMs_.store(millis(), std::memory_order_relaxed);
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  // Anmeldung am Router fertig (vor der IP): Zeitpunkt und Verfahren für das Schlafprotokoll merken
  WiFi.onEvent([this](arduino_event_id_t, arduino_event_info_t info) {
    if (associatedAtMs_.load(std::memory_order_relaxed) == 0) associatedAtMs_.store(millis(), std::memory_order_relaxed);
    associatedAuth_.store(static_cast<uint8_t>(info.wifi_sta_connected.authmode), std::memory_order_relaxed);
  }, ARDUINO_EVENT_WIFI_STA_CONNECTED);
  WiFi.mode(WIFI_STA);
  {
    auto guard = store_->lock();
    WiFi.setHostname(store_->settings().hostname.c_str());
  }
  state_ = State::Start;
}

void WifiManager::startScan() {
  // Asynchron, damit die Hauptschleife weiterläuft. Vorherige Ergebnisse wegräumen, sonst meldet
  // scanNetworks() "läuft schon".
  WiFi.scanDelete();
  WiFi.scanNetworks(true, true);
}

void WifiManager::publishScanResults() {
  const int count = WiFi.scanComplete();
  std::vector<ScanResult> results;
  std::vector<SavedNetwork> known;
  {
    auto guard = store_->lock();
    known = store_->settings().networks;
  }
  for (int i = 0; i < count; ++i) {
    const String ssid = WiFi.SSID(i);
    if (ssid.isEmpty()) continue;
    ScanResult entry{ssid, WiFi.RSSI(i), WiFi.channel(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN, false};
    entry.known = std::any_of(known.begin(), known.end(), [&](const SavedNetwork& n) { return n.ssid == ssid; });
    // Dasselbe Netz über mehrere Zugangspunkte nur einmal anzeigen (mit dem stärksten Signal).
    const auto duplicate = std::find_if(results.begin(), results.end(), [&](const ScanResult& r) { return r.ssid == ssid; });
    if (duplicate == results.end()) {
      results.push_back(entry);
    } else if (entry.rssi > duplicate->rssi) {
      *duplicate = entry;
    }
  }
  std::sort(results.begin(), results.end(), [](const ScanResult& a, const ScanResult& b) { return a.rssi > b.rssi; });
  xSemaphoreTake(mutex_, portMAX_DELAY);
  scanResults_ = std::move(results);
  xSemaphoreGive(mutex_);
}

void WifiManager::buildCandidatesFromScan() {
  candidates_.clear();
  nextCandidate_ = 0;
  std::vector<SavedNetwork> known;
  {
    auto guard = store_->lock();
    known = store_->settings().networks;
  }
  // Bekannte Netze in Reihenfolge der Signalstärke (scanResults_ ist schon sortiert).
  xSemaphoreTake(mutex_, portMAX_DELAY);
  for (const ScanResult& seen : scanResults_) {
    const auto match = std::find_if(known.begin(), known.end(), [&](const SavedNetwork& n) { return n.ssid == seen.ssid; });
    if (match != known.end()) candidates_.push_back(*match);
  }
  xSemaphoreGive(mutex_);
}

void WifiManager::connectTo(const SavedNetwork& network, int32_t channel, const uint8_t* bssid) {
  currentSsid_ = network.ssid;
  stateSinceMs_ = millis();
  WiFi.disconnect(false, false);
  // Kanalbreite gilt ab der nächsten Anmeldung, darum schon vor begin() setzen.
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  // Mit Kanal und Router-Adresse überspringt der Treiber die Suche über alle Kanäle: etwa 1 s statt 3–4 s.
  WiFi.begin(network.ssid.c_str(), network.password.c_str(), channel, bssid);
}

bool WifiManager::hasHotspotClients() {
  return hotspotRunning_ && WiFi.softAPgetStationNum() > 0;
}

void WifiManager::connectNext() {
  if (nextCandidate_ >= candidates_.size()) {
    startHotspot();
    return;
  }
  connectTo(candidates_[nextCandidate_++]);
  state_ = State::Connecting;
  mode_ = Mode::Connecting;
}

void WifiManager::applyRadioSettings() {
  // Stromsparen im WLAN verzögert jedes Paket um bis zu 100 ms und ist der häufigste Grund für Aussetzer.
  const bool eco = ecoRadio_.load(std::memory_order_relaxed);
  WiFi.setSleep(eco);          // Arduino-Merker, sonst schaltet der nächste Moduswechsel es wieder um
  esp_wifi_set_ps(eco ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);  // und sofort im Treiber
  int power;
  {
    auto guard = store_->lock();
    power = store_->settings().txPowerDbm;
  }
  // Akku fast leer: Jedes dBm weniger senkt die Stromspitzen beim Senden. Lieber etwas weniger Reichweite als
  // eine Spannung, die bei jedem Sendestoß unter die Brownout-Schwelle fällt und den ESP neu startet.
  power = std::min(power, txCapDbm_.load());
  esp_wifi_set_max_tx_power(static_cast<int8_t>(power * 4));  // API-Einheit: 0,25 dBm
  // 20 MHz statt 40 MHz Kanalbreite: Der Empfänger ist dabei rund 3 dB empfindlicher, und auf dem vollen
  // 2,4-GHz-Band bringt 40 MHz ohnehin kaum Tempo. Mehr Reichweite für einen Ton, der nur ~3 Mbit/s braucht.
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  if (hotspotRunning_) esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
}

void WifiManager::startHotspot() {
  String ssid;
  String password;
  int channel;
  {
    auto guard = store_->lock();
    ssid = store_->settings().apSsid;
    password = store_->settings().apPassword;
    channel = store_->settings().apChannel;
  }

  // Automatisches Wiederverbinden sucht auf allen Kanälen und würde den Hotspot ständig unterbrechen.
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(kApAddress, kApAddress, kApNetmask);
  WiFi.softAP(ssid.c_str(), password.c_str(), channel, 0, 4);
  applyRadioSettings();

  // Eigener DNS-Server: Jede Adresse zeigt auf das Gerät. Das öffnet auf Handys die Anmeldeseite.
  dns_.setErrorReplyCode(DNSReplyCode::NoError);
  dns_.start(kDnsPort, "*", kApAddress);

  hotspotRunning_ = true;
  hotspotOffAtMs_ = 0;
  lastHotspotProbeMs_ = millis();
  state_ = State::HotspotIdle;
  mode_ = Mode::Hotspot;
  restartMdns();
  log_i("Hotspot %s gestartet", ssid.c_str());
}

void WifiManager::startSideHotspot() {
  String ssid;
  String password;
  {
    auto guard = store_->lock();
    ssid = store_->settings().apSsid;
    password = store_->settings().apPassword;
  }
  // Der ESP hat nur ein Funkteil: Hotspot und WLAN-Verbindung teilen sich zwangsläufig den Kanal des Routers.
  // Die Einstellung "Kanal" gilt darum nur für den reinen Hotspot.
  const int channel = WiFi.channel();
  WiFi.mode(WIFI_AP_STA);  // bestehende Verbindung bleibt, nur die AP-Schnittstelle kommt dazu
  WiFi.softAPConfig(kApAddress, kApAddress, kApNetmask);
  WiFi.softAP(ssid.c_str(), password.c_str(), channel, 0, 4);
  applyRadioSettings();
  dns_.setErrorReplyCode(DNSReplyCode::NoError);
  dns_.start(kDnsPort, "*", kApAddress);  // Anmeldeseite auf Handys, wie beim reinen Hotspot
  hotspotRunning_ = true;
  hotspotOffAtMs_ = 0;
  log_i("Hotspot %s zusätzlich auf Kanal %d", ssid.c_str(), channel);
}

void WifiManager::stopHotspot() {
  dns_.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  applyRadioSettings();
  hotspotRunning_ = false;
  hotspotOffAtMs_ = 0;
}

void WifiManager::onConnected() {
  applyRadioSettings();
  fastAttempt_ = false;
  // Für die schnelle Anmeldung nach dem nächsten Tiefschlaf merken (RTC-Speicher überlebt ihn)
  strncpy(lastLink.ssid, currentSsid_.c_str(), sizeof(lastLink.ssid) - 1);
  lastLink.ssid[sizeof(lastLink.ssid) - 1] = 0;
  lastLink.channel = WiFi.channel();
  const uint8_t* bssid = WiFi.BSSID();
  if (bssid != nullptr) memcpy(lastLink.bssid, bssid, 6);
  lastLink.valid = bssid != nullptr;
  lastLink.ip = static_cast<uint32_t>(WiFi.localIP());
  lastLink.gateway = static_cast<uint32_t>(WiFi.gatewayIP());
  lastLink.netmask = static_cast<uint32_t>(WiFi.subnetMask());
  lastLink.dns = static_cast<uint32_t>(WiFi.dnsIP());
  WiFi.setAutoReconnect(true);

  // Aus dem Hotspot heraus verbunden: Hotspot erst später schließen, damit der Browser am
  // Hotspot noch die neue IP-Adresse angezeigt bekommt.
  if (hotspotRunning_) hotspotOffAtMs_ = millis() + kHotspotLingerMs;
  state_ = State::Connected;
  mode_ = Mode::Station;
  lostSinceMs_ = 0;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  lastError_ = "";
  xSemaphoreGive(mutex_);
  restartMdns();
  log_i("Verbunden mit %s, IP %s", currentSsid_.c_str(), WiFi.localIP().toString().c_str());
}

void WifiManager::restartMdns() {
  if (mdnsRunning_) MDNS.end();
  String hostname;
  {
    auto guard = store_->lock();
    hostname = store_->settings().hostname;
  }
  mdnsRunning_ = MDNS.begin(hostname.c_str());
  if (mdnsRunning_) {
    MDNS.addService("http", "tcp", 80);
    MDNS.addService("skyaudio", "udp", kUdpPort);
  }
}

void WifiManager::requestConnect(const String& ssid) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  requestedSsid_ = ssid;
  xSemaphoreGive(mutex_);
  connectRequested_ = true;
}

void WifiManager::loop() {
  // Der Webserver hat ein bestimmtes Netz angefordert. Hat Vorrang vor allem anderen.
  if (connectRequested_) {
    connectRequested_ = false;
    String ssid;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    ssid = requestedSsid_;
    xSemaphoreGive(mutex_);

    SavedNetwork target;
    bool found = false;
    {
      auto guard = store_->lock();
      for (const SavedNetwork& network : store_->settings().networks) {
        if (network.ssid == ssid) {
          target = network;
          found = true;
        }
      }
    }
    if (found) {
      WiFi.scanDelete();
      candidates_.clear();
      nextCandidate_ = 0;
      connectTo(target);
      if (hotspotRunning_) {
        state_ = State::HotspotJoining;  // Hotspot bleibt offen, die Oberfläche bleibt erreichbar
      } else {
        state_ = State::Connecting;
        mode_ = Mode::Connecting;
      }
    }
  }

  // Vom Nutzer angeforderter Suchlauf. Läuft sofort, auch während der Wiedergabe: Er hat ihn ja bestellt.
  if (scanRequested_ && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
    scanRequested_ = false;
    if (state_ != State::Connecting && state_ != State::HotspotJoining && state_ != State::Scanning &&
        state_ != State::HotspotScanning) {
      userScanRunning_ = true;
      startScan();
    }
  }
  if (userScanRunning_ && WiFi.scanComplete() >= 0) {
    publishScanResults();
    userScanRunning_ = false;
  } else if (userScanRunning_ && WiFi.scanComplete() == WIFI_SCAN_FAILED) {
    userScanRunning_ = false;
  }

  bool forceAp;
  bool apWithSta;
  size_t networkCount;
  {
    auto guard = store_->lock();
    forceAp = store_->settings().forceAp;
    apWithSta = store_->settings().apWithSta;
    networkCount = store_->settings().networks.size();
  }

  // Immer-Hotspot wurde umgestellt.
  if (applyRequested_) {
    applyRequested_ = false;
    if (forceAp && state_ != State::HotspotIdle) {
      startHotspot();
    } else if (!forceAp && state_ == State::HotspotIdle) {
      lastHotspotProbeMs_ = millis() - kHotspotProbeIntervalMs;  // sofort nach Netzen schauen
    }
  }

  switch (state_) {
    case State::Start:
      if (forceAp || networkCount == 0) {
        startHotspot();
      } else if (fastReconnectPossible()) {
        // Aufgewacht aus dem Tiefschlaf: direkt beim zuletzt benutzten Router anmelden (Wachfenster kurz halten)
        SavedNetwork network;
        {
          auto guard = store_->lock();
          for (const SavedNetwork& saved : store_->settings().networks) {
            if (saved.ssid == lastLink.ssid) network = saved;
          }
        }
        fastAttempt_ = true;
        if (lastLink.ip != 0 && lastLink.wakesSinceDhcp < kDhcpEveryWakes) {
          // Feste Adresse wie zuletzt: spart die DHCP-Runde (siehe LastLink)
          WiFi.config(IPAddress(lastLink.ip), IPAddress(lastLink.gateway), IPAddress(lastLink.netmask),
                      IPAddress(lastLink.dns));
          ++lastLink.wakesSinceDhcp;
        } else {
          WiFi.config(IPAddress(static_cast<uint32_t>(0)), IPAddress(static_cast<uint32_t>(0)),
                      IPAddress(static_cast<uint32_t>(0)));  // wieder DHCP
          lastLink.wakesSinceDhcp = 0;
        }
        connectTo(network, lastLink.channel, lastLink.bssid);
        state_ = State::Connecting;
        mode_ = Mode::Connecting;
      } else {
        startScan();
        state_ = State::Scanning;
        mode_ = Mode::Connecting;
        stateSinceMs_ = millis();
      }
      break;

    case State::Scanning: {
      const int result = WiFi.scanComplete();
      if (result == WIFI_SCAN_RUNNING) break;
      if (result >= 0) publishScanResults();
      buildCandidatesFromScan();
      connectNext();  // Kein bekanntes Netz in Reichweite: geht direkt in den Hotspot.
      break;
    }

    case State::Connecting:
      if (WiFi.status() == WL_CONNECTED) {
        onConnected();
      } else if (fastAttempt_ && millis() - stateSinceMs_ > kFastConnectTimeoutMs) {
        // Router hat Kanal gewechselt o. Ä.: doch normal suchen
        fastAttempt_ = false;
        lastLink.valid = false;
        lastLink.ip = 0;
        WiFi.config(IPAddress(static_cast<uint32_t>(0)), IPAddress(static_cast<uint32_t>(0)),
                    IPAddress(static_cast<uint32_t>(0)));  // feste Adresse aufgeben, normal per DHCP
        startScan();
        state_ = State::Scanning;
        stateSinceMs_ = millis();
      } else if (millis() - stateSinceMs_ > kConnectTimeoutMs) {
        xSemaphoreTake(mutex_, portMAX_DELAY);
        lastError_ = "Verbindung zu \"" + currentSsid_ + "\" fehlgeschlagen";
        xSemaphoreGive(mutex_);
        connectNext();
      }
      break;

    case State::Connected:
      if (hotspotRunning_) dns_.processNextRequest();
      if (apWithSta && sideHotspotAllowed_) {
        // Hotspot soll offen bleiben: eine laufende Nachlaufzeit (aus dem Hotspot heraus verbunden) aufheben,
        // sonst den Hotspot neben der Verbindung starten.
        hotspotOffAtMs_ = 0;
        if (!hotspotRunning_ && WiFi.status() == WL_CONNECTED) startSideHotspot();
      } else if (hotspotRunning_ && hotspotOffAtMs_ == 0) {
        stopHotspot();  // Einstellung wurde ausgeschaltet
      } else if (hotspotOffAtMs_ != 0 && static_cast<int32_t>(millis() - hotspotOffAtMs_) >= 0) {
        stopHotspot();
      }
      if (WiFi.status() == WL_CONNECTED) {
        lostSinceMs_ = 0;
      } else if (lostSinceMs_ == 0) {
        lostSinceMs_ = millis();
      } else if (millis() - lostSinceMs_ > kLostGraceMs) {
        log_w("Netz verloren");
        WiFi.setAutoReconnect(false);
        startScan();
        state_ = State::Scanning;
        mode_ = Mode::Connecting;
      }
      break;

    case State::HotspotIdle:
      dns_.processNextRequest();
      // Nur prüfen, wenn es niemanden stört: keine Geräte am Hotspot, kein Ton, Automatik erlaubt.
      if (!forceAp && networkCount > 0 && WiFi.softAPgetStationNum() == 0 && !isStreaming_() &&
          millis() - lastHotspotProbeMs_ >= kHotspotProbeIntervalMs && !userScanRunning_) {
        lastHotspotProbeMs_ = millis();
        startScan();
        state_ = State::HotspotScanning;
      }
      break;

    case State::HotspotScanning: {
      dns_.processNextRequest();
      const int result = WiFi.scanComplete();
      if (result == WIFI_SCAN_RUNNING) break;
      if (result >= 0) publishScanResults();
      buildCandidatesFromScan();
      if (nextCandidate_ < candidates_.size()) {
        connectTo(candidates_[nextCandidate_++]);
        state_ = State::HotspotJoining;
      } else {
        state_ = State::HotspotIdle;
      }
      break;
    }

    case State::HotspotJoining:
      dns_.processNextRequest();
      if (WiFi.status() == WL_CONNECTED) {
        onConnected();
      } else if (millis() - stateSinceMs_ > kConnectTimeoutMs) {
        xSemaphoreTake(mutex_, portMAX_DELAY);
        lastError_ = "Verbindung zu \"" + currentSsid_ + "\" fehlgeschlagen";
        xSemaphoreGive(mutex_);
        WiFi.disconnect(false, false);
        if (nextCandidate_ < candidates_.size()) {
          connectTo(candidates_[nextCandidate_++]);
        } else {
          state_ = State::HotspotIdle;
          lastHotspotProbeMs_ = millis();
        }
      }
      break;
  }
}

std::vector<ScanResult> WifiManager::scanResults() {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  std::vector<ScanResult> copy = scanResults_;
  xSemaphoreGive(mutex_);
  return copy;
}

String WifiManager::lastError() {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  String copy = lastError_;
  xSemaphoreGive(mutex_);
  return copy;
}

// Signalstärke der Funkstrecke, über die der Ton kommt. Im Heimnetz die zum Router; im Hotspot die des
// schlechtesten verbundenen Geräts (meist das sendende Handy). 0 = unbekannt bzw. nichts verbunden.
bool WifiManager::hasLink() {
  if (mode_ == Mode::Station) return WiFi.status() == WL_CONNECTED;
  return hotspotRunning_ && WiFi.softAPgetStationNum() > 0;
}

void WifiManager::setEcoRadio(bool eco) {
  if (ecoRadio_.exchange(eco) == eco) return;
  // Nur die Stromspar-Einstellung umstellen; Sendeleistung und Kanalbreite bleiben.
  WiFi.setSleep(eco);
#ifdef SKYAUDIO_LIGHT_SLEEP
  // Leichtschlaf: MAX_MODEM hört nur jedes 3. Beacon (~300 ms, Standard-Hörintervall) statt bei jedem DTIM, und
  // die vielen Rundsendungen anderer Geräte wecken den Funk nicht mehr. Mit MIN_MODEM war der Funk gemessen 45 %
  // der Ruhezeit wach. An den ESP gerichtete Pakete (Ton der Sender) hält der Router bis dahin bereit.
  esp_wifi_set_ps(eco ? WIFI_PS_MAX_MODEM : WIFI_PS_NONE);
#else
  esp_wifi_set_ps(eco ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
#endif
}

int WifiManager::linkRssi() {
  if (mode_ == Mode::Station) return WiFi.RSSI();
  if (!hotspotRunning_) return 0;
  wifi_sta_list_t stations = {};
  if (esp_wifi_ap_get_sta_list(&stations) != ESP_OK || stations.num == 0) return 0;
  int worst = 0;
  for (int i = 0; i < stations.num; ++i) worst = std::min<int>(worst, stations.sta[i].rssi);
  return worst;
}

String WifiManager::localIp() {
  return mode_ == Mode::Station ? WiFi.localIP().toString() : kApAddress.toString();
}

void WifiManager::statusJson(JsonObject root) {
  const Mode mode = mode_;
  root["mode"] = mode == Mode::Station ? "sta" : (mode == Mode::Hotspot ? "ap" : "connecting");
  root["ip"] = localIp();
  // Funkparameter zur Kontrolle: tatsächliche Sendeleistung, Kanalbreite und ausgehandelter Standard.
  int8_t quarterDbm = 0;
  if (esp_wifi_get_max_tx_power(&quarterDbm) == ESP_OK) root["txPowerDbm"] = quarterDbm / 4.0;
  wifi_bandwidth_t bandwidth = WIFI_BW_HT20;
  if (esp_wifi_get_bandwidth(WIFI_IF_STA, &bandwidth) == ESP_OK) root["bandwidthMHz"] = bandwidth == WIFI_BW_HT40 ? 40 : 20;
  wifi_phy_mode_t phy;
  if (mode_ == Mode::Station && esp_wifi_sta_get_negotiated_phymode(&phy) == ESP_OK) {
    root["phy"] = phy == WIFI_PHY_MODE_11B ? "b" : (phy == WIFI_PHY_MODE_11G ? "g" : (phy == WIFI_PHY_MODE_HE20 ? "ax" : "n"));
  }
  root["disconnects"] = disconnects_.load(std::memory_order_relaxed);
  root["lastDisconnectReason"] = lastDisconnectReason_.load(std::memory_order_relaxed);
  const uint32_t lastMs = lastDisconnectMs_.load(std::memory_order_relaxed);
  root["lastDisconnectAgoS"] = lastMs == 0 ? -1 : static_cast<int32_t>((millis() - lastMs) / 1000);
  // Zur Kontrolle in der Oberfläche/per curl: 0 = kein Stromsparen (gewollt), 1/2 = Modem-Sleep.
  wifi_ps_type_t powerSave = WIFI_PS_NONE;
  esp_wifi_get_ps(&powerSave);
  root["powerSave"] = static_cast<int>(powerSave);
  if (mode == Mode::Station) {
    root["ssid"] = WiFi.SSID();
    root["rssi"] = WiFi.RSSI();
    root["channel"] = WiFi.channel();
  }
  root["apActive"] = hotspotRunning_;
  if (hotspotRunning_) {
    root["apSsid"] = WiFi.softAPSSID();
    root["apIp"] = kApAddress.toString();
    root["apClients"] = WiFi.softAPgetStationNum();
  }
  const String error = lastError();
  if (!error.isEmpty()) root["error"] = error;
}

}  // namespace skyaudio
