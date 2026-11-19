using Microsoft.UI.Dispatching;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.Graphics;
using VirtualKey = Windows.System.VirtualKey; // nur das: Windows.System hat auch einen DispatcherQueueTimer

namespace SkyAudio.App;

/// <summary>
/// Hauptfenster. Zeigt nur an und reicht Bedienung an den <see cref="SenderController"/> weiter; die Logik selbst
/// ist plattformneutral (und unter Linux getestet). Schließen versteckt das Fenster, die App sendet im
/// Infobereich weiter, wie der Linux-Dienst im Hintergrund.
/// </summary>
public sealed partial class MainWindow : Window
{
    private readonly SenderController _controller;
    private readonly TrayIcon _tray;
    private readonly DispatcherQueueTimer _timer;
    private readonly string _iconPath = Path.Combine(AppContext.BaseDirectory, "skyaudio.ico");
    private bool _quitting;
    private bool _rendering;     // verhindert, dass Render() die eigenen Ereignisse (Toggled, ValueChanged) auslöst
    private string _deviceListKey = "";

    public MainWindow()
    {
        InitializeComponent();
        Title = "SkyAudio";
        SystemBackdrop = new MicaBackdrop(); // Fensterhintergrund wie bei Windows-11-Apps
        AppWindow.SetIcon(_iconPath);
        var scale = Content.XamlRoot?.RasterizationScale ?? GetDpiForWindow(WinRT.Interop.WindowNative.GetWindowHandle(this)) / 96.0;
        AppWindow.Resize(new SizeInt32((int)(480 * scale), (int)(860 * scale)));
        AppWindow.Closing += OnClosing;

        // Unsichtbares Tray-Fenster: auch Ziel der Pause-Medientaste, weil es Windows-Meldungen unverändert an
        // DefWindowProc gibt (WinUI-Fenster behandeln manche selbst)
        _tray = new TrayIcon(_iconPath, ShowFromTray, () => _controller.SetEnabled(!_controller.Enabled), Quit);

        var settingsPath = AppSettings.DefaultPath();
        _controller = new SenderController(AppSettings.Load(settingsPath), settingsPath, new DpapiProtector(),
            new WasapiAudioSender(), new WindowsPlatform(() => _tray.Handle),
            post: action => DispatcherQueue.TryEnqueue(() => action()));
        _controller.Changed += Render;

        LoadCaptureDevices();
        _rendering = true;
        AutostartToggle.IsOn = WindowsPlatform.Autostart;
        _rendering = false;

        // Ein zweiter Start der App holt dieses Fenster zurück (siehe Program.ShowSignal)
        new Thread(() =>
        {
            while (Program.ShowSignal.WaitOne()) DispatcherQueue.TryEnqueue(ShowFromTray);
        }) { IsBackground = true, Name = "SkyAudio-Anzeigen" }.Start();

        _timer = DispatcherQueue.CreateTimer();
        _timer.Interval = TimeSpan.FromSeconds(1);
        _timer.Tick += (_, _) => _controller.Tick();
        _timer.Start();

        _controller.Start();
        Render();
    }

    /// <summary>Autostart: nur das Symbol im Infobereich, das Fenster bleibt zu.</summary>
    public void StartInTray() => AppWindow.Hide();

    // --- Anzeige ---

    private void Render()
    {
        _rendering = true;
        try
        {
            var status = _controller.Status;
            DeviceTitle.Text = status?.Name is { Length: > 0 } name ? name
                : string.IsNullOrEmpty(_controller.DeviceName) ? "SkyAudio" : _controller.DeviceName;
            Subtitle.Text = _controller.Subtitle;
            SendToggle.IsOn = _controller.Enabled;
            HeaderIcon.Foreground = _controller.Enabled && _controller.Reachable
                ? (Brush)Application.Current.Resources["AccentFillColorDefaultBrush"]
                : (Brush)Application.Current.Resources["TextFillColorSecondaryBrush"];
            _tray.SetTooltip(_controller.Subtitle);

            var problem = !string.IsNullOrEmpty(_controller.Problem) ? _controller.Problem : _controller.KeyProblem;
            ProblemBar.Message = problem;
            ProblemBar.IsOpen = problem.Length > 0;
            BatteryBar.IsOpen = status?.LowBattery == true;

            // Lautstärke und Stream nur, wenn das Gerät antwortet (wie im Linux-Panel)
            VolumeCard.Visibility = status != null ? Visibility.Visible : Visibility.Collapsed;
            StreamCard.Visibility = status != null ? Visibility.Visible : Visibility.Collapsed;
            if (status != null)
            {
                VolumeSlider.Value = status.VolumePercent;
                VolumeText.Text = status.VolumePercent + " %";
                MuteButton.IsChecked = status.Muted;
                RenderStreamRows(status);
            }
            PauseToggle.IsOn = _controller.PauseOnLoss;

            RenderDevices();
            SearchRing.IsActive = _controller.Searching;
            SearchButton.IsEnabled = !_controller.Searching;

            KeyState.Text = _controller.KeySet ? "Ton wird verschlüsselt gesendet (AES-256)."
                : status?.Encrypted == true ? "Der Empfänger verlangt ein Passwort."
                : "Aus: Der Ton geht offen durchs WLAN.";
            KeyBox.PlaceholderText = _controller.KeySet ? "gespeichert, Enter ändert" : "Audio-Passwort (mind. 8 Zeichen)";
            KeyButton.Content = _controller.KeySet ? "Ändern" : "Setzen";
            KeyOffButton.Visibility = _controller.KeySet ? Visibility.Visible : Visibility.Collapsed;
        }
        finally
        {
            _rendering = false;
        }
    }

