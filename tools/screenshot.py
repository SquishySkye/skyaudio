#!/usr/bin/env python3
"""Bildschirmfoto einer Seite mit WebKitGTK. Unsichtbar aufrufen über einen eigenen X-Server:
    xvfb-run -a tools/screenshot.py <url> <breite> <höhe> <datei.png>
"""
import sys

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("WebKit", "6.0")
from gi.repository import GLib, Gtk, WebKit  # noqa: E402

url, width, height, output = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]


def on_activate(app: Gtk.Application) -> None:
    window = Gtk.ApplicationWindow(application=app, default_width=width, default_height=height)
    view = WebKit.WebView()
    view.set_size_request(width, height)
    window.set_child(view)
    window.present()

    def snapshot_done(source, result) -> None:
        source.get_snapshot_finish(result).save_to_png(output)
        app.quit()

    def take_snapshot() -> bool:
        view.get_snapshot(WebKit.SnapshotRegion.VISIBLE, WebKit.SnapshotOptions.NONE, None, snapshot_done)
        return False

    def on_load(_view, event) -> None:
        if event == WebKit.LoadEvent.FINISHED:
            GLib.timeout_add(2500, take_snapshot)  # Seite holt ihre Daten nach dem Laden

    view.connect("load-changed", on_load)
    view.load_uri(url)


application = Gtk.Application()
application.connect("activate", on_activate)
sys.exit(application.run([]))
