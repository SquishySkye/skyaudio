using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Linq;
using System.Net;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace SkyAudio
{
    /// <summary>Kleines Fenster plus Symbol im Infobereich. Schließen versteckt nur, Beenden geht über das Menü.</summary>
    public sealed class MainForm : Form
    {
        // Noctalia-Palette, damit es wie die anderen SkyAudio-Oberflächen aussieht.
        private static readonly Color Surface = Color.FromArgb(0x1E, 0x1E, 0x2E);
        private static readonly Color SurfaceVariant = Color.FromArgb(0x31, 0x32, 0x44);
        private static readonly Color OnSurface = Color.FromArgb(0xCD, 0xD6, 0xF4);
        private static readonly Color OnSurfaceVariant = Color.FromArgb(0xA6, 0xAD, 0xC8);
        private static readonly Color Primary = Color.FromArgb(0x74, 0xC7, 0xEC);
        private static readonly Color Error = Color.FromArgb(0xF3, 0x8B, 0xA8);

        private readonly AppSettings _settings = AppSettings.Load();
        private readonly StreamEngine _engine = new StreamEngine();
        private readonly NotifyIcon _tray = new NotifyIcon();
        private readonly Timer _statusTimer = new Timer { Interval = 2000 };
        private readonly bool _startHidden;
        private bool _reallyClosing;

        private readonly CheckBox _sendToggle = new CheckBox();
        private readonly Label _stateLabel = new Label();
        private readonly ComboBox _deviceBox = new ComboBox();
        private readonly TextBox _manualAddress = new TextBox();
        private readonly Button _searchButton = new Button();
        private readonly ComboBox _captureBox = new ComboBox();
        private readonly TrackBar _volume = new TrackBar();
        private readonly Label _volumeLabel = new Label();
        private readonly CheckBox _mute = new CheckBox();
        private readonly Button _webButton = new Button();
        private readonly CheckBox _autostart = new CheckBox();
        private readonly CheckBox _pauseOnLoss = new CheckBox();
        private readonly TextBox _audioKey = new TextBox();
        private readonly Button _audioKeyButton = new Button();
        private readonly Label _audioKeyState = new Label();
        private readonly Label _hint = new Label();
        private bool _updatingVolume;
        private bool _deviceReachable;
        private DateTime _lastVolumeChange = DateTime.MinValue;

        public MainForm(bool startHidden)
        {
            _startHidden = startHidden;
            BuildWindow();
            BuildTray();

            _engine.Failed += message => BeginInvoke((Action)(() => ShowFailure(message)));
            _engine.LinkLost += () => BeginInvoke((Action)OnLinkLost);
            _statusTimer.Tick += async (s, e) => await RefreshStatusAsync();
            _statusTimer.Start();

            // Passwort vor dem Einschalten setzen, sonst gingen die ersten Pakete offen hinaus.
            _engine.SetAudioKey(_settings.GetAudioKey());
            UpdateAudioKeyHint();

            LoadCaptureDevices();
            if (!string.IsNullOrEmpty(_settings.Host)) SetCurrentDevice(_settings.DeviceName, _settings.Host);
            _sendToggle.Checked = _settings.Enabled;
            _autostart.Checked = AppSettings.Autostart;
            _pauseOnLoss.Checked = _settings.PauseOnLoss;

            Shown += async (s, e) =>
            {
                if (_startHidden) Hide();
                await SearchAsync();
            };
        }

        // --- Aufbau ---
        private void BuildWindow()
        {
            Text = "SkyAudio";
            AutoScaleMode = AutoScaleMode.Dpi;
            FormBorderStyle = FormBorderStyle.FixedSingle;
            MaximizeBox = false;
            StartPosition = FormStartPosition.CenterScreen;
            BackColor = Surface;
            ForeColor = OnSurface;
            Font = new Font("Segoe UI", 10f);
            ClientSize = new Size(420, 572);
            Icon = CreateIcon(Primary);

            var title = new Label { Text = "SkyAudio", Font = new Font("Segoe UI", 16f, FontStyle.Bold), AutoSize = true, Location = new Point(16, 12) };
            // Zwei Zeilen hoch und nicht bis unter den Schalter: Fehlermeldungen sind länger als der Normalzustand.
            _stateLabel.SetBounds(18, 44, 285, 36);
            _stateLabel.Font = new Font("Segoe UI", 8.5f);
            _stateLabel.ForeColor = OnSurfaceVariant;
            _stateLabel.Text = "Senden ist aus";

            _sendToggle.Appearance = Appearance.Button;
            _sendToggle.FlatStyle = FlatStyle.Flat;
            _sendToggle.FlatAppearance.BorderColor = SurfaceVariant;
            _sendToggle.FlatAppearance.CheckedBackColor = Primary;
            _sendToggle.TextAlign = ContentAlignment.MiddleCenter;
            _sendToggle.Text = "Senden";
            _sendToggle.SetBounds(310, 18, 94, 40);
            _sendToggle.CheckedChanged += (s, e) => ApplySendState();

            AddCaption("Empfänger", 80);
            StyleCombo(_deviceBox);
            _deviceBox.SetBounds(16, 104, 300, 28);
            _deviceBox.SelectionChangeCommitted += (s, e) =>
            {
                if (_deviceBox.SelectedItem is FoundDevice device) SetCurrentDevice(device.Name, device.Address.ToString());
            };
            StyleButton(_searchButton, "Suchen");
            _searchButton.SetBounds(324, 103, 80, 30);
            _searchButton.Click += async (s, e) => await SearchAsync();

            _manualAddress.SetBounds(16, 140, 300, 28);
            _manualAddress.BackColor = SurfaceVariant;
            _manualAddress.ForeColor = OnSurface;
            _manualAddress.BorderStyle = BorderStyle.FixedSingle;
            var useAddress = new Button();
            StyleButton(useAddress, "Nutzen");
            useAddress.SetBounds(324, 139, 80, 30);
            useAddress.Click += (s, e) =>
            {
                if (IPAddress.TryParse(_manualAddress.Text.Trim(), out var address)) SetCurrentDevice(address.ToString(), address.ToString());
                else ShowFailure("Das ist keine gültige IP-Adresse.");
            };

            AddCaption("Lautstärke am Empfänger", 180);
            _volume.SetBounds(12, 202, 300, 40);
            _volume.Minimum = 0;
            _volume.Maximum = 100;
            _volume.TickStyle = TickStyle.None;
            _volume.BackColor = Surface;
            _volume.Scroll += (s, e) => OnVolumeMoved();
            _volumeLabel.SetBounds(316, 206, 44, 22);
            _mute.Text = "Stumm";
            _mute.SetBounds(16, 240, 120, 24);
            _mute.CheckedChanged += (s, e) => OnMuteChanged();

            AddCaption("Ton abgreifen von", 274);
            StyleCombo(_captureBox);
            _captureBox.SetBounds(16, 298, 388, 28);
            _captureBox.SelectionChangeCommitted += (s, e) =>
            {
                _settings.CaptureDeviceId = (_captureBox.SelectedItem as CaptureChoice)?.Id ?? "";
                _settings.Save();
                ApplySendState();
            };

            StyleButton(_webButton, "Equalizer und Einstellungen im Browser");
            _webButton.SetBounds(16, 338, 388, 34);
            _webButton.Click += (s, e) =>
            {
                if (!string.IsNullOrEmpty(_settings.Host)) Process.Start($"http://{_settings.Host}/");
            };

            // Audio-Passwort: muss zu dem in der Weboberfläche des Empfängers passen.
            AddCaption("Audio-Passwort (Verschlüsselung)", 380);
            _audioKey.SetBounds(16, 404, 300, 28);
            _audioKey.BackColor = SurfaceVariant;
            _audioKey.ForeColor = OnSurface;
            _audioKey.BorderStyle = BorderStyle.FixedSingle;
            _audioKey.UseSystemPasswordChar = true;
            StyleButton(_audioKeyButton, "Setzen");
            _audioKeyButton.SetBounds(324, 403, 80, 30);
            _audioKeyButton.Click += (s, e) => ApplyAudioKey();
            _audioKeyState.SetBounds(16, 436, 388, 18);
            _audioKeyState.ForeColor = OnSurfaceVariant;
            _audioKeyState.Font = new Font("Segoe UI", 8.5f);

            _autostart.Text = "Mit Windows starten";
            _autostart.SetBounds(16, 460, 300, 24);
            _autostart.CheckedChanged += (s, e) => AppSettings.Autostart = _autostart.Checked;

            _pauseOnLoss.Text = "Bei Verbindungsverlust Musik und Videos pausieren";
            _pauseOnLoss.SetBounds(16, 484, 388, 24);
            _pauseOnLoss.CheckedChanged += (s, e) =>
            {
                _settings.PauseOnLoss = _pauseOnLoss.Checked;
                _settings.Save();
            };

            _hint.SetBounds(16, 510, 388, 54);
            _hint.ForeColor = OnSurfaceVariant;
            _hint.Font = new Font("Segoe UI", 8.5f);
            _hint.Text = "Der PC spielt den Ton weiter auch selbst ab. Soll er nur am Empfänger erklingen, "
                       + "die eigenen Lautsprecher leise stellen oder ein virtuelles Gerät (z. B. VB-CABLE) wählen.";

            Controls.AddRange(new Control[]
            {
                title, _stateLabel, _sendToggle, _deviceBox, _searchButton, _manualAddress, useAddress, _volume, _volumeLabel,
                _mute, _captureBox, _webButton, _audioKey, _audioKeyButton, _audioKeyState, _autostart, _pauseOnLoss, _hint,
            });
        }

        // Leer = Verschlüsselung aus. Wirkt sofort, auch während gesendet wird.
        private void ApplyAudioKey()
        {
            string key = _audioKey.Text;
            if (key.Length > 0 && key.Length < 8)
            {
                ShowFailure("Das Audio-Passwort braucht mindestens 8 Zeichen.");
                return;
            }
            _settings.SetAudioKey(key);
            _settings.Save();
            _engine.SetAudioKey(key);
            _audioKey.Text = "";
            UpdateAudioKeyHint();
        }

        private void UpdateAudioKeyHint()
        {
            bool set = !string.IsNullOrEmpty(_settings.AudioKeyProtected);
            _audioKeyButton.Text = set ? "Ändern" : "Setzen";
            _audioKey.Text = "";
            _audioKeyState.Text = set ? "An: Ton wird verschlüsselt (AES-256). Leer + Ändern schaltet aus." : "Aus: Ton geht offen durchs WLAN.";
        }

        private void AddCaption(string text, int top)
        {
            Controls.Add(new Label { Text = text, ForeColor = Primary, AutoSize = true, Location = new Point(16, top), Font = new Font("Segoe UI", 9.5f, FontStyle.Bold) });
        }

        private static void StyleCombo(ComboBox box)
        {
            box.DropDownStyle = ComboBoxStyle.DropDownList;
            box.FlatStyle = FlatStyle.Flat;
            box.BackColor = SurfaceVariant;
            box.ForeColor = OnSurface;
        }

        private static void StyleButton(Button button, string text)
        {
            button.Text = text;
            button.FlatStyle = FlatStyle.Flat;
            button.FlatAppearance.BorderColor = Color.FromArgb(0x4A, 0x4D, 0x5C);
            button.BackColor = SurfaceVariant;
            button.ForeColor = OnSurface;
        }

        private void BuildTray()
        {
            _tray.Icon = CreateIcon(OnSurfaceVariant);
            _tray.Text = "SkyAudio";
            _tray.Visible = true;
            var menu = new ContextMenuStrip();
            menu.Items.Add("Öffnen", null, (s, e) => ShowWindow());
            menu.Items.Add("Senden an/aus", null, (s, e) => _sendToggle.Checked = !_sendToggle.Checked);
            menu.Items.Add(new ToolStripSeparator());
            menu.Items.Add("Beenden", null, (s, e) =>
            {
                _reallyClosing = true;
                Close();
            });
            _tray.ContextMenuStrip = menu;
            _tray.MouseClick += (s, e) =>
            {
                if (e.Button == MouseButtons.Left) ShowWindow();
            };
        }

        private void ShowWindow()
        {
            Show();
            WindowState = FormWindowState.Normal;
            Activate();
        }

        // Symbol wird gezeichnet, statt eine Bilddatei mitzuliefern: Es bleibt so bei einer einzigen .exe.
        private static Icon CreateIcon(Color color)
        {
            using (var bitmap = new Bitmap(32, 32))
            using (var graphics = Graphics.FromImage(bitmap))
            using (var pen = new Pen(color, 3f))
            using (var brush = new SolidBrush(color))
            {
                graphics.SmoothingMode = SmoothingMode.AntiAlias;
                graphics.FillEllipse(brush, 13, 21, 6, 6);
                graphics.DrawArc(pen, 8, 15, 16, 16, 225, 90);
                graphics.DrawArc(pen, 3, 9, 26, 26, 225, 90);
                IntPtr handle = bitmap.GetHicon();
                var icon = (Icon)Icon.FromHandle(handle).Clone();
                NativeMethods.DestroyIcon(handle);
                return icon;
            }
        }

        // --- Zustand ---
        private sealed class CaptureChoice
        {
            public string Id;
            public string Name;
            public override string ToString() => Name;
        }

        private void LoadCaptureDevices()
        {
            _captureBox.Items.Clear();
            _captureBox.Items.Add(new CaptureChoice { Id = "", Name = "Standard-Ausgabegerät" });
            try
            {
                foreach (var device in StreamEngine.OutputDevices())
                {
                    _captureBox.Items.Add(new CaptureChoice { Id = device.ID, Name = device.FriendlyName });
                }
            }
            catch (Exception exception) when (exception is System.Runtime.InteropServices.COMException)
            {
                ShowFailure("Audiogeräte konnten nicht gelesen werden: " + exception.Message);
            }
            var selected = _captureBox.Items.Cast<CaptureChoice>().FirstOrDefault(c => c.Id == _settings.CaptureDeviceId);
            _captureBox.SelectedItem = selected ?? _captureBox.Items[0];
        }

        private void SetCurrentDevice(string name, string host)
        {
            _settings.Host = host;
            _settings.DeviceName = name;
            _settings.Save();

            if (!_deviceBox.Items.Cast<FoundDevice>().Any(d => d.Address.ToString() == host) && IPAddress.TryParse(host, out var address))
            {
                _deviceBox.Items.Add(new FoundDevice { Name = name, Address = address });
            }
            _deviceBox.SelectedItem = _deviceBox.Items.Cast<FoundDevice>().FirstOrDefault(d => d.Address.ToString() == host);

            if (IPAddress.TryParse(host, out var target)) _engine.SetTarget(target);
            ApplySendState();
        }

        private void ApplySendState()
        {
            _settings.Enabled = _sendToggle.Checked;
            _settings.Save();
            try
            {
                if (_sendToggle.Checked && !string.IsNullOrEmpty(_settings.Host))
                {
                    if (IPAddress.TryParse(_settings.Host, out var target)) _engine.SetTarget(target);
                    _engine.Start(_settings.CaptureDeviceId);
                }
                else
                {
                    _engine.Stop();
                }
                UpdateStateText();
            }
            catch (Exception exception) when (exception is System.Runtime.InteropServices.COMException || exception is ArgumentException)
            {
                _engine.Stop();
                ShowFailure("Ton konnte nicht abgegriffen werden: " + exception.Message);
            }
        }

        private void UpdateStateText()
        {
            string text;
            if (!_sendToggle.Checked) text = "Senden ist aus";
            else if (string.IsNullOrEmpty(_settings.Host)) text = "Bitte einen Empfänger wählen";
            else if (!_deviceReachable) text = "Empfänger nicht erreichbar";
            else text = "Ton läuft über " + _settings.DeviceName;
            _stateLabel.Text = text;
            _stateLabel.ForeColor = OnSurfaceVariant;

            bool active = _sendToggle.Checked && _deviceReachable;
            _tray.Icon = CreateIcon(active ? Primary : OnSurfaceVariant);
            // NotifyIcon erlaubt höchstens 63 Zeichen.
            _tray.Text = text.Length > 63 ? text.Substring(0, 63) : text;
            _sendToggle.ForeColor = _sendToggle.Checked ? Surface : OnSurface;
        }

        // Wie beim Abziehen von Kopfhörern: Reißt die Funkverbindung ab, halten Musik und Videos an.
        private void OnLinkLost()
        {
            if (!_settings.PauseOnLoss) return;
            // lParam: Befehl in den oberen 16 Bit, Quelle (0 = Taste) unten. Läuft über DefWindowProc zur Shell.
            NativeMethods.SendMessage(Handle, NativeMethods.WM_APPCOMMAND, Handle,
                (IntPtr)(NativeMethods.APPCOMMAND_MEDIA_PAUSE << 16));
            ShowFailure("Verbindung zum Empfänger verloren, Wiedergabe pausiert.");
        }

        private void ShowFailure(string message)
        {
            _stateLabel.Text = message;
            _stateLabel.ForeColor = Error;
        }

        // --- Netz (ohne die Oberfläche anzuhalten) ---
        private async Task SearchAsync()
        {
            _searchButton.Enabled = false;
            _searchButton.Text = "…";
            try
            {
                var extra = new List<IPAddress>();
                if (IPAddress.TryParse(_settings.Host, out var current)) extra.Add(current);
                var found = await Task.Run(() => Discovery.Search(extra));

                _deviceBox.Items.Clear();
                foreach (var device in found) _deviceBox.Items.Add(device);
                if (!string.IsNullOrEmpty(_settings.Host))
                {
                    SetCurrentDeviceSelection();
                }
                else if (found.Count == 1)
                {
                    SetCurrentDevice(found[0].Name, found[0].Address.ToString());
                }
                if (found.Count == 0 && string.IsNullOrEmpty(_settings.Host))
                {
                    ShowFailure("Kein Gerät gefunden. Unterwegs erst mit dem WLAN „SkyAudio-…“ verbinden.");
                }
            }
            finally
            {
                _searchButton.Enabled = true;
                _searchButton.Text = "Suchen";
            }
        }

        private void SetCurrentDeviceSelection()
        {
            var match = _deviceBox.Items.Cast<FoundDevice>().FirstOrDefault(d => d.Address.ToString() == _settings.Host);
            if (match != null)
            {
                _settings.DeviceName = match.Name;
                _deviceBox.SelectedItem = match;
            }
            else if (IPAddress.TryParse(_settings.Host, out var address))
            {
                _deviceBox.SelectedIndex = _deviceBox.Items.Add(new FoundDevice { Name = _settings.DeviceName, Address = address });
            }
        }

        private async Task RefreshStatusAsync()
        {
            string host = _settings.Host;
            if (string.IsNullOrEmpty(host)) return;
            Dictionary<string, object> status = null;
            try
            {
                status = await Task.Run(() => DeviceApi.GetStatus(host));
            }
            catch (Exception exception) when (exception is WebException || exception is ArgumentException || exception is InvalidOperationException)
            {
                // nicht erreichbar: wird unten angezeigt
            }
            _deviceReachable = status != null;
            if (status != null)
            {
                _updatingVolume = true;
                // Während des Ziehens (und kurz danach) nicht vom Gerät überschreiben, sonst springt der Regler.
                if ((DateTime.UtcNow - _lastVolumeChange).TotalSeconds > 2 && status.TryGetValue("volume", out var volume))
                {
                    int percent = (int)Math.Round(Convert.ToDouble(volume) * 100);
                    _volume.Value = Math.Max(0, Math.Min(100, percent));
                    _volumeLabel.Text = _volume.Value + " %";
                }
                if (status.TryGetValue("muted", out var muted)) _mute.Checked = Convert.ToBoolean(muted);
                _updatingVolume = false;
            }
            UpdateStateText();
        }

        private void OnVolumeMoved()
        {
            if (_updatingVolume) return;
            _lastVolumeChange = DateTime.UtcNow;
            _volumeLabel.Text = _volume.Value + " %";
            string host = _settings.Host;
            double value = _volume.Value / 100.0;
            if (!string.IsNullOrEmpty(host)) _ = Task.Run(() => IgnoreNetworkErrors(() => DeviceApi.SetVolume(host, value)));
        }

        private void OnMuteChanged()
        {
            if (_updatingVolume) return;
            string host = _settings.Host;
            bool muted = _mute.Checked;
            if (!string.IsNullOrEmpty(host)) _ = Task.Run(() => IgnoreNetworkErrors(() => DeviceApi.SetMuted(host, muted)));
        }

        private static void IgnoreNetworkErrors(Action action)
        {
            try { action(); }
            catch (WebException) { /* Die Statusabfrage zeigt das Problem ohnehin an. */ }
        }

        protected override void OnFormClosing(FormClosingEventArgs e)
        {
            if (!_reallyClosing && e.CloseReason == CloseReason.UserClosing)
            {
                e.Cancel = true;
                Hide();
                return;
            }
            _statusTimer.Stop();
            _engine.Dispose();
            _tray.Visible = false;
            _tray.Dispose();
            base.OnFormClosing(e);
        }
    }
}
