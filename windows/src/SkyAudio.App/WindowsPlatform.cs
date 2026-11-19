using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using Microsoft.Win32;

namespace SkyAudio.App;

/// <summary>Audio-Passwort per DPAPI: Nur dieses Windows-Konto kann es wieder entschlüsseln.</summary>
internal sealed class DpapiProtector : ISecretProtector
{
    public string Protect(string plain) =>
        Convert.ToBase64String(ProtectedData.Protect(Encoding.UTF8.GetBytes(plain), null, DataProtectionScope.CurrentUser));

    public string Unprotect(string protectedText)
    {
        try
        {
            return Encoding.UTF8.GetString(ProtectedData.Unprotect(Convert.FromBase64String(protectedText), null, DataProtectionScope.CurrentUser));
        }
        catch (Exception e) when (e is CryptographicException or FormatException)
        {
            return ""; // z. B. Datei von einem anderen Konto kopiert
        }
    }
}

internal sealed class WindowsPlatform : IPlatform
{
    private const int WM_APPCOMMAND = 0x0319;
    private const int APPCOMMAND_MEDIA_PAUSE = 47;

    private readonly Func<IntPtr> _window;

    /// <param name="window">Fenster-Handle des Hauptfensters (auch versteckt gültig)</param>
    public WindowsPlatform(Func<IntPtr> window) => _window = window;

    /// <summary>
    /// Medientaste "Pause" (kein Umschalten wie Play/Pause, spielt also nie versehentlich los). Unbehandelt reicht
    /// Windows WM_APPCOMMAND an die Shell weiter, die es der aktiven Mediensitzung gibt (Browser, Spotify, Filme & TV).
    /// </summary>
    public void PauseMedia()
    {
        var handle = _window();
        SendMessageW(handle, WM_APPCOMMAND, handle, (IntPtr)(APPCOMMAND_MEDIA_PAUSE << 16));
    }

    public void OpenUrl(string url) => Process.Start(new ProcessStartInfo(url) { UseShellExecute = true });

    // --- Autostart über den Run-Schlüssel des Benutzers; braucht keine Administratorrechte ---
    private const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    private const string RunValue = "SkyAudio";

    public static bool Autostart
    {
        get
        {
            using var key = Registry.CurrentUser.OpenSubKey(RunKey);
            return key?.GetValue(RunValue) != null;
        }
        set
        {
            using var key = Registry.CurrentUser.OpenSubKey(RunKey, true);
            if (key == null) return;
            if (value) key.SetValue(RunValue, $"\"{Environment.ProcessPath}\" --minimized");
            else key.DeleteValue(RunValue, false);
        }
    }

    [DllImport("user32.dll")]
    private static extern IntPtr SendMessageW(IntPtr window, int message, IntPtr wParam, IntPtr lParam);
}
