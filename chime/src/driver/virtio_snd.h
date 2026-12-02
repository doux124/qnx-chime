/* SPDX-License-Identifier: Apache-2.0
 *
 * virtio-mmio transport registers and the virtio-snd protocol (VirtIO 1.2,
 * section 5.14), as used by sndrv-ctrl-virtio_snd.so.  All fields are
 * little-endian, which is the native byte order on every QNX 8.0 target.
 */
#ifndef CHIME_VIRTIO_SND_H
#define CHIME_VIRTIO_SND_H

#include <stdint.h>

/* ---- virtio-mmio (legacy v1 and modern v2) ---- */
#define VMMIO_MAGIC           0x000
#define VMMIO_VERSION         0x004
#define VMMIO_DEVICE_ID       0x008
#define VMMIO_DEV_FEAT        0x010
#define VMMIO_DEV_FEAT_SEL    0x014
#define VMMIO_DRV_FEAT        0x020
#define VMMIO_DRV_FEAT_SEL    0x024
#define VMMIO_GUEST_PAGE_SIZE 0x028 /* v1 */
#define VMMIO_QUEUE_SEL       0x030
#define VMMIO_QUEUE_NUM_MAX   0x034
#define VMMIO_QUEUE_NUM       0x038
#define VMMIO_QUEUE_ALIGN     0x03c /* v1 */
#define VMMIO_QUEUE_PFN       0x040 /* v1 */
#define VMMIO_QUEUE_READY     0x044 /* v2 */
#define VMMIO_QUEUE_NOTIFY    0x050
#define VMMIO_INT_STATUS      0x060
#define VMMIO_INT_ACK         0x064
#define VMMIO_STATUS          0x070
#define VMMIO_QUEUE_DESC_LO   0x080 /* v2 */
#define VMMIO_QUEUE_DESC_HI   0x084
#define VMMIO_QUEUE_AVAIL_LO  0x090
#define VMMIO_QUEUE_AVAIL_HI  0x094
#define VMMIO_QUEUE_USED_LO   0x0a0
#define VMMIO_QUEUE_USED_HI   0x0a4
#define VMMIO_CONFIG          0x100
#define VMMIO_SLOT_SIZE       0x200

#define VIRTIO_MMIO_MAGIC     0x74726976u
#define VIRTIO_ID_SOUND       25u

#define VIRTIO_ST_ACK         1u
#define VIRTIO_ST_DRIVER      2u
#define VIRTIO_ST_DRIVER_OK   4u
#define VIRTIO_ST_FEATURES_OK 8u
#define VIRTIO_ST_FAILED      128u

#define VRING_DESC_F_NEXT     1u
#define VRING_DESC_F_WRITE    2u

struct vring_desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vring_used_elem { uint32_t id; uint32_t len; };

/* ---- virtio-snd ---- */
enum { VSND_Q_CONTROL = 0, VSND_Q_EVENT = 1, VSND_Q_TX = 2, VSND_Q_RX = 3, VSND_NQ = 4 };

struct virtio_snd_config { uint32_t jacks, streams, chmaps; };

#define VIRTIO_SND_R_JACK_INFO      0x0001
#define VIRTIO_SND_R_PCM_INFO       0x0100
#define VIRTIO_SND_R_PCM_SET_PARAMS 0x0101
#define VIRTIO_SND_R_PCM_PREPARE    0x0102
#define VIRTIO_SND_R_PCM_RELEASE    0x0103
#define VIRTIO_SND_R_PCM_START      0x0104
#define VIRTIO_SND_R_PCM_STOP       0x0105
#define VIRTIO_SND_EVT_PCM_PERIOD_ELAPSED 0x1100
#define VIRTIO_SND_EVT_PCM_XRUN           0x1101
#define VIRTIO_SND_S_OK             0x8000

#define VIRTIO_SND_D_OUTPUT 0
#define VIRTIO_SND_D_INPUT  1

/* formats (bit numbers in virtio_snd_pcm_info.formats) */
#define VIRTIO_SND_PCM_FMT_S8   3
#define VIRTIO_SND_PCM_FMT_U8   4
#define VIRTIO_SND_PCM_FMT_S16  5
#define VIRTIO_SND_PCM_FMT_S32  17
/* rates (bit numbers in virtio_snd_pcm_info.rates) */
#define VIRTIO_SND_PCM_RATE_COUNT 14
static const uint32_t virtio_snd_rate_hz[VIRTIO_SND_PCM_RATE_COUNT] = {
    5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000,
    64000, 88200, 96000, 176400, 192000, 384000
};

struct virtio_snd_hdr { uint32_t code; };
struct virtio_snd_query_info { uint32_t code, start_id, count, size; };
struct virtio_snd_pcm_info {
    uint32_t hda_fn_nid, features;
    uint64_t formats, rates;
    uint8_t  direction, channels_min, channels_max, padding[5];
};
struct virtio_snd_pcm_hdr { uint32_t code, stream_id; };
struct virtio_snd_pcm_set_params {
    uint32_t code, stream_id, buffer_bytes, period_bytes, features;
    uint8_t  channels, format, rate, padding;
};
struct virtio_snd_pcm_xfer { uint32_t stream_id; };
struct virtio_snd_pcm_status { uint32_t status, latency_bytes; };
struct virtio_snd_event { uint32_t code, data; };

#endif
