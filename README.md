# qemu-ntb

**A virtual PCIe NTB (Non-Transparent Bridge) for QEMU.** Two VMs get what
two hosts get from an NTB adapter: memory windows into each other's RAM,
doorbells, scratchpads and a DMA engine. Up to eight VMs can share one NTB, like
the ports of an NTB switch. The Linux NTB stack runs on it
unmodified, so `ntb_transport`, `ntb_netdev`, `ntb_perf`, `ntb_msi` and the
kernel selftest work in VMs, without NTB hardware.

[![release](https://img.shields.io/github/v/release/oguzhankynk/qemu-ntb)](https://github.com/oguzhankynk/qemu-ntb/releases/latest)
[![build and test](https://github.com/oguzhankynk/qemu-ntb/actions/workflows/release.yml/badge.svg)](https://github.com/oguzhankynk/qemu-ntb/actions/workflows/release.yml)
[![docs](https://img.shields.io/badge/docs-oguzhankynk.github.io%2Fqemu--ntb-blue)](https://oguzhankynk.github.io/qemu-ntb/)
[![license](https://img.shields.io/badge/license-GPL--2.0%20%2F%20MIT-green)](LICENSING.md)

```sh
docker run --rm -it --device /dev/kvm ghcr.io/oguzhankynk/qemu-ntb
```

![Two VMs on one virtual NTB: VM a pings VM b, fetches a web page from it and sends 64 MiB with a matching checksum, all over ntb_netdev on the virtual NTB](docs/images/demo.svg)

That is the whole setup: two VMs open side by side, joined by the virtual
NTB, with an IP network over it (`ntb_transport` + `ntb_netdev`). Try
`ping 10.99.0.2` or `wget -qO- http://10.99.0.2/` in VM a; leave with
`poweroff -f` in both. Without `--device /dev/kvm` (macOS, Windows, a VM
without nested virtualization) the VMs run under emulation: slower, but
everything works.

## Why

NTB hardware is rare and hard to share. Without it you cannot run the Linux
NTB clients, test a driver, or try a transport between two hosts. With
qemu-ntb you can do all of that on a laptop, in CI, and with the kernel's
bug detectors switched on.

```mermaid
flowchart LR
    subgraph A["VM A"]
        direction TB
        a1["ntb_transport, ntb_netdev, ..."] --- a2["ntb_hw_qntb"] --- a3["qntb (PCI device)"]
    end
    subgraph B["VM B"]
        direction TB
        b1["ntb_transport, ntb_netdev, ..."] --- b2["ntb_hw_qntb"] --- b3["qntb (PCI device)"]
    end
    a3 <-->|UNIX socket| b3
```

The device is not tied to any real chip. It follows an open
[specification](docs/SPEC.md) that maps directly onto the Linux NTB API.

## What you can do with it

- Develop and test NTB drivers and clients without hardware.
- Run `ntb_netdev` and other NTB transports between two VMs, or between
  every two of several VMs (`scripts/run-mesh.sh`).
- Try the multi-port side of the Linux NTB API, with several peers behind one
  device.
- Test your own software on an NTB setup in CI: the prebuilt bundle needs
  no build, and the VMs run on GitHub's runners.
- Use the link from ordinary programs: [ntb-lab](https://github.com/oguzhankynk/ntb-lab)
  has a small kernel module for shared memory, doorbells and DMA from user
  space, and a step-by-step tutorial with two VMs.

## What works

| Linux client | Result |
|---|---|
| `ntb_tool` | all operations |
| `ntb_pingpong` | works |
| `ntb_transport` + `ntb_netdev` | ping and bulk transfers, with and without DMA |
| `ntb_perf` | CPU and DMA paths |
| `ntb_msi` | interrupts forwarded through a memory window |
| `tools/testing/selftests/ntb/ntb_test.sh` | passes |
| Three to eight VMs on one [fabric](docs/getting-started.md#a-fabric-of-vms) | `ntb_tool`, `ntb_pingpong` and `ntb_msi` work; `ntb_netdev` works between two ports only, and `ntb_perf` is not reliable on a fabric ([details](docs/testing.md#linux-clients-on-a-fabric)) |

With fast memory windows (`fast-mw=on`, the default of the scripts) the
peer's RAM is mapped behind the window, so CPU stores run at memory speed;
without them every access is a message:

| Measurement | Fast windows | Message path |
|---|---|---|
| CPU writes through a window | ~500 MB/s | ~0.2 MB/s |
| `ntb_perf`, DMA | 2000–2800 MB/s | ~400 MB/s |
| `ntb_netdev` without DMA | 12–16 MiB/s | 0.4 MiB/s |

Two VMs on one laptop with a debug kernel: orders of magnitude, not a
benchmark ([performance](docs/performance.md)).

## Status

| | |
|---|---|
| QEMU device (`qemu/hw/misc/qntb.c`) | Works; passes the full test suite. Not part of upstream QEMU. |
| vfio-user prototype (`ntbd/`) | Works with stock QEMU 11.1; no MSI forwarding. |
| Linux driver (`driver/`) | All required NTB ops, spads, doorbell vectors, a dmaengine provider. |
| Tests | 22 tests with the QEMU device (13 with `ntbd`), including the Linux selftest, fault injection and isolation checks; more for fabric mode ([list](docs/testing.md#tests)). |
| Fabric | One device per VM with up to seven peers: windows and message registers per peer (QEMU device only). |
| Meshes | `run-mesh.sh` starts 2 to 6 VMs with a link between every two (one NTB device per peer, as with an NTB switch); ntb-lab runs pushseg and gridlane on three. |
| Releases | Each release is built from source and tested between two VMs on GitHub Actions; the bundle and the image come from that build. |

Found along the way: two Linux `ntb_tool` bugs (fixes reviewed on the NTB
list), a QEMU vfio-user migration bug (fixed in QEMU master), and an
`ntb_transport` race where the link does not come up (RFC on the NTB list).
The device was also used to test a series of `ntb_transport` teardown fixes.
See [Upstream notes](docs/UPSTREAM-NOTES.md).

## Without Docker

In a checkout, without building anything (x86-64 Linux, glibc 2.35+, and
`libglib2.0-0 libpixman-1-0 libslirp0 tmux curl xz-utils`):

```sh
git clone https://github.com/oguzhankynk/qemu-ntb && cd qemu-ntb
scripts/get-prebuilt.sh                  # QEMU with qntb, guest kernel, driver
scripts/demo.sh                          # the two VMs above
NTB_IMPL=qemu scripts/run-pair.sh tests/p2-basic.sh   # a test between them
```

The bundle also has a kit to build kernel modules for the guest kernel, so
[ntb-lab](https://github.com/oguzhankynk/ntb-lab) works with it as is.

## Building from source

```sh
scripts/fetch-sources.sh                 # QEMU 11.1.3 and Linux 7.3.6, checksums pinned
scripts/build-qemu.sh                    # QEMU with the qntb device
scripts/build-kernel.sh                  # the guest kernel
make -C driver && scripts/mkinitramfs.sh # driver and initramfs
NTB_IMPL=qemu scripts/run-all.sh         # all tests
```

Details, and the `ntbd` prototype: [getting started](docs/getting-started.md).

The device on its own, in any two VMs:

```sh
qemu-system-x86_64 ... -device qntb,socket=/tmp/ntb.sock,server=on   # VM A
qemu-system-x86_64 ... -device qntb,socket=/tmp/ntb.sock             # VM B
```

or in three (`/tmp/ntb` is a directory):

```sh
qemu-system-x86_64 ... -device qntb,fabric=/tmp/ntb,port=0,ports=3   # port=1 and 2 for the others
```

## Documentation

- [Getting started](docs/getting-started.md): build, first link
- [The QEMU device](docs/qemu-device.md): properties, behaviour, limits
- [Specification](docs/SPEC.md): what the guest sees (registers, interrupts, DMA)
- [Link protocol](docs/protocol.md): for other implementations of an end
- [Testing](docs/testing.md): the test suite
- [Performance](docs/performance.md): what each path delivers
- [Plan](docs/PLAN.md) and [literature survey](docs/LITERATURE.md)

## Layout

| Path | Contents |
|---|---|
| `qemu/` | The QEMU device and its build patch |
| `ntbd/` | The vfio-user prototype |
| `driver/` | Linux `ntb_hw_qntb` |
| `include/qntb_hw.h` | Register definitions shared by all of them |
| `tests/`, `scripts/` | Guest tests, test modules, runners |
| `upstream/` | Fixes for upstream Linux, with their tests |

## Related projects

| Project | What it is |
|---|---|
| [ntb-lab](https://github.com/oguzhankynk/ntb-lab) | `ntb_seg`: shared memory, doorbells and DMA over NTB from user space; tutorial and tests with two VMs |
| [pushseg](https://github.com/oguzhankynk/pushseg) | Push-only data transfer between processes and machines (TCP, shared memory, PCIe NTB) |
| [gridlane](https://github.com/oguzhankynk/gridlane) | Layered data distribution for parallel programs; its demonstrator runs over NTB between two qemu-ntb VMs |

## License

Each part carries its own license in its SPDX headers: the QEMU device is
GPL-2.0-or-later, the Linux driver and test modules GPL-2.0-only, `ntbd`
and the tools MIT. See [LICENSING.md](LICENSING.md).
