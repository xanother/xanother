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
for tool in loginctl python3 xauth xkbcomp xdpyinfo dbus-run-session; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
if ! command -v xfce4-session >/dev/null && ! command -v bspwm >/dev/null; then
    echo 'Install xfce4-session or bspwm first.' >&2
    exit 1
fi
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
build/c_motion_queue
build/c_roundtrip
sudo sh tools/install-session.sh
echo 'Save your work, log out, select an installed X12 session in GDM.'
