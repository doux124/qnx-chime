/* SPDX-License-Identifier: Apache-2.0
 *
 * scenario.h: the ".bws" text format.  `blockwatch --record` writes it on a
 * QNX target; `blockwatch --replay` reads it on any host, so captures can be
 * analysed on a laptop and used as regression tests.
 *
 *   # comment
 *   @ <time_ms>                              start a snapshot
 *   P <pid> <name> [ppid=<n>]                a process
 *   T <pid> <tid> <name|-> <prio> <real_prio> <STATE> [key=value ...]
 *        keys: pid chid coid scoid addr owner=<pid>:<tid> join last_chid
 *              policy cpu sutime
 *   repeat <count> <step_ms> [run=p:t,...]   clone the previous snapshot; listed
 *                                            threads gain 1 ms CPU per clone
 *
 * In T lines `pid=` and `chid=` describe the object the thread is blocked
 * on (the server for SEND/REPLY), not the thread itself.
 */
#ifndef BW_SCENARIO_H
#define BW_SCENARIO_H

#include <stdio.h>
#include "bw/model.h"

typedef struct bw_scenario {
    bw_snapshot *snaps;
    size_t       n, cap;
} bw_scenario;

void bw_scenario_init(bw_scenario *sc);
void bw_scenario_free(bw_scenario *sc);
/* Returns 0 on success; on failure writes a message (with line number). */
int  bw_scenario_parse(bw_scenario *sc, FILE *fp, char *err, size_t errlen);
int  bw_scenario_load(bw_scenario *sc, const char *path, char *err, size_t errlen);
/* Writes one snapshot in .bws syntax. t0_ns is subtracted from timestamps. */
void bw_scenario_write(FILE *fp, const bw_snapshot *s, uint64_t t0_ns);

#endif
