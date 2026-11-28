#!/bin/sh
# gridlane's Gray-Scott demonstrator across the two VMs
# (LINKS=2 GRIDLANE=... PUSHSEG=... scripts/run-test.sh tests/t-gridlane.sh).
#
#   VM a: node 0 (coordinator) and node 1 (worker application, 4 threads)
#   VM b: node 2 (worker application, 4 threads)
#
# Data plane between the workers (1-2): pushseg's ntb backend on NTB link 1;
# then, for comparison, a second run with TCP for it too.
# Control plane and the coordinator: TCP, over ntb_netdev on NTB link 2.
# The host compares both runs with the Python reference afterwards
# (t-gridlane.host.sh).
ME="$1"
case "$ME" in a) PEER=b; IP=10.10.0.1; PIP=10.10.0.2 ;; b) PEER=a; IP=10.10.0.2; PIP=10.10.0.1 ;;
    *) echo "usage: $0 a|b"; exit 2 ;; esac
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
OUT=$SHARE/gs
FAILS=0
: > "$RES"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
barrier() {
    touch "$SYNC/$ME.$1"; i=0
    while [ ! -e "$SYNC/$PEER.$1" ]; do
        i=$((i + 1)); [ $i -gt 1200 ] && { fail "barrier $1"; return 1; }; sleep 0.1
    done
}

# ntb_seg takes link 1; link 2 goes to ntb_transport and ntb_netdev
ls /sys/class/net > /tmp/net.before
modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko || fail "ntb_hw_qntb"
insmod $SHARE/ntb_seg.ko seg_size=4194304 || fail "ntb_seg"
echo 0000:00:05.0 > /sys/bus/ntb/drivers/ntb_seg/unbind || fail "unbind link 2 from ntb_seg"
modprobe ntb_transport && modprobe ntb_netdev || fail "ntb_netdev"
sleep 1
IF=$(ls /sys/class/net | grep -vxF -f /tmp/net.before | head -n 1)
ip addr add $IP/24 dev $IF && ip link set $IF up && ip link set lo up
# the netdev's carrier comes with ntb_transport's link (both ends loaded)
i=0; until [ "$(cat /sys/class/net/$IF/carrier 2>/dev/null)" = 1 ]; do
    i=$((i + 1)); [ $i -gt 600 ] && break; sleep 0.1; done
i=0; until ping -c 1 -W 1 $PIP > /dev/null 2>&1; do
    i=$((i + 1)); [ $i -gt 120 ] && break; done
ping -c 1 -W 1 $PIP > /dev/null 2>&1 && pass "TCP/IP over NTB link 2 ($IF)" || fail "no ping over $IF"
$SHARE/segtool wait-ready 30 && pass "ntb_seg on NTB link 1" || fail "ntb_seg not ready"

MODE=$(cat $SHARE/lab-mode 2>/dev/null)
LAYOUT=1:0:4,2:0:4
NODE=$([ "$ME" = a ] && echo 1 || echo 2)

# run <data plane backend for 1-2>: one full run into $SHARE/gs-<backend>
run() {
    DP=$1
    OUT=$SHARE/gs-$DP
    cat > /tmp/system.conf <<CONF
[apps]
coordinator = 1
worker = 2

[node.0]
tcp = 10.10.0.1:20000

[node.1]
tcp = 10.10.0.1:21000
ntb = -

[node.2]
tcp = 10.10.0.2:22000
ntb = -

[links]
default = tcp
1-2 = $DP

[backend.ntb]
device = /dev/ntb_seg0
$([ "$MODE" = trapped ] && echo "dma_threshold = 0")
CONF
    [ "$ME" = a ] && { rm -rf $OUT; mkdir -p $OUT; cp /tmp/system.conf $OUT/; }
    barrier configured-$DP
    $SHARE/gridlane_worker --system /tmp/system.conf --layout $LAYOUT --node $NODE --inst 0 \
        --out $OUT > /tmp/worker.log 2>&1 &
    wp=$!
    sleep 1
    if [ "$DP" = ntb ]; then
        grep -q ntb_seg0 /proc/$wp/maps && pass "worker node $NODE maps /dev/ntb_seg0" ||
            fail "worker node $NODE does not use ntb_seg"
    fi
    if [ "$ME" = a ]; then
        timeout 240 $SHARE/gridlane_coordinator --system /tmp/system.conf --layout $LAYOUT \
            --sim 6 --analysis 2 --width 128 --height 128 --steps 400 --every 100 --seed 1 \
            --report $OUT/report.json > /tmp/coord.log 2>&1 &&
            pass "coordinator finished ($DP)" || { fail "coordinator ($DP)"; tail -n 20 /tmp/coord.log; }
        cp /tmp/coord.log $OUT/coordinator.log
    fi
    wait $wp && pass "worker node $NODE finished ($DP)" ||
        { fail "worker node $NODE ($DP)"; tail -n 20 /tmp/worker.log; }
    cp /tmp/worker.log $OUT/worker-$NODE-0.log
    barrier done-$DP
}

run ntb
run tcp
log "RESULT: $FAILS failures"
