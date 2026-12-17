#!/bin/sh
# SPDX-License-Identifier: MIT
# Run only inside a disposable X12 desktop with two monitors.
set -eu
cd "$(dirname "$0")/.."
if [ "${1:-}" != "--disposable" ] || [ -z "${2:-}" ]; then
    echo "Usage: sh tests/desktop_capture_clipboard.sh --disposable SECOND_MONITOR_X (overwrites clipboard)"
    exit 2
fi
auth=$(dirname "${XAUTHORITY:?}")/capture.auth
test -r "$auth"
dir=$(mktemp -d)
owner=
cleanup() {
    if [ -n "$owner" ]; then kill "$owner" 2>/dev/null || true; fi
    rm -f "$dir/check" "$dir/clip" "$dir/log"
    rmdir "$dir"
}
trap cleanup EXIT
cc -Wall -Werror tests/c_x11_screen_capture.c -o "$dir/check" $(pkg-config --libs --cflags x11 xext)
cc -Wall -Werror tests/c_x11_clipboard.c -o "$dir/clip" $(pkg-config --libs --cflags x11)
"$dir/check" deny "$2"
XAUTHORITY="$auth" "$dir/check" allow "$2"
python3 tests/clipboard.py owner >"$dir/log" &
owner=$!
i=0
while ! grep -q ready "$dir/log"; do
    i=$((i+1))
    [ "$i" -lt 50 ] || exit 1
    sleep .1
done
"$dir/clip"
