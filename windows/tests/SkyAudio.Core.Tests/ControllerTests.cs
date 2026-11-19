using System.Net;
using SkyAudio;
using Xunit;

namespace SkyAudio.Tests;

/// <summary>Die App-Logik muss sich wie der Linux-Dienst verhalten (siehe SenderController).</summary>
public class ControllerTests : IDisposable
{
    private readonly string _dir = Path.Combine(Path.GetTempPath(), "skyaudio-test-" + Guid.NewGuid().ToString("N"));
    private string SettingsPath => Path.Combine(_dir, "settings.json");

    private const string StatusJson = """
        {"name":"SkyAudio 390C","volume":0.42,"muted":false,"lowBattery":false,
         "stream":{"state":"playing","rate":48000,"bits":24,"fillMs":31.6,"targetMs":30,"underruns":3,"encrypted":true,"authFailed":0},
         "battery":{"present":true,"percent":61,"volts":3.87},
         "wifi":{"mode":"sta","ssid":"Heimnetz","rssi":-58,"apSsid":"SkyAudio-390C"}}
        """;

    private (SenderController controller, RecordingSender audio, RecordingPlatform platform) Create(
        AppSettings settings = null, List<FoundDevice> found = null, Func<string, Task<DeviceStatus>> status = null)
    {
        var audio = new RecordingSender();
        var platform = new RecordingPlatform();
        var controller = new SenderController(settings ?? new AppSettings(), SettingsPath, new ReversingProtector(), audio, platform,
            post: action => action(),
            search: _ => found ?? new List<FoundDevice>(),
            getStatus: status ?? (_ => Task.FromResult(DeviceStatus.Parse(StatusJson))));
        return (controller, audio, platform);
    }

    private static FoundDevice Device(string name, string ip) => new() { Name = name, Address = IPAddress.Parse(ip) };

    [Fact]
    public void ParsesStatusAndBuildsSameRowsAsLinuxPanel()
    {
        var status = DeviceStatus.Parse(StatusJson);
        Assert.Equal(42, status.VolumePercent);
        Assert.True(status.Encrypted);
        var rows = StatusText.StreamRows(status).Select(r => $"{r.Key}: {r.Value}").ToList();
        Assert.Equal(new[]
        {
            "Zustand: Spielt", "Format: 48,0 kHz · 24 Bit", "Puffer: 32 / 30 ms", "Aussetzer: 3",
            "Akku: 61 % · 3,87 V", "WLAN: Heimnetz · -58 dBm",
        }, rows);
    }

    [Fact]
    public void OldFirmwareWithoutNewFieldsStillParses()
    {
        var status = DeviceStatus.Parse("""{"name":"Alt","volume":1,"stream":{"state":"idle"}}""");
        Assert.Equal(100, status.VolumePercent);
        Assert.False(status.BatteryPresent);
        Assert.Equal(new[] { "Zustand", "Aussetzer" }, StatusText.StreamRows(status).Select(r => r.Key));
    }

    [Fact]
    public async Task SingleFoundDeviceIsSelectedAutomatically()
    {
        var (controller, audio, _) = Create(new AppSettings { Enabled = true }, new List<FoundDevice> { Device("Küche", "192.168.2.161") });
        await controller.SearchAsync();
        Assert.Equal("192.168.2.161", controller.Host);
        Assert.Equal("Küche", controller.DeviceName);
        Assert.True(audio.IsRunning);
        Assert.Equal(IPAddress.Parse("192.168.2.161"), audio.Target);
        // Gespeichert, damit der nächste Start dasselbe Gerät nimmt
        Assert.Equal("192.168.2.161", AppSettings.Load(SettingsPath).Host);
    }

    [Fact]
    public async Task TwoFoundDevicesAreNotChosenForTheUser()
    {
        var (controller, audio, _) = Create(new AppSettings { Enabled = true },
            new List<FoundDevice> { Device("A", "192.168.2.10"), Device("B", "192.168.2.11") });
        await controller.SearchAsync();
        Assert.Equal("", controller.Host);
        Assert.False(audio.IsRunning);
        Assert.Equal("Bitte einen Empfänger wählen", controller.Subtitle);
    }

    [Fact]
    public async Task SubtitleFollowsState()
    {
        var (controller, _, _) = Create(new AppSettings { Host = "192.168.2.161", DeviceName = "Küche" });
        Assert.Equal("Senden ist aus", controller.Subtitle);
        controller.SetEnabled(true);
        Assert.Equal("Empfänger nicht erreichbar", controller.Subtitle);
        controller.Tick();
        await Task.Delay(50);
        Assert.True(controller.Reachable);
        Assert.Equal("Ton läuft über Küche", controller.Subtitle);
    }

