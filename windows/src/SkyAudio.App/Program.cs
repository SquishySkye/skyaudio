using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;

namespace SkyAudio.App;

/// <summary>
/// Eigener Einstieg statt des erzeugten (DISABLE_XAML_GENERATED_MAIN): nur eine laufende SkyAudio-App (zwei
/// würden sich um das Abgreifen streiten), und auch Fehler vor dem ersten Fenster landen im Protokoll.
/// </summary>
public static class Program
{
    /// <summary>Die App läuft nach dem Schließen im Infobereich weiter; ein erneuter Start holt ihr Fenster zurück.</summary>
    public static readonly EventWaitHandle ShowSignal = new(false, EventResetMode.AutoReset, @"Local\SkyAudio.Show");

    /// <summary>Mit --minimized (Autostart) bleibt das Fenster zu, nur das Symbol im Infobereich erscheint.</summary>
    public static bool StartHidden { get; private set; }

    [STAThread]
    public static int Main(string[] args)
    {
        using var instance = new Mutex(true, @"Local\SkyAudio.Instance", out var first);
        if (!first)
        {
            ShowSignal.Set();
            return 0;
        }
        StartHidden = args.Contains("--minimized");

        CrashLog.Write($"Start {Environment.OSVersion.VersionString}");
        AppDomain.CurrentDomain.UnhandledException += (_, e) =>
        {
            if (e.ExceptionObject is Exception exception) CrashLog.Fatal(exception);
        };
        try
        {
            WinRT.ComWrappersSupport.InitializeComWrappers();
            Application.Start(_ =>
            {
                SynchronizationContext.SetSynchronizationContext(new DispatcherQueueSynchronizationContext(DispatcherQueue.GetForCurrentThread()));
                new App();
            });
            return 0;
        }
        catch (Exception e)
        {
            CrashLog.Fatal(e);
            return 1;
        }
    }
}
