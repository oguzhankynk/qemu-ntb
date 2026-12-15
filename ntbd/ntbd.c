// SPDX-License-Identifier: MIT
/*
 * ntbd: qntb virtual NTB device (docs/SPEC.md v0.3) as a vfio-user server.
 *
 * One process, one thread, two libvfio-user contexts: side A and side B,
 * each served to one QEMU over its own UNIX socket. Both sides share state
 * in this process, so peer operations are applied immediately.
 *
 * Link, scratchpads, doorbells, MSI-X, memory windows (P2) and the DMA
 * engine of SPEC §9 (P4). No MSI forwarding (MSI_FWD = 0).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <vfio-user/libvfio-user.h>

#include "qntb_hw.h"

#define MAX_SPADS        128
#define MAX_MWS          2
#define MAX_DMA_REGIONS  64
#define MAX_DMA_CHANS    8
#define DMA_CHUNK        (64u << 10)    /* SPEC §9.4: re-check per chunk */
#define DMA_ROUND_BUDGET (1u << 20)     /* bytes per side per poll round */
#define DMA_MAX_LEN      (16u << 20)
#define DMA_DESC_SIZE    32
#define DMA_DESC_COST    4096           /* minimum budget charge per descriptor */
#define LINK_DWELL_MS    100

struct dma_region {
    uint64_t iova;
    uint64_t len;
    uint8_t *vaddr;     /* NULL: not mapped, unusable */
    uint32_t prot;      /* PROT_READ / PROT_WRITE of the mapping */
};

struct mw_state {
    uint64_t xlat_addr;
    uint64_t xlat_size;
    bool enabled;       /* XLAT_CTRL.ENABLE / XLAT_STATUS.ACTIVE */
    bool err;           /* XLAT_STATUS.ERR */
};

/* SPEC §9.3 descriptor, little-endian (host is x86-64) */
struct qntb_desc {
    uint64_t src;
    uint64_t dst;
    uint32_t len;
    uint16_t flags;
    uint8_t src_mw;
    uint8_t dst_mw;
    uint32_t status;
    uint32_t rsvd;
} __attribute__((packed));
_Static_assert(sizeof(struct qntb_desc) == DMA_DESC_SIZE, "descriptor size");

#define DESC_IRQ     (1u << 0)
#define DESC_SRC_MW  (1u << 1)
#define DESC_DST_MW  (1u << 2)

enum dma_err {
    DMA_ERR_DESC = 1, DMA_ERR_LOCAL = 2, DMA_ERR_MW = 3, DMA_ERR_LINK = 4,
    DMA_ERR_RING = 5, DMA_ERR_HEAD = 6, DMA_ERR_BME = 7, DMA_ERR_CONFIG = 8,
};

struct dma_chan_state {
    uint64_t ring_base;
    uint32_t ring_size;
    bool enabled;
    uint32_t head;
    uint32_t tail;
    bool err;
    uint32_t err_info;
    bool busy;                  /* cur holds a descriptor in progress */
    struct qntb_desc cur;       /* read once from the ring (SPEC §9.4) */
    uint32_t done;              /* bytes of cur already copied */
};

struct config {
    unsigned mw_count;
    uint64_t mw_size[MAX_MWS];
    unsigned spads;
    unsigned doorbells;
    unsigned db_vectors;
    unsigned dma_channels;
};

struct ntbd;

struct side {
    struct ntbd *nd;
    int id;                         /* 0 = A, 1 = B */
    const char *sock_path;
    vfu_ctx_t *ctx;
    bool attached;                  /* client connected (PEER_PRESENT seen by peer) */

    /* BAR0 state (SPEC §4.1) */
    uint32_t dev_status;
    uint32_t link_ctrl;
    uint32_t event_status;
    uint32_t event_mask;
    uint32_t link_gen;
    uint64_t db_status;
    uint64_t db_mask;
    uint32_t spad[MAX_SPADS];
    struct mw_state mw[MAX_MWS];
    struct dma_chan_state dma[MAX_DMA_CHANS];

    bool up;                        /* LINK_STATUS.UP as last computed */
    uint64_t down_since_ms;         /* when UP last went 1 -> 0 */

    struct dma_region regions[MAX_DMA_REGIONS];
    unsigned nregions;
    bool warned_unmapped;           /* once per connection */
    uint64_t log_window_ms;         /* libvfio-user log rate limit */
    unsigned log_budget;
    unsigned log_suppressed;
    size_t msix_off;                /* MSI-X capability in config space */
};

struct ntbd {
    struct config cfg;
    struct side side[2];
    int verbose;
};

static volatile sig_atomic_t stop_requested;

static void
on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static uint64_t
now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
logmsg(const struct side *s, const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "ntbd[%c]: ", s ? 'A' + s->id : '-');
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

#define dbg(s, ...) do { if ((s)->nd->verbose) logmsg((s), __VA_ARGS__); } while (0)

static struct side *
peer_of(struct side *s)
{
    return &s->nd->side[s->id ^ 1];
}

static uint64_t
db_valid(const struct ntbd *nd)
{
    unsigned n = nd->cfg.doorbells;

    return n >= 64 ? ~0ULL : ((1ULL << n) - 1);
}

static unsigned
msix_vectors(const struct ntbd *nd)
{
    return 1 + nd->cfg.db_vectors;      /* n_spare = 0 because MSI_FWD = 0 */
}

static uint32_t
xlat_align(const struct ntbd *nd, unsigned i)
{
    return i == nd->cfg.mw_count - 1 ? (1u << 20) : 4096;
}

static bool
bus_master_enabled(struct side *s)
{
    vfu_pci_config_space_t *cs = vfu_pci_get_config_space(s->ctx);

    return cs->hdr.cmd.bme;
}

static struct msixcap *
msix_cap(struct side *s)
{
    return (struct msixcap *)(vfu_pci_get_config_space(s->ctx)->raw + s->msix_off);
}

static bool
msix_enabled(struct side *s)
{
    return s->msix_off && msix_cap(s)->mxc.mxe;
}

/* ---- interrupts ------------------------------------------------------- */

