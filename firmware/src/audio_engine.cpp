#include "audio_engine.h"

#include <driver/gpio.h>
#include <driver/i2s_std.h>
#ifdef SKYAUDIO_LIGHT_SLEEP
#include <esp_pm.h>
#endif
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <lwip/sockets.h>

#include <cstring>

namespace skyaudio {

namespace {

constexpr uint32_t kRenderFrames = 48;      // 1 ms je Block bei 48 kHz
// Bei Hi-Res (88,2/96 kHz) doppelt so große Blöcke, also wieder ~1 ms: Jeder Block kostet feste Verwaltung
// (gemessen ~25 µs je Spur und Block), mit 0,5-ms-Blöcken fiel sie doppelt so oft an.
constexpr uint32_t kRenderFramesHiRes = 96;
inline uint32_t renderFramesFor(uint32_t rate) { return rate > 48000 ? kRenderFramesHiRes : kRenderFrames; }
constexpr uint32_t kDmaFrames = 48;
constexpr uint32_t kDmaDescriptors = 3;     // 3 ms im Ausgang: Jede Millisekunde hier ist feste Latenz
constexpr uint32_t kRingFramesPsram = 1u << 16;     // 1,36 s bei 48 kHz, 512 KB
constexpr uint32_t kRingFramesInternal = 1u << 13;  // 170 ms bei 48 kHz, 64 KB

// Über dem WLAN-Treiber darf nichts liegen, aber Audio muss jede Web-Anfrage schlagen.
constexpr UBaseType_t kNetworkPriority = 19;
constexpr UBaseType_t kAudioPriority = 20;

// Vollaussteuerung; knapp unter 2^31, damit 1.0f beim Umwandeln nicht überläuft.
constexpr float kOutputScale = 2147483000.0f;

// Ruhender Ausgang: So lange ohne Stream, dann I2S und DAC aus. Kurz genug, dass der Akku es merkt; lang genug,
// dass eine Pause zwischen zwei Liedern den DAC nicht ständig schaltet.
constexpr uint32_t kPauseAfterIdleMs = 5000;
// Nach dem Einschalten des DAC-Stroms: PCM5102A-Anlauf plus Laden des Glättungskondensators
constexpr uint32_t kDacPowerUpMs = 20;
// Ruhender Audio-Task schaut so oft nach neuen Paketen (dazwischen darf der Prozessor schlafen)
constexpr uint32_t kPausedPollMs = 20;

}  // namespace

bool AudioEngine::begin(const PinConfig& pins, const DspParams& params) {
  pins_ = pins;
  replyMutex_ = xSemaphoreCreateMutex();

#ifdef SKYAUDIO_LIGHT_SLEEP
  // Solange Ton läuft, volle Taktrate und kein Leichtschlaf (der Schlaf würde den I2S-Takt anhalten)
  esp_pm_lock_handle_t lock = nullptr;
  if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "sky-audio", &lock) == ESP_OK) {
    outputPmLock_ = lock;
    esp_pm_lock_acquire(lock);
  }
