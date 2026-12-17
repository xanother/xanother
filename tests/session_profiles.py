"""Exercise the session handshake without taking a seat or a DRM device."""
import os
from pathlib import Path
import runpy
import subprocess as sp
import sys
import tempfile
from unittest.mock import patch

root = Path(__file__).resolve().parents[1]
launcher = root / "tools/x12-session"
start = runpy.run_path(str(launcher))["start_kms"]


def handshake(record, **options):
    def spawn(cmd, **kw):
        fd, = kw["pass_fds"]
        assert cmd[-2:] == ["--ready-fd", str(fd)]
        os.write(fd, record)
        return kw["env"]

    with patch.dict(start.__globals__, spawn=spawn), tempfile.TemporaryFile() as log:
        return start(["x12-server"], log, True, **options)


def main():
    read_display = start.__globals__["read_display"]
    with patch("select.select", return_value=([7], [], [])), patch(
            "os.read", side_effect=[b"1", b"2", b"\n", b"3", b""]):
        assert read_display(7) == b"12"
        try:
            read_display(7)
        except RuntimeError:
            pass
        else:
            raise AssertionError("incomplete display reply accepted")
    assert os.access(root / "build/x12-display-check", os.X_OK)
    assert "ready-fd" in sp.check_output([root / "build/x12-server", "--features"],
                                      text=True).split()
    with patch.dict(os.environ, {}, clear=True):
        env, w, h = handshake(b"5360 1440 1", readback=True)
        assert (w, h) == (5360, 1440)
        assert env["X12_GDM_SESSION"] == env["X12_READBACK"] == "1"
        assert env["X12_SW_CURSOR"] == env["X12_NO_SCANOUT"] == "1"
        assert env["X12_VRR"] == "0"
        env, _, _ = handshake(b"5360 1440 1", balanced=True)
        assert "X12_READBACK" not in env and env["X12_SW_CURSOR"] == "1"
        assert env["X12_NO_SCANOUT"] == "1" and env["X12_VRR"] == "0"
        env, _, _ = handshake(b"5360 1440 0", compat=True)
        assert "X12_READBACK" not in env and env["X12_SW_CURSOR"] == "1"
        for record in (b"", b"5360 1440 0", b"0 1440 1", b"9000 1440 1"):
            try:
                handshake(record, readback=True)
            except RuntimeError:
                continue
            raise AssertionError(record)
    for flags in (["--balanced"], ["--compat"], ["--readback"], ["--gdm", "--compat", "--readback"]):
        result = sp.run([sys.executable, launcher, *flags], capture_output=True)
        assert result.returncode == 2, result.stderr
    print("Session profiles: PASS (profiles, readiness, invalid modes)")


if __name__ == "__main__":
    main()
