// Mehrere Räume synchron: Netzwerkteil (siehe core/room_sync.h für das Verfahren).
//
// Leiter: Raum-Task holt die fertigen Pakete aus dem RoomTap, verschlüsselt sie (wenn ein Audio-Passwort gesetzt
// ist) und schickt sie an jedes Mitglied. Jede Sekunde lädt er alle Mitglieder ein (SKYG, zugleich Herzschlag)
// und beantwortet deren Uhrabgleich (SKYT) sofort im Netzwerk-Task.
// Folger: folgt dem, der ihn einlädt; fragt viermal je Sekunde die Uhrzeit ab; ohne Einladung seit 5 s wieder solo.
#include "audio_engine.h"
#include "core/aes_gcm.h"
#include "core/chachapoly.h"
#include "core/resampler.h"

#include <WiFi.h>
#include <esp_timer.h>
#include <lwip/sockets.h>

#include <cstring>

namespace skyaudio {

namespace {
constexpr uint32_t kInviteIntervalMs = 1000;
constexpr uint32_t kTimeIntervalMs = 250;
constexpr uint32_t kFollowTimeoutMs = 5000;
constexpr uint16_t kRoomPort = 7356;  // eigener Port für die Räume (Sender: 7355)
constexpr uint16_t kQueryPort = 7355; // Suche nach Empfängern läuft über den Port der Sender
// Ein Raumpaket, das weniger als so lange vor seiner Spielzeit verschickt würde, käme beim Folger zu spät an
// (WLAN-Laufzeit + Puffer): lieber verwerfen, der Folger überbrückt die Lücke. So bleibt nach einem Stau kein
// Rückstand bestehen.
constexpr int64_t kRoomMinLeadUs = 25000;

bool sameHost(const sockaddr_in& a, const sockaddr_in& b) { return a.sin_addr.s_addr == b.sin_addr.s_addr; }

// Kurz gehaltene Sperre für den Raumzustand
struct RoomGuard {
  explicit RoomGuard(SemaphoreHandle_t mutex) : mutex_(mutex) { xSemaphoreTake(mutex_, portMAX_DELAY); }
  ~RoomGuard() { xSemaphoreGive(mutex_); }
  SemaphoreHandle_t mutex_;
};
}  // namespace

void AudioEngine::setRoomGroup(const std::vector<String>& members, uint32_t groupId, uint32_t delayMs, const String& ownName) {
  if (!core_.roomsAvailable() || roomMutex_ == nullptr) return;
  RoomGuard guard(roomMutex_);
  ownName_ = ownName;
  // Liste übernehmen, bekannte Messwerte der gebliebenen Mitglieder behalten
  std::vector<RoomMember> next;
  for (const String& text : members) {
    IPAddress ip;
    if (!ip.fromString(text)) continue;
    RoomMember member = {};
    member.address.sin_family = AF_INET;
    member.address.sin_port = htons(kRoomPort);
    member.address.sin_addr.s_addr = static_cast<uint32_t>(ip);
    for (const RoomMember& old : roomMembers_) {
      if (sameHost(old.address, member.address)) member = old;
    }
    next.push_back(member);
  }
  roomMembers_ = next;
  roomHasMembers_.store(!roomMembers_.empty(), std::memory_order_relaxed);
  roomGroupId_ = groupId;
  roomDelayMs_ = delayMs;
  core_.roomTap().setGroup(groupId);
  core_.roomTap().setDelayMs(delayMs);
  if (!roomMembers_.empty()) {
    core_.setRoomMode(AudioCore::RoomMode::Leader);
  } else if (core_.roomMode() == AudioCore::RoomMode::Leader) {
    // Gruppe aufgelöst: den bisherigen Mitgliedern Bescheid sagen geht über den fehlenden Herzschlag (5 s)
    core_.setRoomMode(AudioCore::RoomMode::Solo);
  }
}

void AudioEngine::leaveRoomGroup() {
  // Nur einen Auftrag geben: Gesendet wird ausschließlich vom Raum-Task (eigener Socket, siehe roomFd_)
  if (roomMutex_ == nullptr || core_.roomMode() != AudioCore::RoomMode::Follower) return;
  leaveRequested_.store(true);
}

String AudioEngine::takeLeftMember() {
  if (roomMutex_ == nullptr) return "";
  RoomGuard guard(roomMutex_);
  String left = leftMember_;
  leftMember_ = "";
  return left;
}

void AudioEngine::sendRoomGroup(uint8_t command, const sockaddr_in& target) {
  const int fd = roomFd_;
  if (fd < 0) return;
  RoomGroupPacket packet = {};
  packet.magic = kMagicRoomGroup;
  packet.version = kProtocolVersion;
  packet.command = command;
  {
    RoomGuard guard(roomMutex_);  // Name und Kennung kann die Hauptschleife gleichzeitig ändern
    packet.groupId = command == kRoomLeave ? followGroupId_ : roomGroupId_;
    packet.delayMs = roomDelayMs_;
    strncpy(packet.leaderName, ownName_.c_str(), sizeof(packet.leaderName));
  }
  uint8_t sealed[sizeof(packet) + kCryptoOverhead];
  size_t length = sizeof(packet);
  const uint8_t* data = reinterpret_cast<const uint8_t*>(&packet);
  if (crypto_.required()) {
    // Mit Audio-Passwort nur geprüfte Einladungen: Sonst könnte jeder im WLAN Räume "entführen". Der Name ist der
    // verschlüsselte Inhalt (nie leer, siehe kRoomGroupClear); alles davor bleibt lesbar und wird mitgeprüft.
    packet.flags = kRoomFlagSealed;
    const auto* raw = reinterpret_cast<const uint8_t*>(&packet);
    if (!crypto_.sealRoom(raw, kRoomGroupClear, raw + kRoomGroupClear, sizeof(packet) - kRoomGroupClear, sealed, length)) return;
    data = sealed;
  }
  sendto(fd, data, length, MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&target), sizeof(target));
}

