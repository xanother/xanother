#!/bin/sh
# Copyright (c) lezginskiy <xanother-x12@proton.me>
# Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>
# SPDX-License-Identifier: MIT

# builds the world into build/: the server, the c gates and the bridge
# with the x12 ddx on top of the vendored xserver, codegen first.
# warnings are errors, the gate is the gate. the bridge needs the meson
# and ninja toolchain plus the Xorg dependencies in README.md,
# --core-only builds the server and its tests without the bridge

set -e
cd "$(dirname "$0")/.."

# fail early and name every missing source: a partial unpack or an old
# tree mixed with a new build.sh otherwise dies halfway on the first one.
# server and tool sources are required, missing tests only mean a partial
# tree - the server still builds, so the c gates are skipped with a
# warning instead of failing the whole build
missing=0
for src in $(grep -oE '(src|tools)/[A-Za-z0-9_./-]+\.c\b' tools/build.sh | sort -u); do
    [ -f "$src" ] || { echo "build: missing $src" >&2; missing=1; }
done
[ "$missing" = 0 ] || { echo "build: incomplete source tree, unpack it again" >&2; exit 1; }
for t in $(grep -oE 'tests/[A-Za-z0-9_./-]+\.c\b' tools/build.sh | sort -u); do
    [ -f "$t" ] || echo "warning: $t missing - the tree is partial, skipping c test binaries" >&2
done

python3 tools/x12gen.py --lang c --out-dir build/gen

CFLAGS="-std=c11 -O2 -D_GNU_SOURCE -Wall -Wextra -Werror -I src/wire -I src/core -I src/frame -I src/render -I src/backend -I src/input -I src/data -I build/gen"
# system headers hide behind pkg-config on some machines - ask for the
# gles3 set first and fall back to gles2, no pkg-config at all just
# leaves the default include paths
SYS_CFLAGS=$(pkg-config --cflags libdrm libsystemd xkbcommon egl glesv3 2>/dev/null || \
    pkg-config --cflags libdrm libsystemd xkbcommon egl glesv2 2>/dev/null || true)

# libinput is optional at build time: the source compiles either way,
# a build without the library gets the polite stub and --evdev stays
# the input path
LI_CFLAGS=
LI_LIBS=
if pkg-config --exists libinput 2>/dev/null; then
    LI_CFLAGS="$(pkg-config --cflags libinput) -DX12_HAVE_LIBINPUT"
    LI_LIBS=$(pkg-config --libs libinput)
    if pkg-config --atleast-version=1.19 libinput; then
        LI_CFLAGS="$LI_CFLAGS -DX12_HAVE_LIBINPUT_SCROLL_V120"
    fi
fi

HOST_SRC=
HOST_LIBS=
if pkg-config --exists x11; then
    HOST_SRC=src/backend/backend_x11.c
    # static libX11.a pulls xcb symbols in - link xcb explicitly when
    # pkg-config knows it, dynamic builds are unaffected
    HOST_LIBS="$(pkg-config --libs x11) $(pkg-config --libs xcb 2>/dev/null || true)"
    gcc $CFLAGS $(pkg-config --cflags x11) -o build/x12-display-check tools/display-check.c $HOST_LIBS
    gcc $CFLAGS $(pkg-config --cflags x11) -o build/x12-rescue tools/rescue.c $HOST_LIBS
    SYS_CFLAGS="$SYS_CFLAGS -DX12_HAVE_X11 $(pkg-config --cflags x11)"
fi
gcc $CFLAGS $SYS_CFLAGS $LI_CFLAGS -o build/x12-server \
    src/server/main.c \
    src/core/conn.c \
    src/wire/x12_net.c \
    src/core/objects.c \
    src/core/output.c \
    src/core/dispatch.c \
    src/core/handlers.c \
    src/core/buffer.c \
    src/frame/frame.c \
    src/frame/windows.c \
    src/frame/compositor.c \
    src/input/input.c \
    src/input/source_file.c \
    src/input/source_evdev.c \
    src/input/source_libinput.c \
    src/data/selection.c \
    src/render/cpu.c \
    src/render/gpu.c \
    src/backend/backend_headless.c src/backend/backend_kms.c \
    $HOST_SRC src/backend/seat.c \
    src/wire/x12_wire.c \
    build/gen/x12_tables.c \
    -lxkbcommon -ldl -ldrm -ludev -lsystemd -lssl -lcrypto -lz \
    $LI_LIBS $HOST_LIBS

