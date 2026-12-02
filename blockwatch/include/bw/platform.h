/* SPDX-License-Identifier: Apache-2.0
 *
 * platform.h: the thin OS layer.  Everything QNX-specific lives behind these
 * calls (src/platform/qnx/); the host build (src/platform/host/) reports
 * "not supported" so the portable core and replay mode still work.
 */
#ifndef BW_PLATFORM_H
#define BW_PLATFORM_H

#include <stdint.h>
#include <stddef.h>
#include "bw/model.h"
#include "bw/analyze.h"
#include "bw/emit.h"

const char *bw_platform_name(void);
int         bw_live_supported(void);
uint64_t    bw_now_ns(void);
int32_t     bw_self_pid(void);

/* Fills *out with every thread on the running system.  Returns 0 or an errno
 * value, with a message in err. */
int bw_live_collect(bw_snapshot *out, char *err, size_t errlen);

typedef struct bw_daemon_opts {
    const char *mountpoint;   /* default "/dev/blockwatch" */
    unsigned    period_ms;    /* sampling period, default 250 */
    int         priority;     /* sampling thread priority, default 10 */
    const char *record_path;  /* optional .bws capture file */
    bw_config   cfg;
    int         verbose;
} bw_daemon_opts;

/* Runs the resource manager until terminated.  QNX only. */
int bw_daemon_run(const bw_daemon_opts *o);

#endif
