/* SPDX-License-Identifier: Apache-2.0
 * Small helpers shared by the Chime demo programs. */
#ifndef CHIME_COMMON_H
#define CHIME_COMMON_H

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHIME_RATE 48000
#define CHIME_PATH "/dev/chime"
#define VSTATE_NAME "chime-vstate"

static inline int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static inline void spin_us(long us)
{
    int64_t end = now_ns() + us * 1000LL;
    while (now_ns() < end) {
    }
}

/* Sets the calling thread's scheduling policy and priority. */
static inline void set_prio(const char *who, int policy, int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), policy, &sp);
    if (rc != 0) {
        fprintf(stderr, "%s: cannot set priority %d: %s\n", who, prio, strerror(rc));
    }
}

/* "--name=value" or "--name value" option lookup. */
static inline const char *opt_str(int argc, char **argv, const char *name)
{
    size_t n = strlen(name);
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], name, n) && argv[i][n] == '=') return argv[i] + n + 1;
        if (!strcmp(argv[i], name) && i + 1 < argc) return argv[i + 1];
    }
    return NULL;
}
static inline long opt_long(int argc, char **argv, const char *name, long def)
{
    const char *v = opt_str(argc, argv, name);
    return v ? strtol(v, NULL, 0) : def;
}
static inline int opt_flag(int argc, char **argv, const char *name)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], name)) return 1;
    }
    return 0;
}

#endif
