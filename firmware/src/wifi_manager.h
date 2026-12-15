// WLAN-Logik: Bekanntes Netz nutzen, sonst eigener Hotspot, damit das Gerät auch unterwegs funktioniert.
//
//              ┌───────────── Netz weg ───────────┐
//              ▼                                  │
//   Start ─► Suchen ─► Verbinden ─► ... ─► Im Netz
//              │            │                     ▲
//              └── nichts ──┴─► Hotspot ─► Prüft ─┘ (nur wenn niemand am Hotspot hängt)
//
// Suchen stört den Hotspot, weil das Funkmodul dafür kurz den Kanal wechselt. Deshalb wird im Hotspot nur
// gesucht, solange kein Gerät verbunden ist und kein Ton läuft. Wer gerade unterwegs hört, wird nie gestört.
#pragma once

#include <Arduino.h>
#include <DNSServer.h>

#include <atomic>
#include <functional>
#include <vector>

#include "settings.h"

namespace skyaudio {

struct ScanResult {
  String ssid;
  int rssi;
  int channel;
  bool secure;
  bool known;
};

class WifiManager {
 public:
  enum class Mode { Connecting, Station, Hotspot };

  // isStreaming verhindert Suchläufe, die den Ton unterbrechen würden.
  void begin(SettingsStore& store, std::function<bool()> isStreaming);
  void loop();

  // --- Für die Weboberfläche (aus dem Webserver-Task, daher nur Merker setzen) ---
  void requestScan() { scanRequested_ = true; }
  void requestConnect(const String& ssid);
  void requestApply() { applyRequested_ = true; }  // z. B. Immer-Hotspot umgestellt

  Mode mode() const { return mode_; }
  bool scanRunning() const { return userScanRunning_; }
  std::vector<ScanResult> scanResults();
  String lastError();
  void statusJson(JsonObject root);
  String localIp();
  int linkRssi();  // dBm der Funkstrecke für den Ton, 0 = unbekannt
  // Gibt es überhaupt eine Verbindung? Im Heimnetz verbunden oder mindestens ein Gerät am Hotspot.
  bool hasLink();
  uint32_t associatedAtMs() const { return associatedAtMs_.load(std::memory_order_relaxed); }
  uint8_t associatedAuth() const { return associatedAuth_.load(std::memory_order_relaxed); }
  uint32_t disconnectCount() const { return disconnects_.load(std::memory_order_relaxed); }
  bool hasHotspotClients();      // jemand hängt am eigenen Hotspot (Handy unterwegs)
  // Während der kurzen Wachfenster im Tiefschlaf-Rhythmus kein Neben-Hotspot: Er kostet Zeit und Strom, und in
  // 3 s meldet sich dort ohnehin niemand an. Wer zu Hause sendet, weckt ihn über das Heim-WLAN.
  void setSideHotspotAllowed(bool allowed) { sideHotspotAllowed_ = allowed; }
  // Ruhemodus: Funk schläft zwischen den Beacons (Modem-Sleep). Der ESP bleibt im WLAN und wacht bei jedem
  // Paket auf, verzögert es aber um bis zu ~100 ms. Während Ton läuft, muss das aus sein (siehe Aussetzer).
  void setEcoRadio(bool eco);
  // Obergrenze der Sendeleistung unabhängig von der Einstellung, z. B. nach einem Brownout (Akku fast leer).
  void setTxCapDbm(int dbm) { txCapDbm_.store(dbm); }
  int txCapDbm() const { return txCapDbm_.load(); }

 private:
  std::atomic<bool> ecoRadio_{false};
  std::atomic<int> txCapDbm_{20};  // 20 = keine Begrenzung (Höchstwert der Einstellung)
  // Diagnose: Wie oft ist die Verbindung zum Router abgerissen, und warum (Grundcode des WLAN-Treibers,
  // z. B. 200 = Router nicht mehr gehört, 8 = abgemeldet, 15 = Schlüsselaustausch zu langsam).
  std::atomic<uint32_t> disconnects_{0};
  // Erste Anmeldung am Router seit dem Start (millis, 0 = noch nicht) und das dabei ausgehandelte Verfahren
  // (wifi_auth_mode_t, z. B. 3 = WPA2, 7 = WPA2/WPA3). Fürs Schlafprotokoll: Wie lange dauert Anmelden vs. IP?
  std::atomic<uint32_t> associatedAtMs_{0};
  std::atomic<uint8_t> associatedAuth_{0};
  std::atomic<uint8_t> lastDisconnectReason_{0};
  std::atomic<uint32_t> lastDisconnectMs_{0};

  enum class State {
    Start,
    Scanning,        // Station: sucht bekannte Netze
    Connecting,      // Station: Verbindung läuft
    Connected,
    HotspotIdle,
    HotspotScanning,
    HotspotJoining,  // Hotspot bleibt offen, während ein Netz probiert wird
  };

  void startScan();
  void buildCandidatesFromScan();
  void connectNext();
  // channel/bssid: schnelle Anmeldung ohne Suchlauf (nach dem Aufwachen aus dem Tiefschlaf), 0/nullptr = normal
  void connectTo(const SavedNetwork& network, int32_t channel = 0, const uint8_t* bssid = nullptr);
  bool sideHotspotAllowed_ = true;
  bool fastAttempt_ = false;     // gerade läuft die schnelle Anmeldung; scheitert sie, folgt der normale Suchlauf
  void startHotspot();
  // Hotspot neben der bestehenden WLAN-Verbindung öffnen, ohne sie zu trennen (Einstellung apWithSta).
  void startSideHotspot();
  void stopHotspot();
  void onConnected();
  void applyRadioSettings();
  void restartMdns();
  void publishScanResults();

  SettingsStore* store_ = nullptr;
  std::function<bool()> isStreaming_;
  DNSServer dns_;

  volatile State state_ = State::Start;
  volatile Mode mode_ = Mode::Connecting;
  bool hotspotRunning_ = false;
  bool mdnsRunning_ = false;

  std::vector<SavedNetwork> candidates_;
  size_t nextCandidate_ = 0;
  String currentSsid_;
  uint32_t stateSinceMs_ = 0;
  uint32_t lastHotspotProbeMs_ = 0;
  uint32_t lostSinceMs_ = 0;
  uint32_t hotspotOffAtMs_ = 0;  // Nachlauf, damit die Weboberfläche die neue IP noch anzeigen kann

  volatile bool scanRequested_ = false;
  volatile bool userScanRunning_ = false;
  volatile bool applyRequested_ = false;
  volatile bool connectRequested_ = false;

  // Zwischen Hauptschleife und Webserver-Task geteilt.
  SemaphoreHandle_t mutex_ = nullptr;
  String requestedSsid_;
  String lastError_;
  std::vector<ScanResult> scanResults_;
};

}  // namespace skyaudio
