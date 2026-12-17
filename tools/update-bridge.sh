#!/bin/sh
# Update only the bridge and its matching session launcher.
set -eu
cd "$(dirname "$0")/.."
dest=/usr/local/libexec/xanother-x12
bridge=build/vendor/xserver/build/hw/x12/Xx12
test -x "$bridge" && test -f tools/x12_apps.py && test -f tools/x12-session || exit 1
install --backup=numbered -m755 "$bridge" "$dest/Xx12"
install --backup=numbered -m644 tools/x12_apps.py "$dest/x12_apps.py"
install --backup=numbered -m755 tools/x12-session "$dest/x12-session"
if command -v restorecon >/dev/null; then
    restorecon "$dest/Xx12" "$dest/x12_apps.py" "$dest/x12-session"
fi
cmp "$bridge" "$dest/Xx12"
cmp tools/x12_apps.py "$dest/x12_apps.py"
cmp tools/x12-session "$dest/x12-session"
