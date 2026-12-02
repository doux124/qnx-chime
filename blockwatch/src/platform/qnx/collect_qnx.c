/* SPDX-License-Identifier: Apache-2.0
 *
 * collect_qnx.c: live snapshot of every thread on a QNX 8.0 system, using
 * the QNX 8.0 introspection API (libintrospection, <sys/introspection.h>).
 *
 * For each process:   introspection_get_proc_info(), _get_process_name()
 * For each thread:    introspection_get_thread_status() -> debug_thread_t,
 *                     whose `blocked` union names what the thread waits on:
 *                       STATE_SEND/REPLY  blocked.connect.{pid,chid,coid,scoid}
 *                       STATE_RECEIVE     blocked.channel.chid
 *                       STATE_MUTEX etc.  blocked.sync.{id,sync}
 *                       STATE_JOIN        blocked.join.tid
 * Mutex owners:       introspection_read_process_memory() of the sync_t,
 *                     whose __owner field holds the owner's thread ID.
 * Thread names:       DCMD_PROC_THREADCTL / _NTO_TCTL_NAME on /proc/<pid>/ctl.
 *
 * Needs PROCMGR_AID_XPROCESS_QUERY (and _XPROCESS_MEM_READ for mutex
 * owners) to look at other processes; root has both.
 *
 * [verify on target] marks assumptions to confirm against the 8.0 headers.
 */
#include "bw/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <devctl.h>
#include <sys/debug.h>
#include <sys/introspection.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/states.h>

const char *bw_platform_name(void) { return "qnx"; }
int bw_live_supported(void) { return 1; }
int32_t bw_self_pid(void) { return (int32_t)getpid(); }

uint64_t bw_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* QNX 8.0 defines STATE_* as macros (<sys/states.h>); some 7.x states
 * (STACK, WAITTHREAD, NET_*) are gone and MQ/RWLOCK/BARRIER/PIPE are new, so
 * every case is guarded. */
static bw_state map_state(unsigned st)
{
    switch (st) {
    case STATE_DEAD: return BW_ST_DEAD;
    case STATE_RUNNING: return BW_ST_RUNNING;
    case STATE_READY: return BW_ST_READY;
    case STATE_STOPPED: return BW_ST_STOPPED;
    case STATE_SEND: return BW_ST_SEND;
    case STATE_RECEIVE: return BW_ST_RECEIVE;
    case STATE_REPLY: return BW_ST_REPLY;
#ifdef STATE_STACK
    case STATE_STACK: return BW_ST_STACK;
#endif
#ifdef STATE_WAITTHREAD
    case STATE_WAITTHREAD: return BW_ST_WAITTHREAD;
#endif
    case STATE_WAITPAGE: return BW_ST_WAITPAGE;
    case STATE_SIGSUSPEND: return BW_ST_SIGSUSPEND;
    case STATE_SIGWAITINFO: return BW_ST_SIGWAITINFO;
    case STATE_NANOSLEEP: return BW_ST_NANOSLEEP;
    case STATE_MUTEX: return BW_ST_MUTEX;
    case STATE_CONDVAR: return BW_ST_CONDVAR;
    case STATE_JOIN: return BW_ST_JOIN;
    case STATE_INTR: return BW_ST_INTR;
    case STATE_SEM: return BW_ST_SEM;
    case STATE_WAITCTX: return BW_ST_WAITCTX;
#ifdef STATE_NET_SEND
    case STATE_NET_SEND: return BW_ST_NET_SEND;
#endif
#ifdef STATE_NET_REPLY
    case STATE_NET_REPLY: return BW_ST_NET_REPLY;
#endif
#ifdef STATE_MQ_SEND
    case STATE_MQ_SEND: return BW_ST_MQ_SEND;
#endif
#ifdef STATE_MQ_RECEIVE
    case STATE_MQ_RECEIVE: return BW_ST_MQ_RECEIVE;
#endif
#ifdef STATE_RWLOCK_READ
    case STATE_RWLOCK_READ: return BW_ST_RWLOCK_READ;
#endif
#ifdef STATE_RWLOCK_WRITE
    case STATE_RWLOCK_WRITE: return BW_ST_RWLOCK_WRITE;
#endif
#ifdef STATE_BARRIER
    case STATE_BARRIER: return BW_ST_BARRIER;
#endif
    default: return BW_ST_UNKNOWN; /* e.g. STATE_PIPE: treated as an external wait */
    }
}

