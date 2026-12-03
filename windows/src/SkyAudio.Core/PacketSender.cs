using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Threading;

namespace SkyAudio
{
    /// <summary>
    /// Schickt PCM-Daten im SkyAudio-Protokoll (siehe docs/PROTOKOLL.md) gleichmäßig per UDP.
    /// Audio kommt von WASAPI schubweise. Ein eigener Thread wird von jedem Schub sofort geweckt, damit
    /// keine Wartezeit dazukommt, und schickt höchstens wenige Pakete am Stück, weil große Bursts im WLAN
    /// zu Verlusten führen.
    /// </summary>
    public sealed class PacketSender : IDisposable
    {
        public const int DefaultPort = 7355;
        private const uint MagicAudio = 0x41594B53; // "SKYA"
        private const byte ProtocolVersion = 1;
        private const byte TypeAudio = 0;
        private const byte TypeStop = 1;
        private const byte TypeHello = 2;          // Gerätekennung + Name (Lautstärke und Vorrang je Gerät am Empfänger)
        private const uint MagicControl = 0x43594B53; // "SKYC": Empfänger bittet um Pause, ein anderes Gerät hat Vorrang
        private const byte ControlPause = 1;
        private const int NameBytes = 32;
        private const long HelloIntervalMs = 2000;
        private const byte FormatS16 = 0, FormatS24 = 1, FormatS32 = 2;
        private const int HeaderBytes = 20;
        private const int FramesPerPacket = 120;
        private const int MaxPayloadBytes = 1440;   // passt samt Kopf und Verschlüsselung ohne Fragmente ins WLAN
        private const int MaxCatchUpPackets = 4;
        private const int StaleSamples = 9600 * 2;  // ab 200 ms Rückstand lieber verwerfen
        // Normale Warteschlange. Die Voice-Warteschlange (0xC0) brachte am Router des Nutzers Ping-Spitzen von
        // 350 ms und Paketverluste, weil Voice-Pakete einzeln statt gebündelt gefunkt werden.
        private const int TosAudio = 0x00;
        private const uint MagicFeedback = 0x46594B53; // "SKYF": Gerät meldet den Paketfaktor
        private const int MaxPack = 2;
        private const uint MagicNack = 0x4E594B53; // "SKYN": Gerät fordert fehlende Pakete nach
        private const int HistoryPackets = 512;     // ~1,5 s gesendete Pakete für Nachforderungen

        // Verlauf der gesendeten Pakete (fertig verschlüsselt), damit fehlende exakt erneut rausgehen.
        private sealed class SentPacket { public uint FirstFrame; public int Frames; public int Length; public byte[] Data = new byte[1500]; }
        private readonly SentPacket[] _history = new SentPacket[HistoryPackets];
        private int _historyNext;

        // Sofort an einen freien Port gebunden: Der Rückmelde-Thread liest schon, bevor das erste Paket rausgeht, und
        // .NET 8 wirft bei Receive auf einem ungebundenen Socket (InvalidOperationException) statt zu warten.
        private readonly UdpClient _udp = new UdpClient(new IPEndPoint(IPAddress.Any, 0));
        private readonly object _lock = new object();
        private readonly AutoResetEvent _dataReady = new AutoResetEvent(false);
        // Float-Stereo, verschachtelt. Umgewandelt wird erst je Paket in die gerade gewünschte Bittiefe.
        private readonly float[] _ring = new float[1 << 17];
        private int _ringRead;   // in Samples (nicht Frames)
        private int _ringFill;
        private uint _dither = 0x9E3779B9;
        private byte _lastFormat = FormatS16;

