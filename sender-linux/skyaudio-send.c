// skyaudio-send: PipeWire-Senke, die alles Abgespielte per UDP an einen SkyAudio-Empfänger schickt.
//
// Die Senke taucht im System als normales Ausgabegerät auf. Das Programm läuft dauerhaft, während das Ziel
// über stdin gewechselt wird, denn manche Player pausieren, wenn ihre Senke verschwindet.
//
//   skyaudio-send [--host IP] [--port N] [--rate 44100|48000|88200|96000] [--bits 16|24|32 (Obergrenze)]
//                 [--name node_name] [--description TEXT]
//
// Befehle auf stdin (zeilenweise):  host <IP> | host -  (kein Ziel) | key <Passwort> | key -  (unverschlüsselt) | quit
//
// Meldungen auf stdout (zeilenweise):  link down  (Gerät antwortet seit 4 s nicht, obwohl Ton läuft) | link up
//   | pause  (Empfänger: ein anderes Gerät hat Vorrang, bitte die Wiedergabe anhalten)
//
// Das Audio-Passwort kommt bewusst nicht über die Befehlszeile: Die kann jeder Nutzer mit ps lesen.
// Alternativ liest das Programm beim Start die Umgebungsvariable SKYAUDIO_KEY.
//
// Aufbau: Der PipeWire-Echtzeit-Callback kopiert nur in einen Ringpuffer. Ein eigener Thread schickt daraus
// alle 2,5 ms ein Paket. So kommen Daten gleichmäßig an, auch wenn PipeWire sie schubweise liefert: Bursts sind
// das Schlechteste, was man einem WLAN mit kleinem Empfangspuffer antun kann.
// Für sem_clockwait (glibc).
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sched.h>
#include <semaphore.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>
#include <spa/utils/ringbuffer.h>

// --- Protokoll: siehe firmware/src/core/protocol.h ---
#define SKY_MAGIC_AUDIO 0x41594B53u
#define SKY_MAGIC_ENCRYPTED 0x45594B53u  // "SKYE": AES-256-GCM, siehe docs/PROTOKOLL.md
#define SKY_NONCE_BYTES 12
#define SKY_TAG_BYTES 16
#define SKY_KEY_SALT "SkyAudio-Schluessel-v1"
// SKYX: wie SKYE, aber ChaCha20-Poly1305 mit eigenem Schlüssel. Auf dem ESP32-S3 ~3× schneller zu entschlüsseln,
// erst damit reicht er für Hi-Res. Der Dienst schaltet per stdin "cipher chacha20" um, wenn das Gerät es meldet.
#define SKY_MAGIC_ENCRYPTED_CHACHA 0x58594B53u  // "SKYX"
#define SKY_CHACHA_KEY_SALT "SkyAudio-ChaCha-v1"
#define SKY_KEY_ITERATIONS 10000
#define SKY_MAGIC_FEEDBACK 0x46594B53u  // "SKYF": Gerät meldet den gewünschten Paketfaktor (1 oder 2)
#define SKY_MAX_PAYLOAD 1440u           // passt mit Kopf und Verschlüsselung in ein WLAN-Paket ohne Fragmente
#define SKY_MAGIC_NACK 0x4E594B53u      // "SKYN": Gerät fordert fehlende Pakete nach
#define SKY_MAX_WIRE (20u + 12u + SKY_MAX_PAYLOAD + 16u)
#define HISTORY_PACKETS 1024u           // gesendete Pakete: ~2,7 s bei 48 kHz, ~2 s bei 96 kHz (Nachforderungen)
#define SKY_VERSION 1
#define SKY_TYPE_AUDIO 0
#define SKY_TYPE_STOP 1
#define SKY_TYPE_HELLO 2                // Gerätekennung + Name, damit der Empfänger Lautstärke und Vorrang je Gerät kennt
#define SKY_MAGIC_CONTROL 0x43594B53u   // "SKYC": Empfänger bittet um Pause (anderes Gerät hat Vorrang)
#define SKY_CONTROL_PAUSE 1
#define SKY_NAME_BYTES 32
#define HELLO_INTERVAL_MS 2000
#define SKY_FORMAT_S16 0
#define SKY_FORMAT_S24 1
#define SKY_FORMAT_S32 2
#define SKY_DEFAULT_PORT 7355
// Genau ein Quantum: Ein Paket ist fertig, sobald PipeWire liefert, das Sammeln kostet also nichts extra.
#define SKY_FRAMES_PER_PACKET 128u
#define SKY_QUANTUM_TEXT "128"
#define SKY_CHANNELS 2

struct __attribute__((packed)) sky_header {
  uint32_t magic;
  uint8_t version;
  uint8_t type;
  uint8_t format;
  uint8_t channels;
  uint32_t sample_rate;
  uint32_t sender_id;
  uint32_t frame_index;
};
_Static_assert(sizeof(struct sky_header) == 20, "Wire-Format");

// Ringpuffer: 262144 Float-Stereo-Frames = 2,7 s bei 96 kHz (Hi-Res). Zweierpotenz ist für spa_ringbuffer Pflicht.
#define RING_BYTES (1u << 21)
#define RING_MASK (RING_BYTES - 1)
#define RING_FRAME_BYTES 8u  // Float-Stereo
#define WAKE_TIMEOUT_NS 5000000L // Rückfall, falls kein Signal kommt; auch damit das Beenden bemerkt wird
#define MAX_CATCH_UP 4           // höchstens so viele Pakete auf einmal nachholen
// Normale Warteschlange (Best Effort). Die Voice-Warteschlange (0xC0) klang nach weniger Latenz, gemessen am
// Router des Nutzers aber: Ping 99 % 209 ms statt 14 ms und Paketverluste, weil Voice-Pakete einzeln statt
// gebündelt gefunkt werden. Darum bewusst 0.
#define TOS_AUDIO 0x00
#define STALE_RING_MS 200     // mehr als 200 ms Rückstand: Alte Daten verwerfen statt Latenz aufzubauen

struct app {
  struct pw_main_loop *loop;
  struct pw_stream *stream;

  struct spa_ringbuffer ring;
  uint8_t *ring_data;
  sem_t data_ready;  // weckt den Sende-Thread, sobald neue Daten im Ring liegen

