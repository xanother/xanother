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
libepoxy-dev libglvnd-dev mesa-common-dev libgl1-mesa-dev libxshmfence-dev
libinput-dev
```

`libinput-dev` is optional: a build without it compiles the seat input to a stub and `--evdev` stays the input path.

Build:

```
python3 tools/x12gen.py --lang check
sh tools/build.sh                      # everything builds into build/
```

For just the server and the C tests, run `sh tools/build.sh --core-only`.

Output: `x12-server` (the server), `Xx12` (the bridge for X11 applications), `c_roundtrip`, `c_gpu_contract`, `c_gbm_present` (test utilities).

The bridge is built from the vendored xorg xserver in `third-party/` - this is deliberate, not duplication: that is how X11 applications get a real DIX with nothing substituted. you do not build it separately, but `sh tools/bridge_build.sh` stays around for rebuilding just the bridge.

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

When started from a Wayland desktop, `x12start` points GTK and Qt applications at the X12 X11 bridge instead of the parent Wayland display. Wayland-only applications can use the nested Weston launcher described below.

```
sh tools/x12start                     # the session from ~/.x12initrc
sh tools/x12start -s 1600x900 i3      # bigger canvas
sh tools/x12start -kms fvwm3          # output to real drm
sh tools/x12start -ppm frame.ppm      # keep the frame on disk
```

Options: `-d` display for the bridge, `-s` canvas size, `-sock` listen address, `-ppm`, `-kms`, `-gpu` / `-no-gpu`, `-grants` (comma-separated executables, bare names resolved through PATH by the launchers, whose owners the isolation lets see the window tree; a claimed process name is never trusted). with neither `-ppm` nor `-kms` the picture goes to the real drm screen when there is one and falls back to a ppm file when there is not - the path is printed at startup. the drm screen needs a free card, so stop the login manager and run from a tty, exactly like startx. the x keyboard compiler (`x11-xkb-utils` on deb, `xorg-xkbcomp` on arch) is needed to build the keymap.

The launcher requests GL when a render node exists. The server first checks driver-selected modifiers against active KMS planes, then tries a linear GBM pair. If that fails, it reads the GL canvas back into CPU memory. Use `-no-gpu` for CPU composition. The log shows the selected path.

desktop shells (xfce, kde, gnome, mate, lxqt panels and daemons) come granted by default - they read the ewmh properties off the root window and starve without them; a full desktop session starts like `sh tools/x12start -kms dbus-run-session -- xfce4-session`.

XFCE display settings use the bridge's RandR outputs. NVIDIA Settings depends on NVIDIA's NV-CONTROL X extension, which Xx12 does not implement, so it cannot configure the NVIDIA driver through this bridge. GPU rendering and KMS output are separate from that utility; check the X12 session log for the actual rendering path.

For a Wayland-only application, install Weston and run `tools/x12-wayland application` from an X12 session (or `/usr/local/libexec/xanother-x12/x12-wayland application` after installation). This starts a nested Weston desktop in one X11 window, using software rendering. Applications are contained in that window; integration with the X12 desktop and hardware acceleration are not provided by this launcher.

The long form, piece by piece - server first. The first argument is the address, in three forms:

- `/path` or `unix:/path` - a unix socket, the only transport that can pass file descriptors;
- `tcp:HOST:PORT` - plain tcp;
- `tls:HOST:PORT` - tls over tcp.

```
./build/x12-server /tmp/x12.sock --width 1280 --height 720 --ppm frame.ppm
```

Flags: `--ppm PATH` (headless mode, the server writes the frame after every draw), `--width` / `--height`, `--heads N` (multiple heads), `--gpu` and `--gpu-node /dev/dri/renderD128` (GL canvas), `--kms` (output to real DRM), `--kms-node /dev/dri/cardN` (a specific primary node, the escape hatch for multi gpu boxes), `--hdr` (request HDR10 on compatible KMS heads), `--no-fps-stats` (silence the frame pacing report), `--input FIFO` (input as lines: `motion X Y`, `button N press|release`, `key K press|release`), `--evdev NODE` (multiple allowed), `--libinput` / `--no-libinput` (the udev seat input, on by default on a build that had libinput).

TLS: the server needs `X12_TLS_CERT` and `X12_TLS_KEY`; the client verifies the certificate against `X12_TLS_CA` or turns verification off with `X12_TLS_INSECURE=1`. how long a disconnected session stays alive is `X12_SESSION_TTL_MS` (30 seconds by default).

Network listeners also require `X12_AUTH_TOKEN` on both server and client. Use a unique token generated from a cryptographically secure random source, for example `openssl rand -hex 32`; the minimum-length check does not establish that a token is unpredictable. Plain TCP requires `X12_ALLOW_PLAIN_TCP=1` and sends the token in cleartext, so use TLS for untrusted networks.

NVIDIA requires DRM KMS and a compatible GBM backend. The KMS backend prefers a card with a connected monitor and asks libdrm for its render node. Override these choices with `X12_KMS_NODE` and `X12_GPU_NODE` in the launcher. A named device is tried via GBM and then EGL device enumeration. A failure falls back to CPU composition. Hardware support requires testing with your driver and display.

### HDR10 and latency experiments

To opt into bounded local polling use `X12_POLL_US=15 sh tools/x12start -kms i3`.
The server polls for up to 1–50 microseconds after input from local clients on a multi-CPU affinity mask. Default off. This can trade CPU time and power for lower tail latency. Single-CPU affinity disables it.

Use `sh tools/x12start -zink -kms i3` for the Mesa GLES-over-Vulkan path. Check GL_RENDERER for Zink and the intended device. This requires Mesa Zink and a Vulkan ICD. The launcher applies the override to the server only. A native Vulkan WSI is outside this implementation.

Use `sh tools/x12start -hdr i3` or `x12-server /path/to/socket --kms --hdr` for experimental HDR10. The server requires CTA EDID with BT.2020 RGB, PQ and Static Metadata Type 1, an atomic KMS plane accepting XR30, Colorspace, max bpc and HDR_OUTPUT_METADATA. It tests a combined commit before switching. Check the log for XR30. A 10 bpc request does not verify physical link depth. Validate the monitor OSD and a PQ ramp on the target device.

The SDR desktop is treated as sRGB. It is converted through linear RGB to BT.2020 and PQ with 203 nit white. HDR output uses CPU conversion and disables direct SDR scanout, GBM presentation and hardware cursors while any HDR head is active. This can limit throughput. There is no ICC calibration or per-display peak mapping.

A native X12 client can use the advertised private format PQ10 (0x30315150), full-range ST 2084 BT.2020, XR30 bit layout, 1000 nit ceiling. Use SHM or linear CPU-readable DMA-BUF. Native precision requires a single unscaled, untransformed full-screen surface on a single HDR output with no software cursor or PPM dump. Frames are copied into the XR30 scanout buffer. Mixed scenes including cursors, scaled windows and SDR outputs use the SDR tone-mapping fallback. HDR metadata is static. Ordinary X11 windows remain SDR.

### Reproducing the measurements

Build each source tree with `sh tools/build.sh --core-only`. From the updated root run

```
X12_POLL_US=15 python3 tools/bench_latency.py ../original/build/x12-server build/x12-server
sh tools/bench_zink.sh ../original
```

The latency script alternates old and new binaries and writes latency.csv in nanoseconds. Each affinity mode uses ten rounds of 500 warmup and 5000 timed sync requests per binary. The renderer test writes zink.csv in milliseconds, six rounds of 10 warmup and 50 timed draws per version. It measures cached 1280×720 XRGB replacement through glFinish, excluding initial upload, scanout and the final correctness readback. For a software reference set LIBGL_ALWAYS_SOFTWARE=1 with the Lavapipe ICD. Confirm the renderer in stderr.


If the DRM driver never reports a pending flip, X12 logs the stall and keeps the buffer reserved; it does not guess that scanout has finished. The affected output can remain stalled until the seat is paused and resumed or the session is restarted.

The bridge connects to the server as an ordinary client:

```
X12_BRIDGE_SOCKET=/tmp/x12.sock build/vendor/xserver/build/hw/x12/Xx12 :90 -ac -noreset
DISPLAY=:90 fvwm
```

Bridge environment: `X12_BRIDGE_WIDTH` / `X12_BRIDGE_HEIGHT` (canvas size), `X12_BRIDGE_FULLSCREEN`, `X12_BRIDGE_GLAMOR` (GL acceleration), `X12_BRIDGE_GRANTS` (comma-separated process names the isolation lets see the window tree - `xwininfo`, `xrandr`, the desktop shell processes and so on; the window manager itself is found on its own through SubstructureRedirect and never needs a grant).

## License

MIT. Copyright (c) lezginskiy [xanother-x12@proton.me](mailto:xanother-x12@proton.me).

## Local bug audit

[Audit and verified fixes from 20 December 2026](BUG_AUDIT_2026-12-20.md).
