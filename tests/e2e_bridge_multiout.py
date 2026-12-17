# Copyright (c) lezginskiy <xanother-x12@proton.me>
# SPDX-License-Identifier: MIT

# bridge multi output e2e: the session advertises two tiled outputs,
# the bridge maps every instance onto its own rr output and sizes the
# dix root to the union canvas. xrandr must read the real monitor
# layout with origins, and a red root paints both heads of the server
# frame, the head boundary must not clip the x screen

import os
import re
import shutil
import runpy
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tests import core_client as cc  # noqa: E402

SOCK = ROOT / "build" / "x12-bridge-multi.sock"
PPM = ROOT / "build" / "framebuffer-bridge-multi.ppm"
FIFO = ROOT / "build" / "input-bridge-multi.fifo"
OUT = ROOT / "build" / "bridge-multi.stdout"
BRIDGE = ROOT / "build" / "vendor" / "xserver" / "build" / "hw" / "x12" / "Xx12"

# the headless bench runs two heads of W x H, they tile into the
# 2W x H canvas the root covers
mixed = "--mixed" in sys.argv
W, H = (3440, 1440) if mixed else (400, 300)
W2, H2 = (1920, 1080) if mixed else (W,H)
TOTAL = W + W2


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


SERVER_LOG = OUT.with_name("multiout-server.log")