    private void RenderStreamRows(DeviceStatus status)
    {
        StreamRows.Children.Clear();
        StreamRows.RowDefinitions.Clear();
        var rows = StatusText.StreamRows(status);
        for (int i = 0; i < rows.Count; i++)
        {
            StreamRows.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            var label = new TextBlock { Text = rows[i].Key, Foreground = (Brush)Application.Current.Resources["TextFillColorSecondaryBrush"] };
            var value = new TextBlock { Text = rows[i].Value, TextWrapping = TextWrapping.Wrap };
            Grid.SetRow(label, i);
            Grid.SetRow(value, i);
            Grid.SetColumn(value, 1);
            StreamRows.Children.Add(label);
            StreamRows.Children.Add(value);
        }
    }

    private void RenderDevices()
    {
        // Gewähltes Gerät immer zeigen, auch wenn die Suche es gerade nicht fand (z. B. von Hand eingetragen)
        var devices = _controller.Devices.ToList();
        if (!string.IsNullOrEmpty(_controller.Host) && devices.All(d => d.Address.ToString() != _controller.Host) &&
            System.Net.IPAddress.TryParse(_controller.Host, out var current))
        {
            devices.Insert(0, new FoundDevice { Name = _controller.DeviceName, Address = current });
        }
        // Liste nur neu aufbauen, wenn sie sich geändert hat: sonst flackert sie bei jeder Abfrage
        var key = string.Join("|", devices.Select(d => d.ToString())) + "#" + _controller.Host;
        if (key != _deviceListKey)
        {
            _deviceListKey = key;
            DeviceList.Items.Clear();
            foreach (var device in devices)
            {
                var item = new ListViewItem { Content = device.ToString(), Tag = device };
                DeviceList.Items.Add(item);
                if (device.Address.ToString() == _controller.Host) DeviceList.SelectedItem = item;
            }
        }
        NoDevices.Visibility = devices.Count == 0 && !_controller.Searching ? Visibility.Visible : Visibility.Collapsed;
    }

    private void LoadCaptureDevices()
    {
        _rendering = true;
        CaptureBox.Items.Clear();
        CaptureBox.Items.Add(new ComboBoxItem { Content = "Standard-Ausgabegerät", Tag = "" });
        try
        {
            foreach (var (id, name) in WasapiAudioSender.OutputDevices()) CaptureBox.Items.Add(new ComboBoxItem { Content = name, Tag = id });
        }
        catch (System.Runtime.InteropServices.COMException e)
        {
            CrashLog.Write("Audiogeräte nicht lesbar: " + e.Message);
        }
        CaptureBox.SelectedItem = CaptureBox.Items.Cast<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == _controller.CaptureDeviceId)
                                  ?? CaptureBox.Items[0];
        _rendering = false;
    }

    // --- Bedienung ---

    private void OnSendToggled(object sender, RoutedEventArgs e)
    {
        if (!_rendering) _controller.SetEnabled(SendToggle.IsOn);
    }

    private void OnVolumeChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        if (_rendering) return;
        VolumeText.Text = (int)e.NewValue + " %";
        _controller.SetVolume((int)e.NewValue);
    }

    private void OnMuteClicked(object sender, RoutedEventArgs e) => _controller.SetMuted(MuteButton.IsChecked == true);

    private void OnPauseToggled(object sender, RoutedEventArgs e)
    {
        if (!_rendering) _controller.SetPauseOnLoss(PauseToggle.IsOn);
    }

    private void OnOpenWeb(object sender, RoutedEventArgs e) => _controller.OpenWeb();

    private void OnSearch(object sender, RoutedEventArgs e) => _ = _controller.SearchAsync();

    private void OnDeviceSelected(object sender, SelectionChangedEventArgs e)
    {
        if (_rendering || DeviceList.SelectedItem is not ListViewItem { Tag: FoundDevice device }) return;
        if (device.Address.ToString() != _controller.Host) _controller.Select(device);
    }

    private void OnUseManual(object sender, RoutedEventArgs e)
    {
        var address = ManualAddress.Text.Trim();
        if (address.Length == 0) return;
        _controller.Select(address, address);
        ManualAddress.Text = "";
    }

    private void OnManualKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key == VirtualKey.Enter) OnUseManual(sender, e);
    }

    private void OnSetKey(object sender, RoutedEventArgs e)
    {
        var error = _controller.SetAudioKey(KeyBox.Password);
        KeyBox.Password = "";
        if (error != null)
        {
            ProblemBar.Message = error;
            ProblemBar.IsOpen = true;
        }
    }

    private void OnKeyBoxKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key == VirtualKey.Enter) OnSetKey(sender, e);
    }

    private void OnKeyOff(object sender, RoutedEventArgs e) => _controller.SetAudioKey("");

    private void OnCaptureChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!_rendering && CaptureBox.SelectedItem is ComboBoxItem { Tag: string id }) _controller.SetCaptureDevice(id);
    }

    private void OnAutostartToggled(object sender, RoutedEventArgs e)
    {
        if (!_rendering) WindowsPlatform.Autostart = AutostartToggle.IsOn;
    }

    // --- Fenster und Infobereich ---

    private void ShowFromTray()
    {
        AppWindow.Show();
        Activate();
    }

    private void OnClosing(AppWindow sender, AppWindowClosingEventArgs args)
    {
        if (_quitting) return;
        // Schließen versteckt nur: Der Ton läuft weiter, das Symbol im Infobereich holt das Fenster zurück
        args.Cancel = true;
        sender.Hide();
    }

    private void Quit()
    {
        _quitting = true;
        _timer.Stop();
        _controller.Dispose();
        _tray.Dispose();
        Close();
        Application.Current.Exit();
    }

    [System.Runtime.InteropServices.DllImport("user32.dll")]
    private static extern uint GetDpiForWindow(IntPtr window);
}
