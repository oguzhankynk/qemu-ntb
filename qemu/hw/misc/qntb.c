/*
 * qntb: virtual PCIe NTB device (docs/SPEC.md v0.3), QEMU-internal version.
 *
 * Two-node mode: each VM has one qntb function. Two functions form a link
 * over a UNIX stream socket: one side listens (server=on, end A), the other
 * connects (end B). Both ends may also live in one QEMU (loopback).
 *
 * Fabric mode (fabric=<dir>, port=<p>, ports=<N>): N functions, one per
 * port, each sees the other N - 1 as peers, like the ports of an NTB
 * switch. Port p listens on <dir>/port<p>.sock, connects to every lower
 * port and accepts the higher ones; a connection names its peer with its
 * first message (HELLO v3). Other PCI device ID, VERSION 0.4,
 * FEATURES.FABRIC, per-peer registers from 0x800 up. Each outbound window
 * reaches one fixed peer, and each peer has its own inbound slots (see
 * qntb_out_kind() and the OUT_MW/IN_MW registers).
 *
 * Objects: QntbState holds what is device-wide (BAR0 registers, local
 * doorbells and spads, inbound windows, DMA, MSI-X). A QntbPeer is another
 * port: link state, what it told us, the fast-MW windows onto it; it lives
 * as long as the device. A QntbConn is one socket to it: replaced on every
 * reconnect, and events of a replaced connection are ignored. A two-node
 * device has exactly one peer.
 *
 * Threads and locking
 *   - vCPU threads run the BAR handlers under the BQL.
 *   - link threads make connections (connect or accept) and read them.
 *     Per connection, an rx thread reads messages and queues them for the
 *     apply thread; it stops reading only when too much of that connection
 *     is queued. Fabric mode reads each accepted connection on a thread of
 *     its own.
 *   - apply thread: applies queued messages, in order per connection. It
 *     needs no BQL: device state is under s->lock, guest RAM is accessed
 *     directly, and interrupts are handed to a bottom half in the main
 *     loop. It never waits for a peer.
 *   - tx thread, one per connection: the only writer to the socket that
 *     may block. Everyone else queues messages (qntb_send), so no thread
 *     blocks in sendmsg() while holding s->lock or the BQL. A peer that
 *     stops reading is dropped after a timeout or when too much is queued.
 *     It also sends a keepalive when nothing went out for QNTB_PING_MS.
 *   - dma threads, one per DMA channel: each runs its channel, also without
 *     the BQL. A chunk that waits for a stalled peer holds up only its own
 *     channel. Between channels there is no order (SPEC §9).
 * Because nothing on the receive side needs the BQL, a vCPU may wait for
 * the peer while holding it: two QEMUs cannot deadlock on each other. A
 * wait ends after QNTB_CALL_TIMEOUT_MS without a sign of life from the
 * peer, and the link then counts as lost (SPEC Annex A). A call made with
 * the BQL held (vCPU, main loop) also ends call-timeout-ms after it started,
 * whatever the peer's keepalives say. N stalled peers hold a BAR access at
 * most N + 1 times that long, a 64-bit PEER_SPAD read (two calls) once more
 * (SPEC Annex A).
 *
 * Barrier rule (SPEC §4): every BAR0 read first does a SYNC round trip with
 * the peer. When the reply arrives, the peer has applied everything this
 * end sent before, and this end has applied everything the peer sent before
 * the reply. Fabric mode does the round trip only with the peers that were
 * sent a state-changing message since the last one (qntb_sync); the
 * session setup does not count (qntb_send_state).
 *
 * Lock order: resp_lock, then tx_lock, then fast_lock; s->lock, then
 * tx_lock; q_lock only with no other lock held (fast_lock inside it).
 * log_lock is innermost of all.
 *
 * Log lines: QEMU's error-report functions use a location stack that the
 * main thread changes (while it creates devices, for example), so only the
 * main loop calls them. Every other thread queues its lines (qntb_log) and
 * a bottom half prints them.
 *
 * Fast MW path (fast-mw=on, KVM only): when the target end opens a window
 * onto shared RAM, it sends the sender the RAM's file descriptor (GRANT).
 * The sender maps that part of the file over its own MW BAR, so guest
 * stores go straight into the peer's memory. Closing goes the other way: a
 * REVOKE makes the sender's rx thread replace the mapping (mmap MAP_FIXED,
 * no BQL needed; KVM drops its translations before mmap returns). REVOKE
 * travels ahead of the target's next SYNC, so the barrier read that makes a
 * close take effect (SPEC §7.2) returns only after the mapping is gone.
 * The sender also unmaps at once when it drops the link itself and while
 * its rx thread is blocked (it could not see a REVOKE then); fast_lock is
 * the innermost lock so that any thread can do that. While a window is
 * mapped, posted messages to the peer wait for a SYNC, to stay in order
 * with direct stores (SPEC §13.1).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/bitops.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu/range.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/queue.h"
#include "qemu/rcu.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "hw/core/qdev-properties.h"
#include "migration/blocker.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/kvm.h"
#include "system/system.h"
#include "qemu/memfd.h"
#include "qom/object.h"
#include "crypto/random.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <poll.h>

#include "qntb_hw.h"

#define TYPE_QNTB "qntb"
OBJECT_DECLARE_SIMPLE_TYPE(QntbState, QNTB)

#define QNTB_MAX_SPADS      128
#define QNTB_MAX_MWS        2
#define QNTB_MAX_DMA_CHANS  8
#define QNTB_DMA_CHUNK      (64 * KiB)      /* SPEC §9.4 */
#define QNTB_DMA_MAX_LEN    (16 * MiB)
#define QNTB_DESC_SIZE      32
#define QNTB_LINK_DWELL_MS  100             /* SPEC §6.1 */
#define QNTB_CALL_TIMEOUT_MS 2000           /* peer silent: connection lost */
/* call-timeout-ms: fabric default; two-node: 0 (none), as before it existed */
#define QNTB_CALL_DEADLINE_MS 2500
#define QNTB_CALL_DEADLINE_MAX 60000
#define QNTB_LOG_MAX        256             /* log lines queued, then dropped */
#define QNTB_TX_NO_BARRIER  (1u << 31)      /* qntb_conn_send_locked flag */
#define QNTB_PING_MS        500
#define QNTB_CONNECT_MS     200             /* longest a connect() may block */
#define QNTB_MAX_PAYLOAD    (QNTB_DMA_CHUNK + 64)
#define QNTB_TX_LIMIT       (32 * MiB)      /* unsent bytes: peer is stuck */
#define QNTB_RX_LIMIT       (16 * MiB)      /* unapplied bytes: stop reading */
#define QNTB_DMA_FAST_CHUNK (1 * MiB)       /* DMA chunk through a mapping */
#define QNTB_DMA_DELAY_MAX_MS 1000  /* x-dma-chunk-delay-ms */
#define QNTB_MAX_RX_FDS     4
#define QNTB_MAX_PORTS      8               /* fabric: ports per fabric */
#define QNTB_MAX_PEERS      (QNTB_MAX_PORTS - 1)
/* outbound windows; fabric: K = 2 (N - 1), a low and a high one per peer */
#define QNTB_MAX_OUT        (2 * QNTB_MAX_PEERS)
/* inbound translation slots: K per peer */
#define QNTB_MAX_SLOTS      (QNTB_MAX_PEERS * QNTB_MAX_OUT)
#define QNTB_UNBOUND_MS     5000            /* fabric: wait for HELLO v3 */
#define QNTB_REFUSED_MS     1000            /* fabric: back off after refusal */
/* after a missed call deadline: re-bind that peer only after this, doubled */
#define QNTB_REBIND_MS      1000
#define QNTB_REBIND_MAX_MS  30000
/* two-node listener while damping: after this many quick closes, pause */
#define QNTB_QUICK_CLOSES   3
#define QNTB_QUICK_MS       50              /* quick: so soon after the last */
#define QNTB_CLOSE_PAUSE_MS 5
#define QNTB_CALL_DEADLINE_MIN 100

/* ---- wire protocol ------------------------------------------------------ */

/*
 * Every message: a header, then `len` payload bytes. Little-endian host
 * byte order (both ends run on the same kind of host).
 */
enum {
    QNTB_MSG_HELLO = 1,     /* QntbHello */
    QNTB_MSG_HELLO_ACK,     /* - */
    QNTB_MSG_STATE,         /* QntbStateMsg: ENABLE and acceptance number */
    QNTB_MSG_SPAD_WR,       /* QntbSpadWr */
    QNTB_MSG_DB_SET,        /* QntbDbSet */
    QNTB_MSG_MW_WR,         /* QntbMwOp + data; acked if id != 0 */
    QNTB_MSG_MW_RD,         /* QntbMwOp -> RESP with data */
    QNTB_MSG_SPAD_RD,       /* QntbSpadRd -> RESP with 4 bytes */
    QNTB_MSG_SYNC,          /* QntbCall -> RESP */
    QNTB_MSG_RESP,          /* QntbResp + data */
    QNTB_MSG_PING,          /* - : after QNTB_PING_MS without a message */
    QNTB_MSG_GRANT,         /* QntbGrant + a file descriptor: map this */
    QNTB_MSG_REVOKE,        /* QntbRevoke: stop using the mapping now */
    QNTB_MSG_MSG_WR,        /* QntbMsgWr: fabric, a message register write */
    QNTB_MSG_MSG_ACK,       /* QntbMsgAck: fabric, its outcome */
    /* internal events, never on the wire */
    QNTB_EV_CONNECTED = 0x100,
    QNTB_EV_DISCONNECTED,
};

#define QNTB_PROTO_VERSION 2
#define QNTB_PROTO_FABRIC  3                /* HELLO v3: QntbHelloV3 */

#define QNTB_HELLO_FAST_MW  (1u << 0)       /* sender can map granted RAM */

typedef struct QEMU_PACKED {
    uint32_t type;
    uint32_t len;
} QntbHdr;

typedef struct QEMU_PACKED {
    uint32_t version;
    uint32_t mw_count;
    uint64_t mw_size[QNTB_MAX_MWS];
    uint32_t spads;
    uint32_t doorbells;
    uint32_t flags;
} QntbHello;

/* Fabric mode: version QNTB_PROTO_FABRIC, then who the sender is. */
typedef struct QEMU_PACKED {
    QntbHello h;
    uint32_t port;
    uint32_t ports;
    uint64_t fabric_id;
    uint32_t msgs;              /* message registers (MSG_COUNT) */
    uint64_t instance;          /* random, new for every device created */
} QntbHelloV3;

/* the shortest HELLO v3 we take: missing fields count as 0 */
#define QNTB_HELLO_V3_MIN_LEN offsetof(QntbHelloV3, msgs)

typedef struct QEMU_PACKED {
    uint32_t enable;
    uint32_t accept;
    uint32_t held;              /* the sender's end is in its hold-off */
} QntbStateMsg;

/* a STATE without held (an older peer) */
#define QNTB_STATE_MIN_LEN offsetof(QntbStateMsg, held)

typedef struct QEMU_PACKED {
    uint32_t accept;
    uint32_t idx;
    uint32_t val;
} QntbSpadWr;

typedef struct QEMU_PACKED {
    uint32_t accept;
    uint32_t pad;
    uint64_t bits;
} QntbDbSet;

/* Requests that expect a reply start with the request id. */
typedef struct QEMU_PACKED {
    uint32_t id;
} QntbCall;

typedef struct QEMU_PACKED {
    uint32_t id;            /* 0: posted, no reply */
    uint32_t accept;
    uint32_t mw;
    uint32_t len;
    uint64_t off;
} QntbMwOp;

typedef struct QEMU_PACKED {
    uint32_t id;
    uint32_t idx;
} QntbSpadRd;

/* bytes [off, off + size) of the attached fd back inbound window @mw */
typedef struct QEMU_PACKED {
    uint32_t mw;
    uint32_t pad;
    uint64_t size;
    uint64_t off;
} QntbGrant;

typedef struct QEMU_PACKED {
    uint32_t mw;
} QntbRevoke;

/* fabric: write @data into inbound message register @idx of the receiver */
typedef struct QEMU_PACKED {
    uint32_t accept;
    uint32_t idx;
    uint32_t data;
} QntbMsgWr;

/* the receiver's answer to a QntbMsgWr */
typedef struct QEMU_PACKED {
    uint32_t idx;
    uint32_t status;            /* QNTB_MSG_ACK_* */
} QntbMsgAck;

enum {
    QNTB_MSG_ACK_OK = 0,        /* stored */
    QNTB_MSG_ACK_FULL = 1,      /* the register still held a message */
    QNTB_MSG_ACK_REFUSED = 2,   /* SPEC §6.4 check failed, no such register */
};

/* code: 0 ok, otherwise the DMA error code the sender should report */
typedef struct QEMU_PACKED {
    uint32_t id;
    uint32_t code;
} QntbResp;

enum {
    QNTB_OK = 0,
    QNTB_DMA_ERR_DESC = 1, QNTB_DMA_ERR_LOCAL = 2, QNTB_DMA_ERR_MW = 3,
    QNTB_DMA_ERR_LINK = 4, QNTB_DMA_ERR_RING = 5, QNTB_DMA_ERR_HEAD = 6,
    QNTB_DMA_ERR_BME = 7, QNTB_DMA_ERR_CONFIG = 8,
};

/* ---- state -------------------------------------------------------------- */

typedef struct QntbPeer QntbPeer;
typedef struct QntbConn QntbConn;

typedef enum {
    QNTB_LOG_INFO,
    QNTB_LOG_WARN,
    QNTB_LOG_ERROR,
} QntbLogLevel;

/* A log line on its way to the main loop (qntb_log). */
typedef struct QntbLogLine {
    QSIMPLEQ_ENTRY(QntbLogLine) next;
    QntbLogLevel level;
    int64_t ms;                 /* when it was queued (qntb_now_ms) */
    char *text;
} QntbLogLine;

typedef struct QntbMsg {
    QSIMPLEQ_ENTRY(QntbMsg) next;
    uint32_t type;
    uint32_t len;
    QntbConn *c;            /* connection it arrived on (events too), a ref */
    uint8_t data[];
} QntbMsg;

/* An outgoing message: header and payload, ready for the socket. */
typedef struct QntbTx {
    QSIMPLEQ_ENTRY(QntbTx) next;
    int fd;                 /* passed with the message, -1: none */
    size_t len;
    uint8_t data[];
} QntbTx;

typedef struct QntbWaiter {
    QLIST_ENTRY(QntbWaiter) next;
    uint32_t id;
    uint32_t conn;          /* connection the request went out on */
    bool done;
    bool answered;          /* done by a RESP, not by the connection's end */
    uint32_t code;
    void *buf;
    uint32_t len;
} QntbWaiter;

typedef struct {
    uint64_t xlat_addr;
    uint64_t xlat_size;
    bool enabled;
    bool err;
} QntbMw;

typedef struct QEMU_PACKED {
    uint64_t src;
    uint64_t dst;
    uint32_t len;
    uint16_t flags;
    uint8_t src_mw;
    uint8_t dst_mw;
    uint32_t status;
    uint32_t rsvd;
} QntbDesc;

#define DESC_IRQ    (1u << 0)
#define DESC_SRC_MW (1u << 1)
#define DESC_DST_MW (1u << 2)

typedef struct QntbDmaChan {
    QntbState *s;
    /* the channel's dma thread, its bounce buffer, and what wakes it */
    QemuThread thread;
    uint8_t *buf;
    QemuCond work;              /* the channel may run, or stopping */
    /* under s->lock; only the dma thread writes cur and starts chunks */
    uint64_t ring_base;
    uint32_t ring_size;
    bool enabled;
    uint32_t head;
    uint32_t tail;
    bool err;
    uint32_t err_info;
    bool busy;              /* cur holds a descriptor in progress */
    QntbDesc cur;           /* read once from the ring (SPEC §9.4) */
    uint32_t done;          /* bytes of cur already copied */
    bool inflight;          /* the dma thread works on a chunk unlocked */
    QntbConn *inflight_conn;    /* that chunk's call is on this one, or NULL */
    uint32_t inflight_gen;  /* gen when that chunk started */
    uint32_t gen;           /* bumped on stop, reset, error: abandon it */
} QntbDmaChan;

/*
 * An MW BAR. Two-node mode: BAR2 is window 0 and BAR4 window 1. Fabric
 * mode: BAR2 holds the low windows, BAR4 the high ones (section "windows").
 */
typedef struct QntbMwBar {
    QntbState *s;
    unsigned idx;               /* 0: BAR2, 1: BAR4 */
    MemoryRegion mr;
} QntbMwBar;

/*
 * Sender side of the fast path for one outbound window. va is a fixed
 * address range of the window's size; it holds the peer's RAM while mapped,
 * otherwise a private copy of an all-ones file. ram/alias put it over the
 * window in its MW BAR; the alias is enabled ("live") only from the main
 * loop (qntb_fast_bh). The range and the regions belong to the window and
 * live as long as the device; the grant belongs to the connection it came
 * on and ends with it.
 */
typedef struct QntbFastMw {
    uint8_t *va;
    MemoryRegion ram;
    MemoryRegion alias;
    /* under s->lock */
    bool granted;           /* the peer granted fd/off/size */
    uint32_t conn;          /* on this connection (number) */
    int fd;
    uint64_t off, size;
    /* under fast_lock */
    bool mapped;            /* va holds the peer's RAM (atomic reads too) */
    uint64_t mapped_size;
    uint32_t gen;           /* bumped before every unmap (atomic reads) */
    int dma_users;          /* channels copying through va now (atomic) */
    /* main loop only, atomic reads elsewhere */
    bool live;
    uint32_t live_gen;
} QntbFastMw;

/*
 * One connection = one socket to a peer, from accept/connect to close. A
 * new connection is a new object; the old one lives on only while something
 * still holds a reference (refs: the thread that reads it, its tx thread,
 * the peer while it is current, every queued message from it, a call
 * waiting on it). It is freed by the last qntb_conn_put().
 *
 * Each connection has its own rx and tx thread, so a peer that stops
 * reading or writing blocks only its own connection. The apply thread is
 * device-wide: it never waits for a peer, and it applies the messages of
 * each connection in arrival order.
 *
 * Fabric mode: a connection is "unbound" (peer NULL) until a valid HELLO v3
 * names the peer; it is then bound to that peer for good.
 */
struct QntbConn {
    QntbState *s;
    QntbPeer *peer;             /* set once, under lock and tx_lock (atomic) */
    int refs;                   /* atomic */
    uint32_t num;               /* unique, never 0 */
    int fd;                     /* the socket; closed after its tx thread */
    int want_port;              /* fabric: port we connected to, -1: accepted */
    bool bound;                 /* fabric: got a valid HELLO v3 (atomic) */
    bool ended;                 /* its DISCONNECTED was applied (atomic) */
    int64_t start_ms;
    QemuThread tx_thread;
    /* under s->tx_lock */
    bool closed;                /* detached: nothing more is sent */
    QemuCond tx_cond;           /* wakes the tx thread */
    QSIMPLEQ_HEAD(, QntbTx) txq;
    size_t tx_bytes;
    /*
     * State-changing messages sent on this connection: every type but
     * PING, RESP and SYNC, and those sent with QNTB_TX_NO_BARRIER (the
     * session setup, a STATE that changes only held). sync_seq is the value
     * at the last SYNC that was answered; a fabric barrier skips the
     * connection while they are equal.
     */
    uint64_t tx_seq;
    uint64_t sync_seq;
    /* send_lock is held by whoever writes to the socket */
    QemuMutex send_lock;
    int64_t last_rx_ms;         /* last time the peer sent anything */
    int64_t last_tx_ms;         /* last time we sent anything */
    /* in the apply queue (under s->q_lock); q_items counts one being applied */
    size_t q_bytes;
    unsigned q_items;
    /* handshake, under s->lock */
    bool got_hello, got_ack;
    bool charged;               /* a missed deadline on it was damped */
    bool dma_gave_up;           /* qntb_dma_wait dropped it */
    bool hello_sent;            /* our HELLO went out (apply thread only) */
    bool hello_rx;              /* fabric: a HELLO was read (rx thread only) */
    int rx_fds[QNTB_MAX_RX_FDS];    /* received fds, rx thread only */
    unsigned n_rx_fds;
};

/*
 * A peer port: everything that outlives a connection. LINK_GEN, the dwell
 * timer and down_since_ms carry over a reconnect (SPEC §4.1, §6.1). Device
 * state, under s->lock unless noted.
 */
struct QntbPeer {
    QntbState *s;
    unsigned idx;               /* pidx: rank among the other ports */
    uint32_t port;              /* fabric: its port number */
    bool up;
    uint32_t link_gen;
    int64_t down_since_ms;
    QEMUTimer *link_timer;
    /* what we know about the peer */
    bool present, cfg_mismatch;
    uint32_t cfg_diff;          /* QNTB_PEER_CFG_* that differ */
    bool peer_enable;
    bool peer_held;             /* the peer's end is in its hold-off */
    bool held_sent;             /* the held we told the peer last */
    bool state_sent;            /* a STATE went to this session: */
    bool enable_sent;           /*   the enable and */
    uint32_t accept_sent;       /*   accept it carried */
    uint32_t peer_accept;
    bool peer_fast;             /* the peer maps what we grant */
    bool refuse_logged;         /* fabric: an identity refusal was logged */
    /*
     * A call to the peer failed (no answer, or it could not be sent): its
     * link is down until a new session is bound, even if its connection has
     * not ended yet.
     */
    bool call_failed;
    /*
     * Damping (under lock): after a call missed its deadline, the peer is
     * not bound again before rebind_ms (qntb_now_ms). rebind_wait is the
     * last such wait, doubled on every connection that misses a deadline
     * up to QNTB_REBIND_MAX_MS, and reset once the peer answers a call in
     * time (qntb_call_answered). Fabric mode: both belong to the device
     * instance that said HELLO last; another instance starts afresh.
     */
    int64_t rebind_ms;
    uint32_t rebind_wait;       /* atomic reads without the lock */
    uint64_t instance;          /* of the last HELLO v3 bound, 0: unknown */
    bool bad_slot_logged;       /* a window access to a dead slot was logged */
    /* state-lag-ms: peer enable states not applied yet */
    struct { bool enable; int64_t due; } sq[64];
    unsigned sq_head, sq_tail;
    QEMUTimer *state_lag_timer;

    /*
     * Fast MW path (see the top of the file). grant_out: the windows of
     * this peer's session that we granted (target side, index = the
     * peer's outbound window = our slot window), reset when the session
     * ends. The sender side lives in QntbState.fast[], per outbound window.
     */
    bool grant_out[QNTB_MAX_OUT];   /* under lock */

    /*
     * Message registers: MSG_WRs to this peer from outbound register k on
     * the current session that wait for their MSG_ACK (under lock). If the
     * session ends first, they count as not delivered.
     */
    uint32_t msg_pend[QNTB_MSG_REGS];
    /* under fast_lock */
    bool fast_dead;             /* the current connection is being dropped */
    unsigned fast_hold;         /* its rx thread is blocked: can't see REVOKE */

    /*
     * The connection to send on, NULL if none; it holds a reference.
     * Changed under s->tx_lock; readers without it only test it for NULL.
     * conn_num (under lock) is the number of the connection whose session
     * is current, set when it is bound (two-node: its CONNECTED event is
     * applied; fabric: its HELLO v3); it stays after the connection ends.
     * Messages and events of any other connection are stale.
     */
    QntbConn *conn;
    uint32_t conn_num;
};

/* Fabric: a thread that reads one accepted connection. */
typedef struct QntbAccepted {
    QLIST_ENTRY(QntbAccepted) next;
    QntbConn *c;
    QemuThread thread;
    bool done;                  /* atomic: the thread can be joined */
} QntbAccepted;

/* A thread that makes connections: two-node link, fabric connect/listen. */
typedef struct QntbLinker {
    QntbState *s;
    int port;                   /* fabric: port to connect to, -1: listen */
    QemuThread thread;
} QntbLinker;

struct QntbState {
    PCIDevice parent_obj;

    /* properties */
    char *sock_path;
    bool server;
    char *fabric_dir;
    uint32_t port;
    uint32_t ports;
    uint64_t fabric_id;
    uint32_t mw_count;
    uint64_t mw_size[QNTB_MAX_MWS];
    uint32_t spads;
    uint32_t doorbells;
    uint32_t db_vectors;
    uint32_t msix_spare;
    uint32_t dma_channels;
    bool msi_fwd;
    bool fast_mw;
    bool msg;                   /* fabric: message registers (msg=on) */
    int32_t call_timeout_prop;  /* call-timeout-ms, -1: the mode's default */
    uint32_t call_timeout_ms;   /* deadline of every call, 0: none */
    uint32_t posted_mask;       /* pidx bits: a posted message went out */

    bool fabric;                /* fabric mode: fabric= is set */
    char *fab_sock;             /* fabric: <dir>/port<p>.sock */
    int lock_fd;                /* fabric: holds the flock on port<p>.lock */
    uint64_t instance;          /* fabric: HELLO v3 instance, never 0 */

    MemoryRegion bar0;
    MemoryRegion bar1;
    QntbMwBar mwbar[QNTB_MAX_MWS];
    /*
     * Windows. n_out outbound windows (two-node: mw_count; fabric: K), and
     * per peer n_out inbound slots: slot (pidx, w) is mw[pidx * n_out + w].
     */
    unsigned n_out;
    unsigned nvec;
    Error *migration_blocker;

    /* device state, under lock */
    QemuMutex lock;
    uint32_t dev_status;
    uint32_t link_ctrl;
    uint32_t event_status;
    uint32_t event_mask;
    uint64_t db_status;
    uint64_t db_mask;
    uint32_t spad[QNTB_MAX_SPADS];
    QntbMw mw[QNTB_MAX_SLOTS];
    QntbDmaChan dma[QNTB_MAX_DMA_CHANS];
    uint32_t accept;            /* our acceptance number (SPEC §13.7) */
    /* fabric registers */
    uint32_t peer_sel;
    uint32_t peer_link_chg;     /* W1C, bit = pidx */
    uint32_t peer_drop_mask;    /* W1C, bit = pidx */
    bool any_up;                /* LINK_STATUS.UP: some peer is up */
    uint32_t any_up_gen;        /* LINK_GEN: changes of any_up */
    /* message registers (fabric, msg=on: msg_count = QNTB_MSG_REGS) */
    uint32_t msg_count;
    uint32_t msg_sts;
    uint32_t msg_mask;
    uint32_t msg_in_data[QNTB_MSG_REGS];
    uint32_t msg_in_src[QNTB_MSG_REGS];
    uint32_t msg_out_dst[QNTB_MSG_REGS];
    uint32_t msg_out_data[QNTB_MSG_REGS];
    bool refuse_logged;         /* a refusal without a valid port was logged */
    /*
     * Test knobs for harsher link timing (all off by default):
     * link-dwell-ms: hold-off after a link drop (SPEC §6.1 says 100).
     * event-lag-ms: raise link events this much later; LINK_STATUS
     *   changes at once (interrupt latency).
     * state-lag-ms: apply the peer's enable state this much later (the two
     *   ends disagree on the link for that long).
     */
    uint32_t link_dwell_ms, event_lag_ms, state_lag_ms;
    bool drop_link_down;    /* never raise LINK_DOWN (a missed down) */
    /*
     * x-mute-calls (test only): while the file at this path exists, SYNC,
     * SPAD_RD, MW_RD, acked MW_WR and MSG_WR requests get no reply (and
     * the MW and MSG ones are not applied); everything else, keepalives
     * included, goes on. Shows that call-timeout-ms ends a vCPU's or a DMA
     * chunk's wait.
     */
    char *mute_path;
    /*
     * x-dma-no-deadline (test only): a DMA chunk's MW_WR call has no
     * deadline, so only the bound of qntb_dma_wait() ends a wait for it.
     */
    bool dma_no_deadline;
    /*
     * x-dma-chunk-delay-ms (test only): every DMA chunk rests that long
     * before it writes, so that a missing wait for it can be seen.
     */
    uint32_t dma_chunk_delay_ms;
    QEMUTimer *evt_lag_timer;
    uint32_t evt_lag_bits;      /* lagged LINK_UP/LINK_DOWN not raised yet */
    int64_t evt_lag_due[2];     /* when each is due: [0] up, [1] down */

