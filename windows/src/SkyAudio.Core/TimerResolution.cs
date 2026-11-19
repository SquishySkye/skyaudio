using System;
using System.Runtime.InteropServices;

namespace SkyAudio
{
    /// <summary>
    /// Windows-Timer lösen sonst nur alle ~15 ms auf; für den Sendetakt von 2,5 ms ist das zu grob.
    /// Auf anderen Systemen (Tests unter Linux) gibt es das nicht und braucht es nicht.
    /// </summary>
    internal static class NativeMethods
    {
        public static void timeBeginPeriod(uint period)
        {
            if (OperatingSystem.IsWindows()) TimeBeginPeriod(period);
        }

        public static void timeEndPeriod(uint period)
        {
            if (OperatingSystem.IsWindows()) TimeEndPeriod(period);
        }

        [DllImport("winmm.dll", EntryPoint = "timeBeginPeriod")]
        private static extern uint TimeBeginPeriod(uint period);

        [DllImport("winmm.dll", EntryPoint = "timeEndPeriod")]
        private static extern uint TimeEndPeriod(uint period);
    }
}
