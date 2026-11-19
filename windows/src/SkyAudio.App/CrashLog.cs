using System.Runtime.InteropServices;

namespace SkyAudio.App;

/// <summary>Schreibt Fehler neben die Einstellungen, damit sie sich auch ohne Konsole finden lassen.</summary>
internal static partial class CrashLog
{
    private const uint MessageBoxError = 0x10;

    public static string LogPath => Path.Combine(Path.GetDirectoryName(AppSettings.DefaultPath())!, "protokoll.txt");

    public static void Write(Exception exception) => Write(exception.ToString());

    /// <summary>Darf nie selbst werfen: Ein Fehler beim Protokollieren würde sonst den eigentlichen verdecken.</summary>
    public static void Write(string text)
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(LogPath)!);
            File.AppendAllText(LogPath, $"{DateTime.Now:s} {text}{Environment.NewLine}");
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            // Bleibt nur die Fehlermeldung auf dem Bildschirm
        }
    }

    /// <summary>
    /// Protokolliert und zeigt einen Startfehler an. Bewusst die einfache Windows-Meldung: Sie funktioniert auch
    /// dann, wenn genau die WinUI-Oberfläche der Grund für den Fehler ist.
    /// </summary>
    public static void Fatal(Exception exception)
    {
        Write(exception);
        MessageBoxW(IntPtr.Zero, $"SkyAudio konnte nicht starten.\n\n{exception.GetType().Name}: {exception.Message}\n\nDetails: {LogPath}",
            "SkyAudio", MessageBoxError);
    }

    [LibraryImport("user32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial int MessageBoxW(IntPtr owner, string text, string caption, uint type);
}
