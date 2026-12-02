/* SPDX-License-Identifier: Apache-2.0
 *
 * analyze.c: wait-for graph, deadlock proof by graph reduction, priority
 * inversion chains, send-hierarchy cycles and stuck clients.
 *
 * Why this works on QNX: nearly every blocking IPC primitive is a kernel
 * object whose waiter is recorded in debug_thread_t.blocked: for SEND and
 * REPLY the kernel records the server pid/chid, for MUTEX the sync object,
 * for JOIN the tid.  A wait-for graph built from those records is exact up to
 * the (non-atomic) sampling, which the persistence tracker compensates for.
 */
#include "bw/analyze.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ names */

const char *bw_edge_kind_name(bw_edge_kind k)
{
    switch (k) {
    case BW_EDGE_SEND: return "SEND";
    case BW_EDGE_REPLY: return "REPLY";
    case BW_EDGE_MUTEX: return "MUTEX";
    case BW_EDGE_JOIN: return "JOIN";
    }
    return "?";
}

const char *bw_waitkind_name(bw_waitkind w)
{
    switch (w) {
    case BW_WAIT_ACTIVE: return "active";
    case BW_WAIT_EXTERNAL: return "external";
    case BW_WAIT_TRANSIENT: return "transient";
    case BW_WAIT_AND: return "and";
    case BW_WAIT_OR: return "or";
    }
    return "?";
}

const char *bw_finding_kind_name(bw_finding_kind k)
{
    switch (k) {
    case BW_F_DEADLOCK: return "DEADLOCK";
    case BW_F_PROBABLE_DEADLOCK: return "PROBABLE_DEADLOCK";
    case BW_F_INVERSION: return "PRIORITY_INVERSION";
    case BW_F_HIERARCHY: return "SEND_HIERARCHY_VIOLATION";
    case BW_F_STUCK: return "STUCK";
    default: return "?";
    }
}

const char *bw_severity_name(bw_severity s)
{
    switch (s) {
    case BW_SEV_INFO: return "INFO";
    case BW_SEV_WARN: return "WARN";
    case BW_SEV_CRIT: return "CRIT";
    }
    return "?";
}

void bw_config_defaults(bw_config *c)
{
    c->confirm_samples = 3;
    c->stuck_ns = 2000000000ull;
    c->inversion_ignore_procnto = 1;
    c->self_pid = 0;
    c->inversion_confirm = 2;
    c->inversion_hold_ns = 10000000000ull;
}

/* ------------------------------------------------------------------ utils */

static uint64_t fnv_init(void) { return 1469598103934665603ull; }

