#!/usr/bin/env python3
"""SkyAudio als GTK4/libadwaita-App für Linux-Desktops ohne Noctalia (GNOME, KDE, …).

Dieselben Funktionen wie das Noctalia-Panel (plugin/skyaudio/panel.luau): Senden an/aus, Lautstärke und Stumm am
Empfänger, Stream-Zustand, Geräte suchen und wählen, Audio-Passwort, Pausieren bei Verbindungsverlust. Die Arbeit
macht derselbe Hintergrunddienst skyaudiod.py (PipeWire-Senke, Senden, Standard-Ausgang). Die App spricht ihn über
seinen Socket an und startet ihn nur, wenn er noch nicht läuft: Ein zweiter Dienst würde den ersten beenden.

Nach dem Schließen des Fensters sendet der Dienst weiter, wie die Windows-App im Infobereich.
"""
import importlib.util
import os
import subprocess
import sys
import threading
import time

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, GLib, Gtk  # noqa: E402

APP_ID = "de.skye.SkyAudio"
HERE = os.path.dirname(os.path.realpath(__file__))
DAEMON = os.path.join(HERE, "..", "plugin", "skyaudio", "skyaudiod.py")
AUTOSTART_FILE = os.path.join(os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config")),
                              "autostart", "skyaudio-dienst.desktop")
NOCTALIA_PLUGIN = os.path.join(os.environ.get("XDG_DATA_HOME", os.path.expanduser("~/.local/share")),
                               "noctalia", "plugins", "skyaudio")
VOLUME_HOLD_SECONDS = 2.0  # so lange nach dem Ziehen überschreibt die Abfrage den Regler nicht


def load_daemon_module():
    """skyaudiod.py als Modul laden: send_command und SOCKET_PATH sind dort schon fertig."""
    spec = importlib.util.spec_from_file_location("skyaudiod", DAEMON)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


daemon = load_daemon_module()


def run_in_background(work, done=None):
    """Socket-Aufrufe blockieren bis zu 6 s; nie im UI-Thread. done(Ergebnis) läuft danach wieder im UI-Thread."""
    def runner():
        result = work()
        if done is not None:
            GLib.idle_add(done, result)
    threading.Thread(target=runner, daemon=True).start()


def stream_rows(device: dict) -> list[tuple[str, str]]:
    """Zeilen der Karte "Stream", genau wie panel.luau (streamCard) und die Windows-/Android-App."""
    stream = device.get("stream") or {}
    state = stream.get("state")
    rows = [("Zustand", {"playing": "Spielt", "buffering": "Puffert", "idle": "Wartet auf Ton"}.get(state, "–"))]
    if state not in (None, "idle"):
        rows.append(("Format", f"{(stream.get('rate') or 0) / 1000:.1f} kHz · {stream.get('bits') or 16} Bit"))
        rows.append(("Puffer", f"{stream.get('fillMs') or 0:.0f} / {stream.get('targetMs') or 0:.0f} ms"))
    rows.append(("Aussetzer", str(stream.get("underruns") or 0)))
    battery = device.get("battery") or {}
    if battery.get("present"):
        rows.append(("Akku", f"{battery.get('percent') or 0} % · {battery.get('volts') or 0:.2f} V"))
    wifi = device.get("wifi") or {}
    if wifi.get("mode") == "sta":
        rows.append(("WLAN", f"{wifi.get('ssid') or '?'} · {wifi.get('rssi') or 0} dBm"))
    elif wifi.get("mode") == "ap":
        rows.append(("WLAN", "Hotspot " + (wifi.get("apSsid") or "")))
    return rows


def subtitle(snapshot: dict) -> str:
    """Zeile unter dem Titel, dieselben Zustände wie im Panel."""
    if snapshot.get("problem"):
        return snapshot["problem"]
    if not snapshot.get("enabled"):
        return "Senden ist aus"
    if not snapshot.get("host"):
        return "Bitte einen Empfänger wählen"
    if snapshot.get("asleep"):
        # Akku-Tiefschlaf: Ton geht trotzdem hin und weckt den Empfänger beim nächsten Aufwachen
        return f"Empfänger schläft (Akku) – Ton weckt ihn in höchstens {snapshot.get('sleepIntervalS', '?')} s"
    if not snapshot.get("reachable"):
        return "Empfänger nicht erreichbar"
    device = snapshot.get("device") or {}
    return "Ton läuft über " + (device.get("name") or snapshot.get("host"))


