using System.Net;
using System.Net.Sockets;
using NAudio.Wave;
using SkyAudio;
using Xunit;

namespace SkyAudio.Tests;

/// <summary>Senden, Verschlüsselung und Umwandlung (übernommen aus den Prüfmodi der früheren WinForms-Fassung).</summary>
public class CoreTests
{
    private static byte[] Hex(string text) => Convert.FromHexString(text);

    // NIST GCM Test Case 16 (AES-256, 96-Bit-IV, 20 Byte AAD wie unser Header): Chiffrat und Prüfsumme müssen Byte
    // für Byte stimmen, sonst passt die GCM-Umsetzung nicht zu OpenSSL (Linux) und mbedTLS (ESP32).
    [Fact]
    public void GcmMatchesNistVector()
    {
        var key = Hex("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
        var iv = Hex("cafebabefacedbaddecaf888");
        var plain = Hex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
        var aad = Hex("feedfacedeadbeeffeedfacedeadbeefabaddad2");
        var cipher = new byte[plain.Length];
        var tag = new byte[16];
        using (var sealer = new AesGcmSealer(key, iv))
        {
            sealer.Encrypt(iv, plain, 0, plain.Length, cipher, 0, aad, 0, aad.Length, tag, 0);
        }
        Assert.Equal("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
            Convert.ToHexString(cipher).ToLowerInvariant());
        Assert.Equal("76fc6ece0f4e1768cddf8853bb2d551b", Convert.ToHexString(tag).ToLowerInvariant());
    }

    // Dynamische Rate: Vorgabe des Empfängers begrenzt die Ausgaberate, Familie bleibt erhalten
    [Theory]
    [InlineData(96000, 48000, 48000)]
    [InlineData(88200, 48000, 44100)]
    [InlineData(96000, 96000, 96000)]
    [InlineData(96000, 0, 96000)]
    [InlineData(48000, 48000, 48000)]
    public void ConverterHonorsDeviceMaxRate(int input, int maxRate, int expected)
    {
        var converter = new AudioConverter(WaveFormat.CreateIeeeFloatWaveFormat(input, 2), maxRate);
        Assert.Equal(expected, converter.OutputRate);
    }

    // SKYX: Paket wie es der ESP bekommt (Header = AAD mit Kennung SKYX, Nonce, Chiffrat, Prüfsumme) und mit
    // dem Standardverfahren wieder zu öffnen. Der Schlüssel kommt aus dem eigenen Salt, nicht aus dem AES-Salt.
    [Fact]
    public void ChaChaPacketOpensWithStandardChaCha20Poly1305()
    {
        if (!ChaChaSealer.IsSupported) return;  // ältere Windows-Versionen: die App nimmt dann AES-GCM
        var packet = new byte[20 + 64];
        BitConverter.TryWriteBytes(packet.AsSpan(0, 4), 0x41594B53u); // "SKYA"
        for (int i = 20; i < packet.Length; i++) packet[i] = (byte)i;
        var output = new byte[packet.Length + 28];
        int length;
        using (var sealer = new ChaChaSealer("geheimes-passwort")) length = sealer.Seal(packet, packet.Length, output);
        Assert.Equal(packet.Length + 28, length);
        Assert.Equal(0x58594B53u, BitConverter.ToUInt32(output, 0));
        Assert.NotEqual(AesGcmSealer.DeriveKey("geheimes-passwort"), ChaChaSealer.DeriveKey("geheimes-passwort"));

        var plain = new byte[64];
        using var cipher = new System.Security.Cryptography.ChaCha20Poly1305(ChaChaSealer.DeriveKey("geheimes-passwort"));
        cipher.Decrypt(output.AsSpan(20, 12), output.AsSpan(32, 64), output.AsSpan(96, 16), plain, output.AsSpan(0, 20));
        Assert.Equal(packet.AsSpan(20).ToArray(), plain);
    }

    // Typische Formate von Windows-Audiogeräten: Rate, Pegel und Länge nach der Umwandlung.
    [Theory]
    [InlineData(48000, 32, true, 2, 48000)]
    [InlineData(44100, 32, true, 2, 44100)]
    [InlineData(96000, 32, true, 2, 96000)]   // Hi-Res: unverändert
    [InlineData(88200, 24, false, 2, 88200)]
    [InlineData(192000, 32, true, 2, 96000)]  // darüber: auf 96 kHz herunter
    [InlineData(176400, 24, false, 2, 88200)]
    [InlineData(48000, 16, false, 2, 48000)]
    [InlineData(48000, 32, true, 6, 48000)]
    public void ConverterKeepsLevelAndLength(int rate, int bits, bool isFloat, int channels, int expectedRate)
    {
        var format = isFloat ? WaveFormat.CreateIeeeFloatWaveFormat(rate, channels) : new WaveFormat(rate, bits, channels);
        var converter = new AudioConverter(format);
        int blockFrames = rate / 100;
        var input = new byte[blockFrames * format.BlockAlign];
        byte[] converted = null;
        long outBytes = 0;
        double energy = 0;
        long energyFrames = 0;
        for (int done = 0; done < rate; done += blockFrames)
        {
            for (int f = 0; f < blockFrames; f++)
            {
                double sample = 0.5 * Math.Sin(2 * Math.PI * 1000 * (done + f) / rate);
                // Nur vorne links und rechts belegen: Die Mehrkanal-Mischung wird 0,5-fach erwartet
                for (int c = 0; c < Math.Min(2, channels); c++) WriteSample(input, (f * channels + c) * (bits / 8), sample, bits, isFloat);
            }
            int bytes = converter.Convert(input, input.Length, ref converted);
            outBytes += bytes;
            for (int i = 0; i + 3 < bytes; i += 4)
            {
                double left = BitConverter.ToInt16(converted, i) / 32768.0;
                energy += left * left;
                energyFrames++;
            }
        }
        double rms = Math.Sqrt(energy / Math.Max(1, energyFrames));
        double expectedRms = (channels > 2 ? 0.25 : 0.5) / Math.Sqrt(2);
        Assert.Equal(expectedRate, converter.OutputRate);
        Assert.InRange(20 * Math.Log10(Math.Max(rms, 1e-9) / expectedRms), -0.5, 0.5);
        Assert.InRange(outBytes / 4.0 / converter.OutputRate, 0.97, 1.03);
    }

    private static void WriteSample(byte[] buffer, int offset, double value, int bits, bool isFloat)
    {
        if (isFloat)
        {
            BitConverter.GetBytes((float)value).CopyTo(buffer, offset);
            return;
        }
        long scaled = (long)(value * ((1L << (bits - 1)) - 1));
        for (int b = 0; b < bits / 8; b++) buffer[offset + b] = (byte)(scaled >> (8 * b));
    }

    // Verbindungswächter: Schein-Empfänger antwortet 1 s mit SKYF und schweigt dann; erwartet genau ein LinkLost
    // etwa 4-6 s nach dem Start (1 s Antworten + 4 s Schweigen + bis 200 ms Prüfabstand).
    [Fact]
    public void LinkLossIsReportedOnce()
    {
        using var receiver = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0));
        using var tone = new ToneSender();
        int port = ((IPEndPoint)receiver.Client.LocalEndPoint).Port;
        var clock = System.Diagnostics.Stopwatch.StartNew();
        int lost = 0;
        long lostAt = -1;
        tone.LinkLost += () => { Interlocked.Increment(ref lost); lostAt = clock.ElapsedMilliseconds; };
        tone.SetTarget(IPAddress.Loopback, port);
        tone.Start("");

