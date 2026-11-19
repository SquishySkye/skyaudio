#include "audio_engine.h"

#include <driver/i2s_std.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <lwip/sockets.h>

#include <cstring>

namespace skyaudio {

namespace {

constexpr uint32_t kRenderFrames = 48;      // 1 ms je Block
constexpr uint32_t kDmaFrames = 48;
constexpr uint32_t kDmaDescriptors = 3;     // 3 ms im Ausgang: Jede Millisekunde hier ist feste Latenz
constexpr uint32_t kRingFramesPsram = 1u << 16;     // 1,36 s bei 48 kHz, 512 KB
constexpr uint32_t kRingFramesInternal = 1u << 13;  // 170 ms bei 48 kHz, 64 KB

// Über dem WLAN-Treiber darf nichts liegen, aber Audio muss jede Web-Anfrage schlagen.
constexpr UBaseType_t kNetworkPriority = 19;
constexpr UBaseType_t kAudioPriority = 20;

// Vollaussteuerung; knapp unter 2^31, damit 1.0f beim Umwandeln nicht überläuft.
constexpr float kOutputScale = 2147483000.0f;

}  // namespace

bool AudioEngine::begin(const PinConfig& pins, const DspParams& params) {
  pins_ = pins;
  replyMutex_ = xSemaphoreCreateMutex();

  // Ring bevorzugt im PSRAM: Er ist groß, und der Zugriff erfolgt ohnehin blockweise durch den Cache.
  uint32_t capacity = kRingFramesPsram;
  void* ring = heap_caps_malloc(capacity * sizeof(StereoFrame), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  usingPsram_ = ring != nullptr;
  if (ring == nullptr) {
    capacity = kRingFramesInternal;
    ring = heap_caps_malloc(capacity * sizeof(StereoFrame), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  if (ring == nullptr) {
    log_e("Kein Speicher für den Audio-Puffer");
    return false;
  }
  core_.init(static_cast<StereoFrame*>(ring), capacity);

  DspParams clamped = params;
  clamped.latencyMs = min(clamped.latencyMs, core_.maxLatencyMs());
  core_.setParams(clamped);

  if (!startI2s(core_.outputRate())) return false;

  if (pins_.mute >= 0) {
    pinMode(pins_.mute, OUTPUT);
    digitalWrite(pins_.mute, LOW);
  }

  // Audio bekommt Kern 1 für sich allein. Der Netzwerk-Task folgt in startNetwork().
  xTaskCreatePinnedToCore(audioTaskEntry, "sky-audio", 8192, this, kAudioPriority, nullptr, 1);
  started_ = true;
  return true;
}

void AudioEngine::startNetwork() {
  if (!started_) return;  // ohne Puffer und Kern gäbe es nichts, wohin die Pakete gehen könnten
  // WLAN läuft auf Kern 0, also empfangen wir dort auch.
  xTaskCreatePinnedToCore(networkTaskEntry, "sky-net", 4096, this, kNetworkPriority, nullptr, 0);
}

void AudioEngine::setDiscoveryReply(const String& json) {
  xSemaphoreTake(replyMutex_, portMAX_DELAY);
  discoveryReply_ = json;
  xSemaphoreGive(replyMutex_);
}

bool AudioEngine::startI2s(uint32_t sampleRate) {
  i2s_chan_config_t channelConfig = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
  channelConfig.dma_desc_num = kDmaDescriptors;
  channelConfig.dma_frame_num = kDmaFrames;
  channelConfig.auto_clear = true;  // Bei einem Hänger Stille ausgeben statt den letzten Puffer zu wiederholen

  i2s_chan_handle_t channel = nullptr;
  if (i2s_new_channel(&channelConfig, &channel, nullptr) != ESP_OK) {
    log_e("I2S-Kanal konnte nicht angelegt werden");
    return false;
  }

  // 32 Bit je Kanal: Der PCM5102A verträgt das direkt und der EQ verliert keine Auflösung.
  i2s_std_config_t config = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = pins_.mclk >= 0 ? static_cast<gpio_num_t>(pins_.mclk) : I2S_GPIO_UNUSED,
              .bclk = static_cast<gpio_num_t>(pins_.bck),
              .ws = static_cast<gpio_num_t>(pins_.lrck),
              .dout = static_cast<gpio_num_t>(pins_.dout),
              .din = I2S_GPIO_UNUSED,
              .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
          },
  };
  if (i2s_channel_init_std_mode(channel, &config) != ESP_OK || i2s_channel_enable(channel) != ESP_OK) {
    log_e("I2S konnte nicht gestartet werden (Pins prüfen)");
    i2s_del_channel(channel);
    return false;
  }
  txChannel_ = channel;
  return true;
}

void AudioEngine::changeSampleRate(uint32_t sampleRate) {
  auto channel = static_cast<i2s_chan_handle_t>(txChannel_);
  i2s_channel_disable(channel);
  i2s_std_clk_config_t clock = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate);
  i2s_channel_reconfig_std_clock(channel, &clock);
  i2s_channel_enable(channel);
}

void AudioEngine::networkTaskEntry(void* self) { static_cast<AudioEngine*>(self)->networkTask(); }
void AudioEngine::audioTaskEntry(void* self) { static_cast<AudioEngine*>(self)->audioTask(); }

void AudioEngine::networkTask() {
  const int socketFd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  sockaddr_in bindAddress = {};
  bindAddress.sin_family = AF_INET;
  bindAddress.sin_port = htons(kUdpPort);
  bindAddress.sin_addr.s_addr = htonl(INADDR_ANY);
  if (socketFd < 0 || bind(socketFd, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) < 0) {
    log_e("UDP-Port %u konnte nicht geöffnet werden", kUdpPort);
    vTaskDelete(nullptr);
    return;
  }

  // statisch: 1,5 KB wären auf dem Task-Stack unnötig knapp.
  static uint8_t packet[kMaxPacketBytes + 1];
  static uint8_t clearPacket[kMaxPacketBytes + 1];  // entschlüsselte Fassung eines SKYE-Pakets
  for (;;) {
    sockaddr_in source = {};
    socklen_t sourceLength = sizeof(source);
    const int received = recvfrom(socketFd, packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&source), &sourceLength);
    if (received < 4) continue;

    uint32_t magic;
    std::memcpy(&magic, packet, sizeof(magic));
    if (magic == kMagicQuery) {
      // Antwort direkt an den Fragenden. Die Firewall des Senders lässt das als Rückweg durch.
      char reply[384];
      std::memcpy(reply, &kMagicReply, sizeof(kMagicReply));
      xSemaphoreTake(replyMutex_, portMAX_DELAY);
      const size_t length = min(discoveryReply_.length(), sizeof(reply) - sizeof(kMagicReply));
      std::memcpy(reply + sizeof(kMagicReply), discoveryReply_.c_str(), length);
      xSemaphoreGive(replyMutex_);
      sendto(socketFd, reply, sizeof(kMagicReply) + length, 0, reinterpret_cast<sockaddr*>(&source), sourceLength);
      continue;
    }
    if (magic == kMagicEncrypted) {
      size_t clearLength = 0;
      const AudioCrypto::Result opened = crypto_.open(packet, static_cast<size_t>(received), clearPacket, clearLength);
      if (opened == AudioCrypto::Result::Ok) {
        if (core_.onPacket(clearPacket, clearLength, millis()) == AudioCore::PacketResult::Accepted) {
          sendFeedback(socketFd, clearPacket, source, sourceLength);
        }
        sendNacks(socketFd, source, sourceLength);
      } else if (opened == AudioCrypto::Result::Rejected) {
        authFailures_.fetch_add(1, std::memory_order_relaxed);  // falsches Passwort, gefälscht oder zu alt
      }  // Duplicate: doppelte Nachlieferung, still verwerfen
      continue;
    }
    if (magic == kMagicAudio && crypto_.required()) {
      // Schlüssel gesetzt: Offenen Ton nimmt das Gerät nicht mehr an, sonst wäre der Schutz umgehbar.
      authFailures_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (core_.onPacket(packet, static_cast<size_t>(received), millis()) == AudioCore::PacketResult::Accepted) {
      sendFeedback(socketFd, packet, source, sourceLength);
    }
    sendNacks(socketFd, source, sourceLength);
  }
}

// Fehlende Pakete beim Sender nachfordern. Ziel ist die Adresse des letzten Pakets, also der aktive Sender.
void AudioEngine::sendNacks(int socketFd, const sockaddr_in& source, socklen_t sourceLength) {
  NackRange ranges[kMaxNackRanges];
  uint32_t senderId = 0;
  const size_t count = core_.collectNacks(ranges, kMaxNackRanges, millis(), senderId);
  if (count == 0 || senderId == 0) return;
  uint8_t message[sizeof(NackHeader) + sizeof(ranges)];
  const NackHeader header = {kMagicNack, kProtocolVersion, static_cast<uint8_t>(count), 0, senderId};
  std::memcpy(message, &header, sizeof(header));
  std::memcpy(message + sizeof(header), ranges, count * sizeof(NackRange));
  sendto(socketFd, message, sizeof(header) + count * sizeof(NackRange), MSG_DONTWAIT,
         reinterpret_cast<const sockaddr*>(&source), sourceLength);
}

// Einmal je Sekunde (und sofort bei einer Änderung) dem aktiven Sender sagen, wie groß seine Pakete sein sollen.
void AudioEngine::sendFeedback(int socketFd, const uint8_t* packet, const sockaddr_in& source, socklen_t sourceLength) {
  static uint32_t lastSentMs = 0;
  static uint8_t lastMultiplier = 0;
  static uint8_t lastBits = 0;
  const uint8_t multiplier = core_.packMultiplier();
  const uint8_t bits = core_.maxBits();
  const uint32_t now = millis();
  if (multiplier == lastMultiplier && bits == lastBits && now - lastSentMs < 1000) return;
  lastSentMs = now;
  lastMultiplier = multiplier;
  lastBits = bits;

  PacketHeader header;
  std::memcpy(&header, packet, sizeof(header));
  FeedbackPacket feedback = {kMagicFeedback, kProtocolVersion, multiplier, core_.stats().linkLevel, bits, header.senderId};
  sendto(socketFd, &feedback, sizeof(feedback), MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&source), sourceLength);
}

