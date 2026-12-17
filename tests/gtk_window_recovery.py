# SPDX-License-Identifier: MIT
"""Run inside a disposable X12 Xfce session with no other Telegram windows."""
import sys
import subprocess
import gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk, Gdk, GLib

screen = Gdk.Screen.get_default()
assert screen.supports_net_wm_hint(Gdk.Atom.intern('_NET_WM_MOVERESIZE', False))
print("WM", screen.get_window_manager_name(), flush=True)
window = Gtk.Window()
window.set_wmclass("telegram-desktop", "TelegramDesktop")
window.set_default_size(360, 240)
window.move(425, 250)
window.show_all()

def pause():
    loop = GLib.MainLoop()
    GLib.timeout_add(500, loop.quit)
    loop.run()
    screen.get_display().sync()

pause()
dlg = Gtk.AppChooserDialog.new_for_content_type(window, Gtk.DialogFlags.MODAL, 'text/markdown')
GLib.timeout_add(500, lambda: dlg.response(Gtk.ResponseType.CANCEL))
dlg.run()
dlg.hide()
dlg.destroy()
pause()
print("chooser PASS", flush=True)
before = window.get_position()
window.iconify()
pause()
subprocess.run([sys.argv[1], "--telegram"], check=True, timeout=4)
pause()
after = window.get_position()
print("rescue", before, after, window.get_size(), flush=True)
assert after[0] < 110 and after[1] < 130 and before != after
assert not window.get_window().get_state() & Gdk.WindowState.ICONIFIED
window.destroy()
screen.get_display().sync()
print("rescue PASS")