# the c gates live in tests/ - a partial tree without them still
# builds the server, so skip the whole block when a gate is missing
TESTS_OK=1
for t in c_input_queue c_input_file c_motion_queue c_roundtrip c_net_address \
         c_cpu_scale c_gpu_contract c_gbm_present c_gpu_surfaces c_gpu_dmabuf \
         c_kms_present c_compositor_damage; do
    [ -f "tests/$t.c" ] || { TESTS_OK=0; echo "warning: tests/$t.c missing - skipping c test binaries" >&2; break; }
done
if [ "$TESTS_OK" = 1 ]; then

# Input and protocol tests.
gcc $CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o build/c_input_queue tests/c_input_queue.c
gcc $CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o build/c_input_file tests/c_input_file.c
gcc $CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections -o build/c_motion_queue \
    tests/c_motion_queue.c src/core/conn.c src/wire/x12_net.c src/wire/x12_wire.c \
    build/gen/x12_tables.c -lssl -lcrypto -lz

gcc $CFLAGS -o build/c_roundtrip \
    tests/c_roundtrip.c \
    src/wire/x12_wire.c \
    build/gen/x12_tables.c
gcc $CFLAGS $SYS_CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o build/c_net_address tests/c_net_address.c src/wire/x12_net.c -lssl -lcrypto -lz

# Rendering and display tests.
gcc $CFLAGS -o build/c_cpu_scale tests/c_cpu_scale.c src/render/cpu.c
# the gpu canvas contract: cpu and gpu blend paths must agree byte for
# byte, the binary degrades to SKIP on a box without a gl stack
gcc $CFLAGS $SYS_CFLAGS -o build/c_gpu_contract \
    tests/c_gpu_contract.c \
    src/render/cpu.c \
    src/render/gpu.c \
    -ldl -lm

# the gbm present smoke: real render node or nothing, the dma path has
# to land the canvas byte exact on both scanout bos
gcc $CFLAGS $SYS_CFLAGS -o build/c_gbm_present \
    tests/c_gbm_present.c \
    src/render/cpu.c \
    src/render/gpu.c \
    -ldl -lm

gcc $CFLAGS $SYS_CFLAGS -o build/c_gpu_surfaces tests/c_gpu_surfaces.c -ldl -lm

gcc $CFLAGS $SYS_CFLAGS -o build/c_gpu_dmabuf tests/c_gpu_dmabuf.c src/render/cpu.c -ldl -lm
gcc $CFLAGS $SYS_CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o build/c_kms_present tests/c_kms_present.c -ldrm
gcc $CFLAGS $SYS_CFLAGS -o build/c_compositor_damage tests/c_compositor_damage.c \
    src/core/objects.c src/frame/windows.c src/frame/compositor.c \
    src/render/cpu.c src/render/gpu.c -ldl -lm

fi

# A standalone server and renderer test build does not need Xorg.
if [ "${1:-}" = --core-only ]; then
    echo "core build ok"
    exit 0
fi

# the bridge rides along: one build call produces the server and the
# x12 ddx together
if ! command -v meson >/dev/null 2>&1 || ! command -v ninja >/dev/null 2>&1; then
    for tool in meson ninja; do
        command -v "$tool" >/dev/null 2>&1 || echo "Xx12: missing $tool" >&2
    done
    echo "Fedora: sudo dnf install meson ninja-build | Debian: sudo apt install meson ninja-build" >&2
    exit 1
fi
sh tools/bridge_build.sh

echo "build ok"