    /* the peer ports: two-node mode has exactly one, fabric mode N - 1 */
    QntbPeer peers[QNTB_MAX_PEERS];
    unsigned n_peers;

    /* fast MW path (see the top of the file) */
    bool fast_local;            /* we map what the peer grants */
    QntbFastMw fast[QNTB_MAX_OUT];  /* per outbound window */
    int ff_fd;                  /* all-ones file behind unmapped windows */
    uint64_t ff_size;
    QEMUBH *fast_bh;
    /*
     * fast_lock is the innermost lock: it may be taken with any other held.
     * So any thread that decides to drop the link can unmap at once.
     */
    QemuMutex fast_lock;

    /* interrupts: vectors to send, drained by irq_bh under lock */
    uint64_t irq_pending[2];
    QEMUBH *irq_bh;

    /*
     * Connections. tx_lock protects every peer's conn pointer and each
     * connection's closed flag and outgoing queue; it is never held across
     * a blocking call.
     */
    QemuMutex tx_lock;
    uint32_t conn_seq;          /* last connection number handed out */
    int listen_fd;
    bool stopping;              /* set under tx_lock; else use qatomic */
    QntbLinker linkers[QNTB_MAX_PORTS];
    unsigned n_linkers;
    QemuThread apply_thread;
    bool threads_started;

    /* message queue from the rx threads to the apply thread */
    QemuMutex q_lock;
    QemuCond q_cond;
    QSIMPLEQ_HEAD(, QntbMsg) queue;

    /* replies: waiters carry the number of the connection they wait on */
    QemuMutex resp_lock;
    QemuCond resp_cond;
    QLIST_HEAD(, QntbWaiter) waiters;
    uint32_t next_id;

    QemuCond dma_cond;          /* a DMA chunk is over (qntb_dma_wait) */

    /* log lines for the main loop, printed by log_bh */
    QemuMutex log_lock;
    QSIMPLEQ_HEAD(, QntbLogLine) log_q;
    unsigned log_n;             /* lines in log_q, at most QNTB_LOG_MAX */
    unsigned log_dropped;       /* lines not queued since the last print */
    QEMUBH *log_bh;
    Notifier log_exit;          /* prints what is left when QEMU exits */
};

/* ---- helpers ------------------------------------------------------------ */

static uint64_t qntb_db_valid(QntbState *s)
{
    return s->doorbells >= 64 ? ~0ULL : (1ULL << s->doorbells) - 1;
}

static uint32_t qntb_n_spare(QntbState *s)
{
    return s->msi_fwd ? s->msix_spare : 0;
}

static uint32_t qntb_xlat_align(QntbState *s, unsigned i)
{
    return i == s->mw_count - 1 ? 1 * MiB : 4 * KiB;
}

/*
 * Windows. There are n_out outbound windows. Two-node mode: window o is MW
 * o (BAR2, BAR4) and reaches the one peer, in its slot o. Fabric mode with
 * N ports, K = 2 (N - 1) windows: a low window o < N - 1 reaches pidx o, a
 * high window o >= N - 1 reaches pidx K - 1 - o. Low windows are mw0-size
 * (XLAT_ALIGN 4 KiB) and sit in BAR2, high windows mw1-size (1 MiB) in
 * BAR4, each at (o mod (N - 1)) * size. At the target, window o lands in
 * slot (the sender's pidx there, o): the window index is the same at both
 * ends, so MW_WR, MW_RD, GRANT and REVOKE carry o.
 */
static unsigned qntb_out_kind(QntbState *s, unsigned o)
{
    return s->fabric ? o >= s->n_peers : o;     /* mw_size[] and mwbar[] */
}

static uint64_t qntb_out_size(QntbState *s, unsigned o)
{
    return s->mw_size[qntb_out_kind(s, o)];
}

/* offset of window @o in its BAR */
static uint64_t qntb_out_offset(QntbState *s, unsigned o)
{
    return s->fabric ? (o % s->n_peers) * qntb_out_size(s, o) : 0;
}

static unsigned qntb_out_pidx(QntbState *s, unsigned o)
{
    return !s->fabric ? 0 : o < s->n_peers ? o : s->n_out - 1 - o;
}

static QntbPeer *qntb_out_peer(QntbState *s, unsigned o)
{
    return &s->peers[qntb_out_pidx(s, o)];
}

/* XLAT_ALIGN of inbound slot window @w (the sender's window w) */
static uint32_t qntb_slot_align(QntbState *s, unsigned w)
{
    if (s->fabric) {
        return qntb_out_kind(s, w) ? 1 * MiB : 4 * KiB;
    }
    return qntb_xlat_align(s, w);
}

/*
 * Is slot (@p, @w) live, i.e. does window w of peer @p reach us? Fabric
 * mode: its target pidx at p must be our pidx at p. Other slots can be
 * programmed but never receive anything.
 */
static bool qntb_slot_live(QntbState *s, QntbPeer *p, unsigned w)
{
    unsigned target, me;

    if (!s->fabric) {
        return true;
    }
    target = w < s->n_peers ? w : s->n_out - 1 - w;
    me = s->port < p->port ? s->port : s->port - 1;
    return target == me;
}

static QntbMw *qntb_slot(QntbState *s, QntbPeer *p, unsigned w)
{
    return &s->mw[p->idx * s->n_out + w];
}

static bool qntb_bme(QntbState *s)
{
    return pci_get_word(PCI_DEVICE(s)->config + PCI_COMMAND) &
           PCI_COMMAND_MASTER;
}

static int64_t qntb_now_ms(void)
{
    return qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
}

/*
 * Copy between @buf and guest RAM at bus address @addr. Only RAM counts
 * (SPEC §7.3); MMIO, including the device's own BARs, is refused, and so
 * are writes to read-only memory. Runs without the BQL. Returns false if
 * any part is refused (an earlier part may already be written).
 *
 * memory_region_find() is used rather than address_space_translate()
 * because it reports read-only aliases (e.g. the PAM-protected BIOS area),
 * and because the bus-master alias is disabled while BME = 0, which refuses
 * every access then. Accesses through a guest IOMMU are refused (SPEC §12).
 */
static bool qntb_ram_rw(QntbState *s, uint64_t addr, void *buf, uint64_t len,
                        bool is_write)
{
    MemoryRegion *root = pci_get_address_space(PCI_DEVICE(s))->root;
    uint8_t *p = buf;

    if (addr + len < addr) {
        return false;
    }
    while (len) {
        MemoryRegionSection sec = memory_region_find(root, addr, len);
        uint64_t l = sec.mr ? MIN(len, int128_get64(sec.size)) : 0;
        /*
         * A qntb's own memory (the RAM behind a fast MW) is a BAR: refused
         * like all MMIO (SPEC §9.4), and never forwarded to a further peer.
         */
        bool ok = l && memory_region_is_ram(sec.mr) &&
                  !memory_region_is_ram_device(sec.mr) &&
                  !object_dynamic_cast(memory_region_owner(sec.mr),
                                       TYPE_QNTB) &&
                  !(is_write && (sec.readonly || sec.mr->readonly));
        uint8_t *ram;

        if (!ok) {
            if (sec.mr) {
                memory_region_unref(sec.mr);
            }
            return false;
        }
        ram = (uint8_t *)memory_region_get_ram_ptr(sec.mr) +
              sec.offset_within_region;
        if (is_write) {
            /* aligned 4/8-byte stores are single-copy atomic (SPEC §7.3) */
            if (l == 4 && !((uintptr_t)ram & 3)) {
                qatomic_set((uint32_t *)ram, ldl_he_p(p));
            } else if (l == 8 && !((uintptr_t)ram & 7)) {
                qatomic_set((uint64_t *)ram, ldq_he_p(p));
            } else {
                memcpy(ram, p, l);
            }
            memory_region_set_dirty(sec.mr, sec.offset_within_region, l);
        } else if (l == 4 && !((uintptr_t)ram & 3)) {
            stl_he_p(p, qatomic_read((uint32_t *)ram));
        } else if (l == 8 && !((uintptr_t)ram & 7)) {
            stq_he_p(p, qatomic_read((uint64_t *)ram));
        } else {
            memcpy(p, ram, l);
        }
        memory_region_unref(sec.mr);
        addr += l;
        p += l;
        len -= l;
    }
    return true;
}

/* ---- logging ------------------------------------------------------------ */

/*
 * Any thread, any lock held: queue a line for the main loop. At most
 * QNTB_LOG_MAX lines wait (the main loop may wait for a vCPU that holds the
 * BQL); more are counted and the count is printed.
 */
static void G_GNUC_PRINTF(3, 4) qntb_log(QntbState *s, QntbLogLevel level,
                                         const char *fmt, ...)
{
    QntbLogLine *l;
    va_list ap;

    qemu_mutex_lock(&s->log_lock);
    if (s->log_n >= QNTB_LOG_MAX) {
        s->log_dropped++;
        qemu_mutex_unlock(&s->log_lock);
        return;
    }
    s->log_n++;
    qemu_mutex_unlock(&s->log_lock);

    l = g_new(QntbLogLine, 1);
    va_start(ap, fmt);
    l->text = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    l->level = level;
    l->ms = qntb_now_ms();
    qemu_mutex_lock(&s->log_lock);
    QSIMPLEQ_INSERT_TAIL(&s->log_q, l, next);
    qemu_mutex_unlock(&s->log_lock);
    qemu_bh_schedule(s->log_bh);
}

/*
 * Main loop: print the queued lines, in the order they were queued. A line
 * printed late says when it happened (-msg timestamp=on shows the print).
 */
static void qntb_log_bh(void *opaque)
{
    QntbState *s = opaque;
    QSIMPLEQ_HEAD(, QntbLogLine) q = QSIMPLEQ_HEAD_INITIALIZER(q);
    QntbLogLine *l;
    unsigned dropped;
    int64_t now = qntb_now_ms();

    qemu_mutex_lock(&s->log_lock);
    QSIMPLEQ_CONCAT(&q, &s->log_q);
    s->log_n = 0;
    dropped = s->log_dropped;
    s->log_dropped = 0;
    qemu_mutex_unlock(&s->log_lock);
    while ((l = QSIMPLEQ_FIRST(&q))) {
        g_autofree char *late = now - l->ms >= 100 ?
            g_strdup_printf(" (%" PRId64 " ms ago)", now - l->ms) : NULL;

        QSIMPLEQ_REMOVE_HEAD(&q, next);
        switch (l->level) {
        case QNTB_LOG_INFO:
            info_report("%s%s", l->text, late ?: "");
            break;
        case QNTB_LOG_WARN:
            warn_report("%s%s", l->text, late ?: "");
            break;
        default:
            error_report("%s%s", l->text, late ?: "");
            break;
        }
        g_free(l->text);
        g_free(l);
    }
    if (dropped) {
        warn_report("qntb: %u log lines dropped (more than %d waiting)",
                    dropped, QNTB_LOG_MAX);
    }
}

/* QEMU exits without unrealizing the device: print what is still queued. */
static void qntb_log_exit(Notifier *n, void *data)
{
    qntb_log_bh(container_of(n, QntbState, log_exit));
}

/* ---- interrupts --------------------------------------------------------- */

/* Under lock. The bottom half sends the message in the main loop. */
static void qntb_trigger(QntbState *s, unsigned vec)
{
    if (vec >= s->nvec) {
        return;
    }
    s->irq_pending[vec / 64] |= 1ULL << (vec % 64);
    qemu_bh_schedule(s->irq_bh);
}

static void qntb_irq_bh(void *opaque)
{
    QntbState *s = opaque;
    PCIDevice *pd = PCI_DEVICE(s);
    uint64_t pend[2];

    qemu_mutex_lock(&s->lock);
    pend[0] = s->irq_pending[0];
    pend[1] = s->irq_pending[1];
    s->irq_pending[0] = s->irq_pending[1] = 0;
    qemu_mutex_unlock(&s->lock);

    /* Data written before the trigger must be visible first (SPEC §13). */
    smp_mb();
    for (unsigned v = 0; v < s->nvec; v++) {
        if ((pend[v / 64] >> (v % 64)) & 1 && msix_enabled(pd)) {
            msix_notify(pd, v);     /* masking and PBA per PCI rules */
        }
    }
}

/* EVENT_STATUS bits that exist: fabric mode adds MSG */
static uint32_t qntb_evt_all(QntbState *s)
{
    return s->fabric ? QNTB_EVT_ALL_FABRIC : QNTB_EVT_ALL;
}

static void qntb_raise_event(QntbState *s, uint32_t bits)
{
    uint32_t before = s->event_status & ~s->event_mask;

    s->event_status |= bits & qntb_evt_all(s);
    if ((s->event_status & ~s->event_mask) & ~before) {
        qntb_trigger(s, QNTB_VEC_EVENT);
    }
}

/* At most one message per vector for the doorbell bits in @fire. */
static void qntb_fire_db(QntbState *s, uint64_t fire)
{
    uint32_t hit = 0;

    for (unsigned i = 0; i < 64; i++) {
        if (fire & (1ULL << i)) {
            hit |= 1u << (i % s->db_vectors);
        }
    }
    for (unsigned v = 0; v < s->db_vectors; v++) {
        if (hit & (1u << v)) {
            qntb_trigger(s, QNTB_VEC_DB_FIRST + v);
        }
    }
}

static void qntb_db_set_bits(QntbState *s, uint64_t bits)
{
    uint64_t newly;

    bits &= qntb_db_valid(s);
    newly = bits & ~s->db_status;
    s->db_status |= bits;
    qntb_fire_db(s, newly & ~s->db_mask);
}

static void qntb_db_mask_clear(QntbState *s, uint64_t bits)
{
    uint64_t unmasked;

    bits &= qntb_db_valid(s);
    unmasked = bits & s->db_mask;
    s->db_mask &= ~bits;
    qntb_fire_db(s, unmasked & s->db_status);    /* SPEC §5.1 resend rule */
}

/* ---- connections and sending -------------------------------------------- */

static QntbPeer *qntb_peer0(QntbState *s)
{
    return &s->peers[0];
}

static void qntb_tx_free(QntbTx *t)
{
    if (t->fd >= 0) {
        close(t->fd);
    }
    g_free(t);
}

static QntbConn *qntb_conn_ref(QntbConn *c)
{
    qatomic_inc(&c->refs);
    return c;
}

static void qntb_conn_put(QntbConn *c)
{
    QntbTx *t;

    if (!c || qatomic_fetch_dec(&c->refs) != 1) {
        return;
    }
    while ((t = QSIMPLEQ_FIRST(&c->txq))) {
        QSIMPLEQ_REMOVE_HEAD(&c->txq, next);
        qntb_tx_free(t);
    }
    qemu_mutex_destroy(&c->send_lock);
    qemu_cond_destroy(&c->tx_cond);
    g_free(c);
}

static bool qntb_connected(QntbPeer *p)
{
    return qatomic_read(&p->conn) != NULL;
}

static void qntb_fast_kill(QntbPeer *p);
static bool qntb_conn_current(QntbConn *c);
static void qntb_update_link(QntbPeer *p);
static void qntb_peer_dropped(QntbPeer *p);
static void qntb_msg_peer_down(QntbPeer *p);
static void qntb_msg_peer_lost(QntbPeer *p);

/*
 * Drop connection @c, unless it has ended already: its rx thread sees EOF
 * and cleans up. Never blocks. The fast windows are unmapped first (the
 * peer may reuse its memory once it sees us go), and only if @c is the
 * peer's current connection: they belong to it. Under tx_lock, so the fd
 * is not closed under us.
 */
static void qntb_conn_drop_locked(QntbConn *c)
{
    if (c->closed) {
        return;
    }
    if (c->peer && c->peer->conn == c) {
        qntb_fast_kill(c->peer);
    }
    shutdown(c->fd, SHUT_RDWR);
}

static void qntb_conn_drop(QntbConn *c)
{
    qemu_mutex_lock(&c->s->tx_lock);
    qntb_conn_drop_locked(c);
    qemu_mutex_unlock(&c->s->tx_lock);
}

/*
 * Queue one message on connection @c; caller holds tx_lock. Every message
 * sent goes through here. Never blocks on the socket, so it may be called
 * with s->lock or the BQL held. Messages go out in the order they were
 * queued. A copy of @pass_fd (-1: none) goes with the message. Returns the
 * connection number, 0 if the message was dropped (@c is gone).
 * QNTB_TX_NO_BARRIER in @type: no guest write of ours caused the message,
 * so no barrier has to cover it and it does not count in tx_seq (session
 * setup, see qntb_send_state). Its place in the stream is the same.
 */
static uint32_t qntb_conn_send_locked(QntbConn *c, uint32_t type,
                                      const void *a, size_t alen,
                                      const void *b, size_t blen, int pass_fd)
{
    bool barrier = !(type & QNTB_TX_NO_BARRIER);
    QntbHdr h = { .type = type & ~QNTB_TX_NO_BARRIER, .len = alen + blen };
    size_t total = sizeof(h) + alen + blen, sent = 0;
    QntbTx *t;

    if (c->closed) {
        return 0;
    }
    type = h.type;
    if (barrier && type != QNTB_MSG_PING && type != QNTB_MSG_RESP &&
        type != QNTB_MSG_SYNC) {
        c->tx_seq++;
    }

    /*
     * Fast path: nothing queued and the tx thread idle, so sending now keeps
     * the order. MSG_DONTWAIT: never block here; what does not fit is queued.
     * Messages with a file descriptor always go through the tx thread.
     */
    if (pass_fd < 0 && QSIMPLEQ_EMPTY(&c->txq) &&
        qemu_mutex_trylock(&c->send_lock) == 0) {
        struct iovec iov[3] = {
            { &h, sizeof(h) }, { (void *)a, alen }, { (void *)b, blen },
        };
        struct msghdr m = { .msg_iov = iov, .msg_iovlen = 3 };
        ssize_t n;

        do {
            n = sendmsg(c->fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        qemu_mutex_unlock(&c->send_lock);
        if (n > 0) {
            qatomic_set(&c->last_tx_ms, qntb_now_ms());
        }
        if (n == (ssize_t)total) {
            return c->num;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            qntb_conn_drop_locked(c);
            return 0;
        }
        sent = n > 0 ? n : 0;
    }

    if (c->tx_bytes + total > QNTB_TX_LIMIT) {
        /* the peer has stopped reading: give up on it (SPEC Annex A) */
        qntb_log(c->s, QNTB_LOG_ERROR,
                 "qntb: peer is not reading, dropping the link");
        qntb_conn_drop_locked(c);
        return 0;
    }

    /* queue the part not sent yet */
    t = g_malloc(sizeof(*t) + total);
    t->fd = -1;
    if (pass_fd >= 0) {
        t->fd = fcntl(pass_fd, F_DUPFD_CLOEXEC, 0);
        if (t->fd < 0) {
            g_free(t);
            return 0;
        }
    }
    memcpy(t->data, &h, sizeof(h));
    if (alen) {
        memcpy(t->data + sizeof(h), a, alen);
    }
    if (blen) {
        memcpy(t->data + sizeof(h) + alen, b, blen);
    }
    if (sent) {
        memmove(t->data, t->data + sent, total - sent);
    }
    t->len = total - sent;
    if (QSIMPLEQ_EMPTY(&c->txq)) {
        qemu_cond_signal(&c->tx_cond);      /* otherwise it is still busy */
    }
    QSIMPLEQ_INSERT_TAIL(&c->txq, t, next);
    c->tx_bytes += t->len;
    return c->num;
}

static uint32_t qntb_conn_send(QntbConn *c, uint32_t type, const void *a,
                               size_t alen, const void *b, size_t blen)
{
    uint32_t num;

    qemu_mutex_lock(&c->s->tx_lock);
    num = qntb_conn_send_locked(c, type, a, alen, b, blen, -1);
    qemu_mutex_unlock(&c->s->tx_lock);
    return num;
}

/*
 * Send on the peer's current connection, if any. Returns the connection
 * the message was queued on, 0 if there is none (the message is dropped).
 */
static uint32_t qntb_send_fd(QntbPeer *p, uint32_t type, const void *a,
                             size_t alen, const void *b, size_t blen,
                             int pass_fd)
{
    QntbState *s = p->s;
    uint32_t num = 0;

    qemu_mutex_lock(&s->tx_lock);
    if (p->conn) {
        num = qntb_conn_send_locked(p->conn, type, a, alen, b, blen, pass_fd);
    }
    qemu_mutex_unlock(&s->tx_lock);
    return num;
}

static uint32_t qntb_send(QntbPeer *p, uint32_t type, const void *a,
                          size_t alen, const void *b, size_t blen)
{
    return qntb_send_fd(p, type, a, alen, b, blen, -1);
}

#define QNTB_TX_BATCH 64

/* @pass_fd (-1: none) goes with the first byte. */
static bool qntb_writev_full(int fd, struct iovec *iov, int cnt, int pass_fd)
{
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = cnt };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } ctl;

    if (pass_fd >= 0) {
        struct cmsghdr *c;

        memset(&ctl, 0, sizeof(ctl));
        m.msg_control = ctl.buf;
        m.msg_controllen = sizeof(ctl.buf);
        c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
    }
    while (m.msg_iovlen) {
        ssize_t n = sendmsg(fd, &m, MSG_NOSIGNAL);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;       /* includes the SO_SNDTIMEO timeout */
        }
        m.msg_control = NULL;   /* the fd went with the first byte */
        m.msg_controllen = 0;
        while (m.msg_iovlen && (size_t)n >= m.msg_iov->iov_len) {
            n -= m.msg_iov->iov_len;
            m.msg_iov++;
            m.msg_iovlen--;
        }
        if (m.msg_iovlen) {
            m.msg_iov->iov_base = (uint8_t *)m.msg_iov->iov_base + n;
            m.msg_iov->iov_len -= n;
        }
    }
    return true;
}

/*
 * One per connection: sends whatever is queued, up to QNTB_TX_BATCH
 * messages per sendmsg(), and a keepalive PING whenever nothing went out
 * for QNTB_PING_MS (also while the rx thread is busy reading a flood from
 * the peer). Holds a reference; ends when the connection is detached. A
 * write that fails or times out (SO_SNDTIMEO) drops the connection.
 */
static void *qntb_tx_thread(void *opaque)
{
    QntbConn *c = opaque;
    QntbState *s = c->s;
    QntbTx *batch[QNTB_TX_BATCH];
    struct iovec iov[QNTB_TX_BATCH];

    qemu_mutex_lock(&s->tx_lock);
    for (;;) {
        bool ok;
        int n = 0;

        while (!s->stopping && !c->closed && QSIMPLEQ_EMPTY(&c->txq)) {
            int64_t idle = qntb_now_ms() - qatomic_read(&c->last_tx_ms);

            if (idle >= QNTB_PING_MS) {
                qntb_conn_send_locked(c, QNTB_MSG_PING, NULL, 0, NULL, 0, -1);
                qatomic_set(&c->last_tx_ms, qntb_now_ms());
                continue;
            }
            qemu_cond_timedwait(&c->tx_cond, &s->tx_lock,
                                MAX(1, QNTB_PING_MS - idle));
        }
        if (s->stopping || c->closed) {
            break;
        }
        /* a message with an fd goes alone, so the fd marks its first byte */
        while (n < QNTB_TX_BATCH && !QSIMPLEQ_EMPTY(&c->txq)) {
            QntbTx *t = QSIMPLEQ_FIRST(&c->txq);

            if (t->fd >= 0 && n) {
                break;
            }
            QSIMPLEQ_REMOVE_HEAD(&c->txq, next);
            c->tx_bytes -= t->len;
            iov[n].iov_base = t->data;
            iov[n].iov_len = t->len;
            batch[n++] = t;
            if (t->fd >= 0) {
                break;
            }
        }
        qemu_mutex_lock(&c->send_lock);     /* in order with the fast path */
        qemu_mutex_unlock(&s->tx_lock);

        ok = qntb_writev_full(c->fd, iov, n, batch[0]->fd);
        qatomic_set(&c->last_tx_ms, qntb_now_ms());
        qemu_mutex_unlock(&c->send_lock);
        for (int i = 0; i < n; i++) {
            qntb_tx_free(batch[i]);
        }
        qemu_mutex_lock(&s->tx_lock);
        if (!ok) {
            qntb_conn_drop_locked(c);
        }
    }
    qemu_mutex_unlock(&s->tx_lock);
    qntb_conn_put(c);
    return NULL;
}

/*
 * Under lock: is our end of the link to @p in its hold-off, the
 * link-dwell-ms after a drop during which UP stays 0 (SPEC §6.1)?
 */
static bool qntb_held(QntbPeer *p, int64_t now)
{
    return p->down_since_ms && now - p->down_since_ms < p->s->link_dwell_ms;
}

/*
 * Under lock: tell the peer our state at time @now. SPEC §4 covers our
 * enable and acceptance number, which the peer applies to what we send, as
 * far as a guest write of ours changed them. So these STATEs do not count
 * for the barrier:
 * - the first one of a session, sent when the peer becomes present: no
 *   guest write sent it, and the session (HELLO, HELLO_ACK) does not count
 *   either;
 * - one that changes only held, which tells the peer when it may come up.
 * A peer that went away and is back at once, or whose link is down and
 * that has stalled, then costs our BAR0 reads no SYNC. A STATE after a
 * guest write that changes enable or the acceptance number while the peer
 * is present still counts.
 */
static void qntb_send_state(QntbPeer *p, int64_t now)
{
    QntbState *s = p->s;
    QntbStateMsg m = {
        .enable = !!(s->link_ctrl & QNTB_LINK_ENABLE),
        .accept = s->accept,
        .held = qntb_held(p, now),
    };
    bool first = !p->state_sent && p->present;
    bool held_only = p->state_sent && p->enable_sent == m.enable &&
                     p->accept_sent == m.accept;

    if (!qntb_send(p, QNTB_MSG_STATE |
                   (first || held_only ? QNTB_TX_NO_BARRIER : 0), &m,
                   sizeof(m), NULL, 0)) {
        return;                     /* no connection: nothing was told */
    }
    p->held_sent = m.held;
    p->state_sent = true;
    p->enable_sent = m.enable;
    p->accept_sent = m.accept;
}