  uint32_t rate;
  uint32_t max_bits;           // Obergrenze aus --bits (16, 24, 32)
  atomic_uint device_bits;     // was das Gerät gerade höchstens möchte (SKYF), sinkt bei schwachem Funk
  atomic_uint device_max_rate; // höchste Rate laut Gerät (SKYF, ab Firmware mit Hi-Res-Anpassung), 0 = keine Angabe
  atomic_uint wire_rate;       // Rate, mit der gerade gesendet wird (Senkenrate oder die Hälfte)
  uint32_t dither_state;       // Zufall für das Dithering beim Kürzen auf 16 Bit
  uint32_t sender_id;

  int socket_fd;
  pthread_mutex_t target_lock;  // schützt Ziel und Schlüssel

  // Verschlüsselung. Nonce = 8 Byte Zufall je Schlüssel/Start + 4 Byte Paketzähler: wiederholt sich nie.
  bool encrypt;
  uint8_t key[32];
  uint8_t chacha_key[32];      // für SKYX (anderer Salt als key)
  bool use_chacha;             // true: SKYX statt SKYE
  uint64_t nonce_session;
  uint32_t nonce_counter;
  EVP_CIPHER_CTX *cipher;
  EVP_CIPHER_CTX *cipher_chacha;
  struct sockaddr_in target;
  bool has_target;
  uint16_t port;

  atomic_bool stopping;
  // Paketfaktor laut Gerät: 2 = je zwei Quanten in ein Paket (schwaches Funksignal, halb so viele Übertragungen).
  atomic_uint pack_multiplier;

  // Verlauf der gesendeten Pakete (fertig verschlüsselt), damit fehlende auf Anfrage exakt erneut rausgehen.
  // Geschützt durch target_lock.
  struct sent_packet {
    uint32_t first_frame;
    uint32_t frames;
    uint16_t length;
    uint8_t data[SKY_MAX_WIRE];
  } *history;
  uint32_t history_next;
  uint32_t resent;

  // Verbindungswächter: Das Gerät schickt jede Sekunde ein SKYF. Bleibt es aus, während wir Ton senden, ist die
  // Funkverbindung weg (außer Reichweite, Akku leer, Tiefschlaf). Dann meldet der Sender "link down" auf stdout,
  // und der Dienst pausiert laufende Videos und Musik, statt sie ins Leere spielen zu lassen.
  atomic_llong last_audio_ms;     // zuletzt ein Audiopaket verschickt
  // Beginn des laufenden Tonstücks (nach mehr als AUDIO_GAP_MS ohne Ton). War das Gerät da schon still, schläft es
  // wohl (Akku-Tiefschlaf) und wacht erst beim nächsten Weckzeitpunkt auf: Das ist kein Verbindungsverlust, und
  // die Musik darf dann nicht pausiert werden, sonst wacht es auf, hört nichts und schläft gleich wieder ein.
  atomic_llong audio_run_start_ms;

  // Gerätekennung (bleibt über Neustarts gleich, ~/.config/skyaudio/device-id) und Anzeigename (Rechnername)
  uint64_t device_id;
  char device_name[SKY_NAME_BYTES];
  long long last_hello_ms;        // nur Sende-Thread
  atomic_llong last_feedback_ms;  // zuletzt ein SKYF vom Ziel; 0 = vom aktuellen Ziel noch keins
  atomic_bool link_down;          // Verbindung verloren gemeldet; solange wird auch Stille gesendet (siehe sender_thread)
};

#define LINK_LOSS_MS 4000  // 4 verpasste Rückmeldungen: einzelne verlorene SKYF bei schwachem Funk lösen nichts aus
#define AUDIO_GAP_MS 1000  // so lange ohne Ton = neues Tonstück (Pause, Wiedergabe angehalten)
#define SILENCE_BEFORE_PAUSE_SECONDS 3  // wie in der Android-App: danach wird Stille nicht mehr gesendet
#define SILENCE_LEVEL 5e-8f             // unter einem halben Schritt bei 24 Bit: nur echte digitale Stille

static long long now_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// --- PipeWire-Echtzeit-Callback: nur kopieren, nie blockieren ---
static void on_process(void *userdata) {
  struct app *app = userdata;
  struct pw_buffer *buffer = pw_stream_dequeue_buffer(app->stream);
  if (buffer == NULL) return;

  struct spa_data *data = &buffer->buffer->datas[0];
  if (data->data != NULL && data->chunk != NULL && data->chunk->size > 0) {
    const uint32_t offset = data->chunk->offset % data->maxsize;
    const uint32_t size = SPA_MIN(data->chunk->size, data->maxsize - offset);
    uint32_t write_index;
    const int32_t filled = spa_ringbuffer_get_write_index(&app->ring, &write_index);
    // Läuft der Ring über (kein Ziel, Thread hängt): lieber dieses Stück verwerfen als im Callback warten.
    if (filled >= 0 && (uint32_t)filled + size <= RING_BYTES) {
      spa_ringbuffer_write_data(&app->ring, app->ring_data, RING_BYTES, write_index & RING_MASK,
                                SPA_PTROFF(data->data, offset, void), size);
      spa_ringbuffer_write_update(&app->ring, write_index + size);
      sem_post(&app->data_ready);  // blockiert nie, darf also in den Echtzeit-Callback
    }
  }
  pw_stream_queue_buffer(app->stream, buffer);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .process = on_process,
};

// --- Verschlüsselung ---
static void new_nonce_session(struct app *app) {
  if (getrandom(&app->nonce_session, sizeof(app->nonce_session), 0) != sizeof(app->nonce_session)) {
    // Ohne Zufall wäre eine Nonce-Wiederholung möglich: lieber gar nicht senden als unsicher.
    app->encrypt = false;
    app->has_target = false;
    fprintf(stderr, "skyaudio-send: kein Zufall verfügbar, Senden gestoppt\n");
  }
  app->nonce_counter = 0;
}

