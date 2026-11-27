#!/bin/sh
# pushseg over its "ntb" backend, in both VMs (scripts/run-test.sh with
# PUSHSEG=<pushseg checkout>). Runs pushseg's pingpong example three times
# (latency with 8-byte stores, then 1 MiB writes): fresh, restarted, and
# after a link drop; then tools/psnotify sends notifications both ways.
ME="$1"
case "$ME" in a) PEER=b; SELF=0; OTHER=1; ROLE=ping ;; b) PEER=a; SELF=1; OTHER=0; ROLE=pong ;;
    *) echo "usage: $0 a|b"; exit 2 ;; esac
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
FAILS=0
: > "$RES"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_seg.ko seg_size=4194304 ||
    fail "modules"
$SHARE/segtool wait-ready 30 && pass "ntb_seg ready" || fail "ntb_seg not ready"

# Without directly mapped windows, bulk writes must go through DMA (memcpy
# into trapped MMIO is not possible), see pushseg's ntb backend notes.
MODE=$(cat $SHARE/lab-mode 2>/dev/null)
cat > /tmp/ntb.conf <<CONF
[apps]
pingpong = 1

[node.0]
ntb = -

[node.1]
ntb = -

[links]
0-1 = ntb

[backend.ntb]
device = /dev/ntb_seg0
$([ "$MODE" = trapped ] && echo "dma_threshold = 0")
CONF
log "mode: ${MODE:-mapped}"

barrier() {
    touch "$SYNC/$ME.$1"; i=0
    while [ ! -e "$SYNC/$PEER.$1" ]; do
        i=$((i + 1)); [ $i -gt 900 ] && { fail "barrier $1"; return 1; }; sleep 0.1
    done
}
run() {
    out=$(timeout 120 $SHARE/pushseg_pingpong /tmp/ntb.conf $SELF $OTHER $ROLE 2000 2>&1); rc=$?
    echo "$out" | while read -r l; do log "  $l"; done
    [ $rc = 0 ] && pass "pingpong $1 ($ROLE)" || fail "pingpong $1 exit $rc"
}

# 1: first run; 2: both processes start again on the same link (new
# generations, the old mailboxes still hold the first run's notices);
# 3: after b reloads ntb_seg (the link goes down and up)
run 1; barrier run1
run 2; barrier run2
if [ "$ME" = b ]; then
    rmmod ntb_seg && insmod $SHARE/ntb_seg.ko seg_size=4194304 || fail "reload ntb_seg"
fi
$SHARE/segtool wait-ready 30 || fail "ready after reload"
barrier reloaded
run 3
barrier run3

# notifications both ways at once, far more than the mailbox holds
out=$(timeout 120 $SHARE/psnotify /tmp/ntb.conf $SELF $OTHER 5000 2>&1); rc=$?
log "  $out"
[ $rc = 0 ] && pass "notifications both ways" || fail "notifications both ways (exit $rc)"
barrier done
rmmod ntb_seg && pass "rmmod ntb_seg" || fail "rmmod ntb_seg"
log "RESULT: $FAILS failures"
