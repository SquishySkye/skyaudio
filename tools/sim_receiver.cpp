// Simulierter Empfänger: benimmt sich im Netz wie der ESP, schreibt den Ton aber in eine WAV-Datei.
//
// Er nutzt denselben Audiokern wie die Firmware. So lassen sich alle drei Sender (Linux, Windows, Android)
// samt Geräte-Suche ohne Hardware Ende-zu-Ende prüfen.
//
//   sim_receiver [--port N] [--seconds N] [--wav datei.wav] [--name NAME] [--latency MS] [--until-stop 1]
//                [--key PASSWORT] [--pack 1|2] [--bits 16|24|32] [--drop PROZENT] [--nack 0|1]
//
// --drop verwirft zufällig so viele Prozent der ankommenden Audiopakete (auch Nachlieferungen), wie ein
// schwaches WLAN. --nack 1 (Standard) fordert Lücken wie der ESP beim Sender nach (SKYN).
//
// Mit --pack schickt er wie der ESP einmal je Sekunde eine Rückmeldung (SKYF) mit diesem Paketfaktor an den
// Sender. In der JSON-Zeile steht danach "framesPerPacket" (Mittel ab 2 s nach dem ersten Paket).
//
// Mit --key verhält er sich wie ein ESP mit Audio-Passwort: nur SKYE-Pakete mit gültiger Prüfsumme,
// offene SKYA-Pakete werden abgewiesen (Zähler "authFailed" in der JSON-Zeile).
//
// Mit --until-stop endet er vorzeitig, sobald ein Stream gelaufen und wieder beendet ist.
//
// Am Ende steht eine JSON-Zeile mit Zählern und einer Pegelmessung des linken Kanals auf stdout.
#include <arpa/inet.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "../firmware/src/core/audio_core.h"

using namespace skyaudio;

namespace {

uint32_t monotonicMs() {
  using namespace std::chrono;
  return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// Minimaler WAV-Schreiber: 16 Bit Stereo.
void writeWav(const std::string& path, const std::vector<int16_t>& samples, uint32_t rate) {
  FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) return;
  const uint32_t dataBytes = static_cast<uint32_t>(samples.size() * 2);
  const uint32_t riffBytes = 36 + dataBytes;
  const uint32_t fmtBytes = 16;
  const uint16_t pcm = 1, channels = 2, bits = 16, blockAlign = 4;
  const uint32_t byteRate = rate * 4;
  std::fwrite("RIFF", 1, 4, file);
  std::fwrite(&riffBytes, 4, 1, file);
  std::fwrite("WAVEfmt ", 1, 8, file);
  std::fwrite(&fmtBytes, 4, 1, file);
  std::fwrite(&pcm, 2, 1, file);
  std::fwrite(&channels, 2, 1, file);
  std::fwrite(&rate, 4, 1, file);
  std::fwrite(&byteRate, 4, 1, file);
  std::fwrite(&blockAlign, 2, 1, file);
  std::fwrite(&bits, 2, 1, file);
  std::fwrite("data", 1, 4, file);
  std::fwrite(&dataBytes, 4, 1, file);
  std::fwrite(samples.data(), 2, samples.size(), file);
  std::fclose(file);
}

// Gegenstück zu AudioCrypto::open() der Firmware, hier mit OpenSSL statt mbedTLS.
class SimCrypto {
 public:
  bool setPassphrase(const std::string& passphrase) {
    if (PKCS5_PBKDF2_HMAC(passphrase.data(), static_cast<int>(passphrase.size()),
                          reinterpret_cast<const unsigned char*>(kKeySalt), sizeof(kKeySalt) - 1, kKeyIterations,
                          EVP_sha256(), kKeyBytes, key_) != 1) {
      return false;
    }
    enabled_ = true;
    return true;
  }
  bool enabled() const { return enabled_; }

