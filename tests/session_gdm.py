# SPDX-License-Identifier: MIT
"""GDM launcher tests without a seat. The readiness check uses the real server."""
from pathlib import Path
import io
import os
import runpy
import tempfile
from unittest.mock import patch

root = Path(__file__).resolve().parents[1]
api = runpy.run_path(str(root / "tools/x12-session"))
login = api["await_login"]
state = dict(Service="gdm-password", Class="user", Seat="seat0", Active="yes",
             Remote="no", VTNr="3", Type="wayland")
with patch.dict(login.__globals__, login_state=iter([dict(state, Active="no"), state]).__next__):
    login(io.StringIO())
for service in ("sddm", "sddm-autologin", "plasmalogin", "lightdm",
                "lightdm-autologin", "greetd", "ly"):
    with patch.dict(login.__globals__, login_state=lambda: dict(state, Service=service)):
        login(io.StringIO())
for key, value in [("Service","sddm-greeter"), ("Service","lyx"), ("Service","sshd"),
                   ("Service","login"), ("Remote","yes"), ("Class","greeter"),
                   ("Seat","seat1"), ("Type","x11")]:
    with patch.dict(login.__globals__, login_state=lambda: dict(state, **{key:value})):
        try:
            login(io.StringIO())
        except RuntimeError:
            continue
        raise AssertionError(key)
with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    for name in ("card1","card2","renderD128","renderD129"):
        (base / name).symlink_to("/dev/null")
    rows = [("card1","amdgpu",["renderD128"],[]),
            ("card2","nvidia",["renderD129"],["DP-4","DP-5"])]
    assert api["select_pair"](rows, base) == (str(base/"card2"), str(base/"renderD129"))
    try:
        api["select_pair"](rows, base, lambda p: False)
    except RuntimeError:
        pass
    else:
        raise AssertionError("inaccessible GPU accepted")
    with tempfile.TemporaryFile() as log:
        try:
            for strict in (False, True):
                args = [api["server"], str(base / f"test{strict}"), "--no-libinput",
                        "--width", "640", "--height", "480"]
                try:
                    host, w, h = api["start_kms"](args, log, strict)
                except RuntimeError as err:
                    assert strict and "GPU canvas unavailable" in str(err), err
                else:
                    assert not strict and (w,h) == (640,480)
        finally:
            api["stop"]()
print("GDM session PASS: simulated GDM login, dual GPU selection, real readiness pipe, CPU refusal")