        private readonly uint _senderId;
        private volatile int _sampleRate;  // änderbar: dynamische Rate (SetSampleRate)
        private uint _frameIndex;
        private IPEndPoint _target;
        private IPacketSealer _sealer;             // null = unverschlüsselt
        private string _passphrase = "";
        private bool _useChaCha;                   // SKYX statt SKYE (Empfänger meldet "chacha20")
        private readonly byte[] _sealed = new byte[HeaderBytes + MaxPayloadBytes + AesGcmSealer.Overhead];
        // Bittiefe laut Gerät (SKYF): sinkt bei schwachem Funk. Bis zur ersten Meldung 24 Bit, das kann jede Firmware.
        private volatile int _deviceBits = 24;
        /// <summary>Obergrenze der Bittiefe (16, 24 oder 32); weniger geht immer, wenn das Gerät es verlangt.</summary>
        public int MaxBits { get; set; } = 32;
        // Paketfaktor laut Gerät: 2 = zwei Blöcke je Paket, halb so viele Funkübertragungen bei schwachem Signal.
        private volatile int _packMultiplier = 1;
        private Thread _feedbackThread;
        private Thread _thread;
        private volatile bool _running;

        public long PacketsSent { get; private set; }

        // Verbindungswächter: Das Gerät schickt jede Sekunde ein SKYF. Bleibt es LinkLossMs lang aus, obwohl Ton
        // rausgeht, ist die Funkverbindung weg (außer Reichweite, Akku leer). Dann einmal LinkLost (aus dem
        // Rückmelde-Thread). WASAPI liefert bei Stille nichts, also löst bloßes Nichtabspielen nichts aus.
        private const long LinkLossMs = 4000;
        private readonly Stopwatch _clock = Stopwatch.StartNew();
        private long _lastAudioMs;     // Interlocked: Sende- und Rückmelde-Thread
        // Beginn des laufenden Tonstücks (nach mehr als AudioGapMs ohne Ton). War das Gerät da schon still, schläft
        // es (Akku-Tiefschlaf): kein Verbindungsverlust, nicht pausieren, sonst schläft es nach dem Aufwachen wieder.
        private long _audioRunStartMs;
        private const long AudioGapMs = 1000;
        private long _lastFeedbackMs;  // 0 = vom aktuellen Ziel noch keine Rückmeldung
        /// <summary>Gerät antwortet seit 4 s nicht mehr, obwohl Ton gesendet wird. Nicht im UI-Thread.</summary>
        public event Action LinkLost;
        /// <summary>Empfänger bittet um Pause (anderes Gerät hat Vorrang, Einstellung "pausieren"). Nicht im UI-Thread.</summary>
        public event Action PauseRequested;

        private ulong _deviceId;
        private byte[] _deviceName = new byte[NameBytes];
        private long _lastHelloMs = -HelloIntervalMs;
        private long _lastPauseMs = -10000;

        /// <summary>Gleichbleibende Gerätekennung und Name fürs Hello; ohne (0) schickt der Sender keins.</summary>
        public void SetIdentity(ulong deviceId, string name)
        {
            _deviceId = deviceId;
            var bytes = System.Text.Encoding.UTF8.GetBytes(name ?? "");
            // Höchstens 32 Byte, ohne ein Zeichen mittendrin abzuschneiden
            int cut = (name ?? "").Length;
            while (bytes.Length > NameBytes && cut > 0) bytes = System.Text.Encoding.UTF8.GetBytes(name.Substring(0, --cut));
            var padded = new byte[NameBytes];
            Array.Copy(bytes, padded, bytes.Length);
            _deviceName = padded;
        }

        /// <summary>Höchste Rate laut Empfänger (SKYF Byte 12–15, neuere Firmware); 0 = keine Angabe.</summary>
        public int DeviceMaxRate => _deviceMaxRate;
        private volatile int _deviceMaxRate;

        /// <summary>Ab dem nächsten Paket mit dieser Rate senden (der Empfänger beginnt dann neu).</summary>
        public void SetSampleRate(int sampleRate) => _sampleRate = sampleRate;

