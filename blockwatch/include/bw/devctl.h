/* SPDX-License-Identifier: Apache-2.0
 *
 * devctl.h: the devctl() protocol of the /dev/blockwatch resource manager,
 * shared by the daemon and its clients (bwctl).  QNX only.
 */
#ifndef BW_DEVCTL_H
#define BW_DEVCTL_H

#include <stdint.h>
#include <devctl.h>
#include <sys/neutrino.h>

struct bw_stats {
    uint64_t samples;
    uint64_t alerts_total;
    uint64_t t_ns;
    uint32_t procs, threads, blocked, deadlocked;
    uint32_t findings, confirmed;
    uint32_t period_ms;
    uint32_t last_collect_us;  /* how long the last sample took */
};

#define BW_DCMD_BASE 0x42

/* Register a sigevent (normally a pulse, registered with MsgRegisterEvent()
 * against the fd first).  The daemon delivers it with MsgDeliverEvent()
 * whenever a finding becomes confirmed: an upward notification that never
 * blocks the server, exactly as the send hierarchy prescribes. */
#define DCMD_BLOCKWATCH_SUBSCRIBE  __DIOT(_DCMD_MISC, BW_DCMD_BASE + 0, struct sigevent)
#define DCMD_BLOCKWATCH_STATS      __DIOF(_DCMD_MISC, BW_DCMD_BASE + 1, struct bw_stats)
#define DCMD_BLOCKWATCH_SET_PERIOD __DIOT(_DCMD_MISC, BW_DCMD_BASE + 2, uint32_t)

#define BW_ALERT_PULSE_CODE (_PULSE_CODE_MINAVAIL + 7)

#endif
