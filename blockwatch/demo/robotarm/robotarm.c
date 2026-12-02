/* SPDX-License-Identifier: Apache-2.0
 *
 * robotarm: a small multi-process "robot arm" controller for QNX 8.0, used
 * to demonstrate Blockwatch.  One binary, one role per process:
 *
 *   robotarm log [--fixed-priority] [--cpu N] [--work-us N]
 *   robotarm act [--bug=cycle|latent]
 *   robotarm ctl [--hz N] [--prio P]
 *   robotarm hmi
 *   robotarm hog [--prio P] [--cpu N] [--duty PCT]
 *   robotarm abba
 *
 * Invoked through a symlink named arm_log, arm_act, arm_ctl, arm_hmi,
 * cpu_hog or abba, the role comes from argv[0], so every process shows up
 * in pidin and Blockwatch under its own name (run_demo.sh sets that up).
 *
 * Send hierarchy (messages flow downward only):
 *
 *        arm_hmi                 sends setpoints
 *           |
 *        arm_ctl   <- 100 Hz timer pulse at prio 40 drives the control loop
 *         /    \
 *   arm_act    arm_log
 *
 * arm_act reports faults upward with MsgDeliverEvent() of a pulse that
 * arm_ctl registered: never with MsgSend().  The injected bugs break that:
 *
 *   act --bug=cycle    MsgSend()s the fault to arm_ctl while arm_ctl waits for
 *                      its reply: a real deadlock within about half a second.
 *   act --bug=latent   a helper thread MsgSend()s faults upward: it works, until
 *                      it doesn't.  Blockwatch flags the send-graph cycle.
 *   log --fixed-priority  the log channel is created with
 *                      _NTO_CHF_FIXED_PRIORITY, so the log thread does not
 *                      inherit arm_ctl's priority; with `hog` on the same CPU
 *                      the control loop is stuck behind a preempted thread.
 *   abba               two threads take two mutexes in opposite order.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#define ARM_MSG_BASE (_IO_MAX + 0x100)
enum {
    MSG_CMD = ARM_MSG_BASE,
    MSG_LOG,
    MSG_SETPOINT,
    MSG_FAULT,
    MSG_REGISTER_FAULT_EVENT,
};
enum { PULSE_TICK = _PULSE_CODE_MINAVAIL, PULSE_FAULT, PULSE_WAKE };

typedef struct {
    uint16_t type;
    uint16_t subtype;
    int32_t  value;
    int64_t  t_ns;
} arm_msg_t;

typedef struct {
    uint16_t        type;
    uint16_t        subtype;
    struct sigevent ev;
} arm_reg_msg_t;

typedef struct {
    int64_t loops;
    int64_t max_late_us;
    int32_t setpoint;
    int32_t position;
    int32_t faults;
} arm_status_t;

typedef union {
    uint16_t      type;
    struct _pulse pulse;
    arm_msg_t     m;
    arm_reg_msg_t reg;
} arm_rx_t;

/* ---------------------------------------------------------------- helpers */

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void spin_us(long us)
{
    int64_t end = now_ns() + us * 1000LL;
    while (now_ns() < end) {}
}

static void set_prio(int policy, int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), policy, &sp);
    if (rc != EOK) fprintf(stderr, "robotarm: pthread_setschedparam(%d): %s\n", prio, strerror(rc));
}

static void pin_cpu(int cpu)
{
    if (cpu < 0) return;
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << cpu)) == -1)
        perror("robotarm: ThreadCtl(_NTO_TCTL_RUNMASK)");
}

static int g_optstart = 2; /* 1 when the role comes from argv[0] */

static const char *opt_str(int argc, char **argv, const char *name)
{
    size_t n = strlen(name);
    for (int i = g_optstart; i < argc; i++) {
        if (!strncmp(argv[i], name, n) && argv[i][n] == '=') return argv[i] + n + 1;
        if (!strcmp(argv[i], name) && i + 1 < argc && argv[i + 1][0] != '-') return argv[i + 1];
    }
    return NULL;
}

static int opt_flag(int argc, char **argv, const char *name)
{
    for (int i = g_optstart; i < argc; i++)
        if (!strcmp(argv[i], name)) return 1;
    return 0;
}

static long opt_long(int argc, char **argv, const char *name, long def)
{
    const char *v = opt_str(argc, argv, name);
    return v ? strtol(v, NULL, 10) : def;
}