static uint64_t fnv_add(uint64_t h, int64_t v)
{
    for (int i = 0; i < 8; i++) {
        h ^= (uint64_t)((v >> (i * 8)) & 0xff);
        h *= 1099511628211ull;
    }
    return h;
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

/* "arm_ctl(8209)/2" or "arm_ctl(8209)/2[ctl-loop]" */
static void tname(const bw_snapshot *s, const bw_thread *t, char *out, size_t n)
{
    if (t->name[0])
        snprintf(out, n, "%s(%d)/%d[%s]", bw_proc_name(s, t->pid), t->pid, t->tid, t->name);
    else
        snprintf(out, n, "%s(%d)/%d", bw_proc_name(s, t->pid), t->pid, t->tid);
}

static void appendf(char *dst, size_t cap, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
static void appendf(char *dst, size_t cap, const char *fmt, ...)
{
    size_t len = strlen(dst);
    if (len + 1 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dst + len, cap - len, fmt, ap);
    va_end(ap);
}

/* What a thread is waiting on, in words. */
static void describe_wait(const bw_snapshot *s, const bw_thread *t, char *out, size_t n)
{
    switch (t->state) {
    case BW_ST_SEND:
        snprintf(out, n, "SEND-blocked on %s(%d) chid %d (waiting for the server to MsgReceive)",
                 bw_proc_name(s, t->blk_pid), t->blk_pid, t->blk_chid);
        break;
    case BW_ST_REPLY:
        snprintf(out, n, "REPLY-blocked on %s(%d) chid %d (waiting for MsgReply)",
                 bw_proc_name(s, t->blk_pid), t->blk_pid, t->blk_chid);
        break;
    case BW_ST_MUTEX:
        if (t->owner_tid)
            snprintf(out, n, "MUTEX-blocked on 0x%" PRIx64 " owned by %s(%d)/%d", t->blk_addr,
                     bw_proc_name(s, t->owner_pid ? t->owner_pid : t->pid),
                     t->owner_pid ? t->owner_pid : t->pid, t->owner_tid);
        else
            snprintf(out, n, "MUTEX-blocked on 0x%" PRIx64 " (owner unknown)", t->blk_addr);
        break;
    case BW_ST_JOIN:
        snprintf(out, n, "JOIN-blocked on thread %d", t->join_tid);
        break;
    default:
        snprintf(out, n, "%s", bw_state_name(t->state));
    }
}

/* ------------------------------------------------------------------ graph */

void bw_graph_init(bw_graph *g) { memset(g, 0, sizeof *g); }

void bw_graph_free(bw_graph *g)
{
    free(g->wait);
    free(g->edge_start);
    free(g->edges);
    free(g->deadlocked);
    free(g->likely_dead);
    memset(g, 0, sizeof *g);
}

static int add_edge(bw_graph *g, size_t from, size_t to, bw_edge_kind k, int likely)
{
    if (grow((void **)&g->edges, &g->cap_edges, g->nedges + 1, sizeof *g->edges)) return -1;
    bw_edge *e = &g->edges[g->nedges++];
    e->from = (uint32_t)from;
    e->to = (uint32_t)to;
    e->kind = (uint8_t)k;
    e->likely = (uint8_t)(likely != 0);
    return 0;
}

static int resize_nodes(bw_graph *g, size_t n)
{
    size_t m = n ? n : 1;
    uint8_t *w = realloc(g->wait, m);
    if (!w) return -1;
    g->wait = w;
    uint32_t *es = realloc(g->edge_start, (m + 1) * sizeof *es);
    if (!es) return -1;
    g->edge_start = es;
    uint8_t *d = realloc(g->deadlocked, m);
    if (!d) return -1;
    g->deadlocked = d;
    uint8_t *l = realloc(g->likely_dead, m);
    if (!l) return -1;
    g->likely_dead = l;
    g->n = n;
    return 0;
}

static int is_handler_candidate(const bw_thread *srv, int32_t chid)
{
    return srv->last_chid >= 0 && srv->last_chid == chid && srv->state != BW_ST_RECEIVE;
}

int bw_graph_build(bw_graph *g, const bw_snapshot *s)
{
    size_t n = s->nthreads;
    if (resize_nodes(g, n)) return -1;
    g->nedges = 0;

    for (size_t i = 0; i < n; i++) {
        const bw_thread *t = &s->threads[i];
        g->edge_start[i] = (uint32_t)g->nedges;
        bw_waitkind w = BW_WAIT_EXTERNAL;

        switch (t->state) {
        case BW_ST_RUNNING:
        case BW_ST_READY:
        case BW_ST_DEAD:
            w = BW_WAIT_ACTIVE;
            break;

        case BW_ST_SEND:
        case BW_ST_REPLY: {
            size_t lo = 0, hi = 0;
            size_t cnt = t->blk_pid > 0 ? bw_snapshot_proc_threads(s, t->blk_pid, &lo, &hi) : 0;
            if (cnt == 0) { /* server gone, or on another node */
                w = BW_WAIT_EXTERNAL;
                break;
            }
            if (t->state == BW_ST_SEND) {
                int receiving = 0;
                for (size_t j = lo; j < hi; j++) {
                    const bw_thread *u = &s->threads[j];
                    if (u->state == BW_ST_RECEIVE && (t->blk_chid <= 0 || u->blk_chid == t->blk_chid))
                        receiving = 1;
                }
                if (receiving) { /* the snapshot caught the hand-off */
                    w = BW_WAIT_TRANSIENT;
                    break;
                }
            }
            bw_edge_kind k = t->state == BW_ST_SEND ? BW_EDGE_SEND : BW_EDGE_REPLY;
            size_t others = 0, nlikely = 0;
            for (size_t j = lo; j < hi; j++) {
                if (j == i) continue;
                others++;
                if (is_handler_candidate(&s->threads[j], t->blk_chid)) nlikely++;
            }
            if (others == 0) {
                /* Sending to its own process with no other thread to serve:
                 * nothing can ever receive or reply. */
                if (add_edge(g, i, i, k, 1)) return -1;
                w = BW_WAIT_AND;
                break;
            }
            for (size_t j = lo; j < hi; j++) {
                if (j == i) continue;
                int likely = nlikely ? is_handler_candidate(&s->threads[j], t->blk_chid)
                                     : (others == 1);
                if (add_edge(g, i, j, k, likely)) return -1;
            }
            w = BW_WAIT_OR;
            break;
        }

        case BW_ST_MUTEX:
            if (t->owner_tid > 0) {
                int32_t op = t->owner_pid > 0 ? t->owner_pid : t->pid;
                long j = bw_snapshot_find_thread(s, op, t->owner_tid);
                if (j >= 0) {
                    if (add_edge(g, i, (size_t)j, BW_EDGE_MUTEX, 1)) return -1;
                    w = BW_WAIT_AND;
                }
            }
            break;

        case BW_ST_JOIN: {
            long j = bw_snapshot_find_thread(s, t->pid, t->join_tid);
            if (j >= 0 && s->threads[j].state != BW_ST_DEAD) {
                if (add_edge(g, i, (size_t)j, BW_EDGE_JOIN, 1)) return -1;
                w = BW_WAIT_AND;
            } else {
                w = BW_WAIT_ACTIVE; /* joining a finished thread returns at once */
            }
            break;
        }

        default:
            w = BW_WAIT_EXTERNAL;
        }
        g->wait[i] = (uint8_t)w;
    }
    g->edge_start[n] = (uint32_t)g->nedges;
    bw_graph_reduce(g, 0, g->deadlocked);
    bw_graph_reduce(g, 1, g->likely_dead);
    return 0;
}

/* Graph reduction.  A thread is "free" if it is running, waits on an event
 * we cannot attribute, or (recursively) waits on a free thread: for AND waits
 * its single target, for OR waits any target.  Whatever is left can never
 * run again: deadlocked. */
void bw_graph_reduce(bw_graph *g, int likely_only, uint8_t *out_dead)
{
    size_t n = g->n;
    uint8_t *fr = out_dead; /* compute "free" in place, invert at the end */
    for (size_t i = 0; i < n; i++) {
        bw_waitkind w = (bw_waitkind)g->wait[i];
        fr[i] = (w == BW_WAIT_ACTIVE || w == BW_WAIT_EXTERNAL || w == BW_WAIT_TRANSIENT);
        if (!fr[i] && likely_only && w == BW_WAIT_OR) {
            int any_likely = 0;
            for (uint32_t e = g->edge_start[i]; e < g->edge_start[i + 1]; e++)
                if (g->edges[e].likely) any_likely = 1;
            if (!any_likely) fr[i] = 1; /* no idea who handles it: assume progress */
        }
    }
    int changed = 1;
    while (changed) {
        changed = 0;
        for (size_t i = 0; i < n; i++) {
            if (fr[i]) continue;
            int f = 0;
            for (uint32_t e = g->edge_start[i]; e < g->edge_start[i + 1]; e++) {
                const bw_edge *ed = &g->edges[e];
                if (likely_only && g->wait[i] == BW_WAIT_OR && !ed->likely) continue;
                if (fr[ed->to]) {
                    f = 1;
                    break;
                }
            }
            if (f) {
                fr[i] = 1;
                changed = 1;
            }
        }
    }
    for (size_t i = 0; i < n; i++) fr[i] = !fr[i];
}

/* ------------------------------------------------- Tarjan SCC (iterative) */

typedef struct scc_ctx {
    size_t   n;
    int32_t *index, *low, *comp;
    uint32_t *stack;   size_t sp;
    uint8_t  *onstack;
    uint32_t *cs_node; uint32_t *cs_edge; size_t csp; /* call stack */
    int32_t  next_index, ncomp;
} scc_ctx;

/* Generic adjacency: successors of v are succ(v, k) for k in [0, deg(v)). */
typedef struct adj {
    const uint32_t *start; /* CSR */
    const uint32_t *to;
} adj;

static void scc_free(scc_ctx *c)
{
    free(c->index); free(c->low); free(c->comp); free(c->stack); free(c->onstack);
    free(c->cs_node); free(c->cs_edge);
    memset(c, 0, sizeof *c);
}

static int scc_run(scc_ctx *c, size_t n, const adj *a, const uint8_t *mask)
{
    memset(c, 0, sizeof *c);
    size_t m = n ? n : 1;
    c->n = n;
    c->index = malloc(m * sizeof *c->index);
    c->low = malloc(m * sizeof *c->low);
    c->comp = malloc(m * sizeof *c->comp);
    c->stack = malloc(m * sizeof *c->stack);
    c->onstack = calloc(m, 1);
    c->cs_node = malloc(m * sizeof *c->cs_node);
    c->cs_edge = malloc(m * sizeof *c->cs_edge);
    if (!c->index || !c->low || !c->comp || !c->stack || !c->onstack || !c->cs_node || !c->cs_edge)
        return -1;
    for (size_t i = 0; i < n; i++) {
        c->index[i] = -1;
        c->comp[i] = -1;
    }
    for (size_t root = 0; root < n; root++) {
        if (c->index[root] >= 0 || (mask && !mask[root])) continue;
        c->csp = 0;
        c->cs_node[c->csp] = (uint32_t)root;
        c->cs_edge[c->csp] = a->start[root];
        c->csp++;
        c->index[root] = c->low[root] = c->next_index++;
        c->stack[c->sp++] = (uint32_t)root;
        c->onstack[root] = 1;
        while (c->csp) {
            uint32_t v = c->cs_node[c->csp - 1];
            uint32_t e = c->cs_edge[c->csp - 1];
            if (e < a->start[v + 1]) {
                c->cs_edge[c->csp - 1] = e + 1;
                uint32_t w = a->to[e];
                if (mask && !mask[w]) continue;
                if (c->index[w] < 0) {
                    c->index[w] = c->low[w] = c->next_index++;
                    c->stack[c->sp++] = w;
                    c->onstack[w] = 1;
                    c->cs_node[c->csp] = w;
                    c->cs_edge[c->csp] = a->start[w];
                    c->csp++;
                } else if (c->onstack[w] && c->index[w] < c->low[v]) {
                    c->low[v] = c->index[w];
                }
            } else {
                if (c->low[v] == c->index[v]) {
                    uint32_t w;
                    do {
                        w = c->stack[--c->sp];
                        c->onstack[w] = 0;
                        c->comp[w] = c->ncomp;
                    } while (w != v);
                    c->ncomp++;
                }
                c->csp--;
                if (c->csp) {
                    uint32_t u = c->cs_node[c->csp - 1];
                    if (c->low[v] < c->low[u]) c->low[u] = c->low[v];
                }
            }
        }
    }
    return 0;
}

/* Shortest cycle through `start` inside component `comp`, as a node list. */
static size_t find_cycle(const adj *a, const int32_t *comp, size_t n, uint32_t start,
                         uint32_t *out, size_t outmax)
{
    if (n == 0) return 0;
    int32_t *parent = malloc(n * sizeof *parent);
    uint32_t *queue = malloc(n * sizeof *queue);
    if (!parent || !queue) {
        free(parent);
        free(queue);
        out[0] = start;
        return 1;
    }
    for (size_t i = 0; i < n; i++) parent[i] = -2;
    size_t qh = 0, qt = 0;
    int32_t c = comp[start];
    long hit = -1;
    for (uint32_t e = a->start[start]; e < a->start[start + 1]; e++) {
        uint32_t w = a->to[e];
        if (comp[w] != c) continue;
        if (w == start) { /* self-loop */
            hit = start;
            parent[start] = (int32_t)start;
            break;
        }
        if (parent[w] == -2) {
            parent[w] = (int32_t)start;
            queue[qt++] = w;
        }
    }
    while (hit < 0 && qh < qt) {
        uint32_t v = queue[qh++];
        for (uint32_t e = a->start[v]; e < a->start[v + 1]; e++) {
            uint32_t w = a->to[e];
            if (comp[w] != c) continue;
            if (w == start) {
                hit = v;
                break;
            }
            if (parent[w] == -2) {
                parent[w] = (int32_t)v;
                queue[qt++] = w;
            }
        }
    }
    size_t len = 0;
    if (hit < 0) {
        out[0] = start;
        len = 1;
    } else if ((uint32_t)hit == start && parent[start] == (int32_t)start) {
        out[0] = start;
        len = 1;
    } else {
        /* walk back from hit to start, then reverse */
        uint32_t tmp[BW_MAX_MEMBERS];
        size_t k = 0;
        long v = hit;
        while (v != (long)start && k < BW_MAX_MEMBERS - 1) {
            tmp[k++] = (uint32_t)v;
            v = parent[v];
        }
        out[len++] = start;
        while (k > 0 && len < outmax) out[len++] = tmp[--k];
    }
    free(parent);
    free(queue);
    return len;
}

/* ------------------------------------------------------------ the engine */

void bw_engine_init(bw_engine *e, const bw_config *cfg)
{
    memset(e, 0, sizeof *e);
    if (cfg) e->cfg = *cfg;
    else bw_config_defaults(&e->cfg);
    if (e->cfg.confirm_samples == 0) e->cfg.confirm_samples = 1;
    if (e->cfg.inversion_confirm == 0) e->cfg.inversion_confirm = 1;
    if (e->cfg.inversion_hold_ns == 0) e->cfg.inversion_hold_ns = 10000000000ull;
    bw_snapshot_init(&e->cur);
    bw_graph_init(&e->graph);
}

void bw_engine_free(bw_engine *e)
{
    bw_snapshot_free(&e->cur);
    bw_graph_free(&e->graph);
    free(e->findings);
    free(e->prev);
    free(e->send);
    free(e->track);
    free(e->track_tmp);
    free(e->inv);
    free(e->levels_pid);
    free(e->levels);
    memset(e, 0, sizeof *e);
}

static bw_finding *new_finding(bw_engine *e, bw_finding_kind k, bw_severity sev)
{
    if (grow((void **)&e->findings, &e->cap_find, e->nfind + 1, sizeof *e->findings)) return NULL;
    bw_finding *f = &e->findings[e->nfind++];
    memset(f, 0, sizeof *f);
    f->kind = k;
    f->sev = sev;
    return f;
}

static int edge_between(const bw_graph *g, uint32_t from, uint32_t to, int likely_only)
{
    for (uint32_t x = g->edge_start[from]; x < g->edge_start[from + 1]; x++) {
        const bw_edge *ed = &g->edges[x];
        if (ed->to == to && (!likely_only || ed->likely || g->wait[from] != BW_WAIT_OR))
            return ed->kind;
    }
    return -1;
}

static void cycle_text(bw_engine *e, bw_finding *f, const uint32_t *cyc, size_t len, int likely_only)
{
    const bw_snapshot *s = &e->cur;
    const bw_graph *g = &e->graph;
    int has_msg = 0, has_mutex = 0, has_join = 0;
    int32_t pids[BW_MAX_MEMBERS] = {0};
    size_t npid = 0;

    for (size_t k = 0; k < len; k++) {
        uint32_t a = cyc[k], b = cyc[(k + 1) % len];
        int kind = edge_between(g, a, b, likely_only);
        if (kind == BW_EDGE_SEND || kind == BW_EDGE_REPLY) has_msg = 1;
        if (kind == BW_EDGE_MUTEX) has_mutex = 1;
        if (kind == BW_EDGE_JOIN) has_join = 1;
        int seen = 0;
        for (size_t q = 0; q < npid; q++)
            if (pids[q] == s->threads[a].pid) seen = 1;
        if (!seen && npid < BW_MAX_MEMBERS) pids[npid++] = s->threads[a].pid;
    }

    const char *what, *fix;
    if (has_msg && !has_mutex && !has_join && npid >= 2) {
        what = "send-hierarchy violation";
        fix = "Messages must flow one way down a send hierarchy. Replace the upward MsgSend() "
              "with a non-blocking notification: MsgDeliverEvent() of a pulse the client "
              "registered (SIGEV_PULSE), or MsgSendPulse().";
    } else if (has_msg && !has_mutex && !has_join) {
        what = "process sends to its own channel with no free receiver";
        fix = "A thread cannot wait for a reply that only it (or an equally blocked sibling) "
              "could send. Add a dedicated receive thread or handle the request inline.";
    } else if (has_mutex && !has_msg && !has_join) {
        what = len == 1 ? "thread re-locks a mutex it already owns" : "lock-order inversion (AB-BA)";
        fix = len == 1 ? "Use a recursive mutex (PTHREAD_MUTEX_RECURSIVE) or restructure so the "
                         "lock is taken once."
                       : "Acquire mutexes in one global order everywhere, or use "
                         "pthread_mutex_timedlock() and back off.";
    } else if (has_mutex && has_msg) {
        what = "mutex held across MsgSend()";
        fix = "Never hold a mutex while blocked in MsgSend(): the server (or whoever it waits "
              "on) needs that lock. Release it before sending, or copy the data out first.";
    } else {
        what = "join cycle";
        fix = "Threads are joining each other (or joining while holding what the target needs). "
              "Join from a supervisor thread only.";
    }

    char who[160];
    tname(s, &s->threads[cyc[0]], who, sizeof who);
    if (npid >= 2)
        snprintf(f->summary, sizeof f->summary, "%s: %s between %s and %s%s",
                 f->kind == BW_F_DEADLOCK ? "deadlock" : "probable deadlock", what,
                 bw_proc_name(s, pids[0]), bw_proc_name(s, pids[1]), npid > 2 ? " (+more)" : "");
    else
        snprintf(f->summary, sizeof f->summary, "%s: %s in %s",
                 f->kind == BW_F_DEADLOCK ? "deadlock" : "probable deadlock", what,
                 bw_proc_name(s, pids[0]));

    f->detail[0] = '\0';
    for (size_t k = 0; k < len; k++) {
        const bw_thread *t = &s->threads[cyc[k]];
        char tn[160], wd[200];
        tname(s, t, tn, sizeof tn);
        describe_wait(s, t, wd, sizeof wd);
        appendf(f->detail, sizeof f->detail, "%s%s prio %d: %s\n", k ? "  -> " : "     ", tn,
                t->prio, wd);
    }
    appendf(f->detail, sizeof f->detail, "  -> back to %s\n", who);
    if (f->victims)
        appendf(f->detail, sizeof f->detail, "%zu other thread(s) are blocked behind this cycle.\n",
                f->victims);
    if (f->kind == BW_F_PROBABLE_DEADLOCK)
        appendf(f->detail, sizeof f->detail,
                "Not proven: another server thread could still break the cycle, but the threads "
                "that handle these channels are all in it.\n");
    appendf(f->detail, sizeof f->detail, "Fix: %s", fix);
}

static void find_deadlocks(bw_engine *e, int probable)
{
    bw_graph *g = &e->graph;
    size_t n = g->n;
    if (n == 0) return;
    const uint8_t *dead = probable ? g->likely_dead : g->deadlocked;

    /* mask: nodes in the relevant dead set (for probable: not proven dead) */
    uint8_t *mask = calloc(n, 1);
    uint32_t *to = malloc((g->nedges ? g->nedges : 1) * sizeof *to);
    uint32_t *start = malloc((n + 1) * sizeof *start);
    if (!mask || !to || !start) goto out;
    for (size_t i = 0; i < n; i++) mask[i] = dead[i] && !(probable && g->deadlocked[i]);

    /* adjacency restricted to the relevant edges */
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        start[i] = (uint32_t)m;
        for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1]; x++) {
            const bw_edge *ed = &g->edges[x];
            if (probable && g->wait[i] == BW_WAIT_OR && !ed->likely) continue;
            to[m++] = ed->to;
        }
    }
    start[n] = (uint32_t)m;
    adj a = {start, to};

    scc_ctx c;
    if (scc_run(&c, n, &a, mask)) {
        scc_free(&c);
        goto out;
    }
    /* which components contain a cycle */
    int32_t ncomp = c.ncomp;
    uint8_t *cyclic = calloc(ncomp ? (size_t)ncomp : 1, 1);
    size_t *csize = calloc(ncomp ? (size_t)ncomp : 1, sizeof *csize);
    size_t *cvict = calloc(ncomp ? (size_t)ncomp : 1, sizeof *cvict);
    if (!cyclic || !csize || !cvict) {
        free(cyclic); free(csize); free(cvict);
        scc_free(&c);
        goto out;
    }
    for (size_t i = 0; i < n; i++)
        if (mask[i]) csize[c.comp[i]]++;
    for (size_t i = 0; i < n; i++) {
        if (!mask[i]) continue;
        if (csize[c.comp[i]] > 1) cyclic[c.comp[i]] = 1;
        for (uint32_t x = start[i]; x < start[i + 1]; x++)
            if (to[x] == i) cyclic[c.comp[i]] = 1;
    }
    /* attribute each victim to the first cycle it reaches */
    for (size_t i = 0; i < n; i++) {
        if (!mask[i] || cyclic[c.comp[i]]) continue;
        size_t cur = i;
        for (size_t step = 0; step < n; step++) {
            size_t nxt = SIZE_MAX;
            for (uint32_t x = start[cur]; x < start[cur + 1]; x++)
                if (mask[to[x]]) {
                    nxt = to[x];
                    break;
                }
            if (nxt == SIZE_MAX) break;
            if (cyclic[c.comp[nxt]]) {
                cvict[c.comp[nxt]]++;
                break;
            }
            cur = nxt;
        }
    }
    /* one finding per cyclic component */
    for (int32_t k = 0; k < ncomp; k++) {
        if (!cyclic[k]) continue;
        uint32_t first = UINT32_MAX;
        uint64_t h = fnv_add(fnv_init(), probable ? BW_F_PROBABLE_DEADLOCK : BW_F_DEADLOCK);
        for (size_t i = 0; i < n; i++) {
            if (!mask[i] || c.comp[i] != k) continue;
            if (first == UINT32_MAX) first = (uint32_t)i;
            h = fnv_add(h, ((int64_t)e->cur.threads[i].pid << 32) | (uint32_t)e->cur.threads[i].tid);
        }
        uint32_t cyc[BW_MAX_MEMBERS];
        size_t len = find_cycle(&a, c.comp, n, first, cyc, BW_MAX_MEMBERS);
        bw_finding *f = new_finding(e, probable ? BW_F_PROBABLE_DEADLOCK : BW_F_DEADLOCK,
                                    probable ? BW_SEV_WARN : BW_SEV_CRIT);
        if (!f) break;
        f->key = h;
        f->victims = cvict[k];
        f->nmembers = len;
        for (size_t q = 0; q < len; q++) {
            f->members[q].pid = e->cur.threads[cyc[q]].pid;
            f->members[q].tid = e->cur.threads[cyc[q]].tid;
            f->progress += e->cur.threads[cyc[q]].sutime_ns;
        }
        cycle_text(e, f, cyc, len, probable);
    }
    free(cyclic); free(csize); free(cvict);
    scc_free(&c);
