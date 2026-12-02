/* SPDX-License-Identifier: Apache-2.0
 *
 * blockwatch: command-line front end.
 *
 *   blockwatch --replay capture.bws          analyse a capture (any OS)
 *   blockwatch --once                        sample the live system (QNX)
 *   blockwatch --watch                       stream alerts (QNX)
 *   blockwatch -d                            run the /dev/blockwatch resmgr (QNX)
 *
 * Exit status: 0 clean, 1 error, 2 warnings, 3 critical findings.  That makes
 * `blockwatch --replay` usable as a CI gate on captures taken in QEMU.
 */
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bw/analyze.h"
#include "bw/emit.h"
#include "bw/platform.h"
#include "bw/scenario.h"

#define BW_VERSION "0.1.0"

static volatile sig_atomic_t g_stop;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static void usage(FILE *fp)
{
    fprintf(fp,
            "blockwatch %s (%s): live wait-for graph analysis for QNX 8.0 message passing\n"
            "\n"
            "usage: blockwatch [mode] [options]\n"
            "modes:\n"
            "  --replay FILE     analyse a .bws capture ('-' = stdin); works on any OS\n"
            "  --once            sample the live system until findings settle, print a report (QNX)\n"
            "  --watch           sample continuously and print alerts as they are confirmed (QNX)\n"
            "  -d, --daemon      serve results at /dev/blockwatch/* as a resource manager (QNX)\n"
            "options:\n"
            "  -f, --format F    text | json | dot | senddot   (default text)\n"
            "  -v, --verbose     include the thread table and send hierarchy\n"
            "  -a, --all         replay: print a full report after every snapshot\n"
            "  -p, --period MS   live sampling period (default 250)\n"
            "  -n, --samples N   live: number of samples (default: --confirm value for --once)\n"
            "  -c, --confirm N   samples a finding must persist before it is confirmed (default 3)\n"
            "  -s, --stuck-ms MS report threads blocked longer than this (default 2000)\n"
            "  -r, --record FILE live: also write every sample to a .bws capture\n"
            "  -m, --mount PATH  daemon mount point (default /dev/blockwatch)\n"
            "  -P, --priority N  daemon sampling priority (default 10)\n"
            "  -h, --help\n"
            "exit status: 0 clean, 1 error, 2 warnings, 3 critical findings\n",
            BW_VERSION, bw_platform_name());
}

static int exit_status(const bw_engine *e)
{
    int st = 0;
    for (size_t k = 0; k < e->nfind; k++) {
        const bw_finding *f = &e->findings[k];
        if (!f->confirmed) continue;
        if (f->sev == BW_SEV_CRIT) st = 3;
        else if (f->sev == BW_SEV_WARN && st < 2) st = 2;
    }
    return st;
}

static void print_fresh(const bw_engine *e, FILE *fp)
{
    bw_buf b;
    bw_buf_init(&b);
    for (size_t k = 0; k < e->nfind; k++)
        if (e->findings[k].fresh) bw_emit_alert(&b, e, &e->findings[k]);
    if (b.len) fputs(b.data, fp);
    bw_buf_free(&b);
}

static void print_report(const bw_engine *e, bw_format fmt, int verbose)
{
    bw_buf b;
    bw_buf_init(&b);
    bw_emit(&b, e, fmt, verbose);
    if (b.len) fputs(b.data, stdout);
    bw_buf_free(&b);
    fflush(stdout);
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR && !g_stop) {}
}

