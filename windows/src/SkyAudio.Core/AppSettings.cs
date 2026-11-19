using System;
using System.IO;
using System.Text.Json;

namespace SkyAudio
{
    /// <summary>
    /// Verschlüsselt das gespeicherte Audio-Passwort. Unter Windows per DPAPI an das Benutzerkonto gebunden
    /// (siehe App), in den Tests unverändert.
    /// </summary>
    public interface ISecretProtector
    {
        string Protect(string plain);
        /// <returns>Klartext oder "" (z. B. Datei von einem anderen Konto kopiert)</returns>
        string Unprotect(string protectedText);
    }

    /// <summary>
    /// Einstellungen der App. Gleiche Feldnamen wie die frühere WinForms-Fassung, damit deren settings.json
    /// (%APPDATA%\SkyAudio) weiter gilt.
    /// </summary>
    public sealed class AppSettings
    {
        public string Host { get; set; } = "";
        public string DeviceName { get; set; } = "";
        /// <summary>Ausgabegerät, dessen Ton abgegriffen wird; leer = Standard-Ausgabegerät.</summary>
        public string CaptureDeviceId { get; set; } = "";
        public bool Enabled { get; set; }
        /// <summary>Audio-Passwort, mit <see cref="ISecretProtector"/> geschützt (Base64). Leer = aus.</summary>
        public string AudioKeyProtected { get; set; } = "";
        /// <summary>Bei Verbindungsverlust laufende Musik und Videos pausieren (wie beim Abziehen von Kopfhörern).</summary>
        public bool PauseOnLoss { get; set; } = true;
        /// <summary>Gleichbleibende Gerätekennung (16 Hex-Zeichen) für den Empfänger: Lautstärke und Vorrang je Gerät.</summary>
        public string DeviceId { get; set; } = "";

        public static string DefaultPath() => Path.Combine(
            Environment.GetEnvironmentVariable("SKYAUDIO_HOME") is { Length: > 0 } home
                ? home // Tests und Starttest: weg vom echten Nutzerordner
                : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "SkyAudio"),
            "settings.json");

        public static AppSettings Load(string path)
        {
            try
            {
                return JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(path)) ?? new AppSettings();
            }
            catch (Exception e) when (e is IOException || e is UnauthorizedAccessException || e is JsonException)
            {
                return new AppSettings();
            }
        }

        public void Save(string path)
        {
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(path));
                File.WriteAllText(path, JsonSerializer.Serialize(this, new JsonSerializerOptions { WriteIndented = true }));
            }
            catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
            {
                // Nicht schlimm: Die Einstellung gilt dann nur bis zum nächsten Start.
            }
        }
    }
}
