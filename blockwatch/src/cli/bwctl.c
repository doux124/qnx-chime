/* SPDX-License-Identifier: Apache-2.0
 *
 * bwctl: client for the /dev/blockwatch resource manager (QNX only).
 *
 *   bwctl watch        subscribe with a pulse and print each new alert
 *   bwctl stats        one-line status
 *   bwctl period MS    change the sampling period
 *
 * `watch` shows the QNX way to notify a client without the server ever
 * blocking on it: the client creates a private channel, builds a pulse
 * sigevent pointing at it, registers that event with MsgRegisterEvent()
 * against the blockwatch connection (so the server can only deliver exactly
 * this event), and hands it over with devctl().  The server later calls
 * MsgDeliverEvent(); we wake up in MsgReceivePulse() and read the alerts.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/neutrino.h>

#include "bw/devctl.h"

static const char *mount_point(void)
{
    const char *m = getenv("BLOCKWATCH_MOUNT");
    return m ? m : "/dev/blockwatch";
}

static int open_node(const char *node, int flags)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s", mount_point(), node);
    int fd = open(path, flags);
    if (fd == -1) fprintf(stderr, "bwctl: %s: %s (is `blockwatch -d` running?)\n", path, strerror(errno));
    return fd;
}

static int cmd_stats(void)
{
    int fd = open_node("json", O_RDONLY);
    if (fd == -1) return 1;
    struct bw_stats s;
    int rc = devctl(fd, DCMD_BLOCKWATCH_STATS, &s, sizeof s, NULL);
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "bwctl: DCMD_BLOCKWATCH_STATS: %s\n", strerror(rc));
        return 1;
    }
    printf("samples %llu, period %u ms, last sample took %u us | %u procs, %u threads, %u blocked, "
           "%u deadlocked | %u findings (%u confirmed), %llu alerts total\n",
           (unsigned long long)s.samples, s.period_ms, s.last_collect_us, s.procs, s.threads,
           s.blocked, s.deadlocked, s.findings, s.confirmed, (unsigned long long)s.alerts_total);
    return 0;
}

static int cmd_period(const char *arg)
{
    uint32_t ms = (uint32_t)strtoul(arg, NULL, 10);
    int fd = open_node("json", O_RDONLY);
    if (fd == -1) return 1;
    int rc = devctl(fd, DCMD_BLOCKWATCH_SET_PERIOD, &ms, sizeof ms, NULL);
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "bwctl: DCMD_BLOCKWATCH_SET_PERIOD: %s\n", strerror(rc));
        return 1;
    }
    printf("sampling period set to %u ms\n", ms);
    return 0;
}

static int cmd_watch(void)
{
    int fd = open_node("alerts", O_RDONLY | O_NONBLOCK);
    if (fd == -1) return 1;
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (chid == -1) {
        perror("bwctl: ChannelCreate");
        return 1;
    }
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        perror("bwctl: ConnectAttach");
        return 1;
    }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, BW_ALERT_PULSE_CODE, 0);
    if (MsgRegisterEvent(&ev, fd) == -1) {
        perror("bwctl: MsgRegisterEvent");
        return 1;
    }
    int rc = devctl(fd, DCMD_BLOCKWATCH_SUBSCRIBE, &ev, sizeof ev, NULL);
    if (rc != EOK) {
        fprintf(stderr, "bwctl: DCMD_BLOCKWATCH_SUBSCRIBE: %s\n", strerror(rc));
        return 1;
    }
    printf("bwctl: subscribed; waiting for alert pulses (Ctrl-C to stop)\n");
    fflush(stdout);
    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) {
            if (errno == EINTR) continue;
            perror("bwctl: MsgReceivePulse");
            return 1;
        }
        if (p.code != BW_ALERT_PULSE_CODE) continue;
        char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof buf)) > 0) fwrite(buf, 1, (size_t)n, stdout);
        fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "watch")) return cmd_watch();
    if (argc >= 2 && !strcmp(argv[1], "stats")) return cmd_stats();
    if (argc >= 3 && !strcmp(argv[1], "period")) return cmd_period(argv[2]);
    fprintf(stderr, "usage: bwctl watch | stats | period <ms>\n");
    return 1;
}
