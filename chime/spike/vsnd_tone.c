/* SPDX-License-Identifier: Apache-2.0
 *
 * vsnd_tone: feasibility spike for Chime.
 *
 * Finds QEMU's virtio-snd device (virtio device ID 25) on the virtio-mmio bus
 * of the QEMU "virt" board, brings it up from user space on QNX 8.0 (legacy
 * or modern virtio-mmio), queries its PCM streams, and plays a two-tone
 * "ding-dong" chime followed by a 440 Hz tone through it.  Polls the used
 * rings (no interrupts); the real driver will use InterruptAttachEvent().
 *
 *   vsnd_tone [-v] [-i] [-p period_frames] [-n buffers] [-s] [-b base]
 *     -i   wait for the device interrupt (InterruptAttachEvent) instead of polling
 *     -s   send PCM_START before queueing the first buffers (default: after)
 */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>

/* ---------------------------------------------------------------- virtio-mmio */
#define MMIO_BASE_DEFAULT 0x0a000000UL /* QEMU virt: 32 transports of 0x200 */
#define MMIO_SLOT  0x200
#define MMIO_SLOTS 32

#define R_MAGIC           0x000
#define R_VERSION         0x004
#define R_DEVICE_ID       0x008
#define R_VENDOR_ID       0x00c
#define R_DEV_FEAT        0x010
#define R_DEV_FEAT_SEL    0x014
#define R_DRV_FEAT        0x020
#define R_DRV_FEAT_SEL    0x024
#define R_GUEST_PAGE_SIZE 0x028 /* legacy only */
#define R_QUEUE_SEL       0x030
#define R_QUEUE_NUM_MAX   0x034
#define R_QUEUE_NUM       0x038
#define R_QUEUE_ALIGN     0x03c /* legacy only */
#define R_QUEUE_PFN       0x040 /* legacy only */
#define R_QUEUE_READY     0x044
#define R_QUEUE_NOTIFY    0x050
#define R_INT_STATUS      0x060
#define R_INT_ACK         0x064
#define R_STATUS          0x070
#define R_QUEUE_DESC_LO   0x080
#define R_QUEUE_DESC_HI   0x084
#define R_QUEUE_AVAIL_LO  0x090
#define R_QUEUE_AVAIL_HI  0x094
#define R_QUEUE_USED_LO   0x0a0
#define R_QUEUE_USED_HI   0x0a4
#define R_CONFIG          0x100

#define ST_ACK         1u
#define ST_DRIVER      2u
#define ST_DRIVER_OK   4u
#define ST_FEATURES_OK 8u
#define ST_FAILED      128u

#define VIRTIO_MAGIC   0x74726976u /* "virt" */
#define VIRTIO_ID_SND  25u

#if defined(__aarch64__)
#define MB() __asm__ __volatile__("dmb sy" ::: "memory")
#else
#define MB() __sync_synchronize()
#endif

static volatile uint8_t *regs;
static unsigned mmio_version;
static int verbose;
static int irq = -1, irq_id = -1;      /* -i: interrupt-driven */
static uint64_t irq_count;

static uint32_t rd(unsigned off) { MB(); uint32_t v = *(volatile uint32_t *)(regs + off); MB(); return v; }
static void wr(unsigned off, uint32_t v) { MB(); *(volatile uint32_t *)(regs + off) = v; MB(); }

/* ---------------------------------------------------------------- DMA memory */
static void *dma_alloc(size_t len, uint64_t *pa)
{
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                   MAP_SHARED | MAP_PHYS | MAP_ANON, NOFD, 0);
    if (p == MAP_FAILED) { perror("mmap(MAP_PHYS|MAP_ANON)"); return NULL; }
    off64_t off = 0;
    size_t contig = 0;
    if (mem_offset64(p, NOFD, len, &off, &contig) != 0 || contig < len) {
        fprintf(stderr, "mem_offset64 failed or not contiguous (%zu < %zu)\n", contig, len);
        return NULL;
    }
    memset(p, 0, len);
    *pa = (uint64_t)off;
    return p;
}

