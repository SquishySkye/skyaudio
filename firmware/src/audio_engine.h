// Bindet den Audiokern an die Hardware: UDP-Empfang auf Kern 0, Audio-Ausgabe per I2S auf Kern 1.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

#include <vector>

#include <atomic>

#include <lwip/sockets.h>

#include "audio_crypto.h"
#include "core/audio_core.h"
#include "core/room_sync.h"
#include "core/rate_policy.h"
#include "settings.h"

namespace skyaudio {

class AudioEngine {
 public:
  // Startet beide Tasks. false, wenn der I2S-Ausgang oder der Puffer nicht eingerichtet werden konnten.
  bool begin(const PinConfig& pins, const DspParams& params);

  // Startet den UDP-Empfang. Erst nach WiFi-Start aufrufen: Vorher gibt es den lwIP-Stack noch nicht,
  // und schon das Anlegen des Sockets bricht mit einem Assert ab (Neustartschleife).
  void startNetwork();

  AudioCore& core() { return core_; }
  // Testton; weckt auch einen ruhenden Ausgang (sonst bliebe er bei abgeschaltetem DAC stumm)
  void startTestTone();

  // Verdrahtung prüfen: was an den Tonleitungen wirklich anliegt und wie viel Spannung der Strompin unter Last hält
  struct PinActivity {
    int pin = -1;
    float highShare = 0.f;     // Anteil HIGH; ein laufender Takt liegt bei ~0,5
    uint32_t transitions = 0;  // gesehene Wechsel in den Stichproben; 0 = Leitung steht fest
  };
  struct PowerReading {
    int pin = -1;
    bool externallyPowered = false;  // ohne eigenen Treiber schon HIGH: hängt an 3V3, dann nie treiben
    uint32_t minMv = 0, avgMv = 0, maxMv = 0;  // nur bei eingetragenem, aktivem Strompin (Messbereich bis ~3100 mV)
  };
  PinActivity probePin(int pin) const;
  PowerReading probePower(int pin) const;
  const PinConfig& pins() const { return pins_; }
  bool hasPsram() const { return usingPsram_; }

  // Text, den ein Sender als Antwort auf seine Suche bekommt. Wird von der Hauptschleife aktualisiert.
  void setDiscoveryReply(const String& json);

  // Rechenlast des Audio-Tasks in Prozent der verfügbaren Zeit je Block (geglättet) und die Spitze seit
  // der letzten Abfrage. Zeigt, ob EQ, Raumklang und Entschlüsselung noch Luft lassen.
  float dspLoadPercent() const { return dspLoad_.load(std::memory_order_relaxed); }
  // Ausgang ruht (I2S aus, DAC ohne Strom): ohne Ton nach kurzer Zeit, damit der ESP schlafen und der DAC
  // abgeschaltet sein kann. Das nächste angenommene Paket weckt ihn wieder.
  bool outputPaused() const { return outputPaused_.load(std::memory_order_relaxed); }
  float takeDspLoadPeak() { return dspLoadPeak_.exchange(0.f, std::memory_order_relaxed); }

  // Audio-Schlüssel setzen (leer = Verschlüsselung aus). Dauert wegen der Schlüsselableitung ~0,1 s.
  void setAudioKey(const String& passphrase) { crypto_.setPassphrase(passphrase); }
  bool encryptionRequired() const { return crypto_.required(); }
  // Pakete, die wegen fehlender oder falscher Verschlüsselung verworfen wurden (falsches Passwort am Sender).
  uint32_t authFailures() const { return authFailures_.load(std::memory_order_relaxed); }

  // --- Mehrere Räume (audio_rooms.cpp) ---
  // Hauptschleife: Gruppe aus den Einstellungen. Leere Liste = diese Gruppe nicht führen.
  void setRoomGroup(const std::vector<String>& members, uint32_t groupId, uint32_t delayMs, const String& ownName);
  // Folger: Gruppe verlassen (meldet es dem Leiter, damit er nicht weiter einlädt).
  void leaveRoomGroup();
  // Mitglied, das die Gruppe verlassen hat (Hauptschleife entfernt es aus den Einstellungen); "" = keins.
  String takeLeftMember();
  void roomStatusJson(JsonObject root);
  // Andere SkyAudio-Empfänger im Netz suchen (blockiert ~1,2 s; aus dem Webserver).
  void scanRooms(JsonArray out);

 private:
  bool started_ = false;  // begin() erfolgreich, Audio-Task läuft
  static void networkTaskEntry(void* self);
  static void audioTaskEntry(void* self);
  void networkTask();
  void handleAccepted(int socketFd, const uint8_t* packet, const struct sockaddr_in& source);
  // Raumpakete (SKYM/SKYT/SKYG) aus dem Netzwerk-Task; true = behandelt
  bool handleRoomPacket(int socketFd, const uint8_t* packet, size_t length, const struct sockaddr_in& source);
  static void roomTaskEntry(void* self);
  void roomTask();
  void sendRoomGroup(uint8_t command, const struct sockaddr_in& target);

