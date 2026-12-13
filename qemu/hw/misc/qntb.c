/*
 * qntb: virtual PCIe NTB device (docs/SPEC.md v0.3), QEMU-internal version.
 *
 * Each VM has one qntb function. Two functions form a link over a UNIX
 * stream socket: one side listens (server=on, end A), the other connects
 * (end B). Both ends may also live in one QEMU (loopback).
 *
 * Objects: QntbState holds what is device-wide (BAR0 registers, local
 * doorbells and spads, inbound windows, DMA, MSI-X). A QntbPeer is the
 * other end as a port: link state, what it told us, the fast-MW windows
 * onto it; it lives as long as the device. A QntbConn is one socket to it:
 * replaced on every reconnect, and events of a replaced connection are
 * ignored. A two-node device has exactly one peer.
 *
 * Threads and locking
 *   - vCPU threads run the BAR handlers under the BQL.
 *   - rx thread: owns the connection, reads messages and queues them for
 *     the apply thread. It stops reading only when that queue is full.
 *   - apply thread: applies queued messages in order. It needs no BQL:
 *     device state is under s->lock, guest RAM is accessed directly, and
 *     interrupts are handed to a bottom half in the main loop.
 *   - tx thread: the only writer to the socket that may block. Everyone
 *     else queues messages (qntb_send), so no thread blocks in sendmsg()
 *     while holding s->lock or the BQL. A peer that stops reading is
 *     dropped after a timeout or when too much is queued. It also sends a
 *     keepalive when nothing went out for QNTB_PING_MS.
 *   - dma thread: runs the DMA channels, also without the BQL.
 * Because nothing on the receive side needs the BQL, a vCPU may wait for
 * the peer while holding it: two QEMUs cannot deadlock on each other. A
 * wait ends after QNTB_CALL_TIMEOUT_MS without a sign of life from the
 * peer, and the link then counts as lost (SPEC Annex A).
 *
 * Barrier rule (SPEC §4): every BAR0 read first does a SYNC round trip with
 * the peer. When the reply arrives, the peer has applied everything this
 * end sent before, and this end has applied everything the peer sent before
 * the reply.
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
#include "qemu/memfd.h"
#include "qom/object.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>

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
#define QNTB_PING_MS        500
#define QNTB_MAX_PAYLOAD    (QNTB_DMA_CHUNK + 64)
#define QNTB_TX_LIMIT       (32 * MiB)      /* unsent bytes: peer is stuck */
#define QNTB_RX_LIMIT       (16 * MiB)      /* unapplied bytes: stop reading */
#define QNTB_DMA_FAST_CHUNK (1 * MiB)       /* DMA chunk through a mapping */
#define QNTB_MAX_RX_FDS     4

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
    QNTB_MSG_PING,          /* - : keepalive, sent every QNTB_PING_MS */
    QNTB_MSG_GRANT,         /* QntbGrant + a file descriptor: map this */
    QNTB_MSG_REVOKE,        /* QntbRevoke: stop using the mapping now */
    /* internal events, never on the wire */
    QNTB_EV_CONNECTED = 0x100,
    QNTB_EV_DISCONNECTED,
};

#define QNTB_PROTO_VERSION 2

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

typedef struct QEMU_PACKED {
    uint32_t enable;
    uint32_t accept;
} QntbStateMsg;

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

typedef struct {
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
    uint32_t inflight_gen;  /* gen when that chunk started */
    uint32_t gen;           /* bumped on stop, reset, error: abandon it */
} QntbDmaChan;

typedef struct QntbMwBar {
    QntbState *s;
    unsigned idx;
    MemoryRegion mr;
} QntbMwBar;

/*
 * Sender side of the fast path for one MW. va is a fixed address range of
 * mw_size bytes; it holds the peer's RAM while mapped, otherwise a private
 * copy of an all-ones file. ram/alias put it over the MW BAR; the alias is
 * enabled ("live") only from the main loop (qntb_fast_bh).
 */
typedef struct QntbFastMw {
    uint8_t *va;
    MemoryRegion ram;
    MemoryRegion alias;
    /* under s->lock */
    bool granted;           /* the peer granted fd/off/size */
    int fd;
    uint64_t off, size;
    /* under fast_lock */
    bool mapped;            /* va holds the peer's RAM (atomic reads too) */
    uint64_t mapped_size;
    uint32_t gen;           /* bumped before every unmap (atomic reads) */
    int dma_users;          /* DMA copies through va right now (atomic) */
    /* main loop only, atomic reads elsewhere */
    bool live;
    uint32_t live_gen;
} QntbFastMw;

/*
 * One connection = one socket to the peer, from accept/connect to close. A
 * new connection is a new object; the old one lives on only while something
 * still holds a reference (refs: the peer while it is current, the rx thread
 * that reads it, every queued message from it, a call waiting on it). It is
 * freed by the last qntb_conn_put().
 *
 * The device-wide tx thread, apply thread and apply queue serve the current
 * connection; giving each connection its own threads and queue is left for
 * the multi-peer mode.
 */
struct QntbConn {
    QntbState *s;
    QntbPeer *peer;
    int refs;                   /* atomic */
    uint32_t num;               /* unique, never 0 */
    int fd;                     /* the socket; closed by the rx thread */
    /* under s->tx_lock */
    bool closed;                /* detached: nothing more is sent */
    QSIMPLEQ_HEAD(, QntbTx) txq;
    size_t tx_bytes;
    /*
     * State-changing messages sent on this connection: every type but
     * PING, RESP and SYNC. Kept for a barrier that skips connections with
     * nothing to flush; nothing reads it yet.
     */
    uint64_t tx_seq;
    /* send_lock is held by the tx thread while it writes, and to close fd */
    QemuMutex send_lock;
    int64_t last_rx_ms;         /* last time the peer sent anything */
    int64_t last_tx_ms;         /* last time we sent anything */
    /* handshake, under s->lock */
    bool got_hello, got_ack;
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
    bool up;
    uint32_t link_gen;
    int64_t down_since_ms;
    QEMUTimer *link_timer;
    /* what we know about the peer */
    bool present, cfg_mismatch;
    bool peer_enable;
    uint32_t peer_accept;
    bool peer_fast;             /* the peer maps what we grant */
    /* state-lag-ms: peer enable states not applied yet */
    struct { bool enable; int64_t due; } sq[64];
    unsigned sq_head, sq_tail;
    QEMUTimer *state_lag_timer;

    /*
     * Fast MW path (see the top of the file). The grants and mappings are
     * per connection (dropped when it ends) but are kept here, next to the
     * BAR regions they map over, and reset where they always were.
     */
    bool grant_out[QNTB_MAX_MWS];   /* target side, under lock */
    QntbFastMw fast[QNTB_MAX_MWS];  /* sender side */
    bool fast_dead;             /* connection being dropped (fast_lock) */
    bool fast_hold;             /* rx thread blocked: it can't see REVOKE */

    /*
     * The connection to send on, NULL if none. Changed under s->tx_lock;
     * readers without it only test it for NULL. conn_num (under lock) is
     * the number of the connection whose session is current, set when its
     * CONNECTED event is applied; it stays after the connection ends.
     * Messages and events of any other connection are stale.
     */
    QntbConn *conn;
    uint32_t conn_num;
};

#define QNTB_MAX_PEERS 1

struct QntbState {
    PCIDevice parent_obj;

    /* properties */
    char *sock_path;
    bool server;
    uint32_t mw_count;
    uint64_t mw_size[QNTB_MAX_MWS];
    uint32_t spads;
    uint32_t doorbells;
    uint32_t db_vectors;
    uint32_t msix_spare;
    uint32_t dma_channels;
    bool msi_fwd;
    bool fast_mw;
    bool peer_posted;           /* a posted message to the peer went out */

    MemoryRegion bar0;
    MemoryRegion bar1;
    QntbMwBar mwbar[QNTB_MAX_MWS];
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
    QntbMw mw[QNTB_MAX_MWS];
    QntbDmaChan dma[QNTB_MAX_DMA_CHANS];
    uint32_t accept;            /* our acceptance number (SPEC §13.7) */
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
    QEMUTimer *evt_lag_timer;
    uint32_t evt_lag_bits;      /* lagged LINK_UP/LINK_DOWN not raised yet */
    int64_t evt_lag_due[2];     /* when each is due: [0] up, [1] down */