/* ---------------------------------------------------------------- split virtqueue */
struct vring_desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2
struct vring_used_elem { uint32_t id; uint32_t len; };

struct vq {
    unsigned index, num;
    volatile struct vring_desc *desc;
    volatile uint16_t *avail;            /* flags, idx, ring[num], used_event */
    volatile uint8_t *used;              /* flags, idx, ring[num] of elems */
    uint64_t pa;
    uint16_t avail_idx, last_used;
};

static size_t vq_bytes(unsigned num, size_t *used_off)
{
    size_t a = 16u * num + 2u * (3u + num);         /* desc + avail */
    *used_off = (a + 4095u) & ~(size_t)4095u;        /* legacy: used is page aligned */
    return *used_off + ((6u + 8u * num + 4095u) & ~(size_t)4095u);
}

static int vq_setup(struct vq *q, unsigned index, unsigned want)
{
    wr(R_QUEUE_SEL, index);
    unsigned max = rd(R_QUEUE_NUM_MAX);
    if (max == 0) { fprintf(stderr, "queue %u not available\n", index); return -1; }
    unsigned num = 1;
    while (num * 2 <= want && num * 2 <= max) num *= 2;
    size_t used_off, bytes = vq_bytes(num, &used_off);
    uint8_t *mem = dma_alloc(bytes, &q->pa);
    if (!mem) return -1;
    q->index = index; q->num = num;
    q->desc = (volatile struct vring_desc *)mem;
    q->avail = (volatile uint16_t *)(mem + 16u * num);
    q->used = mem + used_off;
    q->avail_idx = q->last_used = 0;
    wr(R_QUEUE_NUM, num);
    if (mmio_version == 1) {
        wr(R_QUEUE_ALIGN, 4096);
        wr(R_QUEUE_PFN, (uint32_t)(q->pa >> 12));
    } else {
        uint64_t d = q->pa, a = q->pa + 16u * num, u = q->pa + used_off;
        wr(R_QUEUE_DESC_LO, (uint32_t)d);  wr(R_QUEUE_DESC_HI, (uint32_t)(d >> 32));
        wr(R_QUEUE_AVAIL_LO, (uint32_t)a); wr(R_QUEUE_AVAIL_HI, (uint32_t)(a >> 32));
        wr(R_QUEUE_USED_LO, (uint32_t)u);  wr(R_QUEUE_USED_HI, (uint32_t)(u >> 32));
        wr(R_QUEUE_READY, 1);
    }
    if (verbose) printf("  queue %u: num %u (max %u) at pa 0x%llx\n", index, num, max,
                        (unsigned long long)q->pa);
    return 0;
}

static void vq_set_desc(struct vq *q, unsigned i, uint64_t pa, uint32_t len, uint16_t flags, uint16_t next)
{
    q->desc[i].addr = pa; q->desc[i].len = len; q->desc[i].flags = flags; q->desc[i].next = next;
}

static void vq_push(struct vq *q, uint16_t head)
{
    q->avail[2 + (q->avail_idx % q->num)] = head;
    MB();
    q->avail_idx++;
    q->avail[1] = q->avail_idx;
    MB();
}

static void vq_kick(struct vq *q) { wr(R_QUEUE_NOTIFY, q->index); }

static int vq_pop(struct vq *q, uint32_t *id, uint32_t *len)
{
    MB();
    uint16_t used_idx = *(volatile uint16_t *)(q->used + 2);
    if (used_idx == q->last_used) return 0;
    volatile struct vring_used_elem *e =
        (volatile struct vring_used_elem *)(q->used + 4) + (q->last_used % q->num);
    *id = e->id; *len = e->len;
    q->last_used++;
    return 1;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void ack_irq(void)
{
    uint32_t s = rd(R_INT_STATUS);
    if (s) wr(R_INT_ACK, s);
}

/* Waits for the device: blocks in InterruptWait() (with a timeout) when
 * interrupt-driven, else sleeps briefly.  Acks and unmasks the line. */
static void wait_device(uint64_t timeout_ns)
{
    if (irq_id < 0) { usleep(500); return; }
    uint64_t to = timeout_ns;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &to, NULL);
    if (InterruptWait(0, NULL) == 0) irq_count++;
    ack_irq();
    InterruptUnmask(irq, irq_id);
}

