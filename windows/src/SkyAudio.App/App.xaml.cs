using Microsoft.UI.Xaml;

namespace SkyAudio.App;

public partial class App : Application
{
    private MainWindow _window;

    public App()
    {
        InitializeComponent();
        // Ohne das verschwände ein Fehler in der Oberfläche spurlos: Fehlermeldung für Rückfragen ablegen
        UnhandledException += (_, e) => CrashLog.Fatal(e.Exception);
    }

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        try
        {
            _window = new MainWindow();
            if (Program.StartHidden) _window.StartInTray();
            else _window.Activate();
        }
        catch (Exception e)
        {
            // Sonst bliebe ein Prozess ohne Fenster zurück, und von außen sähe es aus, als starte nichts
            CrashLog.Fatal(e);
            Exit();
        }
    }
}
