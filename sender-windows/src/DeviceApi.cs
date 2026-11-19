using System;
using System.Collections.Generic;
using System.IO;
using System.Net;
using System.Text;
using System.Web.Script.Serialization;

namespace SkyAudio
{
    /// <summary>Kleine Hülle um die HTTP-Schnittstelle des Empfängers.</summary>
    public static class DeviceApi
    {
        private const int TimeoutMs = 1500;

        public static Dictionary<string, object> GetStatus(string host, int port = 80)
        {
            var request = (HttpWebRequest)WebRequest.Create($"http://{host}:{port}/api/status");
            request.Timeout = TimeoutMs;
            request.ReadWriteTimeout = TimeoutMs;
            request.Proxy = null; // Das Gerät steht im lokalen Netz; ein Proxy könnte es gar nicht erreichen.
            using (var response = request.GetResponse())
            using (var reader = new StreamReader(response.GetResponseStream(), Encoding.UTF8))
            {
                return new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(reader.ReadToEnd());
            }
        }

        public static void SetVolume(string host, double volume, int port = 80) =>
            Post(host, port, new Dictionary<string, object> { ["volume"] = Math.Max(0, Math.Min(1, volume)) });

        public static void SetMuted(string host, bool muted, int port = 80) =>
            Post(host, port, new Dictionary<string, object> { ["muted"] = muted });

        private static void Post(string host, int port, Dictionary<string, object> body)
        {
            var request = (HttpWebRequest)WebRequest.Create($"http://{host}:{port}/api/volume");
            request.Method = "POST";
            request.ContentType = "application/json";
            request.Headers["X-SkyAudio"] = "1";
            request.Timeout = TimeoutMs;
            request.Proxy = null;
            byte[] data = Encoding.UTF8.GetBytes(new JavaScriptSerializer().Serialize(body));
            request.ContentLength = data.Length;
            using (var stream = request.GetRequestStream()) stream.Write(data, 0, data.Length);
            using (request.GetResponse()) { }
        }
    }
}