/* Mutex owner from the sync_t in the target's memory.  Observed on QNX 8.0
 * (SDP 8.0, microkernel 2.8): __owner & _NTO_SYNC_OWNER_MASK holds
 * ((owner pid & 0x7fff) << 16) | owner tid, with _NTO_SYNC_WAITING set when
 * contended.  The owning process is resolved after the whole snapshot is
 * collected (resolve_mutex_owners), so process-shared mutexes work too. */
#define BW_OWNER_UNRESOLVED (-1)
static void decode_mutex_owner(bw_thread *t, pid64_t pid, uint64_t mutex_addr)
{
    sync_t sy;
    if (!mutex_addr) return;
    int n = introspection_read_process_memory(pid, (uintptr_t)mutex_addr, &sy, sizeof sy);
    if (n != (int)sizeof sy) return;
    unsigned owner = (unsigned)sy.__owner & _NTO_SYNC_OWNER_MASK;
    if (owner == 0 || owner >= 0x7fff0000u) return; /* unlocked or special marker */
    unsigned tid = owner & 0xffffu, pidpart = owner >> 16;
    if (tid == 0) return;
    t->owner_tid = (int32_t)tid;
    if (pidpart == 0 || pidpart == ((unsigned)t->pid & 0x7fffu)) {
        t->owner_pid = t->pid;
    } else {
        t->owner_pid = BW_OWNER_UNRESOLVED;
        t->blk_coid = (int32_t)pidpart; /* scratch: resolved below */
    }
}

static void resolve_mutex_owners(bw_snapshot *s)
{
    for (size_t i = 0; i < s->nthreads; i++) {
        bw_thread *t = &s->threads[i];
        if (t->state != BW_ST_MUTEX || t->owner_pid != BW_OWNER_UNRESOLVED) continue;
        unsigned pidpart = (unsigned)t->blk_coid;
        t->blk_coid = 0;
        t->owner_pid = 0;
        int matches = 0;
        int32_t cand = 0;
        for (size_t k = 0; k < s->nprocs; k++)
            if (((unsigned)s->procs[k].pid & 0x7fffu) == pidpart) {
                cand = s->procs[k].pid;
                matches++;
            }
        if (matches == 1) t->owner_pid = cand;
        else t->owner_tid = 0; /* ambiguous: treat as unknown */
    }
}

static void thread_name(int ctl_fd, int tid, char *out, size_t n)
{
    out[0] = '\0';
    if (ctl_fd < 0) return;
    procfs_threadctl tctl;
    memset(&tctl, 0, sizeof tctl);
    tctl.cmd = _NTO_TCTL_NAME;
    tctl.tid = tid;
    struct _thread_name *tn = (struct _thread_name *)(void *)&tctl.data;
    tn->name_buf_len = (int)(sizeof tctl.data - sizeof *tn);
    tn->new_name_len = -1; /* get, don't set */
    if (devctl(ctl_fd, DCMD_PROC_THREADCTL, &tctl, sizeof tctl, NULL) != EOK) return;
    snprintf(out, n, "%s", tn->name_buf);
    for (char *c = out; *c; c++)
        if (*c == ' ' || *c == '\t') *c = '_';
}