// passphrase NULL oder leer: unverschlüsselt. Aufruf mit gehaltener target_lock.
static bool set_key_locked(struct app *app, const char *passphrase) {
  if (passphrase == NULL || passphrase[0] == 0 || strcmp(passphrase, "-") == 0) {
    app->encrypt = false;
    OPENSSL_cleanse(app->key, sizeof(app->key));
    OPENSSL_cleanse(app->chacha_key, sizeof(app->chacha_key));
    return true;
  }
  if (PKCS5_PBKDF2_HMAC(passphrase, (int)strlen(passphrase), (const unsigned char *)SKY_CHACHA_KEY_SALT,
                        (int)strlen(SKY_CHACHA_KEY_SALT), SKY_KEY_ITERATIONS, EVP_sha256(), sizeof(app->chacha_key),
                        app->chacha_key) != 1) {
    fprintf(stderr, "skyaudio-send: Schlüssel konnte nicht abgeleitet werden\n");
    return false;
  }
  if (PKCS5_PBKDF2_HMAC(passphrase, (int)strlen(passphrase), (const unsigned char *)SKY_KEY_SALT,
                        (int)strlen(SKY_KEY_SALT), SKY_KEY_ITERATIONS, EVP_sha256(), sizeof(app->key), app->key) != 1) {
    fprintf(stderr, "skyaudio-send: Schlüssel konnte nicht abgeleitet werden\n");
    return false;
  }
  app->encrypt = true;
  new_nonce_session(app);
  return true;
}

// Verschlüsselt das Paket in packet (Header + payload_bytes PCM) nach out. Liefert die Länge, 0 bei Fehler.
// Aufruf mit gehaltener target_lock, weil Schlüssel und Zähler dazugehören.
static size_t seal_locked(struct app *app, const uint8_t *packet, size_t payload_bytes, uint8_t *out) {
  const size_t header_bytes = sizeof(struct sky_header);
  memcpy(out, packet, header_bytes);
  const uint32_t magic = app->use_chacha ? SKY_MAGIC_ENCRYPTED_CHACHA : SKY_MAGIC_ENCRYPTED;
  memcpy(out, &magic, sizeof(magic));  // Kennung gehört zum geprüften Header

  if (app->nonce_counter == UINT32_MAX) new_nonce_session(app);  // nach 132 Tagen Dauerbetrieb
  uint8_t *nonce = out + header_bytes;
  memcpy(nonce, &app->nonce_session, 8);
  memcpy(nonce + 8, &app->nonce_counter, 4);
  app->nonce_counter++;

  uint8_t *cipher_out = nonce + SKY_NONCE_BYTES;
  int length = 0;
  int final_length = 0;
  EVP_CIPHER_CTX *ctx = app->use_chacha ? app->cipher_chacha : app->cipher;
  const uint8_t *key = app->use_chacha ? app->chacha_key : app->key;
  if (EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) != 1 ||
      EVP_EncryptUpdate(ctx, NULL, &length, out, (int)header_bytes) != 1 ||
      (payload_bytes > 0 &&
       EVP_EncryptUpdate(ctx, cipher_out, &length, packet + header_bytes, (int)payload_bytes) != 1) ||
      EVP_EncryptFinal_ex(ctx, cipher_out + payload_bytes, &final_length) != 1 ||
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, SKY_TAG_BYTES, cipher_out + payload_bytes) != 1) {
    return 0;
  }
  return header_bytes + SKY_NONCE_BYTES + payload_bytes + SKY_TAG_BYTES;
}

// Schickt ein fertiges Klartext-Paket, verschlüsselt es vorher, wenn ein Schlüssel gesetzt ist.
static void send_packet(struct app *app, const uint8_t *packet, size_t payload_bytes) {
  uint8_t sealed[sizeof(struct sky_header) + SKY_NONCE_BYTES + SKY_MAX_PAYLOAD + SKY_TAG_BYTES];
  pthread_mutex_lock(&app->target_lock);
  if (app->has_target) {
    const uint8_t *data = packet;
    size_t length = sizeof(struct sky_header) + payload_bytes;
    if (app->encrypt) {
      length = seal_locked(app, packet, payload_bytes, sealed);
      data = sealed;
    }
    // Nicht blockierend: Ist der Puffer voll, ist dieses Paket eh schon zu spät.
    if (length > 0) {
      sendto(app->socket_fd, data, length, MSG_DONTWAIT, (struct sockaddr *)&app->target, sizeof(app->target));
      const bool is_audio = ((const struct sky_header *)packet)->type == SKY_TYPE_AUDIO;
      if (is_audio && payload_bytes > 0) {
        const long long sent_at = now_ms();
        if (sent_at - atomic_load(&app->last_audio_ms) > AUDIO_GAP_MS) atomic_store(&app->audio_run_start_ms, sent_at);
        atomic_store(&app->last_audio_ms, sent_at);
      }
      // Nur Audiopakete für Nachforderungen aufheben (Stop und Hello haben keinen Ton).
      if (is_audio && payload_bytes > 0 && app->history != NULL && length <= SKY_MAX_WIRE) {
        struct sent_packet *slot = &app->history[app->history_next++ % HISTORY_PACKETS];
        const struct sky_header *header = (const struct sky_header *)packet;
        const uint32_t bytes_per_frame = (header->format == SKY_FORMAT_S32 ? 4u : header->format == SKY_FORMAT_S24 ? 3u : 2u) * SKY_CHANNELS;
        slot->first_frame = header->frame_index;
        slot->frames = (uint32_t)payload_bytes / bytes_per_frame;
        slot->length = (uint16_t)length;
        memcpy(slot->data, data, length);
      }
    }
  }
  pthread_mutex_unlock(&app->target_lock);
}

// --- Halbieren der Abtastrate (dynamische Rate) ---
// Bittet das Gerät um weniger als die Senkenrate (z. B. 48 statt 96 kHz bei mittlerem Funk), rechnet der Sender
// 2:1 herunter, statt die Senke neu anzulegen (das gäbe einen hörbaren Aussetzer in allen Programmen).
// Tiefpass: Kaiser-gefensterter Sinc, 127 Stützstellen, Beta 12, Grenze bei der halben neuen Nyquist-Frequenz:
// eben bis ~21 kHz (bei 96 → 48 kHz), ab ~27 kHz über 110 dB gedämpft. Jede zweite Stützstelle ist 0 (Halbband).
#define DECIMATE_TAPS 127
struct decimator {
  float coefficients[DECIMATE_TAPS];
  float history[2][DECIMATE_TAPS * 2];  // doppelt hintereinander, damit die Faltung ohne Modulo auskommt
  int head;
  bool ready;
};

