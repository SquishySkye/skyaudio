using System;
using System.Collections.Generic;
using System.Linq;
using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using System.Threading;

namespace SkyAudio
{
    /// <summary>Ein gefundener Empfänger.</summary>
    public sealed class FoundDevice
    {
        public string Name;
        public IPAddress Address;
        public int HttpPort = 80;
        public int AudioPort = PacketSender.DefaultPort;
        /// <summary>Verfahren, die der Empfänger entschlüsselt ("aes-gcm", "chacha20"); leer = ältere Firmware.</summary>
        public string[] Ciphers = Array.Empty<string>();
        /// <summary>Höchste Abtastrate des Empfängers (0 = unbekannt, ältere Firmware: 48 kHz).</summary>
        public int MaxRate;
        public bool SupportsChaCha => Array.IndexOf(Ciphers, "chacha20") >= 0;
        public override string ToString() => $"{Name} ({Address})";
    }

    /// <summary>
    /// Sucht Empfänger. Jede Adresse im eigenen /24 wird einzeln angeschrieben statt per Broadcast:
    /// So erkennt die Windows-Firewall die Antwort als Rückweg, und niemand muss einen Port freigeben.
    /// </summary>
    public static class Discovery
    {
        private static readonly byte[] Query = { 0x53, 0x4B, 0x59, 0x51 }; // "SKYQ"
        private const int ReplyMagicLength = 4;
        private static readonly IPAddress HotspotAddress = IPAddress.Parse("192.168.4.1");

        /// <param name="extra">Zusätzlich anzufragende Adressen (z. B. das zuletzt gewählte Gerät)</param>
        /// <param name="scanSubnets">false = nur <paramref name="extra"/> anfragen (Tests, bekannte Adresse)</param>
        public static List<FoundDevice> Search(IEnumerable<IPAddress> extra = null, int port = PacketSender.DefaultPort,
            int waitMs = 1200, bool scanSubnets = true)
        {
            var found = new Dictionary<string, FoundDevice>();
            var targets = BuildTargets(extra, scanSubnets);

            using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
            socket.Bind(new IPEndPoint(IPAddress.Any, 0));
            socket.Blocking = false;

            for (int i = 0; i < targets.Count; i++)
            {
                try { socket.SendTo(Query, new IPEndPoint(targets[i], port)); }
                catch (SocketException) { /* Adresse hier nicht erreichbar: kein Problem */ }
                // Sanft verteilen: 254 Pakete auf einmal würden das WLAN kurz fluten.
                if (i % 16 == 15)
                {
                    Thread.Sleep(10);
                    Collect(socket, found);
                }
            }

            var deadline = DateTime.UtcNow.AddMilliseconds(waitMs);
            while (DateTime.UtcNow < deadline)
            {
                Collect(socket, found);
                Thread.Sleep(20);
            }
            return found.Values.OrderBy(d => d.Name).ToList();
        }

        private static List<IPAddress> BuildTargets(IEnumerable<IPAddress> extra, bool scanSubnets)
        {
            var targets = new List<IPAddress>();
            if (extra != null) targets.AddRange(extra);
            if (!scanSubnets) return targets.Distinct().ToList();

            foreach (var adapter in NetworkInterface.GetAllNetworkInterfaces())
            {
                if (adapter.OperationalStatus != OperationalStatus.Up || adapter.NetworkInterfaceType == NetworkInterfaceType.Loopback) continue;
                foreach (var info in adapter.GetIPProperties().UnicastAddresses)
                {
                    if (info.Address.AddressFamily != AddressFamily.InterNetwork) continue;
                    byte[] own = info.Address.GetAddressBytes();
                    // Über den Hotspot liegt das Gerät immer auf derselben Adresse: zuerst fragen.
                    if (own[0] == 192 && own[1] == 168 && own[2] == 4) targets.Insert(0, HotspotAddress);
                    for (int host = 1; host < 255; host++)
                    {
                        if (host != own[3]) targets.Add(new IPAddress(new[] { own[0], own[1], own[2], (byte)host }));
                    }
                }
            }
            return targets.Distinct().ToList();
        }

        private static void Collect(Socket socket, Dictionary<string, FoundDevice> found)
        {
            var buffer = new byte[1024];
            while (true)
            {
                EndPoint source = new IPEndPoint(IPAddress.Any, 0);
                int received;
                try { received = socket.ReceiveFrom(buffer, ref source); }
                catch (SocketException) { return; }

                // Antwort "SKYR" + JSON {"name", "http", "audio", ...}
                if (received <= ReplyMagicLength || buffer[0] != 0x53 || buffer[1] != 0x4B || buffer[2] != 0x59 || buffer[3] != 0x52) continue;
                var address = ((IPEndPoint)source).Address;
                try
                {
                    using var json = JsonDocument.Parse(Encoding.UTF8.GetString(buffer, ReplyMagicLength, received - ReplyMagicLength));
                    var root = json.RootElement;
                    found[address.ToString()] = new FoundDevice
                    {
                        Name = root.TryGetProperty("name", out var name) ? name.GetString() : address.ToString(),
                        Address = address,
                        HttpPort = root.TryGetProperty("http", out var http) ? http.GetInt32() : 80,
                        AudioPort = root.TryGetProperty("audio", out var audio) ? audio.GetInt32() : PacketSender.DefaultPort,
                        Ciphers = root.TryGetProperty("ciphers", out var ciphers) && ciphers.ValueKind == JsonValueKind.Array
                            ? ciphers.EnumerateArray().Select(c => c.GetString() ?? "").ToArray() : Array.Empty<string>(),
                        MaxRate = root.TryGetProperty("maxRate", out var maxRate) ? maxRate.GetInt32() : 0,
                    };
                }
                catch (Exception e) when (e is JsonException || e is InvalidOperationException || e is FormatException)
                {
                    // Kaputte oder fremde Antwort ignorieren
                }
            }
        }
    }
}
