/* SPDX-License-Identifier: Apache-2.0 */
#include "bw/model.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_state_names[BW_ST_COUNT] = {
    [BW_ST_UNKNOWN] = "UNKNOWN",       [BW_ST_DEAD] = "DEAD",
    [BW_ST_RUNNING] = "RUNNING",       [BW_ST_READY] = "READY",
    [BW_ST_STOPPED] = "STOPPED",       [BW_ST_SEND] = "SEND",
    [BW_ST_RECEIVE] = "RECEIVE",       [BW_ST_REPLY] = "REPLY",
    [BW_ST_STACK] = "STACK",           [BW_ST_WAITTHREAD] = "WAITTHREAD",
    [BW_ST_WAITPAGE] = "WAITPAGE",     [BW_ST_SIGSUSPEND] = "SIGSUSPEND",
    [BW_ST_SIGWAITINFO] = "SIGWAITINFO", [BW_ST_NANOSLEEP] = "NANOSLEEP",
    [BW_ST_MUTEX] = "MUTEX",           [BW_ST_CONDVAR] = "CONDVAR",
    [BW_ST_JOIN] = "JOIN",             [BW_ST_INTR] = "INTR",
    [BW_ST_SEM] = "SEM",               [BW_ST_WAITCTX] = "WAITCTX",
    [BW_ST_NET_SEND] = "NET_SEND",     [BW_ST_NET_REPLY] = "NET_REPLY",
    [BW_ST_MQ_SEND] = "MQ_SEND",       [BW_ST_MQ_RECEIVE] = "MQ_RECEIVE",
    [BW_ST_RWLOCK_READ] = "RWLOCK_READ", [BW_ST_RWLOCK_WRITE] = "RWLOCK_WRITE",
    [BW_ST_BARRIER] = "BARRIER",
};

const char *bw_state_name(bw_state s)
{
    if ((unsigned)s >= BW_ST_COUNT || !k_state_names[s]) return "UNKNOWN";
    return k_state_names[s];
}

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
    return *a == *b;
}

bw_state bw_state_parse(const char *s)
{
    if (!s) return BW_ST_UNKNOWN;
    for (int i = 0; i < BW_ST_COUNT; i++)
        if (k_state_names[i] && ieq(s, k_state_names[i])) return (bw_state)i;
    return BW_ST_UNKNOWN;
}

void bw_snapshot_init(bw_snapshot *s) { memset(s, 0, sizeof *s); }

void bw_snapshot_free(bw_snapshot *s)
{
    free(s->procs);
    free(s->threads);
    memset(s, 0, sizeof *s);
}

void bw_snapshot_clear(bw_snapshot *s)
{
    s->nprocs = s->nthreads = 0;
    s->t_ns = 0;
    s->sorted = 0;
}

static int grow(void **p, size_t *cap, size_t need, size_t elem)
{
    if (need <= *cap) return 0;
    size_t nc = *cap ? *cap : 16;
    while (nc < need) nc *= 2;
    void *np = realloc(*p, nc * elem);
    if (!np) return -1;
    *p = np;
    *cap = nc;
    return 0;
}

static void set_basename(char *dst, const char *path)
{
    const char *b = path ? strrchr(path, '/') : NULL;
    b = b ? b + 1 : (path ? path : "");
    if (!*b && path) b = path;
    strncpy(dst, b, BW_NAME_MAX - 1);
    dst[BW_NAME_MAX - 1] = '\0';
}

bw_proc *bw_snapshot_add_proc(bw_snapshot *s, int32_t pid, const char *name)
{
    for (size_t i = 0; i < s->nprocs; i++) {
        if (s->procs[i].pid == pid) {
            if (name) set_basename(s->procs[i].name, name);
            return &s->procs[i];
        }
    }
    if (grow((void **)&s->procs, &s->cap_procs, s->nprocs + 1, sizeof *s->procs)) return NULL;
    bw_proc *p = &s->procs[s->nprocs++];
    memset(p, 0, sizeof *p);
    p->pid = pid;
    set_basename(p->name, name ? name : "?");
    s->sorted = 0;
    return p;
}