bool AudioEngine::handleRoomPacket(int socketFd, const uint8_t* packet, size_t length, const sockaddr_in& source) {
  uint32_t magic;
  std::memcpy(&magic, packet, sizeof(magic));
  const uint32_t now = millis();

  // --- Uhrabgleich ---
  if (magic == kMagicRoomTime) {
    if (length < sizeof(RoomTimePacket)) return true;
    RoomTimePacket time;
    std::memcpy(&time, packet, sizeof(time));
    if (time.type == 0 && core_.roomMode() == AudioCore::RoomMode::Leader && time.groupId == roomGroupId_) {
      // Anfrage eines Folgers: sofort die eigene Uhrzeit zurück (je schneller, desto genauer)
      time.type = 1;
      time.t2 = esp_timer_get_time();
      sendto(socketFd, &time, sizeof(time), MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&source), sizeof(source));
      RoomGuard guard(roomMutex_);
      for (RoomMember& member : roomMembers_) {
        if (sameHost(member.address, source)) {
          member.errorUs = time.errorUs;
          member.lastSeenMs = now;
        }
      }
    } else if (time.type == 1 && core_.roomMode() == AudioCore::RoomMode::Follower && sameHost(source, roomLeader_)) {
      core_.clockSync().addSample(time.t1, time.t2, esp_timer_get_time());
    }
    return true;
  }

  // --- Einladen / Verlassen ---
  if (magic == kMagicRoomGroup) {
    if (length < kRoomGroupClear) return true;
    RoomGroupPacket group = {};
    std::memcpy(&group, packet, kRoomGroupClear);
    if ((group.flags & kRoomFlagSealed) != 0) {
      // Name entschlüsseln (und dabei alles prüfen)
      uint8_t name[sizeof(group) - kRoomGroupClear];
      size_t nameLength = 0;
      if (crypto_.openRoom(packet, length, kRoomGroupClear, group.groupId ^ kMagicRoomGroup, name, nameLength) ==
              AudioCrypto::Result::Rejected ||
          nameLength != sizeof(name)) {
        authFailures_.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
      std::memcpy(reinterpret_cast<uint8_t*>(&group) + kRoomGroupClear, name, sizeof(name));
    } else if (length < sizeof(group)) {
      return true;
    } else if (crypto_.required()) {
      authFailures_.fetch_add(1, std::memory_order_relaxed);  // offene Einladung, obwohl ein Passwort gilt
      return true;
    } else {
      std::memcpy(&group, packet, sizeof(group));
    }
    RoomGuard guard(roomMutex_);
    if (group.command == kRoomLeave && core_.roomMode() == AudioCore::RoomMode::Leader && group.groupId == roomGroupId_) {
      for (auto it = roomMembers_.begin(); it != roomMembers_.end(); ++it) {
        if (sameHost(it->address, source)) {
          leftMember_ = IPAddress(it->address.sin_addr.s_addr).toString();
          roomMembers_.erase(it);
          roomHasMembers_.store(!roomMembers_.empty(), std::memory_order_relaxed);
          break;
        }
      }
    } else if (group.command == kRoomJoin && core_.roomMode() != AudioCore::RoomMode::Leader && core_.roomsAvailable()) {
      if (group.groupId == ignoreGroupId_ && static_cast<int32_t>(ignoreUntilMs_ - now) > 0) return true;
      if (core_.roomMode() != AudioCore::RoomMode::Follower || !sameHost(source, roomLeader_) || followGroupId_ != group.groupId) {
        log_i("Folge der Gruppe von %s", IPAddress(source.sin_addr.s_addr).toString().c_str());
      }
      if (!sameHost(source, roomLeader_) || followGroupId_ != group.groupId) roomGaps_.reset();
      roomLeader_ = source;
      roomLeader_.sin_port = htons(kRoomPort);
      followGroupId_ = group.groupId;
      memcpy(roomLeaderName_, group.leaderName, sizeof(group.leaderName));
      roomLeaderName_[sizeof(roomLeaderName_) - 1] = 0;
      lastJoinMs_ = now;
      core_.setRoomMode(AudioCore::RoomMode::Follower);
    }
    return true;
  }

  // --- Ton vom Leiter ---
  if (magic == kMagicRoomAudio) {
    if (core_.roomMode() != AudioCore::RoomMode::Follower || length < sizeof(RoomAudioHeader) || !sameHost(source, roomLeader_)) {
      return true;
    }
    RoomAudioHeader header;
    std::memcpy(&header, packet, sizeof(header));
    if (header.groupId != followGroupId_) return true;
    static uint8_t clear[kMaxPacketBytes];
    const uint8_t* pcm = packet + sizeof(header);
    size_t pcmLength = length - sizeof(header);
    if ((header.flags & kRoomFlagSealed) != 0) {
      const auto result = crypto_.openRoom(packet, length, sizeof(header), header.groupId ^ kMagicRoomAudio, clear, pcmLength);
      if (result != AudioCrypto::Result::Ok) {
        if (result == AudioCrypto::Result::Rejected) authFailures_.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
      pcm = clear;
    } else if (crypto_.required()) {
      authFailures_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    core_.syncLane().onPacket(header, pcm, pcmLength, now);
    const size_t frameBytes = bytesPerSample(static_cast<SampleFormat>(header.format)) * (header.channels ? header.channels : 2);
    roomGaps_.onPacket(header.frameIndex, static_cast<uint32_t>(pcmLength / frameBytes), header.sampleRate, now);
    return true;
  }

  // --- Leiter: Nachforderung eines Folgers ---
  if (magic == kMagicRoomNack) {
    if (core_.roomMode() != AudioCore::RoomMode::Leader || length < sizeof(RoomNackPacket)) return true;
    RoomNackPacket nack;
    std::memcpy(&nack, packet, sizeof(nack));
    if (nack.groupId != roomGroupId_) return true;
    bool member = false;
    {
      RoomGuard guard(roomMutex_);
      for (const RoomMember& candidate : roomMembers_) member = member || sameHost(candidate.address, source);
    }
    if (!member) return true;  // nur Mitglieder dürfen nachfordern (sonst ließe sich der Leiter fluten)
    // Höchstens 48 Nachsendungen je 100 ms (bei 240 Paketen/s ein großzügiger Puffer für echte Verluste)
    if (now - resendWindowMs_ >= 100) {
      resendWindowMs_ = now;
      resendInWindow_ = 0;
    }
    static uint8_t copy[RoomTap::kRoomPacketBytes];
    sockaddr_in target = source;
    target.sin_port = htons(kRoomPort);
    for (uint8_t i = 0; i < nack.count && i < kMaxNackRanges; ++i) {
      const NackRange range = nack.ranges[i];
      const uint32_t frames = std::min<uint32_t>(range.frames, 8 * kRoomFramesPerPacket);
      for (uint32_t f = range.start; static_cast<int32_t>(f - (range.start + frames)) < 0 && resendInWindow_ < 48;) {
        if (!core_.roomTap().copyPacketWith(f, copy)) break;  // schon zu alt
        RoomAudioHeader header;
        std::memcpy(&header, copy, sizeof(header));
        if (header.playAtUs - esp_timer_get_time() >= kRoomMinLeadUs && sendRoomAudio(socketFd, copy, sizeof(copy), target)) {
          roomResent_.fetch_add(1, std::memory_order_relaxed);
          ++resendInWindow_;
        }
        f = header.frameIndex + kRoomFramesPerPacket;
      }
    }
    return true;
  }
  return false;
}

bool AudioEngine::sendRoomAudio(int fd, const uint8_t* data, size_t length, const sockaddr_in& target) {
  // Ton liegt im PSRAM; vor dem Verschlüsseln in den schnelleren internen Speicher kopieren
  static uint8_t plain[RoomTap::kRoomPacketBytes];
  static uint8_t sealed[RoomTap::kRoomPacketBytes + kCryptoOverhead];
  const uint8_t* wire = data;
  size_t wireLength = length;
  if (crypto_.required()) {
    // Kopf lesbar und geprüft, Ton verschlüsselt; Kennzeichen vorher setzen (gehört zur Prüfsumme)
    RoomAudioHeader header;
    std::memcpy(&header, data, sizeof(header));
    header.flags |= kRoomFlagSealed;
    std::memcpy(plain, data + sizeof(header), length - sizeof(header));
    if (!crypto_.sealRoom(reinterpret_cast<const uint8_t*>(&header), sizeof(header), plain, length - sizeof(header),
                          sealed, wireLength)) {
      return false;
    }
    wire = sealed;
  }
  // MSG_DONTWAIT: Ist der Funkpuffer voll, fällt dieses Paket weg (der Folger fordert es nach)
  return sendto(fd, wire, wireLength, MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) >= 0;
}

void AudioEngine::roomTaskEntry(void* self) { static_cast<AudioEngine*>(self)->roomTask(); }

void AudioEngine::roomTask() {
  static uint8_t incoming[kMaxPacketBytes + 1];
  // Eigener Socket: Empfang mit 1 ms Zeitlimit ersetzt das Warten, dazwischen wird gesendet.
  const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  sockaddr_in bindAddress = {};
  bindAddress.sin_family = AF_INET;
  bindAddress.sin_port = htons(kRoomPort);
  bindAddress.sin_addr.s_addr = htonl(INADDR_ANY);
  if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) < 0) {
    log_e("Raum-Socket konnte nicht geöffnet werden");
    vTaskDelete(nullptr);
    return;
  }
  timeval timeout = {0, 1000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  roomFd_ = fd;

  uint32_t lastInvite = 0;
  uint32_t lastTime = 0;
  std::vector<sockaddr_in> targets;
  bool shortTimeout = true;  // 1 ms in einer Gruppe; allein 200 ms, damit der Prozessor schlafen kann
  for (;;) {
    // Allein (keine Gruppe) gibt es nichts regelmäßig zu senden: Einladungen weckt recvfrom sofort. Mit 1 ms
    // Zeitlimit liefe dieser Task 500-mal je Sekunde und ließe den Leichtschlaf nie zu.
    const bool wantShort = core_.roomMode() != AudioCore::RoomMode::Solo || roomHasMembers_.load(std::memory_order_relaxed);
    if (wantShort != shortTimeout) {
      shortTimeout = wantShort;
      const timeval wait = {0, wantShort ? 1000 : 200000};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    }
    // Empfangen (wartet höchstens 1 ms bzw. allein 200 ms): Einladungen, Uhrabgleich, Ton vom Leiter
    sockaddr_in source = {};
    socklen_t sourceLength = sizeof(source);
    const int received = recvfrom(fd, incoming, sizeof(incoming) - 1, 0, reinterpret_cast<sockaddr*>(&source), &sourceLength);
    if (received >= 4) {
      handleRoomPacket(fd, incoming, static_cast<size_t>(received), source);
    }
    else if (shortTimeout) vTaskDelay(1);  // Zeitlimit: Kern kurz freigeben (Task-Watchdog, WLAN)

    const uint32_t now = millis();
    const AudioCore::RoomMode mode = core_.roomMode();

    if (leaveRequested_.exchange(false) && mode == AudioCore::RoomMode::Follower) {
      sockaddr_in leader;
      {
        RoomGuard guard(roomMutex_);
        leader = roomLeader_;
        ignoreGroupId_ = followGroupId_;
        ignoreUntilMs_ = now + 30000;  // bis der Leiter das Mitglied gestrichen hat
      }
      for (int repeat = 0; repeat < 3; ++repeat) sendRoomGroup(kRoomLeave, leader);
      core_.setRoomMode(AudioCore::RoomMode::Solo);
      continue;
    }

    if (mode == AudioCore::RoomMode::Leader) {
      {
        RoomGuard guard(roomMutex_);
        targets.clear();
        for (const RoomMember& member : roomMembers_) targets.push_back(member.address);
      }
      const uint8_t* data;
      size_t length;
      // Höchstens 16 Pakete (40 ms Ton) am Stück, dann den Kern freigeben: Der Task-Watchdog will den
      // Leerlauf-Task regelmäßig sehen, und WLAN sowie Webserver laufen auf demselben Kern.
      for (int sent = 0; sent < 16 && core_.roomTap().takePacket(data, length); ++sent) {
        const uint8_t* wire = data;
        size_t wireLength = length;
        RoomAudioHeader peek;
        std::memcpy(&peek, data, sizeof(peek));
        if (peek.playAtUs - esp_timer_get_time() < kRoomMinLeadUs) {
          --sent;  // zählt nicht zum Stück-Limit, kostet ja kaum Zeit
          continue;
        }
        // Je Ziel einzeln verschlüsselt: ChaCha kostet ~0,35 ms je Paket, bei mehreren Räumen ließe sich das
        // teilen, die Nonce darf sich aber je Paket nicht wiederholen; so bleibt es einfach und sicher.
        for (const sockaddr_in& target : targets) sendRoomAudio(fd, wire, wireLength, target);
      }
      if (now - lastInvite >= kInviteIntervalMs) {
        lastInvite = now;
        for (const sockaddr_in& target : targets) sendRoomGroup(kRoomJoin, target);
      }
    } else if (mode == AudioCore::RoomMode::Follower) {
      sockaddr_in leader;
      uint32_t groupId, joinedAt;
      {
        RoomGuard guard(roomMutex_);
        leader = roomLeader_;
        groupId = followGroupId_;
        joinedAt = lastJoinMs_;
      }
      if (now - joinedAt > kFollowTimeoutMs) {
        log_i("Leiter meldet sich nicht mehr: wieder allein");
        core_.setRoomMode(AudioCore::RoomMode::Solo);
        continue;
      }
      // Fehlende Pakete beim Leiter nachfordern (siehe RoomGapTracker)
      RoomNackPacket nack = {};
      nack.count = static_cast<uint8_t>(roomGaps_.collect(nack.ranges, kMaxNackRanges, now, [this](uint32_t start, uint32_t frames) {
        return core_.syncLane().missing(start, frames);
      }));
      if (nack.count > 0) {
        nack.magic = kMagicRoomNack;
        nack.version = kProtocolVersion;
        nack.groupId = groupId;
        sendto(fd, &nack, sizeof(nack), MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&leader), sizeof(leader));
      }
      if (now - lastTime >= kTimeIntervalMs) {
        lastTime = now;
        RoomTimePacket time = {};
        time.magic = kMagicRoomTime;
        time.version = kProtocolVersion;
        time.type = 0;
        time.groupId = groupId;
        time.errorUs = core_.syncLane().errorUs();
        time.t1 = esp_timer_get_time();
        sendto(fd, &time, sizeof(time), MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&leader), sizeof(leader));
      }
    }
  }
}

