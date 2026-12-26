---
title: "Testing NTB in QEMU: ntb_test, ntb_perf, ntb_netdev"
description: "Run the qemu-ntb test suite in fresh VMs: the Linux ntb_test.sh selftest, ntb_perf, ntb_pingpong, ntb_netdev and fault-injection tests, no hardware needed."
---

# Testing

```sh
scripts/run-all.sh                    # with ntbd
NTB_IMPL=qemu scripts/run-all.sh      # with the QEMU device
NTB_IMPL=qemu scripts/run-all.sh netdev   # only tests whose name contains "netdev"
```

`run-all.sh` builds what it needs, runs every test in fresh VMs and prints a
summary: 22 cases with the QEMU device, 13 with `ntbd`, which has no fabric
mode. It takes several minutes. Logs of each test are kept in
`out/run-all/<test>/`.

The QEMU device has two memory window paths. The default run uses the fast
one (`scripts/run-vm.sh` sets `fast-mw=on`); run the suite once more with
`FAST_MW=off` to cover the message path.

The pinned versions are QEMU 11.1.3 and Linux 7.3.6. The same sources also build
with QEMU 11.2.0 and Linux 7.4, where the suite passes in both modes.

## Tests

| Test | What it checks |
|---|---|
| `p2-basic` | `ntb_tool`: link, spads, doorbells, both windows in both directions, a closed window reads as all ones |
| `p2-pingpong` | kernel `ntb_pingpong` |
| `p2-adversarial` | a window opened onto read-only ROM: the write is dropped and the device survives |
| `p3-netdev` | `ntb_transport` + `ntb_netdev`: ping and a 4 MiB integrity check with `tcpblast` |
| `p3-netdev-dma` | the same with `use_dma=1` and 64 MiB |
| `p4-perf` | `ntb_perf`, CPU and DMA paths; a slow DMA path counts as a failure |
| `p5-selftest` | Linux's own `ntb_test.sh` in a one-VM loopback, plus a count of delivered `ntb_msi` interrupts |
| `p5-dma-adversarial` | `tests/kmod/qntb_dmatest.ko`: DMA error codes 1–8, HEAD rewind, closing a window during a copy, BAR0 access rules, translation checks, register latency during DMA; CPU writes through a window (rate and data), and four ways of closing the path while another CPU keeps writing (XLAT off, sender link down, target BME off, target reset): after the barrier read the target's memory must not change |
| `p5-db64` | the same module with 64 doorbells: an 8-byte doorbell write raises one interrupt, two separate 32-bit writes raise two |
| `p5-selftest-fix` | the unmodified selftest fails with the kernel's `ntb_tool` and passes with the fixed one (an upstream regression) |
| `p5-ntb_tool-uaf` | the fix for an upstream `ntb_tool` crash on removal |
| `p5-dmaengine-client` | `tests/kmod/qntb_dmaclient.ko`: the driver's dmaengine error paths |
| `p5-reconnect` | B's QEMU is killed and started again: the link goes down and up, spads work |
| `p7-peer-stall` | B's QEMU is stopped with `SIGSTOP`: A notices within seconds, and the link returns after `SIGCONT` (QEMU device only) |
| `f9-dmareset` | three fabric VMs: DMA channels stopped and reset under load, after any BAR0 read nothing is written any more (see [below](#a-fabric-of-vms)); `f8` and `f9` cases run with `NTB_IMPL=qemu` only |
| `f9-unplug-bar0`, `f9-unplug-mw` | `device_del` while the channels copy and the other vCPUs write BAR0 (fabric) or a memory window (two-node, always with `fast-mw=off`, as mapped stores never reach the device): QEMU must live on |
| `f9-unplug-slow`, `f9-fnreset-slow`, `f9-sysreset-slow` | removal, function reset and VM reset with chunks that rest in flight (`x-dma-chunk-delay-ms`), so that each must visibly wait for them |
| `f8-twostall-spad` | a `PEER_SPAD` read with two stopped peers stays within (2 + 1) deadlines |
| `p7-link-holdoff` | `p5-selftest` with the second end's `link-dwell-ms` at 110 (QEMU device only). The hold-off is shared: one end comes up first, the other when it applies that end's `STATE`, so neither loses an `ntb_perf` or `ntb_msi_test` command sent right after link-up. The case fails unless the VM log shows the option on the device |

The `f` tests are for fabric mode. `run-all.sh` runs only the `f8` and `f9`
cases in the table above; run the others, and the other modes of these, one by
one with `run-fabric.sh <n>`. Use n = 3 and 4; `f1` to `f3` have also run with 8 VMs. `f6`
and `f8` need at least three, `f8-twostall` four:

| Test | What it checks |
|---|---|
| `f1-ports` | port numbers, and each peer's link on its own while a VM is killed, restarted or replaced |
| `f2-tool`, `f2-windows`, `f2-msg` | `ntb_tool`: scratchpads and doorbells, memory windows, message registers, for every ordered pair of ports |
| `f2-msgorder` | a message does not overtake the window writes before it |
| `f3-pingpong`, `f4-msi`, `f5-perf`, `f7-transport` | the Linux clients, see [below](#linux-clients-on-a-fabric) |
| `f6-stall`, `f6-dma` | a stopped, killed or mute VM does not hold up the others |
| `f8-deadline`, `f8-damping`, `f8-twostall` | `call-timeout-ms` and what follows a missed deadline |
| `f9-dmareset`, `f9-dmanet`, `f9-dmaunplug`, `f9-dmafnreset`, `f9-dmasysreset` | stop, reset and removal of the device while DMA runs |

`scripts/run-migration.sh` checks that live migration is refused. It passes
with the QEMU device. With `ntbd` it fails by design: QEMU 11.1.3 does not
block migration for vfio-user devices (reported upstream, see
[Upstream notes](UPSTREAM-NOTES.md)).

## When a test fails

A test fails when:

- the guest test reports a failure or writes no result (a guest passes only
  if its result file ends with `RESULT: 0 failures`);
- a VM times out;
- `ntbd` dies or exits with an error;
- the guest kernel log shows a bug detector: lockdep, sleeping in atomic
  context, oops, panic, hung task, soft or hard lockup, RCU stall, UBSAN,
  KFENCE, KASAN, list corruption.

The guest kernel is built with lockdep, `DEBUG_ATOMIC_SLEEP`, the hung task
and lockup detectors, `DMA_API_DEBUG`, KFENCE and UBSAN. A separate KASAN
build (`third_party/build/linux-kasan`) is used for upstream bug reports.

## Runners

| Script | Setup |
|---|---|
| `run-pair.sh` | two VMs, one end each |
| `run-single.sh` | one VM with both ends (loopback) |
| `run-reconnect.sh` | two VMs; B is killed and restarted |
| `run-stall.sh` | two VMs; B is stopped and continued |
| `run-mesh.sh <n>` | n VMs (2 to 6), an NTB link between every two |
| `run-fabric.sh <n>` | n VMs (2 to 8), one fabric-mode device each, all on one fabric (QEMU device only) |

Shared logic is in `scripts/lib-harness.sh`. A single test:
`NTB_IMPL=qemu scripts/run-pair.sh tests/p2-basic.sh`. The guests run the
test through `qntb.autorun` and synchronise through files in
`out/share/sync`. Logs go to `out/logs/`, results to
`out/share/result-{a,b}.txt`. `P3_MIB` and `TRANSPORT_PARAMS` are passed to
the p3 test. `QNTB_OPTS` (QEMU device) and `NTBD_OPTS` (`ntbd`) pass extra
device options, e.g. `QNTB_OPTS=doorbells=64 NTBD_OPTS=--doorbells=64`.
`QEMU_BIN` runs another QEMU binary, such as a build with sanitizers.

### A mesh of VMs

`scripts/run-mesh.sh 3 tests/m1-mesh.sh` starts VMs a, b and c with a link
between every two: each VM gets one NTB device per peer, at consecutive PCI
slots in peer order, and `out/share/mesh.txt` lists every VM's peers in that
order. With the QEMU device the links are direct; with `ntbd` there is one
`ntbd` per link. `MESH_NET=1` also joins the VMs on a virtio-net network
(UDP multicast on the host's loopback) for traffic that should not use the
links, such as a control plane. `tests/m1-mesh.sh` checks every link, the
scratchpads of every peer on the right device and that network. It passes
with both implementations, and with four VMs.

This is how an NTB switch with one device per peer, or a set of two-port
NTB cards, looks to a node. [ntb-lab](https://github.com/oguzhankynk/ntb-lab)
runs its mesh tests (shared memory, pushseg, gridlane) on it.

### A fabric of VMs

`scripts/run-fabric.sh 3 tests/f1-ports.sh` starts VMs a, b and c, each with
one QEMU device in fabric mode: one port of a three-port fabric (a is port
0, b port 1, c port 2), with the peers seen through the Linux multi-port NTB
API (`pidx` 0 and 1). `out/share/fabric.txt` lists the VMs in port order and
`TEST_ARGS` is passed to the test in `out/share/test-args`. The VMs also
share a virtio-net network as in the mesh (`CTRL_NET=0` leaves it out).
A guest can have another VM restarted: it creates `sync/<vm>.kill`, the
harness kills that QEMU and creates `sync/<vm>.killed`, and starts it again
once `sync/<vm>.restart` exists; `sync/<vm>.boot` holds the boot number.
Earlier boots log to `out/logs/vm-<vm>-boot<n>.log`.
`sync/<vm>.cycle` works as `.kill`, but the harness first starts the VM
and kills it again once for every delay in `KILL_DELAYS` (seconds after
its device listens on the fabric), so it dies while it connects.
`sync/<vm>.replace` starts the VM again while its old QEMU still runs, at
first behind a symlink to an empty fabric directory, so the new device can
start as slowly as it needs. Then the harness stops the old QEMU (SIGSTOP,
its sockets stay open), moves the new device's socket into the fabric
directory and points the symlink there, so a lower port replaces a
connection that is still live. The old lock file is removed, which
defeats the duplicate-port check on purpose. The VM must not be port 0;
the stopped QEMU is killed `REPLACE_KILL_S` seconds later.
`sync/<vm>.stop` stops the QEMU (SIGSTOP; `sync/<vm>.paused` follows; a
number in the file delays the SIGSTOP by that many ms) and
`sync/<vm>.cont` lets it run again (`sync/<vm>.resumed`).
With `QMP=1` every QEMU gets two QMP sockets, and `sync/<vm>.unplug` or
`sync/<vm>.sysreset` makes `scripts/qmp-request.py` remove that VM's device
(`device_del`) or reset the VM; it times that and writes the result to
`sync/<vm>.unplugged` or `sync/<vm>.sysreset-done`. `ROOT_PORT=1` puts the
device behind a PCIe root port, so it can be unplugged and the guest can
reset the bus. The guest kernel has no hotplug driver: the test powers the
slot off itself. `TWO_NODE=1` (N = 2) links the two devices in two-node mode
instead of a fabric. A test may name known guest bugs in
`out/share/known-bugs.txt` (`<regex><tab><not-regex><tab><text>`). The harness
takes each kernel report in a VM log apart (header, workqueue, stack of the
fault, stack that freed the memory); a report that matches the first pattern and
not the second is named in an extra failure line. The run fails all the same.
`sync/<vm>.count` holds an extended regex; the harness answers with the number
of matching lines in that VM's log in `sync/<vm>.counted`.
The run fails if a QEMU log shows an assertion failure or a sanitizer
error.

`tests/f1-ports.sh` checks that every peer link comes up, and that when one
VM (`TEST_ARGS`, default b) is killed and started again, the other VMs see
only that peer's link go down and come back. What a client sees is taken
from `tests/kmod/ntb_linkrec`, an NTB client that records the link mask
`ntb_link_is_up()` gives inside every link event callback (in
`/sys/kernel/debug/ntb_linkrec/<device>/record`), so even a down that a
client sees only for one callback counts. Then `ntb_tool` checks the port
numbers. Build `tests/kmod` first (`make -C tests/kmod`). Run it with three
and four VMs, and with `FAST_MW=off`.
`TEST_ARGS="<vm> flap"` with `QNTB_OPTS=drop-link-down=on` covers a down the
device never reports: no event comes for it, so the driver has to report
it to its clients when the up event comes (the record must still show the
victim's bit down and up, and dmesg "link down and up").
`TEST_ARGS="<vm> replace"` restarts the VM through `.replace`, and
`TEST_ARGS="<vm> cycle"` through `.cycle`; the other VMs check the same.
At the end every VM writes and reads back a slot in each peer's
scratchpads and rings a peer doorbell that must reach all peers.

`tests/f2-tool.sh` checks scratchpads and doorbells with `ntb_tool` for every
ordered pair of ports: a VM writes each peer's scratchpads through
`peer<pidx>/spad`, reads them back from that peer, and the peer finds them
in its own; a peer doorbell reaches every peer whose link is up, never the
sender. A peer whose link is down reads all ones at once and gets neither
scratchpad writes nor doorbells, not even after it comes back. Doorbell
bits pending when the driver is removed are gone after it is loaded again.
The peer scratchpad ops return all ones or -EINVAL for a bad index
(`ntb_linkrec`'s `badidx` file). A doorbell rung while the sender's own link
is disabled reaches nobody and sets `PEER_DROP` and every peer's bit in
`PEER_DROP_MASK` (read with `devmem`); one that reaches at least one peer
sets nothing, and with two ports one rung while the only peer is down sets
`PEER_DROP` too. Only the sender side of a down link
is tested: a write still in flight when the target disables cannot be
timed from a shell.

`tests/f2-windows.sh` checks the memory windows. A fabric device has
K = 2 (N - 1) outbound windows: low window o (o < N - 1) reaches pidx o,
high window o reaches pidx K - 1 - o, and window o lands at the target in
the slot `(sender's pidx there, o)`. For every ordered pair of ports, the
receiver opens its slot for the sender (`peer<pidx>/mw_trans<o>`), the
sender writes through `peer<pidx>/peer_mw<o>` and reads it back, and the
receiver finds the data in the slot; a write to a slot that is not open is
dropped, and the receiver's `PEER_DROP_MASK` names every sender. Then
`qntb_dmaclient` copies 4 KiB through every window and back. A 256 KiB
write through each high window is timed: with fast-mw (the harness writes
`FAST_MW` to `out/share/fast-mw`) it must take under 250 ms, which only
direct stores do; without, it is logged (seconds). When N - 1 is not a
power of two (N = 4, 8, ...), the padding at the end of BAR2 and BAR4 reads
all ones and sets `BAD_ACCESS` once the windows are closed. The register
checks need `devmem` in the guest. `TEST_ARGS="<vm> replace"` then
replaces that VM while the others keep their windows to it mapped; its new
boot opens its slots again, data must flow both ways through the new
session, and with fast-mw a 64 KiB write to it must take under 100 ms.

`tests/f2-msg.sh` checks the message registers with `ntb_tool`: the msg
ops and their answers to bad indexes (`ntb_linkrec`'s `badmsg` file), the
reset state (`MSG_MASK` 0x000F000F, no source yet), that a message to a
peer whose link is down or to a `DST` that names no peer fails at once,
then every ordered pair (each port in turn sends all 4 registers to every
peer: delivered, and the receiver finds the data and the sender's pidx),
a full register (a second message fails, from the same or another sender,
and the first one stays until the receiver clears it), the message event
(unmasked raises it, masked does not, unmasking a pending bit does), and
that a peer's messages lose their status bit when its link goes down while
data and source stay. With `QNTB_OPTS=msg=off` it checks that the device
and the driver offer no message registers. The register checks need
`devmem`.

`tests/f4-msi.sh` runs `ntb_msi` with `ntb_msi_test`. With
`TEST_ARGS=stock` the kernel's module is used. It rings `BIT(own port)`
but reads bit b as pidx b, so at port P the peer with pidx P never becomes
ready; the test checks exactly that. `TEST_ARGS=fix` loads a module given
with `EXTRA_SHARE` (named `ntb_msi_test-fix*.ko`) that maps the bit
through `ntb_peer_port_idx()`, and every peer must become ready. Every VM
then triggers every interrupt of each peer it found ready, and each
interrupt must fire once per such sender.

`tests/f3-pingpong.sh` runs the stock `ntb_pingpong` on every port: each port
pings the next higher port (the highest the lowest) through peer
scratchpad 0, message register 0 and doorbell `BIT(port)`. Every port's
count must advance, every port must ping only its next port, every pong
must find the count in message register 0 too, from the port before it,
and when the last port leaves, the ring closes over the others. With
`QNTB_OPTS=msg=off` `ntb_pingpong` must use the scratchpad only.
`ntb_pingpong` error lines fail the test, from the probe on. `TEST_ARGS`
sets the run time in seconds (default 10).

`tests/f5-perf.sh` records what the stock `ntb_perf` does on a fabric
(message mode, or scratchpad mode with `QNTB_OPTS=msg=off`): every port
loads it, saves its info file, and runs a test to every peer in turn; the
results go to `out/share/perf-<vm>.txt`. It fails only if a module does
not load or unload, or on a kernel BUG, Oops, KASAN report or WARNING. A
module given with `EXTRA_SHARE` as `ntb_perf-fix.ko` replaces the stock
one.

`tests/f6-stall.sh` (four VMs, at least three) stops the last VM with
`.stop` while the others run `ntb_tool` traffic among themselves. Peer
doorbells go to every peer whose link is up, so a register read after one
waits for the stopped peer too, until its connection times out (about
2 s). The test logs every operation slower than 50 ms and checks that the
worst one stays near that bound, that the stopped peer's link goes down,
that no operation begun after that takes over 200 ms (one still running
counts), that the traffic gets back to at least 70 % of its earlier rate,
and that the VM comes back after `.cont`.

`tests/f6-dma.sh` (three or four VMs) is the same with DMA. The VMs that keep
running copy patterns to each other and to the last one, on separate channels
(`tests/kmod/qntb_dmaload`). When that one is stopped, the channels that copy
to it must end with the peer error within the call deadline, and no other
channel may stand still for half a second; after `.cont`, copies to it work
again. In a second round the guest reads BAR0 meanwhile: no read may take
more than 3 s (the stopped peer is given up after 2 s of silence, before its
deadline). With `TEST_ARGS=kill` the VM is killed while three
channels copy to it: each must end within a second, and copies work after it
has started again. With `TEST_ARGS=mute` the last VM runs with
`x-mute-calls` instead: alive, but it answers no call. Three channels start
a copy to it in the same moment; each must end with the peer error at the
deadline. In every round at least one call must miss its own deadline (the
first drop may end the others), and the peer must be taken back after 1 s: two
late calls on one connection count as one miss. The rounds go on, 3 to 10 of
them, until each VM has had one with two late calls; if one never has, the run
fails as not exercised. Run all three with `FAST_MW=off` too:

```sh
QNTB_OPTS_C=x-mute-calls=$PWD/out/share/sync/mute TEST_ARGS=mute \
    scripts/run-fabric.sh 3 tests/f6-dma.sh
```

`tests/f7-transport.sh` records what the stock `ntb_transport` and
`ntb_netdev` do on a fabric. They are made for one peer. With two ports that
is what they get, and the test requires a working network. With more ports,
`ntb_transport` only warns ("Multi-port NTB devices unsupported"), talks to
peer index 0 and takes the link for up when the mask `ntb_link_is_up()`
returns is exactly 1. So two ports work while no other port is up and each is
the other's peer 0 (a and b, but not a and c); once a third port joins, the
network goes down on all of them, and it comes back when that port leaves. The
test logs this as `INFO` and fails only on a kernel bug or if a module does
not load or unload. `TEST_ARGS=c` starts with the first and third VM.
Removing `ntb_transport` can hit a use-after-free in that module (its link
cleanup work is queued again after it was cancelled; see
[Upstream notes](UPSTREAM-NOTES.md), section 4). The run then fails, and the
harness names this bug in a second failure line, but only if the report is about
that work and no function of our driver is in the stack of the fault or of the
free.

`tests/f8-deadline.sh` (three VMs or more) checks `call-timeout-ms`. The
last VM runs with the test-only property `x-mute-calls`; while it is
muted, its device answers no SYNC, SPAD_RD, MW_RD, acked MW_WR or MSG_WR but keeps
sending keepalives. The first VM then, one round each, makes a barrier
read after a posted write (a SYNC), a peer scratchpad read (a SPAD_RD)
and, with fast-mw off, clears BME while a DMA copy into the muted VM's
window waits for its MW_WR: each wait must end at the deadline, once, the
read completes, the link to the muted VM goes down, and the QEMU log names
the request. The muted VM stays muted for more reads, which must not wait:
it connects again at once, the first VM takes it back after a damping
wait of about 1 s, and the new session needs no SYNC, also with fast-mw,
where each side has a window open for the other and sends a GRANT. The
other VMs read the first VM's scratchpads meanwhile without delay. Run it
with
`QNTB_OPTS_C=x-mute-calls=$PWD/out/share/sync/c.mute scripts/run-fabric.sh 3 tests/f8-deadline.sh`;
with `QNTB_OPTS_A=call-timeout-ms=4000 TEST_ARGS=4000` the wait outlives
the 2 s silence timeout, which shows that only the deadline ends it. A
deadline of 1000 ms leaves tolerances of 250 and 500 ms: not for sanitizer
builds.

`tests/f8-damping.sh` checks the damping wait and the first register read
after a missed deadline. `tests/kmod/ntb_msgtest` sends a message to the
muted VM and reads `MSG_STS` and the link mask right after it in the
kernel: they must say "not delivered" and "down" already. Three misses in a
row must cost about 1, 2 and 4 s from link down to link up, with a DMA
chunk waiting as well (its call misses the deadline first and ends the
other one) and without; one answer in between starts the waits over. Then
the muted VM is killed while its wait is 8 s: the restarted one must be
present again long before that. Run it with
`QNTB_OPTS_C=x-mute-calls=$PWD/out/share/sync/c.mute scripts/run-fabric.sh 3 tests/f8-damping.sh`,
and with `QNTB_OPTS_A=x-mute-calls=$PWD/out/share/sync/a.mute TEST_ARGS=a`,
where the last VM, the end that connects, does the damping. Run it with
`FAST_MW=off` too: only then can the first read show a status that is
updated late.

`tests/f9-dmareset.sh` (two to four VMs) stops DMA channels under load.
`tests/kmod/qntb_dmaload` drives the channels through their registers, beside
the driver, and watches the descriptors' status in memory. While three
channels copy patterns to the peers and back, the fourth is stopped or reset
in the middle of copies: after a BAR0 read it may write nothing more, and what
it does next must come after the abandoned chunk. Then each VM clears BME with
all channels busy, and every channel must work again. Run it with
`FAST_MW=off` too: only then do the channels use their bounce buffers.

`tests/f9-dmanet.sh` (three VMs or more) times the wait for DMA chunks in
flight. The first VM runs with the test-only property `x-dma-no-deadline`, the
others with `x-mute-calls`, so nothing but the bound of the wait itself ends
it. Clearing BME must take one call deadline, with one chunk in flight on the
last channel as well as with one on every channel to different peers, and a
peer that two channels waited for is damped as for one miss. Run it with

```sh
M=$PWD/out/share/sync/mute
QNTB_OPTS_A=x-dma-no-deadline=on QNTB_OPTS_B=x-mute-calls=$M \
    QNTB_OPTS_C=x-mute-calls=$M scripts/run-fabric.sh 3 tests/f9-dmanet.sh
```

In `tests/f9-dmareset.sh` the stopped channel's barrier is a read of
`MAGIC` first; then of `PEER_SPAD`, of `PEER_SPAD` after a write of an invalid
`PEER_SEL` (which the device ignores), and an 8-bit (invalid) read: SPEC §4
makes every BAR0 read a barrier.

`tests/f9-dmaunplug.sh` (`QMP=1 ROOT_PORT=1`; N = 2 or 3, or two-node)
removes VM a's device with `device_del` while all its channels copy, also
with a stopped peer (`TEST_ARGS=stall`). QEMU must live on, the removal must
not wait longer than the deadlines allow, the peers must see the link go
down, and nothing may be written to a's buffers afterwards. With
`TEST_ARGS=healthy,busy,<what>` the other vCPUs access the device without a
pause meanwhile (`bar0r`, `bar0w`: a register; `mwr`, `mww`: a window). A
vCPU that found the region just before the removal does its access just
after it; run it with `SMP=4`. The MSI-X table (`msixr`, `msixw`) is left
out: from its code (`hw/pci/msix.c`), QEMU 11.1 should abort on such an
access for every PCI device with MSI-X. This has not been tried.

`tests/f9-dmafnreset.sh` (`ROOT_PORT=1`) resets a's device through the
`RESET` register and with a secondary bus reset while every channel copies:
afterwards nothing may be written, and a copy must work after each reset. Each
part goes on until enough copies were cut off by a reset, for at most 90 s, and
queues more copies per round if a channel was through before the reset. If
there were too few it fails with "too few copies cut off".
`tests/f9-dmasysreset.sh` (`QMP=1`) resets the whole VM three times the
same way; the host then watches the copy buffers for 1 s. On a normal device
a copy is mostly over before these return. `QNTB_OPTS_A=x-dma-chunk-delay-ms=3`
(30 for the VM reset, which takes longer) makes every chunk rest in flight,
so a device that does not wait for it writes late. A VM reset with a stopped
peer and `fast-mw=on` shows nothing either way: the waiting chunk goes to a
closed window, so no data could arrive late.

`tests/f8-twostall.sh` (four VMs) stops c and d with traffic they owe a, then
times one BAR0 read: at most (2 + 1) deadlines. With
`TEST_ARGS=spad` the read is a `PEER_SPAD` read that asks d, after waiting
in its barrier for c (a DMA chunk, or a SYNC too). Run it with
`QNTB_OPTS=call-timeout-ms=500` too: with the default the 2 s silence rule
ends the waits first.

`tests/f2-msgorder.sh` checks that a message does not overtake the window
writes before it: the sender fills 4 KiB with the round number and sends
the number, and the receiver compares the window in its message interrupt.
In 8 times as many further rounds per pair the receiver polls `MSG_STS` in
the kernel, which sees a message microseconds after it arrived. Only these
rounds can catch a message that overtakes writes still in the receiver's
queue; an interrupt comes too late.
With `TEST_ARGS=refused QNTB_OPTS_A=state-lag-ms=4000 QNTB_OPTS_B=link-dwell-ms=0`
it checks instead a message that the target refuses because its link is
disabled, while the sender still sees it up.

`run-fabric.sh` writes `QNTB_OPTS` to `out/share/qntb-opts`, so a test
knows, for example, that the devices run with `msg=off`.

`run-vm.sh` writes the NTB `-device` arguments into each VM log. A fabric
test may write `out/share/expect-log.txt` (lines of `<vm> <regex>`); the
run fails unless that VM's QEMU log matches each one, k times if the line is
given k times.

### Linux clients on a fabric

What the unmodified clients of Linux 7.3.6 do with three or more ports. The
limits are in the clients: they were written for one peer or for NTB switches
with another window layout.

| Client | On a fabric | Test |
|---|---|---|
| `ntb_tool` | all operations, for every peer | `f1`, `f2` |
| `ntb_pingpong` | works; each port pings the next | `f3` |
| `ntb_msi` | works | `f4` |
| `ntb_msi_test` | mixes up port number and peer index, so at port P the peer with index P never becomes ready; works once that is fixed. On any number of ports it can also miss a peer when a doorbell bit is still set from an earlier client, for example after `ntb_netdev` was removed under traffic | `f4` |
| `ntb_perf` | mixes up window indexes, so do not rely on it. With three or more ports a test can fail or write into the wrong VM's buffer; on a fabric of two ports the test from port 0 to port 1 does not start. In two-node mode, where every index is 0, it works (`p4-perf`). Without message registers it needs 3 scratchpads per port | `f5` |
| `ntb_transport`, `ntb_netdev` | two ports only | `f7` |

## Writing a test

A test is a shell script that runs in the guest with its name (`a` or `b`)
as `$1`. It writes `PASS ...` and `FAIL ...` lines to
`/mnt/share/result-$1.txt` and ends with `RESULT: <n> failures`. Copy one of
the p2 tests as a start, and add it to the `CASES` list in `run-all.sh`.