/*
 * Fabric mode sends HELLO v3: who we are follows the configuration. The
 * handshake does not count for the barrier (see qntb_send_state).
 */
static void qntb_send_hello(QntbConn *c)
{
    QntbState *s = c->s;
    QntbHelloV3 h = {
        .h = {
            .version = s->fabric ? QNTB_PROTO_FABRIC : QNTB_PROTO_VERSION,
            .mw_count = s->n_out,
            .mw_size = { s->n_out > 0 ? s->mw_size[0] : 0,
                         s->n_out > 1 ? s->mw_size[1] : 0 },
            .spads = s->spads,
            .doorbells = s->doorbells,
            .flags = s->fast_local ? QNTB_HELLO_FAST_MW : 0,
        },
        .port = s->port,
        .ports = s->ports,
        .fabric_id = s->fabric_id,
        .msgs = s->msg_count,
        .instance = s->instance,
    };

    c->hello_sent = true;
    qntb_conn_send(c, QNTB_MSG_HELLO | QNTB_TX_NO_BARRIER, &h,
                   s->fabric ? sizeof(h) : sizeof(h.h), NULL, 0);
}

/* The name of message @type, for log lines. */
static const char *qntb_msg_name(uint32_t type)
{
    switch (type) {
    case QNTB_MSG_SYNC:     return "SYNC";
    case QNTB_MSG_SPAD_RD:  return "SPAD_RD";
    case QNTB_MSG_MW_RD:    return "MW_RD";
    case QNTB_MSG_MW_WR:    return "MW_WR";
    default:                return "a request";
    }
}

/*
 * Under lock: the session with @p is over, though its DISCONNECTED has not
 * been applied yet: the link goes down and the unanswered messages count as
 * not delivered. Nothing comes up again before a new session is bound.
 */
static void qntb_session_over(QntbPeer *p)
{
    p->call_failed = true;
    qntb_msg_peer_lost(p);
    qntb_update_link(p);
}

/*
 * Under lock: a call to @p on connection @c failed: no answer (@late: past
 * its deadline, not just silence), or it could not be sent (@c may be NULL
 * then: there was no connection). Before the connection is dropped, the
 * peer's link goes down and its unanswered messages fail, so the BAR0 read
 * that made the call never returns all ones with UP = 1, nor a MSG_STS that
 * still says "delivered". Not if a newer session with the peer is current:
 * that one did not fail. The call itself sets PEER_DROP in every case
 * (qntb_call_conn).
 *
 * After a missed deadline the peer is not bound again for a while
 * (damping): a peer that is alive but never answers would otherwise
 * reconnect at once and cost a deadline again and again. Each connection
 * counts once, however many calls miss their deadline on it, and only while
 * its session is the last one.
 */
static void qntb_call_failed(QntbPeer *p, QntbConn *c, bool late)
{
    QntbState *s = p->s;
    bool newer;

    qemu_mutex_lock(&s->tx_lock);
    newer = p->conn && p->conn != c && p->conn->num == p->conn_num;
    qemu_mutex_unlock(&s->tx_lock);
    if (newer) {
        return;
    }
    qntb_session_over(p);
    if (late && c && qntb_conn_current(c) && !c->charged) {
        uint32_t wait = p->rebind_wait;

        wait = wait ? MIN(2 * wait, QNTB_REBIND_MAX_MS) : QNTB_REBIND_MS;
        qatomic_set(&p->rebind_wait, wait);
        p->rebind_ms = qntb_now_ms() + wait;
        c->charged = true;
    }
}

/*
 * The peer answered a call on connection @c in time: its damping starts
 * over. Only a RESP gets here, not a call that ended with its connection,
 * and an answer that comes after another call on @c missed its deadline
 * does not count.
 */
static void qntb_call_answered(QntbPeer *p, QntbConn *c)
{
    QntbState *s = p->s;

    if (!qatomic_read(&p->rebind_wait)) {
        return;
    }
    qemu_mutex_lock(&s->lock);
    if (qntb_conn_current(c) && !c->charged) {
        qatomic_set(&p->rebind_wait, 0);
    }
    qemu_mutex_unlock(&s->lock);
}

/* Damping: ms until @p may be bound again, 0 or less: now. */
static int64_t qntb_rebind_left(QntbPeer *p)
{
    int64_t left;

    qemu_mutex_lock(&p->s->lock);
    left = p->rebind_ms - qntb_now_ms();
    qemu_mutex_unlock(&p->s->lock);
    return left;
}

/* Codes a peer may report; anything else counts as "link down". */
static uint32_t qntb_peer_code(uint32_t code)
{
    return code == QNTB_OK || code == QNTB_DMA_ERR_MW ? code
                                                       : QNTB_DMA_ERR_LINK;
}

/* set in the DMA threads (qntb_dma_thread) */
static __thread bool qntb_in_dma_thread;

/*
 * Request/reply to @p on connection @c (NULL: none, the call fails at once).
 * @req starts with a QntbCall whose id is filled in here. Must not be
 * called with s->lock held. Returns false if there was no answer (*code is
 * then QNTB_DMA_ERR_LINK and @out unchanged); otherwise the reply data is in
 * @out (exactly @olen bytes) and the peer's code in *code.
 *
 * The timeout runs from the connection's last sign of life, not from the
 * call: a peer that is busy working through earlier messages is not "lost".
 * Only the connection that went silent is dropped.
 *
 * Every call also has a deadline, call-timeout-ms from its start (if not
 * 0), keepalives or not. A call made with the BQL held (a vCPU's BAR
 * access: barrier SYNCs, peer spad and message-path window reads; the main
 * loop's SYNCs) may keep the guest waiting with interrupts off, and the
 * whole QEMU main loop with it. A DMA-thread call (MW_RD, MW_WR of a
 * chunk) holds no BQL, but BME = 0 and a reset wait for the chunk in
 * flight with the BQL held (qntb_dma_wait). Past the deadline the
 * connection is dropped as above. Calls are made one after the other, so
 * a BAR access that needs k stalled peers can take k times the deadline.
 */
static bool qntb_call_conn(QntbPeer *p, QntbConn *c, uint32_t type,
                           void *req, size_t rlen, const void *data,
                           size_t dlen, void *out, uint32_t olen,
                           uint32_t *code)
{
    QntbState *s = p->s;
    QntbWaiter w = { .buf = out, .len = olen };
    int64_t start = qntb_now_ms();
    /* only DMA chunks make MW_WR calls; a vCPU's MW_WR is posted */
    bool bounded = s->call_timeout_ms &&
                   !(s->dma_no_deadline && type == QNTB_MSG_MW_WR);
    int64_t deadline = bounded ? start + s->call_timeout_ms : INT64_MAX;
    bool late = false;

    qemu_mutex_lock(&s->resp_lock);
    w.id = ++s->next_id ? s->next_id : ++s->next_id;     /* never 0 */
    QLIST_INSERT_HEAD(&s->waiters, &w, next);
    ((QntbCall *)req)->id = w.id;
    /*
     * Under resp_lock, so neither a disconnect nor qntb_stop_threads (it
     * sets stopping, then fails the waiters) can miss this waiter.
     */
    if (c && !qatomic_read(&s->stopping)) {
        qemu_mutex_lock(&s->tx_lock);
        w.conn = qntb_conn_send_locked(c, type, req, rlen, data, dlen, -1);
        qemu_mutex_unlock(&s->tx_lock);
    }
    if (!w.conn) {
        w.done = true;
        w.code = QNTB_DMA_ERR_LINK;
    }
    qemu_mutex_unlock(&s->resp_lock);

    /*
     * Most answers to a vCPU come within tens of microseconds: spin before
     * sleeping. Not in a DMA thread: a chunk's answer takes longer, and up
     * to one thread per channel spinning at once costs more CPU than it
     * gains.
     */
    for (int64_t t0 = get_clock(); !qntb_in_dma_thread &&
         !qatomic_read(&w.done) &&
         get_clock() - t0 < 50 * SCALE_US; ) {
        cpu_relax();
    }

    qemu_mutex_lock(&s->resp_lock);
    while (!w.done) {
        int64_t alive = MAX(start, qatomic_read(&c->last_rx_ms));
        int64_t now = qntb_now_ms();
        int64_t left = MIN(alive + QNTB_CALL_TIMEOUT_MS, deadline) - now;

        if (left <= 0) {
            /* whichever ended the wait first names it */
            late = deadline < alive + QNTB_CALL_TIMEOUT_MS;
            break;
        }
        qemu_cond_timedwait(&s->resp_cond, &s->resp_lock, MIN(left, 100));
    }
    QLIST_REMOVE(&w, next);
    qemu_mutex_unlock(&s->resp_lock);

    if (w.answered) {
        qntb_call_answered(p, c);
        *code = w.code;
        return true;
    }
    *code = QNTB_DMA_ERR_LINK;
    if (!w.done) {
        g_autofree char *who = s->fabric ?
            g_strdup_printf(" port %u", p->port) : NULL;

        /* SPEC Annex A: a peer that does not answer counts as lost. */
        if (late) {
            qntb_log(s, QNTB_LOG_ERROR, "qntb: peer%s did not answer %s "
                     "within call-timeout-ms (%u ms), dropping the link",
                     who ?: "", qntb_msg_name(type), s->call_timeout_ms);
        } else {
            qntb_log(s, QNTB_LOG_ERROR, "qntb: peer%s sent nothing for %d ms "
                     "(%s), dropping the link", who ?: "",
                     QNTB_CALL_TIMEOUT_MS, qntb_msg_name(type));
        }
    }
    qemu_mutex_lock(&s->lock);
    /*
     * Every call without an answer sets PEER_DROP (SPEC §7.4), newer session
     * or not. All ones do not always come with it: a read that the target
     * refused (SPEC §6.4) was answered, and the sender sets nothing.
     */
    qntb_peer_dropped(p);
    if (!w.done || !w.conn) {
        /* no answer, or not sent; else its DISCONNECTED was applied */
        qntb_call_failed(p, c, late);
    }
    qemu_mutex_unlock(&s->lock);
    if (!w.done) {
        qntb_conn_drop(c);
    }
    return false;
}

/* qntb_call_conn() on the peer's current connection. */
static bool qntb_call(QntbPeer *p, uint32_t type, void *req, size_t rlen,
                      const void *data, size_t dlen, void *out, uint32_t olen,
                      uint32_t *code)
{
    QntbState *s = p->s;
    QntbConn *c;
    bool ok;

    qemu_mutex_lock(&s->tx_lock);
    c = p->conn ? qntb_conn_ref(p->conn) : NULL;
    qemu_mutex_unlock(&s->tx_lock);
    ok = qntb_call_conn(p, c, type, req, rlen, data, dlen, out, olen, code);
    qntb_conn_put(c);
    return ok;
}

/* End the calls made on connection @conn (0: all of them), unanswered. */
static void qntb_fail_waiters(QntbState *s, uint32_t conn)
{
    QntbWaiter *w;

    qemu_mutex_lock(&s->resp_lock);
    QLIST_FOREACH(w, &s->waiters, next) {
        if (!conn || w->conn == conn) {
            w->code = QNTB_DMA_ERR_LINK;
            qatomic_set(&w->done, true);    /* the caller may spin on it */
        }
    }
    qemu_cond_broadcast(&s->resp_cond);
    qemu_mutex_unlock(&s->resp_lock);
}

/*
 * SPEC §4 barrier and drain, see the comment at the top. Two-node mode
 * does a SYNC round trip on every call. Fabric mode does one only with the
 * peers in @mask (bit = pidx) whose connection carried a state-changing
 * message since its last answered SYNC: SPEC §4 promises the visibility of
 * our own posted writes and state changes, and a quiet connection has none
 * in flight.
 */
static void qntb_sync_mask(QntbState *s, uint32_t mask)
{
    QntbPeer *ps[QNTB_MAX_PEERS];
    QntbConn *cs[QNTB_MAX_PEERS];
    uint64_t seq[QNTB_MAX_PEERS];
    uint32_t gone = 0;
    unsigned n = 0;
    QntbCall call;
    uint32_t code;

    if (!s->fabric) {
        QntbPeer *p = qntb_peer0(s);

        if (qntb_connected(p)) {
            qntb_call(p, QNTB_MSG_SYNC, &call, sizeof(call), NULL, 0, NULL, 0,
                      &code);
        }
        return;
    }
    qemu_mutex_lock(&s->tx_lock);
    for (unsigned i = 0; i < s->n_peers; i++) {
        QntbConn *c = s->peers[i].conn;

        if (!(mask & (1u << i))) {
            continue;
        }
        if (!c) {
            gone |= 1u << i;
        } else if (c->tx_seq != c->sync_seq) {
            ps[n] = &s->peers[i];
            cs[n] = qntb_conn_ref(c);
            seq[n++] = c->tx_seq;
        }
    }
    qemu_mutex_unlock(&s->tx_lock);
    if (gone) {
        /*
         * No connection, so no SYNC. The session has ended, though its
         * DISCONNECTED may still wait to be applied: what was sent last may
         * be lost, so the read must not see UP = 1 or an unanswered message
         * as delivered. The link may be down already (the peer said so
         * before it went) with messages still unanswered.
         */
        qemu_mutex_lock(&s->lock);
        for (unsigned i = 0; i < s->n_peers; i++) {
            QntbPeer *p = &s->peers[i];

            if ((gone & (1u << i)) && !p->call_failed && !qntb_connected(p)) {
                qntb_session_over(p);
            }
        }
        qemu_mutex_unlock(&s->lock);
    }
    /* one after the other: each wait is bounded by its own connection */
    for (unsigned i = 0; i < n; i++) {
        if (qntb_call_conn(ps[i], cs[i], QNTB_MSG_SYNC, &call, sizeof(call),
                           NULL, 0, NULL, 0, &code) && code == QNTB_OK) {
            qemu_mutex_lock(&s->tx_lock);
            if (seq[i] > cs[i]->sync_seq) {
                cs[i]->sync_seq = seq[i];
            }
            qemu_mutex_unlock(&s->tx_lock);
        }
        qntb_conn_put(cs[i]);
    }
}

static void qntb_sync(QntbState *s)
{
    qntb_sync_mask(s, ~0u);
}

/* The barrier with one peer only (two-node mode: the peer). */
static void qntb_sync_peer(QntbPeer *p)
{
    qntb_sync_mask(p->s, 1u << p->idx);
}

/* ---- fast MW path ------------------------------------------------------- */

/*
 * Target side, under lock: the fd and file offset behind inbound slot @mw,
 * if all of it is one piece of shared, writable guest RAM. Anything else
 * (MMIO, an MSI address, ROM, private RAM) stays on the message path.
 * BME = 0 disables the bus-master alias, so nothing is found then.
 */
static bool qntb_fast_region(QntbState *s, QntbMw *mw, int *fd, uint64_t *off)
{
    MemoryRegion *root = pci_get_address_space(PCI_DEVICE(s))->root;
    MemoryRegionSection sec = memory_region_find(root, mw->xlat_addr,
                                                 mw->xlat_size);
    RAMBlock *rb;
    bool ok;

    if (!sec.mr) {
        return false;
    }
    rb = sec.mr->ram_block;
    ok = int128_get64(sec.size) == mw->xlat_size &&
         memory_region_is_ram(sec.mr) && !memory_region_is_ram_device(sec.mr) &&
         !sec.readonly && !sec.mr->readonly && rb && qemu_ram_is_shared(rb) &&
         qemu_ram_get_fd(rb) >= 0;
    if (ok) {
        *fd = qemu_ram_get_fd(rb);
        *off = qemu_ram_get_fd_offset(rb) + sec.offset_within_region;
        ok = !(*off % qemu_real_host_page_size()) &&
             !(mw->xlat_size % qemu_real_host_page_size());
    }
    memory_region_unref(sec.mr);
    return ok;
}

/*
 * Target side, under lock: grant or revoke each slot of peer @p so that
 * the peer maps exactly the windows SPEC §6.4 lets it reach. Only live
 * slots are granted (fabric: those that peer's window reaches us through).
 * Call after anything that changes ENABLE, PEER_PRESENT, BME or an XLAT.
 * Returns true if it revoked a window: the revoke has taken effect after
 * the next SYNC with that peer.
 */
static bool qntb_fast_offer(QntbPeer *p)
{
    QntbState *s = p->s;
    bool revoked = false;

    for (unsigned w = 0; w < s->n_out; w++) {
        QntbMw *mw = qntb_slot(s, p, w);
        bool want = s->fast_mw && p->peer_fast && p->present &&
                    (s->link_ctrl & QNTB_LINK_ENABLE) && qntb_bme(s) &&
                    mw->enabled && qntb_slot_live(s, p, w);

        if (want && !p->grant_out[w]) {
            QntbGrant g = { .mw = w, .size = mw->xlat_size };
            uint64_t off;
            int fd;

            if (qntb_fast_region(s, mw, &fd, &off)) {
                g.off = off;
                /*
                 * Not covered by the barrier: a GRANT only offers a faster
                 * path to what the peer may reach anyway. REVOKE counts.
                 */
                if (qntb_send_fd(p, QNTB_MSG_GRANT | QNTB_TX_NO_BARRIER, &g,
                                 sizeof(g), NULL, 0,
                                 fd)) {
                    p->grant_out[w] = true;
                }
            }
        } else if (!want && p->grant_out[w]) {
            QntbRevoke r = { .mw = w };

            qntb_send(p, QNTB_MSG_REVOKE, &r, sizeof(r), NULL, 0);
            p->grant_out[w] = false;
            revoked = true;
        }
    }
    return revoked;
}

/* Under fast_lock: fill [va, va + len) with private all-ones pages. */
static void qntb_fast_fill(QntbState *s, uint8_t *va, uint64_t len)
{
    for (uint64_t o = 0; o < len; o += s->ff_size) {
        if (mmap(va + o, MIN(s->ff_size, len - o), PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_FIXED, s->ff_fd, 0) == MAP_FAILED) {
            /*
             * The peer's memory would stay reachable: never continue. Any
             * thread may get here, so no error_report (see qntb_log).
             */
            error_printf("qntb: cannot unmap the peer's window: %s\n",
                         strerror(errno));
            abort();
        }
    }
}

/*
 * Under fast_lock. Once this returns, no vCPU or DMA store reaches the
 * peer's RAM through window @fm any more (mmap replaces the pages, and KVM
 * drops its translations before mmap returns). The BAR layout follows in
 * qntb_fast_bh.
 *
 * A DMA copy through the window may be running, on purpose: waiting for it
 * would hold up the REVOKE. mmap(MAP_FIXED) puts the new pages in place of
 * the old ones under the mmap lock, and a page fault meanwhile waits for
 * that lock, so the copy finds either the peer's page or an all-ones one,
 * never a hole. What it reads or writes there is of no use, and gen tells
 * it so (qntb_dma_step). A thread checker reports the pair as a race all
 * the same: it takes mmap() for a write to the range.
 */
static void qntb_fast_unmap(QntbState *s, QntbFastMw *fm)
{
    if (!fm->mapped) {
        return;
    }
    /* gen first: a DMA copy that still sees the old gen finished before */
    qatomic_inc(&fm->gen);
    smp_mb();
    qntb_fast_fill(s, fm->va, fm->mapped_size);
    qatomic_set(&fm->mapped, false);
    qemu_bh_schedule(s->fast_bh);
}

/*
 * Sender side, under lock: map or unmap outbound window @o to match
 * "granted on the peer's current connection, the link is up, and that
 * connection is healthy" (SPEC §6.4, §7.4).
 */
static void qntb_fast_apply(QntbState *s, unsigned o)
{
    QntbPeer *p = qntb_out_peer(s, o);
    QntbFastMw *fm = &s->fast[o];
    bool want;

    if (!fm->va) {
        return;
    }
    qemu_mutex_lock(&s->fast_lock);
    want = fm->granted && fm->conn == p->conn_num && p->up &&
           !p->fast_dead && !p->fast_hold;
    if (!want) {
        qntb_fast_unmap(s, fm);
    } else if (!fm->mapped) {
        /*
         * DMA copies (one per channel at most) that started on an earlier
         * mapping must not continue into this one (it may be a different
         * buffer). They need no lock to finish, and none can start while we
         * hold fast_lock, so waiting here is short and safe.
         */
        while (qatomic_read(&fm->dma_users)) {
            g_usleep(10);
        }
        if (mmap(fm->va, fm->size, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_FIXED, fm->fd, fm->off) == MAP_FAILED) {
            qntb_log(s, QNTB_LOG_WARN, "qntb: cannot map the peer's window "
                     "%u: %s; using the message path", o, strerror(errno));
            qntb_fast_fill(s, fm->va, fm->size);
            fm->granted = false;
            close(fm->fd);
            fm->fd = -1;
        } else {
            fm->mapped_size = fm->size;
            qatomic_set(&fm->mapped, true);
            qemu_bh_schedule(s->fast_bh);
        }
    }
    qemu_mutex_unlock(&s->fast_lock);
}

/* Under lock: every outbound window that reaches peer @p. */
static void qntb_fast_apply_peer(QntbPeer *p)
{
    for (unsigned o = 0; o < p->s->n_out; o++) {
        if (qntb_out_peer(p->s, o) == p) {
            qntb_fast_apply(p->s, o);
        }
    }
}

/* Under fast_lock: unmap every window that reaches peer @p. */
static void qntb_fast_unmap_peer(QntbPeer *p)
{
    QntbState *s = p->s;

    for (unsigned o = 0; o < s->n_out; o++) {
        if (qntb_out_peer(s, o) == p) {
            qntb_fast_unmap(s, &s->fast[o]);
        }
    }
}

/*
 * Any context, any locks held: unmap every window onto peer @p now. Used
 * when this end drops the peer's current connection (it may not get to
 * read a REVOKE first). Its windows stay off until a new connection is
 * the current one.
 */
static void qntb_fast_kill(QntbPeer *p)
{
    QntbState *s = p->s;

    if (!s->fast_local) {
        return;
    }
    qemu_mutex_lock(&s->fast_lock);
    p->fast_dead = true;
    qntb_fast_unmap_peer(p);
    qemu_mutex_unlock(&s->fast_lock);
}

/*
 * q_lock or no lock held: the rx thread of the peer's current connection
 * stops reading for a while, so it could not see a REVOKE: unmap until
 * qntb_fast_unhold().
 */
static void qntb_fast_hold(QntbPeer *p)
{
    QntbState *s = p->s;

    qemu_mutex_lock(&s->fast_lock);
    p->fast_hold++;
    qntb_fast_unmap_peer(p);
    qemu_mutex_unlock(&s->fast_lock);
}

static void qntb_fast_unhold(QntbPeer *p)
{
    QntbState *s = p->s;

    qemu_mutex_lock(&s->lock);
    qemu_mutex_lock(&s->fast_lock);
    p->fast_hold--;
    qemu_mutex_unlock(&s->fast_lock);
    qntb_fast_apply_peer(p);
    qemu_mutex_unlock(&s->lock);
}

/* Sender side, under lock: forget the grant of window @o and unmap it. */
static void qntb_fast_drop(QntbState *s, unsigned o)
{
    QntbFastMw *fm = &s->fast[o];

    if (fm->granted) {
        fm->granted = false;
        qntb_fast_apply(s, o);
        close(fm->fd);
        fm->fd = -1;
    }
}

/*
 * Under lock: forget the grants onto peer @p that came on connection
 * @conn (0: any), or (@other) on any connection but @conn.
 */
static void qntb_fast_drop_peer(QntbPeer *p, uint32_t conn, bool other)
{
    QntbState *s = p->s;

    for (unsigned o = 0; o < s->n_out; o++) {
        QntbFastMw *fm = &s->fast[o];

        if (qntb_out_peer(s, o) == p && fm->granted &&
            (!conn || (fm->conn == conn) != other)) {
            qntb_fast_drop(s, o);
        }
    }
}

static bool qntb_fast_any_live(QntbPeer *p)
{
    QntbState *s = p->s;

    for (unsigned o = 0; o < s->n_out; o++) {
        if (qntb_out_peer(s, o) == p && qatomic_read(&s->fast[o].live)) {
            return true;
        }
    }
    return false;
}

/*
 * Main loop: show a mapped window to the guest, or hide an unmapped one.
 * Before a window goes live, a SYNC with its peer makes sure that the peer
 * has applied the trapped writes sent before, so that no older write lands
 * after a direct store (SPEC §13.1).
 */
static void qntb_fast_bh(void *opaque)
{
    QntbState *s = opaque;

    for (unsigned o = 0; o < s->n_out; o++) {
        QntbFastMw *fm = &s->fast[o];
        bool mapped;
        uint32_t gen;
        uint64_t size;

        if (!fm->va) {
            continue;
        }
        qemu_mutex_lock(&s->fast_lock);
        mapped = fm->mapped;
        gen = fm->gen;
        size = fm->mapped_size;
        qemu_mutex_unlock(&s->fast_lock);

        if (fm->live && (!mapped || gen != fm->live_gen)) {
            qatomic_set(&fm->live, false);
            memory_region_set_enabled(&fm->alias, false);
        }
        if (!mapped || fm->live) {
            continue;
        }
        qntb_sync_peer(qntb_out_peer(s, o));
        /* no unmap or new grant may slip in before the commit */
        qemu_mutex_lock(&s->fast_lock);
        if (fm->mapped && fm->gen == gen && fm->mapped_size == size) {
            memory_region_transaction_begin();
            memory_region_set_size(&fm->alias, size);
            memory_region_set_enabled(&fm->alias, true);
            memory_region_transaction_commit();
            fm->live_gen = gen;
            qatomic_set(&fm->live, true);
        }
        qemu_mutex_unlock(&s->fast_lock);
        /* if not: it changed meanwhile, and that scheduled us again */
    }
}

/*
 * rx thread: GRANT and REVOKE are handled here, in arrival order and ahead
 * of the apply queue. A REVOKE is therefore done before the reply to any
 * SYNC the target sends after it. They count only on the peer's current
 * connection, and only for a window of ours that reaches that peer (the
 * index is our outbound window, the slot window at the target). False on
 * a protocol error.
 */
