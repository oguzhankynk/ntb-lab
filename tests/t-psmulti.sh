#!/bin/sh
# Several pushseg processes per node on one NTB link (scripts/run-test.sh
# with PUSHSEG=<pushseg checkout>). Three instances of tools/psmulti run in
# each VM; each sends notifications with data to all three on the other
# side at once and checks what the three send it. Then all six start again
# in the same partitions, and once more with segtool reading events at the
# same time (ntb_seg gives every open file every event).
ME="$1"
case "$ME" in a) PEER=b; SELF=0; OTHER=1 ;; b) PEER=a; SELF=1; OTHER=0 ;;
    *) echo "usage: $0 a|b"; exit 2 ;; esac
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
N=3
FAILS=0
: > "$RES"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_seg.ko seg_size=4194304 ||
    fail "modules"
$SHARE/segtool wait-ready 30 && pass "ntb_seg ready" || fail "ntb_seg not ready"

MODE=$(cat $SHARE/lab-mode 2>/dev/null)
cat > /tmp/ntb.conf <<CONF
[apps]
multi = $N

[node.0]
ntb = -

[node.1]
ntb = -

[links]
0-1 = ntb

[backend.ntb]
device = /dev/ntb_seg0
processes = $N
$([ "$MODE" = trapped ] && echo "dma_threshold = 0")
CONF
log "mode: ${MODE:-mapped}, $N processes per node"

barrier() {
    touch "$SYNC/$ME.$1"; i=0
    while [ ! -e "$SYNC/$PEER.$1" ]; do
        i=$((i + 1)); [ $i -gt 900 ] && { fail "barrier $1"; return 1; }; sleep 0.1
    done
}
run() {
    pids=""
    i=0
    while [ $i -lt $N ]; do
        timeout 180 $SHARE/psmulti /tmp/ntb.conf $SELF $OTHER $N $i 2000 > /tmp/m.$i 2>&1 &
        pids="$pids $!"
        i=$((i + 1))
    done
    i=0
    for p in $pids; do
        wait $p; rc=$?
        while read -r l; do log "  $l"; done < /tmp/m.$i
        [ $rc = 0 ] && pass "$1: instance $i" || fail "$1: instance $i exit $rc"
        i=$((i + 1))
    done
}

run "run 1"; barrier run1
run "run 2"; barrier run2
# a fourth reader of the device: its events must not take the others' away
$SHARE/segtool events 120 > /tmp/watch.txt 2>&1 &
W=$!
run "run 3 with segtool watching"; barrier run3
kill $W 2>/dev/null; wait $W 2>/dev/null
grep -q "^doorbell" /tmp/watch.txt && pass "segtool saw events too" || fail "segtool saw no events"
barrier done
rmmod ntb_seg && pass "rmmod ntb_seg" || fail "rmmod ntb_seg"
log "RESULT: $FAILS failures"
