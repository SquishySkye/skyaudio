using System;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Web.Script.Serialization;
using Microsoft.Win32;

namespace SkyAudio
{
    public sealed class AppSettings
    {
        public string Host { get; set; } = "";
        public string DeviceName { get; set; } = "";
        public string CaptureDeviceId { get; set; } = "";
        public bool Enabled { get; set; }
        /// <summary>Audio-Passwort, per DPAPI an das Windows-Konto gebunden verschlüsselt (Base64). Leer = aus.</summary>
        public string AudioKeyProtected { get; set; } = "";
        /// <summary>Bei Verbindungsverlust laufende Musik und Videos pausieren (wie beim Abziehen von Kopfhörern).</summary>
        public bool PauseOnLoss { get; set; } = true;

        /// <summary>Klartext des Audio-Passworts. Nur dieses Windows-Konto kann es wieder entschlüsseln.</summary>
        public string GetAudioKey()
        {
            if (string.IsNullOrEmpty(AudioKeyProtected)) return "";
            try
            {
                return Encoding.UTF8.GetString(ProtectedData.Unprotect(Convert.FromBase64String(AudioKeyProtected), null, DataProtectionScope.CurrentUser));
            }
            catch (Exception exception) when (exception is CryptographicException || exception is FormatException)
            {
                return ""; // z. B. Datei von einem anderen Konto kopiert
            }
        }

        public void SetAudioKey(string passphrase)
        {
            AudioKeyProtected = string.IsNullOrEmpty(passphrase)
                ? ""
                : Convert.ToBase64String(ProtectedData.Protect(Encoding.UTF8.GetBytes(passphrase), null, DataProtectionScope.CurrentUser));
        }

        private static string FilePath => Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "SkyAudio", "settings.json");

        public static AppSettings Load()
        {
            try
            {
                return new JavaScriptSerializer().Deserialize<AppSettings>(File.ReadAllText(FilePath)) ?? new AppSettings();
            }
            catch (Exception exception) when (exception is IOException || exception is UnauthorizedAccessException || exception is ArgumentException || exception is InvalidOperationException)
            {
                return new AppSettings();
            }
        }

        public void Save()
        {
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(FilePath));
                File.WriteAllText(FilePath, new JavaScriptSerializer().Serialize(this));
            }
            catch (Exception exception) when (exception is IOException || exception is UnauthorizedAccessException)
            {
                // Nicht schlimm: Die Einstellung gilt dann nur bis zum nächsten Start.
            }
        }

        // --- Autostart über den Run-Schlüssel des Benutzers; braucht keine Administratorrechte ---
        private const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
        private const string RunValue = "SkyAudio";

        public static bool Autostart
        {
            get
            {
                using (var key = Registry.CurrentUser.OpenSubKey(RunKey))
                {
                    return key?.GetValue(RunValue) != null;
                }
            }
            set
            {
                using (var key = Registry.CurrentUser.OpenSubKey(RunKey, true))
                {
                    if (key == null) return;
                    if (value) key.SetValue(RunValue, "\"" + System.Windows.Forms.Application.ExecutablePath + "\" --minimized");
                    else key.DeleteValue(RunValue, false);
                }
            }
        }
    }
}