static void
trigger_vector(struct side *s, unsigned vec)
{
    if (!s->attached || !bus_master_enabled(s) || !msix_enabled(s)) {
        return;     /* SPEC §5.5: status bits stay set */
    }
    /* Make earlier stores to guest memory visible before the interrupt. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (vfu_irq_trigger(s->ctx, vec) < 0 && errno != ENOENT) {
        dbg(s, "irq %u trigger failed: %s", vec, strerror(errno));
    }
}

static void
raise_event(struct side *s, uint32_t bits)
{
    uint32_t before = s->event_status & ~s->event_mask;

    s->event_status |= bits & QNTB_EVT_ALL;
    if ((s->event_status & ~s->event_mask) & ~before) {
        trigger_vector(s, QNTB_VEC_EVENT);
    }
}

/* Send at most one message per vector for the doorbell bits in @fire. */
static void
fire_db_vectors(struct side *s, uint64_t fire)
{
    unsigned nvec = s->nd->cfg.db_vectors;
    bool hit[32] = { false };

    for (unsigned i = 0; i < 64; i++) {
        if (fire & (1ULL << i)) {
            hit[i % nvec] = true;
        }
    }
    for (unsigned v = 0; v < nvec; v++) {
        if (hit[v]) {
            trigger_vector(s, QNTB_VEC_DB_FIRST + v);
        }
    }
}

static void
db_set_bits(struct side *s, uint64_t bits)
{
    uint64_t newly;

    bits &= db_valid(s->nd);
    newly = bits & ~s->db_status;
    s->db_status |= bits;
    fire_db_vectors(s, newly & ~s->db_mask);
}

static void
db_mask_clear(struct side *s, uint64_t bits)
{
    uint64_t unmasked;

    bits &= db_valid(s->nd);
    unmasked = bits & s->db_mask;
    s->db_mask &= ~bits;
    fire_db_vectors(s, unmasked & s->db_status);   /* SPEC §5.1 resend rule */
}

/* ---- link (SPEC §6) --------------------------------------------------- */

static bool
peer_present(struct side *s)
{
    return s->attached && peer_of(s)->attached;
}

static bool
peer_enabled(struct side *s)
{
    return peer_present(s) && (peer_of(s)->link_ctrl & QNTB_LINK_ENABLE);
}

static uint64_t next_link_check_ms;     /* 0: none pending */

/* the end of side @s's hold-off after a drop, 0 if it is not held off */
static uint64_t
held_until(struct side *s, uint64_t now)
{
    uint64_t at = s->down_since_ms + LINK_DWELL_MS;

    return s->down_since_ms && now < at ? at : 0;
}

/*
 * The hold-off belongs to the link (SPEC §6.1): a side does not come up
 * while either side is held off, so both come up in the same pass.
 */
static void
update_link(struct ntbd *nd)
{
    uint64_t now = now_ms();

    for (int i = 0; i < 2; i++) {
        struct side *s = &nd->side[i];
        bool want = (s->link_ctrl & QNTB_LINK_ENABLE) && peer_enabled(s);
        uint64_t h0 = held_until(s, now), h1 = held_until(peer_of(s), now);

        if (want && !s->up && (h0 || h1)) {
            uint64_t at = h0 > h1 ? h0 : h1;

            if (!next_link_check_ms || at < next_link_check_ms) {
                next_link_check_ms = at;
            }
            continue;       /* SPEC §6.1 / §13.7: stay down >= 100 ms */
        }
        if (want == s->up) {
            continue;
        }
        s->up = want;
        s->link_gen++;
        if (!want) {
            s->down_since_ms = now;
        }
        logmsg(s, "link %s (gen %u)", want ? "UP" : "DOWN", s->link_gen);
        raise_event(s, want ? QNTB_EVT_LINK_UP : QNTB_EVT_LINK_DOWN);
    }
}

static uint32_t
link_status(struct side *s)
{
    uint32_t v = 0;

    if (s->up) {
        v |= QNTB_LINK_UP;
        v |= QNTB_LINK_SPEED_VALUE << QNTB_LINK_SPEED_SHIFT;
        v |= QNTB_LINK_WIDTH_VALUE << QNTB_LINK_WIDTH_SHIFT;
    }
    if (peer_present(s)) {
        v |= QNTB_LINK_PEER_PRESENT;
    }
    if (peer_enabled(s)) {
        v |= QNTB_LINK_PEER_ENABLED;
    }
    if (s->id == 1) {
        v |= QNTB_LINK_SIDE;
    }
    return v;
}

/* ---- guest memory ----------------------------------------------------- */

static void
dma_register(vfu_ctx_t *ctx, vfu_dma_info_t *info)
{
    struct side *s = vfu_get_private(ctx);
    struct dma_region *r;

    if (info->vaddr == NULL) {
        if (!s->warned_unmapped) {
            /*
             * Normal for ROM (e.g. the BIOS at 0xfffc0000). If guest RAM is
             * reported here, QEMU lacks memory-backend-memfd,share=on.
             */
            logmsg(s, "DMA region iova=%p len=%#zx has no shareable mapping "
                   "(ROM, or RAM without share=on); accesses to it are dropped",
                   info->iova.iov_base, info->iova.iov_len);
            s->warned_unmapped = true;
        }
        return;
    }
    for (unsigned i = 0; i < s->nregions; i++) {
        r = &s->regions[i];
        if (r->iova == (uint64_t)(uintptr_t)info->iova.iov_base &&
            r->len == info->iova.iov_len) {
            r->vaddr = info->vaddr;     /* identical re-map: replace */
            r->prot = info->prot;
            return;
        }
    }
    if (s->nregions == MAX_DMA_REGIONS) {
        logmsg(s, "too many DMA regions, ignoring iova=%p", info->iova.iov_base);
        return;
    }
    r = &s->regions[s->nregions++];
    r->iova = (uint64_t)(uintptr_t)info->iova.iov_base;
    r->len = info->iova.iov_len;
    r->vaddr = info->vaddr;
    r->prot = info->prot;
    dbg(s, "DMA region iova=%#" PRIx64 " len=%#" PRIx64 " prot=%c%c", r->iova, r->len,
        (r->prot & PROT_READ) ? 'r' : '-', (r->prot & PROT_WRITE) ? 'w' : '-');
}

static void
dma_unregister(vfu_ctx_t *ctx, vfu_dma_info_t *info)
{
    struct side *s = vfu_get_private(ctx);
    uint64_t iova = (uint64_t)(uintptr_t)info->iova.iov_base;

    for (unsigned i = 0; i < s->nregions; ) {
        if (s->regions[i].iova == iova && s->regions[i].len == info->iova.iov_len) {
            s->regions[i] = s->regions[--s->nregions];  /* remove every match */
        } else {
            i++;
        }
    }
}

/* Host pointer for [addr, addr + len) in @s's guest memory, or NULL. */
static uint8_t *
guest_ptr(struct side *s, uint64_t addr, uint64_t len, bool is_write)
{
    uint32_t need = is_write ? PROT_WRITE : PROT_READ;

    for (unsigned i = 0; i < s->nregions; i++) {
        struct dma_region *r = &s->regions[i];

        if (addr >= r->iova && addr - r->iova < r->len &&
            len <= r->len - (addr - r->iova) && (r->prot & need)) {
            return r->vaddr + (addr - r->iova);
        }
    }
    return NULL;
}

/*
 * SPEC §6.4: may @target apply an access from its peer to MW @i at
 * [off, off + n)? Returns the host pointer or NULL (drop).
 */
static uint8_t *
inbound_target(struct side *target, unsigned i, uint64_t off, uint64_t n,
               bool is_write)
{
    struct mw_state *mw = &target->mw[i];

    if (!(target->link_ctrl & QNTB_LINK_ENABLE) || !peer_present(target) ||
        !bus_master_enabled(target) || !mw->enabled) {
        return NULL;
    }
    if (off >= mw->xlat_size || n > mw->xlat_size - off) {
        return NULL;
    }
    return guest_ptr(target, mw->xlat_addr + off, n, is_write);
}

static void
copy_sized(void *dst, const void *src, size_t n, bool aligned)
{
    if (aligned) {
        switch (n) {
        case 1: __atomic_store_n((uint8_t *)dst, *(const uint8_t *)src, __ATOMIC_RELAXED); return;
        case 2: __atomic_store_n((uint16_t *)dst, *(const uint16_t *)src, __ATOMIC_RELAXED); return;
        case 4: __atomic_store_n((uint32_t *)dst, *(const uint32_t *)src, __ATOMIC_RELAXED); return;
        case 8: __atomic_store_n((uint64_t *)dst, *(const uint64_t *)src, __ATOMIC_RELAXED); return;
        }
    }
    memcpy(dst, src, n);
}


/* ---- DMA engine (SPEC §9) --------------------------------------------- */

/*
 * Host pointer for up to @maxlen bytes at @addr in @s's memory, stopping at
 * the end of the containing region. *avail gets the usable length.
 */
static uint8_t *
guest_span(struct side *s, uint64_t addr, uint64_t maxlen, bool is_write,
           uint64_t *avail)
{
    uint32_t need = is_write ? PROT_WRITE : PROT_READ;

    for (unsigned i = 0; i < s->nregions; i++) {
        struct dma_region *r = &s->regions[i];

        if (addr >= r->iova && addr - r->iova < r->len && (r->prot & need)) {
            uint64_t left = r->len - (addr - r->iova);

            *avail = maxlen < left ? maxlen : left;
            return r->vaddr + (addr - r->iova);
        }
    }
    return NULL;
}

/*
 * Peer memory behind MW @i of @target at offset @off (SPEC §6.4 acceptance
 * at the target). On failure returns NULL and sets *code.
 */
static uint8_t *
mw_span(struct side *target, unsigned i, uint64_t off, uint64_t maxlen,
        bool is_write, uint64_t *avail, enum dma_err *code)
{
    struct mw_state *mw = &target->mw[i];
    uint8_t *p;

    if (!(target->link_ctrl & QNTB_LINK_ENABLE) || !peer_present(target) ||
        !bus_master_enabled(target)) {
        *code = DMA_ERR_LINK;
        return NULL;
    }
    if (!mw->enabled || off >= mw->xlat_size) {
        *code = DMA_ERR_MW;
        return NULL;
    }
    if (maxlen > mw->xlat_size - off) {
        maxlen = mw->xlat_size - off;
    }
    p = guest_span(target, mw->xlat_addr + off, maxlen, is_write, avail);
    if (p == NULL) {
        *code = DMA_ERR_MW;
    }
    return p;
}

static uint8_t *
ring_slot(struct side *s, struct dma_chan_state *c, uint32_t idx, uint64_t len,
          bool is_write)
{
    uint64_t addr = c->ring_base + (uint64_t)(idx & (c->ring_size - 1)) * DMA_DESC_SIZE;

    return guest_ptr(s, addr, len, is_write);
}

static void
dma_fail(struct side *s, struct dma_chan_state *c, enum dma_err code)
{
    if (code >= DMA_ERR_DESC && code <= DMA_ERR_LINK && c->busy) {
        uint8_t *st = ring_slot(s, c, c->tail, DMA_DESC_SIZE, true);

        if (st != NULL) {
            __atomic_store_n((uint32_t *)(st + offsetof(struct qntb_desc, status)),
                             2, __ATOMIC_RELEASE);
        }
    }
    c->err = true;
    c->err_info = code;
    c->busy = false;
    dbg(s, "DMA%ld error %d", (long)(c - s->dma), code);
    raise_event(s, QNTB_EVT_DMA_ERR);
}

static bool
desc_valid(const struct ntbd *nd, const struct qntb_desc *d, enum dma_err *code)
{
    *code = DMA_ERR_DESC;
    if ((d->flags & ~(DESC_IRQ | DESC_SRC_MW | DESC_DST_MW)) ||
        d->len == 0 || d->len > DMA_MAX_LEN ||
        ((d->flags & DESC_SRC_MW) && (d->flags & DESC_DST_MW)) ||
        ((d->flags & DESC_SRC_MW) && d->src_mw >= nd->cfg.mw_count) ||
        ((d->flags & DESC_DST_MW) && d->dst_mw >= nd->cfg.mw_count)) {
        return false;
    }
    *code = DMA_ERR_LOCAL;
    if ((!(d->flags & DESC_SRC_MW) && d->src + d->len < d->src) ||
        (!(d->flags & DESC_DST_MW) && d->dst + d->len < d->dst)) {
        return false;
    }
    return true;
}

/* One end of a chunk: local memory or the peer through a MW. */
static uint8_t *
dma_end(struct side *s, bool is_mw, unsigned mw, uint64_t addr, uint64_t maxlen,
        bool is_write, uint64_t *avail, enum dma_err *code)
{
    uint8_t *p;

    if (is_mw) {
        if (!s->up) {
            s->dev_status |= QNTB_DEV_PEER_DROP;    /* §7.4 */
            *code = DMA_ERR_LINK;           /* sender check, §6.4 */
            return NULL;
        }
        return mw_span(peer_of(s), mw, addr, maxlen, is_write, avail, code);
    }
    p = guest_span(s, addr, maxlen, is_write, avail);
    if (p == NULL) {
        *code = DMA_ERR_LOCAL;      /* not RAM, own BAR, or no permission */
    }
    return p;
}

/* Process up to *budget bytes on channel @c. Returns true if work remains. */
static bool
dma_run_chan(struct side *s, struct dma_chan_state *c, uint64_t *budget)
{
    while (*budget && c->enabled && !c->err && (c->busy || c->head != c->tail)) {
        struct qntb_desc *d = &c->cur;
        enum dma_err code;
        uint64_t chunk, a;
        uint8_t *src, *dst;

        if (!bus_master_enabled(s)) {
            c->busy = false;            /* §2: no status write, TAIL stays */
            dma_fail(s, c, DMA_ERR_BME);
            return false;
        }
        if (!c->busy) {
            uint8_t *slot;

            if (c->head - c->tail > c->ring_size) {
                dma_fail(s, c, DMA_ERR_HEAD);   /* §9.2: pending <= RING_SIZE */
                return false;
            }
            /* Every descriptor costs budget, so tiny ones can't hog a round. */
            *budget -= *budget < DMA_DESC_COST ? *budget : DMA_DESC_COST;
            slot = ring_slot(s, c, c->tail, DMA_DESC_SIZE, false);

            if (slot == NULL) {
                dma_fail(s, c, DMA_ERR_RING);
                return false;
            }
            memcpy(d, slot, sizeof(*d));
            c->busy = true;
            c->done = 0;
            if (!desc_valid(s->nd, d, &code)) {
                dma_fail(s, c, code);
                return false;
            }
        }

        chunk = d->len - c->done;
        if (chunk > DMA_CHUNK) chunk = DMA_CHUNK;
        if (chunk > *budget) chunk = *budget;

        src = dma_end(s, d->flags & DESC_SRC_MW, d->src_mw, d->src + c->done,
                      chunk, false, &a, &code);
        if (src == NULL) {
            dma_fail(s, c, code);
            return false;
        }
        chunk = a;
        dst = dma_end(s, d->flags & DESC_DST_MW, d->dst_mw, d->dst + c->done,
                      chunk, true, &a, &code);
        if (dst == NULL) {
            dma_fail(s, c, code);
            return false;
        }
        chunk = a;
        memmove(dst, src, chunk);
        c->done += chunk;
        *budget -= chunk;

        if (c->done == d->len) {
            /* §9.4: data, then status, then TAIL, then the interrupt. */
            uint8_t *slot;

            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            slot = ring_slot(s, c, c->tail, DMA_DESC_SIZE, true);
            if (slot == NULL) {
                c->busy = false;
                dma_fail(s, c, DMA_ERR_RING);
                return false;
            }
            __atomic_store_n((uint32_t *)(slot + offsetof(struct qntb_desc, status)),
                             1, __ATOMIC_RELEASE);
            c->tail++;
            c->busy = false;
            if (d->flags & DESC_IRQ) {
                raise_event(s, QNTB_EVT_DMA_DONE);
            }
        }
    }
    return c->enabled && !c->err && (c->busy || c->head != c->tail);
}

/* Run DMA on both sides with a per-side byte budget. True if work remains. */
static bool
dma_work(struct ntbd *nd)
{
    bool more = false;

    for (int i = 0; i < 2; i++) {
        struct side *s = &nd->side[i];
        uint64_t budget = DMA_ROUND_BUDGET;

        if (!s->attached) {
            continue;
        }
        /* Round-robin over channels so one ring cannot starve the others. */
        for (unsigned pass = 0; pass < 2 && budget; pass++) {
            for (unsigned c = 0; c < nd->cfg.dma_channels && budget; c++) {
                uint64_t share = budget / (nd->cfg.dma_channels - c);

                if (share == 0) share = budget;
                budget -= share;
                more |= dma_run_chan(s, &s->dma[c], &share);
                budget += share;        /* unused part goes back */
            }
        }
    }
    return more;
}

static uint32_t
dma_reg_read(struct side *s, unsigned ci, uint32_t field)
{
    struct dma_chan_state *c = &s->dma[ci];

    switch (field) {
    case QNTB_DMA_RING_BASE:      return (uint32_t)c->ring_base;
    case QNTB_DMA_RING_BASE + 4:  return (uint32_t)(c->ring_base >> 32);
    case QNTB_DMA_RING_SIZE:      return c->ring_size;
    case QNTB_DMA_CTRL:           return c->enabled ? 1 : 0;
    case QNTB_DMA_HEAD:           return c->head;
    case QNTB_DMA_TAIL:           return c->tail;
    case QNTB_DMA_STATUS:
        return (c->err ? 2u : 0u) |
               (!c->err && !c->busy && c->head == c->tail ? 1u : 0u);
    case QNTB_DMA_ERR_INFO:       return c->err_info;
    default:                      return 0;
    }
}

static void
dma_chan_reset(struct dma_chan_state *c)
{
    c->enabled = false;
    c->head = c->tail = 0;
    c->err = false;
    c->err_info = 0;
    c->busy = false;
    c->done = 0;
}

static void
dma_reg_write(struct side *s, unsigned ci, uint32_t field, uint32_t val)
{
    struct dma_chan_state *c = &s->dma[ci];

    switch (field) {
    case QNTB_DMA_RING_BASE:
        if (!c->enabled) c->ring_base = (c->ring_base & ~0xffffffffULL) | val;
        break;
    case QNTB_DMA_RING_BASE + 4:
        if (!c->enabled) c->ring_base = (c->ring_base & 0xffffffffULL) | ((uint64_t)val << 32);
        break;
    case QNTB_DMA_RING_SIZE:
        if (!c->enabled) c->ring_size = val;
        break;
    case QNTB_DMA_CTRL:
        if (val & 2) {                  /* RESET: synchronous */
            dma_chan_reset(c);
            break;
        }
        if (!(val & 1)) {
            c->enabled = false;         /* stop; current descriptor abandoned */
            c->busy = false;
            break;
        }
        if (c->enabled || c->err) {
            break;
        }
        if (c->ring_base % 64 || c->ring_size < 2 || c->ring_size > 4096 ||
            (c->ring_size & (c->ring_size - 1)) ||
            c->ring_base + (uint64_t)DMA_DESC_SIZE * c->ring_size < c->ring_base ||
            c->head - c->tail > c->ring_size) {
            dma_fail(s, c, DMA_ERR_CONFIG);
            break;
        }
        c->enabled = true;
        break;
    case QNTB_DMA_HEAD:
        if (c->err) {
            break;
        }
        /* The descriptor in progress still counts as pending (§9.5). */
        if (val - c->tail > c->ring_size || (c->busy && val == c->tail)) {
            dma_fail(s, c, DMA_ERR_HEAD);   /* value not stored */
            break;
        }
        c->head = val;
        break;
    default:
        break;
    }
}

/* ---- BAR access callbacks --------------------------------------------- */

static ssize_t
mw_access(struct side *s, unsigned i, char *buf, size_t count, loff_t offset,
          bool is_write)
{
    struct side *t = peer_of(s);
    uint8_t *p = NULL;
    bool aligned;

    if (i >= s->nd->cfg.mw_count || offset < 0 ||
        (uint64_t)offset >= s->nd->cfg.mw_size[i] ||
        count > s->nd->cfg.mw_size[i] - (uint64_t)offset) {
        if (!is_write) {
            memset(buf, 0xff, count);
        }
        return count;
    }
    if (!s->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;    /* sender side, §7.4 */
    } else if ((p = inbound_target(t, i, offset, count, is_write)) == NULL) {
        t->dev_status |= QNTB_DEV_PEER_DROP;    /* target side, §6.4 */
    }
    if (p == NULL) {
        if (!is_write) {
            memset(buf, 0xff, count);
        }
        return count;
    }
    aligned = (count == 1 || count == 2 || count == 4 || count == 8) &&
              ((uintptr_t)p % count) == 0;
    if (is_write) {
        copy_sized(p, buf, count, aligned);
    } else {
        copy_sized(buf, p, count, aligned);
    }
    return count;
}

static void reset_bar0_state(struct side *s);

/* Sender check then target acceptance for spad/doorbell (SPEC §6.4, §7.4). */
static bool
target_accepts(struct side *s, struct side *t)
{
    if (!s->up) {
        s->dev_status |= QNTB_DEV_PEER_DROP;
        return false;
    }
    if (!(t->link_ctrl & QNTB_LINK_ENABLE) || !peer_present(t)) {
        t->dev_status |= QNTB_DEV_PEER_DROP;
        return false;
    }
    return true;
}

static uint32_t
reg_read(struct side *s, uint32_t off)
{
    const struct config *c = &s->nd->cfg;
    struct side *t = peer_of(s);

    if (off >= QNTB_REG_SPAD && off < QNTB_REG_SPAD + 4 * c->spads) {
        return s->spad[(off - QNTB_REG_SPAD) / 4];
    }
    if (off >= QNTB_REG_PEER_SPAD && off < QNTB_REG_PEER_SPAD + 4 * c->spads) {
        if (!s->up) {
            s->dev_status |= QNTB_DEV_PEER_DROP;
            return 0xffffffff;
        }
        return t->spad[(off - QNTB_REG_PEER_SPAD) / 4];
    }
    if (off >= QNTB_REG_MW_BASE &&
        off < QNTB_REG_MW_BASE + QNTB_REG_MW_STRIDE * c->mw_count) {
        unsigned i = (off - QNTB_REG_MW_BASE) / QNTB_REG_MW_STRIDE;
        struct mw_state *mw = &s->mw[i];

        switch ((off - QNTB_REG_MW_BASE) % QNTB_REG_MW_STRIDE) {
        case QNTB_MW_BAR:           return i == 0 ? QNTB_BAR_MW0 : QNTB_BAR_MW1;
        case QNTB_MW_SIZE:          return (uint32_t)c->mw_size[i];
        case QNTB_MW_SIZE + 4:      return (uint32_t)(c->mw_size[i] >> 32);
        case QNTB_MW_XLAT_ALIGN:    return xlat_align(s->nd, i);
        case QNTB_MW_XLAT_SIZE_ALIGN: return 4096;
        case QNTB_MW_XLAT_ADDR:     return (uint32_t)mw->xlat_addr;
        case QNTB_MW_XLAT_ADDR + 4: return (uint32_t)(mw->xlat_addr >> 32);
        case QNTB_MW_XLAT_SIZE:     return (uint32_t)mw->xlat_size;
        case QNTB_MW_XLAT_SIZE + 4: return (uint32_t)(mw->xlat_size >> 32);
        case QNTB_MW_XLAT_CTRL:     return mw->enabled ? QNTB_XLAT_ENABLE : 0;
        case QNTB_MW_XLAT_STATUS:
            return (mw->enabled ? QNTB_XLAT_ACTIVE : 0) | (mw->err ? QNTB_XLAT_ERR : 0);
        default:                    return 0;
        }
    }

    if (off >= QNTB_REG_DMA_BASE &&
        off < QNTB_REG_DMA_BASE + QNTB_REG_DMA_STRIDE * c->dma_channels) {
        return dma_reg_read(s, (off - QNTB_REG_DMA_BASE) / QNTB_REG_DMA_STRIDE,
                            (off - QNTB_REG_DMA_BASE) % QNTB_REG_DMA_STRIDE);
    }

    switch (off) {
    case QNTB_REG_MAGIC:        return QNTB_MAGIC;
    case QNTB_REG_VERSION:      return QNTB_VERSION;
    case QNTB_REG_FEATURES:
        return QNTB_FEAT_SPAD | QNTB_FEAT_PEER_SPAD_READ |
               (c->dma_channels ? QNTB_FEAT_DMA : 0);
    case QNTB_REG_DEV_STATUS:   return s->dev_status;
    case QNTB_REG_LINK_CTRL:    return s->link_ctrl;
    case QNTB_REG_LINK_STATUS:  return link_status(s);
    case QNTB_REG_EVENT_STATUS: return s->event_status;
    case QNTB_REG_EVENT_MASK:   return s->event_mask;
    case QNTB_REG_LINK_GEN:     return s->link_gen;
    case QNTB_REG_DB_VALID:     return (uint32_t)db_valid(s->nd);
    case QNTB_REG_DB_VALID + 4: return (uint32_t)(db_valid(s->nd) >> 32);
    case QNTB_REG_DB_STATUS:    return (uint32_t)s->db_status;
    case QNTB_REG_DB_STATUS + 4: return (uint32_t)(s->db_status >> 32);
    case QNTB_REG_DB_MASK:      return (uint32_t)s->db_mask;
    case QNTB_REG_DB_MASK + 4:  return (uint32_t)(s->db_mask >> 32);
    case QNTB_REG_DB_VEC_COUNT: return c->db_vectors;
    case QNTB_REG_MSIX_SPARE:   return 0;
    case QNTB_REG_SPAD_COUNT:   return c->spads;
    case QNTB_REG_MW_COUNT:     return c->mw_count;
    case QNTB_REG_DMA_CHAN_COUNT: return c->dma_channels;
    default:                    return 0;   /* RESET, SET/CLR, reserved */
    }
}

static void
xlat_ctrl_write(struct side *s, unsigned i, uint32_t val)
{
    struct mw_state *mw = &s->mw[i];
    const struct config *c = &s->nd->cfg;

    if (!(val & QNTB_XLAT_ENABLE)) {
        /* SPEC §7.2: takes effect at once; later peer accesses are dropped. */
        mw->enabled = false;
        mw->err = false;
        return;
    }
    if (mw->enabled) {
        return;
    }
    if (mw->xlat_addr % xlat_align(s->nd, i) || mw->xlat_size % 4096 ||
        mw->xlat_size == 0 || mw->xlat_size > c->mw_size[i] ||
        mw->xlat_addr + mw->xlat_size < mw->xlat_addr) {
        mw->err = true;
        dbg(s, "MW%u xlat rejected addr=%#" PRIx64 " size=%#" PRIx64,
               i, mw->xlat_addr, mw->xlat_size);
        return;
    }
    mw->enabled = true;
    mw->err = false;
    dbg(s, "MW%u xlat addr=%#" PRIx64 " size=%#" PRIx64, i, mw->xlat_addr,
        mw->xlat_size);
}

static void
reg_write(struct side *s, uint32_t off, uint32_t val)
{
    const struct config *c = &s->nd->cfg;
    struct side *t = peer_of(s);

    if (off >= QNTB_REG_SPAD && off < QNTB_REG_SPAD + 4 * c->spads) {
        s->spad[(off - QNTB_REG_SPAD) / 4] = val;
        return;
    }
    if (off >= QNTB_REG_PEER_SPAD && off < QNTB_REG_PEER_SPAD + 4 * c->spads) {
        /* Sender check (UP), then target acceptance (SPEC §6.4). */
        if (!target_accepts(s, t)) {
            return;
        }
        t->spad[(off - QNTB_REG_PEER_SPAD) / 4] = val;
        return;
    }
    if (off >= QNTB_REG_MW_BASE &&
        off < QNTB_REG_MW_BASE + QNTB_REG_MW_STRIDE * c->mw_count) {
        unsigned i = (off - QNTB_REG_MW_BASE) / QNTB_REG_MW_STRIDE;
        struct mw_state *mw = &s->mw[i];

        switch ((off - QNTB_REG_MW_BASE) % QNTB_REG_MW_STRIDE) {
        case QNTB_MW_XLAT_ADDR:
            if (!mw->enabled) mw->xlat_addr = (mw->xlat_addr & ~0xffffffffULL) | val;
            break;
        case QNTB_MW_XLAT_ADDR + 4:
            if (!mw->enabled) mw->xlat_addr = (mw->xlat_addr & 0xffffffffULL) | ((uint64_t)val << 32);
            break;
        case QNTB_MW_XLAT_SIZE:
            if (!mw->enabled) mw->xlat_size = (mw->xlat_size & ~0xffffffffULL) | val;
            break;
        case QNTB_MW_XLAT_SIZE + 4:
            if (!mw->enabled) mw->xlat_size = (mw->xlat_size & 0xffffffffULL) | ((uint64_t)val << 32);
            break;
        case QNTB_MW_XLAT_CTRL:
            xlat_ctrl_write(s, i, val);
            break;
        }
        return;
    }

    if (off >= QNTB_REG_DMA_BASE &&
        off < QNTB_REG_DMA_BASE + QNTB_REG_DMA_STRIDE * c->dma_channels) {
        dma_reg_write(s, (off - QNTB_REG_DMA_BASE) / QNTB_REG_DMA_STRIDE,
                      (off - QNTB_REG_DMA_BASE) % QNTB_REG_DMA_STRIDE, val);
        return;
    }

    switch (off) {
    case QNTB_REG_DEV_STATUS:
        s->dev_status &= ~val;
        break;
    case QNTB_REG_LINK_CTRL:
        s->link_ctrl = val & QNTB_LINK_ENABLE;
        update_link(s->nd);
        break;
    case QNTB_REG_EVENT_STATUS:
        s->event_status &= ~val;
        break;
    case QNTB_REG_EVENT_MASK: {
        uint32_t before = s->event_status & ~s->event_mask;

        s->event_mask = val & QNTB_EVT_ALL;
        if ((s->event_status & ~s->event_mask) & ~before) {
            trigger_vector(s, QNTB_VEC_EVENT);
        }
        break;
    }
    case QNTB_REG_RESET:
        if (val == QNTB_RESET_KEY) {
            dbg(s, "RESET register");
            reset_bar0_state(s);
            update_link(s->nd);
        }
        break;
    case QNTB_REG_DB_STATUS:
        s->db_status &= ~(uint64_t)val;
        break;
    case QNTB_REG_DB_STATUS + 4:
        s->db_status &= ~((uint64_t)val << 32);
        break;
    case QNTB_REG_DB_MASK_SET:
        s->db_mask |= (uint64_t)val & db_valid(s->nd);
        break;
    case QNTB_REG_DB_MASK_SET + 4:
        s->db_mask |= ((uint64_t)val << 32) & db_valid(s->nd);
        break;
    case QNTB_REG_DB_MASK_CLR:
        db_mask_clear(s, val);
        break;
    case QNTB_REG_DB_MASK_CLR + 4:
        db_mask_clear(s, (uint64_t)val << 32);
        break;
    case QNTB_REG_DB_SET:
        db_set_bits(s, val);
        break;
    case QNTB_REG_DB_SET + 4:
        db_set_bits(s, (uint64_t)val << 32);
        break;
    case QNTB_REG_PEER_DB_SET:
    case QNTB_REG_PEER_DB_SET + 4: {
        uint64_t bits = off == QNTB_REG_PEER_DB_SET ? val : (uint64_t)val << 32;

        if (!target_accepts(s, t)) {
            break;
        }
        db_set_bits(t, bits);
        break;
    }
    default:
        break;      /* RO and reserved */
    }
}

/*
 * 8-byte writes to the 64-bit doorbell registers act as one write, so a
 * vector gets at most one message per write (SPEC §5.1). Returns false if
 * @off is not such a register.
 */
static bool
reg_write_db64(struct side *s, uint32_t off, uint64_t val)
{
    switch (off) {
    case QNTB_REG_DB_STATUS:
        s->db_status &= ~val;
        return true;
    case QNTB_REG_DB_MASK_SET:
        s->db_mask |= val & db_valid(s->nd);
        return true;
    case QNTB_REG_DB_MASK_CLR:
        db_mask_clear(s, val);
        return true;
    case QNTB_REG_DB_SET:
        db_set_bits(s, val);
        return true;
    case QNTB_REG_PEER_DB_SET:
        if (target_accepts(s, peer_of(s))) {
            db_set_bits(peer_of(s), val);
        }
        return true;
    default:
        return false;
    }
}

static bool run_side(struct side *s);
static bool draining;

/*
 * Before answering a register read, process what the peer's socket already
 * holds. A guest that writes to one end (e.g. PEER_DB_SET) and then reads
 * the other end (DB_STATUS) sends the two accesses on different sockets;
 * without this the read can overtake the posted write. Not nested: requests
 * handled while draining don't drain again.
 */
static void
drain_peer(struct side *s)
{
    struct side *t = peer_of(s);

    if (draining || !t->attached) {
        return;
    }
    draining = true;
    /* Bounded (8 budgets): a flooding peer must not stall this read. */
    for (int i = 0; i < 8 && run_side(t); i++) {
    }
    draining = false;
}

static ssize_t
bar0_access(vfu_ctx_t *ctx, char *buf, size_t count, loff_t offset,
            bool is_write)
{
    struct side *s = vfu_get_private(ctx);
    uint32_t off = (uint32_t)offset;

    if (!is_write) {
        drain_peer(s);
    }

    if (offset < 0 || (uint64_t)offset + count > QNTB_BAR0_SIZE ||
        !((count == 4 && off % 4 == 0) || (count == 8 && off % 8 == 0))) {
        s->dev_status |= QNTB_DEV_BAD_ACCESS;
        if (!is_write) {
            memset(buf, 0xff, count);
        }
        return count;
    }
    if (is_write && count == 8) {
        uint64_t v64;

        memcpy(&v64, buf, 8);
        if (reg_write_db64(s, off, v64)) {
            return count;
        }
    }
    for (size_t done = 0; done < count; done += 4) {
        uint32_t v;

        if (is_write) {
            memcpy(&v, buf + done, 4);
            reg_write(s, off + done, v);
        } else {
            v = reg_read(s, off + done);
            memcpy(buf + done, &v, 4);
        }
    }
    return count;
}

static ssize_t
bar1_access(vfu_ctx_t *ctx, char *buf, size_t count, loff_t offset,
            bool is_write)
{
    (void)ctx;
    (void)offset;
    if (!is_write) {
        memset(buf, 0, count);
    }
    return count;
}

static ssize_t
bar2_access(vfu_ctx_t *ctx, char *buf, size_t count, loff_t offset, bool is_write)
{
    return mw_access(vfu_get_private(ctx), 0, buf, count, offset, is_write);
}

static ssize_t
bar4_access(vfu_ctx_t *ctx, char *buf, size_t count, loff_t offset, bool is_write)
{
    return mw_access(vfu_get_private(ctx), 1, buf, count, offset, is_write);
}

/* ---- reset ------------------------------------------------------------ */

static void
reset_bar0_state(struct side *s)
{
    if (s->up) {
        /* §8: the link drops; LINK_GEN counts it, local events are cleared. */
        s->up = false;
        s->link_gen++;
        s->down_since_ms = now_ms();
    }
    s->dev_status = 0;
    s->link_ctrl = 0;
    s->event_status = 0;
    s->event_mask = QNTB_EVT_ALL;
    s->db_status = 0;
    s->db_mask = db_valid(s->nd);
    memset(s->spad, 0, sizeof(s->spad));
    memset(s->mw, 0, sizeof(s->mw));
    for (unsigned c = 0; c < MAX_DMA_CHANS; c++) {
        dma_chan_reset(&s->dma[c]);
        s->dma[c].ring_base = 0;
        s->dma[c].ring_size = 0;
    }
}

/*
 * A new client starts from a freshly reset function (SPEC §8): libvfio-user
 * keeps config space across connections, so clear what a reset would.
 */
static void
lost_connection(struct side *s)
{
    s->attached = false;
    s->nregions = 0;
    s->warned_unmapped = false;
    vfu_pci_get_config_space(s->ctx)->hdr.cmd.raw = 0;
    if (s->msix_off) {
        struct msixcap *mx = msix_cap(s);

        mx->mxc.mxe = 0;
        mx->mxc.fm = 0;
    }
}

static int
device_reset(vfu_ctx_t *ctx, vfu_reset_type_t type)
{
    struct side *s = vfu_get_private(ctx);

    logmsg(s, "reset (%s)", type == VFU_RESET_LOST_CONN ? "connection lost" :
           type == VFU_RESET_PCI_FLR ? "FLR" : "device");
    reset_bar0_state(s);
    if (type == VFU_RESET_LOST_CONN) {
        lost_connection(s);
    }
    update_link(s->nd);
    return 0;
}

/* ---- setup ------------------------------------------------------------ */

/*
 * Guests can make libvfio-user log on every access (e.g. a doorbell to a
 * vector without an eventfd). Allow a burst of 20 messages, then 1 per
 * second per side, and report how many were suppressed.
 */
static void
vfu_log_cb(vfu_ctx_t *ctx, int level, const char *msg)
{
    struct side *s = vfu_get_private(ctx);
    uint64_t now = now_ms();

    (void)level;
    if (now - s->log_window_ms >= 1000) {
        if (s->log_suppressed) {
            logmsg(s, "libvfio-user: %u messages suppressed", s->log_suppressed);
        }
        s->log_budget = s->log_window_ms ? 1 : 20;   /* first window: burst */
        s->log_window_ms = now;
        s->log_suppressed = 0;
    }
    if (s->log_budget == 0) {
        s->log_suppressed++;
        return;
    }
    s->log_budget--;
    logmsg(s, "libvfio-user: %s", msg);
}

static int
setup_side(struct side *s)
{
    const struct config *c = &s->nd->cfg;
    vfu_pci_config_space_t *cs;
    struct msixcap msix = { 0 };
    int mw_flags = VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM |
                   VFU_REGION_FLAG_64_BITS | VFU_REGION_FLAG_PREFETCH;

    unlink(s->sock_path);
    s->ctx = vfu_create_ctx(VFU_TRANS_SOCK, s->sock_path,
                            LIBVFIO_USER_FLAG_ATTACH_NB, s, VFU_DEV_TYPE_PCI);
    if (s->ctx == NULL) {
        logmsg(s, "vfu_create_ctx(%s): %s", s->sock_path, strerror(errno));
        return -1;
    }
    if (vfu_setup_log(s->ctx, vfu_log_cb, s->nd->verbose > 1 ? LOG_DEBUG : LOG_ERR) < 0 ||
        vfu_pci_init(s->ctx, VFU_PCI_TYPE_CONVENTIONAL, PCI_HEADER_TYPE_NORMAL, 0) < 0) {
        goto fail;
    }
    vfu_pci_set_id(s->ctx, QNTB_PCI_VENDOR_ID, QNTB_PCI_DEVICE_ID,
                   QNTB_PCI_SUBSYS_VENDOR, QNTB_PCI_SUBSYS_ID);
    vfu_pci_set_class(s->ctx, QNTB_PCI_CLASS >> 16, (QNTB_PCI_CLASS >> 8) & 0xff,
                      QNTB_PCI_CLASS & 0xff);
    cs = vfu_pci_get_config_space(s->ctx);
    cs->hdr.rid = 0;

    if (vfu_setup_region(s->ctx, VFU_PCI_DEV_BAR0_REGION_IDX, QNTB_BAR0_SIZE,
                         bar0_access, VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM,
                         NULL, 0, -1, 0) < 0 ||
        vfu_setup_region(s->ctx, VFU_PCI_DEV_BAR1_REGION_IDX, QNTB_BAR1_SIZE,
                         bar1_access, VFU_REGION_FLAG_RW | VFU_REGION_FLAG_MEM,
                         NULL, 0, -1, 0) < 0 ||
        vfu_setup_region(s->ctx, VFU_PCI_DEV_BAR2_REGION_IDX, c->mw_size[0],
                         bar2_access, mw_flags, NULL, 0, -1, 0) < 0) {
        goto fail;
    }
    if (c->mw_count > 1 &&
        vfu_setup_region(s->ctx, VFU_PCI_DEV_BAR4_REGION_IDX, c->mw_size[1],
                         bar4_access, mw_flags, NULL, 0, -1, 0) < 0) {
        goto fail;
    }

    msix.hdr.id = PCI_CAP_ID_MSIX;
    msix.mxc.ts = msix_vectors(s->nd) - 1;
    msix.mtab.tbir = QNTB_BAR_MSIX;
    msix.mtab.to = QNTB_MSIX_TABLE_OFF >> 3;
    msix.mpba.pbir = QNTB_BAR_MSIX;
    msix.mpba.pbao = QNTB_MSIX_PBA_OFF >> 3;
    if (vfu_pci_add_capability(s->ctx, 0, 0, &msix) < 0 ||
        vfu_setup_device_nr_irqs(s->ctx, VFU_DEV_MSIX_IRQ, msix_vectors(s->nd)) < 0 ||
        vfu_setup_device_dma(s->ctx, MAX_DMA_REGIONS, dma_register, dma_unregister) < 0 ||
        vfu_setup_device_reset_cb(s->ctx, device_reset) < 0 ||
        vfu_realize_ctx(s->ctx) < 0) {
        goto fail;
    }
    s->msix_off = vfu_pci_find_capability(s->ctx, false, PCI_CAP_ID_MSIX);
    if (s->msix_off == 0) {
        errno = ENOENT;
        goto fail;
    }
    reset_bar0_state(s);
    s->link_gen = 0;
    s->down_since_ms = 0;
    logmsg(s, "listening on %s", s->sock_path);
    return 0;

fail:
    logmsg(s, "setup failed: %s", strerror(errno));
    vfu_destroy_ctx(s->ctx);
    s->ctx = NULL;
    return -1;
}

static void
try_attach(struct side *s)
{
    if (vfu_attach_ctx(s->ctx) == 0) {
        s->attached = true;
        logmsg(s, "client connected");
        update_link(s->nd);
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        logmsg(s, "attach: %s", strerror(errno));
    }
}

/* Process at most a budget of requests so one VM cannot starve the other.
 * Returns true if requests may remain. */
#define RUN_BUDGET 32
static bool
run_side(struct side *s)
{
    for (int n = 0; n < RUN_BUDGET; n++) {
        int ret = vfu_run_ctx(s->ctx);

        if (ret > 0) {
            continue;
        }
        if (ret == 0) {
            return false;
        }
        if (errno == ENOTCONN || errno == ECONNRESET) {
            /* libvfio-user already ran the LOST_CONN reset callback. */
            logmsg(s, "client disconnected");
            return false;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return false;
        }
        logmsg(s, "vfu_run_ctx: %s", strerror(errno));
        return false;
    }
    return true;
}

static uint64_t
parse_size(const char *arg)
{
    char *end;
    uint64_t v = strtoull(arg, &end, 0);

    switch (*end) {
    case 'k': case 'K': v <<= 10; break;
    case 'm': case 'M': v <<= 20; break;
    case 'g': case 'G': v <<= 30; break;
    }
    return v;
}

static bool
is_pow2(uint64_t v)
{
    return v && !(v & (v - 1));
}

static int
check_config(const struct config *c)
{
    if (c->mw_count < 1 || c->mw_count > MAX_MWS) return -1;
    for (unsigned i = 0; i < c->mw_count; i++) {
        uint64_t min = i == c->mw_count - 1 ? (1u << 20) : 4096;

        if (!is_pow2(c->mw_size[i]) || c->mw_size[i] < min ||
            c->mw_size[i] > (1ULL << 30)) return -1;
    }
    if (c->spads < 9 || c->spads > MAX_SPADS) return -1;
    if (c->doorbells < 4 || c->doorbells > 64) return -1;
    if (c->db_vectors < 1 || c->db_vectors > 32 || c->db_vectors > c->doorbells) return -1;
    if (c->dma_channels > MAX_DMA_CHANS) return -1;
    return 0;
}

static void
usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [-v] [--mw-count N] [--mw0-size S] [--mw1-size S]\n"
            "          [--spads N] [--doorbells N] [--db-vectors N] [--dma-channels N]\n"
            "          <socket-A> <socket-B>\n", prog);
}