static bool qntb_on_fast_msg(QntbConn *c, const QntbMsg *m)
{
    QntbState *s = c->s;
    QntbPeer *p = qatomic_read(&c->peer);

    if (!p) {
        return false;           /* before HELLO: a protocol error */
    }

    if (m->type == QNTB_MSG_GRANT) {
        QntbGrant g;
        struct stat st;
        int fd;

        if (m->len < sizeof(g) || !c->n_rx_fds) {
            return false;
        }
        fd = c->rx_fds[0];
        memmove(c->rx_fds, c->rx_fds + 1, --c->n_rx_fds * sizeof(int));
        memcpy(&g, m->data, sizeof(g));
        if (!s->fast_local || g.mw >= s->n_out ||
            qntb_out_peer(s, g.mw) != p || !g.size ||
            g.size > qntb_out_size(s, g.mw) ||
            g.size % qemu_real_host_page_size() ||
            g.off % qemu_real_host_page_size() || fstat(fd, &st) < 0 ||
            g.off + g.size < g.off || g.off + g.size > (uint64_t)st.st_size) {
            close(fd);
            return true;        /* not usable: stay on the message path */
        }
        qemu_mutex_lock(&s->lock);
        if (!qntb_conn_current(c)) {
            qemu_mutex_unlock(&s->lock);
            close(fd);          /* a replaced connection: its session ended */
            return true;
        }
        qntb_fast_drop(s, g.mw);
        s->fast[g.mw].granted = true;
        s->fast[g.mw].conn = c->num;
        s->fast[g.mw].fd = fd;
        s->fast[g.mw].off = g.off;
        s->fast[g.mw].size = g.size;
        qntb_fast_apply(s, g.mw);
        qemu_mutex_unlock(&s->lock);
        return true;
    }
    if (m->len >= sizeof(QntbRevoke)) {
        QntbRevoke r;

        memcpy(&r, m->data, sizeof(r));
        if (r.mw < s->n_out && qntb_out_peer(s, r.mw) == p) {
            qemu_mutex_lock(&s->lock);
            if (s->fast[r.mw].conn == c->num) {
                qntb_fast_drop(s, r.mw);
            }
            qemu_mutex_unlock(&s->lock);
        }
    }
    return true;
}

/* Sender side: set up the address ranges at realize. */
static bool qntb_fast_init(QntbState *s, Error **errp)
{
    uint64_t max = 0;
    void *p;

    for (unsigned o = 0; o < QNTB_MAX_OUT; o++) {
        s->fast[o].fd = -1;
    }
    s->ff_fd = -1;
    qemu_mutex_init(&s->fast_lock);
    s->fast_local = s->fast_mw && kvm_enabled() && s->n_out;
    if (!s->fast_local) {
        return true;
    }
    for (unsigned o = 0; o < s->n_out; o++) {
        max = MAX(max, qntb_out_size(s, o));
    }
    /* unmapped windows read as all ones: a small file, mapped repeatedly */
    s->ff_size = MIN(max, 2 * MiB);
    s->ff_fd = qemu_memfd_create("qntb-ones", s->ff_size, false, 0, 0, errp);
    if (s->ff_fd < 0) {
        return false;
    }
    p = mmap(NULL, s->ff_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->ff_fd, 0);
    if (p == MAP_FAILED) {
        error_setg_errno(errp, errno, "qntb: mmap");
        return false;
    }
    memset(p, 0xff, s->ff_size);
    munmap(p, s->ff_size);

    for (unsigned o = 0; o < s->n_out; o++) {
        QntbFastMw *fm = &s->fast[o];
        uint64_t size = qntb_out_size(s, o);
        g_autofree char *name = s->fabric ?
            g_strdup_printf("qntb-out%u-peer", o) :
            g_strdup_printf("qntb-mw%u-peer", o);

        p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            error_setg_errno(errp, errno, "qntb: mmap");
            return false;
        }
        fm->va = p;
        qntb_fast_fill(s, fm->va, size);
        /*
         * A RAM device region: KVM maps it, but QEMU itself never hands its
         * pages out (address_space_map() bounces), so nothing in this QEMU
         * can keep using the peer's pages after a revoke.
         */
        memory_region_init_ram_device_ptr(&fm->ram, OBJECT(s), name, size,
                                          fm->va);
        memory_region_init_alias(&fm->alias, OBJECT(s), name, &fm->ram, 0,
                                 size);
        memory_region_set_enabled(&fm->alias, false);
        memory_region_add_subregion_overlap(&s->mwbar[qntb_out_kind(s, o)].mr,
                                            qntb_out_offset(s, o),
                                            &fm->alias, 1);
    }
    return true;
}

typedef struct QntbVaFree {
    struct rcu_head rcu;
    void *va;
    size_t len;
} QntbVaFree;

static void qntb_va_free(QntbVaFree *f)
{
    munmap(f->va, f->len);
    g_free(f);
}

static void qntb_fast_exit(QntbState *s)
{
    for (unsigned o = 0; o < s->n_out; o++) {
        QntbFastMw *fm = &s->fast[o];

        if (fm->va) {
            QntbVaFree *f = g_new(QntbVaFree, 1);

            memory_region_del_subregion(&s->mwbar[qntb_out_kind(s, o)].mr,
                                        &fm->alias);
            /* readers of the old memory map may still touch it */
            f->va = fm->va;
            f->len = qntb_out_size(s, o);
            call_rcu(f, qntb_va_free, rcu);
            fm->va = NULL;
        }
        if (fm->fd >= 0) {
            close(fm->fd);
            fm->fd = -1;
        }
    }
    if (s->ff_fd >= 0) {
        close(s->ff_fd);
        s->ff_fd = -1;
    }
}

/* ---- link (SPEC §6) ----------------------------------------------------- */

static bool qntb_peer_enabled(QntbPeer *p)
{
    return p->present && p->peer_enable;
}

/*
 * Under lock: raise the lagged link events that are due and re-arm the
 * timer for the rest. Each event keeps its own due time, so an event that
 * arrives while the timer callback waits for the lock is not raised early.
 */
static void qntb_evt_lag_run(QntbState *s)
{
    static const uint32_t bits[2] = { QNTB_EVT_LINK_UP, QNTB_EVT_LINK_DOWN };
    int64_t now = qntb_now_ms(), next = INT64_MAX;
    uint32_t raise = 0;

    for (unsigned i = 0; i < 2; i++) {
        if (!(s->evt_lag_bits & bits[i])) {
            continue;
        }
        if (s->evt_lag_due[i] <= now) {
            raise |= bits[i];
            s->evt_lag_bits &= ~bits[i];
        } else {
            next = MIN(next, s->evt_lag_due[i]);
        }
    }
    if (raise) {
        qntb_raise_event(s, raise);
    }
    if (next != INT64_MAX) {
        timer_mod(s->evt_lag_timer, next);
    }
}

/*
 * Under lock, fabric mode: LINK_STATUS.UP is "some peer is up", and
 * LINK_GEN counts the changes of that bit.
 */
static void qntb_any_up_update(QntbState *s)
{
    bool any = false;

    for (unsigned i = 0; i < s->n_peers; i++) {
        any |= s->peers[i].up;
    }
    if (any != s->any_up) {
        s->any_up = any;
        s->any_up_gen++;
    }
}

/*
 * Under lock. The hold-off after a drop belongs to the link, not to one
 * end: an end does not come up while either end is held off. Each end
 * tells the other when its own hold-off starts and ends (STATE.held), and
 * comes up only after the peer said it is over. So when the first end
 * comes up, the other one is out of its hold-off already, and it comes up
 * when it applies the first end's STATE, ahead of anything that end sends
 * after seeing UP (SPEC §13.4). With hold-offs of their own, the end that
 * finished first would come up and ring a doorbell that the other end
 * takes while its LINK_STATUS still reads down.
 */
static void qntb_update_link(QntbPeer *p)
{
    QntbState *s = p->s;
    int64_t now = qntb_now_ms();
    bool held = qntb_held(p, now);
    bool want = (s->link_ctrl & QNTB_LINK_ENABLE) && qntb_peer_enabled(p) &&
                !p->peer_held && !p->call_failed;

    if (held != p->held_sent && p->present) {
        qntb_send_state(p, now);    /* our hold-off began or ended */
    }
    if (held) {
        /* its end is a change to tell the peer, whatever we want now */
        timer_mod(p->link_timer, p->down_since_ms + s->link_dwell_ms);
        if (want && !p->up) {
            return;
        }
    }
    if (want == p->up) {
        return;
    }
    p->up = want;
    p->link_gen++;
    if (!want) {
        p->down_since_ms = now;
        qntb_msg_peer_down(p);
        if (s->link_dwell_ms) {
            /* tell the peer now, and again when the hold-off is over */
            if (p->present) {
                qntb_send_state(p, now);
            }
            timer_mod(p->link_timer, now + s->link_dwell_ms);
        }
    }
    if (s->fabric) {
        s->peer_link_chg |= 1u << p->idx;
        qntb_any_up_update(s);
    }
    qntb_fast_apply_peer(p);    /* SPEC §7.4: no direct stores while down */
    if (!want && s->drop_link_down) {
        return;
    }
    if (s->event_lag_ms) {
        uint32_t bit = want ? QNTB_EVT_LINK_UP : QNTB_EVT_LINK_DOWN;

        /* an event of the same kind already waiting covers this one */
        if (!(s->evt_lag_bits & bit)) {
            s->evt_lag_bits |= bit;
            s->evt_lag_due[want ? 0 : 1] = now + s->event_lag_ms;
        }
        qntb_evt_lag_run(s);
        return;
    }
    qntb_raise_event(s, want ? QNTB_EVT_LINK_UP : QNTB_EVT_LINK_DOWN);
}

static void qntb_link_timer(void *opaque)
{
    QntbPeer *p = opaque;
    QntbState *s = p->s;

    qemu_mutex_lock(&s->lock);
    qntb_update_link(p);
    qemu_mutex_unlock(&s->lock);
}

static void qntb_evt_lag_timer(void *opaque)
{
    QntbState *s = opaque;

    qemu_mutex_lock(&s->lock);
    qntb_evt_lag_run(s);
    qemu_mutex_unlock(&s->lock);
}

/* Under lock: apply the queued peer states that are due. */
static void qntb_state_lag_run(QntbPeer *p)
{
    int64_t now = qntb_now_ms();

    while (p->sq_head != p->sq_tail) {
        unsigned i = p->sq_head % ARRAY_SIZE(p->sq);

        if (p->sq[i].due > now) {
            timer_mod(p->state_lag_timer, p->sq[i].due);
            return;
        }
        p->peer_enable = p->sq[i].enable;
        p->sq_head++;
        qntb_update_link(p);
    }
}

static void qntb_state_lag_timer(void *opaque)
{
    QntbPeer *p = opaque;
    QntbState *s = p->s;

    qemu_mutex_lock(&s->lock);
    qntb_state_lag_run(p);
    qemu_mutex_unlock(&s->lock);
}

/* Fabric mode: bit pidx of the peers for which @f is true. */
static uint32_t qntb_peer_mask(QntbState *s, bool (*f)(QntbPeer *))
{
    uint32_t m = 0;

    for (unsigned i = 0; i < s->n_peers; i++) {
        if (f(&s->peers[i])) {
            m |= 1u << i;
        }
    }
    return m;
}

static bool qntb_peer_up(QntbPeer *p)
{
    return p->up;
}

static bool qntb_peer_present(QntbPeer *p)
{
    return p->present;
}

static bool qntb_peer_mismatch(QntbPeer *p)
{
    return p->cfg_mismatch;
}

/*
 * Fabric mode: each status bit is set if it holds for some peer (the masks
 * say which); SIDE is 0.
 */
static uint32_t qntb_link_status(QntbState *s)
{
    QntbPeer *p = qntb_peer0(s);
    uint32_t v = 0;

    if (s->fabric) {
        if (s->any_up) {
            v |= QNTB_LINK_UP;
            v |= QNTB_LINK_SPEED_VALUE << QNTB_LINK_SPEED_SHIFT;
            v |= QNTB_LINK_WIDTH_VALUE << QNTB_LINK_WIDTH_SHIFT;
        }
        if (qntb_peer_mask(s, qntb_peer_present)) {
            v |= QNTB_LINK_PEER_PRESENT;
        }
        if (qntb_peer_mask(s, qntb_peer_enabled)) {
            v |= QNTB_LINK_PEER_ENABLED;
        }
        if (qntb_peer_mask(s, qntb_peer_mismatch)) {
            v |= QNTB_LINK_CFG_MISMATCH;
        }
        return v;
    }
    if (p->up) {
        v |= QNTB_LINK_UP;
        v |= QNTB_LINK_SPEED_VALUE << QNTB_LINK_SPEED_SHIFT;
        v |= QNTB_LINK_WIDTH_VALUE << QNTB_LINK_WIDTH_SHIFT;
    }
    if (p->present) {
        v |= QNTB_LINK_PEER_PRESENT;
    }
    if (qntb_peer_enabled(p)) {
        v |= QNTB_LINK_PEER_ENABLED;
    }
    if (p->cfg_mismatch) {
        v |= QNTB_LINK_CFG_MISMATCH;
    }
    if (!s->server) {
        v |= QNTB_LINK_SIDE;
    }
    return v;
}

/* ---- target side (SPEC §6.4) -------------------------------------------- */

/*
 * x-mute-calls (test only): leave the requests that expect a reply (SYNC,
 * SPAD_RD, MW_RD, an acked MW_WR, MSG_WR) unanswered and unapplied. The
 * sender of an ignored MSG_WR goes on waiting for its MSG_ACK if the file is
 * removed before a call has ended the session: its msg_pend then stays one
 * too high until the session ends, when the register counts as failed.
 */
static bool qntb_muted(QntbState *s)
{
    return s->mute_path && access(s->mute_path, F_OK) == 0;
}

/* Under lock: an operation to or from peer @p was dropped (SPEC §7.4). */
static void qntb_peer_dropped(QntbPeer *p)
{
    p->s->dev_status |= QNTB_DEV_PEER_DROP;
    p->s->peer_drop_mask |= 1u << p->idx;   /* readable in fabric mode */
}

/* Under lock: does this end accept an operation of peer @p tagged @tag? */
static bool qntb_accepts(QntbPeer *p, uint32_t tag)
{
    QntbState *s = p->s;

    if (!(s->link_ctrl & QNTB_LINK_ENABLE) || !p->present || tag != s->accept) {
        qntb_peer_dropped(p);
        return false;
    }
    return true;
}

/* Under lock: bus address for an inbound MW access, or a DMA error code. */
static uint32_t qntb_mw_target(QntbPeer *p, uint32_t tag, uint32_t i,
                               uint64_t off, uint64_t n, uint64_t *addr)
{
    QntbState *s = p->s;
    QntbMw *mw;

    if (!qntb_accepts(p, tag) || !qntb_bme(s)) {
        qntb_peer_dropped(p);
        return QNTB_DMA_ERR_LINK;
    }
    if (i >= s->n_out || n == 0) {
        return QNTB_DMA_ERR_MW;
    }
    if (!qntb_slot_live(s, p, i)) {
        /*
         * The sender's window i does not reach us: not for us to take.
         * Its device never sends this, so the fault is on that side, not
         * our guest's: logged once per connection, no BAD_ACCESS here.
         */
        if (!p->bad_slot_logged) {
            p->bad_slot_logged = true;
            qntb_log(s, QNTB_LOG_WARN, "qntb: port %u: peer port %u used its "
                     "window %u, which does not reach us; refused", s->port,
                     p->port, i);
        }
        return QNTB_DMA_ERR_MW;
    }
    mw = qntb_slot(s, p, i);
    if (!mw->enabled || off >= mw->xlat_size || n > mw->xlat_size - off) {
        qntb_peer_dropped(p);
        return QNTB_DMA_ERR_MW;
    }
    *addr = mw->xlat_addr + off;
    return QNTB_OK;
}

/*
 * MSI forwarding (SPEC §7.3): a 4-byte write to a non-RAM address that
 * equals the address and data of one of our MSI-X entries triggers it.
 */
static bool qntb_msi_forward(QntbState *s, uint64_t addr, const uint8_t *data,
                             uint32_t n)
{
    uint32_t val;

    if (!s->msi_fwd || n != 4 || !msix_enabled(PCI_DEVICE(s))) {
        return false;
    }
    val = ldl_le_p(data);
    for (unsigned k = 0; k < s->nvec; k++) {
        MSIMessage m = msix_get_message(PCI_DEVICE(s), k);

        if (m.address && m.address == addr && m.data == val) {
            qntb_trigger(s, k);
            return true;
        }
    }
    return false;
}

/* ---- message registers (fabric mode) ------------------------------------ */

/*
 * MSG_COUNT inbound and as many outbound registers (msg=on, fabric mode
 * only). Writing MSG_OUT[k].DATA sends MSG_WR(k, DATA) to peer DST. The
 * receiver stores it in MSG_IN[k] with SRC = the sender's pidx there and
 * sets MSG_STS bit k, if that bit is clear; otherwise the register is full.
 * Either way it answers MSG_ACK, which the sender applies in stream order,
 * before the reply to a later SYNC: a BAR0 read after the write (ntb_perf
 * reads MSG_STS at once) sees MSG_STS bit 16 + k set if the message was not
 * delivered (full, refused, DST names no peer, the link was down, or the
 * session ended before the MSG_ACK). This is IDT's model: an outbound
 * status bit says that the last message could not be delivered.
 *
 * MSG_WR is a posted message on the connection to DST, like SPAD_WR and
 * DB_SET: it reaches the receiver after everything this end sent to that
 * peer before it (SPEC §13), and it counts for the barrier.
 *
 * When a peer's link goes down, the inbound status bits of the registers
 * it filled are cleared, so that a message it left half sent does not
 * block the other senders; DATA and SRC keep their values (a reader racing
 * the clear still gets a valid pidx). Known limitation: a guest that has
 * already seen such a bit may clear it after the clear, when a second
 * sender's message, acknowledged meanwhile, sits there: that message is
 * then lost. It needs a peer loss during that read; not handled.
 */
static uint32_t qntb_msg_valid(QntbState *s)
{
    uint32_t m = (1u << s->msg_count) - 1;

    return m | m << QNTB_MSG_STS_OUT_SHIFT;
}

/*
 * Under lock: set MSG_STS @bits. MSG is raised when an unmasked status bit
 * becomes set (as doorbells: a client that has not cleared the first
 * message still hears of a second one in another register).
 */
static void qntb_msg_set_sts(QntbState *s, uint32_t bits)
{
    uint32_t newly = bits & qntb_msg_valid(s) & ~s->msg_sts;

    s->msg_sts |= newly;
    if (newly & ~s->msg_mask) {
        qntb_raise_event(s, QNTB_EVT_MSG);
    }
}

/* Under lock: the message from outbound register @k was not delivered. */
static void qntb_msg_failed(QntbState *s, unsigned k)
{
    qntb_msg_set_sts(s, 1u << (QNTB_MSG_STS_OUT_SHIFT + k));
}

/* Under lock: a write of MSG_MASK; unmasking a pending bit raises MSG. */
static void qntb_msg_mask_write(QntbState *s, uint32_t val)
{
    uint32_t unmasked = s->msg_mask & ~val;

    s->msg_mask = val & qntb_msg_valid(s);
    if (unmasked & s->msg_sts) {
        qntb_raise_event(s, QNTB_EVT_MSG);     /* SPEC §5.1 resend rule */
    }
}

/* Under lock: MSG_OUT[@k].DATA was written. */
static void qntb_msg_send(QntbState *s, unsigned k, uint32_t data)
{
    uint32_t dst = s->msg_out_dst[k];
    QntbPeer *p = dst < s->n_peers ? &s->peers[dst] : NULL;
    QntbMsgWr w = { .idx = k, .data = data };

    s->msg_out_data[k] = data;
    if (!p) {
        qntb_msg_failed(s, k);      /* no peer to name in PEER_DROP_MASK */
        return;
    }
    if (!p->up) {
        qntb_peer_dropped(p);       /* SPEC §7.4 */
        qntb_msg_failed(s, k);
        return;
    }
    w.accept = p->peer_accept;
    if (!qntb_send(p, QNTB_MSG_MSG_WR, &w, sizeof(w), NULL, 0)) {
        qntb_msg_failed(s, k);      /* the connection has just ended */
        return;
    }
    p->msg_pend[k]++;
    s->posted_mask |= 1u << p->idx;
}

/* Under lock: MSG_WR from peer @p on its current connection @c. */
static void qntb_on_msg_wr(QntbPeer *p, QntbConn *c, const QntbMsg *m)
{
    QntbState *s = p->s;
    QntbMsgAck a = { .status = QNTB_MSG_ACK_OK };
    QntbMsgWr w;

    if (m->len < sizeof(w) || qntb_muted(s)) {
        return;
    }
    memcpy(&w, m->data, sizeof(w));
    a.idx = w.idx;
    if (w.idx >= s->msg_count || !qntb_accepts(p, w.accept)) {
        a.status = QNTB_MSG_ACK_REFUSED;
    } else if (s->msg_sts & (1u << w.idx)) {
        a.status = QNTB_MSG_ACK_FULL;
    } else {
        s->msg_in_data[w.idx] = w.data;
        s->msg_in_src[w.idx] = p->idx;
        qntb_msg_set_sts(s, 1u << w.idx);
    }
    /* a reply: nothing a barrier of ours has to cover */
    qntb_conn_send(c, QNTB_MSG_MSG_ACK | QNTB_TX_NO_BARRIER, &a, sizeof(a),
                   NULL, 0);
}

/* Under lock: MSG_ACK from peer @p on its current connection. */
static void qntb_on_msg_ack(QntbPeer *p, const QntbMsg *m)
{
    QntbState *s = p->s;
    QntbMsgAck a;

    if (m->len < sizeof(a)) {
        return;
    }
    memcpy(&a, m->data, sizeof(a));
    /* none pending: sent before a reset, which forgot it */
    if (a.idx >= s->msg_count || !p->msg_pend[a.idx]) {
        return;
    }
    p->msg_pend[a.idx]--;
    if (a.status != QNTB_MSG_ACK_OK) {
        qntb_msg_failed(s, a.idx);
    }
}

/* Under lock: the session with @p ended; its unanswered messages failed. */
static void qntb_msg_peer_lost(QntbPeer *p)
{
    for (unsigned k = 0; k < QNTB_MSG_REGS; k++) {
        if (p->msg_pend[k]) {
            p->msg_pend[k] = 0;
            qntb_msg_failed(p->s, k);
        }
    }
}

/*
 * Under lock: the link to @p went down. Empty the inbound registers it
 * filled (MSG_STS only, see the top of this section).
 */
static void qntb_msg_peer_down(QntbPeer *p)
{
    QntbState *s = p->s;

    for (unsigned k = 0; k < s->msg_count; k++) {
        if (s->msg_in_src[k] == p->idx) {
            s->msg_sts &= ~(1u << k);
        }
    }
}

/* Under lock: reset the message registers (SPEC §8). */
static void qntb_msg_reset(QntbState *s)
{
    s->msg_sts = 0;
    s->msg_mask = QNTB_MSG_MASK_RESET & qntb_msg_valid(s);
    for (unsigned k = 0; k < QNTB_MSG_REGS; k++) {
        s->msg_in_data[k] = 0;
        s->msg_in_src[k] = ~0u;
        s->msg_out_dst[k] = 0;
        s->msg_out_data[k] = 0;
    }
    /*
     * The MSG_ACK of a message sent before the reset finds msg_pend 0 and is
     * ignored. It can't be taken for the answer to a message sent after the
     * reset: the reset is complete once a later BAR0 read has returned
     * (SPEC §8), and the SYNC of that read, which a pending message always
     * causes, is answered after the MSG_ACK. If the SYNC fails, so does the
     * session, and MSG_ACKs of an earlier session are not applied.
     */
    for (unsigned i = 0; i < s->n_peers; i++) {
        memset(s->peers[i].msg_pend, 0, sizeof(s->peers[i].msg_pend));
    }
}

/* Under lock: a read of the message registers (msg_count > 0). */
static uint32_t qntb_msg_read(QntbState *s, uint32_t off)
{
    unsigned k;

    if (off >= QNTB_REG_MSG_IN_BASE &&
        off < QNTB_REG_MSG_IN_BASE + QNTB_REG_MSG_STRIDE * s->msg_count) {
        k = (off - QNTB_REG_MSG_IN_BASE) / QNTB_REG_MSG_STRIDE;
        return off % QNTB_REG_MSG_STRIDE == QNTB_MSG_IN_DATA ?
               s->msg_in_data[k] : s->msg_in_src[k];
    }
    if (off >= QNTB_REG_MSG_OUT_BASE &&
        off < QNTB_REG_MSG_OUT_BASE + QNTB_REG_MSG_STRIDE * s->msg_count) {
        k = (off - QNTB_REG_MSG_OUT_BASE) / QNTB_REG_MSG_STRIDE;
        return off % QNTB_REG_MSG_STRIDE == QNTB_MSG_OUT_DST ?
               s->msg_out_dst[k] : s->msg_out_data[k];
    }
    switch (off) {
    case QNTB_REG_MSG_STS:      return s->msg_sts;
    case QNTB_REG_MSG_MASK:     return s->msg_mask;
    default:                    return 0;
    }
}

/* Under lock: a write of the message registers (msg_count > 0). */
static void qntb_msg_write(QntbState *s, uint32_t off, uint32_t val)
{
    unsigned k;

    if (off >= QNTB_REG_MSG_OUT_BASE &&
        off < QNTB_REG_MSG_OUT_BASE + QNTB_REG_MSG_STRIDE * s->msg_count) {
        k = (off - QNTB_REG_MSG_OUT_BASE) / QNTB_REG_MSG_STRIDE;
        if (off % QNTB_REG_MSG_STRIDE == QNTB_MSG_OUT_DST) {
            s->msg_out_dst[k] = val;
        } else {
            qntb_msg_send(s, k, val);
        }
        return;
    }
    switch (off) {
    case QNTB_REG_MSG_STS:
        s->msg_sts &= ~val;
        break;
    case QNTB_REG_MSG_MASK:
        qntb_msg_mask_write(s, val);
        break;
    }
}

/* ---- apply thread: messages from the peer -------------------------------- */

/*
 * Replies go out on the connection the request came on; if that one has
 * ended, the reply is dropped (the waiter fails with it).
 */
static void qntb_reply(QntbConn *c, uint32_t id, uint32_t code,
                       const void *data, size_t len)
{
    QntbResp r = { .id = id, .code = code };

    qntb_conn_send(c, QNTB_MSG_RESP, &r, sizeof(r), data, len);
}

/* Under lock: is @c the peer's current connection (its events count)? */
static bool qntb_conn_current(QntbConn *c)
{
    return c->num == c->peer->conn_num;
}

/* Under lock: the session on the peer's current connection has ended. */
static void qntb_peer_lost(QntbPeer *p)
{
    p->present = false;
    p->sq_head = p->sq_tail;        /* queued peer states die with the peer */
    p->cfg_mismatch = false;
    p->cfg_diff = 0;
    p->peer_enable = false;
    p->peer_held = false;
    p->state_sent = false;          /* the next session starts afresh */
    p->peer_fast = false;
    memset(p->grant_out, 0, sizeof(p->grant_out));  /* gone with the peer */
    qntb_msg_peer_lost(p);
    qntb_update_link(p);
    /* grants of the session that ended (normally gone with its rx thread) */
    qntb_fast_drop_peer(p, p->conn_num, false);
}

/*
 * Under lock: make @c the peer's current connection. Whatever session came
 * before has ended: its lost processing runs now, before anything of @c is
 * applied, so a DISCONNECTED of the old connection that is applied later
 * finds it stale and changes nothing.
 */
static void qntb_peer_bind(QntbPeer *p, QntbConn *c)
{
    qntb_peer_lost(p);
    p->call_failed = false;
    p->conn_num = c->num;
    qntb_fast_drop_peer(p, c->num, true);      /* none of the new session */
}