out:
    free(mask);
    free(to);
    free(start);
}

static void find_inversions(bw_engine *e)
{
    const bw_snapshot *s = &e->cur;
    const bw_graph *g = &e->graph;
    for (size_t i = 0; i < g->n; i++) {
        bw_waitkind w = (bw_waitkind)g->wait[i];
        if (w != BW_WAIT_AND && w != BW_WAIT_OR) continue;
        if (g->deadlocked[i] || g->likely_dead[i]) continue;

        uint32_t path[BW_MAX_MEMBERS];
        size_t plen = 0;
        uint32_t cur = (uint32_t)i;
        long head = -1;
        path[plen++] = cur;
        while (plen < BW_MAX_MEMBERS) {
            bw_waitkind cw = (bw_waitkind)g->wait[cur];
            if (cw == BW_WAIT_ACTIVE) {
                head = cur;
                break;
            }
            if (cw != BW_WAIT_AND && cw != BW_WAIT_OR) break;
            /* follow the likely edge with the highest-priority target; for OR
             * waits without a likely handler we cannot say who will serve */
            long best = -1;
            for (uint32_t x = g->edge_start[cur]; x < g->edge_start[cur + 1]; x++) {
                const bw_edge *ed = &g->edges[x];
                if (cw == BW_WAIT_OR && !ed->likely) continue;
                if (best < 0 || s->threads[ed->to].prio > s->threads[best].prio) best = ed->to;
            }
            if (best < 0) break;
            int loop = 0;
            for (size_t q = 0; q < plen; q++)
                if (path[q] == (uint32_t)best) loop = 1;
            if (loop) break;
            cur = (uint32_t)best;
            path[plen++] = cur;
        }
        if (head < 0 || head == (long)i) continue;

        const bw_thread *H = &s->threads[i], *L = &s->threads[head];
        if (L->prio >= H->prio) continue;
        if (e->cfg.inversion_ignore_procnto && L->pid == 1) continue;

        bw_finding *f = new_finding(e, BW_F_INVERSION, L->state == BW_ST_READY ? BW_SEV_CRIT
                                                                              : BW_SEV_WARN);
        if (!f) return;
        uint64_t h = fnv_add(fnv_init(), BW_F_INVERSION);
        h = fnv_add(h, ((int64_t)H->pid << 32) | (uint32_t)H->tid);
        h = fnv_add(h, ((int64_t)L->pid << 32) | (uint32_t)L->tid);
        f->key = h;
        f->nmembers = plen;
        for (size_t q = 0; q < plen; q++) {
            f->members[q].pid = s->threads[path[q]].pid;
            f->members[q].tid = s->threads[path[q]].tid;
        }
        snprintf(f->summary, sizeof f->summary,
                 "priority inversion: %s (prio %d) waits on %s running at prio %d%s",
                 bw_proc_name(s, H->pid), H->prio, bw_proc_name(s, L->pid), L->prio,
                 L->state == BW_ST_READY ? " and preempted" : "");
        f->detail[0] = '\0';
        for (size_t q = 0; q < plen; q++) {
            const bw_thread *t = &s->threads[path[q]];
            char tn[160], wd[200];
            tname(s, t, tn, sizeof tn);
            if (q + 1 < plen) describe_wait(s, t, wd, sizeof wd);
            else snprintf(wd, sizeof wd, "%s", bw_state_name(t->state));
            appendf(f->detail, sizeof f->detail, "%s%s prio %d (base %d): %s\n", q ? "  -> " : "     ",
                    tn, t->prio, t->real_prio, wd);
        }
        /* who is running in between? */
        int shown = 0;
        for (size_t j = 0; j < s->nthreads && shown < 3; j++) {
            const bw_thread *m = &s->threads[j];
            if (m->state != BW_ST_RUNNING && m->state != BW_ST_READY) continue;
            if (m->prio <= L->prio || m->prio > H->prio) continue;
            int inpath = 0;
            for (size_t q = 0; q < plen; q++)
                if (path[q] == j) inpath = 1;
            if (inpath) continue;
            char mn[160];
            tname(s, m, mn, sizeof mn);
            appendf(f->detail, sizeof f->detail, "%s%s prio %d is %s\n",
                    shown ? "     " : "Competing for the CPU: ", mn, m->prio, bw_state_name(m->state));
            shown++;
        }
        /* the edge that enters the low-priority head decides the advice */
        int last = plen >= 2 ? edge_between(g, path[plen - 2], path[plen - 1], 0) : -1;
        if (last == BW_EDGE_MUTEX)
            appendf(f->detail, sizeof f->detail,
                    "Fix: the mutex owner did not inherit the waiter's priority. Initialise it with "
                    "PTHREAD_PRIO_INHERIT (the QNX default) instead of PTHREAD_PRIO_NONE, or raise "
                    "its priority ceiling.");
        else
            appendf(f->detail, sizeof f->detail,
                    "Fix: the server thread did not inherit its client's priority. Check for a "
                    "channel created with _NTO_CHF_FIXED_PRIORITY, a server that lowers its own "
                    "priority after MsgReceive(), or a busy single-threaded server; use client-"
                    "driven priority or a thread pool.");
    }
}