int bw_live_collect(bw_snapshot *out, char *err, size_t errlen)
{
    pid64_t *pids = NULL;
    size_t npids = 0;
    int rc = EAGAIN;
    for (int tries = 0; tries < 8 && rc == EAGAIN; tries++)
        rc = introspection_allocate_and_get_all_pids(&pids, &npids);
    if (rc != EOK) {
        snprintf(err, errlen, "introspection_allocate_and_get_all_pids: %s", strerror(rc));
        return rc;
    }
    out->t_ns = bw_now_ns();
    int denied = 0;

    for (size_t i = 0; i < npids; i++) {
        pid64_t p = pids[i];
        debug_process_t pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        if (introspection_get_proc_info(p, &pinfo) != EOK) continue; /* exited */
        char path[256];
        if (introspection_get_process_name(p, path, sizeof path) < 0)
            snprintf(path, sizeof path, "pid%d", (int)pinfo.pid);
        bw_proc *bp = bw_snapshot_add_proc(out, (int32_t)pinfo.pid, path);
        if (!bp) {
            free(pids);
            snprintf(err, errlen, "out of memory");
            return ENOMEM;
        }
        bp->ppid = (int32_t)pinfo.parent;

        char ctl_path[64];
        snprintf(ctl_path, sizeof ctl_path, "/proc/%d/ctl", (int)pinfo.pid);
        int ctl_fd = open(ctl_path, O_RDONLY);

        unsigned tid = 1;
        for (;;) {
            debug_thread_t st;
            memset(&st, 0, sizeof st);
            int r = introspection_get_thread_status(p, tid, &st);
            if (r == EPERM) denied = 1;
            if (r != EOK) break; /* ESRCH: no thread with tid >= this one */
            bw_thread *t = bw_snapshot_add_thread(out);
            if (!t) {
                if (ctl_fd >= 0) close(ctl_fd);
                free(pids);
                snprintf(err, errlen, "out of memory");
                return ENOMEM;
            }
            t->pid = (int32_t)st.pid;
            t->tid = (int32_t)st.tid;
            t->prio = (int16_t)st.priority;
            t->real_prio = (int16_t)st.real_priority;
            t->policy = (int8_t)st.policy;
            t->state = map_state(st.state);
            t->last_cpu = (int16_t)st.last_cpu;
            t->last_chid = (int32_t)st.last_chid;
            t->sutime_ns = (uint64_t)st.sutime;
            switch (st.state) {
            case STATE_SEND:
            case STATE_REPLY:
                t->blk_pid = (int32_t)st.blocked.connect.pid;
                t->blk_chid = (int32_t)st.blocked.connect.chid;
                t->blk_coid = (int32_t)st.blocked.connect.coid;
                t->blk_scoid = (int32_t)st.blocked.connect.scoid;
                break;
            case STATE_RECEIVE:
                t->blk_chid = (int32_t)st.blocked.channel.chid;
                break;
            case STATE_MUTEX:
                t->blk_addr = (uint64_t)st.blocked.sync.sync; /* the mutex itself */
                if (!t->blk_addr) t->blk_addr = (uint64_t)st.blocked.sync.id;
                decode_mutex_owner(t, p, t->blk_addr);
                break;
            case STATE_CONDVAR:
            case STATE_SEM:
#ifdef STATE_RWLOCK_READ
            case STATE_RWLOCK_READ:
            case STATE_RWLOCK_WRITE:
#endif
#ifdef STATE_BARRIER
            case STATE_BARRIER:
#endif
                t->blk_addr = (uint64_t)st.blocked.sync.id;
                break;
            case STATE_JOIN:
                t->join_tid = (int32_t)st.blocked.join.tid;
                break;
            default:
                break;
            }
            thread_name(ctl_fd, (int)st.tid, t->name, sizeof t->name);
            tid = st.tid + 1;
        }
        if (ctl_fd >= 0) close(ctl_fd);
    }
    free(pids);
    resolve_mutex_owners(out);
    if (denied && out->nthreads == 0) {
        snprintf(err, errlen,
                 "permission denied: run as root, or grant PROCMGR_AID_XPROCESS_QUERY "
                 "(and PROCMGR_AID_XPROCESS_MEM_READ for mutex owners)");
        return EPERM;
    }
    return 0;
}
