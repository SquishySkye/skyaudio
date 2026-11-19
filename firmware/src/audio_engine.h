// Bindet den Audiokern an die Hardware: UDP-Empfang auf Kern 0, Audio-Ausgabe per I2S auf Kern 1.
#pragma once

#include <Arduino.h>

#include <atomic>

#include <lwip/sockets.h>

#include "audio_crypto.h"
#include "core/audio_core.h"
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
  bool hasPsram() const { return usingPsram_; }

  // Text, den ein Sender als Antwort auf seine Suche bekommt. Wird von der Hauptschleife aktualisiert.
  void setDiscoveryReply(const String& json);

  // Rechenlast des Audio-Tasks in Prozent der verfügbaren Zeit je Block (geglättet) und die Spitze seit
  // der letzten Abfrage. Zeigt, ob EQ, Raumklang und Entschlüsselung noch Luft lassen.
  float dspLoadPercent() const { return dspLoad_.load(std::memory_order_relaxed); }
  float takeDspLoadPeak() { return dspLoadPeak_.exchange(0.f, std::memory_order_relaxed); }

  // Audio-Schlüssel setzen (leer = Verschlüsselung aus). Dauert wegen der Schlüsselableitung ~0,1 s.
  void setAudioKey(const String& passphrase) { crypto_.setPassphrase(passphrase); }
  bool encryptionRequired() const { return crypto_.required(); }
  // Pakete, die wegen fehlender oder falscher Verschlüsselung verworfen wurden (falsches Passwort am Sender).
  uint32_t authFailures() const { return authFailures_.load(std::memory_order_relaxed); }

 private:
  bool started_ = false;  // begin() erfolgreich, Audio-Task läuft
  static void networkTaskEntry(void* self);
  static void audioTaskEntry(void* self);
  void networkTask();
  void handleAccepted(int socketFd, const uint8_t* packet, const struct sockaddr_in& source);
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
  };
  static constexpr int kMaxPeers = 8;
  Peer peers_[kMaxPeers];
  Peer* findPeer(uint32_t senderId);
  void audioTask();

  bool startI2s(uint32_t sampleRate);
  void changeSampleRate(uint32_t sampleRate);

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
