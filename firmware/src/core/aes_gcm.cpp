#include "aes_gcm.h"

#include "hot_path.h"  // für ältere Sender (SKYE): Entschlüsseln je Paket auf Kern 0

#include <cstring>

namespace skyaudio {

namespace {

// AES-S-Box (FIPS 197)
const uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d,
    0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
    0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf, 0xd0, 0xef, 0xaa, 0xfb,
    0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d,
    0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
    0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9,
    0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

// T-Tabellen für schnelle Runden: einmal beim ersten Gebrauch berechnet (4 KB)
uint32_t te0[256], te1[256], te2[256], te3[256];
bool tablesReady = false;

inline uint8_t xtime(uint8_t x) { return static_cast<uint8_t>((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }

void buildTables() {
  if (tablesReady) return;
  for (int i = 0; i < 256; ++i) {
    const uint8_t s = kSbox[i];
    const uint8_t s2 = xtime(s);
    const uint8_t s3 = static_cast<uint8_t>(s2 ^ s);
    const uint32_t word = (static_cast<uint32_t>(s2) << 24) | (static_cast<uint32_t>(s) << 16) |
                          (static_cast<uint32_t>(s) << 8) | s3;
    te0[i] = word;
    te1[i] = (word >> 8) | (word << 24);
    te2[i] = (word >> 16) | (word << 16);
    te3[i] = (word >> 24) | (word << 8);
  }
  tablesReady = true;
}

inline uint32_t loadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
inline void storeBe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24); p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8); p[3] = static_cast<uint8_t>(v);
}
inline uint64_t loadBe64(const uint8_t* p) { return (static_cast<uint64_t>(loadBe32(p)) << 32) | loadBe32(p + 4); }
inline void storeBe64(uint8_t* p, uint64_t v) {
  storeBe32(p, static_cast<uint32_t>(v >> 32));
  storeBe32(p + 4, static_cast<uint32_t>(v));
}

uint32_t subWord(uint32_t w) {
  return (static_cast<uint32_t>(kSbox[w >> 24]) << 24) | (static_cast<uint32_t>(kSbox[(w >> 16) & 0xff]) << 16) |
         (static_cast<uint32_t>(kSbox[(w >> 8) & 0xff]) << 8) | kSbox[w & 0xff];
}

// Rest bei der 4-Bit-Multiplikation (aus mbedTLS gcm.c)
const uint64_t kLast4[16] = {0x0000, 0x1c20, 0x3840, 0x2460, 0x7080, 0x6ca0, 0x48c0, 0x54e0,
                             0xe100, 0xfd20, 0xd940, 0xc560, 0x9180, 0x8da0, 0xa9c0, 0xb5e0};

}  // namespace

void AesGcm::setKey(const uint8_t key[kKeyBytes]) {
  buildTables();
  // AES-256-Schlüsselausbau (FIPS 197, 5.2): Nk = 8, 14 Runden
  for (int i = 0; i < 8; ++i) roundKeys_[i] = loadBe32(key + 4 * i);
  uint32_t rcon = 0x01000000;
  for (int i = 8; i < 60; ++i) {
    uint32_t temp = roundKeys_[i - 1];
    if (i % 8 == 0) {
      temp = subWord((temp << 8) | (temp >> 24)) ^ rcon;
      rcon = static_cast<uint32_t>(xtime(static_cast<uint8_t>(rcon >> 24))) << 24;
    } else if (i % 8 == 4) {
      temp = subWord(temp);
    }
    roundKeys_[i] = roundKeys_[i - 8] ^ temp;
  }
  // GHASH-Schlüssel H = E(K, 0) und die 4-Bit-Tabellen (mbedTLS gcm_gen_table)
  uint8_t zero[16] = {}, h[16];
  encryptBlock(zero, h);
  uint64_t vh = loadBe64(h), vl = loadBe64(h + 8);
  hl_[8] = vl;
  hh_[8] = vh;
  hh_[0] = hl_[0] = 0;
  for (int i = 4; i > 0; i >>= 1) {
    const uint32_t t = static_cast<uint32_t>(vl & 1) * 0xe1000000u;
    vl = (vh << 63) | (vl >> 1);
    vh = (vh >> 1) ^ (static_cast<uint64_t>(t) << 32);
    hl_[i] = vl;
    hh_[i] = vh;
  }
  for (int i = 2; i <= 8; i *= 2) {
    vh = hh_[i];
    vl = hl_[i];
    for (int j = 1; j < i; ++j) {
      hh_[i + j] = vh ^ hh_[j];
      hl_[i + j] = vl ^ hl_[j];
    }
  }
  std::memset(h, 0, sizeof(h));
}

void AesGcm::clear() {
  std::memset(roundKeys_, 0, sizeof(roundKeys_));
  std::memset(hl_, 0, sizeof(hl_));
  std::memset(hh_, 0, sizeof(hh_));
}