  bool duplicate = false;  // letzter Fehlschlag war nur ein Duplikat
  bool open(const uint8_t* packet, size_t length, uint8_t* out, size_t& outLength) {
    duplicate = false;
    constexpr size_t kHeader = sizeof(PacketHeader);
    if (!enabled_ || length < kHeader + kCryptoOverhead) return false;
    const size_t cipherLength = length - kHeader - kCryptoOverhead;
    const uint8_t* nonce = packet + kHeader;
    const uint8_t* cipher = nonce + kNonceBytes;
    uint8_t tag[kTagBytes];
    std::memcpy(tag, cipher + cipherLength, kTagBytes);
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int len = 0;
    const bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceBytes, nullptr) == 1 &&
                    EVP_DecryptInit_ex(ctx, nullptr, nullptr, key_, nonce) == 1 &&
                    EVP_DecryptUpdate(ctx, nullptr, &len, packet, kHeader) == 1 &&
                    (cipherLength == 0 ||
                     EVP_DecryptUpdate(ctx, out + kHeader, &len, cipher, static_cast<int>(cipherLength)) == 1) &&
                    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagBytes, tag) == 1 &&
                    EVP_DecryptFinal_ex(ctx, out + kHeader + cipherLength, &len) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return false;
    // Einfacher Wiederholungsschutz: Zähler muss je Stream steigen (die Firmware erlaubt ein Fenster).
    uint64_t session;
    uint32_t counter;
    std::memcpy(&session, nonce, 8);
    std::memcpy(&counter, nonce + 8, 4);
    // Wiederholungsschutz mit Fenster wie die Firmware: Nachlieferungen (älter, aber nie gesehen) sind erlaubt.
    if (session != session_) { seen_.clear(); session_ = session; highest_ = counter; }
    if (static_cast<int32_t>(highest_ - counter) >= 1024) return false;
    if (!seen_.insert(counter).second) { duplicate = true; return false; }  // doppelte Nachlieferung, kein Angriff
    if (static_cast<int32_t>(counter - highest_) > 0) highest_ = counter;
    while (!seen_.empty() && static_cast<int32_t>(highest_ - *seen_.begin()) >= 1024) seen_.erase(seen_.begin());
    std::memcpy(out, packet, kHeader);
    std::memcpy(out, &kMagicAudio, sizeof(kMagicAudio));
    outLength = kHeader + cipherLength;
    return true;
  }

 private:
  bool enabled_ = false;
  unsigned char key_[kKeyBytes] = {};
  uint64_t session_ = 0;
  uint32_t highest_ = 0;
  std::set<uint32_t> seen_;
};

}  // namespace

