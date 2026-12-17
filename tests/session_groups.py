"""Exercise the session launcher's per-menu authorities on a headless X12."""
import ctypes as c
import os
from pathlib import Path
import runpy
import subprocess as sp
import sys
import tempfile
from unittest.mock import patch


def client(mode):
    x = c.CDLL('libX11.so.6')
    x.XOpenDisplay.restype = c.c_void_p
    display = c.c_void_p(x.XOpenDisplay(None))
    assert display.value
    root = x.XDefaultRootWindow(display)
    if mode == 'own':
        window = x.XCreateSimpleWindow(display, root, 0, 0, 40, 40, 0, 0, 0)
        x.XSync(display, 0)
        print(window, flush=True)
        sys.stdin.readline()
    else:
        parent, top = c.c_ulong(), c.c_ulong()
        children, count = c.POINTER(c.c_ulong)(), c.c_uint()
        assert x.XQueryTree(display, root, c.byref(top), c.byref(parent),
                            c.byref(children), c.byref(count))
        print(*children[:count.value])
    x.XCloseDisplay(display)


def check():
    base = Path(os.environ['XAUTHORITY']).parent
    def command(mode, group):
        return [sys.executable, __file__, mode], dict(os.environ, XAUTHORITY=str(base / group))
    cmd, env = command('own', 'menu-0.auth')
    with sp.Popen(cmd, env=env, stdin=sp.PIPE, stdout=sp.PIPE, text=True) as owner:
        window = owner.stdout.readline().strip()
        assert window
        try:
            for group in ('menu-0.auth', 'menu-1.auth', 'Xauthority', 'menu-0.auth'):
                cmd, env = command('list', group)
                ids = sp.check_output(cmd, env=env, text=True, timeout=5).split()
                assert (window in ids) == (group == 'menu-0.auth'), (group, ids)
        finally:
            owner.stdin.close()
    print('Session window groups PASS')


def main():
    api = runpy.run_path('tools/x12-session')
    def headless(cmd, **kwargs):
        if cmd[0] == api['server']:
            cmd.remove('--x11-window')
        return api['spawn'](cmd, **kwargs)
    with tempfile.TemporaryDirectory() as folder:
        directory = Path(folder) / 'applications'
        directory.mkdir()
        for i in range(12):
            (directory / f'test{i}.desktop').write_text(f'[Desktop Entry]\nExec=program{i}\n')
        with patch.dict(os.environ, XDG_DATA_DIRS=folder, XDG_DATA_HOME=folder+'/user', DISPLAY=':0', X12_BRIDGE_GLAMOR='0', X12_BRIDGE_DRI3='0'), \
             patch.dict(api['main'].__globals__, spawn=headless), \
             patch.object(sys, 'argv', ['x12-session', '--cpu', '--', sys.executable, __file__, 'check']):
            return api['main']()


if __name__ == '__main__':
    if len(sys.argv) == 1:
        sys.exit(main())
    elif sys.argv[1] == 'check':
        check()
    else:
        client(sys.argv[1])
