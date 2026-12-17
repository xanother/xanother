## What xanother (X12) is and why it, and not the others

Xanother (X12) is a display server - not a fork of Xorg and not a wrapper around it, but a new implementation with different priorities. Networking, isolation and explicit sync are the foundation here, not add-ons.

Key decisions:

- client-side rendering - clients draw into their own buffers (shared memory, dmabuf or network upload), the server only composites and puts them on screen. nothing is drawn on the client's behalf;
- explicit sync - dma-buf with explicit fence points instead of X11 implicit sync, which drags on modern drivers;
- window isolation - every window sees only itself and its own child processes. this applies to X11 applications through the bridge too, not just to our clients;
- one wire over unix, tcp and tls - all three are first-class. remote sessions and migration work out of the box: a client can drop the connection, come back on a new socket and get its windows and objects back;

Why not X11: the X11 security model lets any client snoop on someone else's input; implicit sync and an architecture from the 80s still drag along to this day. Compatibility with X11 applications is kept through the bridge (Xx12 is a full X server on top of X12), but we are not dragging its architecture along.

Why not Wayland: it has no networking out of the box - remote access and session migration live in separate projects outside the protocol; the compositor, server and window manager are fused into a single process; the protocol is generated from xml and reads poorly by hand. X12 puts networking and portable sessions in the foundation. and on top of that there is no real X11 window compatibility either (XWayland does not isolate them from each other at all).

The project is young and alive: the core, the bridge and the network work and are covered by tests, but the API will still change.

## How to build

Dependencies (Debian/Ubuntu):

```
build-essential pkg-config python3 python3-yaml
libsystemd-dev libegl-dev libgles-dev libdrm-dev libgbm-dev libxkbcommon-dev libudev-dev
libssl-dev zlib1g-dev
meson ninja-build
libpixman-1-dev x11proto-dev libxkbfile-dev libxfont-dev libxcvt-dev
libepoxy-dev libglvnd-dev mesa-common-dev libgl1-mesa-dev libxshmfence-dev xtrans-dev
libinput-dev
```

`libinput-dev` is optional: a build without it compiles the seat input to a stub and `--evdev` stays the input path.

Arch and derivatives (package names may differ between releases):

```
base-devel python python-yaml systemd-libs libglvnd mesa libdrm libxkbcommon
openssl zlib meson ninja pixman xorgproto libxkbfile libxfont2 libxcvt libepoxy
libxshmfence xtrans libinput libx11 xorg-xkbcomp xorg-xauth xorg-xdpyinfo
```

Build:

```
python3 tools/x12gen.py --lang check
sh tools/build.sh                      # everything builds into build/
```

For just the server and the C tests, run `sh tools/build.sh --core-only`.

Output: `x12-server` (the server), `Xx12` (the bridge for X11 applications), `c_roundtrip`, `c_gpu_contract`, `c_gbm_present` (test utilities).

The bridge is built from the vendored xorg xserver in `third-party/` - this is deliberate, not duplication: that is how X11 applications get a real DIX with nothing substituted. you do not build it separately, but `sh tools/bridge_build.sh` stays around for rebuilding just the bridge.

## Installing the login session

The session installer adds X12 to the login screen. Build first, then install as root:

```
sh tools/build.sh
sudo sh tools/install-session.sh           # install
sudo sh tools/install-session.sh remove    # uninstall
```

It needs a full build (`x12-server` with KMS and libinput support, `Xx12`, `x12-rescue`, `x12-display-check`) and these programs: `python3 xauth xkbcomp xdpyinfo dbus-run-session loginctl xfce4-session xfwm4 xfce4-panel xfdesktop`. `DESTDIR` is honoured for packaging.

Installed files:

- `/usr/local/libexec/xanother-x12/` - server, bridge and launchers;
- `/usr/share/wayland-sessions/` - `X12 (Xfce, GPU)` and `X12 (Xfce, Compatible)` (software cursor, CPU composition). The directory is where login managers look for sessions that bring their own display server; X12 is not Wayland;
- `/usr/local/share/applications/` - window mode, run and restore launchers.

The installer never stops or reconfigures the display manager.

### Setup scripts

One command that checks dependencies, builds, runs the tests and installs:

```
sh tools/setup-dm.sh           # run as your regular user: GDM, SDDM, Plasma Login Manager, LightDM, greetd, ly
sh tools/setup-dm.sh sddm      # name it if detection fails
```

greetd needs a greeter that lists `/usr/share/wayland-sessions` (tuigreet does by default). LXDM, XDM and SLiM are not supported. Without a display manager use `sh tools/x12start -kms` from a tty.

The login session refuses to run as root: log in as a regular user. If it fails, run `/usr/local/libexec/xanother-x12/x12-session --last-log`.

## Source and tests