static void qntb_check_present(QntbConn *c)
{
    QntbPeer *p = c->peer;

    if (!p->present && c->got_hello && c->got_ack) {
        p->present = true;
        qntb_send_state(p, qntb_now_ms());
        qntb_update_link(p);
        qntb_fast_offer(p);
    }
}

/*
 * The QNTB_PEER_CFG_* bits in which the peer's configuration differs.
 * @msgs: the peer's message registers (two-node mode: 0, as ours).
 */
static uint32_t qntb_cfg_diff(QntbState *s, const QntbHello *h, uint32_t msgs)
{
    uint32_t d = 0;

    /* fabric: n_out = K, and both sizes are used */
    if (h->mw_count != s->n_out ||
        (s->n_out > 0 && h->mw_size[0] != s->mw_size[0]) ||
        (s->n_out > 1 && h->mw_size[1] != s->mw_size[1])) {
        d |= QNTB_PEER_CFG_MW;
    }
    if (h->spads != s->spads) {
        d |= QNTB_PEER_CFG_SPADS;
    }
    if (h->doorbells != s->doorbells) {
        d |= QNTB_PEER_CFG_DOORBELLS;
    }
    if (msgs != s->msg_count) {
        d |= QNTB_PEER_CFG_MSG;
    }
    return d;
}

/* Under lock: the peer's HELLO, on its current connection @c. */
static void qntb_hello_check(QntbConn *c, const QntbHello *h, uint32_t msgs)
{
    QntbState *s = c->s;
    QntbPeer *p = c->peer;
    uint32_t diff = qntb_cfg_diff(s, h, msgs);

    if (diff) {
        /* SPEC §11: PEER_PRESENT stays 0, the link does not come up. */
        if (!p->cfg_mismatch) {
            if (s->fabric) {
                qntb_log(s, QNTB_LOG_WARN, "qntb: port %u: configuration of "
                         "port %u differs (0x%x); its link stays down",
                         s->port, p->port, diff);
            } else {
                qntb_log(s, QNTB_LOG_WARN, "qntb: peer configuration "
                         "differs; link stays down");
            }
        }
        p->cfg_mismatch = true;
        p->cfg_diff = diff;
        return;
    }
    p->cfg_mismatch = false;
    p->cfg_diff = 0;
    c->got_hello = true;
    p->peer_fast = h->flags & QNTB_HELLO_FAST_MW;
    qntb_conn_send(c, QNTB_MSG_HELLO_ACK | QNTB_TX_NO_BARRIER, NULL, 0, NULL,
                   0);
    qntb_check_present(c);
}

static void qntb_on_hello(QntbConn *c, const QntbMsg *m)
{
    QntbHello h;

    if (m->len < sizeof(h)) {
        return;
    }
    memcpy(&h, m->data, sizeof(h));
    if (h.version != QNTB_PROTO_VERSION) {
        h.mw_count = ~0u;           /* counts as a configuration mismatch */
    }
    qntb_hello_check(c, &h, 0);
}

/*
 * Under lock, fabric mode: refuse connection @c, which is not bound. A
 * refusal is logged once per peer port (once for all invalid ports and
 * other fabrics) until that port binds again. The connecting side backs
 * off (qntb_link_connect).
 */
static void G_GNUC_PRINTF(3, 4) qntb_refuse(QntbConn *c, QntbPeer *p,
                                            const char *fmt, ...)
{
    QntbState *s = c->s;
    bool *logged = p ? &p->refuse_logged : &s->refuse_logged;

    if (!*logged) {
        g_autofree char *why = NULL;
        va_list ap;

        va_start(ap, fmt);
        why = g_strdup_vprintf(fmt, ap);
        va_end(ap);
        qntb_log(s, QNTB_LOG_WARN, "qntb: port %u: refusing a connection: %s",
                 s->port, why);
        *logged = true;
    }
    qemu_mutex_lock(&s->tx_lock);
    qntb_conn_drop_locked(c);
    qemu_mutex_unlock(&s->tx_lock);
}

/* Fabric mode: the peer at @port (not ours), its pidx is the rank. */
static QntbPeer *qntb_peer_of_port(QntbState *s, uint32_t port)
{
    return &s->peers[port < s->port ? port : port - 1];
}

/*
 * Under lock, fabric mode: a HELLO v3 on unbound connection @c. If it names
 * a valid peer, @c is bound to that peer, replacing a connection that is
 * still current (the peer restarted before we noticed). A configuration
 * mismatch keeps the connection and sets MISMATCH for that peer.
 */
static void qntb_on_hello_v3(QntbConn *c, const QntbMsg *m)
{
    QntbState *s = c->s;
    QntbHelloV3 h = { 0 };
    QntbPeer *p;
    QntbConn *old;

    if (m->len < QNTB_HELLO_V3_MIN_LEN) {
        qntb_refuse(c, NULL, "not a fabric HELLO (%u bytes)", m->len);
        return;
    }
    memcpy(&h, m->data, MIN(m->len, sizeof(h)));
    if (h.h.version != QNTB_PROTO_FABRIC) {
        qntb_refuse(c, NULL, "protocol version %u", h.h.version);
        return;
    }
    /* another fabric's port numbers say nothing about our peers */
    if (h.fabric_id != s->fabric_id || h.ports != s->ports) {
        qntb_refuse(c, NULL, "port %u is in fabric %" PRIu64 " with %u ports, "
                    "this is fabric %" PRIu64 " with %u", h.port,
                    h.fabric_id, h.ports, s->fabric_id, s->ports);
        return;
    }
    p = h.port < s->ports && h.port != s->port ?
        qntb_peer_of_port(s, h.port) : NULL;
    if (!p) {
        qntb_refuse(c, NULL, "the peer says it is port %u", h.port);
        return;
    }
    if (c->want_port < 0 ? h.port < s->port : h.port != c->want_port) {
        qntb_refuse(c, p, "port %u on a connection %s", h.port,
                    c->want_port < 0 ? "it should not make (it has the "
                    "lower port)" : "made to another port");
        return;
    }
    if (h.instance && h.instance != p->instance) {
        /* restarted or replaced: the damping was not for this one */
        if (qntb_now_ms() < p->rebind_ms) {
            qntb_log(s, QNTB_LOG_INFO, "qntb: port %u: port %u is a new "
                     "instance, taken back at once", s->port, h.port);
        }
        p->rebind_ms = 0;
        qatomic_set(&p->rebind_wait, 0);
    }
    if (qntb_now_ms() < p->rebind_ms) {
        /* damping: it missed a call deadline (qntb_call_failed) */
        qntb_refuse(c, p, "port %u missed a call deadline, taken back in "
                    "%" PRId64 " ms", h.port, p->rebind_ms - qntb_now_ms());
        return;
    }

    /*
     * Under tx_lock, as qntb_detach and qntb_stop_threads: a connection
     * that has already ended (its rx thread read the HELLO and then EOF) or
     * that would outlive the device is never bound, so p->conn is always
     * NULL or a live connection, and the current connection is not
     * replaced by a dead one.
     */
    qemu_mutex_lock(&s->tx_lock);
    if (c->closed || qatomic_read(&s->stopping)) {
        qntb_conn_drop_locked(c);
        qemu_mutex_unlock(&s->tx_lock);
        return;
    }
    old = p->conn;
    if (old) {
        qntb_conn_drop_locked(old);     /* while current: unmaps its windows */
    }
    qatomic_set(&c->peer, p);
    qatomic_set(&p->conn, qntb_conn_ref(c));
    /* the windows may be used again: grants start over on this one */
    qemu_mutex_lock(&s->fast_lock);
    p->fast_dead = false;
    qemu_mutex_unlock(&s->fast_lock);
    qemu_mutex_unlock(&s->tx_lock);
    qntb_conn_put(old);                 /* the peer's reference */
    qatomic_set(&c->bound, true);
    p->refuse_logged = false;
    p->bad_slot_logged = false;
    qntb_log(s, QNTB_LOG_INFO, "qntb: port %u: port %u connected%s", s->port,
             p->port, old ? ", replacing its old connection" : "");
    qntb_peer_bind(p, c);
    p->instance = h.instance;
    if (!c->hello_sent) {
        qntb_send_hello(c);             /* held back: see qntb_apply */
    }
    qntb_hello_check(c, &h.h, h.msgs);
}

static void qntb_on_mw_wr(QntbPeer *p, const QntbMsg *m)
{
    QntbState *s = p->s;
    QntbMwOp op;
    uint64_t addr;
    uint32_t code;

    if (m->len < sizeof(op)) {
        return;
    }
    memcpy(&op, m->data, sizeof(op));
    if (op.len != m->len - sizeof(op) || (op.id && qntb_muted(s))) {
        return;
    }
    code = qntb_mw_target(p, op.accept, op.mw, op.off, op.len, &addr);
    /* an MSI match never writes memory (SPEC §7.3) */
    if (code == QNTB_OK &&
        !qntb_msi_forward(s, addr, m->data + sizeof(op), op.len) &&
        !qntb_ram_rw(s, addr, (void *)(m->data + sizeof(op)), op.len, true)) {
        qntb_peer_dropped(p);
        code = QNTB_DMA_ERR_MW;     /* not RAM, not an MSI match */
    }
    if (op.id) {
        qntb_reply(m->c, op.id, code, NULL, 0);
    }
}

static void qntb_on_mw_rd(QntbPeer *p, const QntbMsg *m)
{
    QntbState *s = p->s;
    QntbMwOp op;
    uint64_t addr;
    uint32_t code;
    g_autofree uint8_t *buf = NULL;

    if (m->len < sizeof(op)) {
        return;
    }
    memcpy(&op, m->data, sizeof(op));
    if (qntb_muted(s)) {
        return;
    }
    if (op.len == 0 || op.len > QNTB_DMA_CHUNK) {
        qntb_reply(m->c, op.id, QNTB_DMA_ERR_MW, NULL, 0);
        return;
    }
    buf = g_malloc(op.len);
    code = qntb_mw_target(p, op.accept, op.mw, op.off, op.len, &addr);
    if (code == QNTB_OK && !qntb_ram_rw(s, addr, buf, op.len, false)) {
        qntb_peer_dropped(p);
        code = QNTB_DMA_ERR_MW;
    }
    if (code != QNTB_OK) {
        memset(buf, 0xff, op.len);      /* dropped reads return all ones */
    }
    qntb_reply(m->c, op.id, code, buf, op.len);
}

static void qntb_on_resp(QntbState *s, const QntbMsg *m)
{
    QntbResp r;
    QntbWaiter *w;

    if (m->len < sizeof(r)) {
        return;
    }
    memcpy(&r, m->data, sizeof(r));
    qemu_mutex_lock(&s->resp_lock);
    QLIST_FOREACH(w, &s->waiters, next) {
        if (w->id == r.id && w->conn == m->c->num) {
            uint32_t n = m->len - sizeof(r);

            w->code = qntb_peer_code(r.code);
            w->answered = true;
            if (w->buf) {
                memset(w->buf, 0xff, w->len);
                if (n >= w->len) {
                    memcpy(w->buf, m->data + sizeof(r), w->len);
                } else {
                    w->code = QNTB_DMA_ERR_LINK;    /* short reply */
                }
            }
            qatomic_set(&w->done, true);    /* the caller may spin on it */
            qemu_cond_broadcast(&s->resp_cond);
            break;
        }
    }
    qemu_mutex_unlock(&s->resp_lock);
}

static void qntb_apply(QntbState *s, QntbMsg *m)
{
    QntbConn *c = m->c;
    QntbPeer *p;

    if (m->type == QNTB_MSG_RESP) {
        qntb_on_resp(s, m);         /* in order: after earlier messages */
        return;
    }

    qemu_mutex_lock(&s->lock);
    p = c->peer;
    if (s->fabric && !p) {
        /* not bound yet: only the handshake counts */
        if (m->type == QNTB_EV_CONNECTED) {
            /*
             * A connection to a port that is being damped only asks which
             * instance is there now. Our HELLO would bind it at the peer,
             * so it waits until we take the peer's (qntb_on_hello_v3).
             */
            if (c->want_port < 0 || qntb_now_ms() >=
                qntb_peer_of_port(s, c->want_port)->rebind_ms) {
                qntb_send_hello(c);
            }
        } else if (m->type == QNTB_MSG_HELLO) {
            qntb_on_hello_v3(c, m);
        }
        goto out;
    }
    /*
     * Everything from a connection that has been replaced is dropped: its
     * session ended when the new one was bound, and posted data of the old
     * session would not match the peer's state any more (SPEC §6.4).
     */
    if ((s->fabric || m->type != QNTB_EV_CONNECTED) &&
        !qntb_conn_current(c)) {
        goto out;
    }
    if (s->fabric && (m->type == QNTB_EV_CONNECTED ||
                      m->type == QNTB_MSG_HELLO)) {
        goto out;                   /* bound by its first HELLO already */
    }
    if (s->fabric && m->type == QNTB_EV_DISCONNECTED) {
        qntb_log(s, QNTB_LOG_INFO, "qntb: port %u: port %u disconnected",
                 s->port, p->port);
    }
    switch (m->type) {
    case QNTB_EV_CONNECTED:
        qntb_peer_bind(p, c);
        qntb_send_hello(c);
        break;
    case QNTB_EV_DISCONNECTED:
        qntb_peer_lost(p);
        break;
    case QNTB_MSG_HELLO:
        qntb_on_hello(c, m);
        break;
    case QNTB_MSG_HELLO_ACK:
        c->got_ack = true;
        qntb_check_present(c);
        break;
    case QNTB_MSG_STATE:
        if (m->len >= QNTB_STATE_MIN_LEN) {
            QntbStateMsg st = { 0 };

            /* a short STATE (an older peer) says held = 0 */
            memcpy(&st, m->data, m->len >= sizeof(st) ? sizeof(st)
                                                      : QNTB_STATE_MIN_LEN);
            /* applied at once: state-lag-ms delays only enable */
            p->peer_held = st.held;
            if (s->state_lag_ms) {
                unsigned i;

                /*
                 * Full queue: drop the oldest state rather than apply this
                 * one at once, which would let an older state overwrite it.
                 */
                if (p->sq_tail - p->sq_head == ARRAY_SIZE(p->sq)) {
                    p->sq_head++;
                }
                i = p->sq_tail++ % ARRAY_SIZE(p->sq);

                /* only the enable state lags; accept is for fast MWs */
                p->peer_accept = st.accept;
                p->sq[i].enable = st.enable;
                p->sq[i].due = qntb_now_ms() + s->state_lag_ms;
                qntb_state_lag_run(p);
                qntb_update_link(p);    /* held counts now */
                break;
            }
            p->peer_enable = st.enable;
            p->peer_accept = st.accept;
            qntb_update_link(p);
        }
        break;
    case QNTB_MSG_SPAD_WR:
        if (m->len >= sizeof(QntbSpadWr)) {
            QntbSpadWr w;

            memcpy(&w, m->data, sizeof(w));
            if (w.idx < s->spads && qntb_accepts(p, w.accept)) {
                s->spad[w.idx] = w.val;
            }
        }
        break;
    case QNTB_MSG_DB_SET:
        if (m->len >= sizeof(QntbDbSet)) {
            QntbDbSet d;

            memcpy(&d, m->data, sizeof(d));
            if (qntb_accepts(p, d.accept)) {
                qntb_db_set_bits(s, d.bits);
            }
        }
        break;
    case QNTB_MSG_MW_WR:
        qntb_on_mw_wr(p, m);
        break;
    case QNTB_MSG_MW_RD:
        qntb_on_mw_rd(p, m);
        break;
    case QNTB_MSG_SPAD_RD:
        if (m->len >= sizeof(QntbSpadRd) && !qntb_muted(s)) {
            QntbSpadRd r;
            uint32_t v = ~0u;

            memcpy(&r, m->data, sizeof(r));
            if (r.idx < s->spads) {
                v = s->spad[r.idx];
            }
            qntb_reply(c, r.id, QNTB_OK, &v, sizeof(v));
        }
        break;
    case QNTB_MSG_SYNC:
        if (m->len >= sizeof(QntbCall) && !qntb_muted(s)) {
            QntbCall call;

            memcpy(&call, m->data, sizeof(call));
            qntb_reply(c, call.id, QNTB_OK, NULL, 0);
        }
        break;
    case QNTB_MSG_MSG_WR:
        if (s->fabric) {            /* two-node mode has no message registers */
            qntb_on_msg_wr(p, c, m);
        }
        break;
    case QNTB_MSG_MSG_ACK:
        if (s->fabric) {
            qntb_on_msg_ack(p, m);
        }
        break;
    default:
        break;      /* unknown: ignore (newer peer) */
    }
out:
    qemu_mutex_unlock(&s->lock);

    if (m->type == QNTB_EV_DISCONNECTED) {
        qntb_fail_waiters(s, c->num);
        /* bound and got_ack are final: the connector may look at them */
        qatomic_store_release(&c->ended, true);
    }
}

static void qntb_msg_free(QntbMsg *m)
{
    qntb_conn_put(m->c);
    g_free(m);
}

static void *qntb_apply_thread(void *opaque)
{
    QntbState *s = opaque;

    rcu_register_thread();      /* qntb_ram_rw() uses RCU */
    for (;;) {
        QntbMsg *m;
        QntbConn *c;

        qemu_mutex_lock(&s->q_lock);
        while (QSIMPLEQ_EMPTY(&s->queue) && !qatomic_read(&s->stopping)) {
            qemu_cond_wait(&s->q_cond, &s->q_lock);
        }
        if (qatomic_read(&s->stopping)) {
            qemu_mutex_unlock(&s->q_lock);
            break;
        }
        m = QSIMPLEQ_FIRST(&s->queue);
        QSIMPLEQ_REMOVE_HEAD(&s->queue, next);
        c = m->c;
        c->q_bytes -= sizeof(*m) + m->len;
        qemu_cond_broadcast(&s->q_cond);    /* an rx thread may wait for room */
        qemu_mutex_unlock(&s->q_lock);

        qntb_apply(s, m);
        qatomic_set(&c->last_rx_ms, qntb_now_ms());

        qemu_mutex_lock(&s->q_lock);
        c->q_items--;                       /* still holds m's reference */
        qemu_mutex_unlock(&s->q_lock);
        qntb_msg_free(m);
    }
    rcu_unregister_thread();
    return NULL;
}

/* ---- rx threads: connections and receive --------------------------------- */

/*
 * Queue a message for the apply thread. When too much of this connection is
 * waiting, stop reading it: the peer's tx queue then fills up and it gives
 * up on us, rather than this process growing without bound. Other
 * connections are not held up.
 */
static void qntb_enqueue(QntbState *s, QntbMsg *m)
{
    QntbConn *c = m->c;
    QntbPeer *p = qatomic_read(&c->peer);
    bool held = false;

    qemu_mutex_lock(&s->q_lock);
    if (c->q_bytes > QNTB_RX_LIMIT && p && s->fast_local &&
        qatomic_read(&p->conn) == c) {
        /*
         * We can't read a REVOKE while we wait: stop direct access first.
         * Only the current connection's windows can be mapped.
         */
        qntb_fast_hold(p);
        held = true;
    }
    while (c->q_bytes > QNTB_RX_LIMIT && !qatomic_read(&s->stopping)) {
        qemu_cond_wait(&s->q_cond, &s->q_lock);
    }
    QSIMPLEQ_INSERT_TAIL(&s->queue, m, next);
    c->q_bytes += sizeof(*m) + m->len;
    c->q_items++;
    qemu_cond_broadcast(&s->q_cond);
    qemu_mutex_unlock(&s->q_lock);

    if (held) {
        qntb_fast_unhold(p);
    }
}

static void qntb_enqueue_event(QntbConn *c, uint32_t type)
{
    QntbMsg *m = g_malloc0(sizeof(*m));

    m->type = type;
    m->c = qntb_conn_ref(c);
    qntb_enqueue(c->s, m);
}

/*
 * Replies and SYNC requests need no device state. If everything received
 * before on this connection has been applied, handle them here and save two
 * thread wake-ups per round trip. Order is kept: the rx thread is the only
 * one that queues for its connection, and it does not queue meanwhile.
 */
static bool qntb_rx_fast(QntbState *s, QntbMsg *m)
{
    bool idle;

    if (m->type == QNTB_MSG_PING) {
        qntb_msg_free(m);       /* only a sign of life */
        return true;
    }
    if (m->type != QNTB_MSG_RESP && m->type != QNTB_MSG_SYNC) {
        return false;
    }
    qemu_mutex_lock(&s->q_lock);
    idle = !m->c->q_items;
    qemu_mutex_unlock(&s->q_lock);
    if (!idle) {
        return false;
    }
    if (m->type == QNTB_MSG_RESP) {
        qntb_on_resp(s, m);
    } else if (m->len >= sizeof(QntbCall) && !qntb_muted(s)) {
        QntbCall c;

        memcpy(&c, m->data, sizeof(c));
        qntb_reply(m->c, c.id, QNTB_OK, NULL, 0);
    }
    qntb_msg_free(m);
    return true;
}

/*
 * Fabric mode, rx thread: true (and logged) if no HELLO came on connection
 * @c within QNTB_UNBOUND_MS. Checked on every read timeout and after every
 * message, so a peer that sends PINGs but never its HELLO v3 is closed too.
 * What counts is that the HELLO was read, not that it was applied: it may
 * wait in the apply queue behind other peers' messages. A HELLO that is
 * refused closes the connection when it is applied.
 */
static bool qntb_unbound_expired(QntbConn *c, int64_t now)
{
    if (c->s->fabric && !c->hello_rx && !qatomic_read(&c->bound) &&
        now - c->start_ms > QNTB_UNBOUND_MS) {
        qntb_log(c->s, QNTB_LOG_WARN, "qntb: port %u: no fabric HELLO within "
                 "%d ms, closing the connection", c->s->port, QNTB_UNBOUND_MS);
        return true;
    }
    return false;
}

/*
 * On every read timeout (QNTB_PING_MS): give up on a connection whose peer
 * has been silent for QNTB_CALL_TIMEOUT_MS. A stopped or hung peer QEMU
 * then counts as gone (SPEC §6.1), even if this end is not waiting for it.
 * The tx thread sends our own keepalives. Fabric mode also gives up on a
 * connection that has not named its peer within QNTB_UNBOUND_MS.
 */
static bool qntb_keepalive(QntbConn *c)
{
    int64_t now = qntb_now_ms();

    if (qatomic_read(&c->s->stopping)) {
        return false;
    }
    if (now - qatomic_read(&c->last_rx_ms) > QNTB_CALL_TIMEOUT_MS) {
        qntb_log(c->s, QNTB_LOG_WARN, "qntb: no sign of life from the peer "
                 "for %d ms, dropping the link", QNTB_CALL_TIMEOUT_MS);
        return false;
    }
    return !qntb_unbound_expired(c, now);
}

/* Keep the fds that came with a message; false if there are too many. */
static bool qntb_take_fds(QntbConn *c, struct msghdr *mh)
{
    bool ok = !(mh->msg_flags & MSG_CTRUNC);

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(mh); cm;
         cm = CMSG_NXTHDR(mh, cm)) {
        int n = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);

        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        for (int k = 0; k < n; k++) {
            int fd;

            memcpy(&fd, CMSG_DATA(cm) + k * sizeof(int), sizeof(int));
            if (c->n_rx_fds < QNTB_MAX_RX_FDS) {
                c->rx_fds[c->n_rx_fds++] = fd;
            } else {
                close(fd);
                ok = false;
            }
        }
    }
    return ok;
}

static void qntb_close_rx_fds(QntbConn *c)
{
    while (c->n_rx_fds) {
        close(c->rx_fds[--c->n_rx_fds]);
    }
}

/* c->fd has SO_RCVTIMEO = QNTB_PING_MS, see qntb_conn_new(). */
static bool qntb_read_full(QntbConn *c, void *buf, size_t len)
{
    uint8_t *p = buf;

    while (len) {
        union {
            char buf[CMSG_SPACE(QNTB_MAX_RX_FDS * sizeof(int))];
            struct cmsghdr align;
        } ctl;
        struct iovec iov = { p, len };
        struct msghdr mh = {
            .msg_iov = &iov, .msg_iovlen = 1,
            .msg_control = ctl.buf, .msg_controllen = sizeof(ctl.buf),
        };
        ssize_t n = recvmsg(c->fd, &mh, MSG_CMSG_CLOEXEC);

        if (n > 0 && mh.msg_controllen && !qntb_take_fds(c, &mh)) {
            return false;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!qntb_keepalive(c)) {
                return false;
            }
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}


/*
 * connect() of UNIX socket @fd. It blocks while the listener's backlog is
 * full (a stopped QEMU accepts nothing), and whoever joins our threads
 * would wait for it with the BQL held: fail with EAGAIN after a while.
 */
static int qntb_connect_fd(int fd, const struct sockaddr_un *sa)
{
    struct timeval tv = { .tv_usec = QNTB_CONNECT_MS * 1000 };

    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return connect(fd, (const struct sockaddr *)sa, sizeof(*sa));
}

/* Connect to @path, retrying every 100 ms until it works or we stop. */
static int qntb_connect(QntbState *s, const char *path)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd;

    pstrcpy(sa.sun_path, sizeof(sa.sun_path), path);
    while (!qatomic_read(&s->stopping)) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0 && qntb_connect_fd(fd, &sa) == 0) {
            return fd;
        }
        if (fd >= 0) {
            close(fd);
        }
        g_usleep(100 * 1000);   /* the other end is not up yet */
    }
    return -1;
}

/*
 * Make a connection for socket @fd. Two-node mode: @p is the peer, and the
 * connection becomes the one to send on at once. Fabric mode: @p is NULL,
 * the connection stays unbound until its HELLO v3; @want_port is the port
 * we connected to, -1 if we accepted it. Returns it with the caller's
 * reference (the thread that will read it), NULL if we are stopping.
 */
static QntbConn *qntb_conn_new(QntbState *s, int fd, QntbPeer *p,
                               int want_port)
{
    struct timeval snd = { .tv_sec = QNTB_CALL_TIMEOUT_MS / 1000 };
    struct timeval rcv = { .tv_usec = QNTB_PING_MS * 1000 };
    QntbConn *c;

    /* a peer that stops reading must not block the tx thread forever */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof(snd));
    /* wake the rx thread for keepalives */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv, sizeof(rcv));

    qemu_mutex_lock(&s->tx_lock);
    if (s->stopping) {      /* checked under tx_lock: see qntb_stop_threads */
        qemu_mutex_unlock(&s->tx_lock);
        close(fd);
        return NULL;
    }
    c = g_new0(QntbConn, 1);
    c->s = s;
    c->refs = 1;
    c->num = ++s->conn_seq ? s->conn_seq : ++s->conn_seq;   /* never 0 */
    c->fd = fd;
    c->want_port = want_port;
    QSIMPLEQ_INIT(&c->txq);
    qemu_mutex_init(&c->send_lock);
    qemu_cond_init(&c->tx_cond);
    c->start_ms = c->last_tx_ms = c->last_rx_ms = qntb_now_ms();
    if (p) {
        c->peer = p;
        qatomic_set(&p->conn, qntb_conn_ref(c));
    }
    qemu_mutex_unlock(&s->tx_lock);
    if (p) {
        qemu_mutex_lock(&s->fast_lock);
        p->fast_dead = false;           /* grants start over on this one */
        qemu_mutex_unlock(&s->fast_lock);
    }
    return c;
}