int main(int argc, char **argv)
{
    enum { M_NONE, M_REPLAY, M_ONCE, M_WATCH, M_DAEMON } mode = M_NONE;
    const char *replay = NULL, *record = NULL, *mount = "/dev/blockwatch";
    bw_format fmt = BW_FMT_TEXT;
    int verbose = 0, all = 0, prio = 10;
    unsigned period = 250;
    long samples = -1;
    bw_config cfg;
    bw_config_defaults(&cfg);

    static const struct option opts[] = {
        {"replay", required_argument, 0, 'R'}, {"once", no_argument, 0, 'O'},
        {"watch", no_argument, 0, 'W'},        {"daemon", no_argument, 0, 'd'},
        {"format", required_argument, 0, 'f'}, {"verbose", no_argument, 0, 'v'},
        {"all", no_argument, 0, 'a'},          {"period", required_argument, 0, 'p'},
        {"samples", required_argument, 0, 'n'}, {"confirm", required_argument, 0, 'c'},
        {"stuck-ms", required_argument, 0, 's'}, {"record", required_argument, 0, 'r'},
        {"mount", required_argument, 0, 'm'},  {"priority", required_argument, 0, 'P'},
        {"help", no_argument, 0, 'h'},         {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "df:vap:n:c:s:r:m:P:h", opts, NULL)) != -1) {
        switch (c) {
        case 'R': mode = M_REPLAY; replay = optarg; break;
        case 'O': mode = M_ONCE; break;
        case 'W': mode = M_WATCH; break;
        case 'd': mode = M_DAEMON; break;
        case 'f':
            if (bw_format_parse(optarg, &fmt)) {
                fprintf(stderr, "blockwatch: unknown format '%s'\n", optarg);
                return 1;
            }
            break;
        case 'v': verbose = 1; break;
        case 'a': all = 1; break;
        case 'p': period = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'n': samples = strtol(optarg, NULL, 10); break;
        case 'c': cfg.confirm_samples = (unsigned)strtoul(optarg, NULL, 10); break;
        case 's': cfg.stuck_ns = strtoull(optarg, NULL, 10) * 1000000ull; break;
        case 'r': record = optarg; break;
        case 'm': mount = optarg; break;
        case 'P': prio = atoi(optarg); break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 1;
        }
    }
    if (period == 0) period = 1;
    if (cfg.confirm_samples == 0) cfg.confirm_samples = 1;
    if (mode == M_NONE) {
        usage(stderr);
        return 1;
    }

    if (mode == M_DAEMON) {
        bw_daemon_opts o = {.mountpoint = mount, .period_ms = period, .priority = prio,
                            .record_path = record, .cfg = cfg, .verbose = verbose};
        o.cfg.self_pid = bw_self_pid();
        return bw_daemon_run(&o) == 0 ? 0 : 1;
    }

    bw_engine e;
    char err[256] = "";

    if (mode == M_REPLAY) {
        bw_scenario sc;
        bw_scenario_init(&sc);
        if (bw_scenario_load(&sc, replay, err, sizeof err)) {
            fprintf(stderr, "blockwatch: %s\n", err);
            bw_scenario_free(&sc);
            return 1;
        }
        if (sc.n == 0) {
            fprintf(stderr, "blockwatch: %s contains no snapshots\n", replay);
            bw_scenario_free(&sc);
            return 1;
        }
        bw_engine_init(&e, &cfg);
        FILE *alerts = fmt == BW_FMT_TEXT ? stdout : stderr;
        for (size_t i = 0; i < sc.n; i++) {
            if (bw_engine_update(&e, &sc.snaps[i]) < 0) {
                fprintf(stderr, "blockwatch: out of memory\n");
                return 1;
            }
            if (all) {
                print_report(&e, fmt, verbose);
                if (fmt == BW_FMT_TEXT) puts("----");
            } else {
                print_fresh(&e, alerts);
            }
        }
        if (!all) {
            if (fmt == BW_FMT_TEXT) puts("");
            print_report(&e, fmt, verbose);
        }
        int st = exit_status(&e);
        bw_engine_free(&e);
        bw_scenario_free(&sc);
        return st;
    }

    /* live modes */
    if (!bw_live_supported()) {
        bw_snapshot dummy;
        bw_snapshot_init(&dummy);
        bw_live_collect(&dummy, err, sizeof err);
        fprintf(stderr, "blockwatch: %s\n", err);
        return 1;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    cfg.self_pid = bw_self_pid();
    bw_engine_init(&e, &cfg);
    FILE *rec = NULL;
    if (record && !(rec = fopen(record, "w"))) {
        fprintf(stderr, "blockwatch: %s: %s\n", record, strerror(errno));
        return 1;
    }
    if (rec) fprintf(rec, "# blockwatch %s capture\n", BW_VERSION);
    if (mode == M_ONCE && samples < 0) samples = (long)cfg.confirm_samples;
    bw_snapshot snap;
    bw_snapshot_init(&snap);
    uint64_t t0 = 0;
    for (long i = 0; !g_stop && (samples < 0 || i < samples); i++) {
        if (i) sleep_ms(period);
        bw_snapshot_clear(&snap);
        int rc = bw_live_collect(&snap, err, sizeof err);
        if (rc) {
            fprintf(stderr, "blockwatch: %s\n", err);
            break;
        }
        if (!t0) t0 = snap.t_ns;
        if (rec) {
            bw_scenario_write(rec, &snap, t0);
            fflush(rec);
        }
        if (bw_engine_update(&e, &snap) < 0) {
            fprintf(stderr, "blockwatch: out of memory\n");
            break;
        }
        if (mode == M_WATCH) {
            print_fresh(&e, stdout);
            fflush(stdout);
        }
    }
    if (mode == M_ONCE || fmt != BW_FMT_TEXT) print_report(&e, fmt, verbose);
    int st = exit_status(&e);
    if (rec) fclose(rec);
    bw_snapshot_free(&snap);
    bw_engine_free(&e);
    return st;
}
