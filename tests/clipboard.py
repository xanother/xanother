"""Small UTF-8 transfer between unrelated GTK clients in a disposable X12 session."""
import os
import select
import subprocess
import sys

TEXT = "X12 текст αβγ"


def client(mode):
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk, Gdk, GLib
    cb = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
    if mode == "owner":
        cb.set_text(TEXT, -1)
        print("ready", flush=True)
        GLib.timeout_add_seconds(15, Gtk.main_quit)
        Gtk.main()
    else:
        value = cb.wait_for_text()
        if value != TEXT:
            raise RuntimeError(f"Unexpected clipboard response {value!r}")


if __name__ == "__main__":
    os.environ["GDK_BACKEND"] = "x11"
    if sys.argv[1:] in (["owner"], ["reader"]):
        client(sys.argv[1])
    elif sys.argv[1:] == ["--disposable"]:
        cmd = [sys.executable, __file__]
        with subprocess.Popen(cmd + ["owner"], stdout=subprocess.PIPE) as owner:
            try:
                if not select.select([owner.stdout], [], [], 5)[0] or owner.stdout.readline() != b"ready\n":
                    raise RuntimeError("Clipboard owner did not start")
                subprocess.run(cmd + ["reader"], timeout=7, check=True)
                print("GTK clipboard UTF-8 PASS")
            finally:
                owner.terminate()
    else:
        sys.exit("Run only in a disposable session with --disposable (replaces clipboard)")