/*
 * Nothing more is sent on @c; if it is the peer's connection to send on,
 * it is not any more. Its tx thread ends.
 */
static void qntb_detach(QntbConn *c)
{
    QntbState *s = c->s;
    QntbConn *put = NULL;
    QntbPeer *p;
    QntbTx *t;

    qemu_mutex_lock(&s->tx_lock);
    p = c->peer;
    if (p && p->conn == c) {
        qatomic_set(&p->conn, NULL);
        put = c;
    }
    c->closed = true;
    while ((t = QSIMPLEQ_FIRST(&c->txq))) {
        QSIMPLEQ_REMOVE_HEAD(&c->txq, next);
        qntb_tx_free(t);
    }
    c->tx_bytes = 0;
    qemu_cond_broadcast(&c->tx_cond);
    qemu_mutex_unlock(&s->tx_lock);
    shutdown(c->fd, SHUT_RDWR);         /* a blocked write returns */
    qntb_conn_put(put);
}

/*
 * The life of connection @c, on the thread that reads it: start its tx
 * thread, read and queue messages until the socket ends, then clean up.
 * The caller still holds its reference afterwards.
 */
static void qntb_conn_run(QntbConn *c)
{
    QntbState *s = c->s;
    QntbPeer *p;

    qemu_thread_create(&c->tx_thread, "qntb-tx", qntb_tx_thread,
                       qntb_conn_ref(c), QEMU_THREAD_JOINABLE);
    qntb_enqueue_event(c, QNTB_EV_CONNECTED);

    for (;;) {
        QntbHdr h;
        QntbMsg *m;
        int64_t now;

        if (!qntb_read_full(c, &h, sizeof(h)) || h.len > QNTB_MAX_PAYLOAD) {
            break;
        }
        m = g_malloc(sizeof(*m) + h.len);
        m->type = h.type;
        m->len = h.len;
        m->c = c;
        if (!qntb_read_full(c, m->data, h.len)) {
            g_free(m);
            break;
        }
        now = qntb_now_ms();
        qatomic_set(&c->last_rx_ms, now);
        if (m->type == QNTB_MSG_HELLO) {
            c->hello_rx = true;
        }
        if (qntb_unbound_expired(c, now)) {
            g_free(m);
            break;
        }
        if (m->type >= QNTB_EV_CONNECTED) {
            g_free(m);      /* internal types are not accepted from outside */
            continue;
        }
        if (m->type == QNTB_MSG_GRANT || m->type == QNTB_MSG_REVOKE) {
            bool ok = qntb_on_fast_msg(c, m);

            g_free(m);
            if (!ok) {
                break;
            }
            continue;
        }
        qntb_conn_ref(c);   /* for the message */
        if (!qntb_rx_fast(s, m)) {
            qntb_enqueue(s, m);
        }
    }

    /*
     * Before anything else: the peer may already reuse its memory. Only
     * the grants that came on this connection: after a replace, the
     * peer's windows belong to the new one.
     */
    p = qatomic_read(&c->peer);
    if (p) {
        qemu_mutex_lock(&s->lock);
        qntb_fast_drop_peer(p, c->num, false);
        qemu_mutex_unlock(&s->lock);
    }
    qntb_close_rx_fds(c);
    qntb_detach(c);
    qemu_thread_join(&c->tx_thread);
    close(c->fd);                       /* nobody else uses it now */
    qntb_enqueue_event(c, QNTB_EV_DISCONNECTED);
}

/*
 * Two-node mode, damping: wait until the peer may be bound again. The
 * listening end goes on accepting and closes the connection at once: one
 * that waited in the backlog would look alive to the peer, and each of its
 * BAR0 reads would wait for a SYNC on it. A peer that connects again at once
 * (ours pauses, qntb_link_two_node) must not keep both ends busy: after a few
 * closes in quick succession, pause before each further accept, too briefly
 * to delay a read or the end of this thread noticeably.
 */
static void qntb_rebind_wait(QntbState *s, QntbPeer *p)
{
    int64_t left, last = 0;
    unsigned quick = 0;

    while (!qatomic_read(&s->stopping) && (left = qntb_rebind_left(p)) > 0) {
        struct pollfd pfd = { .fd = s->listen_fd, .events = POLLIN };
        int fd, r;

        if (!s->server) {
            g_usleep(MIN(left, 100) * 1000);
            continue;
        }
        r = poll(&pfd, 1, MIN(left, 100));
        if (r < 0 && errno != EINTR) {
            g_usleep(MIN(left, 100) * 1000);
        }
        if (r <= 0) {
            continue;
        }
        fd = accept4(s->listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (!qatomic_read(&s->stopping)) {
                g_usleep(MIN(left, 100) * 1000);
            }
            continue;
        }
        close(fd);
        quick = qntb_now_ms() - last < QNTB_QUICK_MS ? quick + 1 : 0;
        if (quick >= QNTB_QUICK_CLOSES) {
            g_usleep(QNTB_CLOSE_PAUSE_MS * 1000);
        }
        last = qntb_now_ms();
    }
}

/* Wait until the DISCONNECTED of @c was applied; did it get a HELLO_ACK? */
static bool qntb_wait_ended(QntbState *s, QntbConn *c)
{
    bool ack;

    while (!qatomic_load_acquire(&c->ended) && !qatomic_read(&s->stopping)) {
        g_usleep(10 * 1000);
    }
    qemu_mutex_lock(&s->lock);
    ack = c->got_ack;
    qemu_mutex_unlock(&s->lock);
    return ack;
}

/*
 * Two-node mode: the link thread, one connection after the other. The
 * connecting end pauses after one that ended before its handshake: the
 * listening end closes them at once while it damps us.
 */
static void qntb_link_two_node(QntbState *s)
{
    QntbPeer *p = qntb_peer0(s);

    while (!qatomic_read(&s->stopping)) {
        int fd;
        QntbConn *c;

        qntb_rebind_wait(s, p);
        fd = s->server ? accept4(s->listen_fd, NULL, NULL, SOCK_CLOEXEC)
                       : qntb_connect(s, s->sock_path);

        if (fd < 0) {
            if (!qatomic_read(&s->stopping)) {
                g_usleep(100 * 1000);
            }
            continue;
        }
        c = qntb_conn_new(s, fd, p, -1);
        if (!c) {
            break;
        }
        qntb_conn_run(c);
        if (!s->server && !qntb_wait_ended(s, c)) {
            g_usleep(100 * 1000);
        }
        qntb_conn_put(c);
    }
}

/*
 * Fabric mode: connect to the lower port @port, again whenever the
 * connection ends. After a connection that did not complete the handshake
 * (we did not bind it, or the peer did not acknowledge our HELLO: one of
 * us refused it, or it ended early), wait QNTB_REFUSED_MS before the next
 * try. That is decided once the apply thread has handled the connection's
 * DISCONNECTED, after every message read before it, its HELLO included.
 * While the peer is damped, the same goes on, so that a peer that was
 * restarted is noticed (qntb_on_hello_v3 refuses the old instance); the
 * last wait then ends with the damping.
 */
static void qntb_link_connect(QntbState *s, int port)
{
    QntbPeer *p = qntb_peer_of_port(s, port);
    g_autofree char *path = g_strdup_printf("%s/port%d.sock", s->fabric_dir,
                                            port);

    while (!qatomic_read(&s->stopping)) {
        int fd;
        QntbConn *c;
        bool done;
        int64_t left;

        fd = qntb_connect(s, path);
        if (fd < 0) {
            continue;
        }
        c = qntb_conn_new(s, fd, NULL, port);
        if (!c) {
            break;
        }
        qntb_conn_run(c);
        done = qntb_wait_ended(s, c) && qatomic_read(&c->bound);
        qntb_conn_put(c);
        left = qntb_rebind_left(p);
        left = done ? 0 : left > 0 ? MIN(left, QNTB_REFUSED_MS)
                                   : QNTB_REFUSED_MS;
        for (; left > 0 && !qatomic_read(&s->stopping); left -= 100) {
            g_usleep(MIN(left, 100) * 1000);
        }
    }
}

static void *qntb_accepted_thread(void *opaque)
{
    QntbAccepted *a = opaque;

    qntb_conn_run(a->c);
    qntb_conn_put(a->c);
    qatomic_set(&a->done, true);
    return NULL;
}

/* Fabric mode: accept connections from higher ports, one thread each. */
static void qntb_link_listen(QntbState *s)
{
    QLIST_HEAD(, QntbAccepted) list = QLIST_HEAD_INITIALIZER(list);
    QntbAccepted *a, *next;

    while (!qatomic_read(&s->stopping)) {
        struct pollfd pfd = { .fd = s->listen_fd, .events = POLLIN };
        QntbConn *c;
        int fd, r;

        QLIST_FOREACH_SAFE(a, &list, next, next) {     /* reap ended ones */
            if (qatomic_read(&a->done)) {
                qemu_thread_join(&a->thread);
                QLIST_REMOVE(a, next);
                g_free(a);
            }
        }
        /* wake up now and then to reap; never block in accept4 */
        r = poll(&pfd, 1, QNTB_PING_MS);
        if (r < 0 && errno != EINTR) {
            g_usleep(100 * 1000);
        }
        if (r <= 0) {
            continue;
        }
        fd = accept4(s->listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (!qatomic_read(&s->stopping)) {
                g_usleep(100 * 1000);
            }
            continue;
        }
        c = qntb_conn_new(s, fd, NULL, -1);
        if (!c) {
            break;
        }
        a = g_new0(QntbAccepted, 1);
        a->c = c;
        qemu_thread_create(&a->thread, "qntb-rx", qntb_accepted_thread, a,
                           QEMU_THREAD_JOINABLE);
        QLIST_INSERT_HEAD(&list, a, next);
    }
    QLIST_FOREACH_SAFE(a, &list, next, next) {
        qemu_thread_join(&a->thread);
        QLIST_REMOVE(a, next);
        g_free(a);
    }
}

static void *qntb_link_thread(void *opaque)
{
    QntbLinker *l = opaque;

    if (!l->s->fabric) {
        qntb_link_two_node(l->s);
    } else if (l->port < 0) {
        qntb_link_listen(l->s);
    } else {
        qntb_link_connect(l->s, l->port);
    }
    return NULL;
}

/* ---- DMA engine (SPEC §9) ------------------------------------------------ */

static uint64_t qntb_ring_addr(QntbDmaChan *c, uint32_t idx)
{
    return c->ring_base + (uint64_t)(idx & (c->ring_size - 1)) * QNTB_DESC_SIZE;
}

/* Under lock. */
static void qntb_dma_fail(QntbState *s, QntbDmaChan *c, uint32_t code)
{
    if (code >= QNTB_DMA_ERR_DESC && code <= QNTB_DMA_ERR_LINK && c->busy) {
        uint8_t st[4];

        stl_le_p(st, 2);
        qntb_ram_rw(s, qntb_ring_addr(c, c->tail) + offsetof(QntbDesc, status),
                    st, 4, true);
    }
    c->err = true;
    c->err_info = code;
    c->busy = false;
    c->gen++;                   /* a chunk in flight is abandoned */
    qntb_raise_event(s, QNTB_EVT_DMA_ERR);
}

static uint32_t qntb_desc_check(QntbState *s, const QntbDesc *d)
{
    if ((d->flags & ~(DESC_IRQ | DESC_SRC_MW | DESC_DST_MW)) ||
        d->len == 0 || d->len > QNTB_DMA_MAX_LEN ||
        ((d->flags & DESC_SRC_MW) && (d->flags & DESC_DST_MW)) ||
        ((d->flags & DESC_SRC_MW) && d->src_mw >= s->n_out) ||
        ((d->flags & DESC_DST_MW) && d->dst_mw >= s->n_out)) {
        return QNTB_DMA_ERR_DESC;
    }
    if ((!(d->flags & DESC_SRC_MW) && d->src + d->len < d->src) ||
        (!(d->flags & DESC_DST_MW) && d->dst + d->len < d->dst)) {
        return QNTB_DMA_ERR_LOCAL;
    }
    return QNTB_OK;
}

static bool qntb_dma_runnable(QntbDmaChan *c)
{
    return c->enabled && !c->err && (c->busy || c->head != c->tail);
}

/*
 * x-dma-chunk-delay-ms: rest before the chunk writes its data, in flight and
 * without a lock. Who has to wait for the chunk then visibly does, or the
 * data comes visibly late.
 */
static void qntb_dma_rest(QntbState *s)
{
    if (unlikely(s->dma_chunk_delay_ms)) {
        g_usleep(s->dma_chunk_delay_ms * 1000);
    }
}

/*
 * Under lock: process one chunk of channel @c. Drops the lock while the
 * data moves. Returns after the chunk, whatever happened.
 */
static void qntb_dma_step(QntbState *s, QntbDmaChan *c)
{
    QntbPeer *p = NULL;
    QntbDesc *d = &c->cur;
    uint32_t code = QNTB_OK, gen, tag = 0, chunk, fgen = 0;
    uint64_t src, dst, moff = 0;
    bool src_mw, dst_mw, fast = false;
    QntbFastMw *fm = NULL;
    QntbConn *conn = NULL;

    if (!qntb_bme(s)) {
        c->busy = false;        /* SPEC §2: no status, TAIL stays */
        qntb_dma_fail(s, c, QNTB_DMA_ERR_BME);
        return;
    }
    if (!c->busy) {
        uint8_t raw[QNTB_DESC_SIZE];

        if (c->head - c->tail > c->ring_size) {
            qntb_dma_fail(s, c, QNTB_DMA_ERR_HEAD);
            return;
        }
        if (!qntb_ram_rw(s, qntb_ring_addr(c, c->tail), raw, sizeof(raw),
                         false)) {
            qntb_dma_fail(s, c, QNTB_DMA_ERR_RING);
            return;
        }
        memcpy(d, raw, sizeof(*d));
        c->busy = true;
        c->done = 0;
        code = qntb_desc_check(s, d);
        if (code) {
            qntb_dma_fail(s, c, code);
            return;
        }
    }

    src_mw = d->flags & DESC_SRC_MW;
    dst_mw = d->flags & DESC_DST_MW;
    if (src_mw || dst_mw) {
        /* the peer that the outbound window reaches */
        p = qntb_out_peer(s, src_mw ? d->src_mw : d->dst_mw);
        if (!p->up) {
            qntb_peer_dropped(p);    /* sender check, §7.4 */
            qntb_dma_fail(s, c, QNTB_DMA_ERR_LINK);
            return;
        }
        tag = p->peer_accept;
    }
    chunk = MIN(d->len - c->done, QNTB_DMA_CHUNK);
    src = d->src + c->done;
    dst = d->dst + c->done;
    gen = c->gen;

    /* through the mapping if the window is live and covers the chunk */
    if ((src_mw || dst_mw) && s->fast_local) {
        fm = &s->fast[src_mw ? d->src_mw : d->dst_mw];
        moff = src_mw ? src : dst;
        qemu_mutex_lock(&s->fast_lock);
        if (qatomic_read(&fm->live) && fm->mapped && moff < fm->mapped_size) {
            uint32_t big = MIN(d->len - c->done, QNTB_DMA_FAST_CHUNK);

            if (big <= fm->mapped_size - moff) {
                chunk = big;
                fgen = fm->gen;
                fast = true;
                qatomic_inc(&fm->dma_users);    /* a remap waits for us */
            }
        }
        qemu_mutex_unlock(&s->fast_lock);
    }
    c->inflight = true;
    c->inflight_gen = gen;
    if (p && !fast) {
        /* the call goes out on this connection, and qntb_dma_wait drops it */
        qemu_mutex_lock(&s->tx_lock);
        conn = p->conn ? qntb_conn_ref(p->conn) : NULL;
        qemu_mutex_unlock(&s->tx_lock);
    }
    c->inflight_conn = conn;
    qemu_mutex_unlock(&s->lock);

    if (fast) {
        /*
         * Directly between local RAM and the peer's RAM. A revoke during the
         * copy sends the rest to the all-ones file, and gen tells us.
         */
        qntb_dma_rest(s);
        if (src_mw ? !qntb_ram_rw(s, dst, fm->va + moff, chunk, true)
                   : !qntb_ram_rw(s, src, fm->va + moff, chunk, false)) {
            code = QNTB_DMA_ERR_LOCAL;
        }
        smp_mb();
        if (qatomic_read(&fm->gen) != fgen) {
            code = QNTB_DMA_ERR_MW;     /* the window closed (SPEC §9.5) */
        }
        qatomic_dec(&fm->dma_users);
    } else if (src_mw) {
        QntbMwOp op = { .accept = tag, .mw = d->src_mw, .len = chunk,
                        .off = src };

        qntb_call_conn(p, conn, QNTB_MSG_MW_RD, &op, sizeof(op), NULL, 0,
                       c->buf, chunk, &code);
    } else if (!qntb_ram_rw(s, src, c->buf, chunk, false)) {
        code = QNTB_DMA_ERR_LOCAL;
    }
    if (code == QNTB_OK && !fast) {
        qntb_dma_rest(s);
        if (dst_mw) {
            QntbMwOp op = { .accept = tag, .mw = d->dst_mw, .len = chunk,
                            .off = dst };

            /* acked: the data is in peer memory before status is written */
            qntb_call_conn(p, conn, QNTB_MSG_MW_WR, &op, sizeof(op),
                           c->buf, chunk, NULL, 0, &code);
        } else if (!qntb_ram_rw(s, dst, c->buf, chunk, true)) {
            code = QNTB_DMA_ERR_LOCAL;
        }
    }

    qemu_mutex_lock(&s->lock);
    c->inflight = false;
    c->inflight_conn = NULL;
    qntb_conn_put(conn);
    qemu_cond_broadcast(&s->dma_cond);
    if (c->gen != gen || !c->enabled) {
        return;                 /* stopped or reset meanwhile: abandon */
    }
    if (!qntb_bme(s)) {
        c->busy = false;        /* BME went to 0: no status, TAIL stays */
        qntb_dma_fail(s, c, QNTB_DMA_ERR_BME);
        return;
    }
    if (code == QNTB_DMA_ERR_MW && fast && !p->up) {
        code = QNTB_DMA_ERR_LINK;       /* cut off by our own link going down */
    }
    if (code) {
        qntb_dma_fail(s, c, code);
        return;
    }
    c->done += chunk;
    if (c->done == d->len) {
        uint8_t st[4];

        /* SPEC §9.4: data, then status, then TAIL, then the interrupt. */
        smp_mb();
        stl_le_p(st, 1);
        if (!qntb_ram_rw(s, qntb_ring_addr(c, c->tail) +
                         offsetof(QntbDesc, status), st, 4, true)) {
            c->busy = false;
            qntb_dma_fail(s, c, QNTB_DMA_ERR_RING);
            return;
        }
        c->tail++;
        c->busy = false;
        if (d->flags & DESC_IRQ) {
            qntb_raise_event(s, QNTB_EVT_DMA_DONE);
        }
    }
}

/*
 * The dma thread of one channel. It is the only one that starts chunks of
 * the channel, one at a time: after a stop, a reset or an error the next
 * chunk waits until the abandoned one is over.
 */
static void *qntb_dma_thread(void *opaque)
{
    QntbDmaChan *c = opaque;
    QntbState *s = c->s;

    rcu_register_thread();      /* qntb_ram_rw() uses RCU */
    qntb_in_dma_thread = true;
    qemu_mutex_lock(&s->lock);
    while (!qatomic_read(&s->stopping)) {
        if (qntb_dma_runnable(c)) {
            qntb_dma_step(s, c);
        } else {
            qemu_cond_wait(&c->work, &s->lock);
        }
    }
    qemu_mutex_unlock(&s->lock);
    rcu_unregister_thread();
    return NULL;
}

/*
 * Under lock: must a wait for the DMA chunks in flight wait for channel @c?
 * @any: for every chunk; otherwise for the chunk of a stopped channel (gen
 * moves on stop, reset and error, even if the channel runs again since).
 */
static bool qntb_dma_pending(QntbState *s, QntbDmaChan *c, bool any)
{
    return c->inflight &&
           (any || c->inflight_gen != c->gen || !qntb_bme(s));
}

/*
 * Under lock, past the deadline of qntb_dma_wait(): handle the connection
 * that the chunk of channel @c waits on as one that missed its deadline. The
 * chunk's call fails as soon as the connection has ended. Several channels
 * may wait on one connection.
 */
static void qntb_dma_give_up(QntbState *s, QntbDmaChan *c)
{
    QntbConn *conn = c->inflight_conn;      /* valid while in flight */
    g_autofree char *who = NULL;

    if (!conn || conn->dma_gave_up) {
        return;         /* a copy between mapped RAM ends by itself */
    }
    conn->dma_gave_up = true;
    who = s->fabric ? g_strdup_printf(" port %u", conn->peer->port) : NULL;
    qntb_log(s, QNTB_LOG_ERROR, "qntb: a DMA chunk to the peer%s did not end "
             "within call-timeout-ms (%u ms), dropping the link", who ?: "",
             s->call_timeout_ms);
    qntb_call_failed(conn->peer, conn, true);
    qntb_conn_drop(conn);
}

/*
 * Under lock, with the BQL held: wait until no chunk of any channel is
 * moving (@any) or, if not @any, none of a stopped channel. Every chunk's
 * call ends at its deadline; as a safety net the wait itself is bounded by
 * call-timeout-ms too. That is one deadline for all channels together: the
 * chunks in flight run at the same time, and no stopped channel starts a
 * new one meanwhile. With call-timeout-ms 0 (the two-node default) the wait
 * has no bound.
 */
static void qntb_dma_wait(QntbState *s, bool any)
{
    int64_t deadline = qntb_now_ms() + s->call_timeout_ms;

    for (;;) {
        int64_t left = deadline - qntb_now_ms();
        bool busy = false;

        for (unsigned i = 0; i < s->dma_channels; i++) {
            QntbDmaChan *c = &s->dma[i];

            if (!qntb_dma_pending(s, c, any)) {
                continue;
            }
            busy = true;
            if (s->call_timeout_ms && left <= 0) {
                qntb_dma_give_up(s, c);
            }
        }
        if (!busy) {
            return;
        }
        if (!s->call_timeout_ms) {
            qemu_cond_wait(&s->dma_cond, &s->lock);
        } else {
            qemu_cond_timedwait(&s->dma_cond, &s->lock, left > 0 ? left : 100);
        }
    }
}

/*
 * Under lock: wait until no chunk of a stopped channel is still moving, so
 * that the effect of CTRL.ENABLE = 0, RESET or BME = 0 is guaranteed when a
 * BAR0 read returns (SPEC §4, §9.6).
 */
static void qntb_dma_barrier(QntbState *s)
{
    qntb_dma_wait(s, false);
}

static void qntb_dma_chan_reset(QntbDmaChan *c)
{
    c->enabled = false;
    c->head = c->tail = 0;
    c->err = false;
    c->err_info = 0;
    c->busy = false;
    c->done = 0;
    c->gen++;
}

static uint32_t qntb_dma_read(QntbState *s, unsigned ci, uint32_t field)
{
    QntbDmaChan *c = &s->dma[ci];

    switch (field) {
    case QNTB_DMA_RING_BASE:        return (uint32_t)c->ring_base;
    case QNTB_DMA_RING_BASE + 4:    return c->ring_base >> 32;
    case QNTB_DMA_RING_SIZE:        return c->ring_size;
    case QNTB_DMA_CTRL:             return c->enabled ? 1 : 0;
    case QNTB_DMA_HEAD:             return c->head;
    case QNTB_DMA_TAIL:             return c->tail;
    case QNTB_DMA_STATUS:
        return (c->err ? 2 : 0) |
               (!c->err && !c->busy && c->head == c->tail ? 1 : 0);
    case QNTB_DMA_ERR_INFO:         return c->err_info;
    default:                        return 0;
    }
}

static void qntb_dma_write(QntbState *s, unsigned ci, uint32_t field,
                           uint32_t val)
{
    QntbDmaChan *c = &s->dma[ci];

    switch (field) {
    case QNTB_DMA_RING_BASE:
        if (!c->enabled) {
            c->ring_base = deposit64(c->ring_base, 0, 32, val);
        }
        break;
    case QNTB_DMA_RING_BASE + 4:
        if (!c->enabled) {
            c->ring_base = deposit64(c->ring_base, 32, 32, val);
        }
        break;
    case QNTB_DMA_RING_SIZE:
        if (!c->enabled) {
            c->ring_size = val;
        }
        break;
    case QNTB_DMA_CTRL:
        if (val & 2) {                      /* RESET, synchronous */
            qntb_dma_chan_reset(c);
            break;
        }
        if (!(val & 1)) {
            c->enabled = false;             /* chunk in progress abandoned */
            c->busy = false;
            c->gen++;
            break;
        }
        if (c->enabled || c->err) {
            break;
        }
        if (c->ring_base % 64 || c->ring_size < 2 || c->ring_size > 4096 ||
            (c->ring_size & (c->ring_size - 1)) ||
            c->ring_base + (uint64_t)QNTB_DESC_SIZE * c->ring_size <
            c->ring_base ||
            c->head - c->tail > c->ring_size) {
            qntb_dma_fail(s, c, QNTB_DMA_ERR_CONFIG);
            break;
        }
        c->enabled = true;
        qemu_cond_signal(&c->work);
        break;
    case QNTB_DMA_HEAD:
        if (c->err) {
            break;
        }
        if (val - c->tail > c->ring_size || (c->busy && val == c->tail)) {
            qntb_dma_fail(s, c, QNTB_DMA_ERR_HEAD);   /* value not stored */
            break;
        }
        c->head = val;
        qemu_cond_signal(&c->work);
        break;
    default:
        break;
    }
}

/* ---- BAR0 registers ----------------------------------------------------- */

static void qntb_reset_bar0(QntbState *s)
{
    for (unsigned i = 0; i < s->n_peers; i++) {
        QntbPeer *p = &s->peers[i];

        if (p->up) {
            /* SPEC §8: the link drops; LINK_GEN counts it, events cleared */
            p->up = false;
            p->link_gen++;
            p->down_since_ms = qntb_now_ms();
            if (s->link_dwell_ms) {
                /* the STATE sent below says held; this one says it ends */
                timer_mod(p->link_timer, p->down_since_ms + s->link_dwell_ms);
            }
            qntb_fast_apply_peer(p);
        }
    }
    qntb_any_up_update(s);
    s->peer_sel = 0;
    s->peer_link_chg = 0;
    s->peer_drop_mask = 0;
    s->dev_status = 0;
    s->link_ctrl = 0;
    s->event_status = 0;
    s->evt_lag_bits = 0;            /* a lagged event must not outlive reset */
    timer_del(s->evt_lag_timer);
    s->event_mask = qntb_evt_all(s);
    qntb_msg_reset(s);
    s->db_status = 0;
    s->db_mask = qntb_db_valid(s);
    memset(s->spad, 0, sizeof(s->spad));
    memset(s->mw, 0, sizeof(s->mw));
    for (unsigned c = 0; c < QNTB_MAX_DMA_CHANS; c++) {
        qntb_dma_chan_reset(&s->dma[c]);
        s->dma[c].ring_base = 0;
        s->dma[c].ring_size = 0;
    }
    s->irq_pending[0] = s->irq_pending[1] = 0;
    s->accept++;                    /* drop operations from before (§13.7) */
    for (unsigned i = 0; i < s->n_peers; i++) {
        qntb_send_state(&s->peers[i], qntb_now_ms());
        qntb_fast_offer(&s->peers[i]);
    }
}