  // Raumzustand; Zugriff aus Netzwerk-, Raum- und Web-Task unter roomMutex_
  struct RoomMember {
    struct sockaddr_in address;
    char name[33];
    int32_t errorUs;       // vom Folger gemeldete Abweichung
    uint32_t lastSeenMs;   // letzter Uhrabgleich (0 = noch nie)
  };
  SemaphoreHandle_t roomMutex_ = nullptr;
  std::vector<RoomMember> roomMembers_;
  uint32_t roomGroupId_ = 0;
  uint32_t roomDelayMs_ = 150;
  String ownName_;
  String leftMember_;
  // Folger
  struct sockaddr_in roomLeader_ = {};
  char roomLeaderName_[33] = {};
  uint32_t followGroupId_ = 0;
  uint32_t lastJoinMs_ = 0;
  uint32_t ignoreGroupId_ = 0;       // gerade verlassen: Einladungen dieser Gruppe kurz ignorieren
  uint32_t ignoreUntilMs_ = 0;
  std::atomic<int> socketFd_{-1};    // UDP-Socket der Sender (Port 7355), nur der Netzwerk-Task benutzt ihn
  int roomFd_ = -1;                  // eigener Socket der Räume (Port 7356), nur der Raum-Task benutzt ihn: lwIP
                                     // verträgt Senden und blockierendes Empfangen aus zwei Tasks nicht sicher
  std::atomic<bool> leaveRequested_{false};  // Weboberfläche: Gruppe verlassen (erledigt der Raum-Task)
  // Nachforderung fehlender Raumpakete (nur der Raum-Task greift darauf zu)
  RoomGapTracker roomGaps_;                   // Folger: Lücken im Strom des Leiters
  uint32_t resendWindowMs_ = 0;               // Leiter: Begrenzung der Nachsendungen je 100 ms
  uint32_t resendInWindow_ = 0;
  std::atomic<uint32_t> roomResent_{0};       // Leiter: so viele Pakete nachgeschickt (Anzeige)
  std::atomic<bool> roomHasMembers_{false};   // Leiter mit Folgern (für die Ratenwahl, ohne Sperre lesbar)
  // Verschlüsselt (falls Passwort) und schickt ein Raum-Tonpaket aus dem Paketring an target.
  bool sendRoomAudio(int fd, const uint8_t* data, size_t length, const sockaddr_in& target);
  void sendNacks(int socketFd);
  void sendPauseRequests(int socketFd);

  // Adresse und Rückmeldestand je Sender (nur Netzwerk-Task). Mit mehreren Sendern gleichzeitig muss jede
  // Rückmeldung, Nachforderung und Pausenbitte an den richtigen Absender gehen.
  struct Peer {
    uint32_t senderId = 0;
    struct sockaddr_in address;
    uint32_t lastSeenMs = 0;
    uint32_t lastFeedbackMs = 0;
    uint8_t lastMultiplier = 0;
    uint8_t lastBits = 0;
    uint32_t lastMaxRate = 0;
    RatePolicy ratePolicy;  // welche Rate dieser Sender gerade schicken soll
  };
  static constexpr int kMaxPeers = 8;
  Peer peers_[kMaxPeers];
  Peer* findPeer(uint32_t senderId);
  void audioTask();

  bool startI2s(uint32_t sampleRate);
  void changeSampleRate(uint32_t sampleRate);
  // Ausgang ruhen lassen / wieder starten (nur der Audio-Task). Siehe outputPaused().
  bool outputPausable() const;
  void setDacPower(bool on);
  void pauseOutput();
  bool resumeOutput(uint32_t sampleRate);
  std::atomic<bool> outputPaused_{false};
  std::atomic<uint32_t> acceptedPackets_{0};  // Netzwerk-Task zählt jedes Tonpaket, der ruhende Audio-Task wacht bei Änderung auf
  void* outputPmLock_ = nullptr;              // esp_pm_lock_handle_t (Leichtschlaf-Firmware): volle Taktrate bei Ton

  AudioCore core_;
  PinConfig pins_;
  bool usingPsram_ = false;
  void* txChannel_ = nullptr;  // i2s_chan_handle_t; hier als void*, um den Treiber-Header zu kapseln

  AudioCrypto crypto_;
  std::atomic<uint32_t> authFailures_{0};
  std::atomic<float> dspLoad_{0.f};
  std::atomic<float> dspLoadPeak_{0.f};

  SemaphoreHandle_t replyMutex_ = nullptr;
  String discoveryReply_;
};

}  // namespace skyaudio