        public PacketSender(int sampleRate)
        {
            _sampleRate = sampleRate;
            var random = new Random();
            // 0 ist für den Empfänger "kein Sender".
            _senderId = (uint)random.Next(1, int.MaxValue);
            try
            {
                _udp.Client.SetSocketOption(SocketOptionLevel.IP, SocketOptionName.TypeOfService, TosAudio);
            }
            catch (SocketException)
            {
                // Windows ignoriert oder verbietet das je nach Richtlinie. Der Ton läuft auch ohne Vorrang.
            }
        }

        public void SetTarget(IPAddress address, int port = DefaultPort)
        {
            lock (_lock)
            {
                var next = address == null ? null : new IPEndPoint(address, port);
                // Neues Ziel: Rückmeldungen des alten zählen nicht, der Wächter wartet auf das erste SKYF des neuen.
                if (next != null && (_target == null || !_target.Equals(next))) Interlocked.Exchange(ref _lastFeedbackMs, 0);
                _target = next;
            }
        }

        /// <summary>Audio-Passwort setzen; leer = unverschlüsselt. Gilt ab dem nächsten Paket.</summary>
        public void SetKey(string passphrase)
        {
            _passphrase = passphrase ?? "";
            RebuildSealer();
        }

        /// <summary>ChaCha20-Poly1305 (SKYX) statt AES-GCM; fällt auf AES-GCM zurück, wenn Windows es nicht kann.</summary>
        public void SetCipher(bool chacha)
        {
            bool wanted = chacha && ChaChaSealer.IsSupported;
            if (wanted == _useChaCha) return;
            _useChaCha = wanted;
            RebuildSealer();
        }

        /// <summary>Verfahren, das gerade verwendet wird (für die Anzeige).</summary>
        public string CipherName => _sealer == null ? "aus" : (_useChaCha ? "ChaCha20-Poly1305" : "AES-256-GCM");

        private void RebuildSealer()
        {
            IPacketSealer sealer = string.IsNullOrEmpty(_passphrase) ? null
                : _useChaCha ? new ChaChaSealer(_passphrase) : new AesGcmSealer(_passphrase);
            IPacketSealer old;
            lock (_lock) { old = _sealer; _sealer = sealer; }
            old?.Dispose();
        }

        public void Start()
        {
            _running = true;
            _thread = new Thread(SendLoop) { IsBackground = true, Name = "SkyAudio-Senden", Priority = ThreadPriority.AboveNormal };
            _thread.Start();
            _feedbackThread = new Thread(FeedbackLoop) { IsBackground = true, Name = "SkyAudio-Rückmeldung" };
            _feedbackThread.Start();
        }

