#!/bin/sh
# SPDX-License-Identifier: MIT
# Run after building the full tree. Does not install a session or change GDM.
set -eu
cd "$(dirname "$0")/.."
export LC_ALL=C
# Core input and protocol
build/c_motion_queue
build/c_roundtrip
build/c_geometry
build/c_hdr10
build/c_input_file
build/c_seat_resume
build/c_kms_modes
build/c_bridge_buffers
build/c_keymap
build/c_conn_resources
build/c_conn_fd_queue
build/c_selection_resume
build/c_gpu_guard
build/c_scanout_generation
build/c_evdev
build/c_input_guard
build/c_input_serial
build/c_gpu_failures
build/c_output_sync
if pkg-config --exists libinput; then build/c_libinput; fi

# Rendering and display
build/c_gpu_contract 1000

# Surface state, clipboard, roles and output feedback
python3 -m tests.e2e_buffers
python3 -m tests.e2e_data
python3 -m tests.e2e_roles
python3 -m tests.e2e_output
python3 -m tests.e2e_net

# End-to-end bridge and server
python3 -m tests.e2e_core
python3 -m tests.e2e_bridge_multiout --mixed
python3 -m tests.e2e_bridge_smoke --damage --cursor
python3 -m tests.e2e_bridge_randr
python3 -m tests.e2e_bridge_dri3
python3 -m tests.e2e_bridge_glx
python3 -m tests.e2e_input
python3 -m tests.e2e_render
python3 -m tests.e2e_pq
python3 -m tests.e2e_sessions
echo "X12 regression tests PASS"
