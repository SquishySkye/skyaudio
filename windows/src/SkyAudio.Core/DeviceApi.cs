using System;
using System.Net.Http;
using System.Text;
using System.Text.Json;
using System.Threading.Tasks;

namespace SkyAudio
{
    /// <summary>
    /// Was die Oberfläche vom Empfänger anzeigt (Auszug aus /api/status). Fehlende Felder (ältere Firmware)
    /// bleiben auf ihrem Standardwert, statt das Lesen scheitern zu lassen.
    /// </summary>
    public sealed class DeviceStatus
    {
        public string Name = "";
        public int VolumePercent;
        public bool Muted;
        public bool LowBattery;             // Brownout-Neustart: Akku fast leer
        public string StreamState = "idle"; // playing | buffering | idle
        public int SampleRate;
        public int Bits = 16;
        public double FillMs, TargetMs;
        public long Underruns;
        public bool Encrypted;
        public long AuthFailed;
        public bool BatteryPresent;
        public int BatteryPercent;
        public double BatteryVolts;
        public string WifiMode = "";        // sta | ap | connecting
        public string WifiSsid = "";
        public int WifiRssi;
        public string ApSsid = "";

        public static DeviceStatus Parse(string json)
        {
            using var document = JsonDocument.Parse(json);
            var root = document.RootElement;
            var status = new DeviceStatus
            {
                Name = Str(root, "name"),
                VolumePercent = (int)Math.Round(Num(root, "volume") * 100),
                Muted = Bool(root, "muted"),
                LowBattery = Bool(root, "lowBattery"),
            };
            if (root.TryGetProperty("stream", out var stream) && stream.ValueKind == JsonValueKind.Object)
            {
                status.StreamState = Str(stream, "state", "idle");
                status.SampleRate = (int)Num(stream, "rate");
                status.Bits = (int)Num(stream, "bits", 16);
                status.FillMs = Num(stream, "fillMs");
                status.TargetMs = Num(stream, "targetMs");
                status.Underruns = (long)Num(stream, "underruns");
                status.Encrypted = Bool(stream, "encrypted");
                status.AuthFailed = (long)Num(stream, "authFailed");
            }
            if (root.TryGetProperty("battery", out var battery) && battery.ValueKind == JsonValueKind.Object)
            {
                status.BatteryPresent = Bool(battery, "present");
                status.BatteryPercent = (int)Num(battery, "percent");
                status.BatteryVolts = Num(battery, "volts");
            }
            if (root.TryGetProperty("wifi", out var wifi) && wifi.ValueKind == JsonValueKind.Object)
            {
                status.WifiMode = Str(wifi, "mode");
                status.WifiSsid = Str(wifi, "ssid");
                status.WifiRssi = (int)Num(wifi, "rssi");
                status.ApSsid = Str(wifi, "apSsid");
            }
            return status;
        }

        private static string Str(JsonElement e, string key, string fallback = "") =>
            e.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() : fallback;

        private static double Num(JsonElement e, string key, double fallback = 0) =>
            e.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.Number ? v.GetDouble() : fallback;

        private static bool Bool(JsonElement e, string key) =>
            e.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.True;
    }

    /// <summary>Kleine Hülle um die HTTP-Schnittstelle des Empfängers.</summary>
    public static class DeviceApi
    {
        /// <summary>HTTP-Port des Empfängers, 80. Nur Tests setzen SKYAUDIO_HTTP_PORT (wie beim Linux-Dienst),
        /// etwa auf dem Windows-Bauserver, wo Port 80 schon belegt ist.</summary>
        public static readonly int DefaultPort =
            int.TryParse(Environment.GetEnvironmentVariable("SKYAUDIO_HTTP_PORT"), out var port) ? port : 80;

        // Ohne Proxy: Das Gerät steht im lokalen Netz, ein Proxy käme gar nicht hin.
        private static readonly HttpClient Http = new(new HttpClientHandler { UseProxy = false })
        {
            Timeout = TimeSpan.FromMilliseconds(1500),
        };

        public static async Task<DeviceStatus> GetStatusAsync(string host, int port = 0)
        {
            string json = await Http.GetStringAsync($"http://{host}:{(port == 0 ? DefaultPort : port)}/api/status").ConfigureAwait(false);
            return DeviceStatus.Parse(json);
        }

        public static Task SetVolumeAsync(string host, double volume, int port = 0) =>
            PostAsync(host, port, "/api/volume", JsonSerializer.Serialize(new { volume = Math.Clamp(volume, 0, 1) }));

        public static Task SetMutedAsync(string host, bool muted, int port = 0) =>
            PostAsync(host, port, "/api/volume", JsonSerializer.Serialize(new { muted }));

        private static async Task PostAsync(string host, int port, string path, string json)
        {
            using var request = new HttpRequestMessage(HttpMethod.Post, $"http://{host}:{(port == 0 ? DefaultPort : port)}{path}")
            {
                Content = new StringContent(json, Encoding.UTF8, "application/json"),
            };
            // Schutz der Firmware gegen Anfragen fremder Webseiten (die diesen Kopf nicht setzen dürfen)
            request.Headers.Add("X-SkyAudio", "1");
            using var response = await Http.SendAsync(request).ConfigureAwait(false);
            response.EnsureSuccessStatusCode();
        }
    }
}
