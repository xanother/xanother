# SPDX-License-Identifier: MIT
"""Run a real Vulkan swapchain against Xx12 and check the compositor output."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile
import time
from contextlib import ExitStack

ROOT = Path(__file__).resolve().parents[1]


def stop(child):
    child.terminate()
    try:
        child.wait(3)
    except sp.TimeoutExpired:
        child.kill()
        child.wait()


def main():
    cube = shutil.which(os.getenv('VKCUBE', 'vkcube'))
    if not cube:
        raise SystemExit('Install vulkan-tools or set VKCUBE to its executable')
    node = Path(os.environ['X12_GPU_NODE']).resolve()
    card, = (Path('/sys/class/drm') / node.name / 'device/drm').glob('card[0-9]*')
    with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
        sock = folder + '/s'
        ppm = Path(folder) / 'frame.ppm'
        env = dict(os.environ, X12_BRIDGE_SOCKET=sock, X12_BRIDGE_CARD='/dev/dri/'+card.name,
                   X12_BRIDGE_RENDER_NODE=str(node), X12_BRIDGE_GLAMOR='1', X12_BRIDGE_DRI3='1')
        env.pop('WAYLAND_DISPLAY', None)

        def start(*args, **kwargs):
            child = sp.Popen(args, env=env, **kwargs)
            stack.callback(stop, child)
            return child

        host = start(ROOT/'build/x12-server', sock, '--gpu-node', node, '--width', '800',
                     '--height', '600', '--ppm', ppm, '--no-libinput')
        for _ in range(100):
            if Path(sock).is_socket():
                break
            assert host.poll() is None
            time.sleep(.05)
        display = Path(folder) / 'display'
        with display.open('w') as out:
            bridge = start(ROOT/'build/vendor/xserver/build/hw/x12/Xx12', '-displayfd',
                           str(out.fileno()), '-noreset', '-nolisten', 'tcp', pass_fds=(out.fileno(),))
            for _ in range(200):
                if display.read_text().endswith('\n'):
                    break
                assert bridge.poll() is None
                time.sleep(.05)
            number = display.read_text().strip()
            assert number.isdecimal()
            env['DISPLAY'] = ':' + number
        for wsi in ('xcb', 'xlib'):
            app = start(cube, '--wsi', wsi, '--c', '120')
            frames = set()
            end = time.monotonic() + 15
            while app.poll() is None and time.monotonic() < end:
                if ppm.exists():
                    data = ppm.read_bytes().partition(b'255\n')[2]
                    if len(data) == 800*600*3:
                        frames.add(hashlib.sha256(data).digest())
                time.sleep(.01)
            assert app.wait(timeout=1) == 0
            assert len(frames) >= 5, (wsi, len(frames))
            print('Vulkan', wsi, 'PASS, distinct frames sampled', len(frames))


if __name__ == '__main__':
    main()
