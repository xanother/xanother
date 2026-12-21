#!/bin/sh
# SPDX-License-Identifier: MIT
# Run from the updated source root, passing an unpacked original tree.
set -eu
original=${1:?pass original source directory}
mkdir -p build
for version in orig src; do
    tree=.
    if [ "$version" = orig ]; then tree=$original; fi
    gcc -O2 -D_GNU_SOURCE -I"$tree/src/core" -I"$tree/src/render" \
        -I"$tree/src/backend" -I"$tree/src/frame" -Ibuild/gen \
        $(pkg-config --cflags libdrm 2>/dev/null || true) \
        -o "build/bench-$version" tests/c_bench_opaque.c "$tree/src/render/gpu.c" -ldl -lm
done
export MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink
echo 'round,variant,ms' >zink.csv
for i in 1 2 3 4 5 6; do
    names="orig src"
    if [ $((i%2)) = 0 ]; then names="src orig"; fi
    for d in $names; do
        "build/bench-$d" >build/opaque-times
        sed "s/^/$i,$d,/" build/opaque-times >>zink.csv
    done
done
