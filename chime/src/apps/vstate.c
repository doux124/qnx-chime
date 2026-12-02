/* SPDX-License-Identifier: Apache-2.0
 *
 * vstate: the vehicle-state server ("is the indicator on?").
 *
 * Registers "chime-vstate" with name_attach().  Each request costs --work-us
 * of CPU (a signal lookup).  Normally the server thread inherits the
 * priority of whoever sends to it, which is QNX's message-passing priority
 * inheritance.  With --fixed-priority the channel is created with
 * _NTO_CHF_FIXED_PRIORITY, so requests are served at the server's own low
 * priority (--prio, default 10): the classic priority-inversion bug.
 *
 * Options: --prio N (10)  --work-us N (4000)  --fixed-priority  --off
 */
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include "common.h"

#define VSTATE_TURN 0x5501

typedef union {
    uint16_t type;
    struct _pulse pulse;
    struct { uint16_t type; uint16_t subtype; } req;
    char pad[64];
} rx_t;

int main(int argc, char **argv)
{
    int prio = (int)opt_long(argc, argv, "--prio", 10);
    long work = opt_long(argc, argv, "--work-us", 4000);
    int fixed = opt_flag(argc, argv, "--fixed-priority");
    int on = !opt_flag(argc, argv, "--off");
    set_prio("vstate", SCHED_RR, prio);
    pthread_setname_np(pthread_self(), "vstate");

    unsigned flags = _NTO_CHF_DISCONNECT;
    if (fixed) flags |= _NTO_CHF_FIXED_PRIORITY;    /* the bug */
    int chid = ChannelCreate(flags);
    dispatch_t *dpp = chid == -1 ? NULL : dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK);
    name_attach_t *att = dpp ? name_attach(dpp, VSTATE_NAME, 0) : NULL;
    if (!att) {
        perror("vstate: name_attach");
        return 1;
    }
    printf("vstate: ready, priority %d%s\n", prio, fixed ? ", channel has _NTO_CHF_FIXED_PRIORITY" : "");
    fflush(stdout);
    for (;;) {
        rx_t rx;
        int rcvid = MsgReceive(att->chid, &rx, sizeof rx, NULL);
        if (rcvid == -1) continue;
        if (rcvid == 0) {
            if (rx.pulse.code == _PULSE_CODE_DISCONNECT) ConnectDetach(rx.pulse.scoid);
            continue;
        }
        if (rx.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (rx.type > _IO_BASE && rx.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        if (rx.req.type == VSTATE_TURN) {
            spin_us(work);
            MsgReply(rcvid, EOK, &on, sizeof on);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
