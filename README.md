# ntb-lab

Two Linux VMs connected by a virtual NTB, and a small kernel module that
lets ordinary programs use the link: shared memory both ways, doorbells and
DMA, from user space.

```
   VM a                                         VM b
 ┌───────────────────────┐                ┌───────────────────────┐
 │ your program          │                │ your program          │
 │   mmap /dev/ntb_seg0  │                │   mmap /dev/ntb_seg0  │
 │ ntb_seg               │                │ ntb_seg               │
 │ ntb_hw_qntb           │                │ ntb_hw_qntb           │
 └──────────┬────────────┘                └────────────┬──────────┘
            └──────── qntb device (QEMU) ──────────────┘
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

## License

The kernel module and its header are GPL-2.0-only (the header with the
Linux syscall note); `segtool`, scripts and docs are MIT. See `LICENSE`.
