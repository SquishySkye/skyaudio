using System;
using System.Collections.Generic;
using System.Linq;
using System.Net;
using NAudio.CoreAudioApi;
using NAudio.Wave;

namespace SkyAudio
{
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

    /// <summary>Greift den Ton eines Ausgabegeräts per WASAPI-Loopback ab und sendet ihn.</summary>
    public sealed class StreamEngine : IDisposable
    {
        private LowLatencyLoopback _capture;
        private PacketSender _sender;
        private AudioConverter _converter;
        private float[] _converted;
        private IPAddress _target;
        private int _port = PacketSender.DefaultPort;
        private string _audioKey = "";

        /// <summary>Audio-Passwort für die Verschlüsselung; wirkt sofort, auch während des Sendens.</summary>
        public void SetAudioKey(string passphrase)
        {
            _audioKey = passphrase ?? "";
            _sender?.SetKey(_audioKey);
        }

        public bool IsRunning => _capture != null;
        public event Action<string> Failed;
        /// <summary>Empfänger antwortet nicht mehr, obwohl Ton läuft (aus einem Hintergrund-Thread).</summary>
        public event Action LinkLost;

        public static List<MMDevice> OutputDevices()
        {
            using (var enumerator = new MMDeviceEnumerator())
            {
                return enumerator.EnumerateAudioEndPoints(DataFlow.Render, DeviceState.Active).ToList();
            }
        }

        public void SetTarget(IPAddress address, int port = PacketSender.DefaultPort)
        {
            _target = address;
            _port = port;
            _sender?.SetTarget(address, port);
        }

        /// <param name="deviceId">null = aktuelles Standard-Ausgabegerät</param>
        public void Start(string deviceId)
        {
            Stop();
            MMDevice device;
            using (var enumerator = new MMDeviceEnumerator())
            {
                device = string.IsNullOrEmpty(deviceId)
                    ? enumerator.GetDefaultAudioEndpoint(DataFlow.Render, Role.Multimedia)
                    : enumerator.GetDevice(deviceId);
            }

            _capture = new LowLatencyLoopback(device);
            _converter = new AudioConverter(_capture.WaveFormat);
            _sender = new PacketSender(_converter.OutputRate);
            _sender.SetKey(_audioKey);
            _sender.SetTarget(_target, _port);
            _sender.LinkLost += () => LinkLost?.Invoke();
            _sender.Start();

            _capture.DataAvailable += OnData;
            _capture.RecordingStopped += OnStopped;
            _capture.StartRecording();
        }

        private void OnData(object source, WaveInEventArgs args)
        {
            // WASAPI-Loopback liefert nichts, solange nichts abgespielt wird. Dann schweigt auch das Netz.
            if (args.BytesRecorded == 0) return;
            // Volle Auflösung (WASAPI liefert meist 32-Bit-Float) an den Sender; die Bittiefe fürs Netz wählt er je Paket.
            int samples = _converter.ConvertFloat(args.Buffer, args.BytesRecorded, ref _converted);
            _sender.WriteSamples(_converted, samples);
        }

        private void OnStopped(object source, StoppedEventArgs args)
        {
            // Passiert z. B., wenn das Ausgabegerät abgezogen wird.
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
}
