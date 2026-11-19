using System.Collections.Generic;
using System.Globalization;

namespace SkyAudio
{
    /// <summary>
    /// Zeilen der Karte "Stream", genau wie im Linux-Panel (panel.luau, streamCard) und in der Android-App.
    /// Zentral hier, damit alle Oberflächen dasselbe zeigen.
    /// </summary>
    public static class StatusText
    {
        private static readonly CultureInfo German = CultureInfo.GetCultureInfo("de-DE");

        public static string StateText(string state) => state switch
        {
            "playing" => "Spielt",
            "buffering" => "Puffert",
            "idle" => "Wartet auf Ton",
            _ => "–",
        };

        public static List<KeyValuePair<string, string>> StreamRows(DeviceStatus status)
        {
            var rows = new List<KeyValuePair<string, string>> { new("Zustand", StateText(status.StreamState)) };
            if (status.StreamState != "idle")
            {
                rows.Add(new("Format", string.Format(German, "{0:0.0} kHz · {1} Bit", status.SampleRate / 1000.0, status.Bits)));
                rows.Add(new("Puffer", string.Format(German, "{0:0} / {1:0} ms", status.FillMs, status.TargetMs)));
            }
            rows.Add(new("Aussetzer", status.Underruns.ToString(German)));
            // Akku nur mit Spannungsteiler an BAT+ messbar; ohne ihn bleibt die Zeile weg
            if (status.BatteryPresent)
            {
                rows.Add(new("Akku", string.Format(German, "{0} % · {1:0.00} V", status.BatteryPercent, status.BatteryVolts)));
            }
            if (status.WifiMode == "sta") rows.Add(new("WLAN", $"{status.WifiSsid} · {status.WifiRssi} dBm"));
            else if (status.WifiMode == "ap") rows.Add(new("WLAN", "Hotspot " + status.ApSsid));
            return rows;
        }
    }
}
