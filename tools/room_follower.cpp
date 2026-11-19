// Folgender Raum auf dem PC: benutzt denselben Code wie die Firmware (ClockSync, SyncLane) und prüft so den Weg
// Leiter-ESP → Folger auf echter Hardware, ohne zweiten ESP. Ton wird nur ausgewertet, nicht abgespielt.
//
//   g++ -std=c++17 -O2 tools/room_follower.cpp firmware/src/core/*.cpp -lcrypto -o room_follower
//   echo "<Audio-Passwort oder ->" | ./room_follower <Sekunden>
//
// Lauscht auf UDP 7356 (Port der Räume), folgt dem ersten Leiter, der einlädt, und meldet am Ende: Einladungen,
// Tonpakete, Entschlüsselung, Laufzeit des Uhrabgleichs, Reserve bis zum Spielzeitpunkt und Abweichung des Folgers.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "../firmware/src/core/room_sync.h"

using namespace skyaudio;

namespace {

int64_t nowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ChaCha20-Poly1305 öffnen wie AudioCrypto::openRoom (mit OpenSSL, damit die eigene Umsetzung gegengeprüft wird):
// Kopf = AAD, danach Nonce 12, Chiffrat, Prüfsumme 16.
bool openRoom(const uint8_t* key, const uint8_t* packet, size_t length, size_t headerLength, std::vector<uint8_t>& out) {
  if (length < headerLength + kCryptoOverhead) return false;
  const size_t cipherLength = length - headerLength - kCryptoOverhead;
  const uint8_t* nonce = packet + headerLength;
  const uint8_t* cipher = nonce + kNonceBytes;
  const uint8_t* tag = cipher + cipherLength;
  out.resize(cipherLength);
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  int len = 0;
  bool ok = EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1 &&
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, kNonceBytes, nullptr) == 1 &&
            EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1 &&
            EVP_DecryptUpdate(ctx, nullptr, &len, packet, static_cast<int>(headerLength)) == 1 &&
            (cipherLength == 0 || EVP_DecryptUpdate(ctx, out.data(), &len, cipher, static_cast<int>(cipherLength)) == 1) &&
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, kTagBytes, const_cast<uint8_t*>(tag)) == 1 &&
            EVP_DecryptFinal_ex(ctx, out.data() + cipherLength, &len) == 1;
  EVP_CIPHER_CTX_free(ctx);
  return ok;
}

double percentile(std::vector<double> values, double p) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
}

}  // namespace

