#!/bin/sh
# ntb_seg end to end, in both VMs at once (scripts/run-test.sh).
# Link and handshake, CPU and DMA data both ways, doorbells, latency,
# throughput, and the peer's module going away and coming back.
ME="$1"
case "$ME" in a) PEER=b ;; b) PEER=a ;; *) echo "usage: $0 a|b"; exit 2 ;; esac
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
T=$SHARE/segtool
FAILS=0
: > "$RES"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
check() { name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
barrier() {
    touch "$SYNC/$ME.$1"; i=0
    while [ ! -e "$SYNC/$PEER.$1" ]; do
        i=$((i + 1)); [ $i -gt 600 ] && { fail "barrier $1"; return 1; }; sleep 0.1
    done
}
MINE=$([ "$ME" = a ] && echo 1 || echo 2)
THEIRS=$([ "$ME" = a ] && echo 2 || echo 1)
LEN=1048576

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_seg.ko || fail "modules"
check "device node" test -c /dev/ntb_seg0
check "peer ready" $T wait-ready 30
log "$($T info)"

# CPU writes into the peer's segment, doorbell 0 says "done"
$T zero; barrier zero1
check "CPU write to peer" $T fill $MINE $LEN
$T ring 1
check "doorbell from peer" $T wait-db 1 10
check "CPU data from peer" $T check $THEIRS $LEN
barrier cpu

# The same with the DMA engine, doorbell 1
$T zero; barrier zero2
check "DMA write to peer" $T dma-fill $((MINE + 10)) $LEN
$T ring 2
check "doorbell 1 from peer" $T wait-db 2 10
check "DMA data from peer" $T check $((MINE == 1 ? 12 : 11)) $LEN
barrier dma

# Latency and throughput, one direction at a time
if [ "$ME" = a ]; then
    out=$($T ping 2000) && pass "ping ($out)" || fail "ping"
    log "$($T bw cpu 64)"
    log "$($T bw dma 256)"
else
    check "pong" $T pong 2000
fi
barrier perf

# A unloads ntb_seg while B keeps writing; B must notice, survive, and
# work again when A loads it back.
if [ "$ME" = b ]; then
    $T stream 6 & sp=$!
    barrier streaming
    barrier a-reloaded
    wait $sp && pass "writer survived the peer's reload" || fail "writer died"
    check "peer ready again" $T wait-ready 30
    check "CPU write after reload" $T fill 33 $LEN
    $T ring 1
else
    barrier streaming
    sleep 1
    rmmod ntb_seg && pass "rmmod with a writing peer" || fail "rmmod"
    sleep 1
    insmod $SHARE/ntb_seg.ko && pass "insmod again" || fail "insmod again"
    barrier a-reloaded
    check "peer ready again" $T wait-ready 30
    $T zero
    check "doorbell after reload" $T wait-db 1 20
    check "data after reload" $T check 33 $LEN
fi
barrier reload

# A's NTB device goes away (driver unbind) while a process has the window
# mapped and keeps writing: the process gets SIGBUS, the kernel stays clean.
if [ "$ME" = a ]; then
    $T stream 10 & sp=$!
    sleep 1
    DEV=$(basename "$(readlink -f /sys/class/misc/ntb_seg0/device/..)" 2>/dev/null)
    [ -n "$DEV" ] || DEV=$(ls /sys/bus/pci/drivers/ntb_hw_qntb | grep : | head -n 1)
    echo "$DEV" > /sys/bus/pci/drivers/ntb_hw_qntb/unbind && pass "unbind with a mapped writer" ||
        fail "unbind"
    wait $sp; rc=$?
    [ $rc = 135 ] && pass "writer got SIGBUS" || fail "writer exit $rc (want 135, SIGBUS)"
    [ ! -e /dev/ntb_seg0 ] && pass "device node gone" || fail "device node still there"
fi
barrier unbind

rmmod ntb_seg && pass "rmmod ntb_seg" || fail "rmmod ntb_seg"
log "RESULT: $FAILS failures"