static int track_cmp(const void *a, const void *b)
{
    const bw_track *x = a, *y = b;
    if (x->pid != y->pid) return (x->pid > y->pid) - (x->pid < y->pid);
    return (x->tid > y->tid) - (x->tid < y->tid);
}

static int find_stuck(bw_engine *e)
{
    const bw_snapshot *s = &e->cur;
    const bw_graph *g = &e->graph;
    size_t nt = 0;
    if (grow((void **)&e->track_tmp, &e->cap_track_tmp, s->nthreads + 1, sizeof *e->track_tmp))
        return -1;
    for (size_t i = 0; i < s->nthreads; i++) {
        bw_waitkind w = (bw_waitkind)g->wait[i];
        if (w != BW_WAIT_AND && w != BW_WAIT_OR) continue;
        const bw_thread *t = &s->threads[i];
        bw_track key = {.pid = t->pid, .tid = t->tid, .state = (uint8_t)t->state};
        if (t->state == BW_ST_MUTEX) {
            key.blk_pid = t->owner_pid;
            key.blk_chid = t->owner_tid;
        } else if (t->state == BW_ST_JOIN) {
            key.blk_chid = t->join_tid;
        } else {
            key.blk_pid = t->blk_pid;
            key.blk_chid = t->blk_chid;
        }
        key.since_ns = s->t_ns;
        key.sutime = t->sutime_ns;
        bw_track *old = e->ntrack ? bsearch(&key, e->track, e->ntrack, sizeof key, track_cmp) : NULL;
        /* Same wait, and the thread consumed no CPU in between: it never left
         * the wait.  (A client issuing back-to-back requests would show the
         * same state in every sample, but its CPU time keeps moving.) */
        if (old && old->state == key.state && old->blk_pid == key.blk_pid &&
            old->blk_chid == key.blk_chid && old->sutime == key.sutime)
            key.since_ns = old->since_ns;
        e->track_tmp[nt++] = key;

        uint64_t dur = s->t_ns - key.since_ns;
        if (dur < e->cfg.stuck_ns || g->deadlocked[i]) continue;
        if (w == BW_WAIT_OR) {
            /* Only report when some server thread is actually working on this
             * channel.  A server that has gone back to MsgReceive() holds a
             * deferred reply (a blocking read, select(), ...): that is normal. */
            int any_likely = 0;
            for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1]; x++)
                any_likely |= g->edges[x].likely;
            if (!any_likely) continue;
        }
        if ((t->state == BW_ST_SEND || t->state == BW_ST_REPLY) && t->blk_pid == e->cfg.self_pid &&
            e->cfg.self_pid)
            continue; /* clients waiting on our own alert stream */
        bw_finding *f = new_finding(e, BW_F_STUCK, BW_SEV_WARN);
        if (!f) return -1;
        uint64_t h = fnv_add(fnv_init(), BW_F_STUCK);
        h = fnv_add(h, ((int64_t)t->pid << 32) | (uint32_t)t->tid);
        h = fnv_add(h, key.state);
        h = fnv_add(h, ((int64_t)key.blk_pid << 32) | (uint32_t)key.blk_chid);
        f->key = h;
        f->members[0].pid = t->pid;
        f->members[0].tid = t->tid;
        f->nmembers = 1;
        char tn[160], wd[200];
        tname(s, t, tn, sizeof tn);
        describe_wait(s, t, wd, sizeof wd);
        snprintf(f->summary, sizeof f->summary, "stuck: %s blocked for %.1f s", tn, dur / 1e9);
        snprintf(f->detail, sizeof f->detail, "     %s prio %d: %s, for %.1f s\n", tn, t->prio, wd,
                 dur / 1e9);
        for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1] && f->nmembers < BW_MAX_MEMBERS;
             x++) {
            const bw_edge *ed = &g->edges[x];
            if (!ed->likely) continue;
            const bw_thread *u = &s->threads[ed->to];
            char un[160], ud[200];
            tname(s, u, un, sizeof un);
            describe_wait(s, u, ud, sizeof ud);
            appendf(f->detail, sizeof f->detail, "  -> likely handled by %s prio %d: %s\n", un,
                    u->prio, ud);
            f->members[f->nmembers].pid = u->pid;
            f->members[f->nmembers].tid = u->tid;
            f->nmembers++;
        }
        appendf(f->detail, sizeof f->detail,
                "Fix: find out why the server does not reply (blocked further down, busy, or a "
                "lost deferred reply). Clients that must not hang can use TimerTimeout() with "
                "_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY.");
    }
    /* swap tracking tables */
    bw_track *tmp = e->track;
    size_t tcap = e->cap_track;
    e->track = e->track_tmp;
    e->cap_track = e->cap_track_tmp;
    e->ntrack = nt;
    e->track_tmp = tmp;
    e->cap_track_tmp = tcap;
    return 0;
}

