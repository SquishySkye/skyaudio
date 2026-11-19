using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net;
using System.Reflection;
using System.Threading;
using System.Windows.Forms;

namespace SkyAudio
{
    internal static class Program
    {
        [STAThread]
        private static int Main(string[] args)
        {
            // Muss vor dem ersten Zugriff auf NAudio stehen.
            AppDomain.CurrentDomain.AssemblyResolve += ResolveEmbeddedAssembly;

            if (args.Length > 0 && args[0].StartsWith("--test")) return RunTest(args);

            // Nur eine Instanz: Zwei Sender würden sich am Empfänger nur gegenseitig aussperren.
            using (var instance = new Mutex(true, "SkyAudioSenderInstance", out bool isFirst))
            {
                if (!isFirst) return 0;
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Application.Run(new MainForm(args.Contains("--minimized")));
            }
            return 0;
        }

        // NAudio liegt eingebettet in der .exe (siehe .csproj), damit eine einzige Datei reicht.
        private static Assembly ResolveEmbeddedAssembly(object sender, ResolveEventArgs args)
        {
            string name = new AssemblyName(args.Name).Name + ".dll";
            using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("embedded." + name))
            {
                if (stream == null) return null;
                using (var memory = new MemoryStream())
                {
                    stream.CopyTo(memory);
                    return Assembly.Load(memory.ToArray());
                }
            }
        }

        /// <summary>
        /// Prüfmodi ohne Oberfläche, für die Tests gegen den Simulator (tools/test_windows_sender.sh):
        ///   --test-tone HOST PORT SEKUNDEN       1-kHz-Sinus senden
        ///   --test-discover HOST PORT            Geräte-Suche ausführen
        ///   --test-convert                       Umwandlung für typische Windows-Formate prüfen
        ///   --test-gcm                           AES-GCM gegen den NIST-Testvektor prüfen
        ///   --test-linkloss                      Verbindungswächter gegen einen kurz antwortenden Schein-Empfänger
        /// Ist SKYAUDIO_KEY gesetzt, sendet --test-tone verschlüsselt.
        /// Das Ergebnis steht in der Datei aus der Umgebungsvariablen SKYAUDIO_TEST_OUT.
        /// </summary>
        private static int RunTest(string[] args)
        {
            var output = new List<string>();
            int code = 0;
            try
            {
                switch (args[0])
                {
                    case "--test-tone":
                        output.Add(SendTone(IPAddress.Parse(args[1]), int.Parse(args[2]), int.Parse(args[3])));
                        break;
                    case "--test-linkloss":
                        output.Add(TestLinkLoss());
                        break;
                    case "--test-discover":
                        foreach (var device in Discovery.Search(new[] { IPAddress.Parse(args[1]) }, int.Parse(args[2])))
                        {
                            output.Add(device.ToString());
                        }
                        break;
                    case "--test-convert":
                        code = TestConvert(output);
                        break;
                    case "--test-gcm":
                        code = TestGcm(output);
                        break;
                    default:
                        output.Add("Unbekannter Prüfmodus");
                        code = 2;
                        break;
                }
            }
            catch (Exception exception)
            {
                output.Add("FEHLER: " + exception);
                code = 1;
            }
            string path = Environment.GetEnvironmentVariable("SKYAUDIO_TEST_OUT");
            if (!string.IsNullOrEmpty(path)) File.WriteAllLines(path, output);
            return code;
        }

