using System.Net;
using NAudio.CoreAudioApi;
using NAudio.Wave;

namespace SkyAudio.App;

/// <summary>
/// Loopback mit kleinem Puffer. NAudios WasapiLoopbackCapture nimmt fest 100 ms und liest nur alle 50 ms,
/// das allein wären bis zu 50 ms zusätzliche Verzögerung.
/// </summary>
internal sealed class LowLatencyLoopback : WasapiCapture
{
    private const int BufferMilliseconds = 20;
    public LowLatencyLoopback(MMDevice device) : base(device, false, BufferMilliseconds) { }
    protected override AudioClientStreamFlags GetAudioClientStreamFlags() => AudioClientStreamFlags.Loopback;
}

/// <summary>Greift den Ton eines Ausgabegeräts per WASAPI-Loopback ab und schickt ihn mit dem PacketSender.</summary>
internal sealed class WasapiAudioSender : IAudioSender
{
    private LowLatencyLoopback _capture;
    private PacketSender _sender;
    private AudioConverter _converter;
    private float[] _converted;
    private IPAddress _target;
    private int _port = PacketSender.DefaultPort;
    private string _key = "";
    private bool _chacha;  // Empfänger kann ChaCha20 (SKYX), siehe SenderController
    private int _appliedMaxRate = -1;  // zuletzt umgesetzte Ratenvorgabe des Empfängers

    public bool IsRunning => _capture != null;
    public event Action LinkLost;
    public event Action<string> Failed;
    public event Action PauseRequested;
    private ulong _deviceId;
    private string _deviceName = "";

    public void SetIdentity(ulong deviceId, string name)
    {
        _deviceId = deviceId;
        _deviceName = name ?? "";
        _sender?.SetIdentity(deviceId, _deviceName);
    }

    /// <summary>Aktive Ausgabegeräte für die Auswahl "Ton abgreifen von".</summary>
    public static List<(string Id, string Name)> OutputDevices()
    {
        using var enumerator = new MMDeviceEnumerator();
        return enumerator.EnumerateAudioEndPoints(DataFlow.Render, DeviceState.Active).Select(d => (d.ID, d.FriendlyName)).ToList();
    }

    public void SetTarget(IPAddress address, int port)
    {
        _target = address;
        _port = port;
        _sender?.SetTarget(address, port);
    }

    public void SetKey(string passphrase)
    {
        _key = passphrase ?? "";
        _sender?.SetKey(_key);
    }

    public void SetCipher(bool chacha)
    {
        _chacha = chacha;
        _sender?.SetCipher(chacha);
    }

    /// <param name="captureDeviceId">leer = aktuelles Standard-Ausgabegerät</param>
    public void Start(string captureDeviceId)
    {
        Stop();
        MMDevice device;
        using (var enumerator = new MMDeviceEnumerator())
        {
            device = string.IsNullOrEmpty(captureDeviceId)
                ? enumerator.GetDefaultAudioEndpoint(DataFlow.Render, Role.Multimedia)
                : enumerator.GetDevice(captureDeviceId);
        }
        _capture = new LowLatencyLoopback(device);
        _converter = new AudioConverter(_capture.WaveFormat);
        _appliedMaxRate = -1;  // neuer Sender: Vorgabe des Empfängers neu anwenden, sobald sie kommt
        _sender = new PacketSender(_converter.OutputRate);
        _sender.SetCipher(_chacha);
        _sender.SetKey(_key);
        _sender.SetTarget(_target, _port);
        _sender.LinkLost += () => LinkLost?.Invoke();
        _sender.PauseRequested += () => PauseRequested?.Invoke();
        _sender.SetIdentity(_deviceId, _deviceName);
        _sender.Start();
        _capture.DataAvailable += OnData;
        _capture.RecordingStopped += OnStopped;
        _capture.StartRecording();
    }

    private void OnData(object source, WaveInEventArgs args)
    {
        // WASAPI-Loopback liefert nichts, solange nichts abgespielt wird. Dann schweigt auch das Netz.
        if (args.BytesRecorded == 0) return;
        // Dynamische Rate: Möchte der Empfänger weniger (z. B. 48 statt 96 kHz bei mittlerem Funk), rechnet die App
        // herunter; meldet er wieder mehr, geht es zurück. Neuer Umrechner, gleiche Aufnahme (kein Aussetzer in Windows).
        int maxRate = _sender.DeviceMaxRate;
        if (maxRate != _appliedMaxRate)
        {
            _appliedMaxRate = maxRate;
            var next = new AudioConverter(_capture.WaveFormat, maxRate);
            if (next.OutputRate != _converter.OutputRate)
            {
                _converter = next;
                _sender.SetSampleRate(next.OutputRate);
            }
        }
        // Volle Auflösung (meist 32-Bit-Float) an den Sender; die Bittiefe fürs Netz wählt er je Paket nach Funklage.
        int samples = _converter.ConvertFloat(args.Buffer, args.BytesRecorded, ref _converted);
        _sender.WriteSamples(_converted, samples);
    }

    private void OnStopped(object source, StoppedEventArgs args)
    {
        // Passiert z. B., wenn das Ausgabegerät abgezogen wird
        if (args.Exception != null) Failed?.Invoke(args.Exception.Message);
    }

    public void Stop()
    {
        if (_capture != null)
        {
            _capture.DataAvailable -= OnData;
            _capture.RecordingStopped -= OnStopped;
            _capture.StopRecording();
            _capture.Dispose();
            _capture = null;
        }
        _sender?.Dispose();
        _sender = null;
    }

    public void Dispose() => Stop();
}