static int update_send_graph(bw_engine *e)
{
    const bw_snapshot *s = &e->cur;
    for (size_t i = 0; i < s->nthreads; i++) {
        const bw_thread *t = &s->threads[i];
        if (t->state != BW_ST_SEND && t->state != BW_ST_REPLY) continue;
        if (t->blk_pid <= 0 || t->blk_pid == t->pid) continue;
        bw_sendedge *se = NULL;
        for (size_t k = 0; k < e->nsend; k++)
            if (e->send[k].from == t->pid && e->send[k].to == t->blk_pid) {
                se = &e->send[k];
                break;
            }
        if (!se) {
            if (grow((void **)&e->send, &e->cap_send, e->nsend + 1, sizeof *e->send)) return -1;
            se = &e->send[e->nsend++];
            memset(se, 0, sizeof *se);
            se->from = t->pid;
            se->to = t->blk_pid;
            se->first_ns = s->t_ns;
            se->max_prio = t->prio;
            se->count = 1;
            se->last_ns = s->t_ns;
            continue;
        }
        if (se->last_ns != s->t_ns || se->count == 0) se->count++;
        se->last_ns = s->t_ns;
        if (t->prio > se->max_prio) se->max_prio = t->prio;
    }
    /* forget processes that have exited (their pids may be reused) */
    size_t w = 0;
    for (size_t k = 0; k < e->nsend; k++) {
        const bw_sendedge *se = &e->send[k];
        if (!bw_snapshot_find_proc(s, se->from) || !bw_snapshot_find_proc(s, se->to)) continue;
        e->send[w++] = *se;
    }
    e->nsend = w;
    return 0;
}

