/* SPDX-License-Identifier: Apache-2.0
 * emit.c: text, JSON and Graphviz renderings of an engine state. */
#include "bw/emit.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int bw_format_parse(const char *s, bw_format *out)
{
    if (!strcmp(s, "text")) *out = BW_FMT_TEXT;
    else if (!strcmp(s, "json")) *out = BW_FMT_JSON;
    else if (!strcmp(s, "dot")) *out = BW_FMT_DOT;
    else if (!strcmp(s, "senddot") || !strcmp(s, "send-dot")) *out = BW_FMT_SENDDOT;
    else return -1;
    return 0;
}

static size_t count_blocked(const bw_engine *e, size_t *dead)
{
    size_t b = 0, d = 0;
    for (size_t i = 0; i < e->graph.n; i++) {
        bw_waitkind w = (bw_waitkind)e->graph.wait[i];
        if (w == BW_WAIT_AND || w == BW_WAIT_OR) b++;
        if (e->graph.deadlocked[i]) d++;
    }
    if (dead) *dead = d;
    return b;
}

static int in_finding_kind(const bw_engine *e, int32_t pid, int32_t tid, bw_finding_kind k)
{
    for (size_t f = 0; f < e->nfind; f++) {
        const bw_finding *x = &e->findings[f];
        if (x->kind != k) continue;
        for (size_t m = 0; m < x->nmembers; m++)
            if (x->members[m].pid == pid && x->members[m].tid == tid) return 1;
    }
    return 0;
}

static void indent_block(bw_buf *b, const char *text, const char *prefix)
{
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        bw_buf_puts(b, prefix);
        bw_buf_printf(b, "%.*s\n", (int)n, p);
        p += n + (nl ? 1 : 0);
    }
}

void bw_emit_alert(bw_buf *b, const bw_engine *e, const bw_finding *f)
{
    bw_buf_printf(b, "[t=%.3fs] %s %s: %s\n", e->cur.t_ns / 1e9, bw_severity_name(f->sev),
                  bw_finding_kind_name(f->kind), f->summary);
}

void bw_emit_text(bw_buf *b, const bw_engine *e, int verbose)
{
    const bw_snapshot *s = &e->cur;
    size_t dead = 0, blocked = count_blocked(e, &dead);
    size_t confirmed = 0;
    for (size_t k = 0; k < e->nfind; k++) confirmed += e->findings[k].confirmed != 0;

    bw_buf_printf(b,
                  "blockwatch  sample #%" PRIu64 "  t=%.3f s  %zu processes, %zu threads, %zu "
                  "blocked on a known owner, %zu deadlocked\n",
                  e->nsamples, s->t_ns / 1e9, s->nprocs, s->nthreads, blocked, dead);
    if (e->nfind == 0) {
        bw_buf_puts(b, "OK  no deadlocks, priority inversions, send-hierarchy violations or stuck "
                       "clients observed.\n");
    } else {
        bw_buf_printf(b, "%zu finding(s), %zu confirmed\n", e->nfind, confirmed);
    }
    for (size_t k = 0; k < e->nfind; k++) {
        const bw_finding *f = &e->findings[k];
        uint64_t age = s->t_ns - f->first_ns;
        bw_buf_printf(b, "\n[%s] %s  %s, seen in %u sample(s) over %.1f s\n", bw_severity_name(f->sev),
                      bw_finding_kind_name(f->kind),
                      f->confirmed ? "confirmed" : "unconfirmed (waiting for it to persist)", f->seen,
                      age / 1e9);
        bw_buf_printf(b, "  %s\n", f->summary);
        indent_block(b, f->detail, "  ");
    }

    if (verbose) {
        bw_buf_puts(b, "\nThreads (blocked on a known owner, or involved in a finding):\n");
        bw_buf_printf(b, "  %-24s %6s %5s %4s %-9s %-10s %s\n", "process", "pid", "tid", "prio",
                      "wait", "state", "blocked on");
        for (size_t i = 0; i < s->nthreads; i++) {
            const bw_thread *t = &s->threads[i];
            bw_waitkind w = (bw_waitkind)e->graph.wait[i];
            int involved = 0;
            for (int k = 0; k < BW_F_KIND_COUNT; k++)
                involved |= in_finding_kind(e, t->pid, t->tid, (bw_finding_kind)k);
            if (w != BW_WAIT_AND && w != BW_WAIT_OR && !involved) continue;
            char on[96] = "";
            if (t->state == BW_ST_SEND || t->state == BW_ST_REPLY)
                snprintf(on, sizeof on, "%s(%d) chid %d", bw_proc_name(s, t->blk_pid), t->blk_pid,
                         t->blk_chid);
            else if (t->state == BW_ST_MUTEX)
                snprintf(on, sizeof on, "0x%" PRIx64 " owner %d/%d", t->blk_addr, t->owner_pid,
                         t->owner_tid);
            else if (t->state == BW_ST_JOIN)
                snprintf(on, sizeof on, "tid %d", t->join_tid);
            bw_buf_printf(b, "  %-24.24s %6d %5d %4d %-9s %-10s %s%s\n", bw_proc_name(s, t->pid),
                          t->pid, t->tid, t->prio, bw_waitkind_name(w), bw_state_name(t->state), on,
                          e->graph.deadlocked[i] ? "  DEADLOCKED" : "");
        }
        if (e->nlevels) {
            bw_buf_puts(b, "\nSend hierarchy observed so far (level 0 = top):\n");
            int maxl = 0;
            for (size_t i = 0; i < e->nlevels; i++)
                if (e->levels[i] > maxl) maxl = e->levels[i];
            for (int l = 0; l <= maxl; l++) {
                bw_buf_printf(b, "  L%d:", l);
                for (size_t i = 0; i < e->nlevels; i++)
                    if (e->levels[i] == l)
                        bw_buf_printf(b, " %s(%d)", bw_proc_name(s, e->levels_pid[i]),
                                      e->levels_pid[i]);
                bw_buf_putc(b, '\n');
            }
        }
    }
}

