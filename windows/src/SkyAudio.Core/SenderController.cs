using System;
using System.Collections.Generic;
using System.Linq;
using System.Net;
using System.Threading.Tasks;

namespace SkyAudio
{
    /// <summary>Tonquelle der App: unter Windows WASAPI-Loopback, in den Tests ein Sinuston.</summary>
    public interface IAudioSender : IDisposable
    {
        bool IsRunning { get; }
        void Start(string captureDeviceId);
        void Stop();
        void SetTarget(IPAddress address, int port);
        void SetKey(string passphrase);
        /// <summary>true: ChaCha20-Poly1305 (SKYX), wenn der Empfänger es kann; false: AES-GCM (SKYE).</summary>
        void SetCipher(bool chacha);
        /// <summary>Empfänger antwortet nicht mehr, obwohl Ton läuft (aus einem Hintergrund-Thread).</summary>
        event Action LinkLost;
        /// <summary>Abgreifen gescheitert, z. B. Ausgabegerät abgezogen (aus einem Hintergrund-Thread).</summary>
        event Action<string> Failed;
        /// <summary>Empfänger bittet um Pause, weil ein anderes Gerät Vorrang hat (aus einem Hintergrund-Thread).</summary>
        event Action PauseRequested;
        /// <summary>Gerätekennung und Name, die der Sender dem Empfänger meldet.</summary>
        void SetIdentity(ulong deviceId, string name);
    }

    /// <summary>Was nur die jeweilige Plattform kann.</summary>
    public interface IPlatform
    {
        /// <summary>Laufende Musik und Videos anhalten (Medientaste "Pause").</summary>
        void PauseMedia();
        /// <summary>Weboberfläche des Empfängers im Browser öffnen.</summary>
        void OpenUrl(string url);
    }

    /// <summary>
    /// Die Logik der App, unabhängig von der Oberfläche. Verhält sich wie der Linux-Dienst (skyaudiod.py):
    /// sucht Empfänger, wählt ein einzelnes gefundenes Gerät von selbst, fragt alle 2 s den Zustand ab,
    /// sucht alle 30 s neu, solange das Gerät fehlt, und pausiert Medien, wenn die Verbindung abreißt.
    ///
    /// Alle öffentlichen Methoden laufen auf dem UI-Thread; Ereignisse aus Hintergrund-Threads werden über
    /// <c>post</c> dorthin gebracht. <see cref="Changed"/> sagt der Oberfläche, dass sie neu zeichnen soll.
    /// </summary>
    public sealed class SenderController : IDisposable
    {
        public const double PollSeconds = 2;
        public const double AutoScanSeconds = 30;
        /// <summary>So lange nach einer Änderung am Regler überschreibt die Abfrage die Lautstärke nicht.</summary>
        public const double VolumeHoldSeconds = 2;

        private readonly AppSettings _settings;
        private readonly string _settingsPath;
        private readonly ISecretProtector _secrets;
        private readonly IAudioSender _audio;
        private readonly IPlatform _platform;
        private readonly Action<Action> _post;
        private readonly Func<IEnumerable<IPAddress>, List<FoundDevice>> _search;
        private readonly Func<string, Task<DeviceStatus>> _getStatus;

        private DateTime _lastPoll = DateTime.MinValue;
        private DateTime _lastScan = DateTime.MinValue;
        private DateTime _lastVolumeChange = DateTime.MinValue;
        private bool _polling;
        private bool _problemIsLinkLoss; // nur "Verbindung verloren" erledigt sich, wenn das Gerät wieder antwortet
        private DateTime _problemClearsAt = DateTime.MaxValue; // reine Hinweise (Pause wegen Vorrang) verschwinden von selbst