static double bessel_i0(double x) {
  double sum = 1.0, term = 1.0;
  for (int k = 1; k < 40; k++) {
    term *= (x / (2.0 * k)) * (x / (2.0 * k));
    sum += term;
  }
  return sum;
}

static void decimator_init(struct decimator *d) {
  const double beta = 12.0, center = (DECIMATE_TAPS - 1) / 2.0;
  double sum = 0.0;
  for (int k = 0; k < DECIMATE_TAPS; k++) {
    const double t = k - center;
    const double x = t / center;
    const double window = bessel_i0(beta * sqrt(fmax(0.0, 1.0 - x * x))) / bessel_i0(beta);
    const double sinc = t == 0.0 ? 0.5 : sin(M_PI * 0.5 * t) / (M_PI * t);  // Grenze 0,25 · Eingangsrate
    d->coefficients[k] = (float)(sinc * window);
    sum += sinc * window;
  }
  for (int k = 0; k < DECIMATE_TAPS; k++) d->coefficients[k] = (float)(d->coefficients[k] / sum);
  memset(d->history, 0, sizeof(d->history));
  d->head = 0;
  d->ready = true;
}

// in: 2·frames Stereo-Frames (verschachtelt), out: frames Stereo-Frames
static void decimate(struct decimator *d, const float *in, uint32_t frames, float *out) {
  for (uint32_t n = 0; n < frames; n++) {
    for (int step = 0; step < 2; step++) {
      for (int c = 0; c < 2; c++) {
        const float value = in[(2 * n + step) * 2 + c];
        d->history[c][d->head] = value;
        d->history[c][d->head + DECIMATE_TAPS] = value;
      }
      d->head = (d->head + 1) % DECIMATE_TAPS;
    }
    for (int c = 0; c < 2; c++) {
      const float *h = &d->history[c][d->head];  // älteste zuerst
      double acc = 0.0;
      for (int k = 0; k < DECIMATE_TAPS; k++) acc += (double)d->coefficients[k] * h[k];
      out[n * 2 + c] = (float)acc;
    }
  }
}

// --- Sende-Thread ---
static void send_hello(struct app *app, uint32_t frame_index) {
  uint8_t packet[sizeof(struct sky_header) + 8 + SKY_NAME_BYTES];
  const struct sky_header header = {SKY_MAGIC_AUDIO, SKY_VERSION, SKY_TYPE_HELLO, SKY_FORMAT_S16, SKY_CHANNELS,
                                    atomic_load(&app->wire_rate), app->sender_id, frame_index};
  memcpy(packet, &header, sizeof(header));
  memcpy(packet + sizeof(header), &app->device_id, 8);
  memcpy(packet + sizeof(header) + 8, app->device_name, SKY_NAME_BYTES);
  send_packet(app, packet, 8 + SKY_NAME_BYTES);
}

static void send_stop_packet(struct app *app, uint32_t frame_index, uint8_t format) {
  const struct sky_header header = {SKY_MAGIC_AUDIO, SKY_VERSION, SKY_TYPE_STOP, format, SKY_CHANNELS,
                                    atomic_load(&app->wire_rate), app->sender_id, frame_index};
  send_packet(app, (const uint8_t *)&header, 0);  // auch das Stop wird verschlüsselt, sonst wäre es fälschbar
}

// Bittiefe für das nächste Paket: Obergrenze des Nutzers, aber nie mehr, als das Gerät gerade möchte.
static uint32_t current_bits(struct app *app) {
  const uint32_t device = atomic_load(&app->device_bits);
  return device < app->max_bits ? device : app->max_bits;
}

// Float (-1..1) in das Protokollformat, Little Endian. 16 Bit mit TPDF-Dither: Statt verzerrender
// Rundungsfehler bleibt ein gleichmäßiges, sehr leises Rauschen (−96 dB). 24/32 Bit brauchen das nicht.
static void quantize(struct app *app, const float *in, uint32_t count, uint32_t bits, uint8_t *out) {
  for (uint32_t i = 0; i < count; i++) {
    double x = in[i];
    if (x > 1.0) x = 1.0;
    else if (x < -1.0) x = -1.0;
    if (bits == 16) {
      // Zwei gleichverteilte Zufallszahlen (xorshift) ergeben eine Dreiecksverteilung von ±1 LSB.
      uint32_t r = app->dither_state;
      r ^= r << 13; r ^= r >> 17; r ^= r << 5;
      const double a = (double)(r & 0xFFFF) / 65536.0;
      const double b = (double)(r >> 16) / 65536.0;
      app->dither_state = r;
      long value = lrint(x * 32767.0 + (a - b));
      if (value > 32767) value = 32767;
      else if (value < -32768) value = -32768;
      const int16_t sample = (int16_t)value;
      memcpy(out, &sample, 2);
      out += 2;
    } else if (bits == 24) {
      long value = lrint(x * 8388607.0);
      out[0] = (uint8_t)value;
      out[1] = (uint8_t)(value >> 8);
      out[2] = (uint8_t)(value >> 16);
      out += 3;
    } else {
      const int32_t sample = (int32_t)llrint(x * 2147483647.0);
      memcpy(out, &sample, 4);
      out += 4;
    }
  }
}

static void timespec_add_ns(struct timespec *time, long ns) {
  time->tv_nsec += ns;
  while (time->tv_nsec >= 1000000000L) {
    time->tv_nsec -= 1000000000L;
    time->tv_sec += 1;
  }
}

// Nur digitale Stille? Geprüft wird vor quantize(), weil dessen Dither bei 16 Bit aus Stille Rauschen macht.
static bool is_silent(const float *in, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (fabsf(in[i]) > SILENCE_LEVEL) return false;
  }
  return true;
}