def snapshot():
    # Both heads must pass in the same complete frame. The PPM writer
    # truncates before writing the header, then streams one row at a time.
    try:
        raw = PPM.read_bytes()
    except OSError as err:
        return None, str(err)
    header = f"P6\n{TOTAL} {H}\n255\n".encode()
    if not raw.startswith(header):
        return None, f"unexpected PPM header {raw[:24]!r}, size={len(raw)}"
    size = len(raw)-len(header)
    if size != TOTAL*H*3:
        return None, f"incomplete PPM: {size}/{TOTAL*H*3} bytes"
    pixels = memoryview(raw)[len(header):]
    counts, centers = [], []
    for x0,width,height in ((0,W,H),(W,W2,H2)):
        middle = (height//2*TOTAL + x0 + width//2)*3
        centers.append(bytes(pixels[middle:middle+3]).hex())
        hits = 0
        for y in range(0,height,4):
            start = (y*TOTAL+x0)*3
            for i in range(start,start+width*3,12):
                if pixels[i]>200 and pixels[i+1]<60 and pixels[i+2]<60:
                    hits+=1
        counts.append(hits)
    return counts, f"PPM {TOTAL}x{H} red={counts} center RGB={centers}"


def devices():
    if not mixed or "--cpu" in sys.argv:
        return (), {}
    launcher = runpy.run_path(str(ROOT/"tools/x12-session"))
    rows = list(launcher["cards"]())
    print("DRM inventory",rows,flush=True)
    try:
        card,render = launcher["select_pair"](rows)
    except RuntimeError:
        print("No connected DRM pair, testing default EGL path",flush=True)
        return ("--gpu",), {}
    print("Paired Xx12 and X12",card,render,flush=True)
    return ("--gpu-node",render), {"X12_BRIDGE_CARD":card,"X12_BRIDGE_RENDER_NODE":render}


def main():
    missing = [n for n in ("xrandr","xdpyinfo","xsetroot") if not shutil.which(n)]
    if missing:
        sys.exit("Fedora: sudo dnf install " + " ".join("/usr/bin/"+n for n in missing))
    gpu, settings = devices()
    if "--shm" in sys.argv or "--cpu" in sys.argv:
        settings.update(X12_BRIDGE_GLAMOR="0",X12_BRIDGE_DRI3="0")
        print("Bridge control: shared memory",flush=True)
    PPM.unlink(missing_ok=True)
    OUT.unlink(missing_ok=True)
    FIFO.unlink(missing_ok=True)
    os.mkfifo(FIFO)
    args = ("--input",str(FIFO),"--ppm",str(PPM),"--width",str(W),
            "--height",str(H),"--heads","2") + gpu
    if mixed:
        args += ("--mixed-pair","1920x1080,164999,199983")
    with SERVER_LOG.open("wb") as stream:
        proc = cc.spawn_server(ROOT/"build"/"x12-server",SOCK,extra_args=args,stderr=stream)
    wfd = open_fifo()
    display = free_display()
    xsock = Path(f"/tmp/.X11-unix/X{display}")
    f = open(OUT, "wb")
    bridge = None
    try:
        # the vrr wish must reach every output of the session even on
        # hosts that refuse it later
        bridge = subprocess.Popen(
            [str(BRIDGE), f":{display}", "-ac", "-noreset"],
            stdout=f, stderr=f,
            env={**settings,"LD_LIBRARY_PATH": os.environ.get("LD_LIBRARY_PATH", ""),
                 "PATH": "/usr/bin:/bin",
                 "X12_BRIDGE_SOCKET": str(SOCK),
                 "X12_BRIDGE_MAX_W": str(max(4096,TOTAL)),
                 "X12_BRIDGE_FULLSCREEN": "1", "X12_KMS_LAYOUT": "1",
                 "X12_BRIDGE_VRR": "1"})
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not xsock.exists():
            time.sleep(0.05)
        assert xsock.exists(), "x socket never appeared"

        # the root spans the union canvas of the two heads
        def dims():
            info = subprocess.run(["xdpyinfo", "-display", f":{display}"],
                                  capture_output=True, timeout=10)
            for line in info.stdout.decode(errors="replace").split("\n"):
                if "dimensions" in line:
                    return line.split()[1]
            return "<none>"

        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if dims() == f"{TOTAL}x{H}":
                break
            time.sleep(0.2)
        assert dims() == f"{TOTAL}x{H}", dims()

        # every session monitor rides its own rr output at its origin
        def xrandr_layout():
            info = subprocess.run(["xrandr", "-display", f":{display}"],
                                  capture_output=True, timeout=10)
            assert info.returncode == 0, \
                f"xrandr failed: {info.stderr.decode(errors='replace')[-400:]}"
            outs = []
            for line in info.stdout.decode(errors="replace").split("\n"):
                m = re.search(r"^(\S+) connected (?:primary )?(\d+)x(\d+)\+(\d+)\+(\d+)",
                              line)
                if m:
                    outs.append((m.group(1),
                                 (int(m.group(4)), int(m.group(5)))))
            return outs

        deadline = time.monotonic() + 10
        layout = []
        while time.monotonic() < deadline:
            try:
                layout = xrandr_layout()
            except AssertionError:
                layout = []
            if len(layout) == 2:
                break
            time.sleep(0.2)
        assert len(layout) == 2, layout
        names = [o[0] for o in layout]
        pos = [o[1] for o in layout]
        assert names == ["X12-1", "X12-2"], \
            f"rr output names wrong: {layout}"
        assert pos == [(0, 0), (W, 0)], f"rr output origins wrong: {layout}"

        # A stale saved Xfce layout must not blank the second output.
        subprocess.run(["xrandr", "-display", f":{display}", "--output",
                        "X12-2", "--off"], capture_output=True, timeout=10)
        assert xrandr_layout() == layout and dims() == f"{TOTAL}x{H}"

        if mixed:
            details = subprocess.check_output(["xrandr","-display", f":{display}"],text=True)
            print(details)
            assert "connected primary 3440x1440+0+0" in details
            assert "1920x1080+3440+0" in details
            assert "165.00" in details and "199.98" in details
            from tests.present_clocks import check_clocks
            check_clocks(f":{display}")

        # a red root background paints both heads of the server frame,
        # the head boundary clips nothing
        subprocess.run(["xsetroot", "-display", f":{display}",
                        "-solid", "#ff0000"],
                       check=True, capture_output=True, timeout=10)
        deadline = time.monotonic()+10
        complete = "no complete frame"
        while True:
            counts, state = snapshot()
            if counts is not None:
                complete = state
                if min(counts) >= 100:
                    print(state)
                    break
            if time.monotonic() >= deadline or bridge.poll() is not None or proc.poll() is not None:
                raise AssertionError(f"{state}, last complete: {complete}, "
                                     f"Xx12={bridge.poll()} X12={proc.poll()}")
            time.sleep(.2)

        # the vrr wish went out on every bound output
        deadline = time.monotonic() + 5
        log = ""
        while time.monotonic() < deadline:
            log = OUT.read_text(errors="replace")
            if "vrr requested on 2 of 2 outputs" in log:
                break
            time.sleep(0.1)
        assert "vrr requested on 2 of 2 outputs" in log, log[-500:]

        assert bridge.poll() is None, "bridge died during the multiout e2e"
        assert proc.poll() is None, "x12 server died during the multiout e2e"
        print("e2e bridge multiout: PASS, xrandr reads two outputs at "
              "their origins and the canvas root paints both heads")
    except Exception:
        for path in (SERVER_LOG, OUT):
            print(path.name, path.read_text(errors="replace")[-2400:], file=sys.stderr)
        raise
    finally:
        if bridge:
            bridge.terminate()
            try:
                bridge.wait(timeout=3)
            except subprocess.TimeoutExpired:
                bridge.kill()
        f.close()
        os.close(wfd)
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
        for leftover in (Path(f"/tmp/.X{display}-lock"), xsock, FIFO):
            leftover.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