        receiver.Client.ReceiveTimeout = 200;
        long lastReply = -1000;
        while (clock.ElapsedMilliseconds < 1000)
        {
            IPEndPoint from = null;
            byte[] data;
            try { data = receiver.Receive(ref from); } catch (SocketException) { continue; }
            if (data.Length < 16 || clock.ElapsedMilliseconds - lastReply < 300) continue;
            lastReply = clock.ElapsedMilliseconds;
            // SKYF: Kennung, Version 1, Faktor 1, Funk 0, 16 Bit, Sender-ID aus dem Audio-Header (Byte 12)
            var reply = new byte[12];
            BitConverter.GetBytes(0x46594B53u).CopyTo(reply, 0);
            reply[4] = 1; reply[5] = 1; reply[6] = 0; reply[7] = 16;
            Array.Copy(data, 12, reply, 8, 4);
            receiver.Send(reply, reply.Length, from);
        }
        Thread.Sleep(6000);
        tone.Stop();
        Assert.Equal(1, lost);
        Assert.InRange(lostAt, 4500, 6500);
    }

    // Gegen den echten Empfänger-Kern (tools/sim_receiver), nur wenn tools/test.sh ihn gestartet hat.
    // Die Auswertung (Pegel, Tonhöhe, keine Aussetzer, Verschlüsselung) macht das Skript anhand der Simulator-Ausgabe.
    [Fact]
    public void StreamsToSimulator()
    {
        var portText = Environment.GetEnvironmentVariable("SKYAUDIO_SIM_PORT");
        if (string.IsNullOrEmpty(portText)) return; // ohne Simulator nichts zu prüfen
        int port = int.Parse(portText);

        var found = Discovery.Search(new[] { IPAddress.Loopback }, port, 800, scanSubnets: false);
        Assert.Single(found);

        using var tone = new ToneSender();
        tone.SetKey(Environment.GetEnvironmentVariable("SKYAUDIO_SIM_KEY") ?? "");
        tone.SetTarget(IPAddress.Loopback, port);
        tone.Start("");
        Thread.Sleep(8000);
        long sent = tone.PacketsSent;
        tone.Stop();
        Assert.InRange(sent, 2800, 3400); // 8 s bei 400 Paketen pro Sekunde, Faktor 1
    }
}
