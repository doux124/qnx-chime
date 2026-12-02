/* SPDX-License-Identifier: Apache-2.0
 *
 * daemon_qnx.c: blockwatch as a QNX resource manager.
 *
 *   /dev/blockwatch/report     text report        (cat it)
 *   /dev/blockwatch/json       JSON state         (host viewer, MCP server)
 *   /dev/blockwatch/dot        wait-for graph     (Graphviz)
 *   /dev/blockwatch/send.dot   send hierarchy     (Graphviz)
 *   /dev/blockwatch/alerts     alert stream: read() blocks until the next
 *                              confirmed finding (a deferred reply)
 *
 * QNX techniques used here:
 *   - resmgr_attach() + iofunc layer with an extended OCB, so each open()
 *     gets a consistent rendering of one sample;
 *   - a timer that delivers a *pulse* to our own channel drives sampling, at
 *     a priority chosen by the pulse (SIGEV_PULSE_INIT), so the monitor never
 *     outranks the real-time work it observes;
 *   - blocking reads on /alerts are *deferred replies*: we keep the rcvid and
 *     MsgReply() when an alert arrives, and handle unblock pulses;
 *   - DCMD_BLOCKWATCH_SUBSCRIBE stores a client's registered sigevent and
 *     MsgDeliverEvent()s it on every new alert, the non-blocking upward
 *     notification that the send hierarchy prescribes.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

struct bw_attr;
struct bw_ocb;
#define IOFUNC_ATTR_T struct bw_attr
#define IOFUNC_OCB_T  struct bw_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "bw/devctl.h"
#include "bw/platform.h"
#include "bw/scenario.h"

enum { N_REPORT, N_JSON, N_DOT, N_SENDDOT, N_ALERTS, N_COUNT };
static const char *const k_node_names[N_COUNT] = {"report", "json", "dot", "send.dot", "alerts"};

struct bw_attr {
    iofunc_attr_t attr; /* must be first */
    int           node;
};

struct bw_ocb {
    iofunc_ocb_t hdr;   /* must be first */
    char        *buf;   /* rendering for report/json/dot nodes */
    size_t       len;
    uint64_t     next_alert; /* alerts node: sequence number to read next */
};

#define MAX_ALERTS  256
#define MAX_WAITERS 64
#define MAX_SUBS    32

static struct {
    dispatch_t            *dpp;
    bw_daemon_opts         opts;
    bw_engine              eng;
    bw_snapshot            snap;
    struct bw_attr         attrs[N_COUNT];
    iofunc_mount_t         mount;
    iofunc_funcs_t         ocb_funcs;
    resmgr_connect_funcs_t cfuncs;
    resmgr_io_funcs_t      iofuncs;

    char    *alert_text[MAX_ALERTS]; /* ring, indexed by seq % MAX_ALERTS */
    uint64_t alert_seq;              /* next sequence number */

    struct { int rcvid; struct bw_ocb *ocb; size_t nbytes; } waiters[MAX_WAITERS];
    int nwaiters;
    struct { int rcvid; struct bw_ocb *ocb; struct sigevent ev; } subs[MAX_SUBS];
    int nsubs;

    timer_t  timer;
    int      pulse_code;
    int      self_coid;
    FILE    *rec;
    uint64_t rec_t0;
    uint32_t last_collect_us;
} G;

/* ---------------------------------------------------------------- alerts */

static size_t alerts_since(uint64_t *next, char *dst, size_t cap)
{
    size_t len = 0;
    uint64_t oldest = G.alert_seq > MAX_ALERTS ? G.alert_seq - MAX_ALERTS : 0;
    if (*next < oldest) *next = oldest; /* reader fell behind: skip ahead */
    while (*next < G.alert_seq) {
        const char *a = G.alert_text[*next % MAX_ALERTS];
        size_t n = a ? strlen(a) : 0;
        if (len + n > cap) break;
        if (n) memcpy(dst + len, a, n);
        len += n;
        (*next)++;
    }
    return len;
}

