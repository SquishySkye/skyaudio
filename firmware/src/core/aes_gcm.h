// AES-256-GCM in reiner Software, für den Ton der Sender (SKYE-Pakete).
//
// Warum nicht mbedTLS: Dessen AES läuft auf dem ESP32-S3 über die Hardware mit DMA. Unter Last (Leiter mehrerer Räume:
// Ton entschlüsseln, Raumpakete verschlüsseln und verschicken) blieb esp_aes_process_dma bzw. esp_aes_gcm_auth_decrypt
// nach 20–40 s endlos hängen: Kern 0 blockiert, Task-Watchdog, Neustart. Diese Umsetzung braucht keine Hardware.
// Kosten auf dem ESP: grob 0,1 ms je Audiopaket (400/s ≈ 4 % eines Kerns).
//
// Tabellen-AES (FIPS 197) und GHASH mit 4-Bit-Tabellen (Shoup, wie in mbedTLS gcm.c). Geprüft gegen den NIST-
// Testvektor (Host-Test) und gegen OpenSSL mit zufälligen Daten in allen Paketlängen.
#pragma once

#include <cstddef>
#include <cstdint>

namespace skyaudio {

class AesGcm {
 public:
  static constexpr size_t kKeyBytes = 32;
  static constexpr size_t kNonceBytes = 12;
  static constexpr size_t kTagBytes = 16;

  void setKey(const uint8_t key[kKeyBytes]);
  void clear();

  void seal(const uint8_t nonce[kNonceBytes], const uint8_t* aad, size_t aadLength, const uint8_t* plain, size_t length,
            uint8_t* cipher, uint8_t tag[kTagBytes]) const;
  // Prüft die Prüfsumme (konstante Zeit) und entschlüsselt nur bei Erfolg.
  bool open(const uint8_t nonce[kNonceBytes], const uint8_t* aad, size_t aadLength, const uint8_t* cipher, size_t length,
            const uint8_t tag[kTagBytes], uint8_t* plain) const;

 private:
  void encryptBlock(const uint8_t in[16], uint8_t out[16]) const;
  void ghashMultiply(uint8_t x[16]) const;
  void computeTag(const uint8_t j0[16], const uint8_t* aad, size_t aadLength, const uint8_t* cipher, size_t length,
                  uint8_t tag[16]) const;
  void ctr(const uint8_t j0[16], const uint8_t* in, size_t length, uint8_t* out) const;

  uint32_t roundKeys_[60] = {};  // AES-256: 15 Rundenschlüssel à 4 Wörter
  uint64_t hl_[16] = {}, hh_[16] = {};  // GHASH-Tabellen für H
};

}  // namespace skyaudio