/*
 * Under lock: a register of the MW block of inbound slot (@p, @w). Two-node
 * mode: MW[w], which also describes outbound window w (BAR, SIZE). Fabric
 * mode: IN_MW[pidx][w], where BAR reads 0 (OUT_MW describes the outbound
 * windows) and SIZE is the size of the sender's window w.
 */
static uint32_t qntb_mw_reg_read(QntbState *s, QntbPeer *p, unsigned w,
                                 uint32_t field)
{
    QntbMw *mw = qntb_slot(s, p, w);
    uint64_t size = qntb_out_size(s, w);

    switch (field) {
    case QNTB_MW_BAR:
        return s->fabric ? 0 : w == 0 ? QNTB_BAR_MW0 : QNTB_BAR_MW1;
    case QNTB_MW_SIZE:          return (uint32_t)size;
    case QNTB_MW_SIZE + 4:      return size >> 32;
    case QNTB_MW_XLAT_ALIGN:    return qntb_slot_align(s, w);
    case QNTB_MW_XLAT_SIZE_ALIGN: return 4 * KiB;
    case QNTB_MW_XLAT_ADDR:     return (uint32_t)mw->xlat_addr;
    case QNTB_MW_XLAT_ADDR + 4: return mw->xlat_addr >> 32;
    case QNTB_MW_XLAT_SIZE:     return (uint32_t)mw->xlat_size;
    case QNTB_MW_XLAT_SIZE + 4: return mw->xlat_size >> 32;
    case QNTB_MW_XLAT_CTRL:     return mw->enabled ? QNTB_XLAT_ENABLE : 0;
    case QNTB_MW_XLAT_STATUS:
        return (mw->enabled ? QNTB_XLAT_ACTIVE : 0) |
               (mw->err ? QNTB_XLAT_ERR : 0);
    default:                    return 0;
    }
}

/* Under lock, fabric mode: a register of OUT_MW[@o]. */
static uint32_t qntb_out_mw_read(QntbState *s, unsigned o, uint32_t field)
{
    uint64_t off = qntb_out_offset(s, o), size = qntb_out_size(s, o);

    switch (field) {
    case QNTB_OUT_MW_BAR:
        return qntb_out_kind(s, o) ? QNTB_BAR_MW1 : QNTB_BAR_MW0;
    case QNTB_OUT_MW_TARGET:
        return qntb_out_pidx(s, o) | o << QNTB_OUT_MW_TARGET_WIN_SHIFT;
    case QNTB_OUT_MW_OFFSET:    return (uint32_t)off;
    case QNTB_OUT_MW_OFFSET + 4: return off >> 32;
    case QNTB_OUT_MW_SIZE:      return (uint32_t)size;
    case QNTB_OUT_MW_SIZE + 4:  return size >> 32;
    default:                    return 0;
    }
}

/* Under lock, fabric mode: the registers from 0x800 up (0 if none). */
static uint32_t qntb_fabric_read(QntbState *s, uint32_t off)
{
    if (off >= QNTB_REG_IN_MW_BASE && off < QNTB_REG_IN_MW_BASE +
        QNTB_REG_IN_MW_STRIDE * s->n_peers * s->n_out) {
        unsigned k = (off - QNTB_REG_IN_MW_BASE) / QNTB_REG_IN_MW_STRIDE;

        return qntb_mw_reg_read(s, &s->peers[k / s->n_out], k % s->n_out,
                                (off - QNTB_REG_IN_MW_BASE) %
                                QNTB_REG_IN_MW_STRIDE);
    }
    if (off >= QNTB_REG_OUT_MW_BASE &&
        off < QNTB_REG_OUT_MW_BASE + QNTB_REG_OUT_MW_STRIDE * s->n_out) {
        return qntb_out_mw_read(s, (off - QNTB_REG_OUT_MW_BASE) /
                                QNTB_REG_OUT_MW_STRIDE,
                                (off - QNTB_REG_OUT_MW_BASE) %
                                QNTB_REG_OUT_MW_STRIDE);
    }
    if (off >= QNTB_REG_PEER_BASE &&
        off < QNTB_REG_PEER_BASE + QNTB_REG_PEER_STRIDE * s->n_peers) {
        QntbPeer *p = &s->peers[(off - QNTB_REG_PEER_BASE) /
                                QNTB_REG_PEER_STRIDE];

        switch ((off - QNTB_REG_PEER_BASE) % QNTB_REG_PEER_STRIDE) {
        case QNTB_PEER_PORT:        return p->port;
        case QNTB_PEER_LINK_GEN:    return p->link_gen;
        case QNTB_PEER_CFG:         return p->cfg_diff;
        default:                    return 0;
        }
    }
    switch (off) {
    case QNTB_REG_PORT:         return s->port;
    case QNTB_REG_PEER_SEL:     return s->peer_sel;
    case QNTB_REG_PORTS:        return s->ports;
    case QNTB_REG_PEER_COUNT:   return s->n_peers;
    case QNTB_REG_LINK_UP_MASK: return qntb_peer_mask(s, qntb_peer_up);
    case QNTB_REG_PRESENT_MASK: return qntb_peer_mask(s, qntb_peer_present);
    case QNTB_REG_ENABLED_MASK: return qntb_peer_mask(s, qntb_peer_enabled);
    case QNTB_REG_MISMATCH_MASK: return qntb_peer_mask(s, qntb_peer_mismatch);
    case QNTB_REG_PEER_LINK_CHG: return s->peer_link_chg;
    case QNTB_REG_PEER_DROP_MASK: return s->peer_drop_mask;
    case QNTB_REG_OUT_MW_COUNT: return s->n_out;
    case QNTB_REG_IN_MW_PER_PEER: return s->n_out;
    case QNTB_REG_MSG_COUNT:    return s->msg_count;
    default:
        /* the other message registers: reserved with msg=off */
        return s->msg_count ? qntb_msg_read(s, off) : 0;
    }
}

static uint32_t qntb_reg_read(QntbState *s, uint32_t off)
{
    if (off >= QNTB_REG_SPAD && off < QNTB_REG_SPAD + 4 * s->spads) {
        return s->spad[(off - QNTB_REG_SPAD) / 4];
    }
    if (off >= QNTB_REG_MW_BASE &&
        off < QNTB_REG_MW_BASE + QNTB_REG_MW_STRIDE * s->mw_count) {
        unsigned i = (off - QNTB_REG_MW_BASE) / QNTB_REG_MW_STRIDE;

        return qntb_mw_reg_read(s, qntb_peer0(s), i,
                                (off - QNTB_REG_MW_BASE) % QNTB_REG_MW_STRIDE);
    }
    if (off >= QNTB_REG_DMA_BASE &&
        off < QNTB_REG_DMA_BASE + QNTB_REG_DMA_STRIDE * s->dma_channels) {
        return qntb_dma_read(s, (off - QNTB_REG_DMA_BASE) / QNTB_REG_DMA_STRIDE,
                             (off - QNTB_REG_DMA_BASE) % QNTB_REG_DMA_STRIDE);
    }

    if (s->fabric && off >= QNTB_REG_PORT) {
        return qntb_fabric_read(s, off);
    }

    switch (off) {
    case QNTB_REG_MAGIC:        return QNTB_MAGIC;
    case QNTB_REG_VERSION:
        return s->fabric ? QNTB_VERSION_FABRIC : QNTB_VERSION;
    case QNTB_REG_FEATURES:
        return QNTB_FEAT_SPAD | QNTB_FEAT_PEER_SPAD_READ |
               (s->dma_channels ? QNTB_FEAT_DMA : 0) |
               (s->msi_fwd ? QNTB_FEAT_MSI_FWD : 0) |
               (s->fabric ? QNTB_FEAT_FABRIC : 0) |
               (s->msg_count ? QNTB_FEAT_MSG : 0);
    case QNTB_REG_DEV_STATUS:   return s->dev_status;
    case QNTB_REG_LINK_CTRL:    return s->link_ctrl;
    case QNTB_REG_LINK_STATUS:  return qntb_link_status(s);
    case QNTB_REG_EVENT_STATUS: return s->event_status;
    case QNTB_REG_EVENT_MASK:   return s->event_mask;
    case QNTB_REG_LINK_GEN:
        return s->fabric ? s->any_up_gen : qntb_peer0(s)->link_gen;
    case QNTB_REG_DB_VALID:     return (uint32_t)qntb_db_valid(s);
    case QNTB_REG_DB_VALID + 4: return qntb_db_valid(s) >> 32;
    case QNTB_REG_DB_STATUS:    return (uint32_t)s->db_status;
    case QNTB_REG_DB_STATUS + 4: return s->db_status >> 32;
    case QNTB_REG_DB_MASK:      return (uint32_t)s->db_mask;
    case QNTB_REG_DB_MASK + 4:  return s->db_mask >> 32;
    case QNTB_REG_DB_VEC_COUNT: return s->db_vectors;
    case QNTB_REG_MSIX_SPARE:   return qntb_n_spare(s);
    case QNTB_REG_SPAD_COUNT:   return s->spads;
    case QNTB_REG_MW_COUNT:     return s->mw_count;
    case QNTB_REG_DMA_CHAN_COUNT: return s->dma_channels;
    default:                    return 0;
    }
}

/* XLAT_CTRL of inbound slot (@p, @w). */
static void qntb_xlat_ctrl(QntbState *s, QntbPeer *p, unsigned w, uint32_t val)
{
    QntbMw *mw = qntb_slot(s, p, w);

    if (!(val & QNTB_XLAT_ENABLE)) {
        /*
         * SPEC §7.2: later peer accesses are dropped. Inbound accesses are
         * applied under s->lock, so none is in progress once we hold it.
         */
        mw->enabled = false;
        mw->err = false;
        /* REVOKE goes ahead of the next SYNC */
        qntb_fast_offer(p);
        return;
    }
    if (mw->enabled) {
        return;
    }
    if (mw->xlat_addr % qntb_slot_align(s, w) || mw->xlat_size % (4 * KiB) ||
        mw->xlat_size == 0 || mw->xlat_size > qntb_out_size(s, w) ||
        mw->xlat_addr + mw->xlat_size < mw->xlat_addr) {
        mw->err = true;
        return;
    }
    mw->enabled = true;
    mw->err = false;
    qntb_fast_offer(p);
}

/*
 * Under lock: PEER_DB_SET. Fabric mode rings every peer whose link is up
 * (Linux peer_db_set names no peer; clients split the bits among the
 * ports). A peer that is down gets nothing, now or later. If the doorbell
 * reaches at least one peer, that is not a dropped operation: no
 * PEER_DROP. If it reaches none (our link disabled, or every peer down:
 * the fabric's UP, the OR over the peers, is 0), it is dropped for every
 * peer (SPEC §7.4). Two-node mode: dropped if the one peer is down.
 */
static void qntb_peer_db(QntbState *s, uint64_t bits)
{
    bool reached = false;

    for (unsigned i = 0; i < s->n_peers; i++) {
        QntbPeer *p = &s->peers[i];
        QntbDbSet d = { .accept = p->peer_accept, .bits = bits };

        if (!p->up) {
            continue;
        }
        qntb_send(p, QNTB_MSG_DB_SET, &d, sizeof(d), NULL, 0);
        s->posted_mask |= 1u << p->idx;
        reached = true;
    }
    for (unsigned i = 0; i < s->n_peers && !reached; i++) {
        qntb_peer_dropped(&s->peers[i]);
    }
}

/*
 * Under lock: the peer that PEER_SPAD reaches. Two-node mode: the peer;
 * fabric mode: the one PEER_SEL selects, NULL if it selects none (can't
 * happen: qntb_reg_write() ignores an invalid PEER_SEL).
 */
static QntbPeer *qntb_spad_peer(QntbState *s)
{
    if (!s->fabric) {
        return qntb_peer0(s);
    }
    return s->peer_sel < s->n_peers ? &s->peers[s->peer_sel] : NULL;
}

/* Under lock: write a register of the MW block of inbound slot (@p, @w). */
static void qntb_mw_reg_write(QntbState *s, QntbPeer *p, unsigned w,
                              uint32_t field, uint32_t val)
{
    QntbMw *mw = qntb_slot(s, p, w);

    switch (field) {
    case QNTB_MW_XLAT_ADDR:
        if (!mw->enabled) {
            mw->xlat_addr = deposit64(mw->xlat_addr, 0, 32, val);
        }
        break;
    case QNTB_MW_XLAT_ADDR + 4:
        if (!mw->enabled) {
            mw->xlat_addr = deposit64(mw->xlat_addr, 32, 32, val);
        }
        break;
    case QNTB_MW_XLAT_SIZE:
        if (!mw->enabled) {
            mw->xlat_size = deposit64(mw->xlat_size, 0, 32, val);
        }
        break;
    case QNTB_MW_XLAT_SIZE + 4:
        if (!mw->enabled) {
            mw->xlat_size = deposit64(mw->xlat_size, 32, 32, val);
        }
        break;
    case QNTB_MW_XLAT_CTRL:
        qntb_xlat_ctrl(s, p, w, val);
        break;
    }
}

static void qntb_reg_write(QntbState *s, uint32_t off, uint32_t val)
{
    QntbPeer *p = qntb_peer0(s);

    if (off >= QNTB_REG_SPAD && off < QNTB_REG_SPAD + 4 * s->spads) {
        s->spad[(off - QNTB_REG_SPAD) / 4] = val;
        return;
    }
    if (off >= QNTB_REG_PEER_SPAD && off < QNTB_REG_PEER_SPAD + 4 * s->spads) {
        QntbSpadWr w = { .idx = (off - QNTB_REG_PEER_SPAD) / 4, .val = val };

        p = qntb_spad_peer(s);
        if (!p) {
            /*
             * PEER_SEL selects no peer. Unreachable: reset sets it to 0
             * and a write of an invalid index is ignored. Dropped, with
             * no PEER_DROP, as there is no peer to name in PEER_DROP_MASK.
             */
            return;
        }
        w.accept = p->peer_accept;
        if (!p->up) {
            qntb_peer_dropped(p);
            return;
        }
        qntb_send(p, QNTB_MSG_SPAD_WR, &w, sizeof(w), NULL, 0);
        s->posted_mask |= 1u << p->idx;
        return;
    }
    if (off >= QNTB_REG_MW_BASE &&
        off < QNTB_REG_MW_BASE + QNTB_REG_MW_STRIDE * s->mw_count) {
        qntb_mw_reg_write(s, p, (off - QNTB_REG_MW_BASE) / QNTB_REG_MW_STRIDE,
                          (off - QNTB_REG_MW_BASE) % QNTB_REG_MW_STRIDE, val);
        return;
    }
    if (s->fabric && off >= QNTB_REG_IN_MW_BASE && off < QNTB_REG_IN_MW_BASE +
        QNTB_REG_IN_MW_STRIDE * s->n_peers * s->n_out) {
        unsigned k = (off - QNTB_REG_IN_MW_BASE) / QNTB_REG_IN_MW_STRIDE;

        qntb_mw_reg_write(s, &s->peers[k / s->n_out], k % s->n_out,
                          (off - QNTB_REG_IN_MW_BASE) % QNTB_REG_IN_MW_STRIDE,
                          val);
        return;
    }
    if (off >= QNTB_REG_DMA_BASE &&
        off < QNTB_REG_DMA_BASE + QNTB_REG_DMA_STRIDE * s->dma_channels) {
        qntb_dma_write(s, (off - QNTB_REG_DMA_BASE) / QNTB_REG_DMA_STRIDE,
                       (off - QNTB_REG_DMA_BASE) % QNTB_REG_DMA_STRIDE, val);
        return;
    }

    if (s->fabric) {
        switch (off) {
        case QNTB_REG_PEER_SEL:
            if (val < s->n_peers) {
                s->peer_sel = val;
            }
            return;
        case QNTB_REG_PEER_LINK_CHG:
            s->peer_link_chg &= ~val;
            return;
        case QNTB_REG_PEER_DROP_MASK:
            s->peer_drop_mask &= ~val;
            return;
        }
        if (s->msg_count && off >= QNTB_REG_MSG_STS &&
            off < QNTB_REG_MSG_OUT_BASE + QNTB_REG_MSG_STRIDE * QNTB_MSG_REGS) {
            qntb_msg_write(s, off, val);
            return;
        }
    }

    switch (off) {
    case QNTB_REG_DEV_STATUS:
        s->dev_status &= ~val;
        break;
    case QNTB_REG_LINK_CTRL: {
        bool was = s->link_ctrl & QNTB_LINK_ENABLE;

        s->link_ctrl = val & QNTB_LINK_ENABLE;
        if (!was && (s->link_ctrl & QNTB_LINK_ENABLE)) {
            s->accept++;
        }
        for (unsigned i = 0; i < s->n_peers; i++) {
            p = &s->peers[i];
            /*
             * A disable that takes the link down with a hold-off: the
             * STATE that qntb_update_link sends says enable = 0 as well.
             */
            if (was != !!(s->link_ctrl & QNTB_LINK_ENABLE) &&
                !(was && p->up && s->link_dwell_ms)) {
                qntb_send_state(p, qntb_now_ms());
            }
            qntb_update_link(p);
            qntb_fast_offer(p);
        }
        break;
    }
    case QNTB_REG_EVENT_STATUS:
        s->event_status &= ~val;
        break;
    case QNTB_REG_EVENT_MASK: {
        uint32_t before = s->event_status & ~s->event_mask;

        s->event_mask = val & qntb_evt_all(s);
        if ((s->event_status & ~s->event_mask) & ~before) {
            qntb_trigger(s, QNTB_VEC_EVENT);
        }
        break;
    }
    case QNTB_REG_RESET:
        if (val == QNTB_RESET_KEY) {
            qntb_reset_bar0(s);
            for (unsigned i = 0; i < s->n_peers; i++) {
                qntb_update_link(&s->peers[i]);
            }
        }
        break;
    case QNTB_REG_DB_STATUS:
        s->db_status &= ~(uint64_t)val;
        break;
    case QNTB_REG_DB_STATUS + 4:
        s->db_status &= ~((uint64_t)val << 32);
        break;
    case QNTB_REG_DB_MASK_SET:
        s->db_mask |= (uint64_t)val & qntb_db_valid(s);
        break;
    case QNTB_REG_DB_MASK_SET + 4:
        s->db_mask |= ((uint64_t)val << 32) & qntb_db_valid(s);
        break;
    case QNTB_REG_DB_MASK_CLR:
        qntb_db_mask_clear(s, val);
        break;
    case QNTB_REG_DB_MASK_CLR + 4:
        qntb_db_mask_clear(s, (uint64_t)val << 32);
        break;
    case QNTB_REG_DB_SET:
        qntb_db_set_bits(s, val);
        break;
    case QNTB_REG_DB_SET + 4:
        qntb_db_set_bits(s, (uint64_t)val << 32);
        break;
    case QNTB_REG_PEER_DB_SET:
        qntb_peer_db(s, val);
        break;
    case QNTB_REG_PEER_DB_SET + 4:
        qntb_peer_db(s, (uint64_t)val << 32);
        break;
    default:
        break;
    }
}

/* 8-byte doorbell writes count as one write (SPEC §5.1). */
static bool qntb_reg_write_db64(QntbState *s, uint32_t off, uint64_t val)
{
    switch (off) {
    case QNTB_REG_DB_STATUS:
        s->db_status &= ~val;
        return true;
    case QNTB_REG_DB_MASK_SET:
        s->db_mask |= val & qntb_db_valid(s);
        return true;
    case QNTB_REG_DB_MASK_CLR:
        qntb_db_mask_clear(s, val);
        return true;
    case QNTB_REG_DB_SET:
        qntb_db_set_bits(s, val);
        return true;
    case QNTB_REG_PEER_DB_SET:
        qntb_peer_db(s, val);
        return true;
    default:
        return false;
    }
}

static bool qntb_bar0_valid(hwaddr addr, unsigned size)
{
    return (size == 4 || size == 8) && !(addr % size) &&
           addr + size <= QNTB_BAR0_SIZE;
}

/*
 * PEER_SPAD read: a SPAD_RD call to that one peer (fabric: the one PEER_SEL
 * selects). All ones if it is down or does not answer in time. The
 * barrier in qntb_bar0_read() comes first: a SYNC with every peer that has
 * a posted message in flight (after a doorbell that is all of them), then
 * the wait for the chunks of stopped DMA channels. Each call and that wait
 * have their own deadline. A peer that missed one is down and is not asked
 * again here, so it costs one deadline in the whole read; only a peer that
 * answers late, but in time, can be waited for in the SYNC and in this call
 * too (SPEC Annex A).
 */
static uint32_t qntb_peer_spad_read(QntbState *s, uint32_t idx)
{
    QntbPeer *p;
    QntbSpadRd r = { .idx = idx };
    uint32_t v = ~0u, code;

    qemu_mutex_lock(&s->lock);
    p = qntb_spad_peer(s);
    if (!p) {
        qemu_mutex_unlock(&s->lock);
        return ~0u;
    }
    if (!p->up) {
        qntb_peer_dropped(p);
        qemu_mutex_unlock(&s->lock);
        return ~0u;
    }
    qemu_mutex_unlock(&s->lock);
    if (!qntb_call(p, QNTB_MSG_SPAD_RD, &r, sizeof(r), NULL, 0, &v, sizeof(v),
                   &code) || code) {
        return ~0u;
    }
    return v;
}

/*
 * May a BAR handler still touch the device? Asked before any lock or state.
 *
 * A vCPU finds the region in the memory map under RCU and only then waits
 * for the BQL. If the device is unplugged meanwhile, the handler runs after
 * qntb_exit(): the object still exists (the old map holds a reference), its
 * locks, timers and threads do not. stopping is set with the BQL held, and
 * the handlers hold it from start to end (nothing they call releases it), so
 * the answer stays true until the handler returns.
 */
static bool qntb_gone(QntbState *s)
{
    return qatomic_read(&s->stopping);
}

static uint64_t qntb_bar0_read(void *opaque, hwaddr addr, unsigned size)
{
    QntbState *s = opaque;
    uint64_t ret = 0;

    if (qntb_gone(s)) {
        return ~0ULL;
    }
    /* SPEC §4: every read is a barrier, whatever it reads */
    qntb_sync(s);
    qemu_mutex_lock(&s->lock);
    qntb_dma_barrier(s);
    if (!qntb_bar0_valid(addr, size)) {
        s->dev_status |= QNTB_DEV_BAD_ACCESS;
        qemu_mutex_unlock(&s->lock);
        return size >= 8 ? ~0ULL : (1ULL << (8 * size)) - 1;
    }
    if (addr + size > QNTB_REG_PEER_SPAD &&
        addr < QNTB_REG_PEER_SPAD + 4 * s->spads) {
        qemu_mutex_unlock(&s->lock);
        /* PEER_SPAD is read from the peer, one 32-bit half at a time */
        for (unsigned i = 0; i < size; i += 4) {
            uint32_t off = addr + i, v;

            if (off >= QNTB_REG_PEER_SPAD &&
                off < QNTB_REG_PEER_SPAD + 4 * s->spads) {
                v = qntb_peer_spad_read(s, (off - QNTB_REG_PEER_SPAD) / 4);
            } else {
                qemu_mutex_lock(&s->lock);
                v = qntb_reg_read(s, off);
                qemu_mutex_unlock(&s->lock);
            }
            ret |= (uint64_t)v << (8 * i);
        }
        return ret;
    }
    /* both halves under one lock: no change between them (SPEC §4) */
    for (unsigned i = 0; i < size; i += 4) {
        ret |= (uint64_t)qntb_reg_read(s, addr + i) << (8 * i);
    }
    qemu_mutex_unlock(&s->lock);
    return ret;
}

/*
 * A posted message to a peer and a later direct store into a mapped window
 * onto that peer must stay in program order (SPEC §13.1, per pair). The
 * direct store can't wait, so while a window onto the peer is live the
 * message is made non-posted. @mask: the peers (pidx bits) sent to.
 */
static void qntb_order_posted(QntbState *s, uint32_t mask)
{
    uint32_t sync = 0;

    for (unsigned i = 0; i < s->n_peers; i++) {
        if ((mask & (1u << i)) && qntb_fast_any_live(&s->peers[i])) {
            sync |= 1u << i;
        }
    }
    if (sync) {
        qntb_sync_mask(s, sync);
    }
}

static void qntb_bar0_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    QntbState *s = opaque;
    uint32_t posted;

    if (qntb_gone(s)) {
        return;
    }
    qemu_mutex_lock(&s->lock);
    s->posted_mask = 0;
    if (!qntb_bar0_valid(addr, size)) {
        s->dev_status |= QNTB_DEV_BAD_ACCESS;
    } else if (size != 8 || !qntb_reg_write_db64(s, addr, val)) {
        for (unsigned i = 0; i < size; i += 4) {
            qntb_reg_write(s, addr + i, val >> (8 * i));
        }
    }
    posted = s->posted_mask;
    qemu_mutex_unlock(&s->lock);
    if (posted) {
        qntb_order_posted(s, posted);
    }
}