        // NIST GCM Test Case 16 (AES-256, 96-Bit-IV, 20 Byte AAD wie unser Header): Chiffrat und Prüfsumme
        // müssen Byte für Byte stimmen, sonst passt die eigene GCM-Umsetzung nicht zu OpenSSL/mbedTLS.
        private static int TestGcm(List<string> output)
        {
            byte[] Hex(string text)
            {
                var bytes = new byte[text.Length / 2];
                for (int i = 0; i < bytes.Length; i++) bytes[i] = Convert.ToByte(text.Substring(2 * i, 2), 16);
                return bytes;
            }
            var key = Hex("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
            var iv = Hex("cafebabefacedbaddecaf888");
            var plain = Hex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
            var aad = Hex("feedfacedeadbeeffeedfacedeadbeefabaddad2");
            var expectedCipher = "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662";
            var expectedTag = "76fc6ece0f4e1768cddf8853bb2d551b";
            var cipher = new byte[plain.Length];
            var tag = new byte[16];
            using (var sealer = new AesGcmSealer(key, iv))
            {
                sealer.Encrypt(iv, plain, 0, plain.Length, cipher, 0, aad, 0, aad.Length, tag, 0);
            }
            string cipherHex = BitConverter.ToString(cipher).Replace("-", "").ToLowerInvariant();
            string tagHex = BitConverter.ToString(tag).Replace("-", "").ToLowerInvariant();
            bool ok = cipherHex == expectedCipher && tagHex == expectedTag;
            output.Add(ok ? "GCM: NIST-Testvektor stimmt" : "GCM FEHLER: " + cipherHex + " / " + tagHex);
            return ok ? 0 : 1;
        }

        private static string SendTone(IPAddress host, int port, int seconds)
        {
            const int rate = 48000;
            using (var sender = new PacketSender(rate))
            {
                sender.SetKey(Environment.GetEnvironmentVariable("SKYAUDIO_KEY"));
                sender.SetTarget(host, port);
                sender.Start();
                // Wie WASAPI: Alle 10 ms ein Block.
                const int blockFrames = rate / 100;
                var block = new byte[blockFrames * 4];
                long frame = 0;
                var clock = System.Diagnostics.Stopwatch.StartNew();
                while (clock.Elapsed.TotalSeconds < seconds)
                {
                    for (int i = 0; i < blockFrames; i++, frame++)
                    {
                        short value = (short)(32767 * 0.5 * Math.Sin(2 * Math.PI * 1000 * frame / rate));
                        block[i * 4] = block[i * 4 + 2] = (byte)value;
                        block[i * 4 + 1] = block[i * 4 + 3] = (byte)(value >> 8);
                    }
                    sender.Write(block, block.Length);
                    long due = (frame * 1000 / rate) - clock.ElapsedMilliseconds;
                    if (due > 0) Thread.Sleep((int)due);
                }
                Thread.Sleep(50);
                return "Pakete: " + sender.PacketsSent;
            }
        }

        // Schein-Empfänger auf 127.0.0.1 antwortet 1 s lang mit SKYF und schweigt dann; der Sender schickt 7 s Ton.
        // Erwartet: LinkLost genau einmal, etwa 4-5 s nach dem Start.
        private static string TestLinkLoss()
        {
            const int rate = 48000;
            using (var receiver = new System.Net.Sockets.UdpClient(new IPEndPoint(IPAddress.Loopback, 0)))
            using (var sender = new PacketSender(rate))
            {
                int port = ((IPEndPoint)receiver.Client.LocalEndPoint).Port;
                var clock = System.Diagnostics.Stopwatch.StartNew();
                int lostCount = 0;
                long lostAtMs = -1;
                sender.LinkLost += () => { Interlocked.Increment(ref lostCount); lostAtMs = clock.ElapsedMilliseconds; };
                sender.SetTarget(IPAddress.Loopback, port);
                sender.Start();

                var answering = new Thread(() =>
                {
                    receiver.Client.ReceiveTimeout = 200;
                    long lastReply = -1000;
                    while (clock.ElapsedMilliseconds < 1000)
                    {
                        IPEndPoint from = null;
                        byte[] data;
                        try { data = receiver.Receive(ref from); } catch (System.Net.Sockets.SocketException) { continue; }
                        if (data.Length < 16 || clock.ElapsedMilliseconds - lastReply < 300) continue;
                        lastReply = clock.ElapsedMilliseconds;
                        // SKYF: Kennung, Version 1, Faktor 1, Funk 0, 16 Bit, Sender-ID aus dem Audio-Header (Byte 12).
                        var reply = new byte[12];
                        BitConverter.GetBytes(0x46594B53u).CopyTo(reply, 0);
                        reply[4] = 1; reply[5] = 1; reply[6] = 0; reply[7] = 16;
                        Array.Copy(data, 12, reply, 8, 4);
                        receiver.Send(reply, reply.Length, from);
                    }
                }) { IsBackground = true };
                answering.Start();

                const int blockFrames = rate / 100;
                var block = new byte[blockFrames * 4];
                long frame = 0;
                while (clock.ElapsedMilliseconds < 7000)
                {
                    for (int i = 0; i < blockFrames; i++, frame++)
                    {
                        short value = (short)(32767 * 0.5 * Math.Sin(2 * Math.PI * 1000 * frame / rate));
                        block[i * 4] = block[i * 4 + 2] = (byte)value;
                        block[i * 4 + 1] = block[i * 4 + 3] = (byte)(value >> 8);
                    }
                    sender.Write(block, block.Length);
                    long due = (frame * 1000 / rate) - clock.ElapsedMilliseconds;
                    if (due > 0) Thread.Sleep((int)due);
                }
                answering.Join();
                return $"LinkLost {lostCount}x nach {lostAtMs} ms";
            }
        }

        // Gemeinsame Formate von Windows-Audiogeräten. Prüft Pegel und Länge nach der Umwandlung.
        private static int TestConvert(List<string> output)
        {
            int failures = 0;
            var cases = new[]
            {
                new { Rate = 48000, Bits = 32, Float = true, Channels = 2, Expected = 48000 },
                new { Rate = 44100, Bits = 32, Float = true, Channels = 2, Expected = 44100 },
                new { Rate = 96000, Bits = 32, Float = true, Channels = 2, Expected = 48000 },
                new { Rate = 88200, Bits = 24, Float = false, Channels = 2, Expected = 44100 },
                new { Rate = 48000, Bits = 16, Float = false, Channels = 2, Expected = 48000 },
                new { Rate = 48000, Bits = 32, Float = true, Channels = 6, Expected = 48000 },
            };
            foreach (var test in cases)
            {
                var format = test.Float
                    ? NAudio.Wave.WaveFormat.CreateIeeeFloatWaveFormat(test.Rate, test.Channels)
                    : new NAudio.Wave.WaveFormat(test.Rate, test.Bits, test.Channels);
                var converter = new AudioConverter(format);
                const double seconds = 1.0;
                int totalFrames = (int)(test.Rate * seconds);
                int blockFrames = test.Rate / 100;
                var input = new byte[blockFrames * format.BlockAlign];
                byte[] converted = null;
                long outBytes = 0;
                double energy = 0;
                long energyFrames = 0;
                for (int done = 0; done < totalFrames; done += blockFrames)
                {
                    for (int f = 0; f < blockFrames; f++)
                    {
                        double sample = 0.5 * Math.Sin(2 * Math.PI * 1000 * (done + f) / test.Rate);
                        // Nur vorne links und rechts belegen: Mehrkanal-Mischung wird 0,5-fach erwartet.
                        for (int c = 0; c < Math.Min(2, test.Channels); c++)
                        {
                            WriteSample(input, (f * test.Channels + c) * (test.Bits / 8), sample, test.Bits, test.Float);
                        }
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
                double expectedRms = (test.Channels > 2 ? 0.25 : 0.5) / Math.Sqrt(2);
                double db = 20 * Math.Log10(Math.Max(rms, 1e-9) / expectedRms);
                double producedSeconds = outBytes / 4.0 / converter.OutputRate;
                bool ok = converter.OutputRate == test.Expected && Math.Abs(db) < 0.5 && Math.Abs(producedSeconds - seconds) < 0.03;
                output.Add($"{(ok ? "OK    " : "FEHLER")} {test.Rate} Hz {test.Bits} Bit {test.Channels} Kanäle -> {converter.OutputRate} Hz, {db:+0.00;-0.00} dB, {producedSeconds:0.000} s");
                if (!ok) failures++;
            }
            return failures == 0 ? 0 : 1;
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
    }
}
