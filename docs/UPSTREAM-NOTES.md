---
title: "Linux NTB and QEMU bugs: upstream notes"
description: "Bugs found in Linux ntb_tool, ntb_transport and ntb_test.sh and in QEMU vfio-user while testing a virtual NTB, with causes, fixes and upstream status."
---

# Upstream notes

Problems found in this project that are candidates for reporting to upstream
projects. Before sending any of them: re-check the current state, search
manually for an existing report/patch (lore.kernel.org blocks automated
searches), and check the project's contribution rules.

## 1. Linux: `ntb_tool` `peer_mw_trans` rejects hexadecimal addresses (v7.0-rc1 regression)

Status: **v3 sent** 2026-12-01, with Reviewed-by from Koichiro Den and
Dave Jiang; waiting for the NTB tree (search lore.kernel.org/ntb for
"accept hexadecimal addresses"). v1 (2026-11-26) was tracked by regzbot;
review asked to keep rejecting a negative address (v2) and to parse the
size the same way (v3).

**Symptom.** `tools/testing/selftests/ntb/ntb_test.sh` stops in the MW tests
with `echo: write error: Invalid argument`. It happens on every NTB hardware;
here it was seen on the virtual qntb device in a single-VM loopback setup.

**Cause.** The selftest writes the `DMA Address` value it reads from
`ntb_tool`'s `mw_trans<N>` file (`%pad`, i.e. `0x…`) unchanged into the peer's
`peer_mw_trans<N>` file. `tool_peer_mw_trans_write()` parses the input with
`sscanf(buf, "%llu:%zu", …)`; in the kernel's `vsscanf`, `%u` is always base
10, so `0x…` is read as 0, `:` does not match, sscanf returns 1 and the write
fails with `-EINVAL`. The usage example in `ntb_tool.c` itself
(`echo 0xADD0BA5E:16384 > peer_mw_trans0`) is rejected as well.