static int cmp_i32(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return (x > y) - (x < y);
}

static long pid_index(const int32_t *pids, size_t n, int32_t pid)
{
    const int32_t *p = bsearch(&pid, pids, n, sizeof *pids, cmp_i32);
    return p ? (long)(p - pids) : -1;
}

static void find_hierarchy(bw_engine *e)
{
    size_t ne = e->nsend;
    /* unique pids */
    int32_t *pids = malloc((2 * ne + 1) * sizeof *pids);
    if (!pids) return;
    size_t np = 0;
    for (size_t k = 0; k < ne; k++) {
        pids[np++] = e->send[k].from;
        pids[np++] = e->send[k].to;
    }
    if (np) qsort(pids, np, sizeof *pids, cmp_i32);
    size_t u = 0;
    for (size_t k = 0; k < np; k++)
        if (u == 0 || pids[u - 1] != pids[k]) pids[u++] = pids[k];
    np = u;

    /* CSR over process indices */
    uint32_t *start = calloc(np + 1, sizeof *start);
    uint32_t *to = malloc((ne ? ne : 1) * sizeof *to);
    int *level = calloc(np ? np : 1, sizeof *level);
    if (!start || !to || !level) goto out;
    for (size_t k = 0; k < ne; k++) start[pid_index(pids, np, e->send[k].from) + 1]++;
    for (size_t k = 0; k < np; k++) start[k + 1] += start[k];
    {
        uint32_t *fill = malloc((np ? np : 1) * sizeof *fill);
        if (!fill) goto out;
        memcpy(fill, start, np * sizeof *fill);
        for (size_t k = 0; k < ne; k++) {
            long a = pid_index(pids, np, e->send[k].from);
            to[fill[a]++] = (uint32_t)pid_index(pids, np, e->send[k].to);
        }
        free(fill);
    }
    adj a = {start, to};
    scc_ctx c;
    if (scc_run(&c, np, &a, NULL)) {
        scc_free(&c);
        goto out;
    }

    /* levels: longest path from a source in the condensation.  Tarjan emits
     * components sinks-first, so walk component ids in descending order. */
    {
        int *clevel = calloc(c.ncomp ? (size_t)c.ncomp : 1, sizeof *clevel);
        if (clevel) {
            for (int32_t comp = c.ncomp - 1; comp >= 0; comp--)
                for (size_t v = 0; v < np; v++) {
                    if (c.comp[v] != comp) continue;
                    for (uint32_t x = start[v]; x < start[v + 1]; x++) {
                        int32_t d = c.comp[to[x]];
                        if (d != comp && clevel[d] < clevel[comp] + 1) clevel[d] = clevel[comp] + 1;
                    }
                }
            for (size_t v = 0; v < np; v++) level[v] = clevel[c.comp[v]];
            free(clevel);
        }
    }
    /* store levels for emitters */
    free(e->levels_pid);
    free(e->levels);
    e->levels_pid = malloc((np ? np : 1) * sizeof *e->levels_pid);
    e->levels = malloc((np ? np : 1) * sizeof *e->levels);
    e->nlevels = 0;
    if (e->levels_pid && e->levels) {
        memcpy(e->levels_pid, pids, np * sizeof *pids);
        memcpy(e->levels, level, np * sizeof *level);
        e->nlevels = np;
    }

    size_t *csize = calloc(c.ncomp ? (size_t)c.ncomp : 1, sizeof *csize);
    if (!csize) {
        scc_free(&c);
        goto out;
    }
    for (size_t v = 0; v < np; v++) csize[c.comp[v]]++;
    for (int32_t comp = 0; comp < c.ncomp; comp++) {
        if (csize[comp] < 2) continue;
        uint32_t first = UINT32_MAX;
        uint64_t h = fnv_add(fnv_init(), BW_F_HIERARCHY);
        for (size_t v = 0; v < np; v++)
            if (c.comp[v] == comp) {
                if (first == UINT32_MAX) first = (uint32_t)v;
                h = fnv_add(h, pids[v]);
            }
        uint32_t cyc[BW_MAX_MEMBERS];
        size_t len = find_cycle(&a, c.comp, np, first, cyc, BW_MAX_MEMBERS);
        bw_finding *f = new_finding(e, BW_F_HIERARCHY, BW_SEV_WARN);
        if (!f) break;
        f->key = h;
        f->npids = len;
        for (size_t q = 0; q < len; q++) f->pids[q] = pids[cyc[q]];
        const bw_snapshot *s = &e->cur;
        snprintf(f->summary, sizeof f->summary,
                 "send-hierarchy violation: %s and %s send to each other%s",
                 bw_proc_name(s, f->pids[0]), bw_proc_name(s, f->pids[len > 1 ? 1 : 0]),
                 csize[comp] > 2 ? " (larger cycle)" : "");
        f->detail[0] = '\0';
        appendf(f->detail, sizeof f->detail, "Observed blocking sends between these processes:\n");
        for (size_t k = 0; k < ne; k++) {
            const bw_sendedge *se = &e->send[k];
            long x = pid_index(pids, np, se->from), y = pid_index(pids, np, se->to);
            if (c.comp[x] != comp || c.comp[y] != comp) continue;
            appendf(f->detail, sizeof f->detail,
                    "     %s(%d) -> %s(%d): seen in %" PRIu64 " sample(s), last %.1f s ago, "
                    "client prio up to %d\n",
                    bw_proc_name(s, se->from), se->from, bw_proc_name(s, se->to), se->to, se->count,
                    (s->t_ns - se->last_ns) / 1e9, se->max_prio);
        }
        appendf(f->detail, sizeof f->detail,
                "This is a latent deadlock: if both sends are ever in flight at once, neither side "
                "can reply. Fix: pick one direction as 'down' and turn the other into a pulse "
                "(MsgDeliverEvent()/MsgSendPulse()).");
    }
    free(csize);
    scc_free(&c);
out:
    free(pids);
    free(start);
    free(to);
    free(level);
}

