#include "chachapoly.h"

#include <cstring>

#include "hot_path.h"  // im IRAM: Entschlüsseln läuft für jedes Paket auf Kern 0, neben dem WLAN-Treiber

namespace skyaudio {

namespace {

inline uint32_t load32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline void store32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

inline uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

#define SKY_QUARTER(a, b, c, d) \
  a += b; d ^= a; d = rotl(d, 16); \
  c += d; b ^= c; b = rotl(b, 12); \
  a += b; d ^= a; d = rotl(d, 8);  \
  c += d; b ^= c; b = rotl(b, 7);

// Ein ChaCha20-Block (64 Byte Schlüsselstrom) für Zähler counter (RFC 8439, 2.3).
// Liefert den Block als 16 Wörter (zum wortweisen XOR) statt als Bytes.
SKYAUDIO_HOT void chachaBlockWords(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint32_t out[16]) {
  uint32_t state[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};  // "expand 32-byte k"
  for (int i = 0; i < 8; ++i) state[4 + i] = load32(key + 4 * i);
  state[12] = counter;
  for (int i = 0; i < 3; ++i) state[13 + i] = load32(nonce + 4 * i);
  uint32_t x[16];
  std::memcpy(x, state, sizeof(x));
  for (int round = 0; round < 10; ++round) {  // 20 Runden = 10 Doppelrunden
    SKY_QUARTER(x[0], x[4], x[8], x[12]) SKY_QUARTER(x[1], x[5], x[9], x[13])
    SKY_QUARTER(x[2], x[6], x[10], x[14]) SKY_QUARTER(x[3], x[7], x[11], x[15])
    SKY_QUARTER(x[0], x[5], x[10], x[15]) SKY_QUARTER(x[1], x[6], x[11], x[12])
    SKY_QUARTER(x[2], x[7], x[8], x[13]) SKY_QUARTER(x[3], x[4], x[9], x[14])
  }
  for (int i = 0; i < 16; ++i) out[i] = x[i] + state[i];
}

void chachaBlock(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
  uint32_t words[16];
  chachaBlockWords(key, counter, nonce, words);
  for (int i = 0; i < 16; ++i) store32(out + 4 * i, words[i]);
}

// out = in XOR Schlüsselstrom ab Zähler 1 (Zähler 0 liefert den Poly1305-Schlüssel).
SKYAUDIO_HOT void chachaXor(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* in, size_t length,
                            uint8_t* out) {
  uint32_t stream[16];
  uint32_t counter = 1;
  size_t done = 0;
  // Liegen Ein- und Ausgabe auf 4-Byte-Grenzen (bei unseren Paketen immer: Ton beginnt bei Byte 32 bzw. 20),
  // wortweise XOR. Der Xtensa-Kern kann keine ungeraden Wortzugriffe; dann bleibt es byteweise.
  if (((reinterpret_cast<uintptr_t>(in) | reinterpret_cast<uintptr_t>(out)) & 3) == 0) {
    const auto* inWords = reinterpret_cast<const uint32_t*>(in);
    auto* outWords = reinterpret_cast<uint32_t*>(out);
    for (; done + 64 <= length; done += 64, ++counter, inWords += 16, outWords += 16) {
      chachaBlockWords(key, counter, nonce, stream);  // Schlüsselstrom little-endian, wie ESP und PC
      for (int i = 0; i < 16; ++i) outWords[i] = inWords[i] ^ stream[i];
    }
  }
  for (; done < length; done += 64, ++counter) {
    uint8_t bytes[64];
    chachaBlockWords(key, counter, nonce, stream);
    for (int i = 0; i < 16; ++i) store32(bytes + 4 * i, stream[i]);
    const size_t chunk = length - done < 64 ? length - done : 64;
    for (size_t i = 0; i < chunk; ++i) out[done + i] = in[done + i] ^ bytes[i];
  }
}

// Poly1305 mit fünf 26-Bit-Gliedern (nach poly1305-donna, 32-Bit-Fassung; RFC 8439, 2.5).
class Poly1305 {
 public:
  explicit Poly1305(const uint8_t key[32]) {
    r_[0] = load32(key + 0) & 0x3ffffff;
    r_[1] = (load32(key + 3) >> 2) & 0x3ffff03;
    r_[2] = (load32(key + 6) >> 4) & 0x3ffc0ff;
    r_[3] = (load32(key + 9) >> 6) & 0x3f03fff;
    r_[4] = (load32(key + 12) >> 8) & 0x00fffff;
    for (int i = 0; i < 4; ++i) pad_[i] = load32(key + 16 + 4 * i);
  }