**Origin.** From 2017 to v6.19 the format was `"%lli:%zi"` (accepts hex).
`21fbdc4d0b1e` ("ntb/ntb_tool: correct sscanf format for u64 and size_t in
tool_peer_mw_trans_write") changed it to `"%llu:%zu"`; its commit message
says `%llu` also parses hex, which is not true. Affected: v7.0-rc1 – v7.3.x,
mainline (v7.4-rc4), linux-next. 5.15.y – 6.19.y are not affected. (The
commit id and dates are the values the verifying agent read from the upstream
git history; confirm with `git log -S'%llu:%zu' drivers/ntb/test/ntb_tool.c`
before sending.)

**Fix** (v3): split the input at `:` with `strsep()` and parse the address
and the size with base 0 (`kstrtou64(…, 0, …)`), which accepts decimal and
hexadecimal but not a negative value (v1 went back to `%lli`, which
accepted `-1` as an address again). `upstream/ntb_tool-hex/fix.diff` is v2,
which parsed only the address with base 0.

`%zu` is kept (that commit's `-1` → `SIZE_MAX` rationale stands). The other
numeric inputs of `ntb_tool` (`%lli`, `kstrto*_from_user(…, 0)`) accept every
base too; the fix is consistent with them. Tags:
`Fixes: 21fbdc4d0b1e (...)`, `Cc: stable@vger.kernel.org`.
Recipients: the NTB maintainers (Jon Mason, Dave Jiang, Allen Hubbe),
`ntb@lists.linux.dev`; confirm with `scripts/get_maintainer.pl`.

**Evidence.** `tests/p5-selftest-fix.sh`, in the same VM:
1. unmodified `ntb_test.sh` + the kernel's `ntb_tool` → fails in the MW test,
2. `ntb_test.sh` + `ntb_tool` with `fix.diff` applied → passes completely
   (the script with only the MSI wait of §6).
3. with the fix, `-1:16384` is rejected.

Meanwhile, the project's own test set (`tests/p5-selftest.sh`) converts the
address to decimal with `$((…))` in the initramfs copy of the script; the
source tree is not modified.

## 2. Linux: use-after-free when removing `ntb_tool` (since v4.16)

Status: **sent** to the NTB maintainers and lists on 2026-11-26, with
Reviewed-by and Tested-by from Koichiro Den; waiting for the NTB tree
(search lore.kernel.org/ntb for "fix use-after-free of memory window
debugfs").

**Symptom.** If `ntb_tool` is removed (rmmod, or the NTB device goes away)
while an inbound (`mw_trans<N>`) or outbound (`peer_mw_trans<N>`) memory
window is set up, the kernel oopses:

```
BUG: kernel NULL pointer dereference, address: 0000000000000140
 __lock_acquire ← down_write_nested ← __simple_recursive_removal
 ← debugfs_remove ← tool_free_mw / tool_free_peer_mw ← tool_clear_mws ← tool_remove
```

Seen twice in this project: in the cleanup of a selftest left half-finished
by regression 1 (`tool_free_mw`), and in a deliberate reproduction
(`tool_free_peer_mw`). On a KASAN kernel it shows up as
`KASAN: null-ptr-deref in range [0x0000000000000140-0x0000000000000147]`
(the killed dentry's `d_inode` is NULL).

**Cause.** `tool_remove()` first deletes the whole debugfs tree with
`debugfs_remove_recursive()` through `tool_clear_dbgfs()`; the
`peer<N>/mw<N>` and `peer<N>/peer_mw<N>` files are in this tree. Then
`tool_clear_mws()` calls `debugfs_remove()` again on the stored (now freed)
dentries of these files.

**Origin.** `7f46c8b3a552` ("NTB: ntb_tool: Add full multi-port NTB API
support", shipped in v4.16): the previous version freed the MWs first and
debugfs last. Not fixed in mainline or linux-next (the state the verifier
read; confirm before sending).

**Proposed fix** (`upstream/ntb_tool-remove-uaf/fix.diff`): in
`tool_clear_dbgfs()`, after the recursive removal, set `tc->dbgfs_dir` and
all `outmws[].dbgfs_file` / `peers[].inmws[].dbgfs_file` pointers to NULL.
Removing debugfs first is kept (this ends user-space accesses); MW memory is
still freed in `tool_clear_mws()`.
Tags: `Fixes: 7f46c8b3a552 (...)`, `Cc: stable@vger.kernel.org`.

**Evidence.** `tests/p5-ntb_tool-uaf.sh`: with inbound and outbound MWs set
up, the fixed `ntb_tool` is removed without an oops (lockdep kernel; the test
harness also scans for kernel warnings). Running the same script with the
kernel's own module reproduced the oops (reverse check, by hand).

## 3. QEMU: the vfio-user device does not block migration

Status: **fixed in QEMU master** by a1fbdb9361f1 ("vfio-user: block
migration", 2026-12-02, through the vfio pull request, Cc qemu-stable) and
picked for the 11.1.5 stable release (2026-12-17). The versions below are the
ones it was found in.
Reported as https://gitlab.com/qemu-project/qemu/-/work_items/5002
(2026-11-26, now closed); the maintainers agreed to a separate blocker until
the migration series lands.

**Symptom.** A VM with a `vfio-user-pci` device attached to a vfio-user
server that does not support migration can be live-migrated without a
warning; the device's state in the server and QEMU's copy of PCI config
(BAR addresses, COMMAND, MSI-X) are lost. `scripts/run-migration.sh` shows
this: QMP `migrate` returns `{}` and `query-migrate` says "active". (A 9p
share blocks migration by itself, so the test uses a VM without 9p.)
`--only-migratable` does not help either.

**Cause.** Unlike `vfio-pci`, `vfio_user_pci_realize()` (hw/vfio-user/pci.c)
does not call `vfio_migration_realize()`; that is where the blocker is added.
There is no vmsd or `migrate_add_blocker` for vfio-user either. Same in QEMU
11.1.3, 11.2.0-rc1 and master.

**Upstream state.** Patch 8/8 of the series "[PATCH v2 0/8] vfio-user: live
migration support" (2026-09-11) adds this call, but the series has stalled
(the author's address bounces, and the VFIO maintainer asked whether anyone
is taking it over).

**Proposed path.** A GitLab issue (reproduced on the latest release with a
plain QEMU command line) and a link to the stalled series. If a patch is
needed, adding an explicit blocker through `vbasedev->migration_blocker` is the
smallest fix.

**Impact on this project.** ntbd cannot block migration on its side (QEMU does
not ask the server). The QEMU-internal device (P7) uses
`migrate_add_blocker()`.

## 4. Linux: `ntb_transport` teardown fixes (testing someone else's series)

Status: **Tested-by sent** 2026-12-06 to Koichiro Den's "[PATCH v4 00/15]
NTB: ntb_transport: Miscellaneous fixes" (search lore.kernel.org/ntb for the
title). Without the series the teardown tests reproduce the bugs it fixes
(use-after-frees in link cleanup, unbind under load and rmmod, a deadlock
between link cleanup and link setup, an RX skb leak on unbind); with it they
pass. The tests and results are on the `ntb-transport-teardown` branch
(`docs/transport-teardown.md` there).

## 5. Linux: `ntb_transport` link does not come up after a late link cleanup

Status: **v2 sent** 2026-12-10, "[PATCH v2 0/3] NTB: ntb_transport: Lost
link-up after a late link cleanup" (search lore.kernel.org/ntb for the
title); it applies on top of the series in §4 and waits for review. The RFC
of 2026-12-06 was withdrawn. An older race than the series above: the link cleanup queued at
probe time can run after the peer's link-up, cancel or undo the link setup,
or clear the scratchpads while the peer writes them; the link then stays
down. Found with the qntb device; `t5-linkup-race` on the
`ntb-transport-teardown` branch reproduces it, and a test-only delay of the
cleanup work forces the order.

Discussion (2026-12-08): Koichiro Den would prefer a generation number in
the scratchpad handshake. Dave Jiang proposed another design, one link work
that handles both link-down and link-up plus a periodic read-back of the
VERSION scratchpad, posted a proof of concept, and showed that patch 1 of
the RFC stops a side that missed a link-down from recovering (reproducible
with the device property `drop-link-down=on` on one end). v2 follows Dave's
design: patches 1 and 2 are Dave's, patch 3 retries the setup a few times
before it turns the periodic check off. Dave's link timing properties (`link-dwell-ms`,
`event-lag-ms`, `state-lag-ms`, `drop-link-down`) are now part of the qntb
device; see [The QEMU device](qemu-device.md).

## 6. Linux: `ntb_test.sh` does not wait for the MSI it triggers (since the MSI test exists)

Status: **not sent.** Patch: `upstream/ntb_test-msi-wait/fix.diff`.

**Symptom.** The selftest fails now and then with `MSI did not trigger the
interrupt on the remote side!`. Here it was about 1 run in 40 to 70, more on
a busy host.

**Cause.** `msi_test()` writes `ntb_msi_test`'s `trigger` file and then reads
the peer's `irq<N>_occurrences` once. The trigger is one `iowrite32()` into a
memory window: a posted write, and the interrupt it causes is asynchronous.
Nothing in the script or in the module orders the read after the interrupt;
only the time `cat` takes to start hides it. With qntb the MSI passes two
threads of the peer's QEMU (the receive thread and the main loop), about
0.15 ms in the median, and longer than `cat` when the host keeps one of them
waiting for a CPU.

**Not a lost interrupt.** In 96000 triggers on two device versions, with the
fast path on and off, 175 interrupts came after the first read; every one of
them arrived, once. SPEC §13.5 promises the order of a forwarded MSI, not a
time.

**Fix.** Read the count until it changes, for up to 1 s. A lost interrupt
still fails the test, and so does one that was already counted twice when the
count is read. The script does not notice one that is late by less than 1 s,
nor a second one that comes after the read. `tests/p5-selftest.sh` checks
both in its own MSI count: it fails if a wait takes over 300 ms, and it reads
the count again 50 ms later. `scripts/mkinitramfs.sh` applies the patch to the copy
of the script in the initramfs.

## 7. Linux: `ntb_transport` frees a memory window that a reader still uses

Status: **sent** 2026-12-24, "[PATCH] NTB: ntb_transport: Wait for
remote_rx_info readers before freeing an MW" (search lore.kernel.org/ntb for
the title), on top of the series in §4; waiting for review.

**Cause.** If the link drops without the QP link-down message of the peer, the
memory window can be freed while `ntb_netdev` still reads `remote_rx_info` in
it. The patch protects the pointer with RCU.

**Evidence.** With a test-only delay of 2 ms that widens the window, a KASAN
kernel reported the use-after-free in the second round without the patch; with
it, 20 rounds ran without a report, and the race came up in 18 of them.
