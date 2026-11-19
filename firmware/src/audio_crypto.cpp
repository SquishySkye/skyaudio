#include "audio_crypto.h"

#include <esp_random.h>

#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>

#include <algorithm>
#include <cstring>

namespace skyaudio {

AudioCrypto::AudioCrypto() {
  mutex_ = xSemaphoreCreateMutex();
  mbedtls_gcm_init(&gcm_);
}

AudioCrypto::~AudioCrypto() { mbedtls_gcm_free(&gcm_); }

void AudioCrypto::setPassphrase(const String& passphrase) {
  uint8_t key[kKeyBytes] = {};
  const bool wanted = !passphrase.isEmpty();
  if (wanted) {
    // Ableitung außerhalb der Sperre: Sie dauert, und der Netzwerk-Task soll so lange nicht warten.
    const int result = mbedtls_pkcs5_pbkdf2_hmac_ext(
        MBEDTLS_MD_SHA256, reinterpret_cast<const unsigned char*>(passphrase.c_str()), passphrase.length(),
        reinterpret_cast<const unsigned char*>(kKeySalt), sizeof(kKeySalt) - 1, kKeyIterations, kKeyBytes, key);
    if (result != 0) {
      log_e("Schlüssel konnte nicht abgeleitet werden (%d)", result);
      return;  // alten Zustand behalten, statt still unverschlüsselt weiterzulaufen
    }
  }

  xSemaphoreTake(mutex_, portMAX_DELAY);
  mbedtls_gcm_free(&gcm_);
  mbedtls_gcm_init(&gcm_);
  enabled_ = wanted && mbedtls_gcm_setkey(&gcm_, MBEDTLS_CIPHER_ID_AES, key, kKeyBytes * 8) == 0;
  for (ReplayWindow& window : windows_) window.valid = false;
  xSemaphoreGive(mutex_);
  mbedtls_platform_zeroize(key, sizeof(key));  // Schlüssel nicht im Stack liegen lassen
}

bool AudioCrypto::acceptCounter(uint32_t senderId, uint64_t session, uint32_t counter) {
  // Fenster dieses Streams suchen (Sender + Zufallsteil der Nonce); neu: den am längsten unbenutzten ersetzen.
  ReplayWindow* window = nullptr;
  ReplayWindow* oldest = &windows_[0];
  for (ReplayWindow& candidate : windows_) {
    if (candidate.valid && candidate.sender == senderId && candidate.session == session) {
      window = &candidate;
      break;
    }
    if (!candidate.valid || static_cast<int32_t>(candidate.lastUse - oldest->lastUse) < 0) oldest = &candidate;
  }
  // Bitfeld als Ring über die Zählerwerte (nicht "bit" nennen: das ist ein Arduino-Makro).
  const auto mask = [](uint32_t value) { return 1ull << (value % 64); };
  if (window == nullptr) {
    window = oldest;
    window->sender = senderId;
    window->session = session;
    window->highest = counter;
    std::memset(window->seen, 0, sizeof(window->seen));
    window->valid = true;
    window->lastUse = ++useCounter_;
    window->seen[(counter % kReplayWindow) / 64] |= mask(counter);
    return true;
  }
  window->lastUse = ++useCounter_;
  const auto seenWord = [window](uint32_t value) -> uint64_t& { return window->seen[(value % kReplayWindow) / 64]; };
  const int32_t ahead = static_cast<int32_t>(counter - window->highest);
  if (ahead > 0) {
    // Plätze der übersprungenen Zähler freigeben (sie fallen aus dem Fenster bzw. sind noch nicht da gewesen).
    const uint32_t clear = std::min<uint32_t>(static_cast<uint32_t>(ahead), kReplayWindow);
    for (uint32_t i = 1; i <= clear; ++i) seenWord(window->highest + i) &= ~mask(window->highest + i);
    window->highest = counter;
    seenWord(counter) |= mask(counter);
    return true;
  }
  if (static_cast<uint32_t>(-ahead) >= kReplayWindow) return false;  // zu alt
  if (seenWord(counter) & mask(counter)) return false;                    // schon gesehen
  seenWord(counter) |= mask(counter);
  return true;
}

bool AudioCrypto::sealRoom(const uint8_t* header, size_t headerLength, const uint8_t* payload, size_t payloadLength,
                           uint8_t* out, size_t& outLength) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (!enabled_) {
    xSemaphoreGive(mutex_);
    return false;
  }
  if (roomSession_ == 0 || roomCounter_ == UINT32_MAX) {
    esp_fill_random(&roomSession_, sizeof(roomSession_));
    roomCounter_ = 0;
  }
  std::memcpy(out, header, headerLength);
  uint8_t* nonce = out + headerLength;
  std::memcpy(nonce, &roomSession_, sizeof(roomSession_));
  std::memcpy(nonce + sizeof(roomSession_), &roomCounter_, sizeof(roomCounter_));
  ++roomCounter_;
  uint8_t* cipher = nonce + kNonceBytes;
  const bool ok = mbedtls_gcm_crypt_and_tag(&gcm_, MBEDTLS_GCM_ENCRYPT, payloadLength, nonce, kNonceBytes, out, headerLength,
                                            payload, cipher, kTagBytes, cipher + payloadLength) == 0;
  xSemaphoreGive(mutex_);
  outLength = headerLength + kNonceBytes + payloadLength + kTagBytes;
  return ok;
}