static const MemoryRegionOps qntb_bar0_ops = {
    .read = qntb_bar0_read,
    .write = qntb_bar0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

/* ---- MW BARs (outbound, SPEC §7.3) --------------------------------------- */

/*
 * Under lock: the outbound window that an access to MW BAR @b at @addr
 * hits, its index and the offset in it. Two-node mode: the BAR is the
 * window. Fabric mode: an access to the padding after the last window (the
 * BAR size is a power of two), or one that runs into the next window, is
 * dropped and sets BAD_ACCESS, like unmapped MW space.
 */
static bool qntb_mw_decode(QntbMwBar *b, hwaddr addr, unsigned size,
                           unsigned *o, uint64_t *off)
{
    QntbState *s = b->s;
    uint64_t wsize, j;

    if (!s->fabric) {
        *o = b->idx;
        *off = addr;
        return true;
    }
    wsize = s->mw_size[b->idx];
    j = addr / wsize;
    *off = addr % wsize;
    if (j >= s->n_peers || *off + size > wsize) {
        s->dev_status |= QNTB_DEV_BAD_ACCESS;
        return false;
    }
    *o = b->idx ? s->n_peers + j : j;
    return true;
}

static uint64_t qntb_mw_read(void *opaque, hwaddr addr, unsigned size)
{
    QntbMwBar *b = opaque;
    QntbState *s = b->s;
    QntbMwOp op = { .len = size };
    QntbPeer *p;
    uint8_t buf[8];
    uint32_t code;
    uint64_t off;
    unsigned o;

    if (qntb_gone(s)) {
        return ~0ULL;
    }
    qemu_mutex_lock(&s->lock);
    if (!qntb_mw_decode(b, addr, size, &o, &off)) {
        qemu_mutex_unlock(&s->lock);
        return ~0ULL;
    }
    p = qntb_out_peer(s, o);
    op.mw = o;
    op.off = off;
    if (!p->up) {
        qntb_peer_dropped(p);
        qemu_mutex_unlock(&s->lock);
        return ~0ULL;
    }
    op.accept = p->peer_accept;
    qemu_mutex_unlock(&s->lock);

    if (!qntb_call(p, QNTB_MSG_MW_RD, &op, sizeof(op), NULL, 0, buf, size,
                   &code)) {
        return ~0ULL;
    }
    return ldn_le_p(buf, size);     /* refused reads come back as all ones */
}

static void qntb_mw_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    QntbMwBar *b = opaque;
    QntbState *s = b->s;
    QntbMwOp op = { .id = 0, .len = size };
    QntbPeer *p;
    uint8_t buf[8];
    uint64_t off;
    unsigned o;

    if (qntb_gone(s)) {
        return;
    }
    stn_le_p(buf, size, val);
    qemu_mutex_lock(&s->lock);
    if (!qntb_mw_decode(b, addr, size, &o, &off)) {
        qemu_mutex_unlock(&s->lock);
        return;
    }
    p = qntb_out_peer(s, o);
    op.mw = o;
    op.off = off;
    if (!p->up) {
        qntb_peer_dropped(p);
        qemu_mutex_unlock(&s->lock);
        return;
    }
    op.accept = p->peer_accept;
    /* posted, and ordered with everything else this end sends */
    qntb_send(p, QNTB_MSG_MW_WR, &op, sizeof(op), buf, size);
    qemu_mutex_unlock(&s->lock);
    qntb_order_posted(s, 1u << p->idx);
}

static const MemoryRegionOps qntb_mw_ops = {
    .read = qntb_mw_read,
    .write = qntb_mw_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

/* ---- PCI glue ----------------------------------------------------------- */

static void qntb_write_config(PCIDevice *pd, uint32_t addr, uint32_t val,
                              int len)
{
    QntbState *s = QNTB(pd);

    pci_default_write_config(pd, addr, val, len);
    if (ranges_overlap(addr, len, PCI_COMMAND, 2)) {
        bool revoked = false;

        qemu_mutex_lock(&s->lock);
        /* BME changes what may be mapped */
        for (unsigned i = 0; i < s->n_peers; i++) {
            revoked |= qntb_fast_offer(&s->peers[i]);
        }
        qemu_mutex_unlock(&s->lock);
        if (revoked) {
            qntb_sync(s);       /* BME = 0 takes effect now, mappings too */
        }
    }
    if (ranges_overlap(addr, len, PCI_COMMAND, 2) && !qntb_bme(s)) {
        /* SPEC §2: BME = 0 stops DMA; wait for the chunks in flight. */
        qemu_mutex_lock(&s->lock);
        for (unsigned i = 0; i < s->dma_channels; i++) {
            QntbDmaChan *c = &s->dma[i];

            if (qntb_dma_runnable(c)) {
                c->busy = false;    /* no status written, TAIL stays */
                qntb_dma_fail(s, c, QNTB_DMA_ERR_BME);
            }
        }
        qntb_dma_barrier(s);
        qemu_mutex_unlock(&s->lock);
    }
}

static void qntb_reset(DeviceState *dev)
{
    QntbState *s = QNTB(dev);
    bool granted = false;

    qemu_mutex_lock(&s->lock);
    for (unsigned k = 0; k < s->n_peers; k++) {
        for (unsigned w = 0; w < s->n_out; w++) {
            granted |= s->peers[k].grant_out[w];
        }
    }
    qntb_reset_bar0(s);
    for (unsigned k = 0; k < s->n_peers; k++) {
        qntb_update_link(&s->peers[k]);
    }
    /* function reset: no DMA chunk may still be moving afterwards */
    qntb_dma_wait(s, true);
    qemu_mutex_unlock(&s->lock);
    /*
     * Order: the inbound translations were cleared first (reset_bar0), so
     * a write that still traps here is refused; update_link sent REVOKE
     * for every grant; the SYNC returns once each peer has unmapped. The
     * reset is complete only after it (SPEC §8), with s->lock released.
     */
    if (granted) {
        qntb_sync(s);       /* SPEC §8: the peer's mappings are gone too */
    }
}

#define QNTB_SUN_PATH_MAX sizeof(((struct sockaddr_un *)0)->sun_path)

/*
 * Fabric mode: fabric=<dir>, port=<p>, ports=<N>, fabric-id. Windows: K =
 * 2 (N - 1) outbound ones, mw0-size (low) and mw1-size (high); mw-count is
 * ignored and MW_COUNT reads 0 (OUT_MW and IN_MW describe the windows).
 */
static bool qntb_check_fabric(QntbState *s, Error **errp)
{
    g_autofree char *path = NULL;

    if (s->sock_path || s->server) {
        error_setg(errp, "qntb: 'fabric' excludes 'socket' and 'server'");
        return false;
    }
    if (s->ports < 2 || s->ports > QNTB_MAX_PORTS) {
        error_setg(errp, "qntb: 'ports' must be between 2 and %d",
                   QNTB_MAX_PORTS);
        return false;
    }
    if (s->port >= s->ports) {
        error_setg(errp, "qntb: 'port' is required, below 'ports' (%u)",
                   s->ports);
        return false;
    }
    if (s->doorbells < s->ports) {
        /* peer doorbells go to every port: clients use a bit per port */
        error_setg(errp, "qntb: 'doorbells' must be at least 'ports' (%u)",
                   s->ports);
        return false;
    }
    path = g_strdup_printf("%s/port%u.sock", s->fabric_dir, s->ports - 1);
    if (strlen(path) >= QNTB_SUN_PATH_MAX) {
        error_setg(errp, "qntb: fabric directory path too long");
        return false;
    }
    s->mw_count = 0;
    for (unsigned k = 0; k < QNTB_MAX_MWS; k++) {
        uint64_t min = k ? 1 * MiB : 4 * KiB;

        if (!is_power_of_2(s->mw_size[k]) || s->mw_size[k] < min ||
            s->mw_size[k] > 1 * GiB) {
            error_setg(errp, "qntb: mw%u-size must be a power of two "
                       "between %" PRIu64 " and 1G", k, min);
            return false;
        }
    }
    return true;
}

static bool qntb_check_config(QntbState *s, Error **errp)
{
    s->fabric = s->fabric_dir && *s->fabric_dir;
    /* defaults that depend on the mode (0: not set) */
    if (!s->spads) {
        s->spads = s->fabric ? 64 : 16;
    }
    if (!s->doorbells) {
        s->doorbells = s->fabric ? 64 : 32;
    }
    if (s->call_timeout_prop == -1) {
        s->call_timeout_ms = s->fabric ? QNTB_CALL_DEADLINE_MS : 0;
    } else if (!s->call_timeout_prop ||
               (s->call_timeout_prop >= QNTB_CALL_DEADLINE_MIN &&
                s->call_timeout_prop <= QNTB_CALL_DEADLINE_MAX)) {
        s->call_timeout_ms = s->call_timeout_prop;
    } else {
        error_setg(errp, "qntb: call-timeout-ms must be between %d and %d "
                   "(0: none, -1: the default)", QNTB_CALL_DEADLINE_MIN,
                   QNTB_CALL_DEADLINE_MAX);
        return false;
    }
    if (s->fabric) {
        if (!qntb_check_fabric(s, errp)) {
            return false;
        }
        s->msg_count = s->msg ? QNTB_MSG_REGS : 0;
    } else if (s->port != UINT32_MAX || s->ports || s->fabric_id) {
        error_setg(errp, "qntb: 'port', 'ports' and 'fabric-id' need 'fabric'");
        return false;
    } else if (!s->sock_path || !*s->sock_path) {
        error_setg(errp, "qntb: 'socket' or 'fabric' is required");
        return false;
    } else if (strlen(s->sock_path) >= QNTB_SUN_PATH_MAX) {
        error_setg(errp, "qntb: socket path too long");
        return false;
    } else if (s->mw_count < 1 || s->mw_count > QNTB_MAX_MWS) {
        error_setg(errp, "qntb: mw-count must be 1 or 2");
        return false;
    }
    for (unsigned i = 0; i < s->mw_count; i++) {
        uint64_t min = qntb_xlat_align(s, i);

        if (!is_power_of_2(s->mw_size[i]) || s->mw_size[i] < min ||
            s->mw_size[i] > 1 * GiB) {
            error_setg(errp, "qntb: mw%u-size must be a power of two "
                       "between %" PRIu64 " and 1G", i, min);
            return false;
        }
    }
    if (s->spads < 9 || s->spads > QNTB_MAX_SPADS ||
        s->doorbells < 4 || s->doorbells > 64 ||
        s->db_vectors < 1 || s->db_vectors > 32 ||
        s->db_vectors > s->doorbells || s->msix_spare > 32 ||
        s->dma_channels > QNTB_MAX_DMA_CHANS ||
        s->dma_chunk_delay_ms > QNTB_DMA_DELAY_MAX_MS ||
        1 + s->db_vectors + qntb_n_spare(s) > QNTB_MSIX_MAX_VECTORS) {
        error_setg(errp, "qntb: parameter out of range (see SPEC §11)");
        return false;
    }
    return true;
}

static void qntb_stop_threads(QntbState *s)
{
    if (!s->threads_started) {
        return;
    }
    /*
     * Under tx_lock: qntb_conn_new either sees stopping or we see its
     * connection. Connections not bound to a peer end at their next read
     * timeout (qntb_keepalive), their tx threads at the next wake-up.
     */
    qemu_mutex_lock(&s->tx_lock);
    qatomic_set(&s->stopping, true);
    for (unsigned i = 0; i < s->n_peers; i++) {
        if (s->peers[i].conn) {
            qntb_conn_drop_locked(s->peers[i].conn);
        }
    }
    qemu_mutex_unlock(&s->tx_lock);
    if (s->listen_fd >= 0) {
        shutdown(s->listen_fd, SHUT_RDWR);
    }
    qemu_mutex_lock(&s->q_lock);
    qemu_cond_broadcast(&s->q_cond);
    qemu_mutex_unlock(&s->q_lock);
    qemu_mutex_lock(&s->lock);
    for (unsigned i = 0; i < s->dma_channels; i++) {
        qemu_cond_signal(&s->dma[i].work);
    }
    qemu_mutex_unlock(&s->lock);
    qntb_fail_waiters(s, 0);

    for (unsigned i = 0; i < s->n_linkers; i++) {
        qemu_thread_join(&s->linkers[i].thread);
    }
    qemu_thread_join(&s->apply_thread);
    for (unsigned i = 0; i < s->dma_channels; i++) {
        qemu_thread_join(&s->dma[i].thread);
    }
    s->threads_started = false;
}

/*
 * Remove a socket file left by an earlier run, but never a live socket of
 * another QEMU or a file that is not a socket. Only a refused connection
 * shows that nobody listens there.
 */
static bool qntb_remove_stale_socket(const char *path, Error **errp)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    struct stat st;
    int fd, err;

    if (lstat(path, &st) < 0) {
        return errno == ENOENT ? true :
               (error_setg_errno(errp, errno, "qntb: %s", path), false);
    }
    if (!S_ISSOCK(st.st_mode)) {
        error_setg(errp, "qntb: %s exists and is not a socket", path);
        return false;
    }
    pstrcpy(sa.sun_path, sizeof(sa.sun_path), path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error_setg_errno(errp, errno, "qntb: socket");
        return false;
    }
    do {            /* with a timeout, a signal ends a waiting connect() */
        err = qntb_connect_fd(fd, &sa) < 0 ? errno : 0;
    } while (err == EINTR);
    close(fd);
    if (!err || err == EAGAIN) {
        /* EAGAIN: somebody listens, but its backlog is full */
        error_setg(errp, "qntb: %s is in use by another process", path);
        return false;
    }
    if (err != ECONNREFUSED && err != ENOENT) {
        error_setg_errno(errp, err, "qntb: cannot tell whether %s is in use",
                         path);
        return false;
    }
    unlink(path);
    return true;
}

/*
 * Open the listening socket: two-node mode with server=on at socket=;
 * fabric mode at <dir>/port<p>.sock. A fabric port is claimed first with
 * a lock on <dir>/port<p>.lock, held while the device exists: a second
 * device for the same port fails here. A socket file left behind is then
 * stale and removed. On failure, nothing is left open.
 */
static bool qntb_listen(QntbState *s, Error **errp)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    const char *path;
    bool bound = false;
    int backlog = 1;

    if (s->fabric) {
        g_autofree char *lock = g_strdup_printf("%s/port%u.lock",
                                                s->fabric_dir, s->port);
        struct stat st;

        s->lock_fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (s->lock_fd < 0) {
            error_setg_errno(errp, errno, "qntb: cannot open %s", lock);
            goto fail;
        }
        if (flock(s->lock_fd, LOCK_EX | LOCK_NB) < 0) {
            if (errno == EWOULDBLOCK) {
                error_setg(errp, "qntb: port %u of fabric %s is in use by "
                           "another device (%s is locked)", s->port,
                           s->fabric_dir, lock);
            } else {
                error_setg_errno(errp, errno, "qntb: cannot lock %s", lock);
            }
            goto fail;
        }
        s->fab_sock = g_strdup_printf("%s/port%u.sock", s->fabric_dir,
                                      s->port);
        if (lstat(s->fab_sock, &st) == 0 && !S_ISSOCK(st.st_mode)) {
            error_setg(errp, "qntb: %s exists and is not a socket",
                       s->fab_sock);
            goto fail;
        }
        unlink(s->fab_sock);        /* we hold the port: it is stale */
        path = s->fab_sock;
        backlog = s->ports;
    } else if (!s->server) {
        return true;
    } else if (!qntb_remove_stale_socket(s->sock_path, errp)) {
        return false;
    } else {
        path = s->sock_path;
    }

    pstrcpy(sa.sun_path, sizeof(sa.sun_path), path);
    s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s->listen_fd < 0 ||
        !(bound = bind(s->listen_fd, (struct sockaddr *)&sa,
                       sizeof(sa)) == 0) ||
        listen(s->listen_fd, backlog) < 0) {
        error_setg_errno(errp, errno, "qntb: cannot listen on %s", path);
        if (s->listen_fd >= 0) {
            close(s->listen_fd);
            s->listen_fd = -1;
        }
        if (bound) {
            unlink(path);
        }
        goto fail;
    }
    return true;

fail:
    if (s->lock_fd >= 0) {
        close(s->lock_fd);          /* releases the lock */
        s->lock_fd = -1;
    }
    g_free(s->fab_sock);
    s->fab_sock = NULL;
    return false;
}

static void qntb_realize(PCIDevice *pd, Error **errp)
{
    QntbState *s = QNTB(pd);
    uint8_t mw_type = PCI_BASE_ADDRESS_SPACE_MEMORY |
                      PCI_BASE_ADDRESS_MEM_TYPE_64 |
                      PCI_BASE_ADDRESS_MEM_PREFETCH;

    s->listen_fd = -1;
    s->lock_fd = -1;
    if (!qntb_check_config(s, errp)) {
        return;
    }
    /* fabric: pidx i is the rank of the peer's port among the others */
    s->n_peers = s->fabric ? s->ports - 1 : 1;
    s->n_out = s->fabric ? 2 * s->n_peers : s->mw_count;
    for (unsigned i = 0; i < s->n_peers; i++) {
        s->peers[i].s = s;
        s->peers[i].idx = i;
        s->peers[i].port = !s->fabric ? 0 : i < s->port ? i : i + 1;
    }
    if (s->fabric) {
        pci_config_set_device_id(pd->config, QNTB_PCI_DEVICE_ID_FABRIC);
        /* not qemu_guest_getrandom(): -seed would make it repeat */
        while (!s->instance) {
            if (qcrypto_random_bytes(&s->instance, sizeof(s->instance),
                                     errp) < 0) {
                return;
            }
        }
    }
    s->nvec = 1 + s->db_vectors + qntb_n_spare(s);
    pci_config_set_interrupt_pin(pd->config, 0);

    memory_region_init_io(&s->bar0, OBJECT(s), &qntb_bar0_ops, s,
                          "qntb-ctrl", QNTB_BAR0_SIZE);
    pci_register_bar(pd, QNTB_BAR_CTRL, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->bar0);
    memory_region_init(&s->bar1, OBJECT(s), "qntb-msix", QNTB_BAR1_SIZE);
    pci_register_bar(pd, QNTB_BAR_MSIX, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->bar1);
    /* fabric: the N - 1 low windows in BAR2, the high ones in BAR4 */
    for (unsigned i = 0; i < (s->fabric ? QNTB_MAX_MWS : s->mw_count); i++) {
        QntbMwBar *b = &s->mwbar[i];
        uint64_t size = s->fabric ? pow2ceil(s->n_peers * s->mw_size[i]) :
                        s->mw_size[i];

        b->s = s;
        b->idx = i;
        memory_region_init_io(&b->mr, OBJECT(s), &qntb_mw_ops, b,
                              i ? "qntb-mw1" : "qntb-mw0", size);
        pci_register_bar(pd, i ? QNTB_BAR_MW1 : QNTB_BAR_MW0, mw_type, &b->mr);
    }
    if (!qntb_fast_init(s, errp)) {
        qntb_fast_exit(s);
        return;
    }
    if (msix_init(pd, s->nvec, &s->bar1, QNTB_BAR_MSIX, QNTB_MSIX_TABLE_OFF,
                  &s->bar1, QNTB_BAR_MSIX, QNTB_MSIX_PBA_OFF, 0, errp) < 0) {
        qntb_fast_exit(s);
        return;
    }
    for (unsigned v = 0; v < s->nvec; v++) {
        msix_vector_use(pd, v);
    }

    /* SPEC §12: live migration is not supported. */
    error_setg(&s->migration_blocker,
               "qntb: migration of an NTB link is not supported");
    if (migrate_add_blocker(&s->migration_blocker, errp) < 0) {
        msix_uninit(pd, &s->bar1, &s->bar1);
        qntb_fast_exit(s);
        return;
    }

    if (!qntb_listen(s, errp)) {
        migrate_del_blocker(&s->migration_blocker);
        msix_uninit(pd, &s->bar1, &s->bar1);
        qntb_fast_exit(s);
        return;
    }

    qemu_mutex_init(&s->log_lock);
    QSIMPLEQ_INIT(&s->log_q);
    s->log_bh = qemu_bh_new_guarded(qntb_log_bh, s,
                                    &DEVICE(s)->mem_reentrancy_guard);
    s->log_exit.notify = qntb_log_exit;
    qemu_add_exit_notifier(&s->log_exit);
    qemu_mutex_init(&s->lock);
    qemu_mutex_init(&s->tx_lock);
    qemu_mutex_init(&s->q_lock);
    qemu_mutex_init(&s->resp_lock);
    qemu_cond_init(&s->q_cond);
    qemu_cond_init(&s->resp_cond);
    qemu_cond_init(&s->dma_cond);
    QSIMPLEQ_INIT(&s->queue);
    QLIST_INIT(&s->waiters);
    for (unsigned i = 0; i < s->dma_channels; i++) {
        s->dma[i].s = s;
        s->dma[i].buf = g_malloc(QNTB_DMA_CHUNK);
        qemu_cond_init(&s->dma[i].work);
    }
    s->irq_bh = qemu_bh_new_guarded(qntb_irq_bh, s,
                                    &DEVICE(s)->mem_reentrancy_guard);
    s->evt_lag_timer = timer_new_ms(QEMU_CLOCK_REALTIME, qntb_evt_lag_timer, s);
    for (unsigned i = 0; i < s->n_peers; i++) {
        QntbPeer *p = &s->peers[i];

        p->link_timer = timer_new_ms(QEMU_CLOCK_REALTIME, qntb_link_timer, p);
        p->state_lag_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                          qntb_state_lag_timer, p);
    }
    s->fast_bh = qemu_bh_new_guarded(qntb_fast_bh, s,
                                     &DEVICE(s)->mem_reentrancy_guard);

    qntb_reset_bar0(s);
    for (unsigned i = 0; i < s->n_peers; i++) {
        s->peers[i].link_gen = 0;
        s->peers[i].down_since_ms = 0;
    }
    s->any_up_gen = 0;

    /*
     * Link threads: two-node mode has one. A fabric port listens for the
     * higher ports and connects to every lower one; the socket is already
     * bound, so a peer that connects to us from now on is accepted.
     */
    s->linkers[s->n_linkers++] = (QntbLinker){ .s = s, .port = -1 };
    for (unsigned q = 0; s->fabric && q < s->port; q++) {
        s->linkers[s->n_linkers++] = (QntbLinker){ .s = s, .port = q };
    }
    for (unsigned i = 0; i < s->n_linkers; i++) {
        qemu_thread_create(&s->linkers[i].thread, "qntb-rx", qntb_link_thread,
                           &s->linkers[i], QEMU_THREAD_JOINABLE);
    }
    qemu_thread_create(&s->apply_thread, "qntb-apply", qntb_apply_thread, s,
                       QEMU_THREAD_JOINABLE);
    for (unsigned i = 0; i < s->dma_channels; i++) {
        g_autofree char *name = g_strdup_printf("qntb-dma%u", i);

        qemu_thread_create(&s->dma[i].thread, name, qntb_dma_thread,
                           &s->dma[i], QEMU_THREAD_JOINABLE);
    }
    s->threads_started = true;
}

static void qntb_exit(PCIDevice *pd)
{
    QntbState *s = QNTB(pd);
    QntbMsg *m;

    qntb_stop_threads(s);
    while ((m = QSIMPLEQ_FIRST(&s->queue))) {
        QSIMPLEQ_REMOVE_HEAD(&s->queue, next);
        qntb_msg_free(m);
    }
    for (unsigned i = 0; i < s->n_peers; i++) {
        QntbPeer *p = &s->peers[i];

        /* every connection is detached before its thread ends */
        assert(!p->conn);
        timer_free(p->link_timer);
        timer_free(p->state_lag_timer);
    }
    if (s->listen_fd >= 0) {
        close(s->listen_fd);
        unlink(s->fabric ? s->fab_sock : s->sock_path);
    }
    if (s->lock_fd >= 0) {
        close(s->lock_fd);          /* after the unlink: the port is free */
    }
    g_free(s->fab_sock);
    timer_free(s->evt_lag_timer);
    qemu_bh_delete(s->irq_bh);
    qemu_bh_delete(s->fast_bh);
    qntb_log_bh(s);                 /* no thread is left to queue more */
    qemu_remove_exit_notifier(&s->log_exit);
    qemu_bh_delete(s->log_bh);
    qntb_fast_exit(s);
    for (unsigned i = 0; i < s->dma_channels; i++) {
        g_free(s->dma[i].buf);
        qemu_cond_destroy(&s->dma[i].work);
    }
    migrate_del_blocker(&s->migration_blocker);
    msix_uninit(pd, &s->bar1, &s->bar1);
    qemu_cond_destroy(&s->dma_cond);
    qemu_cond_destroy(&s->resp_cond);
    qemu_cond_destroy(&s->q_cond);
    qemu_mutex_destroy(&s->resp_lock);
    qemu_mutex_destroy(&s->q_lock);
    qemu_mutex_destroy(&s->tx_lock);
    qemu_mutex_destroy(&s->lock);
    qemu_mutex_destroy(&s->fast_lock);
    qemu_mutex_destroy(&s->log_lock);
}

static const Property qntb_properties[] = {
    DEFINE_PROP_STRING("socket", QntbState, sock_path),
    DEFINE_PROP_BOOL("server", QntbState, server, false),
    DEFINE_PROP_STRING("fabric", QntbState, fabric_dir),
    DEFINE_PROP_UINT32("port", QntbState, port, UINT32_MAX),
    DEFINE_PROP_UINT32("ports", QntbState, ports, 0),
    DEFINE_PROP_UINT64("fabric-id", QntbState, fabric_id, 0),
    DEFINE_PROP_UINT32("mw-count", QntbState, mw_count, 2),
    DEFINE_PROP_SIZE("mw0-size", QntbState, mw_size[0], 4 * MiB),
    DEFINE_PROP_SIZE("mw1-size", QntbState, mw_size[1], 1 * MiB),
    /* 0: the mode's default (two-node 16 and 32, fabric 64 and 64) */
    DEFINE_PROP_UINT32("spads", QntbState, spads, 0),
    DEFINE_PROP_UINT32("doorbells", QntbState, doorbells, 0),
    DEFINE_PROP_UINT32("db-vectors", QntbState, db_vectors, 4),
    DEFINE_PROP_UINT32("msix-spare", QntbState, msix_spare, 4),
    DEFINE_PROP_UINT32("dma-channels", QntbState, dma_channels, 4),
    DEFINE_PROP_BOOL("msi-fwd", QntbState, msi_fwd, true),
    DEFINE_PROP_BOOL("fast-mw", QntbState, fast_mw, false),
    /* fabric mode: message registers (two-node mode has none) */
    DEFINE_PROP_BOOL("msg", QntbState, msg, true),
    DEFINE_PROP_UINT32("link-dwell-ms", QntbState, link_dwell_ms,
                       QNTB_LINK_DWELL_MS),
    DEFINE_PROP_UINT32("event-lag-ms", QntbState, event_lag_ms, 0),
    DEFINE_PROP_UINT32("state-lag-ms", QntbState, state_lag_ms, 0),
    DEFINE_PROP_BOOL("drop-link-down", QntbState, drop_link_down, false),
    /* -1: the mode's default (fabric 2500 ms, two-node none) */
    DEFINE_PROP_INT32("call-timeout-ms", QntbState, call_timeout_prop, -1),
    DEFINE_PROP_STRING("x-mute-calls", QntbState, mute_path),
    DEFINE_PROP_UINT32("x-dma-chunk-delay-ms", QntbState, dma_chunk_delay_ms,
                       0),
    DEFINE_PROP_BOOL("x-dma-no-deadline", QntbState, dma_no_deadline, false),
};

static void qntb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = qntb_realize;
    k->exit = qntb_exit;
    k->config_write = qntb_write_config;
    k->vendor_id = QNTB_PCI_VENDOR_ID;
    k->device_id = QNTB_PCI_DEVICE_ID;
    k->subsystem_vendor_id = QNTB_PCI_SUBSYS_VENDOR;
    k->subsystem_id = QNTB_PCI_SUBSYS_ID;
    k->revision = 0;
    k->class_id = QNTB_PCI_CLASS >> 8;
    dc->desc = "Virtual PCIe NTB (qntb)";
    device_class_set_legacy_reset(dc, qntb_reset);
    device_class_set_props(dc, qntb_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo qntb_types[] = {
    {
        .name          = TYPE_QNTB,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(QntbState),
        .class_init    = qntb_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(qntb_types)