void AudioEngine::roomStatusJson(JsonObject root) {
  const AudioCore::RoomMode mode = core_.roomMode();
  root["available"] = core_.roomsAvailable();
#ifdef SKYAUDIO_TASK_STATS
  // Nur in Messfassungen (Build-Schalter -DSKYAUDIO_TASK_STATS): Rechenzeit je Task seit der letzten Abfrage.
  // Damit wurde geprüft, welche Abtastrate die Kerne noch schaffen (Hi-Res) und wer Kern 0 auslastet (Räume).
  {
    static uint32_t lastTotal = 0;
    static struct { char name[16]; uint32_t runtime; } last[24];
    static int lastCount = 0;
    TaskStatus_t tasks[24];
    uint32_t total = 0;
    const UBaseType_t count = uxTaskGetSystemState(tasks, 24, &total);
    const uint32_t elapsed = total - lastTotal;
    JsonArray cpu = root["taskCpu"].to<JsonArray>();
    for (UBaseType_t i = 0; i < count && elapsed > 0; ++i) {
      uint32_t before = 0;
      for (int j = 0; j < lastCount; ++j) {
        if (strncmp(last[j].name, tasks[i].pcTaskName, sizeof(last[j].name)) == 0) before = last[j].runtime;
      }
      const float percent = static_cast<float>(tasks[i].ulRunTimeCounter - before) * 100.f / static_cast<float>(elapsed);
      if (percent >= 1.f) {
        JsonObject entry = cpu.add<JsonObject>();
        entry["task"] = tasks[i].pcTaskName;
        entry["core"] = tasks[i].xCoreID > 1 ? -1 : static_cast<int>(tasks[i].xCoreID);
        entry["pct"] = static_cast<int>(percent);
      }
    }
    lastCount = 0;
    for (UBaseType_t i = 0; i < count && lastCount < 24; ++i, ++lastCount) {
      strncpy(last[lastCount].name, tasks[i].pcTaskName, sizeof(last[lastCount].name) - 1);
      last[lastCount].name[15] = 0;
      last[lastCount].runtime = tasks[i].ulRunTimeCounter;
    }
    lastTotal = total;
    extern std::atomic<uint32_t> gNetPackets, gNetOpenUs, gNetCoreUs, gNetAfterUs;
    {
      // Kleiner Leistungstest: 1 KB verschlüsseln, bester von 20 Läufen (Unterbrechungen fallen so heraus)
      static uint8_t data[1024], out[1024], key[32] = {1}, nonce[12] = {2}, tag[16];
      AesGcm gcm;
      gcm.setKey(key);
      int64_t bestGcm = INT64_MAX, bestChacha = INT64_MAX;
      for (int run = 0; run < 20; ++run) {
        int64_t t = esp_timer_get_time();
        gcm.seal(nonce, data, 20, data, sizeof(data), out, tag);
        bestGcm = std::min(bestGcm, esp_timer_get_time() - t);
        t = esp_timer_get_time();
        chachaPolySeal(key, nonce, data, 20, data, sizeof(data), out, tag);
        bestChacha = std::min(bestChacha, esp_timer_get_time() - t);
      }
      // Resampler allein: 960 Frames bei Verhältnis knapp über 1, beste von 5 Läufen, in ns je Frame
      static SincResampler resampler;
      static float resampled[960 * 2];
      int64_t bestResampler = INT64_MAX;
      for (int run = 0; run < 5; ++run) {
        float value = 0.f;
        const int64_t t = esp_timer_get_time();
        resampler.process(resampled, 960, 1.0001, [&](float& l, float& r) { l = r = (value += 0.001f); });
        bestResampler = std::min(bestResampler, esp_timer_get_time() - t);
      }
      JsonObject bench = root["bench"].to<JsonObject>();
      bench["resamplerNsPerFrame"] = static_cast<int32_t>(bestResampler * 1000 / 960);
      bench["cpuMhz"] = getCpuFrequencyMhz();
      bench["gcm1kUs"] = bestGcm;
      bench["chacha1kUs"] = bestChacha;
    }
    const uint32_t packets = gNetPackets.exchange(0);
    JsonObject net = root["netUs"].to<JsonObject>();  // mittlere µs je verschlüsseltem Paket
    net["packets"] = packets;
    net["open"] = packets ? gNetOpenUs.exchange(0) / packets : 0;
    net["core"] = packets ? gNetCoreUs.exchange(0) / packets : 0;
    net["after"] = packets ? gNetAfterUs.exchange(0) / packets : 0;
    // Ton-Task: µs je Sekunde in den Abschnitten von render() (Spuren inkl. Resampler, Mischen, EQ/Ausgabe)
    extern std::atomic<uint32_t> gProfLanes, gProfMix, gProfOutput, gProfCalls;
    static int64_t lastProf = esp_timer_get_time();
    const int64_t nowProf = esp_timer_get_time();
    const double perSecond = 1e6 / static_cast<double>(std::max<int64_t>(1, nowProf - lastProf));
    lastProf = nowProf;
    JsonObject audio = root["audioUs"].to<JsonObject>();
    audio["lanes"] = static_cast<uint32_t>(gProfLanes.exchange(0) * perSecond);
    audio["mix"] = static_cast<uint32_t>(gProfMix.exchange(0) * perSecond);
    audio["output"] = static_cast<uint32_t>(gProfOutput.exchange(0) * perSecond);
    audio["calls"] = static_cast<uint32_t>(gProfCalls.exchange(0) * perSecond);
    extern std::atomic<uint32_t> gProfLaneAdmin, gProfLaneResample, gProfLaneIdle;
    audio["laneAdmin"] = static_cast<uint32_t>(gProfLaneAdmin.exchange(0) * perSecond);
    audio["laneResample"] = static_cast<uint32_t>(gProfLaneResample.exchange(0) * perSecond);
    audio["laneIdle"] = static_cast<uint32_t>(gProfLaneIdle.exchange(0) * perSecond);
  }
#endif
  root["resent"] = roomResent_.load(std::memory_order_relaxed);   // Leiter: nachgeschickte Pakete
  root["gaps"] = roomGaps_.requested();                            // Folger: erkannte Lücken
  root["mode"] = mode == AudioCore::RoomMode::Leader ? "leader" : (mode == AudioCore::RoomMode::Follower ? "follower" : "solo");
  if (roomMutex_ == nullptr) return;
  RoomGuard guard(roomMutex_);
  root["delayMs"] = roomDelayMs_;
  if (mode == AudioCore::RoomMode::Leader) {
    JsonArray members = root["members"].to<JsonArray>();
    const uint32_t now = millis();
    for (const RoomMember& member : roomMembers_) {
      JsonObject entry = members.add<JsonObject>();
      entry["ip"] = IPAddress(member.address.sin_addr.s_addr).toString();
      entry["synced"] = member.lastSeenMs != 0 && now - member.lastSeenMs < 2000;
      entry["errorUs"] = member.errorUs;
    }
  } else if (mode == AudioCore::RoomMode::Follower) {
    root["leader"] = roomLeaderName_;
    root["leaderIp"] = IPAddress(roomLeader_.sin_addr.s_addr).toString();
    root["delayMs"] = 0;  // gibt der Leiter vor
    root["errorUs"] = core_.syncLane().errorUs();
    root["locked"] = core_.syncLane().locked();
    root["rttUs"] = core_.clockSync().lastRttUs();
    root["driftPpm"] = core_.clockSync().driftPpm();
    root["relocks"] = core_.syncLane().relocks();
  }
}

