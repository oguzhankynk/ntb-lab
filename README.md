# ntb-lab

Two Linux VMs connected by a virtual NTB, and a small kernel module that
lets ordinary programs use the link: shared memory both ways, doorbells and
DMA, from user space.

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
`ntb_seg` uses only the Linux NTB API, so the same module and programs work
on real NTB hardware.

## What is here

| Path | Contents |
|---|---|
| `kmod/ntb_seg.c` | The kernel module: `/dev/ntb_segN` per NTB device |
| `include/uapi/linux/ntb_seg.h` | Its user-space interface (ioctls, mmap offsets, events) |
| `tools/segtool.c` | A command-line tool on top of it, also used by the tests |
| `tests/` | Tests that run in both VMs at once |
| `docs/` | [Tutorial](docs/tutorial.md) and [API reference](docs/api.md) |

## Quick start

You need a built qemu-ntb checkout next to this one (its
[getting started](https://github.com/oguzhankynk/qemu-ntb/blob/main/docs/getting-started.md)
page: QEMU with the device, the guest kernel and `ntb_hw_qntb`).

```sh
git clone https://github.com/oguzhankynk/qemu-ntb ../qemu-ntb   # and build it
scripts/run-test.sh tests/t-seg.sh                              # both VMs, all checks
```

`run-test.sh` builds the module and `segtool`, starts two VMs through the
qemu-ntb harness and runs the test in both. `FAST_MW=off` uses the slower
message path of the device, `NTB_IMPL=ntbd` the vfio-user prototype.

## Status

`tests/t-seg.sh` passes on all three: the QEMU device with fast windows,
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

## License

The kernel module and its header are GPL-2.0-only (the header with the
Linux syscall note); `segtool`, scripts and docs are MIT. See `LICENSE`.
