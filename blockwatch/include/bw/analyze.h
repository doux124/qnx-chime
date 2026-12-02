/* SPDX-License-Identifier: Apache-2.0
 *
 * analyze.h: wait-for graph construction and the four analyses.
 *
 *  1. DEADLOCK            proven by graph reduction over an AND/OR wait-for
 *                         graph (a SEND/REPLY waiter is freed if ANY thread of
 *                         the server process can still run; a MUTEX/JOIN
 *                         waiter only if its one owner can).
 *  2. PROBABLE_DEADLOCK   the same reduction, but following only the
 *                         "likely handler" edges (threads that last received
 *                         on the channel); catches cycles that a busy helper
 *                         thread would otherwise mask.
 *  3. INVERSION           a blocked thread whose wait chain ends at a thread
 *                         running below its effective priority.
 *  4. HIERARCHY           a cycle in the cumulative process-level send graph:
 *                         a send-hierarchy violation, i.e. a latent deadlock,
 *                         even if it has not fired yet.
 *  5. STUCK               a thread blocked on the same server or owner for
 *                         longer than a threshold.
 *
 * Findings are tracked across samples and only "confirmed" after they persist
 * for cfg.confirm_samples consecutive snapshots, because a live snapshot is
 * not atomic.
 */
#ifndef BW_ANALYZE_H
#define BW_ANALYZE_H

#include "bw/model.h"

typedef enum bw_waitkind {
    BW_WAIT_ACTIVE = 0, /* RUNNING / READY / DEAD: not waiting            */
    BW_WAIT_EXTERNAL,   /* waiting on something with no known owner        */
    BW_WAIT_TRANSIENT,  /* SEND-blocked but a server thread is receiving    */
    BW_WAIT_AND,        /* needs one specific thread (mutex owner, join)    */
    BW_WAIT_OR          /* needs any thread of the server process           */
} bw_waitkind;

typedef enum bw_edge_kind {
    BW_EDGE_SEND = 0,
    BW_EDGE_REPLY,
    BW_EDGE_MUTEX,
    BW_EDGE_JOIN
} bw_edge_kind;

const char *bw_edge_kind_name(bw_edge_kind k);
const char *bw_waitkind_name(bw_waitkind w);

typedef struct bw_edge {
    uint32_t from, to;   /* thread indices into the sorted snapshot */
    uint8_t  kind;       /* bw_edge_kind */
    uint8_t  likely;     /* 1 if `to` is the probable handler/owner */
} bw_edge;

typedef struct bw_graph {
    size_t    n;           /* number of threads */
    uint8_t  *wait;        /* bw_waitkind per thread */
    uint32_t *edge_start;  /* CSR: edges of i are [edge_start[i], edge_start[i+1]) */
    bw_edge  *edges;
    size_t    nedges, cap_edges;
    uint8_t  *deadlocked;  /* 1 if proven deadlocked */
    uint8_t  *likely_dead; /* 1 if deadlocked when following likely edges only */
} bw_graph;

typedef enum bw_finding_kind {
    BW_F_DEADLOCK = 0,
    BW_F_PROBABLE_DEADLOCK,
    BW_F_INVERSION,
    BW_F_HIERARCHY,
    BW_F_STUCK,
    BW_F_KIND_COUNT
} bw_finding_kind;

typedef enum bw_severity { BW_SEV_INFO = 0, BW_SEV_WARN, BW_SEV_CRIT } bw_severity;

const char *bw_finding_kind_name(bw_finding_kind k);
const char *bw_severity_name(bw_severity s);

#define BW_MAX_MEMBERS 16

typedef struct bw_tref { int32_t pid, tid; } bw_tref;

typedef struct bw_finding {
    bw_finding_kind kind;
    bw_severity     sev;
    uint64_t        key;        /* signature for persistence tracking */
    int             confirmed;
    int             fresh;      /* became confirmed in this update */
    unsigned        seen;       /* consecutive samples observed */
    uint64_t        first_ns;   /* start of the current streak */
    uint64_t        progress;   /* sum of members' CPU time: if it moves, they ran */
    uint64_t        last_ns;    /* INVERSION: last sample it was observed in */
    int             observed_now; /* INVERSION: seen in the current sample */
    int             alerted;    /* INVERSION: alert already raised */
    size_t          nmembers;   /* threads, in chain/cycle order */
    bw_tref         members[BW_MAX_MEMBERS];
    size_t          victims;    /* other threads blocked behind it */
    size_t          npids;      /* HIERARCHY: processes in cycle order */
    int32_t         pids[BW_MAX_MEMBERS];
    char            summary[200];
    char            detail[1400];
} bw_finding;

typedef struct bw_config {
    unsigned confirm_samples;   /* default 3 */
    uint64_t stuck_ns;          /* default 2 s */
    int      inversion_ignore_procnto; /* default 1: pid 1 is never a "low" head */
    int32_t  self_pid;          /* the monitor itself (excluded as a server) */
    unsigned inversion_confirm; /* samples (not necessarily consecutive) to confirm, default 2 */
    uint64_t inversion_hold_ns; /* keep reporting an intermittent inversion this long, default 10 s */
} bw_config;

void bw_config_defaults(bw_config *c);

typedef struct bw_sendedge {
    int32_t  from, to;          /* client pid -> server pid */
    uint64_t count;             /* samples in which it was observed */
    uint64_t first_ns, last_ns;
    int16_t  max_prio;          /* highest client priority seen */
} bw_sendedge;

typedef struct bw_track {
    int32_t  pid, tid;
    int32_t  blk_pid, blk_chid; /* or owner pid/tid for MUTEX, join tid */
    uint8_t  state;
    uint64_t since_ns;
    uint64_t sutime;            /* CPU time when the wait began: progress evidence */
} bw_track;

typedef struct bw_engine {
    bw_config    cfg;
    bw_snapshot  cur;           /* sorted copy of the last sample */
    bw_graph     graph;
    bw_finding  *findings;  size_t nfind,  cap_find;
    bw_finding  *prev;      size_t nprev,  cap_prev;
    bw_sendedge *send;      size_t nsend,  cap_send;
    bw_track    *track;     size_t ntrack, cap_track;
    bw_track    *track_tmp; size_t cap_track_tmp;
    bw_finding  *inv;       size_t ninv,   cap_inv;   /* intermittent inversions */
    uint64_t     nsamples;
    uint64_t     alerts_total;  /* findings that became confirmed, ever */
    int32_t     *levels_pid;    /* sorted pids that appear in the send graph */
    int         *levels;        /* send-hierarchy level of levels_pid[i] */
    size_t       nlevels;
} bw_engine;

void bw_engine_init(bw_engine *e, const bw_config *cfg);
void bw_engine_free(bw_engine *e);
/* Analyses one sample.  Returns the number of findings that became confirmed
 * in this update (they have .fresh set), or -1 on allocation failure. */
int  bw_engine_update(bw_engine *e, const bw_snapshot *snap);

/* Graph-only API (used by the engine and tests). */
void bw_graph_init(bw_graph *g);
void bw_graph_free(bw_graph *g);
int  bw_graph_build(bw_graph *g, const bw_snapshot *sorted_snap);
void bw_graph_reduce(bw_graph *g, int likely_only, uint8_t *out_dead);

/* Send-hierarchy level of a process (0 = top, -1 = in a cycle / unknown). */
int bw_engine_level(const bw_engine *e, int32_t pid);

#endif