        // Rückmeldungen (SKYF) auf demselben Socket. Nur vom aktuellen Ziel und nur für unsere Kennung.
        private void FeedbackLoop()
        {
            _udp.Client.ReceiveTimeout = 200;
            bool linkDown = false;
            while (_running)
            {
                // Mindestens alle 200 ms (Zeitlimit von Receive). Nur wenn nach der letzten Rückmeldung noch Ton rausging.
                long feedbackAt = Interlocked.Read(ref _lastFeedbackMs);
                bool answeredAtStart = Interlocked.Read(ref _audioRunStartMs) - feedbackAt < LinkLossMs;
                if (!linkDown && feedbackAt > 0 && answeredAtStart && Interlocked.Read(ref _lastAudioMs) > feedbackAt &&
                    _clock.ElapsedMilliseconds - feedbackAt > LinkLossMs)
                {
                    linkDown = true;
                    try { LinkLost?.Invoke(); } catch (Exception) { /* Fehler im Empfänger dürfen den Thread nicht beenden */ }
                }

                IPEndPoint from = null;
                byte[] data;
                try
                {
                    data = _udp.Receive(ref from);
                }
                catch (SocketException)
                {
                    continue; // Zeitlimit oder Netz weg
                }
                catch (ObjectDisposedException)
                {
                    return;
                }
                if (data.Length < 12 || BitConverter.ToUInt32(data, 8) != _senderId) continue;
                uint magic = BitConverter.ToUInt32(data, 0);
                if (magic == MagicControl && data[5] == ControlPause)
                {
                    // Der Empfänger schickt die Bitte dreifach; einmal reagieren genügt
                    if (_clock.ElapsedMilliseconds - _lastPauseMs > 1000)
                    {
                        _lastPauseMs = _clock.ElapsedMilliseconds;
                        try { PauseRequested?.Invoke(); } catch (Exception) { /* darf den Thread nicht beenden */ }
                    }
                    continue;
                }
                if (magic == MagicNack)
                {
                    HandleNack(data, from);
                    continue;
                }
                if (magic != MagicFeedback) continue;
                IPEndPoint target;
                lock (_lock) { target = _target; }
                if (target == null || !from.Address.Equals(target.Address)) continue;
                Interlocked.Exchange(ref _lastFeedbackMs, Math.Max(1, _clock.ElapsedMilliseconds));
                linkDown = false;
                int multiplier = data[5];
                if (multiplier >= 1 && multiplier <= MaxPack) _packMultiplier = multiplier;
                int bits = data[7]; // 0 = ältere Firmware ohne Angabe
                if (bits == 16 || bits == 24 || bits == 32) _deviceBits = bits;
                // Höchste Rate (ältere Firmware schickt nur 12 Byte: dann keine Grenze)
                if (data.Length >= 16)
                {
                    int maxRate = (int)BitConverter.ToUInt32(data, 12);
                    if (maxRate == 0 || (maxRate >= 44100 && maxRate <= 192000)) _deviceMaxRate = maxRate;
                }
            }
        }

        // Audiopaket für Nachforderungen aufheben. plain = Klartext (für Position und Format), wire = gesendete Bytes.
        private void Remember(byte[] plain, byte[] wire, int length)
        {
            if (plain[5] != TypeAudio || length > 1500) return;
            int bytesPerSample = plain[6] == FormatS32 ? 4 : (plain[6] == FormatS24 ? 3 : 2);
            int payload = plain == wire ? length - HeaderBytes : length - HeaderBytes - AesGcmSealer.Overhead;
            lock (_history)
            {
                var slot = _history[_historyNext] ?? (_history[_historyNext] = new SentPacket());
                _historyNext = (_historyNext + 1) % HistoryPackets;
                slot.FirstFrame = BitConverter.ToUInt32(plain, 16);
                slot.Frames = payload / (bytesPerSample * 2);
                slot.Length = length;
                Buffer.BlockCopy(wire, 0, slot.Data, 0, length);
            }
        }

        // SKYN: alle gespeicherten Pakete, die sich mit einer gemeldeten Lücke überschneiden, erneut schicken.
        private void HandleNack(byte[] data, IPEndPoint from)
        {
            int count = data[5];
            if (count < 1 || count > 8 || data.Length < 12 + count * 8) return;
            IPEndPoint target;
            lock (_lock) { target = _target; }
            if (target == null || !from.Address.Equals(target.Address)) return;
            lock (_history)
            {
                for (int r = 0; r < count; r++)
                {
                    uint start = BitConverter.ToUInt32(data, 12 + r * 8);
                    int frames = (int)BitConverter.ToUInt32(data, 16 + r * 8);
                    foreach (var slot in _history)
                    {
                        if (slot == null) continue;
                        int begins = (int)(slot.FirstFrame - start);           // vorzeichenbehaftet wegen Überlauf
                        int ends = (int)(slot.FirstFrame + (uint)slot.Frames - start);
                        if (ends > 0 && begins < frames)
                        {
                            try { _udp.Send(slot.Data, slot.Length, target); } catch (SocketException) { }
                        }
                    }
                }
            }
        }