static void wake_waiters(void)
{
    char buf[4096];
    int keep = 0;
    for (int i = 0; i < G.nwaiters; i++) {
        size_t cap = G.waiters[i].nbytes < sizeof buf ? G.waiters[i].nbytes : sizeof buf;
        size_t n = alerts_since(&G.waiters[i].ocb->next_alert, buf, cap);
        if (n == 0) {
            G.waiters[keep++] = G.waiters[i];
            continue;
        }
        MsgReply(G.waiters[i].rcvid, (long)n, buf, n);
    }
    G.nwaiters = keep;

    for (int i = 0; i < G.nsubs; i++) {
        if (MsgDeliverEvent(G.subs[i].rcvid, &G.subs[i].ev) == -1 && errno == ESRCH) {
            G.subs[i] = G.subs[--G.nsubs]; /* client went away */
            i--;
        }
    }
}

static void push_alert(const char *line)
{
    char **slot = &G.alert_text[G.alert_seq % MAX_ALERTS];
    free(*slot);
    *slot = strdup(line);
    G.alert_seq++;
}

/* ---------------------------------------------------------------- sample */

static void do_sample(void)
{
    char err[256];
    uint64_t t0 = bw_now_ns();
    bw_snapshot_clear(&G.snap);
    int rc = bw_live_collect(&G.snap, err, sizeof err);
    G.last_collect_us = (uint32_t)((bw_now_ns() - t0) / 1000u);
    if (rc) {
        if (G.opts.verbose) fprintf(stderr, "blockwatch: %s\n", err);
        return;
    }
    if (G.rec) {
        if (!G.rec_t0) G.rec_t0 = G.snap.t_ns;
        bw_scenario_write(G.rec, &G.snap, G.rec_t0);
        fflush(G.rec);
    }
    int fresh = bw_engine_update(&G.eng, &G.snap);
    if (fresh <= 0) return;
    bw_buf b;
    bw_buf_init(&b);
    for (size_t k = 0; k < G.eng.nfind; k++) {
        const bw_finding *f = &G.eng.findings[k];
        if (!f->fresh) continue;
        bw_buf_reset(&b);
        bw_emit_alert(&b, &G.eng, f);
        if (b.data) {
            push_alert(b.data);
            if (G.opts.verbose) fputs(b.data, stderr);
        }
    }
    bw_buf_free(&b);
    wake_waiters();
}

static int on_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    do_sample();
    return 0;
}

static int set_period(uint32_t ms)
{
    if (ms == 0) ms = 1;
    struct itimerspec its;
    its.it_value.tv_sec = ms / 1000;
    its.it_value.tv_nsec = (long)(ms % 1000) * 1000000L;
    its.it_interval = its.it_value;
    if (timer_settime(G.timer, 0, &its, NULL) == -1) return errno;
    G.opts.period_ms = ms;
    return EOK;
}

/* ---------------------------------------------------------------- iofunc */

static IOFUNC_OCB_T *bw_ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    (void)ctp;
    struct bw_ocb *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    o->next_alert = G.alert_seq; /* new readers see future alerts only */
    if (attr->node != N_ALERTS) {
        bw_buf b;
        bw_buf_init(&b);
        switch (attr->node) {
        case N_REPORT: bw_emit_text(&b, &G.eng, 1); break;
        case N_JSON: bw_emit_json(&b, &G.eng); break;
        case N_DOT: bw_emit_dot(&b, &G.eng); break;
        case N_SENDDOT: bw_emit_send_dot(&b, &G.eng); break;
        }
        o->buf = bw_buf_take(&b, &o->len);
    }
    return o;
}

static void bw_ocb_free(IOFUNC_OCB_T *o)
{
    for (int i = 0; i < G.nwaiters; i++)
        if (G.waiters[i].ocb == o) G.waiters[i--] = G.waiters[--G.nwaiters];
    for (int i = 0; i < G.nsubs; i++)
        if (G.subs[i].ocb == o) G.subs[i--] = G.subs[--G.nsubs];
    free(o->buf);
    free(o);
}