        public SenderController(AppSettings settings, string settingsPath, ISecretProtector secrets, IAudioSender audio,
            IPlatform platform, Action<Action> post,
            Func<IEnumerable<IPAddress>, List<FoundDevice>> search = null,
            Func<string, Task<DeviceStatus>> getStatus = null)
        {
            _settings = settings;
            _settingsPath = settingsPath;
            _secrets = secrets;
            _audio = audio;
            _platform = platform;
            _post = post;
            _search = search ?? (extra => Discovery.Search(extra));
            _getStatus = getStatus ?? (host => DeviceApi.GetStatusAsync(host));
            _audio.LinkLost += () => _post(OnLinkLost);
            _audio.PauseRequested += () => _post(OnPauseRequested);
            _audio.SetIdentity(EnsureDeviceId(), Environment.MachineName);
            _audio.Failed += message => _post(() => Fail("Ton konnte nicht abgegriffen werden: " + message));
            // Passwort vor dem Einschalten setzen, sonst gingen die ersten Pakete offen hinaus
            _audio.SetKey(AudioKey);
        }

        public event Action Changed;

        // --- Zustand für die Anzeige ---
        public bool Enabled => _settings.Enabled;
        public string Host => _settings.Host;
        public string DeviceName => _settings.DeviceName;
        public IReadOnlyList<FoundDevice> Devices { get; private set; } = new List<FoundDevice>();
        public bool Searching { get; private set; }
        public DeviceStatus Status { get; private set; }
        public bool Reachable => Status != null;
        /// <summary>Letzte Fehlermeldung (rot anzeigen); leer = alles gut.</summary>
        public string Problem { get; private set; } = "";
        public bool KeySet => !string.IsNullOrEmpty(_settings.AudioKeyProtected);
        public bool PauseOnLoss => _settings.PauseOnLoss;
        public string CaptureDeviceId => _settings.CaptureDeviceId;
        public bool Sending => _audio.IsRunning;

        private string AudioKey => KeySet ? _secrets.Unprotect(_settings.AudioKeyProtected) : "";

        /// <summary>Kopfzeile unter dem Gerätenamen, wie im Linux-Panel.</summary>
        public string Subtitle
        {
            get
            {
                if (!string.IsNullOrEmpty(Problem)) return Problem;
                if (!Enabled) return "Senden ist aus";
                if (string.IsNullOrEmpty(Host)) return "Bitte einen Empfänger wählen";
                if (!Reachable) return "Empfänger nicht erreichbar";
                return "Ton läuft über " + (string.IsNullOrEmpty(DeviceName) ? Host : DeviceName);
            }
        }

        /// <summary>Hinweis, wenn der Empfänger ein Passwort verlangt, das hier fehlt (häufigster Fehler).</summary>
        public string KeyProblem =>
            Status != null && Status.Encrypted && !KeySet && Enabled
                ? "Der Empfänger verlangt ein Audio-Passwort. Bitte unten eintragen."
                : "";

        // --- Bedienung ---

        /// <summary>Einmal beim Start: gespeicherten Zustand herstellen und das erste Mal suchen.</summary>
        public void Start()
        {
            ApplySendState();
            _ = SearchAsync();
        }

        /// <summary>Jede Sekunde vom UI-Takt aufrufen.</summary>
        public void Tick()
        {
            var now = DateTime.UtcNow;
            if (now >= _problemClearsAt)
            {
                _problemClearsAt = DateTime.MaxValue;
                Fail("");
            }
            if (!_polling && (now - _lastPoll).TotalSeconds >= PollSeconds)
            {
                _lastPoll = now;
                _ = PollAsync();
            }
            // Gerät fehlt: regelmäßig neu suchen (z. B. hat es nach dem Tiefschlaf eine andere Adresse)
            if (!Reachable && !Searching && (now - _lastScan).TotalSeconds >= AutoScanSeconds) _ = SearchAsync();
        }

        public void SetEnabled(bool on)
        {
            _settings.Enabled = on;
            Save();
            Problem = "";
            ApplySendState();
            Raise();
        }

        public void Select(FoundDevice device) => Select(device.Name, device.Address.ToString());