static void *sender_thread(void *userdata) {
  struct app *app = userdata;
  // Echtzeit-Vorrang, wenn das System ihn erlaubt: Sonst kann bei Last jedes Paket einige Millisekunden warten,
  // und genau das müsste der Puffer im Empfänger abfangen. Ohne Recht dazu läuft der Thread normal weiter.
  const struct sched_param priority = {.sched_priority = 20};
  pthread_setschedparam(pthread_self(), SCHED_FIFO, &priority);

  // Im Ring liegt immer Float-Stereo (8 Byte je Frame), umgewandelt wird erst je Paket in die gerade
  // gewünschte Bittiefe. So kann sie mitten im Stream wechseln, ohne PipeWire neu zu verbinden.
  const uint32_t frame_bytes = RING_FRAME_BYTES;
  uint8_t packet[sizeof(struct sky_header) + SKY_MAX_PAYLOAD];
  float samples[SKY_MAX_PAYLOAD / 4 * 2];
  float wide[SKY_MAX_PAYLOAD / 4 * 2 * 2];  // doppelt so viele Frames zum Halbieren der Rate
  static struct decimator decimator;
  uint32_t frame_index = 0;
  uint8_t last_format = SKY_FORMAT_S16;
  uint64_t silent_frames = 0;  // Länge der laufenden Stille in Frames der Senke
  bool paused = false;         // Stille dauert schon zu lange, es wird nichts gesendet

  while (!atomic_load(&app->stopping)) {
    // Warten, bis PipeWire Daten liefert. Ein festes Sendetakt-Raster würde jedes Paket im Schnitt um
    // einen halben Takt verzögern.
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    timespec_add_ns(&deadline, WAKE_TIMEOUT_NS);
    sem_clockwait(&app->data_ready, CLOCK_MONOTONIC, &deadline);

    for (int sent = 0; sent < MAX_CATCH_UP; sent++) {
      // Paketgröße je Paket neu: Das Gerät kann sie jederzeit ändern. Höchstens 2 Quanten, damit die
      // zusätzliche Wartezeit bei schwachem Funk nur ein Quantum (2,7 ms) beträgt.
      const uint32_t bits = current_bits(app);
      const uint32_t wire_frame_bytes = bits / 8 * SKY_CHANNELS;
      // Größtes Vielfaches von 32 Frames, das ins Paket passt: 352 bei 16, 224 bei 24, 160 bei 32 Bit.
      // (Vorher 64er-Schritte: 192 bei 24 Bit. Größere Pakete entlasten den Empfänger, wichtig bei Hi-Res.)
      const uint32_t max_frames = SKY_MAX_PAYLOAD / wire_frame_bytes / 32 * 32;
      uint32_t frames = SKY_FRAMES_PER_PACKET * atomic_load(&app->pack_multiplier);
      if (frames > max_frames) frames = max_frames;
      // Halbieren, wenn das Gerät weniger als die Senkenrate möchte (dynamische Rate, siehe decimate)
      const uint32_t max_rate = atomic_load(&app->device_max_rate);
      const bool halve = max_rate != 0 && app->rate > max_rate;
      const uint32_t rate_now = halve ? app->rate / 2 : app->rate;
      if (rate_now != atomic_load(&app->wire_rate)) {
        atomic_store(&app->wire_rate, rate_now);
        decimator.ready = false;  // Filter beim nächsten Halbieren frisch starten
        fprintf(stderr, "skyaudio-send: sende jetzt mit %u Hz\n", rate_now);
      }
      if (halve && !decimator.ready) decimator_init(&decimator);
      const uint32_t ring_frames = halve ? frames * 2 : frames;
      const uint32_t payload_bytes = ring_frames * frame_bytes;  // so viel wird aus dem Ring gelesen
      uint32_t read_index;
      int32_t available = spa_ringbuffer_get_read_index(&app->ring, &read_index);

      // Ist der Rückstand groß, ist etwas schiefgelaufen. Aufholen hilft nicht: Der Ton käme zu spät.
      if (available > (int32_t)(app->rate / 1000 * STALE_RING_MS * frame_bytes)) {
        const uint32_t drop = (available - payload_bytes) / frame_bytes * frame_bytes;
        read_index += drop;
        frame_index += drop / frame_bytes;
        available -= (int32_t)drop;
        spa_ringbuffer_read_update(&app->ring, read_index);
      }
      if (available < (int32_t)payload_bytes) break;

      last_format = bits == 32 ? SKY_FORMAT_S32 : (bits == 24 ? SKY_FORMAT_S24 : SKY_FORMAT_S16);
      const struct sky_header header = {SKY_MAGIC_AUDIO, SKY_VERSION, SKY_TYPE_AUDIO, last_format, SKY_CHANNELS,
                                        rate_now, app->sender_id, frame_index};
      memcpy(packet, &header, sizeof(header));
      if (halve) {
        spa_ringbuffer_read_data(&app->ring, app->ring_data, RING_BYTES, read_index & RING_MASK, wide, payload_bytes);
        decimate(&decimator, wide, frames, samples);
      } else {
        spa_ringbuffer_read_data(&app->ring, app->ring_data, RING_BYTES, read_index & RING_MASK, samples, payload_bytes);
      }
      spa_ringbuffer_read_update(&app->ring, read_index + payload_bytes);

      // PipeWire liefert auch ohne Musik ständig Stille. Würden wir sie weiter senden, käme der Empfänger nie in den
      // Ruhemodus und sein Akku wäre schnell leer. Der erste Ton danach geht sofort wieder raus.
      // Ausnahme: Nach "link down" hält der Dienst die Musik an. Nur gesendete Pakete bringen dann eine
      // Rückmeldung und damit "link up", also läuft die Stille weiter, bis das Gerät wieder antwortet.
      silent_frames = is_silent(samples, frames * SKY_CHANNELS) ? silent_frames + ring_frames : 0;
      const bool pause_now = silent_frames >= (uint64_t)SILENCE_BEFORE_PAUSE_SECONDS * app->rate &&
                             !atomic_load(&app->link_down);
      if (pause_now != paused) {
        paused = pause_now;
        fprintf(stderr, "skyaudio-send: %s\n", paused ? "Stille, Senden pausiert" : "sende wieder");
      }
      if (paused) {
        frame_index += frames;  // die Zeitachse läuft weiter
        continue;
      }

      quantize(app, samples, frames * SKY_CHANNELS, bits, packet + sizeof(header));
      frame_index += frames;

      send_packet(app, packet, frames * wire_frame_bytes);

      // Alle 2 s sagen, wer wir sind (verschlüsselt wie der Ton, also nicht fälschbar)
      if (now_ms() - app->last_hello_ms >= HELLO_INTERVAL_MS) {
        send_hello(app, frame_index);
        app->last_hello_ms = now_ms();
      }
    }
  }
  send_stop_packet(app, frame_index, last_format);
  return NULL;
}

