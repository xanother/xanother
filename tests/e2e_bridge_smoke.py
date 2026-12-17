# Copyright (c) lezginskiy <xanother-x12@proton.me>
# SPDX-License-Identifier: MIT

# bridge smoke e2e: the vendored xserver boots as the x12 ddx,
# completes the hello/welcome handshake against our x12 server, serves
# its x socket and a real x client talks to it end to end

import socket
import struct
import subprocess
import os
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tests import core_client as cc  # noqa: E402

SOCK = ROOT / "build" / "x12-bridge.sock"
PPM = ROOT / "build" / "framebuffer-bridge.ppm"
OUT = ROOT / "build" / "bridge.stdout"
BRIDGE = ROOT / "build" / "vendor" / "xserver" / "build" / "hw" / "x12" / "Xx12"


def free_display():
    # leftover x servers from crashed runs poison a fixed display
    # number, the test picks the first unused one instead
    for n in range(90, 140):
        if not Path(f"/tmp/.X11-unix/X{n}").exists():
            return n
    raise AssertionError("no free x display in 90..139")


def wait_file(path, pattern, deadline_s):
    end = time.monotonic() + deadline_s
    while time.monotonic() < end:
        try:
            if pattern in path.read_text(errors="replace"):
                return
        except FileNotFoundError:
            pass
        time.sleep(0.05)
    body = path.read_text(errors="replace") if path.exists() else "<missing>"
    raise AssertionError(f"timeout waiting for {pattern!r}, got:\n{body[-2000:]}")


def check_damage(xsock):
    # Keep one X connection open and idle after drawing. GetImage or a
    # disconnect would wake the bridge and mask a missing commit flush.
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(3)
        s.connect(str(xsock))
        s.sendall(struct.pack("<BB5H", 108, 0, 11, 0, 0, 0, 0))
        header = s.recv(8, socket.MSG_WAITALL)
        assert header[0] == 1
        data = s.recv(int.from_bytes(header[6:], "little") * 4, socket.MSG_WAITALL)
        base = struct.unpack_from("<I", data, 4)[0]
        vendor = struct.unpack_from("<H", data, 16)[0]
        root = struct.unpack_from("<I", data, 32 + ((vendor + 3) & ~3) + data[21] * 8)[0]
        win, gc = base + 1, base + 2
        s.sendall(struct.pack("<10I", 0x80001, win, root, 0, 800 | (480 << 16),
                              65536, 0, 0, 0x20008, win))
        s.sendall(struct.pack("<5I", 0x50037, gc, win, 4, 0x123456))
        for x, y, w, h, color in [(0, 0, 800, 480, 0x123456), (49, 39, 73, 51, 0x987654)]:
            s.sendall(struct.pack("<4I", 0x40038, gc, 4, color) +
                      struct.pack("<III4HI", 0x50046, win, gc, x, y, w, h, 0x1002b))
            assert s.recv(32, socket.MSG_WAITALL)[0] == 1
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                if PPM.exists():
                    rgb = PPM.read_bytes().split(b"\n", 3)[-1]
                    if len(rgb) == 800 * 480 * 3 and color.to_bytes(3, "big") * w in rgb:
                        break
                time.sleep(.02)
            else:
                raise AssertionError("drawing did not reach X12 while X client was idle")
        assert rgb.count(b"\x98\x76\x54") == 73 * 51
        print("bridge first frame and partial repaint: PASS")


def main():
    if not BRIDGE.is_file():
        sys.exit("Xx12 missing. Install meson and ninja-build, then run sh tools/build.sh")
    PPM.unlink(missing_ok=True)
    OUT.unlink(missing_ok=True)
    proc = cc.spawn_server(ROOT / "build" / "x12-server", SOCK,
                           extra_args=("--ppm", str(PPM),
                                       "--width", "800", "--height", "480"))
    time.sleep(0.3)
    display = free_display()
    xsock = Path(f"/tmp/.X11-unix/X{display}")
    f = open(OUT, "wb")
    bridge = None
    try:
        # noreset: dix would re-run initoutput after the last client
        # leaves, the bridge keeps one session per process lifetime
        bridge = subprocess.Popen(
            [str(BRIDGE), f":{display}", "-ac", "-noreset"],
            stdout=f, stderr=f,
            env={"LD_LIBRARY_PATH": os.environ.get("LD_LIBRARY_PATH", ""),
                 "X12_BRIDGE_GLAMOR": os.environ.get("X12_BRIDGE_GLAMOR", "0"),
                 "PATH": "/usr/bin:/bin",
                 "X12_BRIDGE_SOCKET": str(SOCK),
                 "X12_BRIDGE_CURSOR": "1" if "--cursor" in sys.argv else "0",
                 "X12_BRIDGE_WIDTH": "800",
                 "X12_BRIDGE_HEIGHT": "480"})
        wait_file(OUT, "X12-BRIDGE: screen ready", 15)

        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not xsock.exists():
            time.sleep(0.05)
        assert xsock.exists(), "x socket never appeared"

        if "--damage" in sys.argv:
            check_damage(xsock)

        # a real x client completes a full protocol round trip through
        # dix, over the ddx glue and out to the x12 session
        info = subprocess.run(["xdpyinfo", "-display", f":{display}"],
                              capture_output=True, timeout=10)
        out = info.stdout.decode(errors="replace")
        assert info.returncode == 0, \
            f"xdpyinfo failed: {info.stderr.decode(errors='replace')[-400:]}"
        assert "800x480 pixels" in out, \
            f"root size mismatch: {[l for l in out.split(chr(10)) if 'dimensions' in l]}"

        if "--cursor" in sys.argv:
            wait_file(OUT, "cursor delegated to X12", 5)
            for shape in ("crosshair", "watch", "left_ptr", "xterm"):
                subprocess.run(["xsetroot", "-display", f":{display}", "-cursor_name", shape],
                               timeout=5, check=True)
            time.sleep(.15)
            print("bridge cursor: delegated, four X11 cursor shape requests")
        assert bridge.poll() is None, "bridge exited during the smoke"
        assert proc.poll() is None, "x12 server died during the smoke"
        print("e2e bridge smoke: PASS, ddx handshake, x socket, "
              "xdpyinfo round trip")
    finally:
        if bridge:
            bridge.terminate()
            try:
                bridge.wait(timeout=3)
            except subprocess.TimeoutExpired:
                bridge.kill()
        f.close()
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
        for leftover in (Path(f"/tmp/.X{display}-lock"), xsock):
            leftover.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