static int open_server(const char *name)
{
    for (int tries = 0; tries < 100; tries++) {
        int coid = name_open(name, 0);
        if (coid != -1) return coid;
        usleep(100000);
    }
    fprintf(stderr, "robotarm: cannot find server '%s'\n", name);
    exit(1);
}

/* Handles the housekeeping messages every name_attach() server receives.
 * Returns 1 if the message was consumed. */
static int housekeeping(int rcvid, arm_rx_t *rx)
{
    if (rcvid == 0) {
        if (rx->pulse.code == _PULSE_CODE_DISCONNECT) {
            ConnectDetach(rx->pulse.scoid);
            return 1;
        }
        return rx->pulse.code < _PULSE_CODE_MINAVAIL;
    }
    if (rx->type == _IO_CONNECT) {
        MsgReply(rcvid, EOK, NULL, 0);
        return 1;
    }
    if (rx->type > _IO_BASE && rx->type <= _IO_MAX) {
        MsgError(rcvid, ENOSYS);
        return 1;
    }
    return 0;
}

/* -------------------------------------------------------------------- log */

static int role_log(int argc, char **argv)
{
    int fixed = opt_flag(argc, argv, "--fixed-priority");
    long work = opt_long(argc, argv, "--work-us", 3000);
    pin_cpu((int)opt_long(argc, argv, "--cpu", -1));
    set_prio(SCHED_RR, 10);
    pthread_setname_np(pthread_self(), "log");

    unsigned flags = _NTO_CHF_DISCONNECT;
    if (fixed) flags |= _NTO_CHF_FIXED_PRIORITY; /* the bug: no client-driven priority */
    int chid = ChannelCreate(flags);
    if (chid == -1) {
        perror("robotarm log: ChannelCreate");
        return 1;
    }
    dispatch_t *dpp = dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK);
    name_attach_t *att = dpp ? name_attach(dpp, "arm_log", 0) : NULL;
    if (!att) {
        perror("robotarm log: name_attach");
        return 1;
    }
    printf("arm_log: ready%s\n", fixed ? " (channel has _NTO_CHF_FIXED_PRIORITY)" : "");
    fflush(stdout);
    for (;;) {
        arm_rx_t rx;
        int rcvid = MsgReceive(att->chid, &rx, sizeof rx, NULL);
        if (rcvid == -1 || housekeeping(rcvid, &rx) || rcvid == 0) continue;
        if (rx.type == MSG_LOG) {
            spin_us(work); /* format + flush a log record */
            MsgReply(rcvid, EOK, NULL, 0);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}

/* -------------------------------------------------------------------- act */

static int g_ctl_coid = -1;
static pthread_mutex_t g_rep_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rep_cond = PTHREAD_COND_INITIALIZER;
static int g_rep_pending;

static void *fault_reporter(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "fault-reporter");
    for (;;) {
        pthread_mutex_lock(&g_rep_lock);
        while (!g_rep_pending) pthread_cond_wait(&g_rep_cond, &g_rep_lock);
        g_rep_pending = 0;
        pthread_mutex_unlock(&g_rep_lock);
        arm_msg_t f = {.type = MSG_FAULT, .value = 1, .t_ns = now_ns()};
        MsgSend(g_ctl_coid, &f, sizeof f, NULL, 0); /* upward MsgSend: the latent bug */
    }
    return NULL;
}