#endif
  // DAC-Strom einschalten, bevor I2S Takt liefert (sonst speisen die Leitungen den DAC über seine Schutzdioden)
  for (int pin : {pins_.dacPower, pins_.dacPower2}) {
    if (pin < 0) continue;
    const auto gpio = static_cast<gpio_num_t>(pin);
    gpio_reset_pin(gpio);
    gpio_set_level(gpio, pins_.dacPowerActiveLow ? 1 : 0);  // zuerst "aus", dann erst als Ausgang
    gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
    gpio_set_drive_capability(gpio, GPIO_DRIVE_CAP_3);    // stärkste Stufe (~40 mA), wenn der Pin selbst speist
    gpio_sleep_sel_dis(gpio);                             // Pegel auch im Leichtschlaf halten
  }
  setDacPower(true);
  if (pins_.dacPower >= 0 || pins_.dacPower2 >= 0) delay(kDacPowerUpMs);

  // Ein Ring je Spur, bevorzugt im PSRAM: groß, und der Zugriff erfolgt ohnehin blockweise durch den Cache.
  // Mit PSRAM bis zu AudioCore::kMaxLanes Sender gleichzeitig (je 512 KB), ohne nur einer (64 KB intern).
  StereoFrame* rings[AudioCore::kMaxLanes] = {};
  int lanes = 0;
  uint32_t capacity = kRingFramesPsram;
  while (lanes < AudioCore::kMaxLanes) {
    void* ring = heap_caps_malloc(capacity * sizeof(StereoFrame), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ring == nullptr) break;
    rings[lanes++] = static_cast<StereoFrame*>(ring);
  }
  usingPsram_ = lanes > 0;
  if (lanes == 0) {
    capacity = kRingFramesInternal;
    rings[0] = static_cast<StereoFrame*>(heap_caps_malloc(capacity * sizeof(StereoFrame), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (rings[0] == nullptr) {
      log_e("Kein Speicher für den Audio-Puffer");
      return false;
    }
    lanes = 1;
  }
  core_.init(rings, capacity, lanes);
  log_i("%d Empfangsspuren (gleichzeitige Sender)", lanes);

  // Mehrere Räume (nur mit PSRAM): Puffer des Folgers 0,68 s, Verzögerung des Leiters bis 0,5 s, 128 Pakete (0,32 s)
  roomMutex_ = xSemaphoreCreateMutex();
  if (usingPsram_) {
    constexpr uint32_t kSyncFrames = 1u << 15, kDelayFrames = 24000, kPacketSlots = 128;
    auto* syncRing = static_cast<StereoFrame*>(heap_caps_malloc(kSyncFrames * sizeof(StereoFrame), MALLOC_CAP_SPIRAM));
    auto* delayLine = static_cast<float*>(heap_caps_malloc(kDelayFrames * 2 * sizeof(float), MALLOC_CAP_SPIRAM));
    auto* packetRing = static_cast<uint8_t*>(heap_caps_malloc(kPacketSlots * RoomTap::kRoomPacketBytes, MALLOC_CAP_SPIRAM));
    if (syncRing != nullptr && delayLine != nullptr && packetRing != nullptr) {
      core_.initRooms(syncRing, kSyncFrames, delayLine, kDelayFrames, packetRing, kPacketSlots);
    } else {
      log_w("Kein Speicher für mehrere Räume");
    }
  }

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
  // Mehrere Räume: weiterreichen, einladen, Uhrabgleich. Etwas unter dem Netzwerk-Task, über dem Webserver.
  // Räume auf Kern 1: Kern 0 trägt schon WLAN, lwIP, Webserver und das Entschlüsseln der Sender (gemessen ~85 %);
  // mit dem Raum-Task dazu fiel dort der Leerlauf auf 0 (Task-Watchdog). Auf Kern 1 läuft er unter dem Ton-Task
  // (niedrigere Priorität), nutzt also nur dessen freie Zeit (~60 %) und kann die Wiedergabe nicht ausbremsen.
  // Priorität wie der Netzwerk-Task: sendto wartet auf die lwIP-Sperre, deren Halter (lwIP-Task, Prio 18, Kern 0)
  // erbt dann diese Priorität und wird nicht mehr vom Netzwerk-Task verdrängt (vorher Staus bis 400 ms).
  if (core_.roomsAvailable()) xTaskCreatePinnedToCore(roomTaskEntry, "sky-room", 6144, this, kNetworkPriority, nullptr, 1);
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

void AudioEngine::startTestTone() {
  core_.startTestTone();
  acceptedPackets_.fetch_add(1, std::memory_order_relaxed);
}

AudioEngine::PinActivity AudioEngine::probePin(int pin) const {
  PinActivity result;
  result.pin = pin;
  if (pin < 0) return result;
  const auto gpio = static_cast<gpio_num_t>(pin);
  // Nur den Eingangspuffer dazuschalten; I2S treibt den Pin unverändert weiter.
  gpio_input_enable(gpio);
  constexpr uint32_t kSamples = 20000;
  uint32_t high = 0;
  int last = gpio_get_level(gpio);
  for (uint32_t i = 0; i < kSamples; i++) {
    const int level = gpio_get_level(gpio);
    high += level;
    result.transitions += level != last;
    last = level;
  }
  result.highShare = static_cast<float>(high) / kSamples;
  return result;
}

AudioEngine::PowerReading AudioEngine::probePower(int pin) const {
  PowerReading result;
  result.pin = pin;
  if (pin < 0) return result;
  const auto gpio = static_cast<gpio_num_t>(pin);
  const bool configured = pin == pins_.dacPower || pin == pins_.dacPower2;
  if (!configured) {
    // Nicht treiben, nur horchen: Bleibt der Pin gegen den Pull-down HIGH, kommt Spannung von außen.
    gpio_reset_pin(gpio);
    gpio_set_direction(gpio, GPIO_MODE_INPUT);
    gpio_pullup_dis(gpio);
    gpio_pulldown_en(gpio);
    delay(50);
    result.externallyPowered = gpio_get_level(gpio) != 0;
    return result;
  }
  if (outputPaused_.load(std::memory_order_relaxed)) return result;  // aus: nichts zu messen
  // Der erste Messaufruf richtet den ADC ein und nimmt dem Pin dabei kurz den Treiber weg. Danach wieder treiben;
  // der ADC liest die Spannung am selben Pin trotzdem weiter.
  analogReadMilliVolts(pin);
  gpio_set_level(gpio, pins_.dacPowerActiveLow ? 0 : 1);
  gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
  gpio_set_drive_capability(gpio, GPIO_DRIVE_CAP_3);
  delay(300);  // DAC läuft wieder an
  uint64_t sum = 0;
  constexpr uint32_t kReadings = 2000;
  result.minMv = UINT32_MAX;
  for (uint32_t i = 0; i < kReadings; i++) {
    const uint32_t mv = analogReadMilliVolts(pin);
    result.minMv = min(result.minMv, mv);
    result.maxMv = max(result.maxMv, mv);
    sum += mv;
  }
  result.avgMv = sum / kReadings;
  return result;
}

bool AudioEngine::outputPausable() const {
#ifdef SKYAUDIO_LIGHT_SLEEP
  return true;  // ohne laufendes I2S kann der Prozessor in den Leichtschlaf
#else
  return pins_.dacPower >= 0 || pins_.dacPower2 >= 0;  // sonst bringt das Ruhen nur mit schaltbarem DAC etwas
#endif
}

void AudioEngine::setDacPower(bool on) {
  for (int pin : {pins_.dacPower, pins_.dacPower2}) {
    if (pin >= 0) gpio_set_level(static_cast<gpio_num_t>(pin), pins_.dacPowerActiveLow ? !on : on);
  }
}

void AudioEngine::pauseOutput() {
  auto channel = static_cast<i2s_chan_handle_t>(txChannel_);
  i2s_channel_disable(channel);
  i2s_del_channel(channel);
  txChannel_ = nullptr;
  if (pins_.mute >= 0) digitalWrite(pins_.mute, LOW);
  // I2S-Leitungen fest auf LOW: Ein Takt (oder HIGH) an einem stromlosen DAC speist ihn über seine Schutzdioden
  // halb mit, und schwebende Leitungen hielten einen versorgten DAC wach.
  for (int pin : {pins_.bck, pins_.lrck, pins_.dout, pins_.mclk}) {
    if (pin < 0) continue;
    const auto gpio = static_cast<gpio_num_t>(pin);
    gpio_reset_pin(gpio);
    gpio_pullup_dis(gpio);
    gpio_set_level(gpio, 0);
    gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
    gpio_sleep_sel_dis(gpio);
  }
  setDacPower(false);
#ifdef SKYAUDIO_LIGHT_SLEEP
  if (outputPmLock_ != nullptr) esp_pm_lock_release(static_cast<esp_pm_lock_handle_t>(outputPmLock_));
#endif
  outputPaused_.store(true, std::memory_order_relaxed);
  log_i("Ausgang ruht (I2S und DAC aus)");
}

bool AudioEngine::resumeOutput(uint32_t sampleRate) {
#ifdef SKYAUDIO_LIGHT_SLEEP
  if (outputPmLock_ != nullptr) esp_pm_lock_acquire(static_cast<esp_pm_lock_handle_t>(outputPmLock_));
#endif
  setDacPower(true);
  if (pins_.dacPower >= 0 || pins_.dacPower2 >= 0) vTaskDelay(pdMS_TO_TICKS(kDacPowerUpMs));
  if (!startI2s(sampleRate)) {
    setDacPower(false);
#ifdef SKYAUDIO_LIGHT_SLEEP
    if (outputPmLock_ != nullptr) esp_pm_lock_release(static_cast<esp_pm_lock_handle_t>(outputPmLock_));
#endif
    return false;
  }
  outputPaused_.store(false, std::memory_order_relaxed);
  log_i("Ausgang läuft wieder");
  return true;
}

void AudioEngine::changeSampleRate(uint32_t sampleRate) {
  auto channel = static_cast<i2s_chan_handle_t>(txChannel_);
  i2s_channel_disable(channel);
  i2s_std_clk_config_t clock = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate);
  i2s_channel_reconfig_std_clock(channel, &clock);
  i2s_channel_enable(channel);
}

#ifdef SKYAUDIO_TASK_STATS
// Messfassung: Zeit je Schritt im Netzwerk-Task (µs, aufsummiert), ausgegeben in roomStatusJson
std::atomic<uint32_t> gNetPackets{0}, gNetOpenUs{0}, gNetCoreUs{0}, gNetAfterUs{0};
#define SKY_T(name) const int64_t name = esp_timer_get_time()
#else
#define SKY_T(name)
#endif

void AudioEngine::networkTaskEntry(void* self) { static_cast<AudioEngine*>(self)->networkTask(); }
void AudioEngine::audioTaskEntry(void* self) { static_cast<AudioEngine*>(self)->audioTask(); }

void AudioEngine::networkTask() {
  const int socketFd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  sockaddr_in bindAddress = {};
  bindAddress.sin_family = AF_INET;
  bindAddress.sin_port = htons(kUdpPort);
  bindAddress.sin_addr.s_addr = htonl(INADDR_ANY);
  if (socketFd >= 0) socketFd_.store(socketFd);
  if (socketFd < 0 || bind(socketFd, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) < 0) {
    log_e("UDP-Port %u konnte nicht geöffnet werden", kUdpPort);
    vTaskDelete(nullptr);
    return;
  }

  // statisch: 1,5 KB wären auf dem Task-Stack unnötig knapp.
  static uint8_t packet[kMaxPacketBytes + 1];
  static uint8_t clearPacket[kMaxPacketBytes + 1];  // entschlüsselte Fassung eines SKYE-Pakets
  // Schutz für Kern 0: Beim Stream-Start (Puffer füllen, Nachforderungen) und bei Hi-Res kommen zeitweise mehr
  // Pakete, als Funk, lwIP und dieser Task zusammen schaffen. Dann wartet der Task nie, und der Leerlauf-Task
  // kommt nicht dran: Task-Watchdog, Neustart (zweimal bei 96 kHz passiert). Darum spätestens alle 20 ms einen
  // Tick Pause, egal wie viel ansteht. Kostet höchstens 5 % Empfangszeit; was dabei verloren geht, holt die
  // Nachforderung. (Zählen "Pakete ohne Warten" reichte nicht: Unter Last dauert schon recvfrom über 200 µs.)
  int64_t lastPauseUs = esp_timer_get_time();
  for (;;) {
    sockaddr_in source = {};
    socklen_t sourceLength = sizeof(source);
    const int received = recvfrom(socketFd, packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&source), &sourceLength);
    const int64_t nowUs = esp_timer_get_time();
    if (nowUs - lastPauseUs >= 20000) {
      vTaskDelay(1);
      lastPauseUs = esp_timer_get_time();
    }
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
    if (magic == kMagicEncrypted || magic == kMagicEncryptedChaCha) {
      size_t clearLength = 0;
      SKY_T(t0);
      const AudioCrypto::Result opened = crypto_.open(packet, static_cast<size_t>(received), clearPacket, clearLength);
      SKY_T(t1);
      if (opened == AudioCrypto::Result::Ok) {
        // Weckt einen ruhenden Ausgang. Bewusst vor onPacket und unabhängig vom Ergebnis: Einen neuen Stream
        // nimmt der Kern erst an, wenn gerendert wird; wartete der Ausgang auf "angenommen", warteten beide
        // ewig aufeinander (so passiert: kein Ton mehr, 0 Pakete).
        acceptedPackets_.fetch_add(1, std::memory_order_relaxed);
        if (core_.onPacket(clearPacket, clearLength, millis()) == AudioCore::PacketResult::Accepted) {
          handleAccepted(socketFd, clearPacket, source);
        }
        SKY_T(t2);
        sendNacks(socketFd);
        sendPauseRequests(socketFd);
#ifdef SKYAUDIO_TASK_STATS
        const int64_t t3 = esp_timer_get_time();
        gNetPackets.fetch_add(1);
        gNetOpenUs.fetch_add(static_cast<uint32_t>(t1 - t0));
        gNetCoreUs.fetch_add(static_cast<uint32_t>(t2 - t1));
        gNetAfterUs.fetch_add(static_cast<uint32_t>(t3 - t2));
#endif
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
    if (magic == kMagicAudio) acceptedPackets_.fetch_add(1, std::memory_order_relaxed);  // weckt (siehe oben)
    if (core_.onPacket(packet, static_cast<size_t>(received), millis()) == AudioCore::PacketResult::Accepted) {
      handleAccepted(socketFd, packet, source);
    }
    sendNacks(socketFd);
    sendPauseRequests(socketFd);
  }
}

AudioEngine::Peer* AudioEngine::findPeer(uint32_t senderId) {
  for (Peer& peer : peers_) {
    if (peer.senderId == senderId) return &peer;
  }
  return nullptr;
}

// Angenommenes Audiopaket: Absender merken und ihm (einmal je Sekunde oder bei Änderung) sagen, wie groß seine
// Pakete und wie fein die Bittiefe sein sollen.
void AudioEngine::handleAccepted(int socketFd, const uint8_t* packet, const sockaddr_in& source) {
  PacketHeader header;
  std::memcpy(&header, packet, sizeof(header));
  const uint32_t now = millis();
  Peer* peer = findPeer(header.senderId);
  if (peer == nullptr) {
    // Neuer Sender: den am längsten stillen Platz nehmen.
    peer = &peers_[0];
    for (Peer& candidate : peers_) {
      if (candidate.senderId == 0 || static_cast<int32_t>(candidate.lastSeenMs - peer->lastSeenMs) < 0) peer = &candidate;
      if (candidate.senderId == 0) break;
    }
    *peer = Peer{};
    peer->senderId = header.senderId;
  }
  peer->address = source;  // Adresse kann wechseln (Handy springt zwischen Hotspot und Heimnetz)
  peer->lastSeenMs = now;

  const uint8_t multiplier = core_.packMultiplier(header.senderId);
  const uint8_t bits = core_.maxBits(header.senderId);
  RatePolicy::Inputs inputs;
  inputs.linkLevel = core_.linkLevel(header.senderId);
  inputs.priority = core_.linkPriority();
  inputs.activeLanes = core_.activeLaneCount();
  inputs.roomLeader = core_.roomMode() == AudioCore::RoomMode::Leader && roomHasMembers_.load(std::memory_order_relaxed);
  inputs.audioLoad = dspLoad_.load(std::memory_order_relaxed);
  const uint32_t maxRate = peer->ratePolicy.update(inputs, now);
  if (multiplier == peer->lastMultiplier && bits == peer->lastBits && maxRate == peer->lastMaxRate &&
      now - peer->lastFeedbackMs < 1000) {
    return;
  }
  peer->lastFeedbackMs = now;
  peer->lastMultiplier = multiplier;
  peer->lastBits = bits;
  peer->lastMaxRate = maxRate;
  FeedbackPacket feedback = {kMagicFeedback, kProtocolVersion, multiplier, inputs.linkLevel, bits, header.senderId, maxRate};
  sendto(socketFd, &feedback, sizeof(feedback), MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&source), sizeof(source));
}

// Fehlende Pakete nachfordern: je Spur bei ihrem eigenen Sender.
void AudioEngine::sendNacks(int socketFd) {
  for (int lane = 0; lane < core_.laneCount(); ++lane) {
    NackRange ranges[kMaxNackRanges];
    uint32_t senderId = 0;
    const size_t count = core_.collectNacks(lane, ranges, kMaxNackRanges, millis(), senderId);
    if (count == 0 || senderId == 0) continue;
    const Peer* peer = findPeer(senderId);
    if (peer == nullptr) continue;
    uint8_t message[sizeof(NackHeader) + sizeof(ranges)];
    const NackHeader header = {kMagicNack, kProtocolVersion, static_cast<uint8_t>(count), 0, senderId};
    std::memcpy(message, &header, sizeof(header));
    std::memcpy(message + sizeof(header), ranges, count * sizeof(NackRange));
    sendto(socketFd, message, sizeof(header) + count * sizeof(NackRange), MSG_DONTWAIT,
           reinterpret_cast<const sockaddr*>(&peer->address), sizeof(peer->address));
  }
}

// Ein anderes Gerät hat Vorrang und die Einstellung heißt "pausieren": den unterdrückten Sender bitten, seine
// Wiedergabe anzuhalten. Dreimal geschickt, weil UDP verloren gehen kann; der Sender pausiert nur einmal.
void AudioEngine::sendPauseRequests(int socketFd) {
  uint32_t senders[AudioCore::kMaxLanes];
  const int count = core_.takePauseRequests(senders, AudioCore::kMaxLanes);
  for (int i = 0; i < count; ++i) {
    const Peer* peer = findPeer(senders[i]);
    if (peer == nullptr) continue;
    const ControlPacket control = {kMagicControl, kProtocolVersion, kControlPause, 0, senders[i]};
    for (int repeat = 0; repeat < 3; ++repeat) {
      sendto(socketFd, &control, sizeof(control), MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&peer->address),
             sizeof(peer->address));
    }
    log_i("Sender %08x um Pause gebeten", senders[i]);
  }
}