    [Fact]
    public void AudioKeyIsValidatedAndNeverStoredInPlainText()
    {
        var (controller, audio, _) = Create();
        Assert.NotNull(controller.SetAudioKey("kurz"));
        Assert.False(controller.KeySet);
        Assert.Null(controller.SetAudioKey("geheimes-passwort"));
        Assert.Equal("geheimes-passwort", audio.Key);
        Assert.DoesNotContain("geheimes-passwort", File.ReadAllText(SettingsPath));
        Assert.Null(controller.SetAudioKey(""));
        Assert.False(controller.KeySet);
        Assert.Equal("", audio.Key);
    }

    [Fact]
    public async Task MissingKeyIsExplained()
    {
        var (controller, _, _) = Create(new AppSettings { Host = "192.168.2.161", Enabled = true });
        controller.Tick();
        await Task.Delay(50);
        Assert.Contains("Audio-Passwort", controller.KeyProblem);
    }

    [Fact]
    public void LinkLossPausesMediaOnlyWhenWanted()
    {
        var (controller, audio, platform) = Create(new AppSettings { Host = "192.168.2.161", Enabled = true });
        controller.Start();
        audio.RaiseLinkLost();
        Assert.Equal(1, platform.Pauses);
        Assert.Contains("pausiert", controller.Subtitle);

        controller.SetPauseOnLoss(false);
        audio.RaiseLinkLost();
        Assert.Equal(1, platform.Pauses);
    }

    [Fact]
    public async Task CaptureErrorStaysButLinkLossClearsWhenDeviceAnswers()
    {
        var (controller, audio, _) = Create(new AppSettings { Host = "192.168.2.161", Enabled = true });
        controller.Start();
        audio.RaiseFailed("No such interface supported");
        controller.Tick();
        await Task.Delay(50);
        Assert.Contains("abgegriffen", controller.Problem); // Gerät antwortet, Fehler beim Abgreifen bleibt sichtbar

        var (second, secondAudio, _) = Create(new AppSettings { Host = "192.168.2.161", Enabled = true });
        second.Start();
        secondAudio.RaiseLinkLost();
        second.Tick();
        await Task.Delay(50);
        Assert.Equal("", second.Problem); // Verbindung wieder da: Hinweis erledigt
    }

    [Fact]
    public void PauseRequestPausesMediaAndKeepsDeviceId()
    {
        var (controller, audio, platform) = Create(new AppSettings { Host = "192.168.2.161", Enabled = true });
        Assert.NotEqual(0UL, audio.DeviceId);
        Assert.Equal(Environment.MachineName, audio.DeviceName);
        audio.RaisePauseRequested();
        Assert.Equal(1, platform.Pauses);
        Assert.Contains("Vorrang", controller.Problem);
        // Kennung bleibt über Neustarts gleich (gespeichert)
        var (_, again, _) = Create(AppSettings.Load(SettingsPath));
        Assert.Equal(audio.DeviceId, again.DeviceId);
    }

    [Fact]
    public async Task PollDoesNotOverwriteVolumeWhileUserMovesSlider()
    {
        var (controller, _, _) = Create(new AppSettings { Host = "127.0.0.1" });
        controller.Tick();
        await Task.Delay(50);
        controller.SetVolume(80); // sendet an 127.0.0.1:80, darf scheitern
        controller.Tick();        // innerhalb von 2 s keine neue Abfrage; Wert bleibt
        await Task.Delay(50);
        Assert.Equal(80, controller.Status.VolumePercent);
    }

    [Fact]
    public void CaptureDeviceChangeRestartsRunningCapture()
    {
        var (controller, audio, _) = Create(new AppSettings { Host = "192.168.2.161", Enabled = true });
        controller.Start();
        Assert.Equal(1, audio.Starts);
        controller.SetCaptureDevice("{kopfhoerer}");
        Assert.Equal(2, audio.Starts);
        Assert.Equal("{kopfhoerer}", audio.CaptureId);
    }

    [Fact]
    public void InvalidManualAddressIsRejected()
    {
        var (controller, _, _) = Create();
        controller.Select("", "küche.local");
        Assert.Equal("", controller.Host);
        Assert.Contains("IP-Adresse", controller.Problem);
    }

    [Fact]
    public void OpenWebUsesDeviceAddress()
    {
        var (controller, _, platform) = Create(new AppSettings { Host = "192.168.2.161" });
        controller.OpenWeb();
        Assert.Equal("http://192.168.2.161/", platform.OpenedUrl);
    }

    public void Dispose()
    {
        try { Directory.Delete(_dir, true); } catch (IOException) { }
    }
}
