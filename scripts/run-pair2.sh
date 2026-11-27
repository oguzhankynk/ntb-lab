#!/bin/bash
# Like qemu-ntb's run-pair.sh, but with two NTB links between the VMs
# (QEMU device only): link 1 is PCI 00:04.0 in both guests, link 2 00:05.0.
# Usage: scripts/run-pair2.sh <test>   (QEMU_NTB: the qemu-ntb checkout)
set -uo pipefail
LAB="$(cd "$(dirname "$0")/.." && pwd)"
ROOT="${QEMU_NTB:-$(cd "$LAB/../qemu-ntb" && pwd)}"
TEST="${1:?test script required}"
export NTB_IMPL=qemu
. "$ROOT/scripts/lib-harness.sh"

prepare_share
mkdir -p "$RUN/link2"
declare -A pid
for n in a b; do
    SOCK2="$RUN/link2/$n.sock" AUTORUN=autorun.sh timeout "$TIMEOUT" \
        "$ROOT/scripts/run-vm.sh" "$n" "$RUN/$n.sock" > "$LOGS/vm-$n.log" 2>&1 < /dev/null &
    pid[$n]=$!
done
for n in a b; do
    wait "${pid[$n]}"; check_vm_rc "$n" $?
done
for n in a b; do
    check_result "$n"
    check_kernel_log "$n"
done
exit $HARNESS_FAIL