// --- Nachforderung (SKYN): passende Pakete aus dem Verlauf erneut schicken ---
static void handle_nack(struct app *app, const uint8_t *data, size_t length, const struct sockaddr_in *from) {
  const uint8_t count = data[5];
  if (count == 0 || count > 8 || length < 12u + count * 8u) return;
  pthread_mutex_lock(&app->target_lock);
  if (app->has_target && from->sin_addr.s_addr == app->target.sin_addr.s_addr && app->history != NULL) {
    for (uint8_t r = 0; r < count; r++) {
      uint32_t start, frames;
      memcpy(&start, data + 12 + r * 8, 4);
      memcpy(&frames, data + 16 + r * 8, 4);
      // Jedes gespeicherte Paket, das sich mit der Lücke überschneidet (vorzeichenbehaftet wegen Überlauf).
      for (uint32_t i = 0; i < HISTORY_PACKETS; i++) {
        const struct sent_packet *slot = &app->history[i];
        if (slot->length == 0) continue;
        const int32_t begins = (int32_t)(slot->first_frame - start);
        const int32_t ends = (int32_t)(slot->first_frame + slot->frames - start);
        if (ends > 0 && begins < (int32_t)frames) {
          sendto(app->socket_fd, slot->data, slot->length, MSG_DONTWAIT, (struct sockaddr *)&app->target, sizeof(app->target));
          app->resent++;
        }
      }
    }
  }
  pthread_mutex_unlock(&app->target_lock);
}

// --- Rückmeldungen des Geräts (SKYF) ---
static void *feedback_thread(void *userdata) {
  struct app *app = userdata;
  // Kurzes Zeitlimit, damit der Thread das Beenden bemerkt.
  const struct timeval timeout = {.tv_sec = 0, .tv_usec = 200000};
  setsockopt(app->socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  uint8_t data[64];
  while (!atomic_load(&app->stopping)) {
    // Verbindungswächter (läuft mindestens alle 200 ms, dank Zeitlimit). Ausgelöst nur, wenn nach der letzten
    // Rückmeldung noch Ton rausging: Wer einfach nichts abspielt, bekommt kein "link down". Und nur, wenn das Gerät
    // beim Start dieses Tonstücks noch geantwortet hat; sonst schläft es nur und wird gleich vom Ton geweckt.
    const long long feedback_at = atomic_load(&app->last_feedback_ms);
    const bool answered_at_start = atomic_load(&app->audio_run_start_ms) - feedback_at < LINK_LOSS_MS;
    // Außerdem muss gerade noch gesendet werden: Nach einer Pause wegen Stille bleiben Rückmeldungen zu Recht aus.
    const long long audio_at = atomic_load(&app->last_audio_ms);
    const bool sending = now_ms() - audio_at < AUDIO_GAP_MS;
    if (!atomic_load(&app->link_down) && feedback_at > 0 && answered_at_start && sending && audio_at > feedback_at &&
        now_ms() - feedback_at > LINK_LOSS_MS) {
      atomic_store(&app->link_down, true);
      printf("link down\n");
      fflush(stdout);
    }

    struct sockaddr_in from;
    socklen_t from_length = sizeof(from);
    const ssize_t length = recvfrom(app->socket_fd, data, sizeof(data), 0, (struct sockaddr *)&from, &from_length);
    if (length < 12) continue;
    uint32_t magic, sender_id;
    memcpy(&magic, data, 4);
    memcpy(&sender_id, data + 8, 4);
    if (magic == SKY_MAGIC_CONTROL && sender_id == app->sender_id && data[5] == SKY_CONTROL_PAUSE) {
      // Empfänger: anderes Gerät hat Vorrang. Nur vom eigenen Ziel; der Dienst pausiert dann die Medien.
      pthread_mutex_lock(&app->target_lock);
      const bool from_target = app->has_target && from.sin_addr.s_addr == app->target.sin_addr.s_addr;
      pthread_mutex_unlock(&app->target_lock);
      static long long last_pause_ms = 0;  // der Empfänger schickt die Bitte dreifach
      if (from_target && now_ms() - last_pause_ms > 1000) {
        last_pause_ms = now_ms();
        printf("pause\n");
        fflush(stdout);
      }
      continue;
    }
    if (magic == SKY_MAGIC_NACK && sender_id == app->sender_id) {
      handle_nack(app, data, (size_t)length, &from);
      continue;
    }
    const uint8_t multiplier = data[5];
    if (magic != SKY_MAGIC_FEEDBACK || sender_id != app->sender_id || multiplier < 1 || multiplier > 2) continue;
    // Nur vom aktuellen Ziel annehmen; Fremde im Netz sollen die Paketgröße nicht verstellen.
    pthread_mutex_lock(&app->target_lock);
    const bool from_target = app->has_target && from.sin_addr.s_addr == app->target.sin_addr.s_addr;
    pthread_mutex_unlock(&app->target_lock);
    if (from_target) {
      atomic_store(&app->last_feedback_ms, now_ms());
      if (atomic_load(&app->link_down)) {
        atomic_store(&app->link_down, false);
        printf("link up\n");
        fflush(stdout);
      }
      atomic_store(&app->pack_multiplier, multiplier);
      // Höchste Bittiefe des Geräts (Byte 7). 0 = ältere Firmware ohne Angabe: dann bleibt es beim Start-Wert.
      const uint8_t bits = data[7];
      if (bits == 16 || bits == 24 || bits == 32) atomic_store(&app->device_bits, bits);
      // Höchste Rate (Byte 12–15, neuere Firmware). Ältere schicken nur 12 Byte: dann keine Begrenzung.
      if (length >= 16) {
        uint32_t max_rate;
        memcpy(&max_rate, data + 12, 4);
        if (max_rate == 0 || (max_rate >= 44100 && max_rate <= 192000)) atomic_store(&app->device_max_rate, max_rate);
      }
    }
  }
  return NULL;
}

// --- Befehle auf stdin ---
static bool set_target(struct app *app, const char *host) {
  struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(app->port)};
  const bool clear = host == NULL || strcmp(host, "-") == 0 || host[0] == 0;
  if (!clear && inet_pton(AF_INET, host, &address.sin_addr) != 1) {
    fprintf(stderr, "skyaudio-send: ungültige Adresse: %s\n", host);
    return false;
  }
  pthread_mutex_lock(&app->target_lock);
  if (clear) {
    app->has_target = false;
  } else {
    // Neues Ziel: Rückmeldungen des alten zählen nicht, der Wächter wartet auf das erste SKYF des neuen.
    if (!app->has_target || app->target.sin_addr.s_addr != address.sin_addr.s_addr) atomic_store(&app->last_feedback_ms, 0);
    app->target = address;
    app->has_target = true;
  }
  pthread_mutex_unlock(&app->target_lock);
  return true;
}

