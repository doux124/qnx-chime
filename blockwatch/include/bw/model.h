/*
 * Blockwatch - live wait-for graph analysis for QNX 8.0 message passing.
 * SPDX-License-Identifier: Apache-2.0
 *
 * model.h: an OS-independent snapshot of every thread's scheduling and
 * blocking state.  On QNX it is filled from libintrospection
 * (src/platform/qnx/collect_qnx.c); on any host it can be loaded from a
 * recorded or hand-written scenario file (src/core/scenario.c).
 */
#ifndef BW_MODEL_H
#define BW_MODEL_H

#include <stddef.h>
#include <stdint.h>

#define BW_NAME_MAX 48

/* Mirrors the STATE_* values of <sys/states.h>, plus the newer 8.0 states
 * that pidin documents.  The QNX layer maps kernel values onto these. */
typedef enum bw_state {
    BW_ST_UNKNOWN = 0,
    BW_ST_DEAD,
    BW_ST_RUNNING,
    BW_ST_READY,
    BW_ST_STOPPED,
    BW_ST_SEND,
    BW_ST_RECEIVE,
    BW_ST_REPLY,
    BW_ST_STACK,
    BW_ST_WAITTHREAD,
    BW_ST_WAITPAGE,
    BW_ST_SIGSUSPEND,
    BW_ST_SIGWAITINFO,
    BW_ST_NANOSLEEP,
    BW_ST_MUTEX,
    BW_ST_CONDVAR,
    BW_ST_JOIN,
    BW_ST_INTR,
    BW_ST_SEM,
    BW_ST_WAITCTX,
    BW_ST_NET_SEND,
    BW_ST_NET_REPLY,
    BW_ST_MQ_SEND,
    BW_ST_MQ_RECEIVE,
    BW_ST_RWLOCK_READ,
    BW_ST_RWLOCK_WRITE,
    BW_ST_BARRIER,
    BW_ST_COUNT
} bw_state;

const char *bw_state_name(bw_state s);
/* Case-insensitive; returns BW_ST_UNKNOWN for unrecognised text. */
bw_state bw_state_parse(const char *s);

typedef struct bw_thread {
    int32_t  pid;
    int32_t  tid;
    char     name[BW_NAME_MAX]; /* thread name, may be empty */
    int16_t  prio;              /* effective priority (possibly boosted) */
    int16_t  real_prio;         /* base priority */
    int8_t   policy;            /* 1 FIFO, 2 RR, 3 OTHER, 4 SPORADIC, 0 unknown */
    int16_t  last_cpu;
    bw_state state;

    /* Blocking details; which fields are valid depends on state. */
    int32_t  blk_pid;    /* SEND/REPLY: server pid */
    int32_t  blk_chid;   /* SEND/REPLY: server chid; RECEIVE: own chid */
    int32_t  blk_coid;   /* SEND/REPLY: client side connection id */
    int32_t  blk_scoid;  /* SEND/REPLY: server connection id */
    uint64_t blk_addr;   /* MUTEX/CONDVAR/SEM/...: sync object address */
    int32_t  owner_pid;  /* MUTEX: owning process (0 = unknown) */
    int32_t  owner_tid;  /* MUTEX: owning thread  (0 = unknown) */
    int32_t  join_tid;   /* JOIN: thread being joined */
    int32_t  last_chid;  /* channel this thread last received on, -1 unknown */
    uint64_t sutime_ns;  /* CPU time consumed */
} bw_thread;

typedef struct bw_proc {
    int32_t pid;
    int32_t ppid;
    char    name[BW_NAME_MAX]; /* basename of the executable */
} bw_proc;

typedef struct bw_snapshot {
    uint64_t   t_ns;            /* monotonic time the sample was taken */
    bw_proc   *procs;
    size_t     nprocs, cap_procs;
    bw_thread *threads;
    size_t     nthreads, cap_threads;
    int        sorted;          /* set by bw_snapshot_sort() */
} bw_snapshot;

void bw_snapshot_init(bw_snapshot *s);
void bw_snapshot_free(bw_snapshot *s);
void bw_snapshot_clear(bw_snapshot *s);
/* Adds or updates the process; name may be a full path (basename kept). */
bw_proc *bw_snapshot_add_proc(bw_snapshot *s, int32_t pid, const char *name);
/* Returns a zeroed thread with last_chid = -1, or NULL on OOM. */
bw_thread *bw_snapshot_add_thread(bw_snapshot *s);
int  bw_snapshot_copy(bw_snapshot *dst, const bw_snapshot *src);
/* Sorts processes by pid and threads by (pid, tid). Required before lookups. */
void bw_snapshot_sort(bw_snapshot *s);
const bw_proc *bw_snapshot_find_proc(const bw_snapshot *s, int32_t pid);
long bw_snapshot_find_thread(const bw_snapshot *s, int32_t pid, int32_t tid);
/* Range [*lo, *hi) of the threads that belong to pid; returns count. */
size_t bw_snapshot_proc_threads(const bw_snapshot *s, int32_t pid, size_t *lo, size_t *hi);
const char *bw_proc_name(const bw_snapshot *s, int32_t pid);

#endif /* BW_MODEL_H */
