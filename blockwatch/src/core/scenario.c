/* SPDX-License-Identifier: Apache-2.0
 * scenario.c: reader and writer for the .bws capture format (see scenario.h). */
#include "bw/scenario.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

void bw_scenario_init(bw_scenario *sc) { memset(sc, 0, sizeof *sc); }

void bw_scenario_free(bw_scenario *sc)
{
    for (size_t i = 0; i < sc->n; i++) bw_snapshot_free(&sc->snaps[i]);
    free(sc->snaps);
    memset(sc, 0, sizeof *sc);
}

static bw_snapshot *new_snap(bw_scenario *sc)
{
    if (sc->n == sc->cap) {
        size_t nc = sc->cap ? sc->cap * 2 : 8;
        bw_snapshot *ns = realloc(sc->snaps, nc * sizeof *ns);
        if (!ns) return NULL;
        sc->snaps = ns;
        sc->cap = nc;
    }
    bw_snapshot *s = &sc->snaps[sc->n++];
    bw_snapshot_init(s);
    return s;
}

static int parse_i64(const char *s, long long *out)
{
    char *end;
    errno = 0;
    long long v = strtoll(s, &end, 0);
    if (errno || end == s || *end) return -1;
    *out = v;
    return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || end == s || *end) return -1;
    *out = v;
    return 0;
}

/* Splits line into whitespace-separated tokens in place. */
static int tokenize(char *line, char **tok, int max)
{
    int n = 0;
    char *p = line;
    while (*p && n < max) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#') break;
        tok[n++] = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = '\0';
    }
    return n;
}

#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); return -1; } while (0)

static int parse_thread_kv(bw_thread *t, const char *kv, char *err, size_t errlen, int line)
{
    const char *eq = strchr(kv, '=');
    if (!eq) FAIL("line %d: expected key=value, got '%s'", line, kv);
    char key[32];
    size_t kl = (size_t)(eq - kv);
    if (kl >= sizeof key) FAIL("line %d: key too long in '%s'", line, kv);
    memcpy(key, kv, kl);
    key[kl] = '\0';
    const char *val = eq + 1;
    long long v = 0;
    uint64_t u = 0;

    if (!strcmp(key, "owner")) {
        long long op, ot;
        const char *colon = strchr(val, ':');
        if (!colon) FAIL("line %d: owner must be <pid>:<tid>", line);
        char a[32], b[32];
        size_t al = (size_t)(colon - val);
        if (al >= sizeof a || strlen(colon + 1) >= sizeof b) FAIL("line %d: bad owner", line);
        memcpy(a, val, al);
        a[al] = '\0';
        strcpy(b, colon + 1);
        if (parse_i64(a, &op) || parse_i64(b, &ot)) FAIL("line %d: bad owner '%s'", line, val);
        t->owner_pid = (int32_t)op;
        t->owner_tid = (int32_t)ot;
        return 0;
    }
    if (!strcmp(key, "addr") || !strcmp(key, "sutime")) {
        if (parse_u64(val, &u)) FAIL("line %d: bad number in '%s'", line, kv);
        if (key[0] == 'a') t->blk_addr = u;
        else t->sutime_ns = u;
        return 0;
    }
    if (parse_i64(val, &v)) FAIL("line %d: bad number in '%s'", line, kv);
    if (!strcmp(key, "pid")) t->blk_pid = (int32_t)v;
    else if (!strcmp(key, "chid")) t->blk_chid = (int32_t)v;
    else if (!strcmp(key, "coid")) t->blk_coid = (int32_t)v;
    else if (!strcmp(key, "scoid")) t->blk_scoid = (int32_t)v;
    else if (!strcmp(key, "join")) t->join_tid = (int32_t)v;
    else if (!strcmp(key, "last_chid")) t->last_chid = (int32_t)v;
    else if (!strcmp(key, "policy")) t->policy = (int8_t)v;
    else if (!strcmp(key, "cpu")) t->last_cpu = (int16_t)v;
    else FAIL("line %d: unknown key '%s'", line, key);
    return 0;
}

