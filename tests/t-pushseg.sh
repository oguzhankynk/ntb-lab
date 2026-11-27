#!/bin/sh
# pushseg over its "ntb" backend, in both VMs (scripts/run-test.sh with
# PUSHSEG=<pushseg checkout>). Runs pushseg's pingpong example: latency with
# 8-byte stores, then 1 MiB writes, a for ping and b for pong.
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

out=$(timeout 120 $SHARE/pushseg_pingpong /tmp/ntb.conf $SELF $OTHER $ROLE 2000 2>&1); rc=$?
echo "$out" | while read -r l; do log "  $l"; done
[ $rc = 0 ] && pass "pushseg pingpong ($ROLE)" || fail "pushseg pingpong exit $rc"

touch $SYNC/$ME.done
i=0; while [ ! -e $SYNC/$PEER.done ] && [ $i -lt 600 ]; do i=$((i + 1)); sleep 0.1; done
rmmod ntb_seg && pass "rmmod ntb_seg" || fail "rmmod ntb_seg"
log "RESULT: $FAILS failures"
