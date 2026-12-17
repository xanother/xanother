# Copyright (c) lezginskiy <xanother-x12@proton.me>
# SPDX-License-Identifier: MIT

# scroll e2e against the real bridge: the wheel must reach the window
# under a stationary cursor, including right after the browser-like
# "tab switch" - the window under the cursor destroyed and a fresh one
# mapped in its place without any pointer motion between the wheels

import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tests import core_client as cc  # noqa: E402

SOCK = ROOT / "build" / "x12-bridge-scroll.sock"
PPM = ROOT / "build" / "framebuffer-bridge-scroll.ppm"
FIFO = ROOT / "build" / "input-bridge-scroll.fifo"
OUT = ROOT / "build" / "bridge-scroll.stdout"
CLIENT_LOG = ROOT / "build" / "bridge-scroll-client.log"
CLIENT_BIN = ROOT / "build" / "c_scroll_client"
BRIDGE = ROOT / "build" / "vendor" / "xserver" / "build" / "hw" / "x12" / "Xx12"


def free_display():
    for n in range(90, 140):
        if not Path(f"/tmp/.X11-unix/X{n}").exists():
            return n
    raise AssertionError("no free x display in 90..139")


def open_fifo():
    deadline = time.time() + 5
    while time.time() < deadline:
        try:
            return os.open(str(FIFO), os.O_WRONLY | os.O_NONBLOCK)
        except OSError:
            time.sleep(0.02)
    raise AssertionError("input fifo never opened")


def read_log():
    try:
        return CLIENT_LOG.read_text()
    except OSError:
        return ""


