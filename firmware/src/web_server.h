// HTTP-Schnittstelle und Weboberfläche. Übersicht aller Routen: docs/PROTOKOLL.md
#pragma once

#include <esp_http_server.h>

#include "audio_engine.h"
#include "settings.h"
#include "wifi_manager.h"

namespace skyaudio {

class WebServer {
 public:
  bool begin(SettingsStore& store, WifiManager& wifi, AudioEngine& audio);
  void setBattery(class Battery* battery) { battery_ = battery; }
  void setPower(class PowerManager* power) { power_ = power; }

  // Aufgeschobener Neustart: Die HTTP-Antwort soll noch beim Browser ankommen.
  bool restartDue() const;

  // Aus der Hauptschleife: schickt die Pegel ~30-mal pro Sekunde an offene Weboberflächen (WebSocket /api/levels).
  void loop();

  // Jemand bedient gerade die Weboberfläche: in den letzten 2 min Seite geladen bzw. etwas eingestellt, oder Seite
  // mit Pegelanzeige offen und in den letzten 10 min bedient. Hält den ESP wach. Reine Statusabfragen von Apps
  // zählen nicht. Eine offene, aber unbenutzte Seite (Tab vergessen, Bildschirm nur dunkel) hielt den ESP früher
  // die ganze Nacht wach: 800-mAh-Akku leer.
  bool uiActive() const {
    if (lastUiMs_ == 0) return false;
    const uint32_t sinceUse = millis() - lastUiMs_;
    return sinceUse < 120000 || (uiListening_ && sinceUse < 600000);
  }

 private:
  void registerRoutes();
  void pushDspToAudio();

  // Eine Route je Methode; die statischen Einstiege springen über user_ctx hierher zurück.
  esp_err_t handleIndex(httpd_req_t* request);
  esp_err_t handleStatus(httpd_req_t* request);
  esp_err_t handleGetConfig(httpd_req_t* request);
  esp_err_t handlePostConfig(httpd_req_t* request);
  esp_err_t handleVolume(httpd_req_t* request);
  esp_err_t handleScanStart(httpd_req_t* request);
  esp_err_t handleScanResults(httpd_req_t* request);
  esp_err_t handleWifiAdd(httpd_req_t* request);
  esp_err_t handleWifiRemove(httpd_req_t* request);
  esp_err_t handleWifiConnect(httpd_req_t* request);
  esp_err_t handleTestTone(httpd_req_t* request);
  esp_err_t handlePinCheck(httpd_req_t* request);
  esp_err_t handleRestart(httpd_req_t* request);
  esp_err_t handleFactoryReset(httpd_req_t* request);
  esp_err_t handleFirmwareUpload(httpd_req_t* request);
  esp_err_t handleNotFound(httpd_req_t* request);
  esp_err_t handleCrash(httpd_req_t* request);        // letzter Absturz aus dem Flash (Core-Dump-Zusammenfassung)
  esp_err_t handleCrashClear(httpd_req_t* request);
  esp_err_t handleLevels(httpd_req_t* request);      // WebSocket: Handschlag und (ignorierte) Nachrichten
  esp_err_t handleRoomScan(httpd_req_t* request);    // andere Empfänger im Netz für "Räume" suchen
  esp_err_t handleRoomLeave(httpd_req_t* request);   // als Folger die Gruppe verlassen
  static void sendLevelsWork(void* context);         // läuft im Server-Task, verschickt levels_ an alle Sockets

  friend esp_err_t notFoundEntry(httpd_req_t*, httpd_err_code_t);

  bool checkAuthorized(httpd_req_t* request);
  bool checkPostGuard(httpd_req_t* request);

  httpd_handle_t server_ = nullptr;
  SettingsStore* store_ = nullptr;
  WifiManager* wifi_ = nullptr;
  AudioEngine* audio_ = nullptr;
  class Battery* battery_ = nullptr;  // optional, für die Akkuanzeige
  class PowerManager* power_ = nullptr;
  uint32_t restartAtMs_ = 0;
  volatile uint32_t lastUiMs_ = 0;
  volatile bool uiListening_ = false;

  // Pegel-WebSocket: zwei Bytes je Bild (links, rechts; 0..255 bereits wurzelskaliert wie die Anzeige).
  uint8_t levels_[2] = {0, 0};
  uint32_t lastLevelsTickMs_ = 0;
  uint32_t lastLevelsSentMs_ = 0;
  bool levelsSilent_ = false;
  bool levelsSlow_ = false;              // Funk nicht gut: 10 statt 30 Bilder pro Sekunde            // zuletzt Stille geschickt: dann nur noch einmal pro Sekunde
  volatile bool levelsWorkQueued_ = false;  // höchstens ein Auftrag in der Server-Warteschlange
};

}  // namespace skyaudio
