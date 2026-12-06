# ntb_transport teardown tests

These tests reproduce bugs in Linux's `ntb_transport` that show up when a
link goes down or the transport is unbound or unloaded while it is in use.
They were written to test Koichiro Den's series
"[PATCH v4 00/15] NTB: ntb_transport: Miscellaneous fixes"
([lore](https://lore.kernel.org/r/20261127020533.2481725-1-den@valinux.co.jp/)).
On a kernel without those fixes they are expected to fail, so they are not
part of `scripts/run-all.sh`.

They are most useful with a KASAN kernel: most of the bugs are
use-after-free accesses that do not crash a normal kernel.

The tests run on two guests, a (10.99.0.1) and b (10.99.0.2), with
`ntb_hw_qntb`, `ntb_transport` and `ntb_netdev`.

## Tests

| Test | Bugs | What it does | Parameters |
|---|---|---|---|
| `t1-debugfs-rebind` | patch 01 | unbinds and binds `ntb_transport` on a; the device's debugfs directory must go away and `qp0` must come back | |
| `t2-mw-freed` | patch 13 | a unloads `ntb_netdev` and `ntb_transport`; b keeps its QP and then unbinds `ntb_transport` (3b), or a sends a second link-down through `ntb_tool` (3a) | `variant=3b` (default) or `3a` |
| `t3-unbind-under-load` | patches 10, 15 | b floods a with small UDP datagrams (`tests/tools/udpflood`) and unbinds `ntb_transport` after a random 0.3-3.2 s; repeated, stops at the first kernel report, logs memory per round | `rounds=50`, `procs=100`, `bytes=100`, `dma=1` |
| `t4-churn` | patches 04-11, 15 | both sides load at random times and b unloads and reloads under traffic; every round must end with the carrier up and a working ping | `rounds=50`, `dma=1` |
| `t5-linkup-race` | not in the series (see below) | a loads `ntb_transport`, b loads it 0 to `maxdelay` ms later; the link must come up within 10 s. `hog=N` runs N CPU-bound loops on a while it loads | `rounds=100`, `maxdelay=30`, `hog=0`, `ktrace=0` |
| `t6-after-perf` | not in the series (see below) | each round both sides run `ntb_perf` and remove it, then load `ntb_transport`; the link must come up within 30 s and ping must work. Checks that link setup does not start from scratchpad values another client left | `rounds=20` |

`dma=1` loads `ntb_transport` with `use_dma=1` (the default is the CPU copy
path) and checks each round that the queue uses DMA channels in both
directions.

A test fails on any kernel bug report in a guest (KASAN, lockdep, oops,
hung task, ...), like the rest of the suite. Variant 3a does not reach the
bug on this device: it raises no link event for a link that is already
down. The test then fails with "not exercised" instead of passing.

## Running

```sh
scripts/run-transport-teardown.sh t2-mw-freed variant=3b
scripts/run-transport-teardown.sh t3-unbind-under-load rounds=100
```

The runner needs the QEMU build with the qntb device
(`third_party/install-qntb`, the default `NTB_IMPL=qemu`) and, for t3 and
t4, a static libc to build `udpflood`. Each run uses 4 vCPUs and 2 GiB per
guest (`SMP`, `MEM`).

To end a long run early, write `manual` to the stop file:

```sh
echo manual > out/share/sync/stop
```

Both guests finish the round they are in and log how many rounds ran; the
pass then covers those rounds only. If one guest hangs in the kernel (the
deadlock t4 can find hangs `rmmod`), the runner kills it 180 s after the
other guest has finished (`HANG_GRACE`); its log keeps the hung task
reports and the run fails.

### Another kernel tree

The default kernel is the qemu-ntb guest kernel. To test another tree,
build it with KASAN, its initramfs, and `ntb_hw_qntb.ko` against it, the
module in a copy of the driver so the repository's own build stays as it
is:

```sh
T=$PWD/third_party/build/ntb-next
KSRC=~/src/ntb-next KBUILD=$T KASAN=1 scripts/build-kernel.sh
KSRC=~/src/ntb-next KBUILD=$T INITRD_NAME=initramfs-ntb-next.cpio.gz scripts/mkinitramfs.sh
mkdir -p out/ntb-next && cp -r driver include out/ntb-next/
make -C out/ntb-next/driver KDIR=$T

KERNEL=$T/arch/x86/boot/bzImage INITRD=out/initramfs-ntb-next.cpio.gz \
QNTB_KO=out/ntb-next/driver/ntb_hw_qntb.ko \
    scripts/run-transport-teardown.sh t3-unbind-under-load rounds=100
```

`KASAN=1` adds KASAN (generic, inline), `KASAN_VMALLOC`,
`DEBUG_OBJECTS_WORK`, `DEBUG_OBJECTS_TIMERS` and a 30 s hung task timeout to
the usual debug options (lockdep and others).

## Results on ntb-next 0aa2e6bc39f1 (KASAN)

KASAN (generic, inline), lockdep, `DEBUG_OBJECTS`, 30 s hung task timeout;
4 vCPUs per guest, 1 GiB for t1 and t2, 2 GiB for t3 and t4. The kernel
image is the same with and without the series; only `ntb_transport.ko`
differs.

| Test | Without the series | With the series |
|---|---|---|
| `t1-debugfs-rebind` | directory left behind, `debugfs: '0000:00:04.0' already exists in 'ntb_transport'` | pass |
| `t2-mw-freed variant=3b` | KASAN in `ntb_qp_link_down_reset()`, 11 of 11 runs ([report](#ntb_qp_link_down_reset)) | 11 of 11 clean |
| `t2-mw-freed variant=3a` | not exercised (see above) | not exercised |
| `t3-unbind-under-load` | about 13 MB of RX skbs leaked per unbind ([below](#rx-skb-leak)); KASAN in `ntb_transport_rxc_db()` in round 42, on a during link setup, not during the unbind | 100 rounds, no reports, no leak |
| `t3-unbind-under-load dma=1 bytes=100` (CPU copies, DMA channels set up and released) | the same leak; KASAN in `ntb_transport_rxc_db()` on b in round 60, 3.7 ms after its unbind's link cleanup ([report](#ntb_transport_rxc_db)) | 314 rounds in 4 runs, no reports (one run stopped early on the link-up race below) |
| `t3-unbind-under-load dma=1` (1400-byte frames, DMA copies) | KASAN in `ntb_transport_tx_free_entry()` from the DMA completion callback in round 23 ([report](#ntb_transport_tx_free_entry)) | 353 rounds in 6 runs, no reports (two runs stopped early on the link-up race below, two on a stall of the test script, since fixed) |
| `t4-churn` | 6 of 6 runs failed within 10 rounds: use-after-free of the transport context in `ntb_transport_link_cleanup_work()` in 5 ([report](#ntb_transport_link_cleanup_work)), the link cleanup / link setup deadlock in 1 ([report](#deadlock)) | 50 and 100 rounds, no reports |
| `t4-churn dma=1` | the same use-after-free in round 2 | 100 rounds, no reports |

With patches 01-14 only, the leak and the `ntb_transport_link_cleanup_work()`
use-after-free are still there, so patch 15 is the one that fixes them.

In a few rounds, with and without the series, the transport link did not
come up after both sides had loaded `ntb_transport`. That is a separate,
older race, not caused by this series; `t5-linkup-race` targets it.

### Lost link-up (t5)

`ntb_transport_event_callback()` queues `link_cleanup` when the link is down
and `link_work` when it is up. When a's probe sees the link down and b's
link-up arrives before that cleanup has run, the cleanup either cancels the
new `link_work` (`nt->link_is_up` is still false) or tears the new link down
and clears the scratchpads b has already written; nothing sets the link up
again. With `hog=4` the link did not come up in 3 of 115 rounds on
ntb-next 0aa2e6bc39f1 and in 4 of 560 rounds with the series.

A test-only change to `ntb_transport`,
[`tests/transport-teardown/test-cleanup-delay.diff`](https://github.com/oguzhankynk/qemu-ntb/blob/ntb-transport-teardown/tests/transport-teardown/test-cleanup-delay.diff),
adds a `test_cleanup_delay_ms` module parameter that delays the cleanup
work (it applies to ntb-next with or without the series);
`TRANSPORT_PARAMS=test_cleanup_delay_ms=200` forces the order. With
`ktrace=1`, t5 records kprobe events of the link handshake (dumped to
`trace-*.txt` when a round fails) and writes to `window-a.txt`, per round,
whether the cleanup ran after the link-up event on a:

| | Rounds | Cleanup after link-up | Link came up |
|---|---|---|---|
| the series | 30 | 10 | 0 (the 10 window rounds were the only failures) |
| with the RFC "NTB: ntb_transport: Lost link-up after a late link cleanup" | 100 | 100 | 100 |

### Scratchpads left by another client (t6)

`ntb_transport` reads the link information the peer writes into its
scratchpads. Another NTB client such as `ntb_perf` leaves its own values
there, and a fix for the lost link-up must not let link setup start from
them. t6 runs `ntb_perf` on both sides before each load of
`ntb_transport`. It is a regression check: on this device `ntb_perf`'s
values do not land in the register that gates the setup (`VERSION`), and
the device has no MSI, so it passes with and without a scratchpad clear at
probe.

## Failure reports (without the series)

Trimmed; file:line from `scripts/decode_stacktrace.sh` against the unpatched
module.

### ntb_qp_link_down_reset

`t2-mw-freed variant=3b`, b unbinds `ntb_transport` after the link-down:

```
BUG: KASAN: use-after-free in ntb_qp_link_cleanup+0x544/0x630 [ntb_transport]
Write of size 4 at addr ffff888009bffffc by task sh/137
 ntb_qp_link_cleanup (drivers/ntb/ntb_transport.c:922 drivers/ntb/ntb_transport.c:933)
 ntb_transport_link_cleanup (drivers/ntb/ntb_transport.c:970)
 ntb_transport_free (drivers/ntb/ntb_transport.c:1404)
 ntb_remove (drivers/ntb/core.c:289)
 device_release_driver_internal
 unbind_store
```

Line 922 is the store to `qp->remote_rx_info->entry` in
`ntb_qp_link_down_reset()`, inlined.

### ntb_transport_tx_free_entry

`t3-unbind-under-load dma=1`, round 23: b unbinds under load, and a DMA
copy that completes 1.9 ms after the link cleanup reads the freed window:

```
BUG: KASAN: use-after-free in ntb_transport_tx_free_entry+0xdc/0x110 [ntb_transport]
Read of size 4 at addr ffff88801cbffffc by task udpflood/3499
 ntb_transport_tx_free_entry (drivers/ntb/ntb_transport.c:2492)
 ntb_netdev_tx_handler (drivers/net/ntb_netdev.c:250)
 vchan_complete
 tasklet_action_common
 handle_softirqs
```

### ntb_transport_rxc_db

`t3-unbind-under-load dma=1 bytes=100`, round 60: b's unbind logs
`qp 0: Link Cleanup`, and 3.7 ms later its RX tasklet reads the freed
receive window:

```
BUG: KASAN: use-after-free in ntb_transport_rxc_db+0x15b8/0x1f90 [ntb_transport]
Read of size 4 at addr ffff88803a00fffc by task udpflood/8605
 ntb_transport_rxc_db (drivers/ntb/ntb_transport.c:1621 drivers/ntb/ntb_transport.c:1693)
 tasklet_action_common
 handle_softirqs
```

### ntb_transport_link_cleanup_work

`t4-churn`, round 1: `rmmod` freed the transport context, and a link event
that arrived during the removal had queued the link cleanup work again:

```
BUG: KASAN: slab-use-after-free in __mutex_lock+0x180b/0x1f30
Read of size 8 at addr ffff888008428db8 by task kworker/2:1/49
Workqueue: events ntb_transport_link_cleanup_work [ntb_transport]
 __mutex_lock
 ntb_transport_link_cleanup_work (drivers/ntb/ntb_transport.c:995)
 process_one_work
Allocated by task 155:
 ntb_transport_probe (drivers/ntb/ntb_transport.c:1264)
Freed by task 169:
 kfree
 ntb_remove (drivers/ntb/core.c:289)
 bus_remove_driver
 ntb_transport_exit
 __do_sys_delete_module
Last potentially related work creation:
 queue_work_on
 ntb_link_event
 qntb_event_isr [ntb_hw_qntb]
```

### Deadlock

`t4-churn`: lockdep first, then the hang 36 s later:

```
WARNING: possible circular locking dependency detected
kworker/2:0/29 is trying to acquire lock:
(&nt->link_event_lock){+.+.}-{4:4}, at: ntb_transport_link_work+0xec/0x1d50 [ntb_transport]
but task is already holding lock:
((work_completion)(&(&nt->link_work)->work)){+.+.}-{0:0}, at: process_one_work+0x8be/0x19b0

INFO: task kworker/1:0:24 blocked for more than 30 seconds.
Workqueue: events ntb_transport_link_cleanup_work [ntb_transport]
 __cancel_work_sync
 ntb_transport_link_cleanup
 ntb_transport_link_cleanup_work
INFO: task kworker/2:0:29 blocked for more than 30 seconds.
Workqueue: events ntb_transport_link_work [ntb_transport]
 __mutex_lock
 ntb_transport_link_work
INFO: task rmmod:442 blocked for more than 30 seconds.
```

### RX skb leak

Each unbind under load logs `Freeing item from non-empty rx_pend_q` 100
times, and `SUnreclaim` on the unbinding side grows by about 13 MB per round
(39 MB in round 1, 589 MB in round 42). The unfixed `ntb_transport_free()`
frees the queues before `ntb_bus_remove()` removes `ntb_netdev`, and
`ntb_transport_free_queue()` frees the entries but not the skbs `ntb_netdev`
posted, so `ntb_netdev` cannot take them back with
`ntb_transport_rx_remove()`. With the series `SUnreclaim` stays flat.
