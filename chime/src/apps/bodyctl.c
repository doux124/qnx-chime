/* SPDX-License-Identifier: Apache-2.0
 *
 * bodyctl: the body controller's turn-signal logic.
 *
 * A periodic timer pulse (default every 333 ms) wakes a SCHED_FIFO thread
 * (default priority 50).  Each time it asks the vehicle-state server
 * "chime-vstate" whether the indicator is still on (MsgSend, so the server
 * normally inherits our priority), then writes "tick" or "tock" to
 * /dev/chime.  If the server's channel was created with
 * _NTO_CHF_FIXED_PRIORITY, the server runs at its own low priority instead,
 * and any mid-priority load delays the tick: a priority inversion you can hear.
 *
 * Options: --prio N (50)  --interval-ms N (333)  --count N (0 = forever)
 */
#include <fcntl.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include "common.h"

struct vreq { uint16_t type; uint16_t subtype; };
#define VSTATE_TURN 0x5501

static int open_chime(void)
{
    for (;;) {
        int fd = open(CHIME_PATH, O_WRONLY);
        if (fd >= 0) return fd;
        usleep(20000);
    }
}

static int open_vstate(void)
{
    for (;;) {
        int coid = name_open(VSTATE_NAME, 0);
        if (coid != -1) return coid;
        usleep(20000);
    }
}

int main(int argc, char **argv)
{
    int prio = (int)opt_long(argc, argv, "--prio", 50);
    long interval_ms = opt_long(argc, argv, "--interval-ms", 333);
    long count = opt_long(argc, argv, "--count", 0);
    set_prio("bodyctl", SCHED_FIFO, prio);
    pthread_setname_np(pthread_self(), "turn-signal");

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int self = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self, prio, _PULSE_CODE_MINAVAIL, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        perror("bodyctl: timer_create");
        return 1;
    }
    struct itimerspec its = { { interval_ms / 1000, (interval_ms % 1000) * 1000000L },
                              { interval_ms / 1000, (interval_ms % 1000) * 1000000L } };
    timer_settime(tid, 0, &its, NULL);

    int coid = open_vstate();
    int fd = open_chime();
    printf("bodyctl: turn signal every %ld ms (SCHED_FIFO %d)\n", interval_ms, prio);
    fflush(stdout);

    unsigned long n = 0, late = 0;
    double worst_ms = 0.0;
    int64_t next = now_ns() + interval_ms * 1000000LL;
    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) continue;
        int64_t fired = next;
        next += interval_ms * 1000000LL;

        struct vreq rq = { VSTATE_TURN, 0 };
        int on = 0;
        if (MsgSend(coid, &rq, sizeof rq, &on, sizeof on) == -1) {
            ConnectDetach(coid);                /* server restarted */
            coid = open_vstate();
            continue;
        }
        if (on) {
            const char *w = (n & 1) ? "tock\n" : "tick\n";
            if (write(fd, w, 5) != 5) {         /* chimed restarted */
                close(fd);
                fd = open_chime();
                (void)write(fd, w, 5);
            }
        }
        n++;
        double lag_ms = (double)(now_ns() - fired) / 1e6;
        if (lag_ms > worst_ms) worst_ms = lag_ms;
        if (lag_ms > 20.0) late++;
        if (n % 30 == 0) {
            printf("bodyctl: %lu ticks, %lu late (> 20 ms), worst %.0f ms\n", n, late, worst_ms);
            fflush(stdout);
        }
        if (count && (long)n >= count) break;
    }
    return 0;
}
