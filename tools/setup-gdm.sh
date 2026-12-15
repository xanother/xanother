#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu
cd "$(dirname "$0")/.."
if [ "$(id -u)" = 0 ]; then
    echo "Run as your regular user. Only installation uses sudo." >&2
    exit 1
fi
if ! systemctl is-active --quiet gdm.service; then
    echo "GDM is not active. Check systemctl status display-manager. No services changed." >&2
    exit 1
fi
for tool in loginctl python3 xauth xkbcomp xdpyinfo dbus-run-session xfce4-session xfwm4 xfce4-panel xfdesktop; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
pkg-config --exists libinput x11 || {
    echo 'Fedora: sudo dnf install libinput-devel libX11-devel' >&2
    exit 1
}
if [ -x build/vendor/xserver/build/hw/x12/Xx12 ] &&
   [ -f build/vendor/xserver/build/build.ninja ]; then
    sh tools/build.sh --core-only
    cp src/bridge/hw-x12/*.[ch] src/backend/output_control.h \
       build/gen/x12_protocol.h build/gen/x12_tables.c build/vendor/xserver/hw/x12/
    ninja -C build/vendor/xserver/build hw/x12/Xx12
else
    sh tools/build.sh
fi
build/c_input_queue
build/c_input_file
build/c_motion_queue
build/c_net_address
build/c_cpu_scale
build/c_kms_present
python3 -m tests.session_gdm
python3 -m tests.session_profiles
sudo sh tools/install-session.sh
echo 'Save your work, log out, select X12 (Xfce, GPU) in GDM.'
