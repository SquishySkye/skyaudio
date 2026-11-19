#include "audio_crypto.h"

#include <esp_attr.h>
#include <esp_random.h>

#include "core/chachapoly.h"

#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>

#include <algorithm>
#include <cstring>

namespace skyaudio {

AudioCrypto::AudioCrypto() {
  mutex_ = xSemaphoreCreateMutex();
}

AudioCrypto::~AudioCrypto() { gcm_.clear(); }

void AudioCrypto::setPassphrase(const String& passphrase) {
  uint8_t key[kKeyBytes] = {};
  uint8_t roomKey[kKeyBytes] = {};
  uint8_t chachaKey[kKeyBytes] = {};
  const bool wanted = !passphrase.isEmpty();
  if (wanted) {
    // Schlüssel für SKYX (ChaCha20-Poly1305) mit eigenem Salt
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, reinterpret_cast<const unsigned char*>(passphrase.c_str()),
                                  passphrase.length(), reinterpret_cast<const unsigned char*>(kChaChaKeySalt),
                                  sizeof(kChaChaKeySalt) - 1, kKeyIterations, kKeyBytes, chachaKey);
    // Raum-Schlüssel mit eigenem Salt (siehe kRoomKeySalt)
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, reinterpret_cast<const unsigned char*>(passphrase.c_str()),
                                  passphrase.length(), reinterpret_cast<const unsigned char*>(kRoomKeySalt),
                                  sizeof(kRoomKeySalt) - 1, kKeyIterations, kKeyBytes, roomKey);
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
  if (wanted) gcm_.setKey(key);
  else gcm_.clear();
  enabled_ = wanted;
  for (ReplayWindow& window : windows_) window.valid = false;
  std::memcpy(roomKey_, roomKey, sizeof(roomKey_));
  std::memcpy(chachaKey_, chachaKey, sizeof(chachaKey_));
  xSemaphoreGive(mutex_);
  mbedtls_platform_zeroize(chachaKey, sizeof(chachaKey));
  mbedtls_platform_zeroize(key, sizeof(key));  // Schlüssel nicht im Stack liegen lassen
  mbedtls_platform_zeroize(roomKey, sizeof(roomKey));
}

IRAM_ATTR bool AudioCrypto::acceptCounter(uint32_t senderId, uint64_t session, uint32_t counter) {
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
  // Nonce unter der Sperre vergeben, rechnen danach ohne: ChaCha20 ist reine Software, braucht keine Hardware-Sperre
  uint8_t nonce[kNonceBytes];
  uint8_t key[kKeyBytes];
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (!enabled_) {
    xSemaphoreGive(mutex_);
    return false;
  }
  if (roomSession_ == 0 || roomCounter_ == UINT32_MAX) {
    esp_fill_random(&roomSession_, sizeof(roomSession_));
    roomCounter_ = 0;
  }
  std::memcpy(nonce, &roomSession_, sizeof(roomSession_));
  std::memcpy(nonce + sizeof(roomSession_), &roomCounter_, sizeof(roomCounter_));
  ++roomCounter_;
  std::memcpy(key, roomKey_, sizeof(key));
  xSemaphoreGive(mutex_);

  std::memcpy(out, header, headerLength);
  std::memcpy(out + headerLength, nonce, kNonceBytes);
  uint8_t* cipher = out + headerLength + kNonceBytes;
  chachaPolySeal(key, nonce, out, headerLength, payload, payloadLength, cipher, cipher + payloadLength);
  mbedtls_platform_zeroize(key, sizeof(key));
  outLength = headerLength + kNonceBytes + payloadLength + kTagBytes;
  return true;
}

AudioCrypto::Result AudioCrypto::openRoom(const uint8_t* packet, size_t length, size_t headerLength, uint32_t streamKey,
                                          uint8_t* payloadOut, size_t& payloadLength) {
  if (length < headerLength + kCryptoOverhead) return Result::Rejected;
  payloadLength = length - headerLength - kCryptoOverhead;
  const uint8_t* nonce = packet + headerLength;
  const uint8_t* cipher = nonce + kNonceBytes;
  uint8_t key[kKeyBytes];
  xSemaphoreTake(mutex_, portMAX_DELAY);
  const bool enabled = enabled_;
  std::memcpy(key, roomKey_, sizeof(key));
  xSemaphoreGive(mutex_);
  const bool authentic = enabled && chachaPolyOpen(key, nonce, packet, headerLength, cipher, payloadLength,
                                                   cipher + payloadLength, payloadOut);
  mbedtls_platform_zeroize(key, sizeof(key));
  if (!authentic) return Result::Rejected;
  uint64_t session;
  uint32_t counter;
  std::memcpy(&session, nonce, sizeof(session));
  std::memcpy(&counter, nonce + sizeof(session), sizeof(counter));
  xSemaphoreTake(mutex_, portMAX_DELAY);
  const bool fresh = acceptCounter(streamKey, session, counter);
  xSemaphoreGive(mutex_);
  return fresh ? Result::Ok : Result::Duplicate;
}

IRAM_ATTR AudioCrypto::Result AudioCrypto::open(const uint8_t* packet, size_t length, uint8_t* out, size_t& outLength) {
  constexpr size_t kHeader = sizeof(PacketHeader);
  if (length < kHeader + kCryptoOverhead) return Result::Rejected;
  const size_t cipherLength = length - kHeader - kCryptoOverhead;
  const uint8_t* nonce = packet + kHeader;
  const uint8_t* cipher = nonce + kNonceBytes;
  const uint8_t* tag = cipher + cipherLength;

  uint32_t magic;
  std::memcpy(&magic, packet, sizeof(magic));
  bool authentic;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (magic == kMagicEncryptedChaCha) {
    // ChaCha rechnet ohne Sperre (reine Software, Schlüssel als Kopie): Der Webserver-Task wartet so nie lange
    uint8_t key[kKeyBytes];
    const bool enabled = enabled_;
    std::memcpy(key, chachaKey_, sizeof(key));
    xSemaphoreGive(mutex_);
    authentic = enabled && chachaPolyOpen(key, nonce, packet, kHeader, cipher, cipherLength, tag, out + kHeader);
    mbedtls_platform_zeroize(key, sizeof(key));
    xSemaphoreTake(mutex_, portMAX_DELAY);
  } else {
    authentic = enabled_ && gcm_.open(nonce, packet, kHeader, cipher, cipherLength, tag, out + kHeader);
  }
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