void AudioEngine::audioTask() {
  static float floatBlock[kRenderFramesHiRes * 2];
  static int32_t outputBlock[kRenderFramesHiRes * 2];
  uint32_t runningRate = core_.outputRate();
  StreamState lastState = StreamState::Idle;
  auto channel = static_cast<i2s_chan_handle_t>(txChannel_);
  const bool pausable = outputPausable();
  uint32_t idleSinceMs = 0;       // seit wann kein Stream läuft (0 = läuft)
  uint32_t blocksSinceCheck = 0;  // Zustand nur alle ~50 Blöcke prüfen, stats() ist nicht umsonst

  float smoothedLoad = 0.f;
  for (;;) {
    if (outputPaused_.load(std::memory_order_relaxed)) {
      // Ruhend: Erst ein neu angenommenes Paket (oder eine Raumgruppe als Folger) startet den Ausgang wieder.
      // Der Zustand wechselt erst beim Rendern von Idle weg, darum zählt hier das Paket selbst.
      const uint32_t seen = acceptedPackets_.load(std::memory_order_relaxed);
      while (acceptedPackets_.load(std::memory_order_relaxed) == seen &&
             core_.roomMode() != AudioCore::RoomMode::Follower) {
        vTaskDelay(pdMS_TO_TICKS(kPausedPollMs));
      }
      runningRate = core_.outputRate();
      if (!resumeOutput(runningRate)) {
        vTaskDelay(pdMS_TO_TICKS(1000));  // I2S klemmt: später noch einmal
        continue;
      }
      channel = static_cast<i2s_chan_handle_t>(txChannel_);
      idleSinceMs = 0;
      blocksSinceCheck = 0;
      lastState = StreamState::Idle;
    }

    // Gemessen wird nur die eigene Rechenzeit, nicht das Warten auf den DMA-Puffer weiter unten.
    const int64_t workStart = esp_timer_get_time();
    // Wann dieser Block zu hören ist: jetzt plus die Blöcke, die schon im DMA-Puffer warten. Auf allen ESPs gleich,
    // darum genügt der Näherungswert für mehrere Räume.
    const uint32_t blockFrames = renderFramesFor(runningRate);
    core_.render(floatBlock, blockFrames, millis(),
                 esp_timer_get_time() + static_cast<int64_t>(kDmaDescriptors * kDmaFrames) * 1000000 / runningRate);

    // Sender mit anderer Abtastrate: Takt umstellen. Das Signal ist in dem Moment ohnehin ausgeblendet.
    const uint32_t wantedRate = core_.outputRate();
    if (wantedRate != runningRate) {
      changeSampleRate(wantedRate);
      runningRate = wantedRate;
    }

    for (uint32_t i = 0; i < blockFrames * 2; ++i) {
      outputBlock[i] = static_cast<int32_t>(floatBlock[i] * kOutputScale);
    }

    const float budgetUs = blockFrames * 1e6f / static_cast<float>(runningRate);
    const float load = static_cast<float>(esp_timer_get_time() - workStart) / budgetUs * 100.f;
    smoothedLoad += 0.01f * (load - smoothedLoad);  // ~0,1 s Glättung bei 1-ms-Blöcken
    dspLoad_.store(smoothedLoad, std::memory_order_relaxed);
    if (load > dspLoadPeak_.load(std::memory_order_relaxed)) dspLoadPeak_.store(load, std::memory_order_relaxed);

    // Blockiert, bis im DMA-Puffer Platz ist. Dieser Aufruf gibt den Takt der ganzen Schleife vor.
    size_t written = 0;
    i2s_channel_write(channel, outputBlock, blockFrames * 2 * sizeof(int32_t), &written, portMAX_DELAY);

    // Ohne Stream nach kPauseAfterIdleMs ruhen lassen (Folger einer Raumgruppe nie: Sein Gleichlauf braucht
    // durchgehendes Rendern).
    if (pausable && ++blocksSinceCheck >= 50) {
      blocksSinceCheck = 0;
      const uint32_t now = millis();
      const bool idle = core_.stats().state == StreamState::Idle && core_.roomMode() != AudioCore::RoomMode::Follower;
      if (!idle) {
        idleSinceMs = 0;
      } else if (idleSinceMs == 0) {
        idleSinceMs = now;
      } else if (now - idleSinceMs >= kPauseAfterIdleMs) {
        pauseOutput();
        continue;
      }
    }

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