        public void Select(string name, string host)
        {
            if (!IPAddress.TryParse(host, out _))
            {
                Fail("Keine gültige IP-Adresse: " + host);
                return;
            }
            _settings.Host = host;
            _settings.DeviceName = string.IsNullOrEmpty(name) ? host : name;
            Save();
            Status = null;
            Problem = "";
            ApplySendState();
            _lastPoll = DateTime.MinValue; // gleich abfragen statt bis zu 2 s warten
            Raise();
        }

        public async Task SearchAsync()
        {
            if (Searching) return;
            Searching = true;
            _lastScan = DateTime.UtcNow;
            Raise();
            var extra = new List<IPAddress>();
            if (IPAddress.TryParse(Host, out var current)) extra.Add(current);
            List<FoundDevice> found;
            try
            {
                found = await Task.Run(() => _search(extra));
            }
            catch (Exception e) when (e is System.Net.Sockets.SocketException || e is InvalidOperationException)
            {
                found = new List<FoundDevice>();
            }
            Devices = found;
            Searching = false;
            var match = found.FirstOrDefault(d => d.Address.ToString() == Host);
            if (match != null && match.Name != DeviceName)
            {
                _settings.DeviceName = match.Name;
                Save();
            }
            // Kein Gerät gewählt und genau eins gefunden: Das ist offensichtlich das richtige.
            if (string.IsNullOrEmpty(Host) && found.Count == 1) Select(found[0]);
            Raise();
        }

        /// <summary>Lautstärke 0..100 an den Empfänger; die Abfrage überschreibt den Regler 2 s lang nicht.</summary>
        public void SetVolume(int percent)
        {
            _lastVolumeChange = DateTime.UtcNow;
            if (Status != null) Status.VolumePercent = percent;
            var host = Host;
            if (!string.IsNullOrEmpty(host)) _ = IgnoreErrors(DeviceApi.SetVolumeAsync(host, percent / 100.0));
        }

        public void SetMuted(bool muted)
        {
            if (Status != null) Status.Muted = muted;
            var host = Host;
            if (!string.IsNullOrEmpty(host)) _ = IgnoreErrors(DeviceApi.SetMutedAsync(host, muted));
            Raise();
        }

        /// <summary>Leer = Verschlüsselung aus. Wirkt sofort, auch während gesendet wird.</summary>
        /// <returns>Fehlermeldung oder null</returns>
        public string SetAudioKey(string key)
        {
            key ??= "";
            if (key.Length > 0 && key.Length < 8) return "Das Audio-Passwort braucht mindestens 8 Zeichen.";
            _settings.AudioKeyProtected = key.Length == 0 ? "" : _secrets.Protect(key);
            Save();
            _audio.SetKey(key);
            Raise();
            return null;
        }

        public void SetPauseOnLoss(bool on)
        {
            _settings.PauseOnLoss = on;
            Save();
            Raise();
        }

        /// <summary>Anderes Ausgabegerät abgreifen; leer = Standard-Ausgabegerät.</summary>
        public void SetCaptureDevice(string id)
        {
            if (_settings.CaptureDeviceId == (id ?? "")) return;
            _settings.CaptureDeviceId = id ?? "";
            Save();
            if (_audio.IsRunning) ApplySendState(restart: true);
            Raise();
        }

        public void OpenWeb()
        {
            if (!string.IsNullOrEmpty(Host)) _platform.OpenUrl(DeviceApi.DefaultPort == 80 ? $"http://{Host}/" : $"http://{Host}:{DeviceApi.DefaultPort}/");
        }

        // --- intern ---