int bw_scenario_parse(bw_scenario *sc, FILE *fp, char *err, size_t errlen)
{
    char line[1024];
    int lineno = 0;
    bw_snapshot *cur = NULL;

    while (fgets(line, sizeof line, fp)) {
        lineno++;
        size_t L = strlen(line);
        if (L == sizeof line - 1 && line[L - 1] != '\n') FAIL("line %d: too long", lineno);
        char *tok[24];
        int nt = tokenize(line, tok, 24);
        if (nt == 0) continue;

        if (!strcmp(tok[0], "@")) {
            long long ms;
            if (nt < 2 || parse_i64(tok[1], &ms) || ms < 0) FAIL("line %d: '@ <time_ms>'", lineno);
            cur = new_snap(sc);
            if (!cur) FAIL("out of memory");
            cur->t_ns = (uint64_t)ms * 1000000ull;
        } else if (!strcmp(tok[0], "repeat")) {
            long long cnt, step;
            if (!cur) FAIL("line %d: repeat before any snapshot", lineno);
            if (nt < 3 || parse_i64(tok[1], &cnt) || parse_i64(tok[2], &step) || cnt < 0 ||
                step <= 0)
                FAIL("line %d: 'repeat <count> <step_ms> [run=pid:tid,...]'", lineno);
            /* run=...: these threads made progress (consumed 1 ms of CPU)
             * between the cloned samples, even if they are seen in the same
             * state each time (e.g. back-to-back requests). */
            int32_t run[64][2];
            int nrun = 0;
            if (nt >= 4) {
                if (strncmp(tok[3], "run=", 4)) FAIL("line %d: unknown repeat option '%s'", lineno, tok[3]);
                char *list = tok[3] + 4;
                for (char *item = strtok(list, ","); item && nrun < 64; item = strtok(NULL, ",")) {
                    int a, b;
                    if (sscanf(item, "%d:%d", &a, &b) != 2) FAIL("line %d: bad run item '%s'", lineno, item);
                    run[nrun][0] = a;
                    run[nrun][1] = b;
                    nrun++;
                }
            }
            for (long long i = 0; i < cnt; i++) {
                size_t src_idx = sc->n - 1;
                bw_snapshot *ns = new_snap(sc);
                if (!ns) FAIL("out of memory");
                if (bw_snapshot_copy(ns, &sc->snaps[src_idx])) FAIL("out of memory");
                ns->t_ns += (uint64_t)step * 1000000ull;
                for (size_t t = 0; t < ns->nthreads; t++)
                    for (int r = 0; r < nrun; r++)
                        if (ns->threads[t].pid == run[r][0] && ns->threads[t].tid == run[r][1])
                            ns->threads[t].sutime_ns += 1000000ull;
                cur = ns;
            }
        } else if (!strcmp(tok[0], "P")) {
            long long pid;
            if (!cur) FAIL("line %d: P before '@'", lineno);
            if (nt < 3 || parse_i64(tok[1], &pid)) FAIL("line %d: 'P <pid> <name>'", lineno);
            bw_proc *p = bw_snapshot_add_proc(cur, (int32_t)pid, tok[2]);
            if (!p) FAIL("out of memory");
            for (int i = 3; i < nt; i++) {
                long long v;
                if (!strncmp(tok[i], "ppid=", 5) && !parse_i64(tok[i] + 5, &v)) p->ppid = (int32_t)v;
                else FAIL("line %d: unknown process attribute '%s'", lineno, tok[i]);
            }
        } else if (!strcmp(tok[0], "T")) {
            long long pid, tid, prio, rprio;
            if (!cur) FAIL("line %d: T before '@'", lineno);
            if (nt < 7) FAIL("line %d: 'T <pid> <tid> <name> <prio> <real_prio> <STATE> ...'", lineno);
            if (parse_i64(tok[1], &pid) || parse_i64(tok[2], &tid) || parse_i64(tok[4], &prio) ||
                parse_i64(tok[5], &rprio))
                FAIL("line %d: bad number in thread line", lineno);
            bw_state st = bw_state_parse(tok[6]);
            if (st == BW_ST_UNKNOWN && strcmp(tok[6], "UNKNOWN"))
                FAIL("line %d: unknown state '%s'", lineno, tok[6]);
            bw_thread *t = bw_snapshot_add_thread(cur);
            if (!t) FAIL("out of memory");
            t->pid = (int32_t)pid;
            t->tid = (int32_t)tid;
            if (strcmp(tok[3], "-")) {
                strncpy(t->name, tok[3], BW_NAME_MAX - 1);
                t->name[BW_NAME_MAX - 1] = '\0';
            }
            t->prio = (int16_t)prio;
            t->real_prio = (int16_t)rprio;
            t->state = st;
            for (int i = 7; i < nt; i++)
                if (parse_thread_kv(t, tok[i], err, errlen, lineno)) return -1;
        } else {
            FAIL("line %d: unknown directive '%s'", lineno, tok[0]);
        }
    }
    if (ferror(fp)) FAIL("read error");
    return 0;
}

