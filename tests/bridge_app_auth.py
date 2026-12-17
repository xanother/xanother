"""Disposable X12 session. Model sibling X11 clients used by multi-process apps."""
import ctypes as c
import os
from pathlib import Path
import subprocess as sp
import sys

def client(mode):
    x=c.CDLL("libX11.so.6")
    x.XOpenDisplay.restype=c.c_void_p
    d=c.c_void_p(x.XOpenDisplay(None))
    assert d
    root=x.XDefaultRootWindow(d)
    if mode=="owner":
        win=x.XCreateSimpleWindow(d,root,100,100,100,100,0,0,0)
        x.XMapRaised(d,win)
        x.XSync(d,0)
        print(win,flush=True)
        sys.stdin.readline()
        x.XDestroyWindow(d,win)
    else:
        errors = []

        @c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_void_p)
        def handler(display, event):
            errors.append(1)
            return 0

        x.XSetErrorHandler(handler)
        if mode in ("capture", "capture-denied"):
            damage = c.CDLL("libXdamage.so.1")
            damage.XDamageCreate.restype = c.c_ulong
            event_base, error_base = c.c_int(), c.c_int()
            assert damage.XDamageQueryExtension(d, c.byref(event_base), c.byref(error_base))
            handle = damage.XDamageCreate(d, root, 3)  # XDamageReportNonEmpty
            x.XSync(d, 0)
            allowed = mode == "capture"
            assert bool(errors) != allowed, "unexpected access to root DAMAGE"
            if allowed:
                damage.XDamageDestroy(d, c.c_ulong(handle))

            errors.clear()
            x.XGetImage.restype = c.c_void_p
            im = c.c_void_p(x.XGetImage(d, root, 0, 0, 1, 1, c.c_ulong(-1), 2))
            assert bool(im) == allowed, "unexpected access to root pixels"
            if im:
                x.XDestroyImage(im)
        else:
            win = int(sys.argv[2])
            x.XCreateGC.restype = c.c_void_p
            gc = c.c_void_p(x.XCreateGC(d, win, 0, None))
            x.XSetForeground(d, gc, 0x33aaff)
            x.XFillRectangle(d, win, gc, 0, 0, 64, 64)
            x.XSync(d, 0)
            if mode == "render":
                assert not errors
                x.XGetImage.restype = c.c_void_p
                im = c.c_void_p(x.XGetImage(d, win, 0, 0, 1, 1, c.c_ulong(-1), 2))
                assert im and (x.XGetPixel(im, 0, 0) & 0xffffff) == 0x33aaff
                x.XDestroyImage(im)
            else:
                assert errors
    x.XCloseDisplay(d)

if __name__=="__main__":
    if len(sys.argv)>1:
        client(sys.argv[1])
    else:
        auth=Path(os.environ["XAUTHORITY"])
        cmd = [sys.executable, __file__]

        def run(path, mode, *args):
            sp.run(cmd + [mode, *args], env=dict(os.environ, XAUTHORITY=str(path)),
                   check=True, timeout=5)

        for name in ("vesktop.auth", "vesktop-share.auth", "steam.auth"):
            group = auth.with_name(name)
            with sp.Popen(cmd + ["owner"], env=dict(os.environ, XAUTHORITY=str(group)),
                          stdin=sp.PIPE, stdout=sp.PIPE, text=True) as p:
                try:
                    win = p.stdout.readline().strip()
                    assert win
                    run(auth, "deny", win)
                    run(auth.with_name("obsidian-share.auth"), "deny", win)
                    run(group, "render", win)
                finally:
                    p.stdin.close()
        for path, mode in ((auth, "capture-denied"),
                           (auth.with_name("vesktop.auth"), "capture-denied"),
                          (auth.with_name("steam.auth"), "capture-denied"),
                           (auth.with_name("vesktop-share.auth"), "capture"),
                           (auth.with_name("capture.auth"), "capture")):
            run(path, mode)
        print("Application group rendering and separate root capture permission PASS")