static void *stdin_thread(void *userdata) {
  struct app *app = userdata;
  char line[128];
  while (fgets(line, sizeof(line), stdin) != NULL) {
    line[strcspn(line, "\r\n")] = 0;
    if (strncmp(line, "host ", 5) == 0) {
      set_target(app, line + 5);
    } else if (strncmp(line, "key ", 4) == 0) {
      pthread_mutex_lock(&app->target_lock);
      set_key_locked(app, line + 4);
      pthread_mutex_unlock(&app->target_lock);
      OPENSSL_cleanse(line, sizeof(line));  // Passwort nicht im Speicher liegen lassen
    } else if (strncmp(line, "cipher ", 7) == 0) {
      // "cipher chacha20" (SKYX) oder "cipher aes-gcm" (SKYE). Neue Nonce-Sitzung, damit der Empfänger sauber zählt.
      pthread_mutex_lock(&app->target_lock);
      app->use_chacha = strcmp(line + 7, "chacha20") == 0;
      if (app->encrypt) new_nonce_session(app);
      pthread_mutex_unlock(&app->target_lock);
      fprintf(stderr, "skyaudio-send: Verschlüsselung %s\n", app->use_chacha ? "ChaCha20-Poly1305" : "AES-256-GCM");
    } else if (strcmp(line, "quit") == 0) {
      break;
    }
  }
  // stdin zu heißt: Der Dienst, der uns gestartet hat, ist weg. Dann beenden wir uns auch.
  pw_main_loop_quit(app->loop);
  return NULL;
}

static void on_signal(void *userdata, int signal_number) {
  (void)signal_number;
  struct app *app = userdata;
  pw_main_loop_quit(app->loop);
}

static void usage(void) {
  fprintf(stderr, "Aufruf: skyaudio-send [--host IP] [--port N] [--rate 44100|48000|88200|96000] [--bits 16|24|32 (Obergrenze)] "
                  "[--name NODE] [--description TEXT]\n");
}

// Gerätekennung aus ~/.config/skyaudio/device-id lesen, beim ersten Mal zufällig anlegen. Name = SKYAUDIO_NAME
// oder der Rechnername. So erkennt der Empfänger den PC wieder und behält seine Lautstärke und seinen Vorrang.
static void load_identity(struct app *app) {
  const char *config = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  char dir[512], path[600];
  if (config != NULL && config[0] != 0) snprintf(dir, sizeof(dir), "%s/skyaudio", config);
  else snprintf(dir, sizeof(dir), "%s/.config/skyaudio", home != NULL ? home : "/tmp");
  snprintf(path, sizeof(path), "%s/device-id", dir);

  FILE *file = fopen(path, "r");
  unsigned long long id = 0;
  if (file != NULL) {
    if (fscanf(file, "%llx", &id) != 1) id = 0;
    fclose(file);
  }
  while (id == 0) {
    if (getrandom(&id, sizeof(id), 0) != sizeof(id)) id = ((unsigned long long)getpid() << 32) | (unsigned long long)time(NULL);
    mkdir(dir, 0700);
    file = fopen(path, "w");
    if (file != NULL) {
      fprintf(file, "%016llx\n", id);
      fclose(file);
    }
  }
  app->device_id = id;

  memset(app->device_name, 0, sizeof(app->device_name));
  const char *name = getenv("SKYAUDIO_NAME");
  if (name != NULL && name[0] != 0) memcpy(app->device_name, name, strnlen(name, sizeof(app->device_name)));  // ohne Null am Ende erlaubt
  else if (gethostname(app->device_name, sizeof(app->device_name) - 1) != 0) strcpy(app->device_name, "PC");
}