/* ---------------------------------------------------------------- virtio-snd */
#define SND_R_JACK_INFO      1
#define SND_R_PCM_INFO       0x0100
#define SND_R_PCM_SET_PARAMS 0x0101
#define SND_R_PCM_PREPARE    0x0102
#define SND_R_PCM_RELEASE    0x0103
#define SND_R_PCM_START      0x0104
#define SND_R_PCM_STOP       0x0105
#define SND_R_CHMAP_INFO     0x0200
#define SND_S_OK             0x8000
#define SND_D_OUTPUT         0
#define SND_FMT_S16          5
#define SND_RATE_48000       7

struct snd_query_info { uint32_t code, start_id, count, size; };
struct snd_pcm_info {
    uint32_t hda_fn_nid, features;
    uint64_t formats, rates;
    uint8_t direction, channels_min, channels_max, pad[5];
};
struct snd_pcm_hdr { uint32_t code, stream_id; };
struct snd_pcm_set_params {
    uint32_t code, stream_id, buffer_bytes, period_bytes, features;
    uint8_t channels, format, rate, pad;
};

enum { Q_CTL, Q_EVT, Q_TX, Q_RX, NQ };
static struct vq vqs[NQ];

/* control-queue bounce area: request @0, response @256, payload @512 */
static uint8_t *ctlbuf;
static uint64_t ctlpa;
#define CTL_BUF_BYTES 4096

static int snd_ctl(const void *req, size_t reqlen, void *payload, size_t paylen, uint32_t *status)
{
    struct vq *q = &vqs[Q_CTL];
    memcpy(ctlbuf, req, reqlen);
    memset(ctlbuf + 256, 0, 256);
    memset(ctlbuf + 512, 0, CTL_BUF_BYTES - 512);
    vq_set_desc(q, 0, ctlpa, (uint32_t)reqlen, VRING_DESC_F_NEXT, 1);
    vq_set_desc(q, 1, ctlpa + 256, 4, VRING_DESC_F_WRITE | (paylen ? VRING_DESC_F_NEXT : 0), 2);
    if (paylen) vq_set_desc(q, 2, ctlpa + 512, (uint32_t)paylen, VRING_DESC_F_WRITE, 0);
    vq_push(q, 0);
    vq_kick(q);
    uint64_t t0 = now_ns();
    uint32_t id, len;
    while (!vq_pop(q, &id, &len)) {
        if (now_ns() - t0 > 2000000000ull) { fprintf(stderr, "control request timed out\n"); return -1; }
        wait_device(100000000ull);
    }
    ack_irq();
    *status = *(volatile uint32_t *)(ctlbuf + 256);
    if (paylen) memcpy(payload, ctlbuf + 512, paylen);
    return 0;
}

static int pcm_cmd(uint32_t code, uint32_t stream, const char *what)
{
    struct snd_pcm_hdr h = { code, stream };
    uint32_t st;
    if (snd_ctl(&h, sizeof h, NULL, 0, &st) < 0) return -1;
    printf("%-10s status 0x%04x%s\n", what, st, st == SND_S_OK ? " (OK)" : "");
    return st == SND_S_OK ? 0 : -1;
}

/* ---------------------------------------------------------------- the chime */
#define RATE 48000
static int16_t sample_at(uint64_t n)
{
    /* 0.0-0.75 s E5 "ding", 0.75-1.5 s C5 "dong" (decaying, with an octave
     * partial), 1.5-1.7 s silence, 1.7-2.7 s steady 440 Hz test tone. */
    double t = (double)n / RATE, v = 0.0;
    if (t < 0.75) {
        double e = exp(-4.0 * t);
        v = e * (0.8 * sin(2 * M_PI * 659.25 * t) + 0.2 * sin(2 * M_PI * 1318.5 * t));
    } else if (t < 1.5) {
        double u = t - 0.75, e = exp(-4.0 * u);
        v = e * (0.8 * sin(2 * M_PI * 523.25 * u) + 0.2 * sin(2 * M_PI * 1046.5 * u));
    } else if (t >= 1.7 && t < 2.7) {
        v = 0.5 * sin(2 * M_PI * 440.0 * (t - 1.7));
    }
    return (int16_t)lrint(v * 24000.0);
}
#define TOTAL_FRAMES ((uint64_t)(2.7 * RATE))

