/* SPDX-License-Identifier: Apache-2.0
 *
 * platform_host.c: the non-QNX build.  Live collection needs the QNX kernel's
 * thread-state introspection, so on macOS/Linux only replay of .bws captures
 * is available.  This is what lets the whole analysis core be developed and
 * unit-tested on a laptop.
 */
#include "bw/platform.h"

#include <errno.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

const char *bw_platform_name(void)
{
#if defined(__APPLE__)
    return "host-macos";
#elif defined(__linux__)
    return "host-linux";
#else
    return "host";
#endif
}

int bw_live_supported(void) { return 0; }

uint64_t bw_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int32_t bw_self_pid(void) { return (int32_t)getpid(); }

int bw_live_collect(bw_snapshot *out, char *err, size_t errlen)
{
    (void)out;
    snprintf(err, errlen,
             "live collection needs a QNX 8.0 target (this is a %s build); use --replay FILE",
             bw_platform_name());
    return ENOSYS;
}

int bw_daemon_run(const bw_daemon_opts *o)
{
    (void)o;
    fprintf(stderr, "blockwatch: the /dev/blockwatch resource manager runs on QNX 8.0 only "
                    "(this is a %s build)\n",
            bw_platform_name());
    return ENOSYS;
}