static int bw_io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_read_verify(ctp, msg, (iofunc_ocb_t *)ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t want = _IO_READ_GET_NBYTES(msg);

    if (ocb->hdr.attr->node == N_ALERTS) {
        char buf[4096];
        size_t cap = want < sizeof buf ? want : sizeof buf;
        size_t n = alerts_since(&ocb->next_alert, buf, cap);
        if (n) {
            MsgReply(ctp->rcvid, (long)n, buf, n);
            return _RESMGR_NOREPLY;
        }
        if (ocb->hdr.ioflag & O_NONBLOCK) return EAGAIN;
        if (G.nwaiters >= MAX_WAITERS) return EAGAIN;
        /* Deferred reply: keep the client REPLY-blocked until an alert. */
        G.waiters[G.nwaiters].rcvid = ctp->rcvid;
        G.waiters[G.nwaiters].ocb = ocb;
        G.waiters[G.nwaiters].nbytes = want;
        G.nwaiters++;
        return _RESMGR_NOREPLY;
    }

    off_t off = ocb->hdr.offset;
    size_t left = (off >= 0 && (size_t)off < ocb->len) ? ocb->len - (size_t)off : 0;
    size_t n = want < left ? want : left;
    MsgReply(ctp->rcvid, (long)n, ocb->buf ? ocb->buf + off : NULL, n);
    ocb->hdr.offset += (off_t)n;
    if (n) ocb->hdr.attr->attr.flags |= IOFUNC_ATTR_ATIME;
    return _RESMGR_NOREPLY;
}

/* A client blocked in read() on /alerts was interrupted (signal, timeout).
 * [verify on target] ctp->rcvid identifies the unblocking client. */
static int bw_io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    (void)msg; (void)ocb;
    for (int i = 0; i < G.nwaiters; i++) {
        if (G.waiters[i].rcvid == ctp->rcvid) {
            MsgError(ctp->rcvid, EINTR);
            G.waiters[i] = G.waiters[--G.nwaiters];
            return _RESMGR_NOREPLY;
        }
    }
    return iofunc_unblock_default(ctp, msg, (iofunc_ocb_t *)ocb);
}

static int bw_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_devctl_default(ctp, msg, (iofunc_ocb_t *)ocb);
    if (st != _RESMGR_DEFAULT) return st;
    void *data = _DEVCTL_DATA(msg->i);

    switch (msg->i.dcmd) {
    case DCMD_BLOCKWATCH_SUBSCRIBE:
        if (msg->i.nbytes < sizeof(struct sigevent)) return EINVAL;
        if (G.nsubs >= MAX_SUBS) return ENOSPC;
        G.subs[G.nsubs].rcvid = ctp->rcvid;
        G.subs[G.nsubs].ocb = ocb;
        memcpy(&G.subs[G.nsubs].ev, data, sizeof(struct sigevent));
        G.nsubs++;
        memset(&msg->o, 0, sizeof msg->o);
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);

    case DCMD_BLOCKWATCH_STATS: {
        struct bw_stats s;
        memset(&s, 0, sizeof s);
        s.samples = G.eng.nsamples;
        s.alerts_total = G.eng.alerts_total;
        s.t_ns = G.eng.cur.t_ns;
        s.procs = (uint32_t)G.eng.cur.nprocs;
        s.threads = (uint32_t)G.eng.cur.nthreads;
        for (size_t i = 0; i < G.eng.graph.n; i++) {
            if (G.eng.graph.wait[i] == BW_WAIT_AND || G.eng.graph.wait[i] == BW_WAIT_OR) s.blocked++;
            if (G.eng.graph.deadlocked[i]) s.deadlocked++;
        }
        s.findings = (uint32_t)G.eng.nfind;
        for (size_t k = 0; k < G.eng.nfind; k++) s.confirmed += G.eng.findings[k].confirmed != 0;
        s.period_ms = G.opts.period_ms;
        s.last_collect_us = G.last_collect_us;
        memset(&msg->o, 0, sizeof msg->o);
        msg->o.nbytes = sizeof s;
        memcpy(data, &s, sizeof s);
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof s);
    }

    case DCMD_BLOCKWATCH_SET_PERIOD: {
        if (msg->i.nbytes < sizeof(uint32_t)) return EINVAL;
        uint32_t ms;
        memcpy(&ms, data, sizeof ms);
        int rc = set_period(ms);
        if (rc != EOK) return rc;
        memset(&msg->o, 0, sizeof msg->o);
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);
    }
    default:
        return ENOTTY;
    }
}