def wait_for(text, timeout=8.0, *, offset=0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if text in read_log()[offset:]:
            return True
        time.sleep(0.05)
    return False


def drain(notafter=0.6):
    # let in-flight events land before the next measurement
    time.sleep(notafter)


def ppm_count(rgb, timeout=6.0):
    # count pixels of an exact rgb triple in the framebuffer ppm; a
    # torn read just means one more beat, the file is rewritten live
    deadline = time.monotonic() + timeout
    pat = bytes(rgb)
    while time.monotonic() < deadline:
        try:
            raw = PPM.read_bytes()
            head, _, rest = raw.partition(b"255\n")
            dims = head.split(b"\n")[1].split()
            w, h = int(dims[0]), int(dims[1])
            if len(rest) == w * h * 3:
                return rest.count(pat)
        except (OSError, IndexError, ValueError):
            pass
        time.sleep(0.05)
    return -1


def ppm_wait(rgb, minimum, timeout=20.0):
    # wait until the color reaches the frame, return the latency
    start = time.monotonic()
    deadline = start + timeout
    pat = bytes(rgb)
    last = -1
    while time.monotonic() < deadline:
        try:
            raw = PPM.read_bytes()
            head, _, rest = raw.partition(b"255\n")
            dims = head.split(b"\n")[1].split()
            w, h = int(dims[0]), int(dims[1])
            if len(rest) == w * h * 3:
                last = rest.count(pat)
                if last >= minimum:
                    return time.monotonic() - start
        except (OSError, IndexError, ValueError):
            pass
        time.sleep(0.05)
    return None


def wheel(wfd, notches=1, down=True):
    # one notch of the vertical wheel: 256 units of fixed24p8,
    # positive is down which is the button 5 direction
    lines = []
    for _ in range(notches):
        lines.append("axis vertical %d" % (256 if down else -256))
    os.write(wfd, ("\n".join(lines) + "\n").encode())


def wheel_text(down=True, notches=1):
    button = 5 if down else 4
    return (f"press {button}\nrelease {button}\n") * notches


def main():
    subprocess.run(["cc", "-Wall", "-Wextra", str(ROOT / "tests" / "c_scroll_client.c"),
                    "-o", str(CLIENT_BIN), "-lX11"], check=True)
    PPM.unlink(missing_ok=True)
    OUT.unlink(missing_ok=True)
    FIFO.unlink(missing_ok=True)
    os.mkfifo(FIFO)
    proc = cc.spawn_server(ROOT / "build" / "x12-server", SOCK,
                           extra_args=("--input", str(FIFO),
                                       "--ppm", str(PPM),
                                       "--width", "800", "--height", "480"))
    wfd = open_fifo()

    def send(line):
        os.write(wfd, (line + "\n").encode())

    display = free_display()
    xsock = Path(f"/tmp/.X11-unix/X{display}")
    f = open(OUT, "wb")
    bridge = None
    client = None
    ok = False
    try:
        bridge = subprocess.Popen(
            [str(BRIDGE), f":{display}", "-ac", "-noreset"],
            stdout=f, stderr=f,
            env={"LD_LIBRARY_PATH": os.environ.get("LD_LIBRARY_PATH", ""),
                 "X12_BRIDGE_GLAMOR": os.environ.get("X12_BRIDGE_GLAMOR", "0"),
                 # the wheel debug passthrough: the session log then
                 # shows whether the notches ever left the seat
                 "X12_BRIDGE_INPUT_DEBUG":
                     os.environ.get("X12_BRIDGE_INPUT_DEBUG", ""),
                 "PATH": "/usr/bin:/bin",
                 "X12_BRIDGE_SOCKET": str(SOCK),
                 "X12_BRIDGE_WIDTH": "768",
                 "X12_BRIDGE_HEIGHT": "448"})
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not xsock.exists():
            time.sleep(0.05)
        assert xsock.exists(), "x socket never appeared"
        time.sleep(1.0)

        client = subprocess.Popen(
            [str(CLIENT_BIN), f":{display}", str(CLIENT_LOG)],
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)
        assert wait_for("ready\n"), "client window never mapped"

        # pointer over the client window, the click settles focus
        send("motion 150 150")
        time.sleep(0.3)
        send("button 1 press\nbutton 1 release")
        time.sleep(0.3)

        # The plain wheel over a stationary cursor
        wheel(wfd)
        assert wait_for(wheel_text(True)), \
            "wheel never reached the window: " + read_log()
        print("Wheel over window: OK")

        # The tab switch - the window under the cursor dies,
        # a fresh one maps at the same place, no motion in between
        mark = len(read_log())
        client.stdin.write(b"switch\n")
        client.stdin.flush()
        assert wait_for("switched\n", offset=mark), "switch command lost"
        time.sleep(0.8)

        mark = len(read_log())
        wheel(wfd)
        assert wait_for(wheel_text(True), offset=mark), \
            "wheel after tab switch never reached the new window: " + read_log()
        print("Wheel after tab switch: OK")

        # Remap storm plus wheel, the redraw flood case
        client.stdin.write(b"unmap\n")
        client.stdin.flush()
        assert wait_for("remapped\n"), "remap lost"
        time.sleep(0.5)
        wheel(wfd, notches=4)
        assert wait_for(wheel_text(True, 4)), \
            "wheel after remap incomplete: " + read_log()
        drain()
        print("Wheel after remap: OK")

        # Fast wheel burst, press and release must stay paired
        mark = len(read_log())
        wheel(wfd, notches=10)
        time.sleep(1.2)
        log = read_log()[mark:]
        presses = log.count("press 5")
        releases = log.count("release 5")
        assert presses == releases == 10, \
            f"burst pairing broken: {presses} press / {releases} release\n{log}"
        print("Wheel burst pairing: OK")

        # Wheel after the burst without motion, the stuck case
        mark = len(read_log())
        wheel(wfd)
        assert wait_for(wheel_text(True), offset=mark), \
            "wheel after burst dead: " + read_log()
        drain()
        print("Wheel after burst: OK")

        # The up direction still works after all the traffic
        wheel(wfd, down=False)
        assert wait_for(wheel_text(False)), \
            "wheel up dead after traffic: " + read_log()
        drain()
        print("Wheel up after traffic: OK")

        # The pixel path - a full repaint must land in the frame
        client.stdin.write(b"paint FF0000\n")
        client.stdin.flush()
        t = ppm_wait(b"\xff\x00\x00", 30000)
        assert t is not None, "full repaint never reached the frame"
        print(f"Full repaint lands: OK ({t:.1f}s latency)")

        # Tab switch, then repaint the fresh window
        mark = len(read_log())
        client.stdin.write(b"switch\n")
        client.stdin.flush()
        assert wait_for("switched\n", offset=mark), "switch lost"
        time.sleep(0.5)
        client.stdin.write(b"paint 0000FF\n")
        client.stdin.flush()
        t = ppm_wait(b"\x00\x00\xff", 30000)
        assert t is not None, "repaint after tab switch never reached the frame"
        print(f"Repaint after tab switch: OK ({t:.1f}s latency)")

        # The scroll itself - a self copy with an exposed strip
        client.stdin.write(b"scrollstep 00FF00\n")
        client.stdin.flush()
        t = ppm_wait(b"\x00\xff\x00", 6000)
        assert t is not None, "scrolled strip never reached the frame"
        print(f"Self-copy scroll strip: OK ({t:.1f}s latency)")

        # Continuous scrolling, the strip must grow
        lat = []
        for i in range(4):
            client.stdin.write(b"scrollstep 00FF00\n")
            client.stdin.flush()
            t = ppm_wait(b"\x00\xff\x00", 6000 * (i + 2))
            assert t is not None, f"continuous scroll stalled at step {i + 1}"
            lat.append(t)
        print(f"Continuous scroll: OK (latencies {[f'{x:.1f}s' for x in lat]})")

        # Fractional horizontal movement is carried through DIX. Legacy
        # clients see one pair when the accumulated value crosses a step.
        mark = len(read_log())
        send("axis horizontal 128")
        drain(0.2)
        assert "press 7" not in read_log()[mark:]
        send("axis horizontal 128")
        assert wait_for("release 7\n", offset=mark)
        assert read_log()[mark:] == "press 7\nrelease 7\n"
        print("Fractional horizontal wheel: OK")

        # A burst must arrive in full without requiring another wheel sample.
        mark = len(read_log())
        send("axis vertical 25600")
        expected = wheel_text(True, 100)
        assert wait_for(expected, offset=mark)
        assert read_log()[mark:] == expected
        print("Complete wheel burst: OK")

        # An application can warp the X11 sprite while the physical
        # pointer stays over the window. The wheel follows the seat.
        mark = len(read_log())
        client.stdin.write(b"warp\n")
        client.stdin.flush()
        assert wait_for("warped\n", offset=mark)
        mark = len(read_log())
        wheel(wfd)
        assert wait_for(wheel_text(True), offset=mark)
        print("Wheel follows the physical cursor after an X11 warp: OK")

        client.stdin.write(b"quit\n")
        client.stdin.flush()
        ok = True
        print("scroll: PASS")
        return 0
    finally:
        if client and client.poll() is None:
            try:
                client.stdin.write(b"quit\n")
                client.stdin.flush()
            except OSError:
                pass
            try:
                client.wait(timeout=3)
            except subprocess.TimeoutExpired:
                client.kill()
        if bridge and bridge.poll() is None:
            bridge.terminate()
            try:
                bridge.wait(timeout=3)
            except subprocess.TimeoutExpired:
                bridge.kill()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)
        f.close()
        if not ok:
            print("bridge log tail:", flush=True)
            try:
                print(OUT.read_text(errors="replace")[-2000:])
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
