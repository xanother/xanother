#!/bin/sh
# Run from the Xanother source root. No sudo, no modesets, no configuration changes.
set -u
echo '== NVIDIA =='
if command -v nvidia-smi >/dev/null; then
    nvidia-smi --query-gpu=name,driver_version,pci.bus_id --format=csv
else
    echo 'nvidia-smi недоступен'
fi
if [ -r /sys/module/nvidia_drm/parameters/modeset ]; then
    printf 'nvidia_drm modeset: '
    cat /sys/module/nvidia_drm/parameters/modeset
else
    echo 'Режим nvidia_drm неизвестен'
fi
echo '== DRM =='
for node in /dev/dri/card* /dev/dri/renderD*; do
    [ -c "$node" ] || continue
    base=/sys/class/drm/${node##*/}/device
    printf '%s  PCI=%s  driver=%s\n' "$node" "$(basename "$(readlink -f "$base")")" "$(basename "$(readlink -f "$base/driver")")"
done
echo '== GBM =='
if command -v ldconfig >/dev/null; then
    ldconfig -p | grep -E 'lib(nvidia-egl-gbm|gbm|EGL_nvidia|GLESv2)\.so'
fi
if [ ! -x build/c_gbm_present ]; then
    echo 'Нет build/c_gbm_present. Тест буферов пропущен.'
    exit 2
fi
found=0
for node in /dev/dri/renderD*; do
    [ -c "$node" ] || continue
    base=/sys/class/drm/${node##*/}/device
    [ "$(cat "$base/vendor" 2>/dev/null)" = 0x10de ] || continue
    found=1
    echo "== $node =="
    if ! result=$(build/c_gbm_present "$node" 2>&1); then
        printf '%s\n' "$result"
        exit 1
    fi
    printf '%s\n' "$result"
    case "$result" in
      *'gbm present: PASS'*) echo 'Проверены буферы GBM. Вывод KMS на монитор не проверялся.' ;;
      *) echo 'Нет подтверждения PASS.'; exit 2 ;;
    esac
done
if [ "$found" = 0 ]; then
    echo 'Нет доступного render-узла NVIDIA. Проверка пропущена.'
    exit 2
fi