        /// <summary>Übernimmt 16-Bit-Stereo-Daten (Testton). Läuft im Audio-Thread, blockiert also nicht.</summary>
        public void Write(byte[] data, int count)
        {
            var samples = new float[count / 2];
            for (int i = 0; i < samples.Length; i++) samples[i] = BitConverter.ToInt16(data, i * 2) / 32768f;
            WriteSamples(samples, samples.Length);
        }

        /// <summary>Übernimmt Float-Stereo (verschachtelt, count Samples) in voller Auflösung.</summary>
        public void WriteSamples(float[] samples, int count)
        {
            lock (_lock)
            {
                if (count > _ring.Length - _ringFill) return; // Überlauf: lieber verwerfen als den Ton aufhalten
                int writeIndex = (_ringRead + _ringFill) % _ring.Length;
                int first = Math.Min(count, _ring.Length - writeIndex);
                Array.Copy(samples, 0, _ring, writeIndex, first);
                Array.Copy(samples, first, _ring, 0, count - first);
                _ringFill += count;
            }
            _dataReady.Set();
        }

        private void SendLoop()
        {
            // Windows-Timer lösen sonst nur alle ~15 ms auf; für den Takt von 2,5 ms ist das zu grob.
            NativeMethods.timeBeginPeriod(1);
            try
            {
                byte[] packet = new byte[HeaderBytes + MaxPayloadBytes];

                while (_running)
                {
                    // Neue Daten wecken sofort. Die 1 ms holt einen Rückstand nach, der über MaxCatchUpPackets lag.
                    _dataReady.WaitOne(1);

                    for (int sent = 0; sent < MaxCatchUpPackets; sent++)
                    {
                        int length = TakePacket(packet);
                        if (length == 0) break;
                        Send(packet, length);
                        // Alle 2 s sagen, wer wir sind (verschlüsselt wie der Ton; ältere Firmware ignoriert es)
                        if (_deviceId != 0 && _clock.ElapsedMilliseconds - _lastHelloMs >= HelloIntervalMs)
                        {
                            _lastHelloMs = _clock.ElapsedMilliseconds;
                            SendHello();
                        }
                    }
                }
                SendStop();
            }
            finally
            {
                NativeMethods.timeEndPeriod(1);
            }
        }

        // Liefert die Paketlänge oder 0, wenn noch nicht genug Daten da sind.
        private int TakePacket(byte[] packet)
        {
            int bits = Math.Min(_deviceBits, MaxBits);
            int sampleBytes = bits / 8;
            // Höchstens so viele 120er-Blöcke, wie ins Paket passen: 240 Frames bei 16/24 Bit, 120 bei 32 Bit.
            int maxFrames = MaxPayloadBytes / (sampleBytes * 2) / FramesPerPacket * FramesPerPacket;
            int frames = Math.Min(FramesPerPacket * _packMultiplier, maxFrames);
            int samples = frames * 2;
            lock (_lock)
            {
                if (_ringFill > StaleSamples)
                {
                    int drop = (_ringFill - samples) / 2 * 2;
                    _ringRead = (_ringRead + drop) % _ring.Length;
                    _ringFill -= drop;
                    _frameIndex += (uint)(drop / 2);
                }
                if (_ringFill < samples) return 0;

                _lastFormat = bits == 32 ? FormatS32 : (bits == 24 ? FormatS24 : FormatS16);
                WriteHeader(packet, TypeAudio, _frameIndex, _lastFormat);
                int at = HeaderBytes;
                for (int i = 0; i < samples; i++)
                {
                    at = Quantize(_ring[(_ringRead + i) % _ring.Length], bits, packet, at);
                }
                _ringRead = (_ringRead + samples) % _ring.Length;
                _ringFill -= samples;
                _frameIndex += (uint)frames;
                return at;
            }
        }

