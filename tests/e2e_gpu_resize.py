"""Verify actual headless routing, resize, GL recovery, invalid-device fallback."""
import os
from pathlib import Path
import tempfile
import time
from tests.core_client import spawn_server

ROOT = Path(__file__).resolve().parents[1]


def wait_frame(proc, ppm, w, h):
    expected = f"P6\n{w} {h}\n255\n".encode() + bytes(w*h*3)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and proc.poll() is None:
        if ppm.exists() and ppm.read_bytes() == expected:
            return
        time.sleep(0.01)
    raise AssertionError(f"missing complete frame {w}x{h}")


def run(args):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        fifo, ppm = path / "in", path / "out.ppm"
        os.mkfifo(fifo)
        with open(fifo, "r+b", buffering=0) as pipe:
            proc = spawn_server(ROOT / "build/x12-server", path / "socket",
                                ["--width", 32, "--height", 16, "--input", fifo,
                                 "--ppm", ppm, "--no-libinput", *args])
            try:
                wait_frame(proc, ppm, 32, 16)
                for w, h in [(53, 47), (8193, 2), (53, 47), (32, 16)]:
                    pipe.write(f"resize {w} {h}\n".encode())
                    wait_frame(proc, ppm, w, h)
            finally:
                proc.terminate()
                log = proc.communicate(timeout=5)[1].decode()
            assert proc.returncode == 0, log
            return log


if __name__ == "__main__":
    bad = run(["--gpu-node", "/dev/null"])
    assert "output path=CPU" in bad and "gpu canvas active" not in bad, bad
    log = run(["--gpu"])
    if "gpu canvas active" not in log:
        print("GPU resize: SKIP (no GL context), CPU fallback PASS")
    else:
        assert "GL_VENDOR=" in log and "GL_RENDERER=" in log, log
        assert log.count("output path=GL -> CPU readback") == 4, log
        assert log.count("output path=CPU") == 1, log
        print("GPU resize: PASS (invalid device, GL, oversized CPU fallback, GL recovery)")
