#!/bin/sh
# SPDX-License-Identifier: MIT
# Install only our own launchers. Never stop or reconfigure the display manager.
set -eu
cd "$(dirname "$0")/.."
dest=${DESTDIR:-}
bin=$dest/usr/local/libexec/xanother-x12
entry=$dest/usr/share/wayland-sessions/xanother-x12.desktop
balanced=$dest/usr/share/wayland-sessions/xanother-balanced.desktop
copyentry=$dest/usr/share/wayland-sessions/xanother-readback.desktop
compat=$dest/usr/share/wayland-sessions/xanother-compat.desktop
rescue=$dest/usr/local/share/applications/xanother-rescue.desktop
runner=$dest/usr/local/share/applications/xanother-run.desktop
app=$dest/usr/local/share/applications/xanother-window.desktop
case ${1:-install} in
  remove)
    rm -f "$bin/x12_apps.py" "$bin/x12-app" "$bin/x12-run" "$runner" "$rescue" "$bin/x12-rescue" "$balanced" "$copyentry" "$entry" "$compat" "$bin/x12-display-check" "$app" "$bin/x12-server" "$bin/Xx12" "$bin/x12-session"
    rmdir "$bin" 2>/dev/null || :
    exit 0 ;;
  install) ;;
  *) echo "usage: sh tools/install-session.sh [install|remove]" >&2; exit 2 ;;
esac
bridge=build/vendor/xserver/build/hw/x12/Xx12
for file in build/x12-rescue build/x12-display-check build/x12-server "$bridge"; do
    [ -x "$file" ] || { echo "Missing $file. Run sh tools/build.sh first" >&2; exit 1; }
done
for tool in python3 xauth xkbcomp xdpyinfo dbus-run-session loginctl xfce4-session xfwm4 xfce4-panel xfdesktop; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
# Read compile-time capabilities without executing a local binary as root.
grep -aq 'kms x11-window libinput ready-fd' build/x12-server || {
    echo 'Rebuild with libX11 and libinput development files for both modes.' >&2
    exit 1
}
install -d -m755 "$bin" "$(dirname "$entry")" "$(dirname "$app")"
install -m755 build/x12-display-check "$bin/x12-display-check"
install -m755 tools/x12-run "$bin/x12-run"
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
rm -f "$balanced" "$copyentry"
install -m644 tools/xanother-compat.desktop "$compat"
install -m644 tools/xanother-x12.desktop "$entry"
if [ -z "$dest" ] && command -v restorecon >/dev/null 2>&1; then
    restorecon "$bin/x12_apps.py" "$bin/x12-app" "$bin/x12-run" "$runner" "$rescue" "$bin/x12-rescue" "$compat" "$bin/x12-display-check" "$bin" "$bin/x12-server" "$bin/Xx12" "$bin/x12-session" "$app" "$entry"
fi
echo 'Installed X12 GPU, Compatible and window launchers.'