  // Nimmt Daten auf; mit pad16 = true wird auf volle 16 Byte mit Nullen aufgefüllt (AEAD-Aufbau, RFC 8439 2.8).
  SKYAUDIO_HOT void update(const uint8_t* data, size_t length, bool pad16) {
    while (length >= 16) {
      block(data, false);
      data += 16;
      length -= 16;
    }
    if (length > 0) {
      uint8_t last[16] = {};
      std::memcpy(last, data, length);
      if (pad16) {
        block(last, false);  // aufgefüllter Block: wie ein voller 16-Byte-Block
      } else {
        last[length] = 1;    // Teilblock ohne Auffüllen: Ende markieren (hier nicht gebraucht, der Vollständigkeit halber)
        block(last, true);
      }
    }
  }

  void finish(uint8_t tag[16]) {
    uint32_t h0 = h_[0], h1 = h_[1], h2 = h_[2], h3 = h_[3], h4 = h_[4];
    uint32_t c = h1 >> 26; h1 &= 0x3ffffff;
    h2 += c; c = h2 >> 26; h2 &= 0x3ffffff;
    h3 += c; c = h3 >> 26; h3 &= 0x3ffffff;
    h4 += c; c = h4 >> 26; h4 &= 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
    h1 += c;
    // h - p berechnen und je nach Vorzeichen wählen (konstante Zeit)
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1;  // alles 1, wenn h >= p
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2; h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;
    // zu 4 × 32 Bit zusammensetzen und das zweite Schlüsselstück addieren
    h0 = (h0 | (h1 << 26)) & 0xffffffff;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffff;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffff;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffff;
    uint64_t f = static_cast<uint64_t>(h0) + pad_[0]; h0 = static_cast<uint32_t>(f);
    f = static_cast<uint64_t>(h1) + pad_[1] + (f >> 32); h1 = static_cast<uint32_t>(f);
    f = static_cast<uint64_t>(h2) + pad_[2] + (f >> 32); h2 = static_cast<uint32_t>(f);
    f = static_cast<uint64_t>(h3) + pad_[3] + (f >> 32); h3 = static_cast<uint32_t>(f);
    store32(tag + 0, h0); store32(tag + 4, h1); store32(tag + 8, h2); store32(tag + 12, h3);
  }

