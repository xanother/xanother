# SPDX-License-Identifier: MIT
"""Wheel routing through the outer display, X12, Xx12 and xev."""
import ctypes as c
import os
from pathlib import Path
import re
import select
import subprocess as sp
import sys
import tempfile
import time

root = Path(__file__).resolve().parents[1]


def main():
    lib = c.CDLL("libX11.so.6")
    xt = c.CDLL("libXtst.so.6")
    lib.XOpenDisplay.restype = c.c_void_p
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(os.environ, HOME=tmp, TMPDIR=tmp, XDG_RUNTIME_DIR=tmp)
        env.pop("XAUTHORITY", None)
        with sp.Popen(["Xvfb", "-displayfd", "1", "-nolisten", "tcp", "-screen",
                       "0", "1024x768x24"], stdout=sp.PIPE, env=env) as host:
            child = None
            try:
                assert select.select([host.stdout], [], [], 5)[0]
                num = host.stdout.readline().strip()
                assert num.isdigit()
                env["DISPLAY"] = ":" + num.decode()
                d = c.c_void_p(lib.XOpenDisplay(env["DISPLAY"].encode()))
                assert d.value
                path = Path(tmp) / "events"
                with path.open("wb") as out:
                    child = sp.Popen([sys.executable, root / "tools/x12-session",
                                      "--size", "800x480", "--", "stdbuf", "-oL",
                                      "xev", "-geometry", "200x200+0+0"], env=env, stdout=out)
                    deadline = time.monotonic() + 15
                    while b"MapNotify" not in path.read_bytes():
                        assert child.poll() is None and time.monotonic() < deadline
                        time.sleep(.05)
                    xt.XTestFakeMotionEvent(d, 0, 50, 80, 0)
                    for button in (4, 5, 6, 7, 1):
                        for down in (1, 0):
                            xt.XTestFakeButtonEvent(d, button, down, 40)
                    lib.XSync(d, 0)
                    lib.XCloseDisplay(d)
                    for _ in range(60):
                        buttons = re.findall(rb"button (\d+),", path.read_bytes())
                        if len(buttons) >= 10:
                            break
                        time.sleep(.05)
                    assert list(map(int, buttons)) == [4,4,5,5,6,6,7,7,1,1], buttons
                    print("Nested wheel routing: PASS (four directions and left button)")
            finally:
                host.terminate()
                if child and child.poll() is None:
                    child.terminate()
                    child.wait(timeout=10)


if __name__ == "__main__":
    main()