- `src/core` and `src/wire` implement protocol objects and transport.
- `src/frame`, `src/render`, and `src/backend` handle composition, rendering, and output.
- `src/input` and `src/data` route seat events and selections.
- `src/server` starts the display server. `src/bridge/hw-x12` hosts X11 compatibility.
- `tools` contains build, session, and application launchers. `tests` covers the server and bridge.

Run `sh tools/test.sh` after building. Bridge tests need an environment that can create local X11 sockets. The mixed-output test needs `libxcb-present`.

## How to run

One command, in the spirit of startx:

```
sh tools/x12start fvwm3
```

`x12start` starts the server and the bridge and hands the display to a session, just like xorg hands it to `~/.xinitrc`. with no command it runs `~/.x12initrc`, falling back to `~/.xinitrc`; with no config at all it writes a starter one with recipes for fvwm, i3 and plasma. the session is a plain shell script: helpers go to the background with `&`, the window manager comes last with `exec` and ends the session when it exits.

```
sh tools/x12start                     # the session from ~/.x12initrc
sh tools/x12start -s 1600x900 i3      # bigger canvas
sh tools/x12start -kms fvwm3          # output to real drm
sh tools/x12start -ppm frame.ppm      # keep the frame on disk
```

Options: `-d` display for the bridge, `-s` canvas size, `-sock` listen address, `-ppm`, `-kms`, `-gpu` / `-no-gpu`, `-grants` (comma-separated process names the isolation lets see the window tree). with neither `-ppm` nor `-kms` the picture goes to the real drm screen when there is one and falls back to a ppm file when there is not - the path is printed at startup. the drm screen needs a free card, so stop the login manager and run from a tty, exactly like startx. the x keyboard compiler (`x11-xkb-utils` on deb, `xorg-xkbcomp` on arch) is needed to build the keymap.

The launcher requests GL when a render node exists. The server first checks driver-selected modifiers against active KMS planes, then tries a linear GBM pair. If that fails, it reads the GL canvas back into CPU memory. Use `-no-gpu` for CPU composition. The log shows the selected path.

Every GPU session heals itself instead of staying black. A bridge pump that makes no progress for 8 seconds retires the zero-copy dmabuf swapchain and walks back to the shared-memory pump; a GBM flip the kernel never confirms for 10 seconds retires the atomic present and the session finishes frames through the GL readback into the dumb-buffer chains; a commit fence that never signals is dropped after the same grace window. Each verdict names itself in the log (`Xx12: ... walks back to the cpu pump`, `kms: gbm flip never landed in 10 s`, `commit fence never signaled`), so `x12-session --last-log` always says which hardware path refused to work.

desktop shells (xfce, kde, gnome, mate, lxqt panels and daemons) come granted by default - they read the ewmh properties off the root window and starve without them; a full desktop session starts like `sh tools/x12start -kms dbus-run-session -- xfce4-session`.

The long form, piece by piece - server first. The first argument is the address, in three forms:

- `/path` or `unix:/path` - a unix socket, the only transport that can pass file descriptors;
- `tcp:HOST:PORT` - plain tcp;
- `tls:HOST:PORT` - tls over tcp.

```
./build/x12-server /tmp/x12.sock --width 1280 --height 720 --ppm frame.ppm
```

Flags: `--ppm PATH` (headless mode, the server writes the frame after every draw), `--width` / `--height`, `--heads N` (multiple heads), `--gpu` and `--gpu-node /dev/dri/renderD128` (GL canvas), `--kms` (output to real DRM), `--kms-node /dev/dri/cardN` (a specific primary node, the escape hatch for multi gpu boxes), `--hdr` (arm static HDR output metadata on every head that exposes the property), `--no-fps-stats` (silence the frame pacing report), `--input FIFO` (input as lines: `motion X Y`, `button N press|release`, `key K press|release`), `--evdev NODE` (multiple allowed), `--libinput` / `--no-libinput` (the udev seat input, on by default on a build that had libinput).

TLS: the server needs `X12_TLS_CERT` and `X12_TLS_KEY`; the client verifies the certificate against `X12_TLS_CA` or turns verification off with `X12_TLS_INSECURE=1`. how long a disconnected session stays alive is `X12_SESSION_TTL_MS` (30 seconds by default).

NVIDIA requires DRM KMS and a compatible GBM backend. The KMS backend prefers a card with a connected monitor and asks libdrm for its render node. Override these choices with `X12_KMS_NODE` and `X12_GPU_NODE` in the launcher. A named device is tried via GBM and then EGL device enumeration. A failure falls back to CPU composition. Hardware support requires testing with your driver and display.

The bridge connects to the server as an ordinary client:

```
X12_BRIDGE_SOCKET=/tmp/x12.sock build/vendor/xserver/build/hw/x12/Xx12 :90 -ac -noreset
DISPLAY=:90 fvwm
```

Bridge environment: `X12_BRIDGE_WIDTH` / `X12_BRIDGE_HEIGHT` (canvas size), `X12_BRIDGE_FULLSCREEN`, `X12_BRIDGE_GLAMOR` (GL acceleration), `X12_BRIDGE_GRANTS` (comma-separated process names the isolation lets see the window tree - `xwininfo`, `xrandr`, the desktop shell processes and so on; the window manager itself is found on its own through SubstructureRedirect and never needs a grant).

