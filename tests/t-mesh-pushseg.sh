#!/bin/sh
# pushseg over its "ntb" backend in a mesh of VMs (MESH=3 PUSHSEG=<checkout>
# scripts/run-test.sh tests/t-mesh-pushseg.sh). Each VM has one NTB device
# per peer, ntb_seg shares one local segment between them, and two pushseg
# processes per VM use all links. tools/psmesh: every process sends
# notifications with data to every process on the other VMs and checks what
# it receives. Runs: fresh; all restarted; a and c talk while b reloads
# ntb_seg (their traffic must not notice); all again after the reload.
ME="$1"
. /mnt/share/mesh-lib.sh
NINST=2
NODE=$(($(idx $ME) - 1))
peers_of() { for v in $1; do printf '%s,' $(($(idx $v) - 1)); done | sed 's/,$//'; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko &&
    insmod $SHARE/ntb_seg.ko shared_local=1 seg_size=4194304 || fail "modules"
for p in $PEERS; do $SHARE/segtool -d $(dev_of $p) wait-ready 30 || fail "link to $p not ready"; done

MODE=$(cat $SHARE/lab-mode 2>/dev/null)
{
    echo "[apps]"; echo "mesh = $NINST"
    for v in $ALL; do echo "[node.$(($(idx $v) - 1))]"; echo "ntb = -"; done
    echo "[links]"; echo "default = ntb"
    echo "[backend.ntb]"; echo "processes = $NINST"
    [ "$MODE" = trapped ] && echo "dma_threshold = 0"
} > /tmp/mesh.conf
log "mode: ${MODE:-mapped}, node $NODE, peers $(peers_of "$PEERS"), $NINST processes per node"

# run <name> <peer VMs> <count>
run() {
    pids=""; i=0
    while [ $i -lt $NINST ]; do
        timeout 240 $SHARE/psmesh /tmp/mesh.conf $NODE "$(peers_of "$2")" $NINST $i $3 \
            > /tmp/m.$i 2>&1 &
        pids="$pids $!"; i=$((i + 1))
    done
    i=0
    for p in $pids; do
        wait $p; rc=$?
        while read -r l; do log "  $l"; done < /tmp/m.$i
        [ $rc = 0 ] && pass "$1: instance $i" || fail "$1: instance $i exit $rc"
        i=$((i + 1))
    done
}

barrier start
run "run 1" "$PEERS" 1000; barrier run1
run "run 2" "$PEERS" 1000; barrier run2

# a and c keep talking while b's links go down and up
barrier partial
if [ "$ME" = b ]; then
    sleep 1
    rmmod ntb_seg && insmod $SHARE/ntb_seg.ko shared_local=1 seg_size=4194304 ||
        fail "reload ntb_seg"
    log "reloaded ntb_seg"
else
    run "a and c during b's reload" "$(echo $PEERS | tr ' ' '\n' | grep -v '^b$' | tr '\n' ' ')" 4000
fi
for p in $PEERS; do $SHARE/segtool -d $(dev_of $p) wait-ready 30 || fail "link to $p not ready after reload"; done
barrier reloaded
run "run 3" "$PEERS" 1000; barrier run3

rmmod ntb_seg && pass "rmmod ntb_seg" || fail "rmmod ntb_seg"
log "RESULT: $FAILS failures"