void bw_emit_json(bw_buf *b, const bw_engine *e)
{
    const bw_snapshot *s = &e->cur;
    const bw_graph *g = &e->graph;
    size_t dead = 0, blocked = count_blocked(e, &dead);

    bw_buf_printf(b,
                  "{\"version\":1,\"sample\":%" PRIu64 ",\"t_ns\":%" PRIu64
                  ",\"alerts_total\":%" PRIu64 ",",
                  e->nsamples, s->t_ns, e->alerts_total);
    bw_buf_printf(b,
                  "\"stats\":{\"procs\":%zu,\"threads\":%zu,\"blocked\":%zu,\"deadlocked\":%zu,"
                  "\"findings\":%zu},",
                  s->nprocs, s->nthreads, blocked, dead, e->nfind);

    bw_buf_puts(b, "\"procs\":[");
    for (size_t i = 0; i < s->nprocs; i++) {
        const bw_proc *p = &s->procs[i];
        size_t nt = bw_snapshot_proc_threads(s, p->pid, NULL, NULL);
        bw_buf_printf(b, "%s{\"pid\":%d,\"ppid\":%d,\"name\":", i ? "," : "", p->pid, p->ppid);
        bw_buf_json_str(b, p->name);
        bw_buf_printf(b, ",\"threads\":%zu,\"level\":%d}", nt, bw_engine_level(e, p->pid));
    }
    bw_buf_puts(b, "],");

    /* Threads: everything blocked on a known owner, everything those point to,
     * and everything in a finding.  Idle threads are summarised by count. */
    uint8_t *keep = calloc(s->nthreads ? s->nthreads : 1, 1);
    if (keep) {
        for (size_t i = 0; i < s->nthreads; i++) {
            bw_waitkind w = (bw_waitkind)g->wait[i];
            if (w == BW_WAIT_AND || w == BW_WAIT_OR) {
                keep[i] = 1;
                for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1]; x++)
                    if (g->edges[x].likely || w == BW_WAIT_AND) keep[g->edges[x].to] = 1;
            }
            const bw_thread *t = &s->threads[i];
            for (int k = 0; k < BW_F_KIND_COUNT; k++)
                if (in_finding_kind(e, t->pid, t->tid, (bw_finding_kind)k)) keep[i] = 1;
        }
    }
    bw_buf_puts(b, "\"threads\":[");
    int first = 1;
    for (size_t i = 0; i < s->nthreads; i++) {
        if (keep && !keep[i]) continue;
        const bw_thread *t = &s->threads[i];
        bw_buf_printf(b, "%s{\"pid\":%d,\"tid\":%d,\"name\":", first ? "" : ",", t->pid, t->tid);
        first = 0;
        bw_buf_json_str(b, t->name);
        bw_buf_printf(b, ",\"prio\":%d,\"real_prio\":%d,\"state\":\"%s\",\"wait\":\"%s\"", t->prio,
                      t->real_prio, bw_state_name(t->state), bw_waitkind_name((bw_waitkind)g->wait[i]));
        bw_buf_printf(b, ",\"deadlocked\":%s,\"probable\":%s", g->deadlocked[i] ? "true" : "false",
                      (g->likely_dead[i] && !g->deadlocked[i]) ? "true" : "false");
        if (t->state == BW_ST_SEND || t->state == BW_ST_REPLY)
            bw_buf_printf(b, ",\"on\":{\"pid\":%d,\"chid\":%d,\"scoid\":%d}", t->blk_pid, t->blk_chid,
                          t->blk_scoid);
        else if (t->state == BW_ST_RECEIVE)
            bw_buf_printf(b, ",\"on\":{\"chid\":%d}", t->blk_chid);
        else if (t->state == BW_ST_MUTEX)
            bw_buf_printf(b, ",\"on\":{\"addr\":\"0x%" PRIx64 "\",\"owner\":[%d,%d]}", t->blk_addr,
                          t->owner_pid, t->owner_tid);
        else if (t->state == BW_ST_JOIN)
            bw_buf_printf(b, ",\"on\":{\"tid\":%d}", t->join_tid);
        if (t->last_chid >= 0) bw_buf_printf(b, ",\"last_chid\":%d", t->last_chid);
        bw_buf_putc(b, '}');
    }
    bw_buf_puts(b, "],");

    bw_buf_puts(b, "\"edges\":[");
    first = 1;
    for (size_t i = 0; i < s->nthreads; i++) {
        bw_waitkind w = (bw_waitkind)g->wait[i];
        if (w != BW_WAIT_AND && w != BW_WAIT_OR) continue;
        const bw_thread *t = &s->threads[i];
        int any_likely = 0;
        for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1]; x++) {
            const bw_edge *ed = &g->edges[x];
            if (!ed->likely && w == BW_WAIT_OR) continue;
            any_likely = 1;
            const bw_thread *u = &s->threads[ed->to];
            bw_buf_printf(b,
                          "%s{\"from\":[%d,%d],\"to\":[%d,%d],\"kind\":\"%s\",\"likely\":true,"
                          "\"deadlocked\":%s}",
                          first ? "" : ",", t->pid, t->tid, u->pid, u->tid,
                          bw_edge_kind_name((bw_edge_kind)ed->kind),
                          (g->deadlocked[i] && g->deadlocked[ed->to]) ? "true" : "false");
            first = 0;
        }
        if (!any_likely && g->edge_start[i] < g->edge_start[i + 1]) {
            const bw_edge *ed = &g->edges[g->edge_start[i]];
            bw_buf_printf(b,
                          "%s{\"from\":[%d,%d],\"to_pid\":%d,\"kind\":\"%s\",\"likely\":false,"
                          "\"deadlocked\":%s}",
                          first ? "" : ",", t->pid, t->tid, s->threads[ed->to].pid,
                          bw_edge_kind_name((bw_edge_kind)ed->kind),
                          g->deadlocked[i] ? "true" : "false");
            first = 0;
        }
    }
    bw_buf_puts(b, "],");

    bw_buf_puts(b, "\"send_graph\":[");
    for (size_t k = 0; k < e->nsend; k++) {
        const bw_sendedge *se = &e->send[k];
        int viol = 0;
        for (size_t f = 0; f < e->nfind; f++) {
            const bw_finding *x = &e->findings[f];
            if (x->kind != BW_F_HIERARCHY) continue;
            int a = 0, c = 0;
            for (size_t p = 0; p < x->npids; p++) {
                a |= x->pids[p] == se->from;
                c |= x->pids[p] == se->to;
            }
            viol |= a && c;
        }
        bw_buf_printf(b,
                      "%s{\"from\":%d,\"to\":%d,\"count\":%" PRIu64 ",\"last_ago_ms\":%" PRIu64
                      ",\"max_prio\":%d,\"violation\":%s}",
                      k ? "," : "", se->from, se->to, se->count,
                      (s->t_ns - se->last_ns) / UINT64_C(1000000), se->max_prio, viol ? "true" : "false");
    }
    bw_buf_puts(b, "],");

    bw_buf_puts(b, "\"findings\":[");
    for (size_t k = 0; k < e->nfind; k++) {
        const bw_finding *f = &e->findings[k];
        bw_buf_printf(b,
                      "%s{\"id\":\"%016" PRIx64 "\",\"kind\":\"%s\",\"severity\":\"%s\","
                      "\"confirmed\":%s,\"fresh\":%s,\"seen\":%u,\"age_ms\":%" PRIu64
                      ",\"victims\":%zu,",
                      k ? "," : "", f->key, bw_finding_kind_name(f->kind), bw_severity_name(f->sev),
                      f->confirmed ? "true" : "false", f->fresh ? "true" : "false", f->seen,
                      (s->t_ns - f->first_ns) / UINT64_C(1000000), f->victims);
        bw_buf_puts(b, "\"summary\":");
        bw_buf_json_str(b, f->summary);
        bw_buf_puts(b, ",\"detail\":");
        bw_buf_json_str(b, f->detail);
        bw_buf_puts(b, ",\"members\":[");
        for (size_t m = 0; m < f->nmembers; m++)
            bw_buf_printf(b, "%s[%d,%d]", m ? "," : "", f->members[m].pid, f->members[m].tid);
        bw_buf_puts(b, "],\"pids\":[");
        for (size_t p = 0; p < f->npids; p++) bw_buf_printf(b, "%s%d", p ? "," : "", f->pids[p]);
        bw_buf_puts(b, "]}");
    }
    bw_buf_puts(b, "]}\n");
    free(keep);
}

