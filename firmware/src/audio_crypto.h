// Entschlüsselung der Audiopakete (AES-256-GCM über die AES-Hardware des ESP32-S3).
//
// Ohne Schlüssel nimmt der Empfänger wie bisher offene SKYA-Pakete an. Mit Schlüssel nur noch SKYE-Pakete,
// deren Prüfsumme stimmt: Fremde im WLAN können dann weder mithören noch eigenen Ton (oder ein Stop)
// unterschieben. Ein Wiederholungsfenster verwirft mitgeschnittene, erneut gesendete Pakete desselben Streams.
#pragma once

#include <Arduino.h>
#include <mbedtls/gcm.h>

#include <cstddef>
#include <cstdint>

#include "core/protocol.h"

namespace skyaudio {

class AudioCrypto {
 public:
  AudioCrypto();
  ~AudioCrypto();

  // Leitet den Schlüssel aus dem Passwort ab (PBKDF2, dauert auf dem ESP etwa 0,1 s). Leer = aus.
  // Darf aus einem anderen Task kommen als open().
  void setPassphrase(const String& passphrase);

  bool required() const { return enabled_; }

  // Prüft und entschlüsselt ein SKYE-Paket. Bei Erfolg steht in out ein gewöhnliches SKYA-Paket
  // (Header + PCM) mit outLength Byte. out muss mindestens length Byte fassen.
  enum class Result { Ok, Rejected, Duplicate };
  // Duplicate: echt, aber schon da gewesen. Das ist bei Nachforderungen normal und kein Angriff.
  Result open(const uint8_t* packet, size_t length, uint8_t* out, size_t& outLength);

 private:
  bool acceptCounter(uint32_t senderId, uint64_t session, uint32_t counter);

  SemaphoreHandle_t mutex_ = nullptr;
  mbedtls_gcm_context gcm_;
  bool enabled_ = false;

  // Wiederholungsschutz je Stream: höchster gesehener Zähler und ein Bitfeld der 1024 davor. So groß, damit
  // nachgeforderte Pakete (bis ~1 s alt) noch angenommen werden, ein zweites Mal aber nicht.
  static constexpr uint32_t kReplayWindow = 1024;
  uint32_t replaySender_ = 0;
  uint64_t replaySession_ = 0;
  uint32_t replayHighest_ = 0;
  uint64_t replaySeen_[kReplayWindow / 64] = {};
  bool replayValid_ = false;
};

}  // namespace skyaudio