        private void ApplySendState(bool restart = false)
        {
            try
            {
                if (Enabled && IPAddress.TryParse(Host, out var target))
                {
                    // Verfahren vor dem Ziel: Das erste Paket geht schon mit dem richtigen (ChaCha bei neuer Firmware)
                    _audio.SetCipher(Devices.Any(d => d.Address != null && d.Address.Equals(target) && d.SupportsChaCha));
                    _audio.SetTarget(target, PacketSender.DefaultPort);
                    if (restart) _audio.Stop();
                    if (!_audio.IsRunning) _audio.Start(_settings.CaptureDeviceId);
                }
                else
                {
                    _audio.Stop();
                }
            }
            catch (Exception e) when (e is System.Runtime.InteropServices.COMException || e is ArgumentException || e is InvalidOperationException)
            {
                _audio.Stop();
                Fail("Ton konnte nicht abgegriffen werden: " + e.Message);
            }
        }

        private async Task PollAsync()
        {
            var host = Host;
            if (string.IsNullOrEmpty(host))
            {
                Status = null;
                return;
            }
            _polling = true;
            DeviceStatus status = null;
            try
            {
                status = await _getStatus(host);
            }
            catch (Exception e) when (e is System.Net.Http.HttpRequestException || e is TaskCanceledException ||
                                      e is System.Text.Json.JsonException || e is InvalidOperationException)
            {
                // nicht erreichbar: zeigt die Kopfzeile an
            }
            finally
            {
                _polling = false;
            }
            if (host != Host) return; // inzwischen anderes Gerät gewählt
            // Während des Ziehens (und kurz danach) nicht vom Gerät überschreiben, sonst springt der Regler
            if (status != null && Status != null && (DateTime.UtcNow - _lastVolumeChange).TotalSeconds < VolumeHoldSeconds)
            {
                status.VolumePercent = Status.VolumePercent;
            }
            // Wieder erreichbar: "Verbindung verloren" hat sich erledigt. Andere Fehler (z. B. Abgreifen gescheitert)
            // bleiben stehen, bis der Nutzer etwas ändert.
            if (status != null && Status == null && _problemIsLinkLoss) Fail("");
            Status = status;
            Raise();
        }

        /// <summary>Gleichbleibende Kennung dieses PCs, beim ersten Start zufällig angelegt und gespeichert.</summary>
        private ulong EnsureDeviceId()
        {
            if (!ulong.TryParse(_settings.DeviceId, System.Globalization.NumberStyles.HexNumber, null, out var id) || id == 0)
            {
                var bytes = new byte[8];
                while (id == 0)
                {
                    System.Security.Cryptography.RandomNumberGenerator.Fill(bytes);
                    id = BitConverter.ToUInt64(bytes, 0);
                }
                _settings.DeviceId = id.ToString("x16");
                Save();
            }
            return id;
        }

        // Einstellung "pausieren" am Empfänger: Ein anderes Gerät hat Vorrang. Hinweis verschwindet nach 10 s.
        private void OnPauseRequested()
        {
            _platform.PauseMedia();
            Fail("Ein anderes Gerät hat am Empfänger Vorrang, Wiedergabe pausiert.");
            _problemIsLinkLoss = true;
            _problemClearsAt = DateTime.UtcNow.AddSeconds(10);
        }

        private void OnLinkLost()
        {
            if (!PauseOnLoss || !Enabled) return;
            _platform.PauseMedia();
            Fail("Verbindung zum Empfänger verloren, Wiedergabe pausiert.");
            _problemIsLinkLoss = true;
        }

        private void Fail(string message)
        {
            Problem = message;
            _problemIsLinkLoss = false;
            _problemClearsAt = DateTime.MaxValue;
            Raise();
        }

        private void Save() => _settings.Save(_settingsPath);

        private void Raise() => Changed?.Invoke();

        private static async Task IgnoreErrors(Task task)
        {
            try { await task.ConfigureAwait(false); }
            catch (Exception e) when (e is System.Net.Http.HttpRequestException || e is TaskCanceledException)
            {
                // Die Statusabfrage zeigt das Problem ohnehin an
            }
        }

        public void Dispose() => _audio.Dispose();
    }
}