int main(int argc, char** argv) {
  const double seconds = argc > 1 ? std::stod(argv[1]) : 30.0;
  std::string passphrase;
  std::getline(std::cin, passphrase);
  uint8_t key[kKeyBytes] = {};
  const bool encrypted = !passphrase.empty() && passphrase != "-";
  if (encrypted) {
    PKCS5_PBKDF2_HMAC(passphrase.data(), static_cast<int>(passphrase.size()), reinterpret_cast<const uint8_t*>(kRoomKeySalt),
                      sizeof(kRoomKeySalt) - 1, kKeyIterations, EVP_sha256(), kKeyBytes, key);
  }
  std::fill(passphrase.begin(), passphrase.end(), '\0');

  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in bindAddress = {};
  bindAddress.sin_family = AF_INET;
  bindAddress.sin_port = htons(7356);
  if (bind(fd, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) < 0) {
    std::perror("bind 7356");
    return 1;
  }
  timeval timeout = {0, 500};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

  ClockSync clock;
  SyncLane lane;
  RoomGapTracker gaps;  // Nachforderung wie im ESP-Folger (prüft so den Leiter-Teil auf echter Hardware)
  const bool useNack = std::getenv("NO_NACK") == nullptr;
  // DROP=3: 3 % der Tonpakete absichtlich wegwerfen (Prüfung der Nachforderung, das echte WLAN verliert kaum etwas)
  const int dropPercent = std::getenv("DROP") ? std::atoi(std::getenv("DROP")) : 0;
  uint32_t dropState = 12345, dropped = 0;
  std::vector<StereoFrame> ring(1 << 15);
  lane.init(ring.data(), static_cast<uint32_t>(ring.size()));

  sockaddr_in leader = {};
  bool haveLeader = false;
  uint32_t groupId = 0;
  int invites = 0, audioPackets = 0, rejected = 0;
  std::vector<double> rtts, margins, errors;
  // Verlauf je 5 s (Fehlersuche: springt die Reserve oder läuft sie weg?)
  std::vector<double> windowMargins, windowRtts;
  int64_t nextReport = 0;
  // Echte Frame-Rate des Leiters in Leiterzeit: Frames je µs Spielzeit über die ganze Messung
  bool haveFirstAudio = false;
  uint32_t firstFrame = 0, lastFrame = 0;
  int64_t firstPlayAt = 0, lastPlayAt = 0;
  std::vector<float> block(48 * 2);
  const int64_t start = nowUs();
  int64_t nextTime = start, nextRender = start;
  uint8_t buffer[2048];

  while (nowUs() - start < static_cast<int64_t>(seconds * 1e6)) {
    sockaddr_in from = {};
    socklen_t fromLength = sizeof(from);
    const ssize_t got = recvfrom(fd, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
    const int64_t arrived = nowUs();
    const uint32_t nowMs = static_cast<uint32_t>((arrived - start) / 1000);
    if (got >= 4) {
      uint32_t magic;
      std::memcpy(&magic, buffer, 4);
      if (magic == kMagicRoomGroup && got >= static_cast<ssize_t>(kRoomGroupClear)) {
        RoomGroupPacket group = {};
        std::memcpy(&group, buffer, kRoomGroupClear);
        std::vector<uint8_t> name;
        bool authentic;
        if ((group.flags & kRoomFlagSealed) != 0) {
          authentic = encrypted && openRoom(key, buffer, static_cast<size_t>(got), kRoomGroupClear, name) &&
                      name.size() == sizeof(group) - kRoomGroupClear;
          if (authentic) std::memcpy(reinterpret_cast<uint8_t*>(&group) + kRoomGroupClear, name.data(), name.size());
        } else {
          authentic = !encrypted && got >= static_cast<ssize_t>(sizeof(group));
          if (authentic) std::memcpy(&group, buffer, sizeof(group));
        }
        if (!authentic) { ++rejected; continue; }
        if (group.command == kRoomJoin) {
          ++invites;
          if (!haveLeader) std::printf("Einladung von %s (\"%.32s\"), Gruppe %u, Verzögerung %u ms\n", inet_ntoa(from.sin_addr),
                                       group.leaderName, group.groupId, group.delayMs);
          leader = from;
          groupId = group.groupId;
          haveLeader = true;
        }
      } else if (magic == kMagicRoomTime && got >= static_cast<ssize_t>(sizeof(RoomTimePacket))) {
        RoomTimePacket time;
        std::memcpy(&time, buffer, sizeof(time));
        if (time.type == 1) {
          clock.addSample(time.t1, time.t2, arrived);
          rtts.push_back((arrived - time.t1) / 1000.0);
          windowRtts.push_back(rtts.back());
        }
      } else if (magic == kMagicRoomAudio && got >= static_cast<ssize_t>(sizeof(RoomAudioHeader)) && haveLeader) {
        RoomAudioHeader header;
        std::memcpy(&header, buffer, sizeof(header));
        dropState = dropState * 1103515245u + 12345u;
        if (dropPercent > 0 && (dropState >> 16) % 100 < static_cast<uint32_t>(dropPercent)) { ++dropped; continue; }
        std::vector<uint8_t> pcm;
        if ((header.flags & kRoomFlagSealed) != 0) {
          if (!encrypted || !openRoom(key, buffer, static_cast<size_t>(got), sizeof(header), pcm)) { ++rejected; continue; }
        } else {
          pcm.assign(buffer + sizeof(header), buffer + got);
        }
        ++audioPackets;
        if (!haveFirstAudio) { firstFrame = header.frameIndex; firstPlayAt = header.playAtUs; haveFirstAudio = true; }
        lastFrame = header.frameIndex;
        lastPlayAt = header.playAtUs;
        // Reserve: wie lange vor seinem Spielzeitpunkt das Paket hier ist (in Leiterzeit)
        if (clock.valid()) {
          margins.push_back((header.playAtUs - clock.toLeader(arrived)) / 1000.0);
          windowMargins.push_back(margins.back());
        }
        lane.onPacket(header, pcm.data(), pcm.size(), nowMs);
        gaps.onPacket(header.frameIndex, static_cast<uint32_t>(pcm.size() / 6), header.sampleRate, nowMs);
      }
    }
    if (arrived - start >= nextReport) {
      if (nextReport > 0) {
        std::printf("  %3.0f s: Reserve Median %7.1f ms, Laufzeit min %5.1f ms, Gang %+6.1f ppm, Abweichung %+.2f ms, %s\n",
                    nextReport / 1e6, percentile(windowMargins, 0.5), percentile(windowRtts, 0), clock.driftPpm(),
                    lane.errorUs() / 1000.0, lane.locked() ? "eingerastet" : "-");
        if (lane.measuredRate() > 0) std::printf("         Rate des Leiters geschätzt %.2f Hz\n", lane.measuredRate());
        std::fflush(stdout);
      }
      windowMargins.clear();
      windowRtts.clear();
      nextReport += 5000000;
    }
    if (haveLeader && useNack) {
      RoomNackPacket nack = {};
      nack.count = static_cast<uint8_t>(gaps.collect(nack.ranges, kMaxNackRanges, nowMs,
                                                     [&](uint32_t start, uint32_t frames) { return lane.missing(start, frames); }));
      if (nack.count > 0) {
        nack.magic = kMagicRoomNack;
        nack.version = kProtocolVersion;
        nack.groupId = groupId;
        sockaddr_in target = leader;
        target.sin_port = htons(7356);
        sendto(fd, &nack, sizeof(nack), 0, reinterpret_cast<sockaddr*>(&target), sizeof(target));
      }
    }
    // Uhrabgleich viermal je Sekunde, wie der ESP
    if (haveLeader && arrived >= nextTime) {
      nextTime += 250000;
      RoomTimePacket time = {kMagicRoomTime, kProtocolVersion, 0, 0, groupId, lane.errorUs(), nowUs(), 0};
      sockaddr_in target = leader;
      target.sin_port = htons(7356);
      sendto(fd, &time, sizeof(time), 0, reinterpret_cast<sockaddr*>(&target), sizeof(target));
    }
    // "DAC" mit 48 kHz nach der PC-Uhr: je 1 ms ein Block
    while (nowUs() >= nextRender) {
      lane.render(block.data(), 48, nextRender + 3000, 48000, clock, nowMs);
      if (lane.locked() && nowUs() - start > (seconds - 10) * 1e6) errors.push_back(lane.errorUs() / 1000.0);
      nextRender += 1000;
    }
  }

  if (haveFirstAudio && lastPlayAt > firstPlayAt) {
    const double leaderRate = static_cast<double>(lastFrame - firstFrame) * 1e6 / static_cast<double>(lastPlayAt - firstPlayAt);
    std::printf("Frame-Rate des Leiters (in Leiterzeit): %.2f Hz = %+.0f ppm gegen 48000\n", leaderRate, (leaderRate / 48000.0 - 1) * 1e6);
  }
  std::printf("Einladungen: %d, Tonpakete: %d (%.0f/s), abgewiesen: %d, verschlüsselt erwartet: %s\n", invites, audioPackets,
              audioPackets / seconds, rejected, encrypted ? "ja" : "nein");
  if (!rtts.empty()) std::printf("Uhrabgleich: %zu Antworten, Laufzeit min %.1f / Median %.1f ms, Gang %+.1f ppm\n", rtts.size(),
                                 percentile(rtts, 0), percentile(rtts, 0.5), clock.driftPpm());
  if (!margins.empty()) std::printf("Reserve bis zum Spielzeitpunkt: min %.1f / Median %.1f / 5 %% %.1f ms\n", percentile(margins, 0),
                                    percentile(margins, 0.5), percentile(margins, 0.05));
  std::printf("Nachforderung %s: Lücken %u, absichtlich verworfen %u\n", useNack ? "an" : "aus", gaps.requested(), dropped);
  std::printf("Folger: eingerastet %s, Abweichung (letzte 10 s) Median %.2f ms, 95 %% %.2f ms, neu eingerastet %u×, verdeckt %u Frames\n",
              lane.locked() ? "ja" : "nein", percentile(errors, 0.5), std::max(std::fabs(percentile(errors, 0.05)), std::fabs(percentile(errors, 0.95))),
              lane.relocks(), lane.concealed());
  return 0;
}