int bw_engine_level(const bw_engine *e, int32_t pid)
{
    if (!e->levels_pid || !e->levels) return -1;
    long i = pid_index(e->levels_pid, e->nlevels, pid);
    return i >= 0 ? e->levels[i] : -1;
}

static int cmp_finding(const void *a, const void *b)
{
    const bw_finding *x = a, *y = b;
    if (x->confirmed != y->confirmed) return y->confirmed - x->confirmed;
    if (x->sev != y->sev) return (int)y->sev - (int)x->sev;
    if (x->kind != y->kind) return (int)x->kind - (int)y->kind;
    return (x->first_ns > y->first_ns) - (x->first_ns < y->first_ns);
}

int bw_engine_update(bw_engine *e, const bw_snapshot *snap)
{
    if (bw_snapshot_copy(&e->cur, snap)) return -1;
    bw_snapshot_sort(&e->cur);
    if (bw_graph_build(&e->graph, &e->cur)) return -1;
    e->nsamples++;

    /* move current findings to prev */
    bw_finding *tmp = e->prev;
    size_t tcap = e->cap_prev;
    e->prev = e->findings;
    e->nprev = e->nfind;
    e->cap_prev = e->cap_find;
    e->findings = tmp;
    e->cap_find = tcap;
    e->nfind = 0;

    if (update_send_graph(e)) return -1;
    find_deadlocks(e, 0);
    find_deadlocks(e, 1);
    find_inversions(e);
    find_hierarchy(e);
    if (find_stuck(e)) return -1;

    /* Priority inversions are often intermittent (a 10 Hz log call that waits
     * on a preempted thread), so they are confirmed after being seen in
     * inversion_confirm samples, consecutive or not, and stay reported for
     * inversion_hold_ns after the last sighting. */
    uint64_t now = e->cur.t_ns;
    for (size_t i = 0; i < e->ninv; i++) e->inv[i].observed_now = 0;
    size_t w = 0;
    for (size_t k = 0; k < e->nfind; k++) {
        bw_finding *f = &e->findings[k];
        if (f->kind != BW_F_INVERSION) {
            if (w != k) e->findings[w] = *f;
            w++;
            continue;
        }
        bw_finding *slot = NULL;
        for (size_t i = 0; i < e->ninv; i++)
            if (e->inv[i].key == f->key) slot = &e->inv[i];
        if (!slot) {
            if (grow((void **)&e->inv, &e->cap_inv, e->ninv + 1, sizeof *e->inv)) return -1;
            slot = &e->inv[e->ninv++];
            *slot = *f;
            slot->seen = 0;
            slot->first_ns = now;
            slot->alerted = 0;
        } else {
            unsigned seen = slot->seen, alerted = (unsigned)slot->alerted;
            uint64_t first = slot->first_ns;
            *slot = *f; /* refresh the text with the latest chain */
            slot->seen = seen;
            slot->first_ns = first;
            slot->alerted = (int)alerted;
        }
        slot->seen++;
        slot->last_ns = now;
        slot->observed_now = 1;
    }
    e->nfind = w;
    size_t keep = 0;
    for (size_t i = 0; i < e->ninv; i++)
        if (now - e->inv[i].last_ns <= e->cfg.inversion_hold_ns) e->inv[keep++] = e->inv[i];
    e->ninv = keep;
    int fresh = 0;
    for (size_t i = 0; i < e->ninv; i++) {
        bw_finding *src = &e->inv[i];
        bw_finding *f = new_finding(e, BW_F_INVERSION, src->sev);
        if (!f) return -1;
        *f = *src;
        f->confirmed = src->seen >= e->cfg.inversion_confirm;
        f->fresh = f->confirmed && !src->alerted;
        if (f->fresh) {
            src->alerted = 1;
            fresh++;
        }
        if (!src->observed_now) {
            char extra[96];
            snprintf(extra, sizeof extra, " (intermittent: last seen %.1f s ago)",
                     (now - src->last_ns) / 1e9);
            appendf(f->summary, sizeof f->summary, "%s", extra);
        }
    }

    for (size_t k = 0; k < e->nfind; k++) {
        bw_finding *f = &e->findings[k];
        if (f->kind == BW_F_INVERSION) continue; /* handled above */
        const bw_finding *old = NULL;
        for (size_t p = 0; p < e->nprev; p++)
            if (e->prev[p].key == f->key) {
                old = &e->prev[p];
                break;
            }
        /* A deadlocked thread cannot consume CPU.  If any member did since the
         * last sample, the "cycle" was aliasing between samples: restart. */
        if (old && (f->kind == BW_F_DEADLOCK || f->kind == BW_F_PROBABLE_DEADLOCK) &&
            old->progress != f->progress)
            old = NULL;
        f->seen = old ? old->seen + 1 : 1;
        f->first_ns = old ? old->first_ns : e->cur.t_ns;
        int instant = f->kind == BW_F_HIERARCHY || f->kind == BW_F_STUCK;
        f->confirmed = (old && old->confirmed) || instant || f->seen >= e->cfg.confirm_samples;
        f->fresh = f->confirmed && !(old && old->confirmed);
        if (f->fresh) fresh++;
    }
    /* escalate hierarchy violations that are currently deadlocked */
    for (size_t k = 0; k < e->nfind; k++) {
        bw_finding *h = &e->findings[k];
        if (h->kind != BW_F_HIERARCHY) continue;
        for (size_t d = 0; d < e->nfind; d++) {
            const bw_finding *dl = &e->findings[d];
            if (dl->kind != BW_F_DEADLOCK || !dl->confirmed) continue;
            for (size_t m = 0; m < dl->nmembers; m++)
                for (size_t p = 0; p < h->npids; p++)
                    if (dl->members[m].pid == h->pids[p]) h->sev = BW_SEV_CRIT;
        }
    }

    if (e->nfind > 1) qsort(e->findings, e->nfind, sizeof *e->findings, cmp_finding);
    e->alerts_total += (uint64_t)fresh;
    return fresh;
}