bw_thread *bw_snapshot_add_thread(bw_snapshot *s)
{
    if (grow((void **)&s->threads, &s->cap_threads, s->nthreads + 1, sizeof *s->threads))
        return NULL;
    bw_thread *t = &s->threads[s->nthreads++];
    memset(t, 0, sizeof *t);
    t->last_chid = -1;
    t->last_cpu = -1;
    s->sorted = 0;
    return t;
}

int bw_snapshot_copy(bw_snapshot *dst, const bw_snapshot *src)
{
    if (grow((void **)&dst->procs, &dst->cap_procs, src->nprocs, sizeof *src->procs)) return -1;
    if (grow((void **)&dst->threads, &dst->cap_threads, src->nthreads, sizeof *src->threads))
        return -1;
    if (src->nprocs) memcpy(dst->procs, src->procs, src->nprocs * sizeof *src->procs);
    if (src->nthreads) memcpy(dst->threads, src->threads, src->nthreads * sizeof *src->threads);
    dst->nprocs = src->nprocs;
    dst->nthreads = src->nthreads;
    dst->t_ns = src->t_ns;
    dst->sorted = src->sorted;
    return 0;
}

static int cmp_proc(const void *a, const void *b)
{
    const bw_proc *x = a, *y = b;
    return (x->pid > y->pid) - (x->pid < y->pid);
}

static int cmp_thread(const void *a, const void *b)
{
    const bw_thread *x = a, *y = b;
    if (x->pid != y->pid) return (x->pid > y->pid) - (x->pid < y->pid);
    return (x->tid > y->tid) - (x->tid < y->tid);
}

void bw_snapshot_sort(bw_snapshot *s)
{
    if (s->nprocs) qsort(s->procs, s->nprocs, sizeof *s->procs, cmp_proc);
    if (s->nthreads) qsort(s->threads, s->nthreads, sizeof *s->threads, cmp_thread);
    s->sorted = 1;
    /* Make sure every thread's process exists, so names resolve. */
    for (size_t i = 0; i < s->nthreads; i++) {
        if (i > 0 && s->threads[i].pid == s->threads[i - 1].pid) continue;
        if (!bw_snapshot_find_proc(s, s->threads[i].pid)) {
            /* Rare (a thread whose process line is missing). Add & resort. */
            bw_snapshot_add_proc(s, s->threads[i].pid, "?");
            qsort(s->procs, s->nprocs, sizeof *s->procs, cmp_proc);
            s->sorted = 1;
        }
    }
}

const bw_proc *bw_snapshot_find_proc(const bw_snapshot *s, int32_t pid)
{
    size_t lo = 0, hi = s->nprocs;
    if (!s->sorted) {
        for (size_t i = 0; i < s->nprocs; i++)
            if (s->procs[i].pid == pid) return &s->procs[i];
        return NULL;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s->procs[mid].pid < pid) lo = mid + 1;
        else hi = mid;
    }
    return (lo < s->nprocs && s->procs[lo].pid == pid) ? &s->procs[lo] : NULL;
}

/* First index with (pid, tid) >= key. */
static size_t lower_bound(const bw_snapshot *s, int32_t pid, int32_t tid)
{
    size_t lo = 0, hi = s->nthreads;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const bw_thread *t = &s->threads[mid];
        if (t->pid < pid || (t->pid == pid && t->tid < tid)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

long bw_snapshot_find_thread(const bw_snapshot *s, int32_t pid, int32_t tid)
{
    if (!s->sorted) {
        for (size_t i = 0; i < s->nthreads; i++)
            if (s->threads[i].pid == pid && s->threads[i].tid == tid) return (long)i;
        return -1;
    }
    size_t i = lower_bound(s, pid, tid);
    if (i < s->nthreads && s->threads[i].pid == pid && s->threads[i].tid == tid) return (long)i;
    return -1;
}

size_t bw_snapshot_proc_threads(const bw_snapshot *s, int32_t pid, size_t *lo, size_t *hi)
{
    size_t a = lower_bound(s, pid, INT32_MIN);
    size_t b = a;
    while (b < s->nthreads && s->threads[b].pid == pid) b++;
    if (lo) *lo = a;
    if (hi) *hi = b;
    return b - a;
}

const char *bw_proc_name(const bw_snapshot *s, int32_t pid)
{
    const bw_proc *p = bw_snapshot_find_proc(s, pid);
    return (p && p->name[0]) ? p->name : "?";
}
