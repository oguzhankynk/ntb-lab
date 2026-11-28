# ntb-lab

**Use a PCIe NTB link from ordinary programs.** `ntb_seg` is a small Linux
kernel module that gives user space shared memory with the other host (both
ways), doorbells and the NTB's DMA engine, through one device file. This
repository also has two Linux VMs on a virtual NTB to try it in, a
tutorial, and tests that run in both VMs at once.

[![release](https://img.shields.io/github/v/release/oguzhankynk/ntb-lab)](https://github.com/oguzhankynk/ntb-lab/releases/latest)
[![docs](https://img.shields.io/badge/docs-oguzhankynk.github.io%2Fntb--lab-blue)](https://oguzhankynk.github.io/ntb-lab/)
[![license](https://img.shields.io/badge/license-GPL--2.0%20%2F%20MIT-green)](https://github.com/oguzhankynk/ntb-lab/blob/main/LICENSING.md)

```c
int fd = open("/dev/ntb_seg0", O_RDWR);
volatile uint64_t *peer = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                               fd, NTB_SEG_MMAP_REMOTE);     /* the other host's memory */
peer[0] = 42;                                                /* a plain store lands there */
uint64_t bell = 1;
ioctl(fd, NTB_SEG_IOC_RING, &bell);                          /* and wakes it up */
```

On the other host, `read()` on the same device returns the doorbell, and the
value is in its own memory (`NTB_SEG_MMAP_LOCAL`), read with a plain load.

```mermaid
flowchart LR
    subgraph A["VM a"]
        direction TB
        a1["your program<br/>mmap /dev/ntb_seg0"] --- a2["ntb_seg"] --- a3["ntb_hw_qntb"]
    end
    subgraph B["VM b"]
        direction TB
        b1["your program<br/>mmap /dev/ntb_seg0"] --- b2["ntb_seg"] --- b3["ntb_hw_qntb"]
    end
    a3 <-->|qntb device in QEMU| b3
```

The virtual NTB comes from [qemu-ntb](https://github.com/oguzhankynk/qemu-ntb).
`ntb_seg` uses only the Linux NTB API, so the same module and programs are
meant for real NTB hardware too (not yet tried on one).

## Quick start

You need a qemu-ntb checkout next to this one, with its prebuilt bundle
(QEMU with the device, the guest kernel, `ntb_hw_qntb` and a kit to build
modules for that kernel) or a
[source build](https://github.com/oguzhankynk/qemu-ntb/blob/main/docs/getting-started.md).
On an x86-64 Linux host with `gcc`, `make` and a static C library:

```sh
git clone https://github.com/oguzhankynk/qemu-ntb ../qemu-ntb
../qemu-ntb/scripts/get-prebuilt.sh                             # nothing to build
scripts/run-test.sh tests/t-seg.sh                              # both VMs, all checks
```

`run-test.sh` builds the module and `segtool`, starts two VMs through the
qemu-ntb harness and runs the test in both. `FAST_MW=off` uses the slower
message path of the device, `NTB_IMPL=ntbd` the vfio-user prototype.

## What is here

| Path | Contents |
|---|---|
| `kmod/ntb_seg.c` | The kernel module: `/dev/ntb_segN` per NTB device |
| `include/uapi/linux/ntb_seg.h` | Its user-space interface (ioctls, mmap offsets, events) |
| `tools/segtool.c` | A command-line tool on top of it, also used by the tests |
| `tests/` | Tests that run in both VMs at once |
| `docs/` | [Tutorial](tutorial.md) and [API reference](api.md) |

## Status

`tests/t-seg.sh`, `t-pushseg.sh`, `t-psmulti.sh` and `t-gridlane.sh` pass (the last needs the
QEMU device). `t-seg.sh` runs on all three: the QEMU device with fast windows,
without them, and `ntbd`. It checks the handshake, CPU and DMA transfers in
both directions with data verification, doorbells, round-trip latency,
throughput, and the peer unloading and reloading the module while the other
side keeps writing.

## pushseg over NTB

[pushseg](https://github.com/oguzhankynk/pushseg) has an `ntb` backend on top of
`ntb_seg`. `tests/t-pushseg.sh` runs its ping-pong example between the two VMs:

```sh
PUSHSEG=/path/to/pushseg scripts/run-test.sh tests/t-pushseg.sh
```

| Setup | Round trip (median) | 1 MiB writes |
|---|---|---|
| QEMU device, fast windows | 0.16 µs | 2.7 GB/s |
| QEMU device, message path (`dma_threshold = 0`) | 105 µs | 470 MB/s |
| `ntbd` (`dma_threshold = 0`) | 60 µs | 2.0 GB/s |

Both VMs run on one laptop, so with fast windows the "link" is shared memory;
real NTB hardware adds its PCIe latency.

Several processes per node can share the link: set `processes` in
`[backend.ntb]` (the same on both nodes) and each process takes a partition
of the node's segment. `tests/t-psmulti.sh` runs three processes in each VM;
every one sends 2000 notifications with data to each of the three on the
other side at once and checks what it receives, then all six start again,
and once more with `segtool events` reading the device as a seventh reader
(`ntb_seg` gives every open file every event). It passes on the QEMU device
with and without fast windows and on `ntbd`.

## gridlane over NTB

[gridlane](https://github.com/oguzhankynk/gridlane)'s Gray-Scott demonstrator
runs across the two VMs. Its data plane between the worker applications
(halo exchange, snapshots, reductions) uses pushseg's `ntb` backend; the
control plane and the coordinator use TCP over `ntb_netdev` on a second NTB
link between the same VMs. `tests/t-gridlane.sh` runs it once with the data
plane on NTB and once with it on TCP, and the host checks both against the
Python reference:

```sh
LINKS=2 GRIDLANE=/path/to/gridlane PUSHSEG=/path/to/pushseg \
    scripts/run-test.sh tests/t-gridlane.sh
```

128 × 128 cells, 400 steps, 2 applications × 4 workers (6 simulation, 2
analysis), one laptop:

| Setup | Data plane on NTB (`ntb`) | Data plane on TCP (`ntb_netdev`) |
|---|---|---|
| QEMU device, fast windows | 83 ms (halo exchange 26 ms) | 1315 ms (1111 ms) |
| QEMU device, message path | 1115 ms (924 ms) | 11310 ms (10382 ms) |

Both columns use the same virtual NTB; the TCP column goes through
`ntb_transport` without DMA. Every run agrees with the reference.

## Related projects

| Project | What it is |
|---|---|
| [qemu-ntb](https://github.com/oguzhankynk/qemu-ntb) | The virtual PCIe NTB for QEMU these VMs use; runs the Linux NTB stack unmodified |
| [pushseg](https://github.com/oguzhankynk/pushseg) | Push-only data transfer between processes and machines; its `ntb` backend runs on `ntb_seg` |
| [gridlane](https://github.com/oguzhankynk/gridlane) | Layered data distribution for parallel programs; runs over NTB through pushseg |

## License

The kernel module and its header are GPL-2.0-only (the header with the
Linux syscall note); `segtool`, scripts and docs are MIT. See [LICENSING.md](https://github.com/oguzhankynk/ntb-lab/blob/main/LICENSING.md).