class Window(Adw.ApplicationWindow):
    def __init__(self, app: Adw.Application):
        super().__init__(application=app, title="SkyAudio", default_width=460, default_height=780)
        self.snapshot: dict = {}
        self.rendering = False          # Render() löst die eigenen Signale nicht als Bedienung aus
        self.volume_changed_at = 0.0
        self.volume_timer = 0
        self.device_list_key = None
        self.service_started = False

        # Kopf: Titel/Zustand und Hauptschalter "Senden"
        self.title = Adw.WindowTitle(title="SkyAudio", subtitle="Verbinde mit dem Dienst …")
        header = Adw.HeaderBar(title_widget=self.title)
        self.send_switch = Gtk.Switch(valign=Gtk.Align.CENTER, tooltip_text="Senden an/aus")
        self.send_switch.connect("notify::active", self.on_send_toggled)
        header.pack_end(self.send_switch)

        self.banner = Adw.Banner(revealed=False)
        page = Adw.PreferencesPage()
        self.build_volume(page)
        self.build_stream(page)
        self.build_devices(page)
        self.build_security(page)
        self.build_pc(page)

        content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        content.append(self.banner)
        content.append(page)
        view = Adw.ToolbarView(content=content)
        view.add_top_bar(header)
        self.toast_overlay = Adw.ToastOverlay(child=view)
        self.set_content(self.toast_overlay)

        self.poll()
        GLib.timeout_add_seconds(1, self.poll)

    # --- Aufbau ---

    def build_volume(self, page):
        self.volume_group = Adw.PreferencesGroup(title="Lautstärke am Empfänger")
        row = Adw.ActionRow(title="Lautstärke")
        self.volume_scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 1)
        self.volume_scale.set_hexpand(True)
        self.volume_scale.set_draw_value(True)
        self.volume_scale.set_value_pos(Gtk.PositionType.RIGHT)
        self.volume_scale.set_size_request(220, -1)
        self.volume_scale.connect("value-changed", self.on_volume_changed)
        row.add_suffix(self.volume_scale)
        self.volume_group.add(row)
        self.mute_row = Adw.SwitchRow(title="Stumm")
        self.mute_row.connect("notify::active", self.on_mute_toggled)
        self.volume_group.add(self.mute_row)
        page.add(self.volume_group)

    def build_stream(self, page):
        self.stream_group = Adw.PreferencesGroup(title="Stream")
        self.stream_rows: dict[str, Adw.ActionRow] = {}
        for label in ("Zustand", "Format", "Puffer", "Aussetzer", "Akku", "WLAN"):
            row = Adw.ActionRow(title=label)
            value = Gtk.Label(css_classes=["dim-label"], selectable=True)
            row.add_suffix(value)
            row.value = value
            self.stream_rows[label] = row
            self.stream_group.add(row)
        web = Adw.ButtonRow(title="Equalizer und Einstellungen im Browser", end_icon_name="adw-external-link-symbolic")
        web.connect("activated", lambda _row: self.command("open-web"))
        self.stream_group.add(web)
        self.pause_row = Adw.SwitchRow(title="Bei Verbindungsverlust pausieren",
                                       subtitle="Wie beim Abziehen von Kopfhörern: Musik und Videos halten an.")
        self.pause_row.connect("notify::active", self.on_pause_toggled)
        self.stream_group.add(self.pause_row)
        # Hi-Res: Senke mit 96 kHz (bis 24 Bit verlustfrei); wie der Schalter im Noctalia-Panel
        self.hires_row = Adw.SwitchRow(title="Hi-Res (96 kHz)",
                                       subtitle="Verlustfrei bis 24 Bit. Braucht guten Funk und Firmware mit 96 kHz.")
        self.hires_row.connect("notify::active", self.on_hires_toggled)
        self.stream_group.add(self.hires_row)
        page.add(self.stream_group)

    def build_devices(self, page):
        self.devices_group = Adw.PreferencesGroup(title="Geräte")
        suffix = Gtk.Box(spacing=6)
        self.search_spinner = Adw.Spinner(visible=False)
        search = Gtk.Button(icon_name="view-refresh-symbolic", tooltip_text="Neu suchen", css_classes=["flat"])
        search.connect("clicked", lambda _b: self.command("scan"))
        suffix.append(self.search_spinner)
        suffix.append(search)
        self.devices_group.set_header_suffix(suffix)
        self.device_rows: list[Gtk.Widget] = []
        self.manual_row = Adw.EntryRow(title="Adresse von Hand, z. B. 192.168.4.1", show_apply_button=True)
        self.manual_row.connect("apply", self.on_manual_apply)
        self.devices_group.add(self.manual_row)
        page.add(self.devices_group)

    def build_security(self, page):
        group = Adw.PreferencesGroup(title="Verschlüsselung")
        self.key_state = Adw.ActionRow(title="Aus: Der Ton geht offen durchs WLAN.")
        group.add(self.key_state)
        self.key_row = Adw.PasswordEntryRow(title="Audio-Passwort (mind. 8 Zeichen)", show_apply_button=True)
        self.key_row.connect("apply", self.on_key_apply)
        group.add(self.key_row)
        self.key_off = Adw.ButtonRow(title="Verschlüsselung aus", css_classes=["destructive-action"])
        self.key_off.connect("activated", lambda _row: self.command("set-key", ""))
        group.add(self.key_off)
        page.add(group)

    def build_pc(self, page):
        group = Adw.PreferencesGroup(title="Dieser PC")
        if os.path.exists(NOCTALIA_PLUGIN):
            # Unter SkyOS startet Noctalia den Dienst selbst; ein zweiter Autostart würde ihn verdrängen
            group.add(Adw.ActionRow(title="Der Dienst startet mit Noctalia", subtitle="SkyOS: Leistensymbol neben der Uhr"))
        else:
            self.autostart_row = Adw.SwitchRow(title="Dienst mit der Anmeldung starten",
                                               subtitle="Dann sendet der PC auch ohne geöffnetes Fenster.",
                                               active=os.path.exists(AUTOSTART_FILE))
            self.autostart_row.connect("notify::active", self.on_autostart_toggled)
            group.add(self.autostart_row)
        group.add(Adw.ActionRow(title="Ton des PCs",
                                subtitle="Beim Einschalten wird SkyAudio zum Standard-Ausgang; beim Ausschalten "
                                         "kommt der vorherige zurück."))
        page.add(group)

    # --- Dienst ---

    def poll(self) -> bool:
        def done(reply):
            if reply.get("ok") is False and "läuft nicht" in reply.get("error", ""):
                self.start_service()
            else:
                self.snapshot = reply
                self.render()
            return False
        run_in_background(lambda: daemon.send_command({"cmd": "status", "args": []}), done)
        return True  # weiter jede Sekunde

    def start_service(self):
        """Dienst einmal im Hintergrund starten (eigene Sitzung: läuft nach dem Schließen weiter)."""
        if self.service_started:
            self.title.set_subtitle("SkyAudio-Dienst startet nicht. Ist python3 und PipeWire da?")
            return
        self.service_started = True
        self.title.set_subtitle("Starte den SkyAudio-Dienst …")
        subprocess.Popen([sys.executable, DAEMON, "daemon"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)

    def command(self, name: str, *args: str):
        def done(reply):
            if reply.get("ok") is False:
                self.toast_overlay.add_toast(Adw.Toast(title=reply.get("error", "Fehler")))
            self.poll()
            return False
        run_in_background(lambda: daemon.send_command({"cmd": name, "args": list(args)}), done)

    # --- Anzeige ---

    def render(self):
        self.rendering = True
        try:
            snap = self.snapshot
            device = snap.get("device") or {}
            self.title.set_title(device.get("name") or "SkyAudio")
            self.title.set_subtitle(subtitle(snap))
            self.send_switch.set_active(bool(snap.get("enabled")))

            key_problem = (device.get("stream") or {}).get("encrypted") and not snap.get("keySet") and snap.get("enabled")
            if device.get("lowBattery"):
                self.banner.set_title("Akku des Empfängers fast leer: Er sendet mit weniger Leistung. Bitte laden.")
            elif key_problem:
                self.banner.set_title("Der Empfänger verlangt ein Audio-Passwort. Bitte unten eintragen.")
            self.banner.set_revealed(bool(device.get("lowBattery") or key_problem))

            reachable = bool(snap.get("reachable"))
            self.volume_group.set_visible(reachable)
            self.stream_group.set_visible(reachable)
            if reachable:
                if time.monotonic() - self.volume_changed_at > VOLUME_HOLD_SECONDS:
                    self.volume_scale.set_value(device.get("volume") or 0)
                self.mute_row.set_active(bool(device.get("muted")))
                values = dict(stream_rows(device))
                for label, row in self.stream_rows.items():
                    row.set_visible(label in values)
                    row.value.set_label(values.get(label, ""))
            self.pause_row.set_active(snap.get("pauseOnLoss", True) is not False)
            self.hires_row.set_active(bool(snap.get("hires")))

            self.render_devices()
            self.search_spinner.set_visible(bool(snap.get("scanning")))

            key_set = bool(snap.get("keySet"))
            self.key_state.set_title("Ton wird verschlüsselt gesendet (AES-256)." if key_set
                                     else "Der Empfänger verlangt ein Passwort." if key_problem
                                     else "Aus: Der Ton geht offen durchs WLAN.")
            self.key_row.set_title("Gespeichert; neues Passwort ändert es" if key_set else "Audio-Passwort (mind. 8 Zeichen)")
            self.key_off.set_visible(key_set)
        finally:
            self.rendering = False

    def render_devices(self):
        found = list(self.snapshot.get("found") or [])
        host = self.snapshot.get("host") or ""
        # Gewähltes Gerät immer zeigen, auch wenn die Suche es gerade nicht fand
        if host and all(d.get("ip") != host for d in found):
            found.insert(0, {"ip": host, "name": (self.snapshot.get("device") or {}).get("name") or host})
        key = (tuple((d.get("ip"), d.get("name")) for d in found), host, bool(self.snapshot.get("scanning")))
        if key == self.device_list_key:
            return  # unverändert: nicht neu aufbauen, sonst flackert die Liste jede Sekunde
        self.device_list_key = key
        for row in self.device_rows:
            self.devices_group.remove(row)
        self.device_rows = []
        group_button = None
        for device in found:
            row = Adw.ActionRow(title=device.get("name") or device["ip"], subtitle=device["ip"], activatable=True)
            check = Gtk.CheckButton(active=device["ip"] == host, valign=Gtk.Align.CENTER)
            if group_button is None:
                group_button = check
            else:
                check.set_group(group_button)
            row.add_prefix(check)
            row.set_activatable_widget(check)
            check.connect("toggled", self.on_device_toggled, device["ip"])
            self.device_rows.append(row)
        if not found:
            text = "Suche läuft …" if self.snapshot.get("scanning") else \
                "Kein Gerät gefunden. Unterwegs: erst mit dem WLAN „SkyAudio-…“ verbinden."
            self.device_rows.append(Adw.ActionRow(title=text, css_classes=["dim-label"]))
        # Vor dem Eingabefeld einreihen: Gruppe neu befüllen
        self.devices_group.remove(self.manual_row)
        for row in self.device_rows:
            self.devices_group.add(row)
        self.devices_group.add(self.manual_row)

    # --- Bedienung ---

    def on_send_toggled(self, switch, _param):
        if not self.rendering:
            self.command("enable" if switch.get_active() else "disable")

    def on_volume_changed(self, scale):
        if self.rendering:
            return
        self.volume_changed_at = time.monotonic()
        # Beim Ziehen höchstens alle 150 ms senden (wie throttled() in der Weboberfläche)
        if self.volume_timer:
            GLib.source_remove(self.volume_timer)

        def send():
            self.volume_timer = 0
            self.command("volume", str(int(scale.get_value())))
            return False
        self.volume_timer = GLib.timeout_add(150, send)

    def on_mute_toggled(self, row, _param):
        if not self.rendering:
            self.command("mute", "1" if row.get_active() else "0")

    def on_pause_toggled(self, row, _param):
        if not self.rendering:
            self.command("pause-on-loss", "1" if row.get_active() else "0")

    def on_hires_toggled(self, row, _param):
        if not self.rendering:
            self.command("hires", "1" if row.get_active() else "0")

    def on_device_toggled(self, check, ip):
        if not self.rendering and check.get_active() and ip != self.snapshot.get("host"):
            self.command("select", ip)

    def on_manual_apply(self, row):
        text = row.get_text().strip()
        if text:
            self.command("select", text)
            row.set_text("")

    def on_key_apply(self, row):
        key = row.get_text()
        if 0 < len(key) < 8:
            self.toast_overlay.add_toast(Adw.Toast(title="Das Audio-Passwort braucht mindestens 8 Zeichen"))
            return
        self.command("set-key", key)  # über den Socket (nur für diesen Nutzer lesbar), nie als Befehlszeile
        row.set_text("")

    def on_autostart_toggled(self, row, _param):
        if self.rendering:
            return
        if row.get_active():
            os.makedirs(os.path.dirname(AUTOSTART_FILE), exist_ok=True)
            with open(AUTOSTART_FILE, "w", encoding="utf-8") as file:
                file.write("[Desktop Entry]\nType=Application\nName=SkyAudio-Dienst\n"
                           f"Exec=python3 \"{os.path.realpath(DAEMON)}\" daemon\nNoDisplay=true\n"
                           "X-GNOME-Autostart-enabled=true\n")
        elif os.path.exists(AUTOSTART_FILE):
            os.remove(AUTOSTART_FILE)


class App(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID)

    def do_activate(self):
        # Einzelne Instanz: Ein zweiter Start holt das vorhandene Fenster nach vorn (GApplication)
        window = self.props.active_window or Window(self)
        window.present()


if __name__ == "__main__":
    sys.exit(App().run(sys.argv))