int
main(int argc, char *argv[])
{
    static struct ntbd nd = {
        .cfg = {
            .mw_count = 2,
            .mw_size = { 4u << 20, 1u << 20 },
            .spads = 16,
            .doorbells = 32,
            .db_vectors = 4,
            .dma_channels = 4,
        },
    };
    static const struct option opts[] = {
        { "mw-count", required_argument, NULL, 'c' },
        { "mw0-size", required_argument, NULL, '0' },
        { "mw1-size", required_argument, NULL, '1' },
        { "spads", required_argument, NULL, 's' },
        { "doorbells", required_argument, NULL, 'd' },
        { "db-vectors", required_argument, NULL, 'V' },
        { "dma-channels", required_argument, NULL, 'D' },
        { NULL, 0, NULL, 0 },
    };
    struct sigaction sa = { .sa_handler = on_signal };
    int opt;

    while ((opt = getopt_long(argc, argv, "v", opts, NULL)) != -1) {
        switch (opt) {
        case 'v': nd.verbose++; break;
        case 'c': nd.cfg.mw_count = strtoul(optarg, NULL, 0); break;
        case '0': nd.cfg.mw_size[0] = parse_size(optarg); break;
        case '1': nd.cfg.mw_size[1] = parse_size(optarg); break;
        case 's': nd.cfg.spads = strtoul(optarg, NULL, 0); break;
        case 'd': nd.cfg.doorbells = strtoul(optarg, NULL, 0); break;
        case 'V': nd.cfg.db_vectors = strtoul(optarg, NULL, 0); break;
        case 'D': nd.cfg.dma_channels = strtoul(optarg, NULL, 0); break;
        default: usage(argv[0]); return 2;
        }
    }
    if (argc - optind != 2) {
        usage(argv[0]);
        return 2;
    }
    if (check_config(&nd.cfg) < 0) {
        fprintf(stderr, "ntbd: invalid configuration (see SPEC §11)\n");
        return 2;
    }

    setvbuf(stderr, NULL, _IOLBF, 0);
    umask(077);     /* sockets usable only by this user (attach blocks) */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < 2; i++) {
        nd.side[i].nd = &nd;
        nd.side[i].id = i;
        nd.side[i].sock_path = argv[optind + i];
        if (setup_side(&nd.side[i]) < 0) {
            return 1;
        }
    }

    bool more = false;

    while (!stop_requested) {
        struct pollfd pfd[2];
        int timeout = more ? 0 : -1;

        for (int i = 0; i < 2; i++) {
            pfd[i].fd = vfu_get_poll_fd(nd.side[i].ctx);
            pfd[i].events = POLLIN;
            pfd[i].revents = 0;
        }
        if (next_link_check_ms) {
            uint64_t now = now_ms();

            int t = next_link_check_ms > now ? (int)(next_link_check_ms - now) : 0;

            if (timeout < 0 || t < timeout) {
                timeout = t;
            }
        }
        if (poll(pfd, 2, timeout) < 0 && errno != EINTR) {
            perror("poll");
            break;
        }
        if (next_link_check_ms && now_ms() >= next_link_check_ms) {
            next_link_check_ms = 0;
            update_link(&nd);
        }
        more = false;
        for (int i = 0; i < 2; i++) {
            struct side *s = &nd.side[i];

            if (!(pfd[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            if (!s->attached) {
                try_attach(s);
            } else {
                more |= run_side(s);
            }
        }
        more |= dma_work(&nd);
    }

    for (int i = 0; i < 2; i++) {
        vfu_destroy_ctx(nd.side[i].ctx);
        unlink(nd.side[i].sock_path);
    }
    return 0;
}
