using System.Net;
using SkyAudio;

namespace SkyAudio.Tests;

/// <summary>Tonquelle für Tests: schickt einen 1-kHz-Sinus über einen echten PacketSender.</summary>
internal sealed class ToneSender : IAudioSender
{
    private PacketSender _sender;
    private Thread _thread;
    private volatile bool _running;
    private IPAddress _target;
    private int _port;
    private string _key = "";

    public bool IsRunning => _running;
    public event Action LinkLost;
    public event Action<string> Failed { add { } remove { } } // ein Sinuston kann nicht scheitern
    public event Action PauseRequested;
    private ulong _deviceId;
    private string _deviceName = "";
    public void SetIdentity(ulong deviceId, string name) { _deviceId = deviceId; _deviceName = name; }
    public long PacketsSent => _sender?.PacketsSent ?? 0;

    public void Start(string captureDeviceId)
    {
        _sender = new PacketSender(48000);
        _sender.SetKey(_key);
        _sender.SetTarget(_target, _port);
        _sender.LinkLost += () => LinkLost?.Invoke();
        _sender.PauseRequested += () => PauseRequested?.Invoke();
        _sender.SetIdentity(_deviceId, _deviceName);
        _sender.Start();
        _running = true;
        _thread = new Thread(Run) { IsBackground = true };
        _thread.Start();
    }

    private void Run()
    {
        const int rate = 48000, blockFrames = rate / 100;
        var block = new byte[blockFrames * 4];
        long frame = 0;
        var clock = System.Diagnostics.Stopwatch.StartNew();
        while (_running)
        {
            for (int i = 0; i < blockFrames; i++, frame++)
            {
                short value = (short)(32767 * 0.5 * Math.Sin(2 * Math.PI * 1000 * frame / rate));
                block[i * 4] = block[i * 4 + 2] = (byte)value;
                block[i * 4 + 1] = block[i * 4 + 3] = (byte)(value >> 8);
            }
            _sender.Write(block, block.Length);
            long due = frame * 1000 / rate - clock.ElapsedMilliseconds;
            if (due > 0) Thread.Sleep((int)due);
        }
    }

    public void Stop()
    {
        _running = false;
        _thread?.Join();
        _thread = null;
        _sender?.Dispose();
        _sender = null;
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

    public void SetCipher(bool chacha) => _sender?.SetCipher(chacha);

    public void RaiseLinkLost() => LinkLost?.Invoke();
    public void Dispose() => Stop();
}

/// <summary>Tonquelle ohne Netz: merkt sich nur, was der Controller von ihr will.</summary>
internal sealed class RecordingSender : IAudioSender
{
    public bool IsRunning { get; private set; }
    public IPAddress Target;
    public string Key = "";
    public string CaptureId;
    public int Starts;
    public event Action LinkLost;
    public event Action<string> Failed;
    public event Action PauseRequested;
    public ulong DeviceId;
    public string DeviceName;
    public void SetIdentity(ulong deviceId, string name) { DeviceId = deviceId; DeviceName = name; }
    public void RaisePauseRequested() => PauseRequested?.Invoke();
    public void Start(string captureDeviceId) { IsRunning = true; CaptureId = captureDeviceId; Starts++; }
    public void Stop() => IsRunning = false;
    public void SetTarget(IPAddress address, int port) => Target = address;
    public void SetKey(string passphrase) => Key = passphrase;
    public bool ChaCha;
    public void SetCipher(bool chacha) => ChaCha = chacha;
    public void RaiseLinkLost() => LinkLost?.Invoke();
    public void RaiseFailed(string message) => Failed?.Invoke(message);
    public void Dispose() { }
}

internal sealed class RecordingPlatform : IPlatform
{
    public int Pauses;
    public string OpenedUrl;
    public void PauseMedia() => Pauses++;
    public void OpenUrl(string url) => OpenedUrl = url;
}

/// <summary>"Verschlüsselt" für Tests umkehrbar sichtbar, damit geprüft werden kann, dass nie Klartext gespeichert wird.</summary>
internal sealed class ReversingProtector : ISecretProtector
{
    public string Protect(string plain) => "geschützt:" + new string(plain.Reverse().ToArray());
    public string Unprotect(string text) => text.StartsWith("geschützt:") ? new string(text[10..].Reverse().ToArray()) : "";
}
