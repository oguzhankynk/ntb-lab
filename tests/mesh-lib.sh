# Helpers for tests that run in a mesh of VMs (MESH=<n> scripts/run-test.sh).
# Sourced by the test with ME set to this VM's name. mesh.txt (from
# qemu-ntb's run-mesh.sh) lists each VM and its peers in device order.
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
FAILS=0
: > "$RES"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }

ALL=$(cut -d' ' -f1 $SHARE/mesh.txt | tr '\n' ' ')
PEERS=$(grep "^$ME " $SHARE/mesh.txt | cut -d' ' -f2-)
idx() { echo "abcdef" | sed "s/$1.*//" | wc -c; }   # a=1, b=2, ...

# barrier <name>: every VM got here (at most 90 s)
barrier() {
    touch "$SYNC/$ME.$1"; _i=0
    for _v in $ALL; do
        while [ ! -e "$SYNC/$_v.$1" ]; do
            _i=$((_i + 1)); [ $_i -gt 900 ] && { fail "barrier $1 timed out"; return 1; }
            sleep 0.1
        done
    done
}

# dev_of <peer>: the ntb_seg device whose link leads to that peer. The NTB
# devices sit at consecutive PCI slots in peer order; each ntb_seg device's
# parent is its NTB device, whose parent is the PCI function.
dev_of() {
    _k=1
    for _p in $PEERS; do
        if [ "$_p" = "$1" ]; then
            for _d in /sys/class/misc/ntb_seg*; do
                _pci=$(basename "$(dirname "$(readlink -f "$_d/device")")")
                echo "$_pci /dev/$(basename "$_d")"
            done | sort | sed -n "${_k}p" | cut -d' ' -f2
            return
        fi
        _k=$((_k + 1))
    done
}
