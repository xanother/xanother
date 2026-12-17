# SPDX-License-Identifier: MIT
"""Use a private Xvfb host, without connecting to the user's display."""
import os
from pathlib import Path
import select
import subprocess as sp
import sys
import tempfile
import time

root = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(os.environ, HOME=tmp, XDG_RUNTIME_DIR=tmp, TMPDIR=tmp)
        env.pop("XAUTHORITY", None)
        host = sp.Popen(["Xvfb", "-displayfd", "1", "-nolisten", "tcp",
                         "-screen", "0", "1024x768x24"], stdout=sp.PIPE, env=env)
        session = None
        try:
            assert select.select([host.stdout], [], [], 5)[0]
            number = host.stdout.readline().strip()
            assert number.isdigit()
            env["DISPLAY"] = ":" + number.decode()
            session = sp.Popen([sys.executable, root / "tools/x12-session",
                                "--size", "800x480", "--", "sh", "-ec",
                                'xdpyinfo | grep "800x480 pixels" && '
                                'xsetroot -solid "#123456" && sleep 2'], env=env)
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and session.poll() is None:
                image = sp.run(["xwd", "-silent", "-name", "X12 - nested desktop"],
                               env=env, capture_output=True, timeout=3)
                # The virtual host has BGRX pixels and an opaque solid background.
                if image.stdout.count(bytes.fromhex("563412")) > 360000:
                    break
                time.sleep(.1)
            else:
                raise AssertionError("no X12 image on outer display")
            assert session.wait(timeout=10) == 0
            assert host.poll() is None
            print("X11 window: PASS (Xx12 pixels and independent session exit)")
        finally:
            if session and session.poll() is None:
                session.terminate()
                session.wait(timeout=8)
            host.terminate()
            host.wait(timeout=5)


if __name__ == "__main__":
    main()
