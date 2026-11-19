using System;
using System.Runtime.InteropServices;

namespace SkyAudio
{
    internal static class NativeMethods
    {
        [DllImport("winmm.dll")]
        public static extern uint timeBeginPeriod(uint period);

        [DllImport("winmm.dll")]
        public static extern uint timeEndPeriod(uint period);

        // Die App ist ein Fensterprogramm. Für den Testmodus hängt sie sich an die Konsole des Aufrufers.
        [DllImport("kernel32.dll")]
        public static extern bool AttachConsole(int processId);

        [DllImport("user32.dll", CharSet = CharSet.Auto)]
        public static extern bool DestroyIcon(IntPtr handle);

        // Medientaste "Pause" (nicht Play/Pause-Umschalten): Unbehandelt reicht Windows WM_APPCOMMAND an die Shell
        // weiter, die es der aktiven Mediensitzung gibt (Browser, Spotify, Filme & TV). Spielt nichts, passiert nichts.
        public const int WM_APPCOMMAND = 0x0319;
        public const int APPCOMMAND_MEDIA_PAUSE = 47;

        [DllImport("user32.dll")]
        public static extern IntPtr SendMessage(IntPtr window, int message, IntPtr wParam, IntPtr lParam);
    }
}
