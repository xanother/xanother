#!/bin/sh
# SPDX-License-Identifier: MIT
# Install only our own launchers. Never stop or reconfigure the display manager.
#
# session entries go to both session directories: wayland-sessions is
# read by GDM and SDDM, xsessions by LightDM, SDDM and GDM's X11 list.
# the same entry file works in both, the display manager just runs
# its Exec line. entries are installed only for desktop environments
# that are actually present on this machine.
set -eu
cd "$(dirname "$0")/.."
dest=${DESTDIR:-}
bin=$dest/usr/local/libexec/xanother-x12
entry=$dest/usr/share/wayland-sessions/xanother-x12.desktop
entry_x=$dest/usr/share/xsessions/xanother-x12.desktop
balanced=$dest/usr/share/wayland-sessions/xanother-balanced.desktop
balanced_x=$dest/usr/share/xsessions/xanother-balanced.desktop
copyentry=$dest/usr/share/wayland-sessions/xanother-readback.desktop
copyentry_x=$dest/usr/share/xsessions/xanother-readback.desktop
compat=$dest/usr/share/wayland-sessions/xanother-compat.desktop
compat_x=$dest/usr/share/xsessions/xanother-compat.desktop
bspwm_entry=$dest/usr/share/wayland-sessions/xanother-bspwm.desktop
bspwm_entry_x=$dest/usr/share/xsessions/xanother-bspwm.desktop
rescue=$dest/usr/local/share/applications/xanother-rescue.desktop
runner=$dest/usr/local/share/applications/xanother-run.desktop
app=$dest/usr/local/share/applications/xanother-window.desktop
case ${1:-install} in
  remove)
    rm -f "$bin/x12_apps.py" "$bin/x12-app" "$bin/x12-run" "$bin/x12-wayland" "$runner" "$rescue" "$bin/x12-rescue" "$balanced" "$balanced_x" "$copyentry" "$copyentry_x" "$entry" "$entry_x" "$compat" "$compat_x" "$bspwm_entry" "$bspwm_entry_x" "$bin/x12-display-check" "$app" "$bin/x12-server" "$bin/Xx12" "$bin/x12-session"
    rm -f "$dest/usr/share/wayland-sessions"/xanother-*.desktop "$dest/usr/share/xsessions"/xanother-*.desktop
    rmdir "$bin" 2>/dev/null || :
    exit 0 ;;
  install) ;;
  *) echo "usage: sh tools/install-session.sh [install|remove]" >&2; exit 2 ;;
esac
bridge=build/vendor/xserver/build/hw/x12/Xx12
for file in build/x12-rescue build/x12-display-check build/x12-server "$bridge"; do
    [ -x "$file" ] || { echo "Missing $file. Run sh tools/build.sh first" >&2; exit 1; }
done
for tool in python3 xauth xkbcomp xdpyinfo dbus-run-session loginctl; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
# at least one supported desktop must be installed; the per-desktop
# entries below are installed only for the ones actually present
any_desktop=
for bin_name in xfce4-session bspwm startplasma-x11 gnome-session mate-session \
                lxqt-session lxsession cinnamon-session budgie-desktop \
                enlightenment_start openbox i3; do
    command -v "$bin_name" >/dev/null && any_desktop=1
done
[ -n "$any_desktop" ] || {
    echo 'Install a supported desktop (Xfce, Plasma, GNOME, MATE, LXQt, LXDE, Cinnamon, Budgie, Enlightenment, bspwm, Openbox, i3) to run an X12 session.' >&2
    exit 1
}
# Read compile-time capabilities without executing a local binary as root.
grep -aq 'kms x11-window libinput ready-fd' build/x12-server || {
    echo 'Rebuild with libX11 and libinput development files for both modes.' >&2
    exit 1
}
install -d -m755 "$bin" "$(dirname "$entry")" "$(dirname "$entry_x")" "$(dirname "$app")"
install -m755 build/x12-display-check "$bin/x12-display-check"
install -m755 tools/x12-run "$bin/x12-run"
install -m755 tools/x12-wayland "$bin/x12-wayland"
install -m644 tools/xanother-rescue.desktop "$rescue"
install -m644 tools/xanother-run.desktop "$runner"
install -m755 build/x12-rescue "$bin/x12-rescue"
install -m755 build/x12-server "$bin/x12-server"
install -m755 "$bridge" "$bin/Xx12"
install -m644 tools/x12_apps.py "$bin/x12_apps.py"
install -m755 tools/x12-app "$bin/x12-app"
install -m755 tools/x12-session "$bin/x12-session"
install -m644 tools/xanother-window.desktop "$app"
# Remove entries left by older installations.
rm -f "$balanced" "$balanced_x" "$copyentry" "$copyentry_x"
# one entry file per session, linked into both session directories so
# every display manager finds it: GDM and SDDM read wayland-sessions,
# LightDM and SDDM also read xsessions
if command -v xfce4-session >/dev/null; then
    install -m644 tools/xanother-compat.desktop "$compat"
    install -m644 tools/xanother-compat.desktop "$compat_x"
    install -m644 tools/xanother-x12.desktop "$entry"
    install -m644 tools/xanother-x12.desktop "$entry_x"
fi
# one entry per other desktop actually installed; the template file
# name matches the --desktop key in x12-session and the installed
# name is xanother-<key>.desktop in both session directories
for spec in "bspwm:bspwm" "plasma:startplasma-x11" "gnome:gnome-session" \
            "mate:mate-session" "lxqt:lxqt-session" "lxde:lxsession" \
            "cinnamon:cinnamon-session" "budgie:budgie-desktop" \
            "enlightenment:enlightenment_start" "openbox:openbox" "i3:i3"; do
    key=${spec%%:*}
    bin_name=${spec#*:}
    command -v "$bin_name" >/dev/null || continue
    install -m644 "tools/xanother-$key.desktop" "$(dirname "$entry")/xanother-$key.desktop"
    install -m644 "tools/xanother-$key.desktop" "$(dirname "$entry_x")/xanother-$key.desktop"
done
if [ -z "$dest" ] && command -v restorecon >/dev/null 2>&1; then
    restorecon "$bin/x12_apps.py" "$bin/x12-app" "$bin/x12-run" "$runner" "$rescue" "$bin/x12-rescue" "$bin/x12-display-check" "$bin" "$bin/x12-server" "$bin/Xx12" "$bin/x12-session" "$app"
    for session in "$(dirname "$entry")"/xanother-*.desktop "$(dirname "$entry_x")"/xanother-*.desktop; do [ ! -f "$session" ] || restorecon "$session"; done
fi
echo 'Installed X12 sessions for all display managers (wayland-sessions + xsessions).'
