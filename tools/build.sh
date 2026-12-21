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

python3 tools/x12gen.py --lang c --out-dir build/gen
python3 tools/gen_vectors.py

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
    HOST_LIBS=$(pkg-config --libs x11)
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
    -lxkbcommon -ldl -ldrm -ludev -lsystemd -lssl -lcrypto -lz -lm \
    $LI_LIBS $HOST_LIBS

# Input and protocol tests.
gcc $CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections -o build/c_motion_queue \
    tests/c_motion_queue.c src/core/conn.c src/wire/x12_net.c src/wire/x12_wire.c \
    build/gen/x12_tables.c -lssl -lcrypto -lz

gcc $CFLAGS -o build/c_roundtrip \
    tests/c_roundtrip.c \
    src/wire/x12_wire.c \
    build/gen/x12_tables.c

# Finite input scripts run once, while FIFOs accept reconnecting writers.
gcc $CFLAGS -o build/c_input_file tests/c_input_file.c src/input/source_file.c

gcc $CFLAGS -o build/c_hdr10 tests/c_hdr10.c -lm
# Geometry boundaries are exercised independently of a graphical driver.
gcc $CFLAGS -o build/c_geometry \
    tests/c_geometry.c src/frame/windows.c src/render/cpu.c -lm

# Exercise seat transitions and mode selection without controlling a real VT.
gcc $CFLAGS $SYS_CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -Wl,--wrap=drmIsMaster -Wl,--wrap=drmSetMaster \
    -Wl,--wrap=drmDropMaster -o build/c_seat_resume tests/c_seat_resume.c
gcc $CFLAGS $SYS_CFLAGS $LI_CFLAGS -Wno-unused-function -ffunction-sections \
    -fdata-sections -Wl,--gc-sections -o build/c_kms_modes tests/c_kms_modes.c
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_bridge_buffers tests/c_bridge_buffers.c
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_keymap tests/c_keymap.c -lxkbcommon
gcc $CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Wl,--wrap=open -Wl,--wrap=read -o build/c_conn_resources tests/c_conn_resources.c src/core/conn.c
gcc $CFLAGS -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o build/c_conn_fd_queue tests/c_conn_fd_queue.c src/core/conn.c src/core/objects.c \
    src/wire/x12_net.c src/wire/x12_wire.c build/gen/x12_tables.c -lssl -lcrypto -lz
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_selection_resume tests/c_selection_resume.c src/core/objects.c
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -Wl,--wrap=fcntl -o build/c_gpu_guard tests/c_gpu_guard.c
gcc $CFLAGS $SYS_CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_scanout_generation tests/c_scanout_generation.c
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_evdev tests/c_evdev.c
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_input_guard tests/c_input_guard.c
gcc $CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_input_serial tests/c_input_serial.c
gcc $CFLAGS $SYS_CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -o build/c_gpu_failures tests/c_gpu_failures.c -ldl
gcc $CFLAGS $SYS_CFLAGS $LI_CFLAGS -Wno-unused-function -ffunction-sections \
    -fdata-sections -Wl,--gc-sections -o build/c_output_sync tests/c_output_sync.c
if pkg-config --exists libinput; then
    gcc $CFLAGS $LI_CFLAGS -Wno-unused-function -ffunction-sections -fdata-sections \
        -Wl,--gc-sections -Wl,--wrap=libinput_event_pointer_has_axis \
        -Wl,--wrap=libinput_event_pointer_get_absolute_x_transformed \
        -Wl,--wrap=libinput_event_pointer_get_absolute_y_transformed \
        -Wl,--wrap=libinput_event_pointer_get_scroll_value_v120 \
        -Wl,--wrap=libinput_event_pointer_get_scroll_value \
        -Wl,--wrap=libinput_event_pointer_get_axis_source \
        -Wl,--wrap=libinput_event_pointer_get_axis_value_discrete \
        -Wl,--wrap=libinput_event_pointer_get_axis_value \
        -Wl,--wrap=libinput_suspend -Wl,--wrap=libinput_resume \
        -o build/c_libinput tests/c_libinput.c -lm
fi

# Rendering and display tests.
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

gcc $CFLAGS $SYS_CFLAGS -o build/c_bench_opaque tests/c_bench_opaque.c src/render/gpu.c -ldl -lm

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
