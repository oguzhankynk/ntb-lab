#!/bin/sh
# gridlane's Gray-Scott demonstrator on three VMs in a mesh
# (MESH=3 MESH_NET=1 GRIDLANE=... PUSHSEG=... scripts/run-test.sh tests/t-mesh-gridlane.sh).
#
#   VM a: node 0 (coordinator) and node 1 (worker application, 4 threads)
#   VM b: node 2, VM c: node 3 (worker applications, 4 threads each)
#
# Data plane between the workers (1-2, 1-3, 2-3): pushseg's ntb backend, each
# pair on its own NTB link, ntb_seg with one shared local segment per VM;
# then, for comparison, a second run with TCP for it too. Control plane and
# the coordinator: TCP on the VMs' extra network (MESH_NET), not on NTB. The
# host compares both runs with the Python reference afterwards.
ME="$1"
. /mnt/share/mesh-lib.sh
NODE=$(($(idx $ME) + 0))     # a: 1, b: 2, c: 3
IP=10.42.0.$(idx $ME)

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko &&
    insmod $SHARE/ntb_seg.ko shared_local=1 seg_size=4194304 || fail "modules"
IF=$(grep -l "52:54:00:42:00" /sys/class/net/*/address 2>/dev/null | head -n 1 | cut -d/ -f5)
[ -n "$IF" ] || fail "no extra network (MESH_NET=1)"
ip addr add $IP/24 dev "$IF" && ip link set "$IF" up && ip link set lo up
for p in $PEERS; do
    $SHARE/segtool -d $(dev_of $p) wait-ready 30 || fail "NTB link to $p not ready"
done
barrier net
for p in $PEERS; do
    ping -c 1 -W 5 10.42.0.$(idx $p) > /dev/null && pass "network to $p" || fail "network to $p"
done

MODE=$(cat $SHARE/lab-mode 2>/dev/null)
LAYOUT=1:0:4,2:0:4,3:0:4

# run <data plane backend between the workers>: one full run into $SHARE/gs-<backend>
run() {
    DP=$1
    OUT=$SHARE/gs-$DP
    cat > /tmp/system.conf <<CONF
[apps]
coordinator = 1
worker = 3

[node.0]
tcp = 10.42.0.1:20000

[node.1]
tcp = 10.42.0.1:21000
ntb = -

[node.2]
tcp = 10.42.0.2:22000
ntb = -

[node.3]
tcp = 10.42.0.3:23000
ntb = -

[links]
default = tcp
1-2 = $DP
1-3 = $DP
2-3 = $DP

[backend.ntb]
$([ "$MODE" = trapped ] && echo "dma_threshold = 0")
CONF
    [ "$ME" = a ] && { rm -rf $OUT; mkdir -p $OUT; cp /tmp/system.conf $OUT/; }
    barrier configured-$DP
    $SHARE/gridlane_worker --system /tmp/system.conf --layout $LAYOUT --node $NODE --inst 0 \
        --out $OUT > /tmp/worker.log 2>&1 &
    wp=$!
    sleep 1
    if [ "$DP" = ntb ]; then
        n=$(grep -c "ntb_seg" /proc/$wp/maps)
        [ "$n" -gt 0 ] && pass "worker node $NODE maps ntb_seg ($n mappings)" ||
            fail "worker node $NODE does not use ntb_seg"
    fi
    if [ "$ME" = a ]; then
        timeout 300 $SHARE/gridlane_coordinator --system /tmp/system.conf --layout $LAYOUT \
            --sim 8 --analysis 4 --width 128 --height 128 --steps 400 --every 100 --seed 1 \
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
