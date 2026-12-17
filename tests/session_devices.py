# SPDX-License-Identifier: MIT
import os
from pathlib import Path
import runpy
import subprocess as sp
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
launcher = root / "tools/x12-session"
session = runpy.run_path(str(launcher))
with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    for n in (1, 2):
        (base / f"card{n}/device/drm/renderD{127+n}").mkdir(parents=True)
        (base / f"card{n}/device/driver").symlink_to(base / ("nvidia" if n == 2 else "amdgpu"))
        port = base / f"card{n}-DP-1"
        port.mkdir()
        (port / "status").write_text("connected" if n == 2 else "disconnected")
    assert list(session["cards"](base)) == [
        ("card1", "amdgpu", ["renderD128"], []),
        ("card2", "nvidia", ["renderD129"], ["card2-DP-1"])]
    os.environ["XDG_STATE_HOME"] = tmp
    with session["session_log"]() as log:
        assert Path(log.name).stat().st_mode & 0o777 == 0o600
    for var in ("DISPLAY", "WAYLAND_DISPLAY"):
        env = dict(os.environ, DISPLAY="", WAYLAND_DISPLAY="")
        env[var] = "test"
        p = sp.run([sys.executable, launcher, "--kms"], env=env, capture_output=True, text=True)
        assert p.returncode and var in p.stderr and "Ctrl+Alt+F3" in p.stderr, p.stderr
print("Session devices: PASS (simulated dual GPU, private log, X11/Wayland guards)")
