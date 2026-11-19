// ChaCha20-Poly1305 (RFC 8439) in reiner Software, für die Raumpakete (Leiter ↔ Folger).
//
// Warum nicht AES-GCM wie bei den Sendern: Auf dem ESP32-S3 läuft AES über die Hardware mit DMA. Ver- und
// Entschlüsseln aus zwei Tasks gleichzeitig (Leiter verschlüsselt für die Räume, während der Netzwerk-Task den Ton der
// Sender entschlüsselt) ließ esp_aes_process_dma endlos warten: Kern 0 blockiert, Task-Watchdog, Neustart.
// ChaCha20-Poly1305 braucht keine Hardware, ist genauso sicher (TLS 1.3, WireGuard) und auf dem ESP schnell genug
// (~1 % eines Kerns für 240 Raumpakete pro Sekunde). Geprüft gegen RFC 8439 (Host-Test) und OpenSSL (room_follower).
#pragma once

#include <cstddef>
#include <cstdint>

namespace skyaudio {

constexpr size_t kChaChaKeyBytes = 32;
constexpr size_t kChaChaNonceBytes = 12;
constexpr size_t kPolyTagBytes = 16;

// Verschlüsselt plain (length Byte) nach cipher und berechnet die Prüfsumme über aad und Chiffrat.
// cipher darf gleich plain sein.
void chachaPolySeal(const uint8_t key[kChaChaKeyBytes], const uint8_t nonce[kChaChaNonceBytes], const uint8_t* aad,
                    size_t aadLength, const uint8_t* plain, size_t length, uint8_t* cipher, uint8_t tag[kPolyTagBytes]);

// Prüft zuerst die Prüfsumme (Vergleich in konstanter Zeit), entschlüsselt nur bei Erfolg. false = gefälscht/kaputt.
bool chachaPolyOpen(const uint8_t key[kChaChaKeyBytes], const uint8_t nonce[kChaChaNonceBytes], const uint8_t* aad,
                    size_t aadLength, const uint8_t* cipher, size_t length, const uint8_t tag[kPolyTagBytes], uint8_t* plain);

}  // namespace skyaudio