 private:
  SKYAUDIO_HOT void block(const uint8_t* m, bool final) {
    const uint32_t hibit = final ? 0 : (1u << 24);  // 2^128 für volle Blöcke
    const uint32_t r0 = r_[0], r1 = r_[1], r2 = r_[2], r3 = r_[3], r4 = r_[4];
    const uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = h_[0], h1 = h_[1], h2 = h_[2], h3 = h_[3], h4 = h_[4];
    h0 += load32(m + 0) & 0x3ffffff;
    h1 += (load32(m + 3) >> 2) & 0x3ffffff;
    h2 += (load32(m + 6) >> 4) & 0x3ffffff;
    h3 += (load32(m + 9) >> 6) & 0x3ffffff;
    h4 += (load32(m + 12) >> 8) | hibit;
    const uint64_t d0 = static_cast<uint64_t>(h0) * r0 + static_cast<uint64_t>(h1) * s4 + static_cast<uint64_t>(h2) * s3 +
                        static_cast<uint64_t>(h3) * s2 + static_cast<uint64_t>(h4) * s1;
    uint64_t d1 = static_cast<uint64_t>(h0) * r1 + static_cast<uint64_t>(h1) * r0 + static_cast<uint64_t>(h2) * s4 +
                  static_cast<uint64_t>(h3) * s3 + static_cast<uint64_t>(h4) * s2;
    uint64_t d2 = static_cast<uint64_t>(h0) * r2 + static_cast<uint64_t>(h1) * r1 + static_cast<uint64_t>(h2) * r0 +
                  static_cast<uint64_t>(h3) * s4 + static_cast<uint64_t>(h4) * s3;
    uint64_t d3 = static_cast<uint64_t>(h0) * r3 + static_cast<uint64_t>(h1) * r2 + static_cast<uint64_t>(h2) * r1 +
                  static_cast<uint64_t>(h3) * r0 + static_cast<uint64_t>(h4) * s4;
    uint64_t d4 = static_cast<uint64_t>(h0) * r4 + static_cast<uint64_t>(h1) * r3 + static_cast<uint64_t>(h2) * r2 +
                  static_cast<uint64_t>(h3) * r1 + static_cast<uint64_t>(h4) * r0;
    uint32_t c = static_cast<uint32_t>(d0 >> 26); h0 = static_cast<uint32_t>(d0) & 0x3ffffff;
    d1 += c; c = static_cast<uint32_t>(d1 >> 26); h1 = static_cast<uint32_t>(d1) & 0x3ffffff;
    d2 += c; c = static_cast<uint32_t>(d2 >> 26); h2 = static_cast<uint32_t>(d2) & 0x3ffffff;
    d3 += c; c = static_cast<uint32_t>(d3 >> 26); h3 = static_cast<uint32_t>(d3) & 0x3ffffff;
    d4 += c; c = static_cast<uint32_t>(d4 >> 26); h4 = static_cast<uint32_t>(d4) & 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
    h1 += c;
    h_[0] = h0; h_[1] = h1; h_[2] = h2; h_[3] = h3; h_[4] = h4;
  }

  uint32_t r_[5];
  uint32_t h_[5] = {};
  uint32_t pad_[4];
};

void computeTag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aadLength,
                const uint8_t* cipher, size_t length, uint8_t tag[16]) {
  uint8_t block0[64];
  chachaBlock(key, 0, nonce, block0);  // erste 32 Byte = einmaliger Poly1305-Schlüssel
  Poly1305 poly(block0);
  poly.update(aad, aadLength, true);
  poly.update(cipher, length, true);
  uint8_t lengths[16];
  const uint64_t a = aadLength, c = length;
  for (int i = 0; i < 8; ++i) {
    lengths[i] = static_cast<uint8_t>(a >> (8 * i));
    lengths[8 + i] = static_cast<uint8_t>(c >> (8 * i));
  }
  poly.update(lengths, 16, true);
  poly.finish(tag);
  std::memset(block0, 0, sizeof(block0));
}

}  // namespace

void chachaPolySeal(const uint8_t key[kChaChaKeyBytes], const uint8_t nonce[kChaChaNonceBytes], const uint8_t* aad,
                    size_t aadLength, const uint8_t* plain, size_t length, uint8_t* cipher, uint8_t tag[kPolyTagBytes]) {
  chachaXor(key, nonce, plain, length, cipher);
  computeTag(key, nonce, aad, aadLength, cipher, length, tag);
}

bool chachaPolyOpen(const uint8_t key[kChaChaKeyBytes], const uint8_t nonce[kChaChaNonceBytes], const uint8_t* aad,
                    size_t aadLength, const uint8_t* cipher, size_t length, const uint8_t tag[kPolyTagBytes], uint8_t* plain) {
  uint8_t expected[kPolyTagBytes];
  computeTag(key, nonce, aad, aadLength, cipher, length, expected);
  uint8_t difference = 0;
  for (size_t i = 0; i < kPolyTagBytes; ++i) difference |= static_cast<uint8_t>(expected[i] ^ tag[i]);
  if (difference != 0) return false;
  chachaXor(key, nonce, cipher, length, plain);
  return true;
}

}  // namespace skyaudio