static int role_act(int argc, char **argv)
{
    const char *bug = opt_str(argc, argv, "--bug");
    int cycle = bug && !strcmp(bug, "cycle");
    int latent = bug && !strcmp(bug, "latent");
    set_prio(SCHED_RR, 12);
    pthread_setname_np(pthread_self(), "act");
    name_attach_t *att = name_attach(NULL, "arm_act", 0);
    if (!att) {
        perror("robotarm act: name_attach");
        return 1;
    }
    if (latent) {
        g_ctl_coid = open_server("arm_ctl");
        pthread_t th;
        pthread_create(&th, NULL, fault_reporter, NULL);
    }
    printf("arm_act: ready (fault reporting: %s)\n",
           cycle ? "MsgSend upward [BUG: cycle]"
                 : latent ? "MsgSend upward from a helper thread [BUG: latent]"
                          : "MsgDeliverEvent pulse (correct)");
    fflush(stdout);

    int fault_rcvid = 0;
    struct sigevent fault_ev;
    int have_ev = 0;
    int32_t position = 0;
    long ncmd = 0;
    for (;;) {
        arm_rx_t rx;
        int rcvid = MsgReceive(att->chid, &rx, sizeof rx, NULL);
        if (rcvid == -1 || housekeeping(rcvid, &rx) || rcvid == 0) continue;
        switch (rx.type) {
        case MSG_REGISTER_FAULT_EVENT:
            fault_rcvid = rcvid; /* stays valid for MsgDeliverEvent() after the reply */
            fault_ev = rx.reg.ev;
            have_ev = 1;
            MsgReply(rcvid, EOK, NULL, 0);
            break;
        case MSG_CMD: {
            spin_us(200); /* drive the motor */
            position += (rx.m.value - position) / 4;
            if (++ncmd % 50 == 0) { /* a sensor glitch: report a fault */
                if (cycle) {
                    if (g_ctl_coid == -1) g_ctl_coid = open_server("arm_ctl");
                    arm_msg_t f = {.type = MSG_FAULT, .value = 1, .t_ns = now_ns()};
                    /* BUG: arm_ctl is REPLY-blocked on us right now. */
                    MsgSend(g_ctl_coid, &f, sizeof f, NULL, 0);
                } else if (latent) {
                    pthread_mutex_lock(&g_rep_lock);
                    g_rep_pending = 1;
                    pthread_cond_signal(&g_rep_cond);
                    pthread_mutex_unlock(&g_rep_lock);
                } else if (have_ev) {
                    MsgDeliverEvent(fault_rcvid, &fault_ev); /* correct: never blocks */
                }
            }
            MsgReply(rcvid, EOK, &position, sizeof position);
            break;
        }
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}

/* -------------------------------------------------------------------- ctl */

static int role_ctl(int argc, char **argv)
{
    long hz = opt_long(argc, argv, "--hz", 100);
    int prio = (int)opt_long(argc, argv, "--prio", 40);
    set_prio(SCHED_RR, 15);
    pthread_setname_np(pthread_self(), "ctl-loop");
    name_attach_t *att = name_attach(NULL, "arm_ctl", 0);
    if (!att) {
        perror("robotarm ctl: name_attach");
        return 1;
    }
    int self = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    int act = open_server("arm_act");
    int log = open_server("arm_log");

    /* Ask arm_act to notify us of faults with a pulse, never a message. */
    arm_reg_msg_t reg;
    memset(&reg, 0, sizeof reg);
    reg.type = MSG_REGISTER_FAULT_EVENT;
    SIGEV_PULSE_INIT(&reg.ev, self, prio - 10, PULSE_FAULT, 0);
    if (MsgRegisterEvent(&reg.ev, act) == -1) perror("robotarm ctl: MsgRegisterEvent");
    MsgSend(act, &reg, sizeof reg, NULL, 0);

    /* The control loop clock: a periodic timer pulse at the loop priority. */
    struct sigevent tick;
    SIGEV_PULSE_INIT(&tick, self, prio, PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &tick, &tid) == -1) {
        perror("robotarm ctl: timer_create");
        return 1;
    }
    long period_ns = 1000000000L / (hz > 0 ? hz : 100);
    struct itimerspec its = {{0, period_ns}, {0, period_ns}};
    timer_settime(tid, 0, &its, NULL);
    int64_t next = now_ns() + period_ns;

    arm_status_t st;
    memset(&st, 0, sizeof st);
    printf("arm_ctl: control loop at %ld Hz, prio %d\n", hz, prio);
    fflush(stdout);
    for (;;) {
        arm_rx_t rx;
        int rcvid = MsgReceive(att->chid, &rx, sizeof rx, NULL);
        if (rcvid == -1) continue;
        if (rcvid == 0) {
            if (rx.pulse.code == PULSE_TICK) {
                int64_t late = (now_ns() - next) / 1000;
                if (late > st.max_late_us) st.max_late_us = late;
                next += period_ns;
                arm_msg_t cmd = {.type = MSG_CMD, .value = st.setpoint, .t_ns = now_ns()};
                MsgSend(act, &cmd, sizeof cmd, &st.position, sizeof st.position);
                if (++st.loops % 10 == 0) {
                    arm_msg_t lg = {.type = MSG_LOG, .value = st.position, .t_ns = now_ns()};
                    MsgSend(log, &lg, sizeof lg, NULL, 0);
                }
            } else if (rx.pulse.code == PULSE_FAULT) {
                st.faults++;
            } else {
                housekeeping(rcvid, &rx);
            }
            continue;
        }
        if (housekeeping(rcvid, &rx)) continue;
        switch (rx.type) {
        case MSG_SETPOINT:
            st.setpoint = rx.m.value;
            MsgReply(rcvid, EOK, &st, sizeof st);
            st.max_late_us = 0;
            break;
        case MSG_FAULT: /* only reached with the buggy reporters */
            st.faults++;
            spin_us(20000); /* re-home the arm before acknowledging (20 ms) */
            MsgReply(rcvid, EOK, NULL, 0);
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}

/* -------------------------------------------------------------------- hmi */

static int role_hmi(int argc, char **argv)
{
    (void)argc; (void)argv;
    set_prio(SCHED_RR, 20);
    pthread_setname_np(pthread_self(), "hmi");
    int ctl = open_server("arm_ctl");
    int32_t sp = 0;
    for (long i = 0;; i++) {
        sp = (i / 10) % 2 ? 1000 : -1000;
        arm_msg_t m = {.type = MSG_SETPOINT, .value = sp, .t_ns = now_ns()};
        arm_status_t st;
        int64_t t0 = now_ns();
        if (MsgSend(ctl, &m, sizeof m, &st, sizeof st) == -1) {
            perror("arm_hmi: MsgSend");
            return 1;
        }
        printf("arm_hmi: loops %6lld  setpoint %5d  position %5d  worst loop lateness %5lld us  "
               "faults %d  (reply in %lld us)\n",
               (long long)st.loops, st.setpoint, st.position, (long long)st.max_late_us, st.faults,
               (long long)((now_ns() - t0) / 1000));
        fflush(stdout);
        usleep(500000);
    }
}

/* -------------------------------------------------------------------- hog */

static int role_hog(int argc, char **argv)
{
    int prio = (int)opt_long(argc, argv, "--prio", 25);
    long duty = opt_long(argc, argv, "--duty", 95);
    pin_cpu((int)opt_long(argc, argv, "--cpu", 0));
    set_prio(SCHED_FIFO, prio);
    pthread_setname_np(pthread_self(), "hog");
    printf("cpu_hog: %ld%% busy at prio %d\n", duty, prio);
    fflush(stdout);
    for (;;) {
        spin_us(duty * 100);           /* busy for duty% of 10 ms */
        usleep((useconds_t)((100 - duty) * 100));
    }
    return 0;
}

/* ------------------------------------------------------------------- abba */

static pthread_mutex_t g_a = PTHREAD_MUTEX_INITIALIZER, g_b = PTHREAD_MUTEX_INITIALIZER;

static void *abba_thread(void *arg)
{
    int first_a = arg != NULL;
    pthread_setname_np(pthread_self(), first_a ? "planner" : "safety");
    for (;;) {
        pthread_mutex_lock(first_a ? &g_a : &g_b);
        usleep(20000);
        pthread_mutex_lock(first_a ? &g_b : &g_a); /* BUG: opposite lock order */
        pthread_mutex_unlock(first_a ? &g_b : &g_a);
        pthread_mutex_unlock(first_a ? &g_a : &g_b);
        usleep(1000);
    }
    return NULL;
}

static int role_abba(void)
{
    pthread_t t1, t2;
    pthread_create(&t1, NULL, abba_thread, (void *)1);
    pthread_create(&t2, NULL, abba_thread, NULL);
    printf("abba: two threads taking mutexes A,B and B,A\n");
    fflush(stdout);
    pthread_join(t1, NULL);
    return 0;
}

int main(int argc, char **argv)
{
    static const struct { const char *link, *role; } k_links[] = {
        {"arm_log", "log"}, {"arm_act", "act"}, {"arm_ctl", "ctl"},
        {"arm_hmi", "hmi"}, {"cpu_hog", "hog"}, {"abba", "abba"}};
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    const char *r = NULL;
    for (size_t i = 0; i < sizeof k_links / sizeof *k_links; i++)
        if (!strcmp(base, k_links[i].link)) r = k_links[i].role;
    if (r) {
        g_optstart = 1;
    } else if (argc >= 2) {
        r = argv[1];
    } else {
        fprintf(stderr, "usage: robotarm log|act|ctl|hmi|hog|abba [options]\n");
        return 1;
    }
    if (!strcmp(r, "log")) return role_log(argc, argv);
    if (!strcmp(r, "act")) return role_act(argc, argv);
    if (!strcmp(r, "ctl")) return role_ctl(argc, argv);
    if (!strcmp(r, "hmi")) return role_hmi(argc, argv);
    if (!strcmp(r, "hog")) return role_hog(argc, argv);
    if (!strcmp(r, "abba")) return role_abba();
    fprintf(stderr, "robotarm: unknown role '%s'\n", r);
    return 1;
}