AudioCrypto::Result AudioCrypto::openRoom(const uint8_t* packet, size_t length, size_t headerLength, uint32_t streamKey,
                                          uint8_t* payloadOut, size_t& payloadLength) {
  if (length < headerLength + kCryptoOverhead) return Result::Rejected;
  payloadLength = length - headerLength - kCryptoOverhead;
  const uint8_t* nonce = packet + headerLength;
  const uint8_t* cipher = nonce + kNonceBytes;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  const bool authentic = enabled_ && mbedtls_gcm_auth_decrypt(&gcm_, payloadLength, nonce, kNonceBytes, packet, headerLength,
                                                              cipher + payloadLength, kTagBytes, cipher, payloadOut) == 0;
  bool fresh = false;
  if (authentic) {
    uint64_t session;
    uint32_t counter;
    std::memcpy(&session, nonce, sizeof(session));
    std::memcpy(&counter, nonce + sizeof(session), sizeof(counter));
    fresh = acceptCounter(streamKey, session, counter);
  }
  xSemaphoreGive(mutex_);
  if (!authentic) return Result::Rejected;
  return fresh ? Result::Ok : Result::Duplicate;
}

AudioCrypto::Result AudioCrypto::open(const uint8_t* packet, size_t length, uint8_t* out, size_t& outLength) {
  constexpr size_t kHeader = sizeof(PacketHeader);
  if (length < kHeader + kCryptoOverhead) return Result::Rejected;
  const size_t cipherLength = length - kHeader - kCryptoOverhead;
  const uint8_t* nonce = packet + kHeader;
  const uint8_t* cipher = nonce + kNonceBytes;
  const uint8_t* tag = cipher + cipherLength;

  xSemaphoreTake(mutex_, portMAX_DELAY);
  const bool authentic = enabled_ &&
            mbedtls_gcm_auth_decrypt(&gcm_, cipherLength, nonce, kNonceBytes, packet, kHeader, tag, kTagBytes, cipher,
                                     out + kHeader) == 0;
  bool fresh = false;
  if (authentic) {
    // Erst nach bestandener Prüfung: Sonst könnte ein gefälschtes Paket das Fenster verschieben.
    PacketHeader header;
    std::memcpy(&header, packet, kHeader);
    uint64_t session;
    uint32_t counter;
    std::memcpy(&session, nonce, sizeof(session));
    std::memcpy(&counter, nonce + sizeof(session), sizeof(counter));
    fresh = acceptCounter(header.senderId, session, counter);
  }
  xSemaphoreGive(mutex_);
  if (!authentic) return Result::Rejected;
  if (!fresh) return Result::Duplicate;

  // Header unverändert übernehmen, nur als gewöhnliches Audiopaket kennzeichnen.
  std::memcpy(out, packet, kHeader);
  std::memcpy(out, &kMagicAudio, sizeof(kMagicAudio));
  outLength = kHeader + cipherLength;
  return Result::Ok;
}

}  // namespace skyaudio