void AudioEngine::audioTask() {
  static float floatBlock[kRenderFrames * 2];
  static int32_t outputBlock[kRenderFrames * 2];
  uint32_t runningRate = core_.outputRate();
  StreamState lastState = StreamState::Idle;
  const auto channel = static_cast<i2s_chan_handle_t>(txChannel_);

  float smoothedLoad = 0.f;
  for (;;) {
    // Gemessen wird nur die eigene Rechenzeit, nicht das Warten auf den DMA-Puffer weiter unten.
    const int64_t workStart = esp_timer_get_time();
    core_.render(floatBlock, kRenderFrames, millis());

    // Sender mit anderer Abtastrate: Takt umstellen. Das Signal ist in dem Moment ohnehin ausgeblendet.
    const uint32_t wantedRate = core_.outputRate();
    if (wantedRate != runningRate) {
      changeSampleRate(wantedRate);
      runningRate = wantedRate;
    }

    for (uint32_t i = 0; i < kRenderFrames * 2; ++i) {
      outputBlock[i] = static_cast<int32_t>(floatBlock[i] * kOutputScale);
    }

    const float budgetUs = kRenderFrames * 1e6f / static_cast<float>(runningRate);
    const float load = static_cast<float>(esp_timer_get_time() - workStart) / budgetUs * 100.f;
    smoothedLoad += 0.01f * (load - smoothedLoad);  // ~0,1 s Glättung bei 1-ms-Blöcken
    dspLoad_.store(smoothedLoad, std::memory_order_relaxed);
    if (load > dspLoadPeak_.load(std::memory_order_relaxed)) dspLoadPeak_.store(load, std::memory_order_relaxed);

    // Blockiert, bis im DMA-Puffer Platz ist. Dieser Aufruf gibt den Takt der ganzen Schleife vor.
    size_t written = 0;
    i2s_channel_write(channel, outputBlock, sizeof(outputBlock), &written, portMAX_DELAY);

    // Optionaler Mute-Pin: Der DAC ist während der Ruhe stumm, damit nichts rauscht oder knackt.
    if (pins_.mute >= 0) {
      const StreamState state = core_.stats().state;
      if ((state == StreamState::Idle) != (lastState == StreamState::Idle)) {
        digitalWrite(pins_.mute, state == StreamState::Idle ? LOW : HIGH);
      }
      lastState = state;
    }
  }
}

}  // namespace skyaudio
