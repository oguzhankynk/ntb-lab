#!/bin/bash
# Runs a test from tests/ in two VMs, through the qemu-ntb harness.
# Usage: scripts/run-test.sh tests/t-seg.sh
#        PUSHSEG=../projects/pushseg scripts/run-test.sh tests/t-pushseg.sh
# QEMU_NTB: the qemu-ntb checkout (default: ../qemu-ntb). NTB_IMPL and
# FAST_MW are passed on (defaults: the QEMU device, fast windows on).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
QEMU_NTB="${QEMU_NTB:-$(cd "$ROOT/../qemu-ntb" && pwd)}"
TEST="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
export NTB_IMPL="${NTB_IMPL:-qemu}"

make -s -C "$ROOT/kmod" QEMU_NTB="$QEMU_NTB" > /dev/null
make -s -C "$ROOT/tools"
make -s -C "$QEMU_NTB/driver" > /dev/null
EXTRA="$ROOT/kmod/ntb_seg.ko $ROOT/tools/segtool"

# lab-mode tells the guests whether the window is mapped RAM or trapped MMIO
mkdir -p "$ROOT/build"
if [ "${FAST_MW:-on}" = off ] || [ "$NTB_IMPL" = ntbd ]; then echo trapped; else echo mapped; fi \
    > "$ROOT/build/lab-mode"
EXTRA="$EXTRA $ROOT/build/lab-mode"

# PUSHSEG: a pushseg checkout; its pingpong example is built statically
if [ -n "${PUSHSEG:-}" ]; then
    cmake -S "$PUSHSEG" -B "$ROOT/build/pushseg" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_EXE_LINKER_FLAGS=-static -DPUSHSEG_BUILD_TESTS=OFF > /dev/null
    cmake --build "$ROOT/build/pushseg" --target pushseg_pingpong -j8 > /dev/null 2>&1
    g++ -std=c++17 -O2 -static -pthread -I"$PUSHSEG/include" -o "$ROOT/build/psnotify" \
        "$ROOT/tools/psnotify.cpp" "$ROOT/build/pushseg/src/libpushseg.a"
    EXTRA="$EXTRA $ROOT/build/pushseg/examples/pushseg_pingpong $ROOT/build/psnotify"
fi
EXTRA_SHARE="$EXTRA" exec "$QEMU_NTB/scripts/run-pair.sh" "$TEST"
