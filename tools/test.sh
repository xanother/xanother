#!/bin/sh
# SPDX-License-Identifier: MIT
# Run after building the full tree. Does not install a session or change GDM.
set -eu
cd "$(dirname "$0")/.."
export LC_ALL=C
# Core input and protocol
build/c_input_queue
build/c_input_file
build/c_motion_queue
build/c_net_address

# Rendering and display
build/c_cpu_scale
build/c_gpu_surfaces || { rc=$?; [ "$rc" = 77 ] || exit "$rc"; }
build/c_kms_present
build/c_gpu_contract 1000
build/c_compositor_damage

# Desktop and applications
python3 -m tests.session_devices
python3 -m tests.session_profiles
python3 -m tests.launcher_native
python3 -m tests.launcher_apps

# End-to-end bridge and server
python3 -m tests.e2e_bridge_multiout --mixed
python3 -m tests.e2e_bridge_smoke --damage --cursor
python3 -m tests.e2e_bridge_randr
python3 -m tests.e2e_bridge_scroll
python3 -m tests.e2e_bridge_dri3
python3 -m tests.e2e_bridge_glx
python3 -m tests.e2e_input
python3 -m tests.e2e_render
python3 -m tests.e2e_sessions
echo "X12 regression tests PASS"
