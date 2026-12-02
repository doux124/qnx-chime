/* SPDX-License-Identifier: Apache-2.0
 *
 * sndrv-ctrl-virtio_snd.so: an io-snd sound controller driver for the VirtIO
 * sound device (virtio-snd, VirtIO 1.2 section 5.14) on the virtio-mmio bus,
 * as provided by QEMU's "virtio-sound-device" on the AArch64 "virt" board.
 *
 * io-snd hands the driver a DMA-safe ring buffer split into nfrags fragments.
 * Each fragment is sent to the device as one virtio-snd period: a 3-part
 * descriptor chain [xfer header | PCM bytes taken straight from the ring
 * (zero copy) | status].  A device may read the PCM bytes as soon as the
 * chain is queued (QEMU copies them then), so the driver keeps only `ahead`
 * fragments queued and queues fragment f+ahead when fragment f completes.
 * That leaves nfrags-ahead fragment periods for io-snd to refill each
 * fragment before the device reads it again.  Completions arrive as virtio
 * used-buffer interrupts and are reported to io-snd with dma_interrupt().
 *
 * Driver options ([ctrl] section of the io-snd configuration file):
 *   smem=0x...   physical base of the device's virtio-mmio window
 *   irq=N        its interrupt (QEMU virt AArch64: 48 + slot)
 *   mmio=0x...   if smem is not given, scan the 32 virtio-mmio slots at this
 *                base for a sound device (default 0x0a000000, QEMU virt)
 *   ahead=N      fragments queued on the device at once (default nfrags/2)
 *
 * Everything the device writes to (the rings, control replies, event buffers
 * and transfer status) lives in a named, physically contiguous shared-memory
 * object that is never unlinked, not in io-snd's own memory.  If io-snd is
 * killed, it cannot reset the device first, and the device still completes
 * the buffers it holds.  Those late writes must land in memory that is still
 * reserved, not in pages the kernel has meanwhile given to someone else.  The
 * next io-snd resets the device before it reuses the memory.
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

struct vsnd_ctx;
struct vsnd_subchn;
#define HW_CONTEXT_T         struct vsnd_ctx
#define PCM_SUBCHN_CONTEXT_T struct vsnd_subchn
#include <snd/audio_driver.h>

#include "virtio_snd.h"

#if defined(__aarch64__)
#define MB() __asm__ __volatile__("dmb sy" ::: "memory")
#else
#define MB() __sync_synchronize()
#endif

#define VSND_MAX_CHAINS 32
#define VSND_CTL_BYTES  4096
#define VSND_MMIO_DEFAULT 0x0a000000UL
#define VSND_MMIO_SLOTS 32
#define VSND_ARENA_BYTES (64u * 1024u)          /* device-writable memory, see the top of the file */
#define VSND_ARENA_NAME "/virtio-snd-dma"

struct vq {
    unsigned index, num;
    volatile struct vring_desc *desc;
    volatile uint16_t *avail;               /* flags, idx, ring[num], used_event */
    volatile uint8_t *used;                 /* flags, idx, ring[num] */
    void *mem;
    size_t bytes;
    paddr_t pa;
    uint16_t avail_idx, last_used;
};

struct vsnd_subchn {
    ado_pcm_subchn_t *subchn;
    ado_pcm_cap_t caps;
    ado_pcm_hw_t funcs;
    bool active;
};

struct vsnd_ctx {
    ado_mutex_t lock;
    ado_card_t *card;
    ado_pcm_t *pcm;
    struct vsnd_subchn sc;

    /* device */
    void *map;                              /* page-aligned mapping */
    uint8_t *arena;                         /* device-writable memory (named shared object) */
    paddr_t arena_pa;
    size_t arena_used;
    volatile uint8_t *regs;
    unsigned long smem;
    int irq;
    unsigned version;
    struct vq vq[VSND_NQ];
    uint8_t *ctl;                           /* control bounce: req @0, resp @256, payload @512 */
    paddr_t ctl_pa;
    uint8_t *evt;                           /* event buffers, 8 bytes each */
    paddr_t evt_pa;
    uint8_t *xfer;                          /* per chain: xfer header @0, status @16 */
    paddr_t xfer_pa;

    /* stream */
    uint32_t stream_id;
    uint64_t dev_formats, dev_rates;
    uint8_t ch_min, ch_max;
    uint32_t ahead_opt;

    /* runtime (under lock) */
    paddr_t pcm_pa;
    uint32_t frag_size, nfrags, ahead;
    uint32_t next_frag, done_frags, inflight;
    unsigned nchains;
    uint16_t chain_free[VSND_MAX_CHAINS];
    unsigned nfree;
    bool configured;                        /* SET_PARAMS + PREPARE done */
    struct virtio_snd_pcm_set_params params;
    uint64_t total_periods, bad_status, xruns_reported, irqs;
};

