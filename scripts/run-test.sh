#!/bin/bash
# Runs a test from tests/ in two VMs, through the qemu-ntb harness.
# Usage: scripts/run-test.sh tests/t-seg.sh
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
EXTRA_SHARE="$ROOT/kmod/ntb_seg.ko $ROOT/tools/segtool" \
    exec "$QEMU_NTB/scripts/run-pair.sh" "$TEST"
