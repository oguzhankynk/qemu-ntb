---
title: "Link protocol between two virtual NTB devices"
description: "The UNIX socket protocol between two qntb devices: handshake, messages, link state, mapped memory windows and ordering, for writing another implementation."
---

# Link protocol

This is the protocol between two `qntb` devices (`qemu/hw/misc/qntb.c`). A
fabric uses it between every two ports; what is different there is in
[Fabric mode](#fabric-mode).
You need it only to write another implementation of an end, for example in
a different emulator. It is not visible to guests and may change between
versions; `HELLO` carries the version.

## Transport

A UNIX stream socket. One end listens, the other connects. Each end may
reconnect after the connection is lost; a new connection starts from
`HELLO` again.

## Messages

Every message is a header followed by `len` payload bytes. All fields are
little-endian, structures are packed.

```c
struct hdr { uint32_t type; uint32_t len; };
```

| Type | Name | Payload | Reply |
|---|---|---|---|
| 1 | `HELLO` | version, mw_count, mw_size[2] (u64), spads, doorbells, flags | — |
| 2 | `HELLO_ACK` | — | — |
| 3 | `STATE` | enable, accept, held | — |
| 4 | `SPAD_WR` | accept, idx, val | — |
| 5 | `DB_SET` | accept, pad, bits (u64) | — |
| 6 | `MW_WR` | id, accept, mw, len, off (u64), then `len` data bytes | `RESP` if id ≠ 0 (DMA); a store by the guest has id 0 |
| 7 | `MW_RD` | id, accept, mw, len, off (u64) | `RESP` with `len` bytes |
| 8 | `SPAD_RD` | id, idx | `RESP` with 4 bytes |
| 9 | `SYNC` | id | `RESP` |
| 10 | `RESP` | id, code, then data | — |
| 11 | `PING` | — | — |
| 12 | `GRANT` | mw, pad, size (u64), off (u64); a file descriptor | — |
| 13 | `REVOKE` | mw | — |
| 14 | `MSG_WR` | accept, idx, data (fabric mode only) | `MSG_ACK` |
| 15 | `MSG_ACK` | idx, status (fabric mode only) | — |

Fields are `uint32_t` unless marked. Unknown types are ignored. A payload
larger than 64 KiB + 64 bytes ends the connection.

## Handshake

1. After connecting, each end sends `HELLO` (protocol version 2). `flags`
   bit 0 says that the end can map memory it is granted.
2. An end that receives a `HELLO` with the same version and the same
   `mw_count`, window sizes, `spads` and `doorbells` answers `HELLO_ACK`.
   Otherwise it sets `CFG_MISMATCH` and does not answer.
3. An end has a present peer (`PEER_PRESENT = 1`) once it has both received a
   matching `HELLO` and its own `HELLO` was acknowledged. It then sends
   `STATE`.

## Link state and acceptance numbers

`STATE` carries the sender's `LINK_CTRL.ENABLE`, its **acceptance
number**, and `held`: 1 while the sender's end is in the hold-off after a
link drop (`link-dwell-ms`, SPEC §6.1). An end sends `STATE` whenever
`ENABLE` changes, after a reset, when the peer becomes present, and when its
hold-off begins or ends. The link is up on an end when its own `ENABLE` is
1, its own hold-off is over, and the peer reported `enable = 1` and
`held = 0`. An end therefore comes up only after the other end's hold-off is
over, and the other end comes up when it applies that `STATE`, before
anything the first end sends after it. A `STATE` without `held` (8 bytes)
counts as `held = 0`.

The acceptance number belongs to the target. It changes when `ENABLE` goes
from 0 to 1 and on every reset. Every operation on the peer (`SPAD_WR`,
`DB_SET`, `MW_WR`, `MW_RD`) carries the last number the sender received.
The target drops operations whose number is not its current one, so writes
sent before a reset can never land in memory opened after it (SPEC §13.7).

## Operations on the peer

The target applies an operation only if its `ENABLE` is 1, the sender is a
present peer, and the acceptance number matches. Memory window operations
also need bus mastering on, an active translation, and a range inside it.
Only guest RAM is accessed; with MSI forwarding, a 4-byte write that matches
an MSI-X entry raises that vector instead.

`RESP.code` is 0 on success, 3 if the window refused the access, and 4 if
the link or acceptance check failed. A refused read returns all ones.
`SPAD_RD` and `SYNC` carry no acceptance number and are always answered; the
sender checks that the link is up before it sends a `SPAD_RD`.

## Mapped windows

If the peer set `flags` bit 0, a target may let it map an inbound window
directly. It sends `GRANT` for window `mw` with a file descriptor
(`SCM_RIGHTS`, attached to the first byte of the message) and the byte
range `[off, off + size)` of that file that backs the window. It does this
only while it would accept memory window operations at all (see above) and
only if the whole window is shared, writable RAM.

The receiver maps the range while its own link is up, and stops using it
when it receives `REVOKE` for that window, when its link goes down, or when
the connection ends. A receiver handles `GRANT` and `REVOKE` as soon as it
reads them, before any later message from the same peer. So when the target
gets the answer to a `SYNC` sent after a `REVOKE`, the mapping is gone.

A receiver that cannot map a grant ignores it and keeps using `MW_WR` and
`MW_RD`; the target accepts those as before.

## Ordering

Each end handles messages strictly in the order they arrive, and answers a
request only after it has applied everything that came before it. This is
what makes the `SYNC` round trip a barrier: when its `RESP` arrives, the
peer has applied all earlier messages from this end, and this end has
applied everything the peer sent before the `RESP`.

## Fabric mode

A fabric device (`fabric=`, `port=`, `ports=`) has one connection to every
other port. Port p listens on `<dir>/port<p>.sock`, connects to every lower
port and accepts the higher ones. It holds a lock on `<dir>/port<p>.lock`, so
that a second device cannot take the same port.

Everything above holds for each connection on its own: `STATE`, acceptance
number, order, `PING`. The differences:

- `mw` in `MW_WR`, `MW_RD`, `GRANT` and `REVOKE` is the outbound window index
  o < K of the port that sends the data (SPEC §14.4). It selects the inbound
  slot o which the target has for that port. A `GRANT` or `REVOKE` therefore
  names the window by the index of the port that receives it.
- `DB_SET` goes to every port whose link is up, `SPAD_WR` and `SPAD_RD` to the
  one that `PEER_SEL` names.
- `HELLO` has version 3, and there are message registers.

### HELLO v3

On a fabric connection both ends send `HELLO` with version 3, which adds
who the sender is to the version 2 payload. Both send it right after
connecting, except a connecting end that damps the other port (see
[Barrier](#barrier)): it waits for the other's `HELLO` first.

```c
struct hello_v3 {
    struct hello h;         /* version 3; mw_count = K = 2 (ports - 1) */
    uint32_t port;          /* the sender's port */
    uint32_t ports;         /* ports in the fabric */
    uint64_t fabric_id;
    uint32_t msgs;          /* message registers: 4, or 0 (msg=off) */
    uint64_t instance;      /* random, not 0, new for every device created */
};
```

Fields missing at the end (an older build) count as 0. `instance` tells a
restarted port from one that only reconnects (see the damping below); it is
not part of the configuration.

An accepted connection is unbound until its first `HELLO`; it is closed if
none comes within 5 s. The `HELLO` is refused (the connection is closed)
if `fabric_id` or `ports` differ, if `port` is the receiver's own or not
below `ports`, or if the direction is wrong (an accepting end must see a
higher port). A valid `HELLO` binds the connection to that port, replacing
a connection to it that is still open. A configuration difference keeps the
connection and the link to that port down, as in version 2; `msgs` is
part of the configuration.

### Message registers

Writing `MSG_OUT[k].DATA` sends `MSG_WR` (k, the data, and the acceptance
number of the target, as for `SPAD_WR`) on the connection to the port that
`MSG_OUT[k].DST` names. It is a posted operation: it reaches the target
after everything sent to it before (SPEC §13). The target refuses it
(status 2) if the acceptance check fails (as for the operations on the
peer) or if it has no register k; it answers status 1 if inbound register
k still holds a message (its `MSG_STS` bit k is set); otherwise it stores
the data, records the sender in `MSG_IN[k].SRC`, sets `MSG_STS` bit k
and answers status 0. It answers every `MSG_WR` with `MSG_ACK`, in stream
order. The sender applies `MSG_ACK` in stream order too, so the answer to
a later `SYNC` comes after it: a BAR0 read after the write sees
`MSG_STS` bit 16 + k set if the message was not delivered (status 1 or 2,
or the session ended before the `MSG_ACK`). That includes the read whose own
`SYNC` misses the call deadline or can't be sent: the sender fails its
unanswered messages to that port before the read completes. A sender that is not
connected, or whose link to that port is down, does not send and sets
that bit at once.

### Barrier

A BAR0 read in fabric mode does the `SYNC` round trip only on the
connections that carried a message since their last answered `SYNC` that a
barrier has to cover: every message but `PING`, `RESP`, `SYNC`, `HELLO`,
`HELLO_ACK`, the first `STATE` of a session (sent when the peer becomes
present) and a `STATE` whose `enable` and acceptance number are those of the
last one (only `held` changed), `GRANT` and `MSG_ACK`. Those are not
caused by a guest write on that session (a `GRANT` only offers a faster
path to what the peer may reach anyway; a `MSG_ACK` answers the peer). A
`STATE` that changes `enable` or the acceptance number later counts, and
so do `REVOKE` and `MSG_WR`.

A port that misses a call deadline (`call-timeout-ms`) is not bound again
for a while: 1 s, doubled for every further connection that misses one, up
to 30 s. Several calls that miss it on the same connection count once. The
wait starts over once the port answers a call in time with a `RESP`; a call
that ends because its connection did, or that could not be sent, does not
reset it, nor does it count as a miss. One answer in time is enough: a port
that answers once in every session and then stalls costs a deadline
after every wait of 1 s. Meanwhile the port's `HELLO` is
refused. A `HELLO` with another `instance` than the last one bound ends the
damping at once: the port was restarted. To learn that, the connecting end
goes on connecting (about once a second) but sends its own `HELLO` only
after it has accepted the peer's. In two-node mode `HELLO` has no
`instance`, so a restarted peer waits the damping out; the listening end
meanwhile accepts connections and closes them at once.

## Liveness

An end that has sent nothing for 500 ms sends `PING`. An end that has
received nothing for 2 seconds closes the connection and reports the peer as
gone. A request that gets no answer in that time also closes the connection. An end whose
request fails (no answer, or not sent) takes its link to that peer down at
once, not only when the connection has ended.

A connection attempt gives up after 200 ms if the listener's backlog is full
(a stopped process accepts nothing), and is repeated. In two-node mode the
connecting end also waits 100 ms after a connection that ended before its
`HELLO` was acknowledged. The listening end does not depend on that: while
it damps its peer and closes connections at once, it pauses 5 ms before
each accept after a few closes in quick succession.
