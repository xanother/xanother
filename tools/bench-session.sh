#!/bin/sh
# Compare the same on-screen GLES workload; never change the active session.
set -eu
case ${1:-} in
  wayland) test -n "${WAYLAND_DISPLAY:-}"; bin=glmark2-es2-wayland ;;
  xwayland) test "${XDG_SESSION_TYPE:-}" = wayland; test -n "${DISPLAY:-}"; bin=glmark2-es2 ;;
  x11) test "${XDG_SESSION_TYPE:-}" = x11 && test -z "${X12_BRIDGE_SOCKET:-}" || { echo 'Run inside a native Xorg session' >&2; exit 1; }; bin=glmark2-es2 ;;
  x12) test -n "${X12_BRIDGE_SOCKET:-}" || { echo 'Run inside X12' >&2; exit 1; }; bin=glmark2-es2 ;;
  *) echo 'Usage: sh tools/bench-session.sh wayland|xwayland|x11|x12' >&2; exit 2 ;;
esac
printf 'Session: %s, DISPLAY=%s WAYLAND_DISPLAY=%s\n' "$1" "${DISPLAY:-}" "${WAYLAND_DISPLAY:-}"
exec "$bin" --swap-mode fifo -s 800x600 -b build:duration=3 -b texture:duration=3 -b shading:duration=3