SKYAUDIO_HOT void AesGcm::encryptBlock(const uint8_t in[16], uint8_t out[16]) const {
  const uint32_t* rk = roundKeys_;
  uint32_t s0 = loadBe32(in) ^ rk[0], s1 = loadBe32(in + 4) ^ rk[1], s2 = loadBe32(in + 8) ^ rk[2], s3 = loadBe32(in + 12) ^ rk[3];
  for (int round = 1; round < 14; ++round) {
    rk += 4;
    const uint32_t t0 = te0[s0 >> 24] ^ te1[(s1 >> 16) & 0xff] ^ te2[(s2 >> 8) & 0xff] ^ te3[s3 & 0xff] ^ rk[0];
    const uint32_t t1 = te0[s1 >> 24] ^ te1[(s2 >> 16) & 0xff] ^ te2[(s3 >> 8) & 0xff] ^ te3[s0 & 0xff] ^ rk[1];
    const uint32_t t2 = te0[s2 >> 24] ^ te1[(s3 >> 16) & 0xff] ^ te2[(s0 >> 8) & 0xff] ^ te3[s1 & 0xff] ^ rk[2];
    const uint32_t t3 = te0[s3 >> 24] ^ te1[(s0 >> 16) & 0xff] ^ te2[(s1 >> 8) & 0xff] ^ te3[s2 & 0xff] ^ rk[3];
    s0 = t0; s1 = t1; s2 = t2; s3 = t3;
  }
  rk += 4;  // letzte Runde ohne MixColumns
  const auto last = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t key) {
    return ((static_cast<uint32_t>(kSbox[a >> 24]) << 24) | (static_cast<uint32_t>(kSbox[(b >> 16) & 0xff]) << 16) |
            (static_cast<uint32_t>(kSbox[(c >> 8) & 0xff]) << 8) | kSbox[d & 0xff]) ^ key;
  };
  storeBe32(out, last(s0, s1, s2, s3, rk[0]));
  storeBe32(out + 4, last(s1, s2, s3, s0, rk[1]));
  storeBe32(out + 8, last(s2, s3, s0, s1, rk[2]));
  storeBe32(out + 12, last(s3, s0, s1, s2, rk[3]));
}

// x = x · H in GF(2^128) (mbedTLS gcm_mult)
SKYAUDIO_HOT void AesGcm::ghashMultiply(uint8_t x[16]) const {
  uint8_t lo = x[15] & 0xf;
  uint64_t zh = hh_[lo], zl = hl_[lo];
  for (int i = 15; i >= 0; --i) {
    lo = x[i] & 0xf;
    const uint8_t hi = (x[i] >> 4) & 0xf;
    if (i != 15) {
      const uint8_t rem = static_cast<uint8_t>(zl & 0xf);
      zl = (zh << 60) | (zl >> 4);
      zh = (zh >> 4) ^ (kLast4[rem] << 48);
      zh ^= hh_[lo];
      zl ^= hl_[lo];
    }
    const uint8_t rem = static_cast<uint8_t>(zl & 0xf);
    zl = (zh << 60) | (zl >> 4);
    zh = (zh >> 4) ^ (kLast4[rem] << 48);
    zh ^= hh_[hi];
    zl ^= hl_[hi];
  }
  storeBe64(x, zh);
  storeBe64(x + 8, zl);
}

SKYAUDIO_HOT void AesGcm::computeTag(const uint8_t j0[16], const uint8_t* aad, size_t aadLength, const uint8_t* cipher, size_t length,
                        uint8_t tag[16]) const {
  uint8_t x[16] = {};
  const auto absorb = [&](const uint8_t* data, size_t size) {
    for (size_t done = 0; done < size; done += 16) {
      const size_t chunk = size - done < 16 ? size - done : 16;
      for (size_t i = 0; i < chunk; ++i) x[i] ^= data[done + i];  // Rest bleibt mit Nullen aufgefüllt
      ghashMultiply(x);
    }
  };
  absorb(aad, aadLength);
  absorb(cipher, length);
  uint8_t lengths[16];
  storeBe64(lengths, static_cast<uint64_t>(aadLength) * 8);
  storeBe64(lengths + 8, static_cast<uint64_t>(length) * 8);
  for (int i = 0; i < 16; ++i) x[i] ^= lengths[i];
  ghashMultiply(x);
  uint8_t ej0[16];
  encryptBlock(j0, ej0);
  for (int i = 0; i < 16; ++i) tag[i] = static_cast<uint8_t>(x[i] ^ ej0[i]);
}

SKYAUDIO_HOT void AesGcm::ctr(const uint8_t j0[16], const uint8_t* in, size_t length, uint8_t* out) const {
  uint8_t counter[16], stream[16];
  std::memcpy(counter, j0, 16);
  for (size_t done = 0; done < length; done += 16) {
    // inc32: nur die letzten 4 Byte zählen hoch
    storeBe32(counter + 12, loadBe32(counter + 12) + 1);
    encryptBlock(counter, stream);
    const size_t chunk = length - done < 16 ? length - done : 16;
    for (size_t i = 0; i < chunk; ++i) out[done + i] = static_cast<uint8_t>(in[done + i] ^ stream[i]);
  }
}

void AesGcm::seal(const uint8_t nonce[kNonceBytes], const uint8_t* aad, size_t aadLength, const uint8_t* plain, size_t length,
                  uint8_t* cipher, uint8_t tag[kTagBytes]) const {
  uint8_t j0[16] = {};
  std::memcpy(j0, nonce, 12);
  j0[15] = 1;  // 96-Bit-Nonce: J0 = Nonce ‖ 0x00000001
  ctr(j0, plain, length, cipher);
  computeTag(j0, aad, aadLength, cipher, length, tag);
}

SKYAUDIO_HOT bool AesGcm::open(const uint8_t nonce[kNonceBytes], const uint8_t* aad, size_t aadLength, const uint8_t* cipher, size_t length,
                  const uint8_t tag[kTagBytes], uint8_t* plain) const {
  uint8_t j0[16] = {};
  std::memcpy(j0, nonce, 12);
  j0[15] = 1;
  uint8_t expected[16];
  computeTag(j0, aad, aadLength, cipher, length, expected);
  uint8_t difference = 0;
  for (int i = 0; i < 16; ++i) difference |= static_cast<uint8_t>(expected[i] ^ tag[i]);
  if (difference != 0) return false;
  ctr(j0, cipher, length, plain);
  return true;
}

}  // namespace skyaudio