/* ------------------------------------------------------------------ main */

static volatile sig_atomic_t g_stop;
static void on_term(int sig) { (void)sig; g_stop = 1; }

int bw_daemon_run(const bw_daemon_opts *o)
{
    memset(&G, 0, sizeof G);
    G.opts = *o;
    if (!G.opts.mountpoint) G.opts.mountpoint = "/dev/blockwatch";
    if (!G.opts.period_ms) G.opts.period_ms = 250;
    bw_engine_init(&G.eng, &G.opts.cfg);
    bw_snapshot_init(&G.snap);

    if (G.opts.record_path && !(G.rec = fopen(G.opts.record_path, "w"))) {
        fprintf(stderr, "blockwatch: %s: %s\n", G.opts.record_path, strerror(errno));
        return errno;
    }

    if (!(G.dpp = dispatch_create())) {
        perror("blockwatch: dispatch_create");
        return errno;
    }

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &G.cfuncs, _RESMGR_IO_NFUNCS, &G.iofuncs);
    G.iofuncs.read = bw_io_read;
    G.iofuncs.devctl = bw_io_devctl;
    G.iofuncs.unblock = bw_io_unblock;
    G.ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
    G.ocb_funcs.ocb_calloc = bw_ocb_calloc;
    G.ocb_funcs.ocb_free = bw_ocb_free;
    G.mount.funcs = &G.ocb_funcs;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 4096;
    for (int i = 0; i < N_COUNT; i++) {
        char path[256];
        snprintf(path, sizeof path, "%s/%s", G.opts.mountpoint, k_node_names[i]);
        iofunc_attr_init(&G.attrs[i].attr, S_IFREG | 0444, NULL, NULL);
        G.attrs[i].attr.mount = &G.mount;
        G.attrs[i].node = i;
        if (resmgr_attach(G.dpp, &rattr, path, _FTYPE_ANY, 0, &G.cfuncs, &G.iofuncs,
                          &G.attrs[i]) == -1) {
            fprintf(stderr, "blockwatch: resmgr_attach(%s): %s\n", path, strerror(errno));
            return errno;
        }
    }

    /* Sampling clock: a periodic timer that sends us a pulse at opts.priority. */
    G.pulse_code = pulse_attach(G.dpp, MSG_FLAG_ALLOC_PULSE, 0, on_pulse, NULL);
    G.self_coid = message_connect(G.dpp, MSG_FLAG_SIDE_CHANNEL);
    if (G.pulse_code == -1 || G.self_coid == -1) {
        perror("blockwatch: pulse_attach/message_connect");
        return errno;
    }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, G.self_coid, G.opts.priority, G.pulse_code, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &G.timer) == -1) {
        perror("blockwatch: timer_create");
        return errno;
    }
    int rc = set_period(G.opts.period_ms);
    if (rc != EOK) {
        fprintf(stderr, "blockwatch: timer_settime: %s\n", strerror(rc));
        return rc;
    }

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    fprintf(stderr, "blockwatch: serving %s/{report,json,dot,send.dot,alerts}, sampling every "
                    "%u ms at priority %d\n",
            G.opts.mountpoint, G.opts.period_ms, G.opts.priority);

    dispatch_context_t *ctp = dispatch_context_alloc(G.dpp);
    if (!ctp) {
        perror("blockwatch: dispatch_context_alloc");
        return errno;
    }
    while (!g_stop) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (!c) {
            if (errno == EINTR) continue;
            perror("blockwatch: dispatch_block");
            break;
        }
        ctp = c;
        dispatch_handler(ctp);
    }
    timer_delete(G.timer);
    if (G.rec) fclose(G.rec);
    bw_engine_free(&G.eng);
    bw_snapshot_free(&G.snap);
    return 0;
}