void AudioEngine::scanRooms(JsonArray out) {
  // Eigener Socket mit freiem Port: Die Antworten (SKYR) kommen so hierher und nicht in den Netzwerk-Task.
  const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  if (fd < 0) return;
  int yes = 1;
  setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
  timeval timeout = {0, 200000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in broadcast = {};
  broadcast.sin_family = AF_INET;
  broadcast.sin_port = htons(kQueryPort);
  broadcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
  for (int repeat = 0; repeat < 2; ++repeat) {
    sendto(fd, &kMagicQuery, sizeof(kMagicQuery), 0, reinterpret_cast<sockaddr*>(&broadcast), sizeof(broadcast));
  }
  const uint32_t start = millis();
  const uint32_t ownIp = static_cast<uint32_t>(WiFi.localIP());
  std::vector<uint32_t> seen;
  while (millis() - start < 1200) {
    char reply[400];
    sockaddr_in from = {};
    socklen_t fromLength = sizeof(from);
    const int received = recvfrom(fd, reply, sizeof(reply) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
    if (received <= 4) continue;
    uint32_t magic;
    std::memcpy(&magic, reply, sizeof(magic));
    if (magic != kMagicReply || from.sin_addr.s_addr == ownIp) continue;
    bool duplicate = false;
    for (uint32_t ip : seen) duplicate |= ip == from.sin_addr.s_addr;
    if (duplicate) continue;
    seen.push_back(from.sin_addr.s_addr);
    reply[received] = 0;
    JsonDocument info;
    JsonObject entry = out.add<JsonObject>();
    entry["ip"] = IPAddress(from.sin_addr.s_addr).toString();
    entry["name"] = deserializeJson(info, reply + 4) == DeserializationError::Ok ? info["name"].as<String>() : entry["ip"].as<String>();
  }
  close(fd);
}

}  // namespace skyaudio