## Running applications

Because of window isolation an application launched with plain `DISPLAY=:90` sees only itself. Everyday apps go through the launcher, which hands out an app-specific authority file (an MIT cookie) - all processes that inherit it (browser, gpu and renderer processes of electron/chromium, flatpak sandboxes, children) count as one application and see each other's windows:

```
sh tools/x12-app firefox
sh tools/x12-app --compat electron-app   # without gpu composition
sh tools/x12-app --software some-app     # --disable-gpu for chromium-family
sh tools/x12-app --flatpak org.mozilla.firefox
```

Flatpak note: always run with the X11 socket and with wayland disabled, otherwise the app picks the wayland backend and bypasses the bridge:

```
flatpak run --socket=x11 --nosocket=wayland --share=ipc --env=GDK_BACKEND=x11 <pkg>
```

chromium-family flags when something misbehaves: `--ozone-platform=x11`, and if that is not enough `--disable-gpu-compositing --disable-zero-copy --disable-gpu-rasterization`.

screen sharing / streaming (obs): the capture tool needs to read the root window, which isolation denies. start it from inside the X12 session through the launcher - it picks up the capture authority (`capture.auth`) automatically:

```
sh tools/x12-app obs
```

an electron app that itself shares the screen (screenshot pickers, discord, zoom) gets a share authority with `--screen-share`.

diagnostics: `sh tools/check-apps.sh` checks the environment; session logs live in `~/.local/state/x12/` - the `authority=<name>.auth` line in an application log means the app group was issued, `authority=Xauthority` means it was not; the kms/bridge log names processes denied the root event mask (`X12: root event mask denied for ...`).

## Hardening and performance notes

Security defaults, no configuration needed:

- The unix socket verifies the peer credential: a client whose uid is
  neither the server owner nor root is refused with a log line.
- Over `tcp:`/`tls:` the greeting grants output-info only; the seat
  (keyboard and pointer) rides with `X12_NET_SEAT=1`.
- Session resume tokens come from the kernel entropy pool. Without it
  sessions are not parked at all instead of parking under a guessable
  token.
- The TLS handshake runs under one absolute 10 second deadline.

Performance behaviour worth knowing:

- KMS sessions present each monitor separately: a 60 Hz and a 144 Hz
  screen flip on their own vblank, a monitor mid flip never paces the
  others. `xrandr` lists and switches modes per output through the
  display control channel.
- The bridge pool starts at the session geometry rounded up and grows
  with the mode instead of holding the worst-case mapping.
- Electron apps launched plainly (`sh tools/x12-app code`) get one
  automatic retry with the compat flags when the gpu mode dies within
  the first seconds, so the usual launch command is enough.


MIT. Copyright (c) lezginskiy [xanother-x12@proton.me](mailto:xanother-x12@proton.me).

### Сравнение оконных GLES-клиентов (17 декабря 2026)

`sh tools/bench-session.sh wayland|xwayland|x11|x12` (выберите один режим).
Нужны glmark2-es2 и glmark2-es2-wayland. Один прогон glmark2 2023.01, окно
800×600, FIFO, три сцены по 3 секунды, RTX 3070 Ti, NVIDIA 620.85.02:

| Путь | build / texture / shading, FPS клиента |
|---|---|
| Wayland | 154 / 169 / 192 |
| Xwayland в той же сессии | 201 / 200 / 200 |
| X12 в окне 1024×768, NVIDIA → CPU readback → Xwayland | 61 / 61 / 61 |

Это не число кадров, показанных монитором, и не задержка перетаскивания.
Для прямого сравнения войдите отдельно в Xorg и X12 (KMS) на том же мониторе,
с той же частотой и GPU, и повторите тесты несколько раз. Здесь эти два режима
не измерялись. На машине с несколькими GPU убедитесь по логу, что Xx12 и
x12-server используют одну карту: в первом пробном оконном запуске X12 выбрал
AMD для композиции, NVIDIA для моста и не смог импортировать буфер.

Проверка остатков окон: `build/c_compositor_damage` сравнивает кадр со свежей
отрисовкой, включая переполнение списка повреждений при изменении геометрии.
Отдельный тест моста читает результат сервера, а не пиксели клиента:

```sh
cc -O2 tests/c_bridge_move_pixels.c -o build/c_bridge_move_pixels -lX11
t=$(mktemp -d)
# Выберите свободный DISPLAY и при необходимости укажите X12_GPU_NODE своей карты.
X12_BRIDGE_FULLSCREEN=1 X12_DESKTOP_COORDS=1 sh tools/x12start -gpu -d :96 \
  -s 800x480 -sock "$t/s" -ppm "$t/frame.ppm" build/c_bridge_move_pixels "$t/frame.ppm"
```