int main(int argc, char** argv) {
  int port = kUdpPort;
  int seconds = 10;
  int latency = 20;
  std::string wavPath;
  std::string name = "Simulator";
  bool untilStop = false;
  std::string key;
  int pack = 0;
  int feedbackBits = 32;  // höchste Bittiefe in der Rückmeldung
  double dropPercent = 0.0;
  bool nack = true;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string option = argv[i];
    if (option == "--port") port = std::atoi(argv[i + 1]);
    else if (option == "--seconds") seconds = std::atoi(argv[i + 1]);
    else if (option == "--wav") wavPath = argv[i + 1];
    else if (option == "--name") name = argv[i + 1];
    else if (option == "--latency") latency = std::atoi(argv[i + 1]);
    else if (option == "--until-stop") untilStop = std::atoi(argv[i + 1]) != 0;
    else if (option == "--key") key = argv[i + 1];
    else if (option == "--pack") pack = std::atoi(argv[i + 1]);
    else if (option == "--bits") feedbackBits = std::atoi(argv[i + 1]);
    else if (option == "--drop") dropPercent = std::atof(argv[i + 1]);
    else if (option == "--nack") nack = std::atoi(argv[i + 1]) != 0;
  }

  const int socketFd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(socketFd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    std::perror("bind");
    return 2;
  }

  static std::vector<StereoFrame> ring(1u << 16);
  AudioCore core;
  core.init(ring.data(), static_cast<uint32_t>(ring.size()));
  DspParams params;
  params.volume = 1.f;
  params.limiter = false;
  // --latency 0 schaltet den automatischen Puffer ein, sonst gilt der feste Wert.
  params.autoLatency = latency == 0;
  params.latencyMs = static_cast<uint32_t>(latency == 0 ? 20 : latency);
  core.setParams(params);

  SimCrypto crypto;
  if (!key.empty() && !crypto.setPassphrase(key)) return 2;
  std::atomic<uint32_t> authFailed{0};
  std::atomic<uint32_t> decrypted{0};
  std::atomic<uint64_t> lateFrames{0};   // Frames in Audiopaketen der zweiten Hälfte
  std::atomic<uint32_t> latePackets{0};
  std::atomic<int> lastBits{0};  // Bittiefe des zuletzt angekommenen Audiopakets
  uint32_t firstAudioMs = 0;  // Paketgröße erst ab 2 s nach dem ersten Paket zählen: Bis dahin wirkt die Rückmeldung
  uint32_t lastFeedbackMs = 0;
  std::mt19937 lossRandom(42);
  std::uniform_real_distribution<double> lossDice(0.0, 100.0);
  std::atomic<uint32_t> dropped{0};
  // Wie AudioEngine::sendNacks der Firmware.
  const auto sendNacks = [&](const sockaddr_in& to, socklen_t toLength) {
    if (!nack) return;
    NackRange ranges[kMaxNackRanges];
    uint32_t senderId = 0;
    const size_t count = core.collectNacks(ranges, kMaxNackRanges, monotonicMs(), senderId);
    if (count == 0) return;
    uint8_t message[sizeof(NackHeader) + sizeof(ranges)];
    const NackHeader header = {kMagicNack, kProtocolVersion, static_cast<uint8_t>(count), 0, senderId};
    std::memcpy(message, &header, sizeof(header));
    std::memcpy(message + sizeof(header), ranges, count * sizeof(NackRange));
    sendto(socketFd, message, sizeof(header) + count * sizeof(NackRange), 0, reinterpret_cast<const sockaddr*>(&to), toLength);
  };
  // Wie AudioEngine::sendFeedback der Firmware.
  const auto feedback = [&](const uint8_t* clear, size_t clearLength, const sockaddr_in& to, socklen_t toLength) {
    if (firstAudioMs == 0) firstAudioMs = monotonicMs();
    if (clearLength > sizeof(PacketHeader) && monotonicMs() - firstAudioMs > 2000) {
      ++latePackets;
      lateFrames += (clearLength - sizeof(PacketHeader)) / (clear[6] == 2 ? 8 : (clear[6] == 1 ? 6 : 4));
      lastBits = clear[6] == 2 ? 32 : (clear[6] == 1 ? 24 : 16);
    }
    if (pack <= 0 || monotonicMs() - lastFeedbackMs < 1000) return;
    lastFeedbackMs = monotonicMs();
    PacketHeader header;
    std::memcpy(&header, clear, sizeof(header));
    FeedbackPacket reply = {kMagicFeedback, kProtocolVersion, static_cast<uint8_t>(pack), 1,
                            static_cast<uint8_t>(feedbackBits), header.senderId};
    sendto(socketFd, &reply, sizeof(reply), 0, reinterpret_cast<const sockaddr*>(&to), toLength);
  };

  bool running = true;

  // Wie auf dem ESP: Netzwerk in einem eigenen Thread, Audio im festen Takt.
  std::thread networkThread([&] {
    uint8_t packet[kMaxPacketBytes + 1];
    while (running) {
      pollfd descriptor{socketFd, POLLIN, 0};
      if (poll(&descriptor, 1, 100) <= 0) continue;
      sockaddr_in source = {};
      socklen_t sourceLength = sizeof(source);
      const ssize_t received = recvfrom(socketFd, packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&source), &sourceLength);
      if (received < 4) continue;
      uint32_t magic;
      std::memcpy(&magic, packet, sizeof(magic));
      if (magic == kMagicQuery) {
        std::string reply(reinterpret_cast<const char*>(&kMagicReply), 4);
        reply += "{\"name\":\"" + name + "\",\"hostname\":\"sim\",\"id\":\"SIM0\",\"http\":80,\"audio\":" +
                 std::to_string(port) + ",\"protocol\":1,\"firmware\":\"sim\"}";
        sendto(socketFd, reply.data(), reply.size(), 0, reinterpret_cast<sockaddr*>(&source), sourceLength);
        continue;
      }
      // Schwaches WLAN nachbilden: Audiopakete (keine Suchanfragen) zufällig verlieren.
      if ((magic == kMagicEncrypted || magic == kMagicAudio) && received > static_cast<ssize_t>(sizeof(PacketHeader)) &&
          dropPercent > 0.0 && lossDice(lossRandom) < dropPercent) {
        ++dropped;
        continue;
      }
      if (magic == kMagicEncrypted) {
        uint8_t clear[kMaxPacketBytes + 1];
        size_t clearLength = 0;
        if (crypto.open(packet, static_cast<size_t>(received), clear, clearLength)) {
          ++decrypted;
          if (core.onPacket(clear, clearLength, monotonicMs()) == AudioCore::PacketResult::Accepted) {
            feedback(clear, clearLength, source, sourceLength);
          }
          sendNacks(source, sourceLength);
        } else if (!crypto.duplicate) {
          ++authFailed;
        }
        continue;
      }
      if (magic == kMagicAudio && crypto.enabled()) {
        ++authFailed;  // wie der ESP: mit Passwort kein offener Ton
        continue;
      }
      if (core.onPacket(packet, static_cast<size_t>(received), monotonicMs()) == AudioCore::PacketResult::Accepted) {
        feedback(packet, static_cast<size_t>(received), source, sourceLength);
      }
      sendNacks(source, sourceLength);
    }
  });

  uint32_t reportedUnderruns = 0;
  constexpr uint32_t kBlock = 48;  // wie kRenderFrames auf dem ESP
  std::vector<float> block(kBlock * 2);
  std::vector<int16_t> output;
  uint64_t rendered = 0;
  double energy = 0.0;
  uint64_t energyFrames = 0;
  int zeroCrossings = 0;
  float previous = 0.f;
  // Messwerte aus der Laufzeitmitte: Am Ende verfälscht das Leerlaufen des Puffers den Regler.
  StreamStats midStats;
  bool midCaptured = false;
  bool everPlayed = false;

  const auto start = std::chrono::steady_clock::now();
  const uint32_t rate = 48000;
  // Eine echte I2S-Ausgabe läuft im eigenen Quarztakt. Hier gibt die Systemuhr den Takt vor.
  while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds)) {
    const uint32_t currentRate = core.outputRate();
    core.render(block.data(), kBlock, monotonicMs());
    rendered += kBlock;

    const StreamStats stats = core.stats();
    // Zeitpunkt jedes Aussetzers festhalten: Mitten im Ton ist ein Fehler, am Ende des Tons nicht.
    if (stats.underruns != reportedUnderruns) {
      reportedUnderruns = stats.underruns;
      std::fprintf(stderr, "Aussetzer bei %.2f s, Ziel %.0f ms\n", static_cast<double>(rendered) / rate,
                   stats.targetFrames * 1000.0 / stats.sampleRate);
    }
    if (!midCaptured && rendered >= static_cast<uint64_t>(seconds) * rate * 3 / 4) {
      midStats = stats;
      midCaptured = true;
    }
    if (stats.state == StreamState::Playing) {
      // Für --until-stop: ständig nachführen, die letzten Werte vor dem Ende bleiben stehen.
      if (untilStop && energyFrames > 3u * rate) midStats = stats;
      everPlayed = true;
    } else if (untilStop && everPlayed && stats.state == StreamState::Idle) {
      break;
    }
    if (stats.state == StreamState::Playing) {
      for (uint32_t n = 0; n < kBlock; ++n) {
        const float left = block[2 * n];
        energy += left * left;
        ++energyFrames;
        if (previous <= 0.f && left > 0.f) ++zeroCrossings;
        previous = left;
      }
    }
    if (!wavPath.empty()) {
      for (uint32_t i = 0; i < kBlock * 2; ++i) output.push_back(static_cast<int16_t>(block[i] * 32767.f));
    }

    const auto due = start + std::chrono::nanoseconds(rendered * 1000000000ull / (currentRate ? currentRate : rate));
    std::this_thread::sleep_until(due);
  }

  running = false;
  networkThread.join();
  close(socketFd);

  const StreamStats stats = core.stats();
  const double rms = energyFrames > 0 ? std::sqrt(energy / static_cast<double>(energyFrames)) : 0.0;
  const double frequency = energyFrames > 0 ? zeroCrossings * static_cast<double>(stats.sampleRate) / static_cast<double>(energyFrames) : 0.0;
  std::printf(
      "{\"packets\":%u,\"late\":%u,\"malformed\":%u,\"rejected\":%u,\"concealedFrames\":%u,\"underruns\":%u,"
      "\"resyncs\":%u,\"rate\":%u,\"bits\":%d,\"midClockPpm\":%.1f,\"midFillMs\":%.1f,\"midUnderruns\":%u,\"midTargetMs\":%.1f,"
      "\"rms\":%.5f,\"toneHz\":%.1f,\"playedSeconds\":%.2f,\"authFailed\":%u,\"decrypted\":%u,\"framesPerPacket\":%.1f,\"lastBits\":%d,\"dropped\":%u,\"nackedFrames\":%u}\n",
      stats.packets, stats.latePackets, stats.malformedPackets, stats.rejectedPackets, stats.concealedFrames,
      stats.underruns, stats.resyncs, stats.sampleRate, stats.format == 2 ? 32 : (stats.format == 1 ? 24 : 16), midStats.clockPpm,
      midStats.fillFrames * 1000.0 / midStats.sampleRate, midStats.underruns,
      midStats.targetFrames * 1000.0 / midStats.sampleRate, rms, frequency,
      static_cast<double>(energyFrames) / stats.sampleRate, authFailed.load(), decrypted.load(),
      latePackets.load() ? static_cast<double>(lateFrames.load()) / latePackets.load() : 0.0, lastBits.load(), dropped.load(), core.nackedFrames());
  if (!wavPath.empty()) writeWav(wavPath, output, stats.sampleRate);
  return 0;
}