int main(int argc, char **argv)
{
    unsigned period_frames = 480, nbuf = 8;
    int start_first = 0, use_irq = 0;
    unsigned long base = MMIO_BASE_DEFAULT;
    int c;
    while ((c = getopt(argc, argv, "vip:n:sb:")) != -1) {
        switch (c) {
        case 'v': verbose = 1; break;
        case 'i': use_irq = 1; break;
        case 'p': period_frames = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'n': nbuf = (unsigned)strtoul(optarg, NULL, 0); break;
        case 's': start_first = 1; break;
        case 'b': base = strtoul(optarg, NULL, 0); break;
        default:
            fprintf(stderr, "usage: %s [-v] [-i] [-p period_frames] [-n buffers] [-s] [-b base]\n", argv[0]);
            return 2;
        }
    }
    if (nbuf < 2 || nbuf > 32) { fprintf(stderr, "buffers must be 2..32\n"); return 2; }
    (void)ThreadCtl(_NTO_TCTL_IO, 0);

    volatile uint8_t *bus = mmap_device_memory(NULL, MMIO_SLOT * MMIO_SLOTS,
                                               PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
    if (bus == MAP_FAILED) { perror("mmap_device_memory"); return 1; }
    int slot = -1;
    for (int i = 0; i < MMIO_SLOTS; i++) {
        regs = bus + i * MMIO_SLOT;
        if (rd(R_MAGIC) != VIRTIO_MAGIC) continue;
        uint32_t id = rd(R_DEVICE_ID);
        if (verbose && id) printf("slot %2d @0x%lx: virtio v%u device %u\n", i,
                                  base + i * MMIO_SLOT, rd(R_VERSION), id);
        if (id == VIRTIO_ID_SND && slot < 0) slot = i;
    }
    if (slot < 0) { fprintf(stderr, "no virtio-snd device on the virtio-mmio bus\n"); return 1; }
    regs = bus + slot * MMIO_SLOT;
    mmio_version = rd(R_VERSION);
    printf("virtio-snd at 0x%lx (slot %d, QNX irq %d), virtio-mmio version %u\n",
           base + slot * MMIO_SLOT, slot, 48 + slot, mmio_version);
    if (use_irq) {
        struct sigevent ev;
        SIGEV_INTR_INIT(&ev);
        irq = 48 + slot;                          /* QEMU virt: SPI 16+slot = GIC INTID 48+slot */
        irq_id = InterruptAttachEvent(irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
        if (irq_id < 0) { perror("InterruptAttachEvent"); return 1; }
        printf("interrupt-driven: attached irq %d\n", irq);
    }

    /* reset, ACK, DRIVER, features */
    wr(R_STATUS, 0);
    wr(R_STATUS, ST_ACK);
    wr(R_STATUS, ST_ACK | ST_DRIVER);
    wr(R_DEV_FEAT_SEL, 0); uint32_t f0 = rd(R_DEV_FEAT);
    wr(R_DEV_FEAT_SEL, 1); uint32_t f1 = rd(R_DEV_FEAT);
    printf("device features 0x%08x%08x\n", f1, f0);
    if (mmio_version == 1) {
        wr(R_GUEST_PAGE_SIZE, 4096);
        wr(R_DRV_FEAT_SEL, 0); wr(R_DRV_FEAT, 0);
    } else {
        wr(R_DRV_FEAT_SEL, 1); wr(R_DRV_FEAT, f1 & 1u);   /* VIRTIO_F_VERSION_1 */
        wr(R_DRV_FEAT_SEL, 0); wr(R_DRV_FEAT, 0);         /* no VIRTIO_SND_F_CTLS */
        wr(R_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
        if (!(rd(R_STATUS) & ST_FEATURES_OK)) { fprintf(stderr, "FEATURES_OK refused\n"); return 1; }
    }
    for (unsigned i = 0; i < NQ; i++)
        if (vq_setup(&vqs[i], i, i == Q_TX ? 3 * nbuf : 16) < 0) { wr(R_STATUS, ST_FAILED); return 1; }
    if (vqs[Q_TX].num < 3 * nbuf) nbuf = vqs[Q_TX].num / 3;

    ctlbuf = dma_alloc(CTL_BUF_BYTES, &ctlpa);
    uint64_t evpa;
    uint8_t *evbuf = dma_alloc(4096, &evpa);
    if (!ctlbuf || !evbuf) return 1;
    for (unsigned i = 0; i < 8 && i < vqs[Q_EVT].num; i++) {   /* give the device event buffers */
        vq_set_desc(&vqs[Q_EVT], i, evpa + 16u * i, 8, VRING_DESC_F_WRITE, 0);
        vq_push(&vqs[Q_EVT], (uint16_t)i);
    }
    wr(R_STATUS, rd(R_STATUS) | ST_DRIVER_OK);
    vq_kick(&vqs[Q_EVT]);

    uint32_t jacks = rd(R_CONFIG), streams = rd(R_CONFIG + 4), chmaps = rd(R_CONFIG + 8);
    printf("config: %u jacks, %u streams, %u chmaps\n", jacks, streams, chmaps);
    if (streams == 0 || streams > 16) { fprintf(stderr, "unexpected stream count\n"); return 1; }

    struct snd_query_info qi = { SND_R_PCM_INFO, 0, streams, sizeof(struct snd_pcm_info) };
    struct snd_pcm_info info[16];
    uint32_t st;
    if (snd_ctl(&qi, sizeof qi, info, streams * sizeof info[0], &st) < 0 || st != SND_S_OK) {
        fprintf(stderr, "PCM_INFO failed (status 0x%x)\n", st);
        return 1;
    }
    int out = -1;
    for (unsigned i = 0; i < streams; i++) {
        printf("stream %u: %s, channels %u-%u, formats 0x%llx, rates 0x%llx\n", i,
               info[i].direction == SND_D_OUTPUT ? "output" : "input",
               info[i].channels_min, info[i].channels_max,
               (unsigned long long)info[i].formats, (unsigned long long)info[i].rates);
        if (out < 0 && info[i].direction == SND_D_OUTPUT) out = (int)i;
    }
    if (out < 0) { fprintf(stderr, "no output stream\n"); return 1; }
    if (!(info[out].formats & (1ull << SND_FMT_S16)) || !(info[out].rates & (1ull << SND_RATE_48000))) {
        fprintf(stderr, "output stream lacks S16 / 48 kHz\n");
        return 1;
    }
    unsigned ch = info[out].channels_min <= 2 && info[out].channels_max >= 2 ? 2 : info[out].channels_min;
    unsigned frame_bytes = 2u * ch, period_bytes = period_frames * frame_bytes;

    struct snd_pcm_set_params sp = { SND_R_PCM_SET_PARAMS, (uint32_t)out, period_bytes * nbuf,
                                     period_bytes, 0, (uint8_t)ch, SND_FMT_S16, SND_RATE_48000, 0 };
    if (snd_ctl(&sp, sizeof sp, NULL, 0, &st) < 0) return 1;
    printf("SET_PARAMS status 0x%04x (%u ch, S16, 48000 Hz, period %u B, %u periods)\n",
           st, ch, period_bytes, nbuf);
    if (st != SND_S_OK) return 1;
    if (pcm_cmd(SND_R_PCM_PREPARE, (uint32_t)out, "PREPARE") < 0) return 1;

    /* tx slots: [xfer hdr @0][status @16][pcm @64]; descriptors 3k, 3k+1, 3k+2 */
    size_t slot_bytes = (64 + period_bytes + 63) & ~(size_t)63;
    uint64_t txpa;
    uint8_t *tx = dma_alloc(slot_bytes * nbuf, &txpa);
    if (!tx) return 1;
    uint64_t next_frame = 0, completed = 0, submitted = 0, bad_status = 0;
    struct vq *q = &vqs[Q_TX];

    #define FILL_AND_PUSH(k) do {                                                      \
        uint8_t *s_ = tx + (size_t)(k) * slot_bytes;                                     \
        uint64_t p_ = txpa + (uint64_t)(k) * slot_bytes;                                 \
        *(uint32_t *)s_ = (uint32_t)out;                                                 \
        memset(s_ + 16, 0, 8);                                                           \
        int16_t *pcm_ = (int16_t *)(s_ + 64);                                            \
        for (unsigned f_ = 0; f_ < period_frames; f_++) {                                \
            int16_t v_ = next_frame < TOTAL_FRAMES ? sample_at(next_frame) : 0;          \
            next_frame++;                                                                \
            for (unsigned c_ = 0; c_ < ch; c_++) pcm_[f_ * ch + c_] = v_;                \
        }                                                                                \
        unsigned d_ = 3u * (k);                                                          \
        vq_set_desc(q, d_, p_, 4, VRING_DESC_F_NEXT, (uint16_t)(d_ + 1));                \
        vq_set_desc(q, d_ + 1, p_ + 64, period_bytes, VRING_DESC_F_NEXT, (uint16_t)(d_ + 2)); \
        vq_set_desc(q, d_ + 2, p_ + 16, 8, VRING_DESC_F_WRITE, 0);                       \
        vq_push(q, (uint16_t)d_);                                                        \
        submitted++;                                                                     \
    } while (0)

    if (start_first && pcm_cmd(SND_R_PCM_START, (uint32_t)out, "START") < 0) return 1;
    for (unsigned k = 0; k < nbuf; k++) FILL_AND_PUSH(k);
    vq_kick(q);
    if (!start_first && pcm_cmd(SND_R_PCM_START, (uint32_t)out, "START") < 0) return 1;

    uint64_t total_periods = (TOTAL_FRAMES + period_frames - 1) / period_frames + nbuf; /* + tail */
    uint64_t t_start = now_ns(), t_last = t_start, gap_max = 0, gap_sum = 0;
    while (completed < submitted) {
        uint32_t id, len;
        int got = 0;
        while (vq_pop(q, &id, &len)) {
            got = 1;
            unsigned k = id / 3u;
            uint32_t pst = *(volatile uint32_t *)(tx + (size_t)k * slot_bytes + 16);
            if (pst != SND_S_OK) bad_status++;
            completed++;
            uint64_t t = now_ns(), gap = t - t_last;
            t_last = t;
            if (completed > 1) { gap_sum += gap; if (gap > gap_max) gap_max = gap; }
            if (submitted < total_periods) { FILL_AND_PUSH(k); vq_kick(q); }
        }
        if (!got) {
            if (now_ns() - t_last > 3000000000ull) { fprintf(stderr, "tx stalled (no completions for 3 s)\n"); break; }
            wait_device(50000000ull);
        }
    }
    double secs = (double)(now_ns() - t_start) / 1e9;
    printf("played %llu periods (%llu frames) in %.2f s; expected %.2f s; bad status %llu\n",
           (unsigned long long)completed, (unsigned long long)(completed * period_frames), secs,
           (double)(completed * period_frames) / RATE, (unsigned long long)bad_status);
    if (completed > 1)
        printf("completion gap: mean %.2f ms, max %.2f ms (period %.2f ms)\n",
               gap_sum / 1e6 / (double)(completed - 1), gap_max / 1e6, period_frames * 1000.0 / RATE);
    if (irq_id >= 0) printf("interrupts handled: %llu\n", (unsigned long long)irq_count);
    pcm_cmd(SND_R_PCM_STOP, (uint32_t)out, "STOP");
    pcm_cmd(SND_R_PCM_RELEASE, (uint32_t)out, "RELEASE");
    wr(R_STATUS, 0);
    return completed == submitted && bad_status == 0 ? 0 : 1;
}