static const char *fill_for(const bw_engine *e, size_t i)
{
    const bw_thread *t = &e->cur.threads[i];
    if (e->graph.deadlocked[i]) return "#f4b6b6";
    if (e->graph.likely_dead[i]) return "#fbd5a5";
    if (in_finding_kind(e, t->pid, t->tid, BW_F_INVERSION)) return "#fff1a8";
    if (in_finding_kind(e, t->pid, t->tid, BW_F_STUCK)) return "#e3d7f5";
    switch (t->state) {
    case BW_ST_RUNNING: return "#c9efc9";
    case BW_ST_READY: return "#e2f5e2";
    default: return "#ffffff";
    }
}

void bw_emit_dot(bw_buf *b, const bw_engine *e)
{
    const bw_snapshot *s = &e->cur;
    const bw_graph *g = &e->graph;
    uint8_t *keep = calloc(s->nthreads ? s->nthreads : 1, 1);
    if (!keep) return;
    for (size_t i = 0; i < s->nthreads; i++) {
        bw_waitkind w = (bw_waitkind)g->wait[i];
        if (w != BW_WAIT_AND && w != BW_WAIT_OR) continue;
        keep[i] = 1;
        int any = 0;
        for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1]; x++)
            if (g->edges[x].likely || w == BW_WAIT_AND) {
                keep[g->edges[x].to] = 1;
                any = 1;
            }
        if (!any && g->edge_start[i] < g->edge_start[i + 1]) keep[g->edges[g->edge_start[i]].to] = 1;
    }
    bw_buf_puts(b, "digraph blockwatch {\n  rankdir=LR;\n  fontname=\"Helvetica\";\n"
                   "  node [shape=box, style=\"rounded,filled\", fontname=\"Helvetica\", "
                   "fontsize=10];\n  edge [fontname=\"Helvetica\", fontsize=9];\n");
    for (size_t pi = 0; pi < s->nprocs; pi++) {
        const bw_proc *p = &s->procs[pi];
        size_t lo, hi;
        bw_snapshot_proc_threads(s, p->pid, &lo, &hi);
        int any = 0;
        for (size_t i = lo; i < hi; i++) any |= keep[i];
        if (!any) continue;
        bw_buf_printf(b, "  subgraph cluster_%d {\n    label=\"", p->pid);
        bw_buf_dot_str(b, p->name);
        bw_buf_printf(b, " (pid %d)\";\n    style=rounded; color=\"#888888\";\n", p->pid);
        for (size_t i = lo; i < hi; i++) {
            if (!keep[i]) continue;
            const bw_thread *t = &s->threads[i];
            bw_buf_printf(b, "    t%d_%d [label=\"tid %d", t->pid, t->tid, t->tid);
            if (t->name[0]) {
                bw_buf_puts(b, " ");
                bw_buf_dot_str(b, t->name);
            }
            bw_buf_printf(b, "\\n%s  prio %d\", fillcolor=\"%s\"%s];\n", bw_state_name(t->state),
                          t->prio, fill_for(e, i), g->deadlocked[i] ? ", color=\"#c00000\", penwidth=2" : "");
        }
        bw_buf_puts(b, "  }\n");
    }
    for (size_t i = 0; i < s->nthreads; i++) {
        bw_waitkind w = (bw_waitkind)g->wait[i];
        if (w != BW_WAIT_AND && w != BW_WAIT_OR) continue;
        const bw_thread *t = &s->threads[i];
        int any = 0;
        for (uint32_t x = g->edge_start[i]; x < g->edge_start[i + 1]; x++) {
            const bw_edge *ed = &g->edges[x];
            if (!ed->likely && w == BW_WAIT_OR) continue;
            any = 1;
            const bw_thread *u = &s->threads[ed->to];
            int red = g->deadlocked[i] && g->deadlocked[ed->to];
            bw_buf_printf(b, "  t%d_%d -> t%d_%d [label=\"%s\"%s];\n", t->pid, t->tid, u->pid, u->tid,
                          bw_edge_kind_name((bw_edge_kind)ed->kind),
                          red ? ", color=\"#c00000\", penwidth=2" : "");
        }
        if (!any && g->edge_start[i] < g->edge_start[i + 1]) {
            const bw_edge *ed = &g->edges[g->edge_start[i]];
            const bw_thread *u = &s->threads[ed->to];
            bw_buf_printf(b, "  t%d_%d -> t%d_%d [label=\"%s (any thread)\", style=dashed];\n",
                          t->pid, t->tid, u->pid, u->tid, bw_edge_kind_name((bw_edge_kind)ed->kind));
        }
    }
    bw_buf_puts(b, "}\n");
    free(keep);
}

