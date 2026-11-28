#!/bin/bash
# Runs a test from tests/ in two VMs (or, with MESH=<n>, n VMs with an NTB
# link between every two), through the qemu-ntb harness.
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
EXTRA="$ROOT/kmod/ntb_seg.ko $ROOT/tools/segtool $ROOT/tests/mesh-lib.sh"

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
    g++ -std=c++17 -O2 -static -pthread -I"$PUSHSEG/include" -o "$ROOT/build/psmulti" \
        "$ROOT/tools/psmulti.cpp" "$ROOT/build/pushseg/src/libpushseg.a"
    EXTRA="$EXTRA $ROOT/build/pushseg/examples/pushseg_pingpong $ROOT/build/psnotify"
    g++ -std=c++17 -O2 -static -pthread -I"$PUSHSEG/include" -o "$ROOT/build/psmesh" \
        "$ROOT/tools/psmesh.cpp" "$ROOT/build/pushseg/src/libpushseg.a"
    EXTRA="$EXTRA $ROOT/build/psmulti $ROOT/build/psmesh"
fi
# GRIDLANE: a gridlane checkout; its Gray-Scott apps are built statically
# against the PUSHSEG checkout (which needs the ntb backend)
if [ -n "${GRIDLANE:-}" ]; then
    cmake -S "$GRIDLANE" -B "$ROOT/build/gridlane" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_EXE_LINKER_FLAGS=-static \
        -DFETCHCONTENT_SOURCE_DIR_PUSHSEG="${PUSHSEG:?GRIDLANE needs PUSHSEG}" > /dev/null
    cmake --build "$ROOT/build/gridlane" --target gridlane_worker gridlane_coordinator \
        -j8 > /dev/null 2>&1
    EXTRA="$EXTRA $ROOT/build/gridlane/apps/gridlane_worker"
    EXTRA="$EXTRA $ROOT/build/gridlane/apps/gridlane_coordinator"
fi

# LINKS=2: a second NTB link between the VMs (for ntb_netdev next to ntb_seg)
# MESH=<n>: n VMs, an NTB link between every two (qemu-ntb's run-mesh.sh)
RUNNER=("$QEMU_NTB/scripts/run-pair.sh")
[ "${LINKS:-1}" = 2 ] && RUNNER=("$ROOT/scripts/run-pair2.sh")
[ -n "${MESH:-}" ] && RUNNER=("$QEMU_NTB/scripts/run-mesh.sh" "$MESH")
rc=0
EXTRA_SHARE="$EXTRA" QEMU_NTB="$QEMU_NTB" "${RUNNER[@]}" "$TEST" || rc=$?
# a test may come with a host-side check: tests/<name>.host.sh <share dir>
HOST="${TEST%.sh}.host.sh"
if [ $rc = 0 ] && [ -x "$HOST" ]; then
    "$HOST" "$QEMU_NTB/out/share" || rc=1
fi
exit $rc