int main(int argc, char **argv) {
  static struct app app;
  const char *host = NULL;
  const char *node_name = "skyaudio_sink";
  const char *description = "SkyAudio (WLAN)";
  int bits = 16;

  app.rate = 48000;
  app.port = SKY_DEFAULT_PORT;
  for (int i = 1; i < argc; i++) {
    const bool has_value = i + 1 < argc;
    if (!strcmp(argv[i], "--host") && has_value) host = argv[++i];
    else if (!strcmp(argv[i], "--port") && has_value) app.port = (uint16_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--rate") && has_value) app.rate = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--bits") && has_value) bits = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--name") && has_value) node_name = argv[++i];
    else if (!strcmp(argv[i], "--description") && has_value) description = argv[++i];
    else { usage(); return 2; }
  }
  // Hi-Res bis 96 kHz: mehr schafft der ESP32-S3 neben Funk und Klangberechnung nicht (gemessen)
  const bool rate_ok = app.rate == 44100 || app.rate == 48000 || app.rate == 88200 || app.rate == 96000;
  if (!rate_ok || (bits != 16 && bits != 24 && bits != 32)) {
    usage();
    return 2;
  }
  app.max_bits = (uint32_t)bits;
  // Bis das Gerät sich meldet: 24 Bit. Das versteht auch ältere Firmware, 32 Bit erst nach der Rückmeldung.
  atomic_store(&app.device_bits, 24);
  atomic_store(&app.device_max_rate, 0);
  atomic_store(&app.wire_rate, app.rate);
  app.dither_state = 0x9E3779B9u;

  // Kennung darf nie 0 sein, das reserviert der Empfänger für "kein Sender".
  while (app.sender_id == 0) {
    if (getrandom(&app.sender_id, sizeof(app.sender_id), 0) != sizeof(app.sender_id)) app.sender_id = (uint32_t)getpid();
  }

  load_identity(&app);

  app.socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (app.socket_fd < 0) {
    perror("socket");
    return 1;
  }
  // Nur ein Wunsch ans Netz: Klappt es nicht, läuft der Ton trotzdem, nur eben ohne Vorrang.
  const int tos = TOS_AUDIO;
  setsockopt(app.socket_fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
  if (sem_init(&app.data_ready, 0, 0) != 0) {
    perror("sem_init");
    return 1;
  }
  pthread_mutex_init(&app.target_lock, NULL);
  app.cipher = EVP_CIPHER_CTX_new();
  if (app.cipher == NULL || EVP_EncryptInit_ex(app.cipher, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
      EVP_CIPHER_CTX_ctrl(app.cipher, EVP_CTRL_GCM_SET_IVLEN, SKY_NONCE_BYTES, NULL) != 1) {
    fprintf(stderr, "skyaudio-send: AES-GCM nicht verfügbar\n");
    return 1;
  }
  app.cipher_chacha = EVP_CIPHER_CTX_new();
  if (app.cipher_chacha == NULL || EVP_EncryptInit_ex(app.cipher_chacha, EVP_chacha20_poly1305(), NULL, NULL, NULL) != 1 ||
      EVP_CIPHER_CTX_ctrl(app.cipher_chacha, EVP_CTRL_AEAD_SET_IVLEN, SKY_NONCE_BYTES, NULL) != 1) {
    fprintf(stderr, "skyaudio-send: ChaCha20-Poly1305 nicht verfügbar\n");
    return 1;
  }
  const char *env_key = getenv("SKYAUDIO_KEY");
  if (env_key != NULL && !set_key_locked(&app, env_key)) return 2;
  if (host != NULL && !set_target(&app, host)) return 2;

  app.history = calloc(HISTORY_PACKETS, sizeof(*app.history));  // ~1,5 MB
  app.ring_data = calloc(RING_BYTES, 1);
  if (app.ring_data == NULL) return 1;
  spa_ringbuffer_init(&app.ring);

  pw_init(&argc, &argv);
  app.loop = pw_main_loop_new(NULL);
  if (app.loop == NULL) {
    fprintf(stderr, "skyaudio-send: PipeWire-Schleife konnte nicht angelegt werden\n");
    return 1;
  }
  pw_loop_add_signal(pw_main_loop_get_loop(app.loop), SIGINT, on_signal, &app);
  pw_loop_add_signal(pw_main_loop_get_loop(app.loop), SIGTERM, on_signal, &app);

  char rate_text[32];
  char latency_text[32];
  snprintf(rate_text, sizeof(rate_text), "1/%u", app.rate);
  // Kleines Quantum (~2,7 ms, passend zur Paketgröße) statt der üblichen 21 ms. Das kostet etwas CPU, gilt aber nur, solange die
  // Senke tatsächlich läuft: PipeWire nimmt immer den kleinsten Wunsch der aktiven Knoten.
  snprintf(latency_text, sizeof(latency_text), SKY_QUANTUM_TEXT "/%u", app.rate);

  struct pw_properties *props = pw_properties_new(
      PW_KEY_MEDIA_TYPE, "Audio",
      PW_KEY_MEDIA_CLASS, "Audio/Sink",
      PW_KEY_NODE_NAME, node_name,
      PW_KEY_NODE_DESCRIPTION, description,
      PW_KEY_NODE_LATENCY, latency_text,
      PW_KEY_NODE_RATE, rate_text,
      PW_KEY_NODE_VIRTUAL, "true",
      NULL);

  app.stream = pw_stream_new_simple(pw_main_loop_get_loop(app.loop), "skyaudio-send", props, &stream_events, &app);
  if (app.stream == NULL) {
    fprintf(stderr, "skyaudio-send: PipeWire-Stream konnte nicht angelegt werden\n");
    return 1;
  }

  uint8_t pod_buffer[1024];
  struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_buffer, sizeof(pod_buffer));
  struct spa_audio_info_raw info = {
      .format = SPA_AUDIO_FORMAT_F32_LE,  // volle Auflösung aus PipeWire, gekürzt wird erst beim Senden
      .rate = app.rate,
      .channels = SKY_CHANNELS,
      .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR},
  };
  const struct spa_pod *params[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};

  // Echtzeit-Callback, damit der Ton nicht an der Hauptschleife hängt.
  const int status = pw_stream_connect(app.stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                                       PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
                                       params, 1);
  if (status < 0) {
    fprintf(stderr, "skyaudio-send: Verbindung zu PipeWire fehlgeschlagen: %s\n", spa_strerror(status));
    return 1;
  }

  pthread_t sender;
  pthread_t input;
  pthread_t feedback;
  atomic_store(&app.pack_multiplier, 1);
  pthread_create(&sender, NULL, sender_thread, &app);
  pthread_create(&feedback, NULL, feedback_thread, &app);
  pthread_create(&input, NULL, stdin_thread, &app);
  pthread_detach(input);  // hängt in fgets; endet mit dem Prozess

  fprintf(stderr, "skyaudio-send: Senke \"%s\" aktiv, %u Hz, %d Bit\n", node_name, app.rate, bits);
  pw_main_loop_run(app.loop);

  // Geordnet beenden: Stop-Paket raus, damit der Empfänger sofort frei ist.
  atomic_store(&app.stopping, true);
  pthread_join(sender, NULL);
  pthread_join(feedback, NULL);
  pw_stream_destroy(app.stream);
  pw_main_loop_destroy(app.loop);
  pw_deinit();
  close(app.socket_fd);
  free(app.ring_data);
  return 0;
}
