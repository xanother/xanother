#!/bin/sh
# SPDX-License-Identifier: MIT
# Build, check and install the login sessions for display managers including GDM. Never stops, enables or reconfigures the display manager.
#   sh tools/setup-dm.sh [gdm|sddm|plasmalogin|lightdm|greetd|ly]
set -eu
cd "$(dirname "$0")/.."

dm=${1:-}
if [ -z "$dm" ]; then
    dm=$(systemctl show -p Id --value display-manager.service 2>/dev/null || true)
    dm=${dm%.service}
    # greetd and ly do not always claim the display-manager alias
    if [ -z "$dm" ] || [ "$dm" = display-manager ]; then
        dm=
        for unit in greetd.service ly.service ly@tty1.service ly@tty2.service; do
            if systemctl is-active --quiet "$unit"; then
                dm=${unit%.service}
                dm=${dm%@*}
                break
            fi
        done
    fi
fi
case $dm in
    sddm|plasmalogin|lightdm|greetd|ly) ;;
    gdm|gdm3)
        [ "$(id -u)" != 0 ] || { echo 'Run as a regular user; only installation uses sudo.' >&2; exit 1; }
        systemctl is-active --quiet gdm.service || systemctl is-active --quiet gdm3.service || {
            echo 'GDM is not active. No services changed.' >&2; exit 1;
        } ;;
    "") echo "No display manager found. Name it: sh tools/setup-dm.sh gdm|sddm|plasmalogin|lightdm|greetd|ly" >&2
        echo "Or skip the login manager and run from a tty: sh tools/x12start -kms" >&2
        exit 1 ;;
    *)  echo "$dm is not supported: it must start /usr/share/wayland-sessions entries." >&2
        exit 1 ;;
esac

for tool in loginctl python3 xauth xkbcomp xdpyinfo dbus-run-session xfce4-session xfwm4 xfce4-panel xfdesktop; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
pkg-config --exists libinput x11 || {
    echo "Missing libinput or libX11 development files (see README.md)" >&2
    exit 1
}

sh tools/build.sh
build/c_input_queue
build/c_input_file
build/c_motion_queue
build/c_net_address
build/c_cpu_scale
build/c_kms_present
python3 -m tests.session_gdm
python3 -m tests.session_profiles

if [ "$(id -u)" = 0 ]; then
    sh tools/install-session.sh
    echo "Note: the X12 session refuses root. Log in as a regular user."
else
    sudo sh tools/install-session.sh
fi
echo "Save your work, log out, select X12 (Xfce, GPU) in $dm."