        // Float in das Protokollformat, Little Endian. 16 Bit mit TPDF-Dither (±1 LSB Dreieck): statt
        // Verzerrung durch Rundung ein gleichmäßiges Rauschen bei −96 dB. 24/32 Bit brauchen kein Dither.
        private int Quantize(float value, int bits, byte[] output, int at)
        {
            double x = value > 1f ? 1.0 : (value < -1f ? -1.0 : value);
            if (bits == 16)
            {
                uint r = _dither;
                r ^= r << 13; r ^= r >> 17; r ^= r << 5;
                _dither = r;
                double dither = (r & 0xFFFF) / 65536.0 - (r >> 16) / 65536.0;
                int sample = (int)Math.Round(x * 32767.0 + dither);
                if (sample > 32767) sample = 32767; else if (sample < -32768) sample = -32768;
                output[at] = (byte)sample;
                output[at + 1] = (byte)(sample >> 8);
                return at + 2;
            }
            if (bits == 24)
            {
                int sample = (int)Math.Round(x * 8388607.0);
                output[at] = (byte)sample;
                output[at + 1] = (byte)(sample >> 8);
                output[at + 2] = (byte)(sample >> 16);
                return at + 3;
            }
            int full = (int)Math.Max(int.MinValue + 1.0, Math.Min(int.MaxValue, Math.Round(x * 2147483647.0)));
            WriteUInt32(output, at, (uint)full);
            return at + 4;
        }

        private void WriteHeader(byte[] packet, byte type, uint frameIndex, byte format)
        {
            WriteUInt32(packet, 0, MagicAudio);
            packet[4] = ProtocolVersion;
            packet[5] = type;
            packet[6] = format;
            packet[7] = 2;
            WriteUInt32(packet, 8, (uint)_sampleRate);
            WriteUInt32(packet, 12, _senderId);
            WriteUInt32(packet, 16, frameIndex);
        }

        // Ausdrücklich Little Endian, unabhängig von der Plattform.
        private static void WriteUInt32(byte[] buffer, int offset, uint value)
        {
            buffer[offset] = (byte)value;
            buffer[offset + 1] = (byte)(value >> 8);
            buffer[offset + 2] = (byte)(value >> 16);
            buffer[offset + 3] = (byte)(value >> 24);
        }

        private void Send(byte[] packet, int length)
        {
            IPEndPoint target;
            byte[] data = packet;
            lock (_lock)
            {
                target = _target;
                // Unter der Sperre, damit SetKey den Sealer nicht mitten im Paket austauscht.
                if (target != null && _sealer != null)
                {
                    length = _sealer.Seal(packet, length, _sealed);
                    data = _sealed;
                }
            }
            if (target == null) return;
            try
            {
                _udp.Send(data, length, target);
                PacketsSent++;
                if (packet[5] == TypeAudio)
                {
                    long sentAt = _clock.ElapsedMilliseconds;
                    if (sentAt - Interlocked.Read(ref _lastAudioMs) > AudioGapMs) Interlocked.Exchange(ref _audioRunStartMs, sentAt);
                    Interlocked.Exchange(ref _lastAudioMs, sentAt);
                }
                Remember(packet, data, length);
            }
            catch (SocketException)
            {
                // Netz gerade weg (z. B. WLAN-Wechsel): Der Ton läuft weiter ins Leere, bis es wiederkommt.
            }
        }

        private void SendHello()
        {
            var packet = new byte[HeaderBytes + 8 + NameBytes];
            WriteHeader(packet, TypeHello, _frameIndex, _lastFormat);
            BitConverter.GetBytes(_deviceId).CopyTo(packet, HeaderBytes); // Little Endian wie alle Windows-Rechner
            Array.Copy(_deviceName, 0, packet, HeaderBytes + 8, NameBytes);
            Send(packet, packet.Length);
        }

        private void SendStop()
        {
            var packet = new byte[HeaderBytes];
            WriteHeader(packet, TypeStop, _frameIndex, _lastFormat);
            Send(packet, packet.Length);
        }

        public void Dispose()
        {
            _running = false;
            _thread?.Join(500);
            _udp.Close();
        }
    }
}
