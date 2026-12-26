---
title: "qntb: a PCIe NTB device for QEMU"
description: "How to connect two to eight VMs with the qntb PCI device: command-line options, fast memory windows, link lifetime, migration and limitations."
---

# The QEMU device

`qntb` is a PCI device built into QEMU. Each VM gets one function. Two
functions connect over a UNIX socket and form one NTB link, or two to eight
form a [fabric](#connecting-a-fabric-of-vms). The guest sees
the device described in the [specification](SPEC.md), so the same Linux
driver works with it and, for two VMs, with `ntbd`.

The device is not part of upstream QEMU. This repository ships the source
(`qemu/hw/misc/qntb.c`) and a small build patch; `scripts/build-qemu.sh`
builds a QEMU with it (see [Getting started](getting-started.md)).

## Connecting two VMs

One end listens, the other connects. The listening end is end A
(`LINK_STATUS.SIDE = 0`).

```sh
# VM A
qemu-system-x86_64 ... -device qntb,socket=/tmp/ntb.sock,server=on
# VM B
qemu-system-x86_64 ... -device qntb,socket=/tmp/ntb.sock
```

The order does not matter: the connecting end retries until the listening
end is up. Both ends can also live in one VM (loopback, used by the Linux
selftest):

```sh
qemu-system-x86_64 ... \
    -device qntb,socket=/tmp/ntb.sock,server=on \
    -device qntb,socket=/tmp/ntb.sock
```

## Connecting a fabric of VMs

In fabric mode every VM has one port, and every port reaches every other one.
Create a directory, and give each VM the same `fabric` and `ports` and its own
`port`:

```sh
mkdir -m 700 /tmp/ntb-fabric
# VM 0
qemu-system-x86_64 ... -device qntb,fabric=/tmp/ntb-fabric,port=0,ports=3
# VM 1
qemu-system-x86_64 ... -device qntb,fabric=/tmp/ntb-fabric,port=1,ports=3
# VM 2
qemu-system-x86_64 ... -device qntb,fabric=/tmp/ntb-fabric,port=2,ports=3
```

The VMs can be started in any order, and each can be stopped and started again
while the others run. The device makes `port<p>.sock` and `port<p>.lock` in the
directory; a second VM with the same port refuses to start. Each fabric needs a
directory of its own. If fabrics have different `fabric-id`s, ports that meet by
mistake refuse each other.

The guest sees a different PCI device (`1af4:10f1` instead of `1af4:10f0`) with
registers for several peers ([SPEC §14](SPEC.md#14-fabric-mode-version-04)).
`ntb_hw_qntb` drives both. Linux finds the ports through the multi-port calls of
the NTB API (`ntb_peer_port_count()` and so on). For N ports the device has
2 (N − 1) memory windows, two for each peer.

`scripts/run-fabric.sh` starts such VMs for the tests; see
[Getting started](getting-started.md#a-fabric-of-vms) for an example by hand.

## Fast memory windows

By default every access through a memory window is a message, which is
slow. For speed, turn on `fast-mw` on both ends (in a fabric, on all ports),
give each VM shared RAM and run with KVM:

```sh
qemu-system-x86_64 -accel kvm ... \
    -object memory-backend-memfd,id=ram0,size=1G,share=on \
    -machine memory-backend=ram0 -m 1G \
    -device qntb,socket=/run/ntb/link.sock,server=on,fast-mw=on
```

Each QEMU then receives a file descriptor for the guest RAM of every peer, so
only use it between QEMUs that trust each other, and keep the socket in a
directory only they can reach. Without shared RAM (or with TCG) the device
falls back to messages. See [How it works](#how-it-works).

## Properties

| Property | Default | Meaning |
|---|---|---|
| `socket` | (none) | Two-node mode, required there: path of the UNIX socket |
| `server` | `off` | Two-node mode. `on`: listen on `socket` (end A); `off`: connect to it (end B) |
| `fabric` | (none) | Selects fabric mode: directory of the port sockets. Not together with `socket` or `server` |
| `port` | (none) | Fabric mode, required there: this device's port, 0 to `ports` − 1 |
| `ports` | (none) | Fabric mode, required there: number of ports, 2–8 |
| `fabric-id` | 0 | Fabric mode: a 64-bit number that must be equal at all ports |
| `mw-count` | 2 | Memory windows, 1 or 2. Ignored in fabric mode, which has 2 per peer |
| `mw0-size`, `mw1-size` | 4M, 1M | Window sizes, powers of two up to 1G. In fabric mode the size of each low and each high window (SPEC §14.4), at least 4K and 1M |
| `spads` | two-node 16, fabric 64 | Scratchpads, 9–128 |
| `doorbells` | two-node 32, fabric 64 | Doorbell bits, 4–64, in fabric mode at least `ports` |
| `db-vectors` | 4 | MSI-X vectors for doorbells, 1–32, at most `doorbells` |
| `msix-spare` | 4 | Extra MSI-X vectors for `ntb_msi`, 0–32 (used when `msi-fwd=on`) |
| `dma-channels` | 4 | DMA channels, 0–8 |
| `msi-fwd` | `on` | Inbound MSI forwarding (SPEC §7.3), needed by Linux `ntb_msi` |
| `fast-mw` | `off` | Map the peer's RAM behind the memory windows (needs KVM and shared RAM) |
| `msg` | `on` | Fabric mode: 4 message registers (`FEATURES.MSG`, Linux `msg_*` ops); `off` hides them (`MSG_COUNT` reads 0), so `ntb_perf` uses its scratchpad mode. All ports of a fabric must agree. Two-node mode has none |
| `link-dwell-ms` | 100 | After a link drop the link stays down at least this long (SPEC §6.1); 0 turns it off. The hold-off belongs to the link: an end comes up only after both ends are past theirs |
| `event-lag-ms` | 0 | Test: raise link events this much later; `LINK_STATUS` changes at once (interrupt latency) |
| `state-lag-ms` | 0 | Test: apply the peer's enable state this much later, so the two ends disagree on the link for that long |
| `drop-link-down` | `off` | Test: never raise the `LINK_DOWN` event (a driver that misses a link-down); `LINK_STATUS` and `LINK_GEN` still change |
| `call-timeout-ms` | fabric 2500, two-node 0 | Deadline of every call to the peer (barrier SYNC, peer spad read, message-path window read, a DMA chunk's MW_RD or MW_WR), from its start, whatever the peer's keepalives say; past it the access completes (a read returns all ones), the link to that peer goes down and is dropped, and that peer is taken back only after a damping wait (1 s, doubled for every further connection that misses a deadline, up to 30 s; reset once it answers a call in time, and, in fabric mode, ended at once when the peer's device was restarted). BME = 0 and a reset wait for the DMA chunks in flight, one per channel, at most this long in total. 0: no deadline, a call ends only after 2 s without any message from the peer (the two-node behavior so far), and the wait for a DMA chunk has no bound. 100..60000; -1 is the default. See Limitations |
| `x-mute-calls` | (none) | Test only: while a file exists at this path, the device leaves SYNC, SPAD_RD, MW_RD, acked MW_WR and MSG_WR requests unanswered (the MW and MSG ones unapplied) and goes on with everything else, keepalives included (a peer that is alive but never answers; `tests/f8-deadline.sh`, `tests/f8-damping.sh`) |
| `x-dma-no-deadline` | `off` | Test only: the MW_WR call of a DMA chunk has no deadline, so that only the bound on the wait for DMA chunks (BME = 0, a reset) ends it (`tests/f9-dmanet.sh`) |
| `x-dma-chunk-delay-ms` | 0 | Test only: every DMA chunk rests this long, in flight, before it writes its data (0..1000), so that a stop, reset or unplug that does not wait for the chunk shows as a late write (`tests/f9-dmaunplug.sh`, `tests/f9-dmafnreset.sh`, `tests/f9-dmasysreset.sh`). Keep it well below `call-timeout-ms` |

`mw-count`, the window sizes, `spads`, `doorbells` and, in fabric mode, `msg`
must be equal on both ends. If they differ, `LINK_STATUS.CFG_MISMATCH` is set
and the link stays down; in a fabric only the links to the port that differs.
`ports` and `fabric-id` must be equal too: a port refuses a connection from one
that differs, and logs it. The other properties may differ.

## Link lifetime

- If the peer QEMU exits or is killed, the link goes down at once. When a
  new peer connects, it comes up again once both drivers enable it.
- If the peer stops answering (stopped with `SIGSTOP`, hung, or stuck in a
  debugger), the link goes down after 2 seconds without any message from it.
  An end that has nothing else to send sends a keepalive every 500 ms.
- In a fabric this holds for every pair of ports on its own: a port that goes
  away does not touch the links between the others.
- A VM reset or the `RESET` register resets that end only; the peer sees the
  link go down.

## Migration

Live migration is blocked: `migrate` fails with
`qntb: migration of an NTB link is not supported`, and QEMU refuses to start
with `-only-migratable`.

## How it works

The device talks to its peer with small messages (the
[link protocol](protocol.md)). Writes to the peer (spads, doorbells, memory
window writes) are posted: they are queued and the vCPU continues. Reads
from the peer wait for an answer. Every read of the control BAR first
exchanges a SYNC message with the peer; this gives the barrier the
specification relies on (SPEC §4): after a BAR0 read returns, everything
this end sent before has reached the peer. In a fabric the read does so only
with the peers that may not have handled everything yet (see
[Barrier](protocol.md#barrier)).

These threads of the device do the work outside the vCPUs. In a fabric there
is one rx and one tx thread per peer:

| Thread | Job |
|---|---|
| rx | Owns the connection, reads messages, answers SYNC and keepalives |
| apply | Applies the peer's operations to this VM (memory, spads, doorbells) |
| tx | Writes queued messages to the socket |
| dma, one per channel | Runs the channel: a channel that waits for a stalled peer does not hold up the others |

None of them needs the QEMU big lock, so two QEMUs that wait for each other
cannot deadlock. Guest memory is accessed directly; interrupts are raised
from the main loop.

### The fast memory window path

On the message path every store into a memory window is a VM exit and a
message. With `fast-mw=on` the device instead maps the peer's memory behind
the window:

1. When the target opens a window (`XLAT_CTRL.ENABLE = 1`) onto shared
   guest RAM, it sends the other end a `GRANT` with the RAM's file
   descriptor and the offset of the window in it.
2. The other end maps that part of the file over its memory window BAR.
   From then on, guest stores and the DMA engine write straight into the
   peer's RAM.
3. When the target closes the window, disables its link, resets, or turns
   off bus mastering, it sends `REVOKE`. The other end replaces the mapping
   at once, without waiting for the main loop. The target's next BAR0 read
   returns only after that, so a close takes effect exactly as SPEC §7.2
   requires.

An end also drops its mappings at once when it gives up on the connection,
and while it is too busy to read new messages (it could miss a `REVOKE`).
Writes to spads and doorbells wait for the peer while a window is mapped,
so that they stay in order with direct stores that follow them.

Windows that do not point at shared RAM (MMIO, the MSI address used by
`ntb_msi`, ROM) stay on the message path. The test suite covers both paths
(`FAST_MW=off` for the message path).

## Performance

Measured with the test suite on a laptop (KVM, debug guest kernel); see
[Performance](performance.md) for the numbers and how they were taken.

## Limitations

- x86-64 hosts only (the protocol uses host byte order).
- At most 8 ports in a fabric, all on one host. No multicast windows, and no
  fabric with `ntbd`.
- All VMs of a fabric trust each other as two linked VMs do: every port can
  write every other port's scratchpads and ring its doorbells.
- A peer doorbell rings every port that is up, as the Linux call
  `ntb_peer_db_set()` names no peer (SPEC §14.5). The next register read
  therefore waits for all of them, a stalled one included.
- Linux clients in a fabric: see
  [what they can do there](testing.md#linux-clients-on-a-fabric).
- With `fast-mw=on`, the two QEMU processes must trust each other: each one
  receives a file descriptor for the other's guest RAM. Guests cannot use
  this; they only reach the windows the peer opened.
- With `fast-mw=on`, do not give the sending VM a VFIO device: VFIO maps
  the window into the IOMMU, and a passed-through device could keep
  writing there after a close.
- With `fast-mw=on`, if the peer QEMU process is frozen (`SIGSTOP`, a
  debugger), a close cannot be confirmed. The target gives up after 2
  seconds and drops the link; the frozen process could still store into the
  old window for a moment after it resumes, until it notices the
  connection is gone.
- A window is resolved when it opens. If the target's RAM layout changes
  later (memory hot-unplug), the old mapping stays until the window closes.
- No guest IOMMU: DMA and window accesses go to guest physical addresses.
- A BAR0 read is a barrier (SPEC §4): it waits, holding the BQL, until the
  peer has applied what this end sent before and the chunks in flight of
  stopped DMA channels are over, and a peer spad read then waits for the
  peer's answer. A peer that is stopped or overloaded holds the read
  until the peer has been silent for 2 seconds or, if it still sends
  keepalives, until `call-timeout-ms`. In two-node mode that is 0 by
  default: a peer that sends keepalives but never answers holds the read
  without bound. With a deadline, one read can take up to (stalled peers
  + 1) times it (a peer that is back may be stalled again by the time the
  read reaches it), and the damping wait after a missed deadline bounds
  how often one such peer costs it again. A read that gives up on a peer
  already shows its link down and the messages it did not acknowledge as
  not delivered (`MSG_STS`). The guest CPU often waits with
  interrupts off (interrupt handlers, `ntb_pingpong`, the driver's
  `PEER_SEL` lock) and the whole QEMU main loop waits with it. Default guest
  watchdogs (hard lockup 10 s, soft lockup 20 s, RCU stall 21 s) allow this;
  for guests with a `watchdog_thresh` of 1-2 s or short expedited RCU stall
  timeouts, lower `call-timeout-ms` (SPEC Annex A gives the worst case).
- Two-node mode has two ends per link; use a fabric for more.