int bw_scenario_load(bw_scenario *sc, const char *path, char *err, size_t errlen)
{
    FILE *fp = strcmp(path, "-") ? fopen(path, "r") : stdin;
    if (!fp) FAIL("%s: %s", path, strerror(errno));
    int rc = bw_scenario_parse(sc, fp, err, errlen);
    if (fp != stdin) fclose(fp);
    return rc;
}

void bw_scenario_write(FILE *fp, const bw_snapshot *s, uint64_t t0_ns)
{
    uint64_t rel = s->t_ns >= t0_ns ? s->t_ns - t0_ns : 0;
    fprintf(fp, "@ %" PRIu64 "\n", rel / UINT64_C(1000000));
    for (size_t i = 0; i < s->nprocs; i++) {
        const bw_proc *p = &s->procs[i];
        /* Names never contain spaces in .bws; replace them. */
        char nm[BW_NAME_MAX];
        strcpy(nm, p->name[0] ? p->name : "?");
        for (char *c = nm; *c; c++)
            if (isspace((unsigned char)*c)) *c = '_';
        fprintf(fp, "P %d %s", p->pid, nm);
        if (p->ppid) fprintf(fp, " ppid=%d", p->ppid);
        fputc('\n', fp);
    }
    for (size_t i = 0; i < s->nthreads; i++) {
        const bw_thread *t = &s->threads[i];
        char nm[BW_NAME_MAX];
        strcpy(nm, t->name[0] ? t->name : "-");
        for (char *c = nm; *c; c++)
            if (isspace((unsigned char)*c)) *c = '_';
        fprintf(fp, "T %d %d %s %d %d %s", t->pid, t->tid, nm, t->prio, t->real_prio,
                bw_state_name(t->state));
        switch (t->state) {
        case BW_ST_SEND:
        case BW_ST_REPLY:
            fprintf(fp, " pid=%d chid=%d coid=%d scoid=%d", t->blk_pid, t->blk_chid, t->blk_coid,
                    t->blk_scoid);
            break;
        case BW_ST_RECEIVE:
            fprintf(fp, " chid=%d", t->blk_chid);
            break;
        case BW_ST_MUTEX:
            fprintf(fp, " addr=0x%" PRIx64, t->blk_addr);
            if (t->owner_tid) fprintf(fp, " owner=%d:%d", t->owner_pid, t->owner_tid);
            break;
        case BW_ST_CONDVAR:
        case BW_ST_SEM:
        case BW_ST_BARRIER:
        case BW_ST_RWLOCK_READ:
        case BW_ST_RWLOCK_WRITE:
            fprintf(fp, " addr=0x%" PRIx64, t->blk_addr);
            break;
        case BW_ST_JOIN:
            fprintf(fp, " join=%d", t->join_tid);
            break;
        default:
            break;
        }
        if (t->last_chid >= 0) fprintf(fp, " last_chid=%d", t->last_chid);
        if (t->policy) fprintf(fp, " policy=%d", t->policy);
        if (t->last_cpu >= 0) fprintf(fp, " cpu=%d", t->last_cpu);
        if (t->sutime_ns) fprintf(fp, " sutime=%" PRIu64, t->sutime_ns);
        fputc('\n', fp);
    }
}