    /* the peer ports; two-node mode has exactly one */
    QntbPeer peers[QNTB_MAX_PEERS];
    unsigned n_peers;

    /* fast MW path (see the top of the file) */
    bool fast_local;            /* we map what the peer grants */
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
    QemuCond tx_cond;
    uint32_t conn_seq;          /* last connection number handed out */
    int listen_fd;
    bool stopping;
    QemuThread rx_thread, apply_thread, dma_thread, tx_thread;
    bool threads_started;

    /* message queue from rx to apply thread */
    QemuMutex q_lock;
    QemuCond q_cond;
    QSIMPLEQ_HEAD(, QntbMsg) queue;
    size_t q_bytes;
    bool apply_busy;            /* the apply thread holds a message */

    /* replies: waiters carry the number of the connection they wait on */
    QemuMutex resp_lock;
    QemuCond resp_cond;
    QLIST_HEAD(, QntbWaiter) waiters;
    uint32_t next_id;

    /* dma thread */
    QemuCond dma_cond;          /* work available / chunk finished */
    uint8_t *dma_buf;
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
                  !object_dynamic_cast(memory_region_owner(sec.mr), TYPE_QNTB) &&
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

static void qntb_raise_event(QntbState *s, uint32_t bits)
{
    uint32_t before = s->event_status & ~s->event_mask;

    s->event_status |= bits & QNTB_EVT_ALL;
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
    g_free(c);
}

static bool qntb_connected(QntbPeer *p)
{
    return qatomic_read(&p->conn) != NULL;
}

/*
 * Drop the peer's connection: the rx thread sees EOF and cleans up. Never
 * blocks. Caller holds tx_lock, so the fd is not closed under us.
 */
static void qntb_fast_force_off(QntbPeer *p, bool *flag);

static void qntb_peer_drop_locked(QntbPeer *p)
{
    /* unmap first: the peer may reuse its memory once it sees us go */
    qntb_fast_force_off(p, &p->fast_dead);
    if (p->conn) {
        shutdown(p->conn->fd, SHUT_RDWR);
    }
}

/*
 * Drop connection @c, unless it has ended already. The fast windows are
 * unmapped only if @c is the peer's current connection: they belong to it.
 * Under tx_lock.
 */
static void qntb_conn_drop_locked(QntbConn *c)
{
    if (c->closed) {
        return;
    }
    if (c->peer && c->peer->conn == c) {
        qntb_fast_force_off(c->peer, &c->peer->fast_dead);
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
 */
static uint32_t qntb_conn_send_locked(QntbConn *c, uint32_t type,
                                      const void *a, size_t alen,
                                      const void *b, size_t blen, int pass_fd)
{
    QntbHdr h = { .type = type, .len = alen + blen };
    size_t total = sizeof(h) + alen + blen, sent = 0;
    QntbTx *t;

    if (c->closed) {
        return 0;
    }
    if (type != QNTB_MSG_PING && type != QNTB_MSG_RESP &&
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
        error_report("qntb: peer is not reading, dropping the link");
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
        qemu_cond_signal(&c->s->tx_cond);   /* otherwise it is still busy */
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
 * Sends whatever is queued on the current connection, up to QNTB_TX_BATCH
 * messages per sendmsg(). While it writes, the thread holds a reference
 * (the connection stays allocated) and send_lock (qntb_detach() takes it
 * before it closes the fd).
 */
static void *qntb_tx_thread(void *opaque)
{
    QntbState *s = opaque;
    QntbPeer *p = qntb_peer0(s);
    QntbTx *batch[QNTB_TX_BATCH];
    struct iovec iov[QNTB_TX_BATCH];

    qemu_mutex_lock(&s->tx_lock);
    for (;;) {
        QntbConn *c;
        int n = 0;

        /*
         * Keepalive: a PING whenever nothing went out for QNTB_PING_MS,
         * also while the rx thread is busy reading a flood from the peer.
         */
        while (!s->stopping && (!(c = p->conn) || QSIMPLEQ_EMPTY(&c->txq))) {
            int64_t idle;

            if (!c) {
                qemu_cond_wait(&s->tx_cond, &s->tx_lock);   /* see attach */
                continue;
            }
            idle = qntb_now_ms() - qatomic_read(&c->last_tx_ms);
            if (idle >= QNTB_PING_MS) {
                qntb_conn_send_locked(c, QNTB_MSG_PING, NULL, 0, NULL, 0, -1);
                qatomic_set(&c->last_tx_ms, qntb_now_ms());
                continue;
            }
            qemu_cond_timedwait(&s->tx_cond, &s->tx_lock,
                                MAX(1, QNTB_PING_MS - idle));
        }
        if (s->stopping) {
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
        qntb_conn_ref(c);                   /* c may be detached meanwhile */
        qemu_mutex_lock(&c->send_lock);     /* fd stays open while held */
        qemu_mutex_unlock(&s->tx_lock);

        if (!qntb_writev_full(c->fd, iov, n, batch[0]->fd)) {
            qntb_fast_force_off(p, &p->fast_dead);
            shutdown(c->fd, SHUT_RDWR);
        }
        qatomic_set(&c->last_tx_ms, qntb_now_ms());
        qemu_mutex_unlock(&c->send_lock);
        qntb_conn_put(c);
        for (int i = 0; i < n; i++) {
            qntb_tx_free(batch[i]);
        }
        qemu_mutex_lock(&s->tx_lock);
    }
    qemu_mutex_unlock(&s->tx_lock);
    return NULL;
}

static void qntb_send_state(QntbPeer *p)
{
    QntbState *s = p->s;
    QntbStateMsg m = {
        .enable = !!(s->link_ctrl & QNTB_LINK_ENABLE),
        .accept = s->accept,
    };

    qntb_send(p, QNTB_MSG_STATE, &m, sizeof(m), NULL, 0);
}

static void qntb_send_hello(QntbConn *c)
{
    QntbState *s = c->s;
    QntbHello h = {
        .version = QNTB_PROTO_VERSION,
        .mw_count = s->mw_count,
        .mw_size = { s->mw_size[0], s->mw_count > 1 ? s->mw_size[1] : 0 },
        .spads = s->spads,
        .doorbells = s->doorbells,
        .flags = s->fast_local ? QNTB_HELLO_FAST_MW : 0,
    };

    qntb_conn_send(c, QNTB_MSG_HELLO, &h, sizeof(h), NULL, 0);
}

/* Codes a peer may report; anything else counts as "link down". */
static uint32_t qntb_peer_code(uint32_t code)
{
    return code == QNTB_OK || code == QNTB_DMA_ERR_MW ? code
                                                       : QNTB_DMA_ERR_LINK;
}

/*
 * Request/reply on the peer's current connection. @req starts with a
 * QntbCall whose id is filled in here. Must not be called with s->lock
 * held. Returns false if there was no answer; otherwise the reply data is
 * in @out (exactly @olen bytes) and the peer's code in *code.
 *
 * The timeout runs from the connection's last sign of life, not from the
 * call: a peer that is busy working through earlier messages is not "lost".
 * Only the connection that went silent is dropped.
 */
static bool qntb_call(QntbPeer *p, uint32_t type, void *req, size_t rlen,
                      const void *data, size_t dlen, void *out, uint32_t olen,
                      uint32_t *code)
{
    QntbState *s = p->s;
    QntbWaiter w = { .buf = out, .len = olen };
    int64_t start = qntb_now_ms();
    QntbConn *c;

    qemu_mutex_lock(&s->resp_lock);
    w.id = ++s->next_id ? s->next_id : ++s->next_id;     /* never 0 */
    QLIST_INSERT_HEAD(&s->waiters, &w, next);
    ((QntbCall *)req)->id = w.id;
    /* under resp_lock, so a disconnect can't miss this waiter */
    qemu_mutex_lock(&s->tx_lock);
    c = p->conn ? qntb_conn_ref(p->conn) : NULL;
    w.conn = c ? qntb_conn_send_locked(c, type, req, rlen, data, dlen, -1)
               : 0;
    qemu_mutex_unlock(&s->tx_lock);
    if (!w.conn) {
        w.done = true;
        w.code = QNTB_DMA_ERR_LINK;
    }
    qemu_mutex_unlock(&s->resp_lock);

    /* Most answers come within tens of microseconds: spin before sleeping. */
    for (int64_t t0 = get_clock(); !qatomic_read(&w.done) &&
         get_clock() - t0 < 50 * SCALE_US; ) {
        cpu_relax();
    }

    qemu_mutex_lock(&s->resp_lock);
    while (!w.done) {
        int64_t alive = MAX(start, qatomic_read(&c->last_rx_ms));
        int64_t left = alive + QNTB_CALL_TIMEOUT_MS - qntb_now_ms();

        if (left <= 0) {
            break;
        }
        qemu_cond_timedwait(&s->resp_cond, &s->resp_lock, MIN(left, 100));
    }
    QLIST_REMOVE(&w, next);
    qemu_mutex_unlock(&s->resp_lock);

    if (!w.done) {
        /* SPEC Annex A: a peer that does not answer counts as lost. */
        error_report("qntb: peer did not answer in %d ms, dropping the link",
                     QNTB_CALL_TIMEOUT_MS);
        qntb_conn_drop(c);
        qntb_conn_put(c);
        *code = QNTB_DMA_ERR_LINK;
        return false;
    }
    qntb_conn_put(c);
    *code = w.code;
    return true;
}

/* Fail the calls made on connection @conn (0: all of them). */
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

/* SPEC §4 barrier and drain, see the comment at the top. */
static void qntb_sync(QntbState *s)
{
    QntbPeer *p = qntb_peer0(s);
    QntbCall c;
    uint32_t code;

    if (qntb_connected(p)) {
        qntb_call(p, QNTB_MSG_SYNC, &c, sizeof(c), NULL, 0, NULL, 0, &code);
    }
}

/* ---- fast MW path ------------------------------------------------------- */

/*
 * Target side, under lock: the fd and file offset behind inbound window @i,
 * if all of it is one piece of shared, writable guest RAM. Anything else
 * (MMIO, an MSI address, ROM, private RAM) stays on the message path.
 * BME = 0 disables the bus-master alias, so nothing is found then.
 */
static bool qntb_fast_region(QntbState *s, unsigned i, int *fd, uint64_t *off)
{
    MemoryRegion *root = pci_get_address_space(PCI_DEVICE(s))->root;
    QntbMw *mw = &s->mw[i];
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
 * Target side, under lock: grant or revoke each window so that the peer
 * maps exactly the windows SPEC §6.4 lets it reach. Call after anything
 * that changes ENABLE, PEER_PRESENT, BME or an XLAT. Returns true if it
 * revoked a window: the revoke has taken effect after the next SYNC.
 */
static bool qntb_fast_offer(QntbPeer *p)
{
    QntbState *s = p->s;
    bool revoked = false;

    for (unsigned i = 0; i < s->mw_count; i++) {
        bool want = s->fast_mw && p->peer_fast && p->present &&
                    (s->link_ctrl & QNTB_LINK_ENABLE) && qntb_bme(s) &&
                    s->mw[i].enabled;

        if (want && !p->grant_out[i]) {
            QntbGrant g = { .mw = i, .size = s->mw[i].xlat_size };
            uint64_t off;
            int fd;

            if (qntb_fast_region(s, i, &fd, &off)) {
                g.off = off;
                if (qntb_send_fd(p, QNTB_MSG_GRANT, &g, sizeof(g), NULL, 0,
                                 fd)) {
                    p->grant_out[i] = true;
                }
            }
        } else if (!want && p->grant_out[i]) {
            QntbRevoke r = { .mw = i };

            qntb_send(p, QNTB_MSG_REVOKE, &r, sizeof(r), NULL, 0);
            p->grant_out[i] = false;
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
            /* the peer's memory would stay reachable: never continue */
            error_report("qntb: cannot unmap the peer's window: %s",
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
 * Sender side, under lock: map or unmap window @i to match "granted, the
 * link is up, and the connection is healthy" (SPEC §6.4, §7.4).
 */
static void qntb_fast_apply(QntbPeer *p, unsigned i)
{
    QntbState *s = p->s;
    QntbFastMw *fm = &p->fast[i];
    bool want;

    if (!fm->va) {
        return;
    }
    qemu_mutex_lock(&s->fast_lock);
    want = fm->granted && p->up && !p->fast_dead && !p->fast_hold;
    if (!want) {
        qntb_fast_unmap(s, fm);
    } else if (!fm->mapped) {
        /*
         * A DMA copy that started on an earlier mapping must not continue
         * into this one (it may be a different buffer). It needs no lock
         * to finish, so waiting here is short and safe.
         */
        while (qatomic_read(&fm->dma_users)) {
            g_usleep(10);
        }
        if (mmap(fm->va, fm->size, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_FIXED, fm->fd, fm->off) == MAP_FAILED) {
            warn_report("qntb: cannot map the peer's window %u: %s; "
                        "using the message path", i, strerror(errno));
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

static void qntb_fast_apply_all(QntbPeer *p)
{
    for (unsigned i = 0; i < p->s->mw_count; i++) {
        qntb_fast_apply(p, i);
    }
}

/*
 * Any context, any locks held: unmap every window now. Used when this end
 * decides to drop the link (it may not get to read a REVOKE first), and
 * while the rx thread is blocked and could not read one.
 */
static void qntb_fast_force_off(QntbPeer *p, bool *flag)
{
    QntbState *s = p->s;

    if (!s->fast_local) {
        return;
    }
    qemu_mutex_lock(&s->fast_lock);
    *flag = true;
    for (unsigned i = 0; i < s->mw_count; i++) {
        qntb_fast_unmap(s, &p->fast[i]);
    }
    qemu_mutex_unlock(&s->fast_lock);
}

/* Sender side, under lock: forget grant @i and unmap it. */
static void qntb_fast_drop(QntbPeer *p, unsigned i)
{
    QntbFastMw *fm = &p->fast[i];

    if (fm->granted) {
        fm->granted = false;
        qntb_fast_apply(p, i);
        close(fm->fd);
        fm->fd = -1;
    }
}

static bool qntb_fast_any_live(QntbPeer *p)
{
    for (unsigned i = 0; i < p->s->mw_count; i++) {
        if (qatomic_read(&p->fast[i].live)) {
            return true;
        }
    }
    return false;
}

/*
 * Main loop: show a mapped window to the guest, or hide an unmapped one.
 * Before a window goes live, a SYNC makes sure that the peer has applied
 * the trapped writes sent before, so that no older write lands after a
 * direct store (SPEC §13.1).
 */
static void qntb_fast_bh(void *opaque)
{
    QntbState *s = opaque;
    QntbPeer *p = qntb_peer0(s);

    for (unsigned i = 0; i < s->mw_count; i++) {
        QntbFastMw *fm = &p->fast[i];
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
        qntb_sync(s);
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
 * SYNC the target sends after it. False on a protocol error.
 */
static bool qntb_on_fast_msg(QntbConn *c, const QntbMsg *m)
{
    QntbState *s = c->s;
    QntbPeer *p = c->peer;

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
        if (!s->fast_local || g.mw >= s->mw_count || !g.size ||
            g.size > s->mw_size[g.mw] || g.size % qemu_real_host_page_size() ||
            g.off % qemu_real_host_page_size() || fstat(fd, &st) < 0 ||
            g.off + g.size < g.off || g.off + g.size > (uint64_t)st.st_size) {
            close(fd);
            return true;        /* not usable: stay on the message path */
        }
        qemu_mutex_lock(&s->lock);
        qntb_fast_drop(p, g.mw);
        p->fast[g.mw].granted = true;
        p->fast[g.mw].fd = fd;
        p->fast[g.mw].off = g.off;
        p->fast[g.mw].size = g.size;
        qntb_fast_apply(p, g.mw);
        qemu_mutex_unlock(&s->lock);
        return true;
    }
    if (m->len >= sizeof(QntbRevoke)) {
        QntbRevoke r;

        memcpy(&r, m->data, sizeof(r));
        if (r.mw < s->mw_count) {
            qemu_mutex_lock(&s->lock);
            qntb_fast_drop(p, r.mw);
            qemu_mutex_unlock(&s->lock);
        }
    }
    return true;
}

/* Sender side: set up the address ranges at realize. */
static bool qntb_fast_init(QntbState *s, Error **errp)
{
    QntbPeer *pr = qntb_peer0(s);
    uint64_t max = 0;
    void *p;

    for (unsigned i = 0; i < QNTB_MAX_MWS; i++) {
        pr->fast[i].fd = -1;
    }
    s->ff_fd = -1;
    qemu_mutex_init(&s->fast_lock);
    s->fast_local = s->fast_mw && kvm_enabled();
    if (!s->fast_local) {
        return true;
    }
    for (unsigned i = 0; i < s->mw_count; i++) {
        max = MAX(max, s->mw_size[i]);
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

    for (unsigned i = 0; i < s->mw_count; i++) {
        QntbFastMw *fm = &pr->fast[i];
        g_autofree char *name = g_strdup_printf("qntb-mw%u-peer", i);

        p = mmap(NULL, s->mw_size[i], PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                 -1, 0);
        if (p == MAP_FAILED) {
            error_setg_errno(errp, errno, "qntb: mmap");
            return false;
        }
        fm->va = p;
        qntb_fast_fill(s, fm->va, s->mw_size[i]);
        /*
         * A RAM device region: KVM maps it, but QEMU itself never hands its
         * pages out (address_space_map() bounces), so nothing in this QEMU
         * can keep using the peer's pages after a revoke.
         */
        memory_region_init_ram_device_ptr(&fm->ram, OBJECT(s), name,
                                          s->mw_size[i], fm->va);
        memory_region_init_alias(&fm->alias, OBJECT(s), name, &fm->ram, 0,
                                 s->mw_size[i]);
        memory_region_set_enabled(&fm->alias, false);
        memory_region_add_subregion_overlap(&s->mwbar[i].mr, 0, &fm->alias, 1);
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
    QntbPeer *p = qntb_peer0(s);

    for (unsigned i = 0; i < s->mw_count; i++) {
        QntbFastMw *fm = &p->fast[i];

        if (fm->va) {
            QntbVaFree *f = g_new(QntbVaFree, 1);

            memory_region_del_subregion(&s->mwbar[i].mr, &fm->alias);
            /* readers of the old memory map may still touch it */
            f->va = fm->va;
            f->len = s->mw_size[i];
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

/* Under lock. */
static void qntb_update_link(QntbPeer *p)
{
    QntbState *s = p->s;
    bool want = (s->link_ctrl & QNTB_LINK_ENABLE) && qntb_peer_enabled(p);
    int64_t now = qntb_now_ms();

    if (want && !p->up && p->down_since_ms &&
        now - p->down_since_ms < s->link_dwell_ms) {
        timer_mod(p->link_timer, p->down_since_ms + s->link_dwell_ms);
        return;
    }
    if (want == p->up) {
        return;
    }
    p->up = want;
    p->link_gen++;
    if (!want) {
        p->down_since_ms = now;
    }
    qntb_fast_apply_all(p);         /* SPEC §7.4: no direct stores while down */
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

static uint32_t qntb_link_status(QntbState *s)
{
    QntbPeer *p = qntb_peer0(s);
    uint32_t v = 0;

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

/* Under lock: does this end accept an operation of peer @p tagged @tag? */
static bool qntb_accepts(QntbPeer *p, uint32_t tag)
{
    QntbState *s = p->s;

    if (!(s->link_ctrl & QNTB_LINK_ENABLE) || !p->present || tag != s->accept) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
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
        s->dev_status |= QNTB_DEV_PEER_DROP;
        return QNTB_DMA_ERR_LINK;
    }
    if (i >= s->mw_count || n == 0) {
        return QNTB_DMA_ERR_MW;
    }
    mw = &s->mw[i];
    if (!mw->enabled || off >= mw->xlat_size || n > mw->xlat_size - off) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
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
    p->peer_enable = false;
    p->peer_fast = false;
    memset(p->grant_out, 0, sizeof(p->grant_out));  /* gone with the peer */
    qntb_update_link(p);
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
    p->conn_num = c->num;
}

static void qntb_check_present(QntbConn *c)
{
    QntbPeer *p = c->peer;

    if (!p->present && c->got_hello && c->got_ack) {
        p->present = true;
        qntb_send_state(p);
        qntb_update_link(p);
        qntb_fast_offer(p);
    }
}

static void qntb_on_hello(QntbConn *c, const QntbMsg *m)
{
    QntbState *s = c->s;
    QntbPeer *p = c->peer;
    QntbHello h;
    bool same;

    if (m->len < sizeof(h)) {
        return;
    }
    memcpy(&h, m->data, sizeof(h));
    same = h.version == QNTB_PROTO_VERSION && h.mw_count == s->mw_count &&
           h.mw_size[0] == s->mw_size[0] &&
           (s->mw_count < 2 || h.mw_size[1] == s->mw_size[1]) &&
           h.spads == s->spads && h.doorbells == s->doorbells;
    if (!same) {
        /* SPEC §11: PEER_PRESENT stays 0, the link does not come up. */
        if (!p->cfg_mismatch) {
            warn_report("qntb: peer configuration differs; link stays down");
        }
        p->cfg_mismatch = true;
        return;
    }
    p->cfg_mismatch = false;
    c->got_hello = true;
    p->peer_fast = h.flags & QNTB_HELLO_FAST_MW;
    qntb_conn_send(c, QNTB_MSG_HELLO_ACK, NULL, 0, NULL, 0);
    qntb_check_present(c);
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
    if (op.len != m->len - sizeof(op)) {
        return;
    }
    code = qntb_mw_target(p, op.accept, op.mw, op.off, op.len, &addr);
    /* an MSI match never writes memory (SPEC §7.3) */
    if (code == QNTB_OK &&
        !qntb_msi_forward(s, addr, m->data + sizeof(op), op.len) &&
        !qntb_ram_rw(s, addr, (void *)(m->data + sizeof(op)), op.len, true)) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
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
    if (op.len == 0 || op.len > QNTB_DMA_CHUNK) {
        qntb_reply(m->c, op.id, QNTB_DMA_ERR_MW, NULL, 0);
        return;
    }
    buf = g_malloc(op.len);
    code = qntb_mw_target(p, op.accept, op.mw, op.off, op.len, &addr);
    if (code == QNTB_OK && !qntb_ram_rw(s, addr, buf, op.len, false)) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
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
    QntbPeer *p = c->peer;

    if (m->type == QNTB_MSG_RESP) {
        qntb_on_resp(s, m);         /* in order: after earlier messages */
        return;
    }

    qemu_mutex_lock(&s->lock);
    /*
     * Everything from a connection that has been replaced is dropped: its
     * session ended when the new one was bound, and posted data of the old
     * session would not match the peer's state any more (SPEC §6.4).
     */
    if (m->type != QNTB_EV_CONNECTED && !qntb_conn_current(c)) {
        goto out;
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
        if (m->len >= sizeof(QntbStateMsg)) {
            QntbStateMsg st;

            memcpy(&st, m->data, sizeof(st));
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
        if (m->len >= sizeof(QntbSpadRd)) {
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
        if (m->len >= sizeof(QntbCall)) {
            QntbCall call;

            memcpy(&call, m->data, sizeof(call));
            qntb_reply(c, call.id, QNTB_OK, NULL, 0);
        }
        break;
    default:
        break;      /* unknown: ignore (newer peer) */
    }
out:
    qemu_mutex_unlock(&s->lock);

    if (m->type == QNTB_EV_DISCONNECTED) {
        qntb_fail_waiters(s, c->num);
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

        qemu_mutex_lock(&s->q_lock);
        while (QSIMPLEQ_EMPTY(&s->queue) && !s->stopping) {
            qemu_cond_wait(&s->q_cond, &s->q_lock);
        }
        if (s->stopping) {
            qemu_mutex_unlock(&s->q_lock);
            break;
        }
        m = QSIMPLEQ_FIRST(&s->queue);
        QSIMPLEQ_REMOVE_HEAD(&s->queue, next);
        s->q_bytes -= sizeof(*m) + m->len;
        s->apply_busy = true;
        qemu_cond_broadcast(&s->q_cond);    /* rx thread may wait for room */
        qemu_mutex_unlock(&s->q_lock);

        qntb_apply(s, m);
        qatomic_set(&m->c->last_rx_ms, qntb_now_ms());
        qntb_msg_free(m);

        qemu_mutex_lock(&s->q_lock);
        s->apply_busy = false;
        qemu_mutex_unlock(&s->q_lock);
    }
    rcu_unregister_thread();
    return NULL;
}

/* ---- rx thread: connection and receive ----------------------------------- */

/*
 * Queue a message for the apply thread. When too much is waiting, stop
 * reading: the peer's tx queue then fills up and it gives up on us, rather
 * than this process growing without bound.
 */
static void qntb_enqueue(QntbState *s, QntbMsg *m)
{
    QntbPeer *p = m->c->peer;
    bool held = false;

    qemu_mutex_lock(&s->q_lock);
    if (s->q_bytes > QNTB_RX_LIMIT) {
        /* we can't read a REVOKE while we wait: stop direct access first */
        qntb_fast_force_off(p, &p->fast_hold);
        held = true;
    }
    while (s->q_bytes > QNTB_RX_LIMIT && !s->stopping) {
        qemu_cond_wait(&s->q_cond, &s->q_lock);
    }
    QSIMPLEQ_INSERT_TAIL(&s->queue, m, next);
    s->q_bytes += sizeof(*m) + m->len;
    qemu_cond_broadcast(&s->q_cond);
    qemu_mutex_unlock(&s->q_lock);

    if (held && s->fast_local) {
        qemu_mutex_lock(&s->lock);
        qemu_mutex_lock(&s->fast_lock);
        p->fast_hold = false;
        qemu_mutex_unlock(&s->fast_lock);
        qntb_fast_apply_all(p);
        qemu_mutex_unlock(&s->lock);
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
 * before has been applied (queue empty, apply thread idle), handle them
 * here and save two thread wake-ups per round trip. Order is kept: the rx
 * thread is the only one that queues, and it does not queue meanwhile.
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
    idle = QSIMPLEQ_EMPTY(&s->queue) && !s->apply_busy;
    qemu_mutex_unlock(&s->q_lock);
    if (!idle) {
        return false;
    }
    if (m->type == QNTB_MSG_RESP) {
        qntb_on_resp(s, m);
    } else if (m->len >= sizeof(QntbCall)) {
        QntbCall c;

        memcpy(&c, m->data, sizeof(c));
        qntb_reply(m->c, c.id, QNTB_OK, NULL, 0);
    }
    qntb_msg_free(m);
    return true;
}

/*
 * On every read timeout (QNTB_PING_MS): give up on a connection whose peer
 * has been silent for QNTB_CALL_TIMEOUT_MS. A stopped or hung peer QEMU
 * then counts as gone (SPEC §6.1), even if this end is not waiting for it.
 * The tx thread sends our own keepalives.
 */
static bool qntb_keepalive(QntbConn *c)
{
    if (qatomic_read(&c->s->stopping)) {
        return false;
    }
    if (qntb_now_ms() - qatomic_read(&c->last_rx_ms) > QNTB_CALL_TIMEOUT_MS) {
        warn_report("qntb: no sign of life from the peer for %d ms, "
                    "dropping the link", QNTB_CALL_TIMEOUT_MS);
        return false;
    }
    return true;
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

/* c->fd has SO_RCVTIMEO = QNTB_PING_MS, see qntb_attach(). */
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

static int qntb_connect(QntbState *s)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd;

    pstrcpy(sa.sun_path, sizeof(sa.sun_path), s->sock_path);
    while (!qatomic_read(&s->stopping)) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            return fd;
        }
        if (fd >= 0) {
            close(fd);
        }
        g_usleep(100 * 1000);   /* the server end is not up yet */
    }
    return -1;
}

/*
 * Make a connection for @fd and install it as the peer's current one.
 * Returns it with a reference for the caller (the rx thread), NULL if we
 * are stopping.
 */
static QntbConn *qntb_attach(QntbPeer *p, int fd)
{
    QntbState *s = p->s;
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
    c->peer = p;
    c->refs = 2;                        /* the peer's and the caller's */
    c->num = ++s->conn_seq ? s->conn_seq : ++s->conn_seq;   /* never 0 */
    c->fd = fd;
    QSIMPLEQ_INIT(&c->txq);
    qemu_mutex_init(&c->send_lock);
    c->last_tx_ms = c->last_rx_ms = qntb_now_ms();
    qatomic_set(&p->conn, c);
    qemu_cond_signal(&s->tx_cond);      /* the tx thread starts keepalives */
    qemu_mutex_unlock(&s->tx_lock);
    qemu_mutex_lock(&s->fast_lock);
    p->fast_dead = false;               /* grants start over on this one */
    qemu_mutex_unlock(&s->fast_lock);
    return c;
}

/* Uninstall @c and close its socket; drops the peer's reference. */
static void qntb_detach(QntbConn *c)
{
    QntbState *s = c->s;
    QntbPeer *p = c->peer;
    QntbTx *t;

    qemu_mutex_lock(&s->tx_lock);
    qatomic_set(&p->conn, NULL);
    c->closed = true;
    while ((t = QSIMPLEQ_FIRST(&c->txq))) {
        QSIMPLEQ_REMOVE_HEAD(&c->txq, next);
        qntb_tx_free(t);
    }
    c->tx_bytes = 0;
    qemu_mutex_unlock(&s->tx_lock);

    qemu_mutex_lock(&c->send_lock);     /* the tx thread is not using fd */
    close(c->fd);
    qemu_mutex_unlock(&c->send_lock);
    qntb_conn_put(c);
}

static void *qntb_rx_thread(void *opaque)
{
    QntbState *s = opaque;
    QntbPeer *p = qntb_peer0(s);

    while (!qatomic_read(&s->stopping)) {
        int fd = s->server ? accept4(s->listen_fd, NULL, NULL, SOCK_CLOEXEC)
                           : qntb_connect(s);
        QntbConn *c;

        if (fd < 0) {
            if (!qatomic_read(&s->stopping)) {
                g_usleep(100 * 1000);
            }
            continue;
        }
        c = qntb_attach(p, fd);
        if (!c) {
            break;
        }
        qntb_enqueue_event(c, QNTB_EV_CONNECTED);

        for (;;) {
            QntbHdr h;
            QntbMsg *m;

            if (!qntb_read_full(c, &h, sizeof(h)) ||
                h.len > QNTB_MAX_PAYLOAD) {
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
            qatomic_set(&c->last_rx_ms, qntb_now_ms());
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

        /* before anything else: the peer may already reuse its memory */
        qemu_mutex_lock(&s->lock);
        for (unsigned i = 0; i < s->mw_count; i++) {
            qntb_fast_drop(p, i);
        }
        qemu_mutex_unlock(&s->lock);
        qntb_close_rx_fds(c);
        qntb_detach(c);
        qntb_enqueue_event(c, QNTB_EV_DISCONNECTED);
        qntb_conn_put(c);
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
        ((d->flags & DESC_SRC_MW) && d->src_mw >= s->mw_count) ||
        ((d->flags & DESC_DST_MW) && d->dst_mw >= s->mw_count)) {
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
 * Under lock: process one chunk of channel @c. Drops the lock while the
 * data moves. Returns after the chunk, whatever happened.
 */
static void qntb_dma_step(QntbState *s, QntbDmaChan *c)
{
    QntbPeer *p = qntb_peer0(s);
    QntbDesc *d = &c->cur;
    uint32_t code = QNTB_OK, gen, tag, chunk, fgen = 0;
    uint64_t src, dst, moff = 0;
    bool src_mw, dst_mw, fast = false;
    QntbFastMw *fm = NULL;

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
    if ((src_mw || dst_mw) && !p->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;    /* sender check, §7.4 */
        qntb_dma_fail(s, c, QNTB_DMA_ERR_LINK);
        return;
    }
    chunk = MIN(d->len - c->done, QNTB_DMA_CHUNK);
    src = d->src + c->done;
    dst = d->dst + c->done;
    tag = p->peer_accept;
    gen = c->gen;

    /* through the mapping if the window is live and covers the chunk */
    if ((src_mw || dst_mw) && s->fast_local) {
        fm = &p->fast[src_mw ? d->src_mw : d->dst_mw];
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
    qemu_mutex_unlock(&s->lock);

    if (fast) {
        /*
         * Directly between local RAM and the peer's RAM. A revoke during the
         * copy sends the rest to the all-ones file, and gen tells us.
         */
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

        qntb_call(p, QNTB_MSG_MW_RD, &op, sizeof(op), NULL, 0, s->dma_buf,
                  chunk, &code);
    } else if (!qntb_ram_rw(s, src, s->dma_buf, chunk, false)) {
        code = QNTB_DMA_ERR_LOCAL;
    }
    if (code == QNTB_OK && !fast) {
        if (dst_mw) {
            QntbMwOp op = { .accept = tag, .mw = d->dst_mw, .len = chunk,
                            .off = dst };

            /* acked: the data is in peer memory before status is written */
            qntb_call(p, QNTB_MSG_MW_WR, &op, sizeof(op), s->dma_buf, chunk,
                      NULL, 0, &code);
        } else if (!qntb_ram_rw(s, dst, s->dma_buf, chunk, true)) {
            code = QNTB_DMA_ERR_LOCAL;
        }
    }

    qemu_mutex_lock(&s->lock);
    c->inflight = false;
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

static void *qntb_dma_thread(void *opaque)
{
    QntbState *s = opaque;

    rcu_register_thread();      /* qntb_ram_rw() uses RCU */
    qemu_mutex_lock(&s->lock);
    while (!s->stopping) {
        bool worked = false;

        /* one chunk per channel per round: channels progress evenly */
        for (unsigned i = 0; i < s->dma_channels && !s->stopping; i++) {
            if (qntb_dma_runnable(&s->dma[i])) {
                qntb_dma_step(s, &s->dma[i]);
                worked = true;
            }
        }
        if (!worked && !s->stopping) {
            qemu_cond_wait(&s->dma_cond, &s->lock);
        }
    }
    qemu_mutex_unlock(&s->lock);
    rcu_unregister_thread();
    return NULL;
}

/*
 * Under lock: wait until no chunk of a stopped channel is still moving, so
 * that the effect of CTRL.ENABLE = 0, RESET or BME = 0 is guaranteed when a
 * BAR0 read returns (SPEC §4, §9.6).
 */
static void qntb_dma_barrier(QntbState *s)
{
    for (unsigned i = 0; i < s->dma_channels; i++) {
        QntbDmaChan *c = &s->dma[i];

        /* gen moves on stop, reset and error, even if re-enabled since */
        while (c->inflight && (c->inflight_gen != c->gen || !qntb_bme(s))) {
            qemu_cond_wait(&s->dma_cond, &s->lock);
        }
    }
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
            c->ring_base + (uint64_t)QNTB_DESC_SIZE * c->ring_size < c->ring_base ||
            c->head - c->tail > c->ring_size) {
            qntb_dma_fail(s, c, QNTB_DMA_ERR_CONFIG);
            break;
        }
        c->enabled = true;
        qemu_cond_broadcast(&s->dma_cond);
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
        qemu_cond_broadcast(&s->dma_cond);
        break;
    default:
        break;
    }
}

/* ---- BAR0 registers ----------------------------------------------------- */

static void qntb_reset_bar0(QntbState *s)
{
    QntbPeer *p = qntb_peer0(s);

    if (p->up) {
        /* SPEC §8: the link drops; LINK_GEN counts it, events are cleared. */
        p->up = false;
        p->link_gen++;
        p->down_since_ms = qntb_now_ms();
        qntb_fast_apply_all(p);
    }
    s->dev_status = 0;
    s->link_ctrl = 0;
    s->event_status = 0;
    s->evt_lag_bits = 0;            /* a lagged event must not outlive reset */
    timer_del(s->evt_lag_timer);
    s->event_mask = QNTB_EVT_ALL;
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
    qntb_send_state(p);
    qntb_fast_offer(p);
}

static uint32_t qntb_reg_read(QntbState *s, uint32_t off)
{
    if (off >= QNTB_REG_SPAD && off < QNTB_REG_SPAD + 4 * s->spads) {
        return s->spad[(off - QNTB_REG_SPAD) / 4];
    }
    if (off >= QNTB_REG_MW_BASE &&
        off < QNTB_REG_MW_BASE + QNTB_REG_MW_STRIDE * s->mw_count) {
        unsigned i = (off - QNTB_REG_MW_BASE) / QNTB_REG_MW_STRIDE;
        QntbMw *mw = &s->mw[i];

        switch ((off - QNTB_REG_MW_BASE) % QNTB_REG_MW_STRIDE) {
        case QNTB_MW_BAR:           return i == 0 ? QNTB_BAR_MW0 : QNTB_BAR_MW1;
        case QNTB_MW_SIZE:          return (uint32_t)s->mw_size[i];
        case QNTB_MW_SIZE + 4:      return s->mw_size[i] >> 32;
        case QNTB_MW_XLAT_ALIGN:    return qntb_xlat_align(s, i);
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
    if (off >= QNTB_REG_DMA_BASE &&
        off < QNTB_REG_DMA_BASE + QNTB_REG_DMA_STRIDE * s->dma_channels) {
        return qntb_dma_read(s, (off - QNTB_REG_DMA_BASE) / QNTB_REG_DMA_STRIDE,
                             (off - QNTB_REG_DMA_BASE) % QNTB_REG_DMA_STRIDE);
    }

    switch (off) {
    case QNTB_REG_MAGIC:        return QNTB_MAGIC;
    case QNTB_REG_VERSION:      return QNTB_VERSION;
    case QNTB_REG_FEATURES:
        return QNTB_FEAT_SPAD | QNTB_FEAT_PEER_SPAD_READ |
               (s->dma_channels ? QNTB_FEAT_DMA : 0) |
               (s->msi_fwd ? QNTB_FEAT_MSI_FWD : 0);
    case QNTB_REG_DEV_STATUS:   return s->dev_status;
    case QNTB_REG_LINK_CTRL:    return s->link_ctrl;
    case QNTB_REG_LINK_STATUS:  return qntb_link_status(s);
    case QNTB_REG_EVENT_STATUS: return s->event_status;
    case QNTB_REG_EVENT_MASK:   return s->event_mask;
    case QNTB_REG_LINK_GEN:     return qntb_peer0(s)->link_gen;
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

static void qntb_xlat_ctrl(QntbState *s, unsigned i, uint32_t val)
{
    QntbMw *mw = &s->mw[i];

    if (!(val & QNTB_XLAT_ENABLE)) {
        /*
         * SPEC §7.2: later peer accesses are dropped. Inbound accesses are
         * applied under s->lock, so none is in progress once we hold it.
         */
        mw->enabled = false;
        mw->err = false;
        /* REVOKE goes ahead of the next SYNC */
        qntb_fast_offer(qntb_peer0(s));
        return;
    }
    if (mw->enabled) {
        return;
    }
    if (mw->xlat_addr % qntb_xlat_align(s, i) || mw->xlat_size % (4 * KiB) ||
        mw->xlat_size == 0 || mw->xlat_size > s->mw_size[i] ||
        mw->xlat_addr + mw->xlat_size < mw->xlat_addr) {
        mw->err = true;
        return;
    }
    mw->enabled = true;
    mw->err = false;
    qntb_fast_offer(qntb_peer0(s));
}

static void qntb_peer_db(QntbState *s, uint64_t bits)
{
    QntbPeer *p = qntb_peer0(s);
    QntbDbSet d = { .accept = p->peer_accept, .bits = bits };

    if (!p->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
        return;
    }
    qntb_send(p, QNTB_MSG_DB_SET, &d, sizeof(d), NULL, 0);
    s->peer_posted = true;
}

static void qntb_reg_write(QntbState *s, uint32_t off, uint32_t val)
{
    QntbPeer *p = qntb_peer0(s);

    if (off >= QNTB_REG_SPAD && off < QNTB_REG_SPAD + 4 * s->spads) {
        s->spad[(off - QNTB_REG_SPAD) / 4] = val;
        return;
    }
    if (off >= QNTB_REG_PEER_SPAD && off < QNTB_REG_PEER_SPAD + 4 * s->spads) {
        QntbSpadWr w = { .accept = p->peer_accept,
                         .idx = (off - QNTB_REG_PEER_SPAD) / 4, .val = val };

        if (!p->up) {
            s->dev_status |= QNTB_DEV_PEER_DROP;
            return;
        }
        qntb_send(p, QNTB_MSG_SPAD_WR, &w, sizeof(w), NULL, 0);
        s->peer_posted = true;
        return;
    }
    if (off >= QNTB_REG_MW_BASE &&
        off < QNTB_REG_MW_BASE + QNTB_REG_MW_STRIDE * s->mw_count) {
        unsigned i = (off - QNTB_REG_MW_BASE) / QNTB_REG_MW_STRIDE;
        QntbMw *mw = &s->mw[i];

        switch ((off - QNTB_REG_MW_BASE) % QNTB_REG_MW_STRIDE) {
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
            qntb_xlat_ctrl(s, i, val);
            break;
        }
        return;
    }
    if (off >= QNTB_REG_DMA_BASE &&
        off < QNTB_REG_DMA_BASE + QNTB_REG_DMA_STRIDE * s->dma_channels) {
        qntb_dma_write(s, (off - QNTB_REG_DMA_BASE) / QNTB_REG_DMA_STRIDE,
                       (off - QNTB_REG_DMA_BASE) % QNTB_REG_DMA_STRIDE, val);
        return;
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
        if (was != !!(s->link_ctrl & QNTB_LINK_ENABLE)) {
            qntb_send_state(p);
        }
        qntb_update_link(p);
        qntb_fast_offer(p);
        break;
    }
    case QNTB_REG_EVENT_STATUS:
        s->event_status &= ~val;
        break;
    case QNTB_REG_EVENT_MASK: {
        uint32_t before = s->event_status & ~s->event_mask;

        s->event_mask = val & QNTB_EVT_ALL;
        if ((s->event_status & ~s->event_mask) & ~before) {
            qntb_trigger(s, QNTB_VEC_EVENT);
        }
        break;
    }
    case QNTB_REG_RESET:
        if (val == QNTB_RESET_KEY) {
            qntb_reset_bar0(s);
            qntb_update_link(p);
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

static uint32_t qntb_peer_spad_read(QntbState *s, uint32_t idx)
{
    QntbPeer *p = qntb_peer0(s);
    QntbSpadRd r = { .idx = idx };
    uint32_t v = ~0u, code;

    qemu_mutex_lock(&s->lock);
    if (!p->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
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

static uint64_t qntb_bar0_read(void *opaque, hwaddr addr, unsigned size)
{
    QntbState *s = opaque;
    uint64_t ret = 0;

    qntb_sync(s);
    if (!qntb_bar0_valid(addr, size)) {
        qemu_mutex_lock(&s->lock);
        s->dev_status |= QNTB_DEV_BAD_ACCESS;
        qemu_mutex_unlock(&s->lock);
        return size >= 8 ? ~0ULL : (1ULL << (8 * size)) - 1;
    }
    if (addr + size > QNTB_REG_PEER_SPAD &&
        addr < QNTB_REG_PEER_SPAD + 4 * s->spads) {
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
    qemu_mutex_lock(&s->lock);
    qntb_dma_barrier(s);
    for (unsigned i = 0; i < size; i += 4) {
        ret |= (uint64_t)qntb_reg_read(s, addr + i) << (8 * i);
    }
    qemu_mutex_unlock(&s->lock);
    return ret;
}

/*
 * A posted message to the peer and a later direct store into a mapped
 * window must stay in program order (SPEC §13.1). The direct store can't
 * wait, so while a window is live the message is made non-posted.
 */
static void qntb_order_posted(QntbState *s)
{
    if (qntb_fast_any_live(qntb_peer0(s))) {
        qntb_sync(s);
    }
}

static void qntb_bar0_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    QntbState *s = opaque;
    bool posted;

    qemu_mutex_lock(&s->lock);
    s->peer_posted = false;
    if (!qntb_bar0_valid(addr, size)) {
        s->dev_status |= QNTB_DEV_BAD_ACCESS;
    } else if (size != 8 || !qntb_reg_write_db64(s, addr, val)) {
        for (unsigned i = 0; i < size; i += 4) {
            qntb_reg_write(s, addr + i, val >> (8 * i));
        }
    }
    posted = s->peer_posted;
    qemu_mutex_unlock(&s->lock);
    if (posted) {
        qntb_order_posted(s);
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

static uint64_t qntb_mw_read(void *opaque, hwaddr addr, unsigned size)
{
    QntbMwBar *b = opaque;
    QntbState *s = b->s;
    QntbPeer *p = qntb_peer0(s);
    QntbMwOp op = { .mw = b->idx, .len = size, .off = addr };
    uint8_t buf[8];
    uint32_t code;

    qemu_mutex_lock(&s->lock);
    if (!p->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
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
    QntbPeer *p = qntb_peer0(s);
    QntbMwOp op = { .id = 0, .mw = b->idx, .len = size, .off = addr };
    uint8_t buf[8];

    stn_le_p(buf, size, val);
    qemu_mutex_lock(&s->lock);
    if (!p->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
        qemu_mutex_unlock(&s->lock);
        return;
    }
    op.accept = p->peer_accept;
    /* posted, and ordered with everything else this end sends */
    qntb_send(p, QNTB_MSG_MW_WR, &op, sizeof(op), buf, size);
    qemu_mutex_unlock(&s->lock);
    qntb_order_posted(s);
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
        bool revoked;

        qemu_mutex_lock(&s->lock);
        /* BME changes what may be mapped */
        revoked = qntb_fast_offer(qntb_peer0(s));
        qemu_mutex_unlock(&s->lock);
        if (revoked) {
            qntb_sync(s);       /* BME = 0 takes effect now, mappings too */
        }
    }
    if (ranges_overlap(addr, len, PCI_COMMAND, 2) && !qntb_bme(s)) {
        /* SPEC §2: BME = 0 stops DMA; wait for a chunk in flight. */
        qemu_mutex_lock(&s->lock);
        for (unsigned i = 0; i < s->dma_channels; i++) {
            QntbDmaChan *c = &s->dma[i];

            if (qntb_dma_runnable(c)) {
                c->busy = false;    /* no status written, TAIL stays */
                qntb_dma_fail(s, c, QNTB_DMA_ERR_BME);
            }
        }
        qemu_cond_broadcast(&s->dma_cond);
        qntb_dma_barrier(s);
        qemu_mutex_unlock(&s->lock);
    }
}

static void qntb_reset(DeviceState *dev)
{
    QntbState *s = QNTB(dev);
    QntbPeer *p = qntb_peer0(s);
    bool granted = false;

    qemu_mutex_lock(&s->lock);
    for (unsigned i = 0; i < s->mw_count; i++) {
        granted |= p->grant_out[i];
    }
    qntb_reset_bar0(s);
    qntb_update_link(p);
    qemu_cond_broadcast(&s->dma_cond);
    /* function reset: no DMA chunk may still be moving afterwards */
    for (unsigned i = 0; i < s->dma_channels; i++) {
        while (s->dma[i].inflight) {
            qemu_cond_wait(&s->dma_cond, &s->lock);
        }
    }
    qemu_mutex_unlock(&s->lock);
    if (granted) {
        qntb_sync(s);       /* SPEC §8: the peer's mappings are gone too */
    }
}

static bool qntb_check_config(QntbState *s, Error **errp)
{
    if (!s->sock_path || !*s->sock_path) {
        error_setg(errp, "qntb: 'socket' is required");
        return false;
    }
    if (strlen(s->sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        error_setg(errp, "qntb: socket path too long");
        return false;
    }
    if (s->mw_count < 1 || s->mw_count > QNTB_MAX_MWS) {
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
    /* under tx_lock: qntb_attach either sees stopping or we see its fd */
    qemu_mutex_lock(&s->tx_lock);
    qatomic_set(&s->stopping, true);
    for (unsigned i = 0; i < s->n_peers; i++) {
        qntb_peer_drop_locked(&s->peers[i]);
    }
    qemu_cond_broadcast(&s->tx_cond);
    qemu_mutex_unlock(&s->tx_lock);
    if (s->listen_fd >= 0) {
        shutdown(s->listen_fd, SHUT_RDWR);
    }
    qemu_mutex_lock(&s->q_lock);
    qemu_cond_broadcast(&s->q_cond);
    qemu_mutex_unlock(&s->q_lock);
    qemu_mutex_lock(&s->lock);
    qemu_cond_broadcast(&s->dma_cond);
    qemu_mutex_unlock(&s->lock);
    qntb_fail_waiters(s, 0);

    qemu_thread_join(&s->rx_thread);
    qemu_thread_join(&s->apply_thread);
    qemu_thread_join(&s->dma_thread);
    qemu_thread_join(&s->tx_thread);
    s->threads_started = false;
}

/*
 * Remove a socket file left by an earlier run, but never a live socket of
 * another QEMU or a file that is not a socket.
 */
static bool qntb_remove_stale_socket(const char *path, Error **errp)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    struct stat st;
    int fd;
    bool live;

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
    live = fd >= 0 && connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0;
    if (fd >= 0) {
        close(fd);
    }
    if (live) {
        error_setg(errp, "qntb: %s is in use by another process", path);
        return false;
    }
    unlink(path);
    return true;
}

static void qntb_realize(PCIDevice *pd, Error **errp)
{
    QntbState *s = QNTB(pd);
    uint8_t mw_type = PCI_BASE_ADDRESS_SPACE_MEMORY |
                      PCI_BASE_ADDRESS_MEM_TYPE_64 |
                      PCI_BASE_ADDRESS_MEM_PREFETCH;

    if (!qntb_check_config(s, errp)) {
        return;
    }
    s->n_peers = 1;
    for (unsigned i = 0; i < s->n_peers; i++) {
        s->peers[i].s = s;
    }
    s->listen_fd = -1;
    s->nvec = 1 + s->db_vectors + qntb_n_spare(s);
    pci_config_set_interrupt_pin(pd->config, 0);

    memory_region_init_io(&s->bar0, OBJECT(s), &qntb_bar0_ops, s,
                          "qntb-ctrl", QNTB_BAR0_SIZE);
    pci_register_bar(pd, QNTB_BAR_CTRL, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->bar0);
    memory_region_init(&s->bar1, OBJECT(s), "qntb-msix", QNTB_BAR1_SIZE);
    pci_register_bar(pd, QNTB_BAR_MSIX, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->bar1);
    for (unsigned i = 0; i < s->mw_count; i++) {
        QntbMwBar *b = &s->mwbar[i];

        b->s = s;
        b->idx = i;
        memory_region_init_io(&b->mr, OBJECT(s), &qntb_mw_ops, b,
                              i ? "qntb-mw1" : "qntb-mw0", s->mw_size[i]);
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

    if (s->server) {
        struct sockaddr_un sa = { .sun_family = AF_UNIX };
        bool bound = false;

        pstrcpy(sa.sun_path, sizeof(sa.sun_path), s->sock_path);
        if (!qntb_remove_stale_socket(s->sock_path, errp)) {
            migrate_del_blocker(&s->migration_blocker);
            msix_uninit(pd, &s->bar1, &s->bar1);
            qntb_fast_exit(s);
            return;
        }
        s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s->listen_fd < 0 ||
            !(bound = bind(s->listen_fd, (struct sockaddr *)&sa,
                           sizeof(sa)) == 0) ||
            listen(s->listen_fd, 1) < 0) {
            error_setg_errno(errp, errno, "qntb: cannot listen on %s",
                             s->sock_path);
            if (s->listen_fd >= 0) {
                close(s->listen_fd);
                s->listen_fd = -1;
            }
            if (bound) {
                unlink(s->sock_path);
            }
            migrate_del_blocker(&s->migration_blocker);
            msix_uninit(pd, &s->bar1, &s->bar1);
            qntb_fast_exit(s);
            return;
        }
    }

    qemu_mutex_init(&s->lock);
    qemu_mutex_init(&s->tx_lock);
    qemu_mutex_init(&s->q_lock);
    qemu_mutex_init(&s->resp_lock);
    qemu_cond_init(&s->q_cond);
    qemu_cond_init(&s->resp_cond);
    qemu_cond_init(&s->dma_cond);
    qemu_cond_init(&s->tx_cond);
    QSIMPLEQ_INIT(&s->queue);
    QLIST_INIT(&s->waiters);
    s->dma_buf = g_malloc(QNTB_DMA_CHUNK);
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

    qemu_thread_create(&s->rx_thread, "qntb-rx", qntb_rx_thread, s,
                       QEMU_THREAD_JOINABLE);
    qemu_thread_create(&s->apply_thread, "qntb-apply", qntb_apply_thread, s,
                       QEMU_THREAD_JOINABLE);
    qemu_thread_create(&s->dma_thread, "qntb-dma", qntb_dma_thread, s,
                       QEMU_THREAD_JOINABLE);
    qemu_thread_create(&s->tx_thread, "qntb-tx", qntb_tx_thread, s,
                       QEMU_THREAD_JOINABLE);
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

        /* the rx thread detaches before it ends; this is only a safety net */
        if (p->conn) {
            QntbConn *c = p->conn;

            p->conn = NULL;
            c->closed = true;
            close(c->fd);
            qntb_conn_put(c);
        }
        timer_free(p->link_timer);
        timer_free(p->state_lag_timer);
    }
    if (s->listen_fd >= 0) {
        close(s->listen_fd);
        unlink(s->sock_path);
    }
    timer_free(s->evt_lag_timer);
    qemu_bh_delete(s->irq_bh);
    qemu_bh_delete(s->fast_bh);
    qntb_fast_exit(s);
    g_free(s->dma_buf);
    migrate_del_blocker(&s->migration_blocker);
    msix_uninit(pd, &s->bar1, &s->bar1);
    qemu_cond_destroy(&s->tx_cond);
    qemu_cond_destroy(&s->dma_cond);
    qemu_cond_destroy(&s->resp_cond);
    qemu_cond_destroy(&s->q_cond);
    qemu_mutex_destroy(&s->resp_lock);
    qemu_mutex_destroy(&s->q_lock);
    qemu_mutex_destroy(&s->tx_lock);
    qemu_mutex_destroy(&s->lock);
    qemu_mutex_destroy(&s->fast_lock);
}

static const Property qntb_properties[] = {
    DEFINE_PROP_STRING("socket", QntbState, sock_path),
    DEFINE_PROP_BOOL("server", QntbState, server, false),
    DEFINE_PROP_UINT32("mw-count", QntbState, mw_count, 2),
    DEFINE_PROP_SIZE("mw0-size", QntbState, mw_size[0], 4 * MiB),
    DEFINE_PROP_SIZE("mw1-size", QntbState, mw_size[1], 1 * MiB),
    DEFINE_PROP_UINT32("spads", QntbState, spads, 16),
    DEFINE_PROP_UINT32("doorbells", QntbState, doorbells, 32),
    DEFINE_PROP_UINT32("db-vectors", QntbState, db_vectors, 4),
    DEFINE_PROP_UINT32("msix-spare", QntbState, msix_spare, 4),
    DEFINE_PROP_UINT32("dma-channels", QntbState, dma_channels, 4),
    DEFINE_PROP_BOOL("msi-fwd", QntbState, msi_fwd, true),
    DEFINE_PROP_BOOL("fast-mw", QntbState, fast_mw, false),
    DEFINE_PROP_UINT32("link-dwell-ms", QntbState, link_dwell_ms,
                       QNTB_LINK_DWELL_MS),
    DEFINE_PROP_UINT32("event-lag-ms", QntbState, event_lag_ms, 0),
    DEFINE_PROP_UINT32("state-lag-ms", QntbState, state_lag_ms, 0),
    DEFINE_PROP_BOOL("drop-link-down", QntbState, drop_link_down, false),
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