void bw_emit_send_dot(bw_buf *b, const bw_engine *e)
{
    const bw_snapshot *s = &e->cur;
    bw_buf_puts(b, "digraph send_hierarchy {\n  rankdir=TB;\n  node [shape=box, style=\"rounded,filled\", "
                   "fillcolor=\"#eef3fb\", fontname=\"Helvetica\", fontsize=10];\n"
                   "  edge [fontname=\"Helvetica\", fontsize=9];\n");
    int maxl = -1;
    for (size_t i = 0; i < e->nlevels; i++)
        if (e->levels[i] > maxl) maxl = e->levels[i];
    for (int l = 0; l <= maxl; l++) {
        bw_buf_puts(b, "  { rank=same;");
        for (size_t i = 0; i < e->nlevels; i++)
            if (e->levels[i] == l) bw_buf_printf(b, " p%d;", e->levels_pid[i]);
        bw_buf_puts(b, " }\n");
    }
    for (size_t i = 0; i < e->nlevels; i++) {
        bw_buf_printf(b, "  p%d [label=\"", e->levels_pid[i]);
        bw_buf_dot_str(b, bw_proc_name(s, e->levels_pid[i]));
        bw_buf_printf(b, "\\npid %d  L%d\"];\n", e->levels_pid[i], e->levels[i]);
    }
    for (size_t k = 0; k < e->nsend; k++) {
        const bw_sendedge *se = &e->send[k];
        int viol = 0;
        for (size_t f = 0; f < e->nfind; f++) {
            const bw_finding *x = &e->findings[f];
            if (x->kind != BW_F_HIERARCHY) continue;
            int a = 0, c = 0;
            for (size_t p = 0; p < x->npids; p++) {
                a |= x->pids[p] == se->from;
                c |= x->pids[p] == se->to;
            }
            viol |= a && c;
        }
        bw_buf_printf(b, "  p%d -> p%d [label=\"%" PRIu64 "\"%s];\n", se->from, se->to, se->count,
                      viol ? ", color=\"#c00000\", penwidth=2, fontcolor=\"#c00000\"" : "");
    }
    bw_buf_puts(b, "}\n");
}

void bw_emit(bw_buf *b, const bw_engine *e, bw_format fmt, int verbose)
{
    switch (fmt) {
    case BW_FMT_TEXT: bw_emit_text(b, e, verbose); break;
    case BW_FMT_JSON: bw_emit_json(b, e); break;
    case BW_FMT_DOT: bw_emit_dot(b, e); break;
    case BW_FMT_SENDDOT: bw_emit_send_dot(b, e); break;
    }
}
