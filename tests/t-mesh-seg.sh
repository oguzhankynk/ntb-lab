#!/bin/sh
# ntb_seg in a mesh of VMs (MESH=3 scripts/run-test.sh tests/t-mesh-seg.sh).
# Each VM has one NTB device per peer and loads ntb_seg with shared_local=1,
# so all its devices have one local segment. Every VM writes into every
# peer, with the CPU and with DMA, each into its own slot; the owner checks
# all slots through one device, so they must be in one memory. Then b
# reloads the module: its links go down and up, the links between the other
# VMs must not notice, and the transfers work again.
ME="$1"
. /mnt/share/mesh-lib.sh
SLOT=65536          # each writer's slot: CPU at idx*2*SLOT, DMA right after
T=/mnt/share/segtool

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_seg.ko shared_local=1 ||
    fail "modules"
for p in $PEERS; do
    D=$(dev_of $p)
    [ -n "$D" ] || { fail "no device for $p"; continue; }
    $T -d $D wait-ready 30 && pass "$D to $p ready" || fail "$D to $p not ready"
done
log "$($T -d $(dev_of $(echo $PEERS | cut -d' ' -f1)) info)"
$T -d $(dev_of $(echo $PEERS | cut -d' ' -f1)) info | grep -q "shared local" &&
    pass "shared local segment" || fail "no shared local segment"

seed() { echo $(($(idx $1) * 10 + $(idx $2))); }   # writer, owner

# transfer <round>: write into every peer, ring it, check what every peer wrote
transfer() {
    $T -d $(dev_of $(echo $PEERS | cut -d' ' -f1)) zero
    barrier "zero$1"
    for p in $PEERS; do
        D=$(dev_of $p); off=$(($(idx $ME) * 2 * SLOT))
        $T -d $D fill $(seed $ME $p) $SLOT $off &&
            $T -d $D dma-fill $(($(seed $ME $p) + 100)) $SLOT $((off + SLOT)) &&
            $T -d $D ring 1 || fail "round $1: write to $p"
    done
    for p in $PEERS; do
        $T -d $(dev_of $p) wait-db 1 20 || fail "round $1: no doorbell from $p"
    done
    # all through one device: the slots of every peer are in one memory
    D0=$(dev_of $(echo $PEERS | cut -d' ' -f1))
    for p in $PEERS; do
        off=$(($(idx $p) * 2 * SLOT))
        $T -d $D0 check $(seed $p $ME) $SLOT $off &&
            $T -d $D0 check $(($(seed $p $ME) + 100)) $SLOT $((off + SLOT)) &&
            pass "round $1: CPU and DMA data from $p" || fail "round $1: data from $p"
    done
    barrier "checked$1"
}

transfer 1

# link generations of the links that do not involve b
gens() { for p in $PEERS; do [ $p = b ] || $T -d $(dev_of $p) info | sed 's/.*gen \([0-9]*\).*/\1/'; done; }
G1=$(gens)
barrier reload
if [ "$ME" = b ]; then
    rmmod ntb_seg && insmod $SHARE/ntb_seg.ko shared_local=1 || fail "reload ntb_seg"
fi
for p in $PEERS; do $T -d $(dev_of $p) wait-ready 30 || fail "$p not ready after reload"; done
barrier reloaded
if [ "$ME" != b ]; then
    G2=$(gens)
    [ "$G1" = "$G2" ] && pass "links not involving b undisturbed" ||
        fail "links not involving b changed: $G1 -> $G2"
fi
transfer 2

barrier done
rmmod ntb_seg && pass "rmmod ntb_seg" || fail "rmmod ntb_seg"
log "RESULT: $FAILS failures"