/* ------------------------------------------------------------ registers */
static uint32_t rd(struct vsnd_ctx *c, unsigned off)
{
    MB();
    uint32_t v = *(volatile uint32_t *)(c->regs + off);
    MB();
    return v;
}
static void wr(struct vsnd_ctx *c, unsigned off, uint32_t v)
{
    MB();
    *(volatile uint32_t *)(c->regs + off) = v;
    MB();
}

/* ------------------------------------------------------------ device-writable memory */
/* Maps the arena, creating it on first use.  It outlives this process on purpose. */
static int arena_map(struct vsnd_ctx *c)
{
    int fd = shm_open(VSND_ARENA_NAME, O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        ado_error_fmt("virtio-snd: shm_open %s: %s", VSND_ARENA_NAME, strerror(errno));
        return -1;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 ||
        (sb.st_size < (off_t)VSND_ARENA_BYTES && shm_ctl(fd, SHMCTL_ANON | SHMCTL_PHYS, 0, VSND_ARENA_BYTES) != 0)) {
        ado_error_fmt("virtio-snd: cannot size %s: %s", VSND_ARENA_NAME, strerror(errno));
        close(fd);
        return -1;
    }
    void *va = mmap(NULL, VSND_ARENA_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (va == MAP_FAILED) {
        ado_error_fmt("virtio-snd: cannot map %s: %s", VSND_ARENA_NAME, strerror(errno));
        return -1;
    }
    off64_t pa = 0;
    size_t contig = 0;
    if (mem_offset64(va, NOFD, VSND_ARENA_BYTES, &pa, &contig) != 0 || contig < VSND_ARENA_BYTES) {
        ado_error_fmt("virtio-snd: %s is not physically contiguous", VSND_ARENA_NAME);
        munmap(va, VSND_ARENA_BYTES);
        return -1;
    }
    c->arena = va;
    c->arena_pa = (paddr_t)pa;
    c->arena_used = 0;
    return 0;
}

/* Page-aligned, zeroed piece of the arena.  Only called after the device was reset. */
static void *arena_alloc(struct vsnd_ctx *c, size_t bytes, paddr_t *pa)
{
    size_t off = (c->arena_used + 4095u) & ~(size_t)4095u;
    if (c->arena == NULL || off + bytes > VSND_ARENA_BYTES) {
        return NULL;
    }
    c->arena_used = off + bytes;
    *pa = c->arena_pa + off;
    memset(c->arena + off, 0, bytes);
    return c->arena + off;
}

/* ------------------------------------------------------------ virtqueues */
static int vq_setup(struct vsnd_ctx *c, unsigned index, unsigned want)
{
    struct vq *q = &c->vq[index];
    wr(c, VMMIO_QUEUE_SEL, index);
    unsigned max = rd(c, VMMIO_QUEUE_NUM_MAX);
    if (max == 0) {
        ado_error_fmt("virtio-snd: queue %u is not available", index);
        return -1;
    }
    unsigned num = 1;
    while (num * 2 <= want && num * 2 <= max) {
        num *= 2;
    }
    size_t avail_end = 16u * num + 2u * (3u + num);
    size_t used_off = (avail_end + 4095u) & ~(size_t)4095u;      /* v1 needs a page-aligned used ring */
    q->bytes = used_off + ((6u + 8u * num + 4095u) & ~(size_t)4095u);
    q->pa = 0;
    q->mem = arena_alloc(c, q->bytes, &q->pa);
    if (q->mem == NULL) {
        ado_error_fmt("virtio-snd: no DMA memory for queue %u", index);
        return -1;
    }
    q->index = index;
    q->num = num;
    q->desc = (volatile struct vring_desc *)q->mem;
    q->avail = (volatile uint16_t *)((uint8_t *)q->mem + 16u * num);
    q->used = (volatile uint8_t *)q->mem + used_off;
    q->avail_idx = q->last_used = 0;
    wr(c, VMMIO_QUEUE_NUM, num);
    if (c->version == 1) {
        wr(c, VMMIO_QUEUE_ALIGN, 4096);
        wr(c, VMMIO_QUEUE_PFN, (uint32_t)(q->pa >> 12));
    } else {
        uint64_t d = q->pa, a = q->pa + 16u * num, u = q->pa + used_off;
        wr(c, VMMIO_QUEUE_DESC_LO, (uint32_t)d);
        wr(c, VMMIO_QUEUE_DESC_HI, (uint32_t)(d >> 32));
        wr(c, VMMIO_QUEUE_AVAIL_LO, (uint32_t)a);
        wr(c, VMMIO_QUEUE_AVAIL_HI, (uint32_t)(a >> 32));
        wr(c, VMMIO_QUEUE_USED_LO, (uint32_t)u);
        wr(c, VMMIO_QUEUE_USED_HI, (uint32_t)(u >> 32));
        wr(c, VMMIO_QUEUE_READY, 1);
    }
    return 0;
}

static void vq_desc(struct vq *q, unsigned i, uint64_t pa, uint32_t len, uint16_t flags, uint16_t next)
{
    q->desc[i].addr = pa;
    q->desc[i].len = len;
    q->desc[i].flags = flags;
    q->desc[i].next = next;
}

static void vq_push(struct vq *q, uint16_t head)
{
    q->avail[2 + (q->avail_idx % q->num)] = head;
    MB();
    q->avail_idx++;
    q->avail[1] = q->avail_idx;
    MB();
}

static int vq_pop(struct vq *q, uint32_t *id)
{
    MB();
    uint16_t used_idx = *(volatile uint16_t *)(q->used + 2);
    if (used_idx == q->last_used) {
        return 0;
    }
    volatile struct vring_used_elem *e =
        (volatile struct vring_used_elem *)(q->used + 4) + (q->last_used % q->num);
    *id = e->id;
    q->last_used++;
    return 1;
}

static void vq_kick(struct vsnd_ctx *c, unsigned index)
{
    wr(c, VMMIO_QUEUE_NOTIFY, index);
}

/* ------------------------------------------------------------ control queue */
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Sends one control request and polls for the reply (control requests are
 * rare and the device answers them synchronously).  Caller holds c->lock. */
static int vsnd_ctl(struct vsnd_ctx *c, const void *req, size_t reqlen, void *payload, size_t paylen)
{
    struct vq *q = &c->vq[VSND_Q_CONTROL];
    if (reqlen > 256 || paylen > VSND_CTL_BYTES - 512) {
        return EINVAL;
    }
    memcpy(c->ctl, req, reqlen);
    memset(c->ctl + 256, 0, 16);
    vq_desc(q, 0, c->ctl_pa, (uint32_t)reqlen, VRING_DESC_F_NEXT, 1);
    vq_desc(q, 1, c->ctl_pa + 256, sizeof(struct virtio_snd_hdr),
            (uint16_t)(VRING_DESC_F_WRITE | (paylen ? VRING_DESC_F_NEXT : 0)), 2);
    if (paylen) {
        memset(c->ctl + 512, 0, paylen);
        vq_desc(q, 2, c->ctl_pa + 512, (uint32_t)paylen, VRING_DESC_F_WRITE, 0);
    }
    vq_push(q, 0);
    vq_kick(c, VSND_Q_CONTROL);
    uint64_t t0 = now_ns();
    uint32_t id;
    while (!vq_pop(q, &id)) {
        if (now_ns() - t0 > 1000000000ull) {
            ado_error_fmt("virtio-snd: control request 0x%x timed out", *(const uint32_t *)req);
            return ETIMEDOUT;
        }
        nanospin_ns(20000);
    }
    uint32_t status = *(volatile uint32_t *)(c->ctl + 256);
    if (paylen) {
        memcpy(payload, c->ctl + 512, paylen);
    }
    if (status != VIRTIO_SND_S_OK) {
        ado_error_fmt("virtio-snd: control request 0x%x failed, status 0x%x", *(const uint32_t *)req, status);
        return EIO;
    }
    return EOK;
}

static int vsnd_pcm_cmd(struct vsnd_ctx *c, uint32_t code)
{
    struct virtio_snd_pcm_hdr h = { code, c->stream_id };
    return vsnd_ctl(c, &h, sizeof h, NULL, 0);
}

/* ------------------------------------------------------------ tx chains */
static void chains_reset(struct vsnd_ctx *c)
{
    c->nfree = c->nchains;
    for (unsigned i = 0; i < c->nchains; i++) {
        c->chain_free[i] = (uint16_t)(c->nchains - 1 - i);
    }
    c->inflight = 0;
}

/* Queues the next fragment if fewer than `ahead` are on the device.
 * Returns 1 if a chain was queued.  Caller holds c->lock. */
static int queue_next(struct vsnd_ctx *c)
{
    if (c->inflight >= c->ahead || c->nfree == 0) {
        return 0;
    }
    struct vq *q = &c->vq[VSND_Q_TX];
    unsigned chain = c->chain_free[--c->nfree];
    uint32_t frag = c->next_frag;
    c->next_frag = (frag + 1) % c->nfrags;
    uint8_t *x = c->xfer + 32u * chain;
    paddr_t xpa = c->xfer_pa + 32u * chain;
    ((struct virtio_snd_pcm_xfer *)x)->stream_id = c->stream_id;
    memset(x + 16, 0, sizeof(struct virtio_snd_pcm_status));
    unsigned d = 3u * chain;
    vq_desc(q, d, xpa, sizeof(struct virtio_snd_pcm_xfer), VRING_DESC_F_NEXT, (uint16_t)(d + 1));
    vq_desc(q, d + 1, c->pcm_pa + (paddr_t)frag * c->frag_size, c->frag_size, VRING_DESC_F_NEXT, (uint16_t)(d + 2));
    vq_desc(q, d + 2, xpa + 16, sizeof(struct virtio_snd_pcm_status), VRING_DESC_F_WRITE, 0);
    vq_push(q, (uint16_t)d);
    c->inflight++;
    return 1;
}

/* Takes one completed tx chain back.  Returns 1 if one was found. */
static int reclaim_one(struct vsnd_ctx *c)
{
    uint32_t id;
    if (!vq_pop(&c->vq[VSND_Q_TX], &id)) {
        return 0;
    }
    unsigned chain = id / 3u;
    if (chain >= c->nchains || c->inflight == 0) {
        ado_error_fmt("virtio-snd: unexpected tx completion id %u", id);
        return 1;
    }
    const struct virtio_snd_pcm_status *st = (const void *)(c->xfer + 32u * chain + 16);
    if (st->status != VIRTIO_SND_S_OK) {
        c->bad_status++;
    }
    c->chain_free[c->nfree++] = (uint16_t)chain;
    c->inflight--;
    return 1;
}

static void recycle_events(struct vsnd_ctx *c)
{
    struct vq *q = &c->vq[VSND_Q_EVENT];
    uint32_t id;
    int got = 0;
    while (vq_pop(q, &id)) {
        if (id < q->num) {
            const struct virtio_snd_event *ev = (const void *)(c->evt + 8u * id);
            if (ev->code == VIRTIO_SND_EVT_PCM_XRUN) {
                c->xruns_reported++;
            }
            vq_push(q, (uint16_t)id);
            got = 1;
        }
    }
    if (got) {
        vq_kick(c, VSND_Q_EVENT);
    }
}

/* Waits (polling) until every queued tx chain is back.  Caller holds lock. */
static void drain_tx(struct vsnd_ctx *c)
{
    uint64_t t0 = now_ns();
    while (c->inflight > 0 && now_ns() - t0 < 1000000000ull) {
        if (!reclaim_one(c)) {
            nanospin_ns(50000);
        }
    }
    if (c->inflight) {
        ado_error_fmt("virtio-snd: %u tx buffers not returned", c->inflight);
        chains_reset(c);
    }
}

/* SET_PARAMS + PREPARE for the current hw params.  Caller holds lock. */
static int stream_configure(struct vsnd_ctx *c)
{
    int rc = vsnd_ctl(c, &c->params, sizeof c->params, NULL, 0);
    if (rc == EOK) {
        rc = vsnd_pcm_cmd(c, VIRTIO_SND_R_PCM_PREPARE);
    }
    c->configured = (rc == EOK);
    return rc;
}

/* STOP (if running) + RELEASE, and take back every buffer.  Caller holds lock. */
static void stream_teardown(struct vsnd_ctx *c, bool running)
{
    if (running) {
        (void)vsnd_pcm_cmd(c, VIRTIO_SND_R_PCM_STOP);
    }
    if (c->configured) {
        (void)vsnd_pcm_cmd(c, VIRTIO_SND_R_PCM_RELEASE);
        c->configured = false;
    }
    drain_tx(c);
}

/* ------------------------------------------------------------ interrupt */
static void vsnd_isr(HW_CONTEXT_T * const c, int32_t const irq)
{
    (void)irq;
    uint32_t done = 0;
    ado_pcm_subchn_t *subchn = NULL;

    ado_mutex_lock(&c->lock);
    uint32_t st = rd(c, VMMIO_INT_STATUS);
    if (st) {
        wr(c, VMMIO_INT_ACK, st);
    }
    if (++c->irqs <= 3) {
        ado_debug(DB_LVL_DRIVER, "virtio-snd: irq #%llu status 0x%x inflight %u active %d",
                  (unsigned long long)c->irqs, st, c->inflight, c->sc.active);
    }
    recycle_events(c);
    int kick = 0;
    while (reclaim_one(c)) {
        if (c->sc.active) {
            done++;
            c->done_frags++;
            c->total_periods++;
            kick |= queue_next(c);
        }
    }
    if (kick) {
        vq_kick(c, VSND_Q_TX);
    }
    if (c->sc.active) {
        subchn = c->sc.subchn;
    }
    ado_mutex_unlock(&c->lock);

    if (subchn != NULL && done > 0) {
        dma_interrupt_n(subchn, done);          /* one per completed fragment */
    }
}

/* ------------------------------------------------------------ io-snd callbacks */
static int rate_index(uint32_t hz)
{
    for (int i = 0; i < VIRTIO_SND_PCM_RATE_COUNT; i++) {
        if (virtio_snd_rate_hz[i] == hz) {
            return i;
        }
    }
    return -1;
}

static int format_code(int32_t fmt)
{
    switch (fmt) {
    case SND_PCM_FORMAT_S16_LE: return VIRTIO_SND_PCM_FMT_S16;
    case SND_PCM_FORMAT_S32_LE: return VIRTIO_SND_PCM_FMT_S32;
    case SND_PCM_FORMAT_S8:     return VIRTIO_SND_PCM_FMT_S8;
    case SND_PCM_FORMAT_U8:     return VIRTIO_SND_PCM_FMT_U8;
    default:                    return -1;
    }
}

static int32_t hw_capabilities(HW_CONTEXT_T * const c, ado_pcm_t * const pcm, ado_pcm_channel_info_t * const info)
{
    (void)pcm;
    if (c->sc.subchn) {
        info->formats = 0;
        info->rates = 0;
        info->min_rate = info->max_rate = 0;
        info->min_voices = info->max_voices = 0;
        info->min_fragment_size = info->max_fragment_size = 0;
    }
    return EOK;
}

static int32_t hw_acquire(HW_CONTEXT_T * const c, PCM_SUBCHN_CONTEXT_T **ppc, ado_pcm_hw_params_t * const hw_params,
                          ado_pcm_subchn_t * const subchn, uint32_t * const why_failed)
{
    int ri = rate_index((uint32_t)hw_params->format.rate);
    int fc = format_code(hw_params->format.format);
    int voices = hw_params->format.voices;

    ado_mutex_lock(&c->lock);
    if (c->sc.subchn) {
        *why_failed = ADO_PCM_PARAMS_NO_CHANNEL;
        ado_mutex_unlock(&c->lock);
        return EAGAIN;
    }
    if (ri < 0 || !(c->dev_rates & (1ull << ri)) || fc < 0 || !(c->dev_formats & (1ull << fc)) ||
        voices < c->ch_min || voices > c->ch_max) {
        ado_error_fmt("virtio-snd: unsupported params rate %d format %d voices %d",
                      hw_params->format.rate, hw_params->format.format, voices);
        ado_mutex_unlock(&c->lock);
        return EINVAL;
    }
    int rc = ado_subchn_buf_alloc(subchn, hw_params, ADO_BUF_DMA_SAFE);
    if (rc != EOK) {
        ado_mutex_unlock(&c->lock);
        return rc;
    }
    c->pcm_pa = hw_params->pcmbuf.phys_addr;
    c->frag_size = hw_params->frag_size;
    c->nfrags = hw_params->nfrags;
    uint32_t ahead = c->ahead_opt ? c->ahead_opt : c->nfrags / 2;
    if (ahead < 1) ahead = 1;
    if (ahead > c->nfrags - 1 && c->nfrags > 1) ahead = c->nfrags - 1;
    if (ahead > c->nchains) ahead = c->nchains;
    c->ahead = ahead;

    memset(&c->params, 0, sizeof c->params);
    c->params.code = VIRTIO_SND_R_PCM_SET_PARAMS;
    c->params.stream_id = c->stream_id;
    c->params.buffer_bytes = c->frag_size * c->nfrags;
    c->params.period_bytes = c->frag_size;
    c->params.channels = (uint8_t)voices;
    c->params.format = (uint8_t)fc;
    c->params.rate = (uint8_t)ri;
    rc = stream_configure(c);
    if (rc != EOK) {
        ado_subchn_buf_free(subchn);
        ado_mutex_unlock(&c->lock);
        return rc;
    }
    ado_debug(DB_LVL_DRIVER, "virtio-snd: %d Hz, %d ch, fmt %d, %u x %u bytes, %u queued ahead",
              hw_params->format.rate, voices, hw_params->format.format, c->nfrags, c->frag_size, c->ahead);
    c->sc.subchn = subchn;
    *ppc = &c->sc;
    ado_mutex_unlock(&c->lock);
    return EOK;
}

static int32_t hw_release(HW_CONTEXT_T * const c, PCM_SUBCHN_CONTEXT_T * const pc)
{
    ado_mutex_lock(&c->lock);
    stream_teardown(c, pc->active);
    pc->active = false;
    ado_subchn_buf_free(pc->subchn);
    pc->subchn = NULL;
    ado_mutex_unlock(&c->lock);
    return EOK;
}

static int32_t hw_prepare(HW_CONTEXT_T * const c, PCM_SUBCHN_CONTEXT_T * const pc)
{
    (void)pc;
    int rc = EOK;
    ado_mutex_lock(&c->lock);
    if (!c->configured) {
        rc = stream_configure(c);
    }
    ado_debug(DB_LVL_DRIVER, "virtio-snd: prepare rc %d", rc);
    ado_mutex_unlock(&c->lock);
    return rc;
}

static int32_t hw_trigger(HW_CONTEXT_T * const c, PCM_SUBCHN_CONTEXT_T * const pc, enum pcm_trigger const cmd)
{
    int rc = EOK;
    ado_mutex_lock(&c->lock);
    if (cmd == ADO_PCM_TRIGGER_GO) {
        if (!c->configured) {
            rc = stream_configure(c);
        }
        if (rc == EOK) {
            chains_reset(c);
            c->next_frag = 0;
            c->done_frags = 0;
            while (queue_next(c)) {
            }
            vq_kick(c, VSND_Q_TX);
            pc->active = true;
            rc = vsnd_pcm_cmd(c, VIRTIO_SND_R_PCM_START);
            ado_debug(DB_LVL_DRIVER, "virtio-snd: GO (%u queued, start rc %d)", c->inflight, rc);
            if (rc != EOK) {
                pc->active = false;
                stream_teardown(c, false);
            }
        }
    } else {
        bool was = pc->active;
        pc->active = false;
        stream_teardown(c, was);                /* next GO re-runs SET_PARAMS + PREPARE */
        ado_debug(DB_LVL_DRIVER, "virtio-snd: STOP (%llu periods played, %llu bad status)",
                  (unsigned long long)c->total_periods, (unsigned long long)c->bad_status);
    }
    ado_mutex_unlock(&c->lock);
    return rc;
}

static uint32_t hw_position(HW_CONTEXT_T * const c, PCM_SUBCHN_CONTEXT_T * const pc,
                            ado_pcm_hw_params_t const * const hw_params, uint32_t * const hw_buffer_level)
{
    (void)hw_params;
    uint32_t pos = 0;
    if (hw_buffer_level) {
        *hw_buffer_level = 0;
    }
    ado_mutex_lock(&c->lock);
    if (pc->active && c->nfrags) {
        pos = (c->done_frags % c->nfrags) * c->frag_size;
        if (hw_buffer_level) {
            *hw_buffer_level = c->inflight * c->frag_size;
        }
    }
    ado_mutex_unlock(&c->lock);
    return pos;
}

/* ------------------------------------------------------------ init */
enum { OPT_SMEM, OPT_IRQ, OPT_MMIO, OPT_AHEAD, OPT_NUM };

static int parse_options(struct vsnd_ctx *c)
{
    const char *const keys[] = { [OPT_SMEM] = "smem", [OPT_IRQ] = "irq", [OPT_MMIO] = "mmio",
                                 [OPT_AHEAD] = "ahead", NULL };
    const char *vals[OPT_NUM] = { 0 };
    const ado_dict_t *dict = ado_get_card_dict(c->card);
    if (dict && ado_config_load_key_values(dict, keys, vals, OPT_NUM, 0, -1) != EOK) {
        ado_error_fmt("virtio-snd: bad driver options");
        return -1;
    }
    unsigned long mmio = vals[OPT_MMIO] ? strtoul(vals[OPT_MMIO], NULL, 0) : VSND_MMIO_DEFAULT;
    c->smem = vals[OPT_SMEM] ? strtoul(vals[OPT_SMEM], NULL, 0) : 0;
    c->irq = vals[OPT_IRQ] ? (int)strtol(vals[OPT_IRQ], NULL, 0) : -1;
    c->ahead_opt = vals[OPT_AHEAD] ? (uint32_t)strtoul(vals[OPT_AHEAD], NULL, 0) : 0;

    if (c->smem == 0) {                         /* scan the virtio-mmio bus */
        volatile uint8_t *bus = ado_device_mmap(c->card, mmio, VMMIO_SLOT_SIZE * VSND_MMIO_SLOTS);
        if (bus == NULL) {
            ado_error_fmt("virtio-snd: cannot map virtio-mmio bus at 0x%lx", mmio);
            return -1;
        }
        for (int i = 0; i < VSND_MMIO_SLOTS && c->smem == 0; i++) {
            volatile uint32_t *r = (volatile uint32_t *)(bus + i * VMMIO_SLOT_SIZE);
            if (r[VMMIO_MAGIC / 4] == VIRTIO_MMIO_MAGIC && r[VMMIO_DEVICE_ID / 4] == VIRTIO_ID_SOUND) {
                c->smem = mmio + (unsigned long)i * VMMIO_SLOT_SIZE;
                if (c->irq < 0) {
                    c->irq = 48 + i;            /* QEMU virt: SPI 16+slot -> GIC INTID 48+slot */
                }
            }
        }
        ado_device_munmap(c->card, (void *)bus, VMMIO_SLOT_SIZE * VSND_MMIO_SLOTS);
        if (c->smem == 0) {
            ado_error_fmt("virtio-snd: no sound device on the virtio-mmio bus at 0x%lx", mmio);
            return -1;
        }
    }
    if (c->irq < 0) {
        ado_error_fmt("virtio-snd: irq= is required with smem=");
        return -1;
    }
    return 0;
}

static int device_init(struct vsnd_ctx *c)
{
    unsigned long page = c->smem & ~0xfffUL;
    c->map = ado_device_mmap(c->card, page, 0x1000);
    if (c->map == NULL) {
        ado_error_fmt("virtio-snd: cannot map 0x%lx", c->smem);
        return -1;
    }
    c->regs = (volatile uint8_t *)c->map + (c->smem - page);
    if (rd(c, VMMIO_MAGIC) != VIRTIO_MMIO_MAGIC || rd(c, VMMIO_DEVICE_ID) != VIRTIO_ID_SOUND) {
        ado_error_fmt("virtio-snd: no virtio sound device at 0x%lx", c->smem);
        return -1;
    }
    c->version = rd(c, VMMIO_VERSION);

    wr(c, VMMIO_STATUS, 0);                     /* reset: stops a device a killed io-snd left running */
    if (arena_map(c) != 0) {
        return -1;
    }
    wr(c, VMMIO_STATUS, VIRTIO_ST_ACK);
    wr(c, VMMIO_STATUS, VIRTIO_ST_ACK | VIRTIO_ST_DRIVER);
    wr(c, VMMIO_DEV_FEAT_SEL, 1);
    uint32_t f1 = rd(c, VMMIO_DEV_FEAT);
    if (c->version == 1) {
        wr(c, VMMIO_GUEST_PAGE_SIZE, 4096);
        wr(c, VMMIO_DRV_FEAT_SEL, 0);
        wr(c, VMMIO_DRV_FEAT, 0);
    } else {
        wr(c, VMMIO_DRV_FEAT_SEL, 1);
        wr(c, VMMIO_DRV_FEAT, f1 & 1u);         /* VIRTIO_F_VERSION_1 */
        wr(c, VMMIO_DRV_FEAT_SEL, 0);
        wr(c, VMMIO_DRV_FEAT, 0);               /* no VIRTIO_SND_F_CTLS */
        wr(c, VMMIO_STATUS, VIRTIO_ST_ACK | VIRTIO_ST_DRIVER | VIRTIO_ST_FEATURES_OK);
        if (!(rd(c, VMMIO_STATUS) & VIRTIO_ST_FEATURES_OK)) {
            ado_error_fmt("virtio-snd: device refused FEATURES_OK");
            return -1;
        }
    }
    for (unsigned i = 0; i < VSND_NQ; i++) {
        if (vq_setup(c, i, i == VSND_Q_TX ? 3u * VSND_MAX_CHAINS : 16u) != 0) {
            return -1;
        }
    }
    c->nchains = c->vq[VSND_Q_TX].num / 3u;
    if (c->nchains > VSND_MAX_CHAINS) c->nchains = VSND_MAX_CHAINS;

    c->ctl_pa = c->evt_pa = c->xfer_pa = 0;
    c->ctl = arena_alloc(c, VSND_CTL_BYTES, &c->ctl_pa);
    c->evt = arena_alloc(c, 4096, &c->evt_pa);
    c->xfer = arena_alloc(c, 4096, &c->xfer_pa);
    if (!c->ctl || !c->evt || !c->xfer) {
        ado_error_fmt("virtio-snd: no DMA memory for buffers");
        return -1;
    }
    struct vq *eq = &c->vq[VSND_Q_EVENT];
    for (unsigned i = 0; i < eq->num; i++) {
        vq_desc(eq, i, c->evt_pa + 8u * i, sizeof(struct virtio_snd_event), VRING_DESC_F_WRITE, 0);
        vq_push(eq, (uint16_t)i);
    }
    wr(c, VMMIO_STATUS, rd(c, VMMIO_STATUS) | VIRTIO_ST_DRIVER_OK);
    vq_kick(c, VSND_Q_EVENT);

    uint32_t streams = rd(c, VMMIO_CONFIG + 4);
    if (streams == 0 || streams > 16) {
        ado_error_fmt("virtio-snd: device reports %u streams", streams);
        return -1;
    }
    struct virtio_snd_query_info qi = { VIRTIO_SND_R_PCM_INFO, 0, streams, sizeof(struct virtio_snd_pcm_info) };
    struct virtio_snd_pcm_info info[16];
    if (vsnd_ctl(c, &qi, sizeof qi, info, streams * sizeof info[0]) != EOK) {
        return -1;
    }
    for (uint32_t i = 0; i < streams; i++) {
        if (info[i].direction == VIRTIO_SND_D_OUTPUT) {
            c->stream_id = i;
            c->dev_formats = info[i].formats;
            c->dev_rates = info[i].rates;
            c->ch_min = info[i].channels_min;
            c->ch_max = info[i].channels_max;
            ado_debug(DB_LVL_DRIVER, "virtio-snd: output stream %u, %u-%u ch, formats 0x%llx, rates 0x%llx",
                      i, c->ch_min, c->ch_max, (unsigned long long)c->dev_formats,
                      (unsigned long long)c->dev_rates);
            return 0;
        }
    }
    ado_error_fmt("virtio-snd: no output stream");
    return -1;
}

int32_t card_dll_init(HW_CONTEXT_T ** const hwc, ado_card_t * const card)
{
    struct vsnd_ctx *c = ado_calloc(1, sizeof *c);
    if (c == NULL) {
        ado_error_fmt("virtio-snd: out of memory");
        return -1;
    }
    c->card = card;
    ado_mutex_init(&c->lock);
    *hwc = c;

    if (parse_options(c) != 0 || device_init(c) != 0) {
        card_dll_destroy(c);
        *hwc = NULL;
        return -1;
    }

    ado_card_set_shortname(card, "virtio-snd");
    ado_card_set_longname(card, "VirtIO sound (virtio-mmio)", (uint32_t)c->smem);

    if (ado_attach_interrupt(card, c->irq, vsnd_isr, c) != 0) {
        ado_error_fmt("virtio-snd: cannot attach irq %d", c->irq);
        card_dll_destroy(c);
        *hwc = NULL;
        return -1;
    }

    ado_pcm_cap_t *cap = &c->sc.caps;
    cap->chn_flags = SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_INTERLEAVED |
                     SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID;
    cap->formats = 0;
    if (c->dev_formats & (1ull << VIRTIO_SND_PCM_FMT_S16)) cap->formats |= ADO_PCM_FMTBIT_S16_LE;
    if (c->dev_formats & (1ull << VIRTIO_SND_PCM_FMT_S32)) cap->formats |= ADO_PCM_FMTBIT_S32_LE;
    uint32_t rmin = 0, rmax = 0;
    for (int i = 1; i <= 7; i++) {             /* 8000 .. 48000 Hz */
        if (c->dev_rates & (1ull << i)) {
            if (!rmin) rmin = virtio_snd_rate_hz[i];
            rmax = virtio_snd_rate_hz[i];
        }
    }
    cap->rates = ado_pcm_rates2flag(rmin, rmax);
    cap->min_rate = rmin;
    cap->max_rate = rmax;
    cap->min_voices = c->ch_min < 1 ? 1 : c->ch_min;
    cap->max_voices = c->ch_max > 2 ? 2 : c->ch_max;
    cap->min_fragsize = 64;
    cap->max_fragsize = 64 * 1024;
    cap->min_frags = 2;
    cap->max_frags = 64;

    c->sc.funcs.capabilities = hw_capabilities;
    c->sc.funcs.acquire = hw_acquire;
    c->sc.funcs.release = hw_release;
    c->sc.funcs.prepare = hw_prepare;
    c->sc.funcs.trigger = hw_trigger;
    c->sc.funcs.position = hw_position;

    ado_pcm_config_t playback = { 0 };
    playback.subchns = 1;
    playback.capabilities = cap;
    playback.hw_funcs = &c->sc.funcs;
    playback.chmap_list = NULL;
    c->pcm = ado_pcm_create(card, "virtio-snd", 0, "virtio-snd", &playback, NULL);
    if (c->pcm == NULL) {
        ado_error_fmt("virtio-snd: ado_pcm_create failed (%s)", strerror(errno));
        card_dll_destroy(c);
        *hwc = NULL;
        return -1;
    }
    ado_debug(DB_LVL_DRIVER, "virtio-snd: ready at 0x%lx irq %d (virtio-mmio v%u, %u tx chains)",
              c->smem, c->irq, c->version, c->nchains);
    return 0;
}

int32_t card_dll_destroy(HW_CONTEXT_T * const c)
{
    if (c == NULL) {
        return EOK;
    }
    if (c->regs) {
        wr(c, VMMIO_STATUS, 0);                 /* reset: the device forgets all queues */
    }
    if (c->arena) munmap(c->arena, VSND_ARENA_BYTES);   /* the object itself stays for the next io-snd */
    if (c->map) ado_device_munmap(c->card, c->map, 0x1000);
    ado_mutex_destroy(&c->lock);
    ado_free(c);
    return EOK;
}

void dll_version(int * const major, int * const minor, const char ** const date)
{
    *major = ADO_MAJOR_VERSION;
    *minor = 1;
    *date = __DATE__;
}
