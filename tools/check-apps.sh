#!/bin/sh
# SPDX-License-Identifier: MIT
# Read-only checks. Do not start applications or upload logs.
export LC_ALL=C
printf 'Profile=%s DISPLAY=%s DRI3 request=%s Glamor request=%s\n' \
    "${X12_PROFILE:-unknown}" "${DISPLAY:-unset}" "${X12_BRIDGE_DRI3:-unknown}" "${X12_BRIDGE_GLAMOR:-unknown}"
if command -v xdpyinfo >/dev/null; then
    timeout 6 xdpyinfo -queryExtensions | grep -E 'GLX|DRI[23]|Present|XInputExtension|dimensions:'
fi
if command -v glxinfo >/dev/null; then
    timeout 8 glxinfo -B 2>&1 | grep -aEi 'error|failed|direct rendering|renderer|vendor|version string'
else
    echo 'glxinfo unavailable'
fi
if command -v vulkaninfo >/dev/null; then
    timeout 10 vulkaninfo --summary 2>&1 | grep -aEi 'ERROR|deviceName|driverName|driverInfo' | head -15
fi
if command -v nvidia-smi >/dev/null; then
    echo 'GPU, decoder utilization (%)'
    timeout 5 nvidia-smi --query-gpu=name,utilization.gpu,utilization.decoder --format=csv
fi
command -v steam || echo 'steam absent from PATH'
if command -v flatpak >/dev/null && flatpak info com.valvesoftware.Steam >/dev/null 2>&1; then
    echo 'Steam Flatpak installed'
fi
if command -v rpm >/dev/null; then
    rpm -q libglvnd-glx.i686 vulkan-loader.i686 xorg-x11-drv-nvidia-libs.i686
fi
state=${XDG_STATE_HOME:-"$HOME/.local/state"}/x12
latest=$(ls -t "$state"/kms-*.log 2>/dev/null | head -1)
if [ -n "$latest" ]; then
    grep -aEi '(X12|Stage 6) profile|requested glamor|X12-BRIDGE: glamor|Xx12: (dri3|dmabuf)|GL_RENDERER|output path|slow composition|no flip completion|delayed flip|page flip failed' "$latest" | tail -30
fi
echo '== Display diagnostics =='
if [ -n "$latest" ]; then
    grep -aEi 'GL_INVALID_OPERATION|fbo incomplete|PRIME probe|GBM slot|failed to create dri3|GenerateDump|stalled fd|out buffer full|display confirmed|desktop ready|backend: live' "$latest" | tail -25
fi
printf 'Firefox minidumps in current config: '
find "${XDG_CONFIG_HOME:-$HOME/.config}/mozilla/firefox" "$HOME/.mozilla/firefox" -name '*.dmp' -type f 2>/dev/null | wc -l
for folder in "$HOME/.local/share/Steam" "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"; do
    for log in "$folder/logs/bootstrap_log.txt" "$folder/logs/webhelper.txt"; do
        if [ -r "$log" ]; then
            echo "Recent Steam errors in ${log##*/}"
            grep -aiE 'fatal|failed|error|GLX|vulkan' "$log" | tail -5 | cut -c1-220
        fi
    done
done
echo '== X12 GLX via Zink (host only) =='
if command -v glxinfo >/dev/null; then
    timeout 10 env __GLX_VENDOR_LIBRARY_NAME=mesa MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glxinfo -B 2>&1 |
      grep -aiE 'error|failed|renderer|vendor|accelerated|direct rendering'
fi
if [ -n "$latest" ]; then
    grep -aiE 'DRI3 (verified|import failed|render node)' "$latest" | tail -12
fi
