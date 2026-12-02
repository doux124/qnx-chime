/* SPDX-License-Identifier: Apache-2.0
 *
 * test_core: data-driven tests for the analysis core.  Each tests/scenarios/
 * *.bws file is replayed through the engine and checked against the
 * "#expect..." comment lines it contains:
 *
 *   #expect KIND [confirmed|unconfirmed] [CRIT|WARN|INFO]
 *   #expect-not KIND
 *   #expect-findings N            exact number of findings at the end
 *   #expect-member KIND pid:tid
 *   #expect-victims KIND N
 *   #expect-text KIND substring   in summary or detail
 *   #expect-alerts N              findings confirmed over the whole replay
 *   #expect-exit N                (checked by run_scenarios.sh, ignored here)
 *
 * Plus a few direct unit tests of the parser, the writer round-trip and JSON.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bw/analyze.h"
#include "bw/emit.h"
#include "bw/scenario.h"

static int g_fail, g_checks;

#define CHECK(cond, ...)                                                                          \
    do {                                                                                          \
        g_checks++;                                                                               \
        if (!(cond)) {                                                                            \
            g_fail++;                                                                             \
            printf("    FAIL: ");                                                                 \
            printf(__VA_ARGS__);                                                                  \
            printf("\n");                                                                         \
        }                                                                                         \
    } while (0)

static int kind_from_name(const char *s)
{
    for (int k = 0; k < BW_F_KIND_COUNT; k++)
        if (!strcmp(s, bw_finding_kind_name((bw_finding_kind)k))) return k;
    return -1;
}

static const bw_finding *find_kind(const bw_engine *e, int kind)
{
    for (size_t i = 0; i < e->nfind; i++)
        if ((int)e->findings[i].kind == kind) return &e->findings[i];
    return NULL;
}

static void dump(const bw_engine *e)
{
    bw_buf b;
    bw_buf_init(&b);
    bw_emit_text(&b, e, 1);
    printf("%s", b.data ? b.data : "");
    bw_buf_free(&b);
}

static void run_file(const char *path)
{
    char err[256];
    bw_scenario sc;
    bw_scenario_init(&sc);
    printf("  %s\n", path);
    if (bw_scenario_load(&sc, path, err, sizeof err)) {
        CHECK(0, "parse error: %s", err);
        return;
    }
    bw_engine e;
    bw_engine_init(&e, NULL);
    long alerts = 0;
    for (size_t i = 0; i < sc.n; i++) {
        int r = bw_engine_update(&e, &sc.snaps[i]);
        CHECK(r >= 0, "engine update failed");
        if (r > 0) alerts += r;
    }

    FILE *fp = fopen(path, "r");
    char line[512];
    int before = g_fail;
    while (fp && fgets(line, sizeof line, fp)) {
        if (strncmp(line, "#expect", 7)) continue;
        line[strcspn(line, "\r\n")] = '\0';
        char *tok[8] = {0};
        int nt = 0;
        for (char *p = strtok(line, " "); p && nt < 8; p = strtok(NULL, " ")) tok[nt++] = p;
        const char *d = tok[0];
        if (!strcmp(d, "#expect") && nt >= 2) {
            int k = kind_from_name(tok[1]);
            CHECK(k >= 0, "unknown kind %s", tok[1]);
            const bw_finding *f = find_kind(&e, k);
            CHECK(f != NULL, "expected a %s finding", tok[1]);
            for (int i = 2; f && i < nt; i++) {
                if (!strcmp(tok[i], "confirmed")) CHECK(f->confirmed, "%s should be confirmed", tok[1]);
                else if (!strcmp(tok[i], "unconfirmed"))
                    CHECK(!f->confirmed, "%s should be unconfirmed", tok[1]);
                else
                    CHECK(!strcmp(bw_severity_name(f->sev), tok[i]), "%s severity %s, expected %s",
                          tok[1], bw_severity_name(f->sev), tok[i]);
            }
        } else if (!strcmp(d, "#expect-not") && nt >= 2) {
            int k = kind_from_name(tok[1]);
            CHECK(k >= 0 && !find_kind(&e, k), "unexpected %s finding", tok[1]);
        } else if (!strcmp(d, "#expect-findings") && nt >= 2) {
            CHECK(e.nfind == (size_t)atoi(tok[1]), "expected %s findings, got %zu", tok[1], e.nfind);
        } else if (!strcmp(d, "#expect-member") && nt >= 3) {
            const bw_finding *f = find_kind(&e, kind_from_name(tok[1]));
            int pid = 0, tid = 0, ok = 0;
            sscanf(tok[2], "%d:%d", &pid, &tid);
            for (size_t m = 0; f && m < f->nmembers; m++)
                ok |= f->members[m].pid == pid && f->members[m].tid == tid;
            CHECK(ok, "%s should include %s", tok[1], tok[2]);
        } else if (!strcmp(d, "#expect-victims") && nt >= 3) {
            const bw_finding *f = find_kind(&e, kind_from_name(tok[1]));
            CHECK(f && f->victims == (size_t)atoi(tok[2]), "%s victims %zu, expected %s", tok[1],
                  f ? f->victims : 0, tok[2]);
        } else if (!strcmp(d, "#expect-text") && nt >= 3) {
            const bw_finding *f = find_kind(&e, kind_from_name(tok[1]));
            /* rebuild the substring (it may contain spaces) */
            char sub[256] = "";
            for (int i = 2; i < nt; i++) {
                if (i > 2) strcat(sub, " ");
                strncat(sub, tok[i], sizeof sub - strlen(sub) - 2);
            }
            CHECK(f && (strstr(f->summary, sub) || strstr(f->detail, sub)), "%s text lacks '%s'",
                  tok[1], sub);
        } else if (!strcmp(d, "#expect-alerts") && nt >= 2) {
            CHECK(alerts == atol(tok[1]), "expected %s alerts, got %ld", tok[1], alerts);
        }
    }
    if (fp) fclose(fp);
    if (g_fail != before) dump(&e);

    /* every engine state must serialise to non-empty JSON and DOT */
    bw_buf b;
    bw_buf_init(&b);
    bw_emit_json(&b, &e);
    CHECK(b.len > 10 && b.data[0] == '{', "json output");
    bw_buf_reset(&b);
    bw_emit_dot(&b, &e);
    CHECK(b.len > 10 && !strncmp(b.data, "digraph", 7), "dot output");
    bw_buf_free(&b);

    bw_engine_free(&e);
    bw_scenario_free(&sc);
}

static void test_roundtrip(const char *dir)
{
    printf("  writer/parser round trip\n");
    char path[512], err[256];
    snprintf(path, sizeof path, "%s/02_send_cycle_deadlock.bws", dir);
    bw_scenario a, b;
    bw_scenario_init(&a);
    bw_scenario_init(&b);
    CHECK(bw_scenario_load(&a, path, err, sizeof err) == 0, "load: %s", err);
    FILE *tmp = tmpfile();
    CHECK(tmp != NULL, "tmpfile");
    if (!tmp) return;
    for (size_t i = 0; i < a.n; i++) bw_scenario_write(tmp, &a.snaps[i], 0);
    rewind(tmp);
    CHECK(bw_scenario_parse(&b, tmp, err, sizeof err) == 0, "reparse: %s", err);
    fclose(tmp);
    CHECK(a.n == b.n, "snapshot count %zu vs %zu", a.n, b.n);
    for (size_t i = 0; i < a.n && i < b.n; i++) {
        CHECK(a.snaps[i].nthreads == b.snaps[i].nthreads, "thread count");
        CHECK(a.snaps[i].t_ns == b.snaps[i].t_ns, "timestamp");
        for (size_t t = 0; t < a.snaps[i].nthreads && t < b.snaps[i].nthreads; t++) {
            const bw_thread *x = &a.snaps[i].threads[t], *y = &b.snaps[i].threads[t];
            CHECK(x->pid == y->pid && x->tid == y->tid && x->state == y->state &&
                      x->blk_pid == y->blk_pid && x->blk_chid == y->blk_chid && x->prio == y->prio &&
                      x->last_chid == y->last_chid,
                  "thread %zu differs after round trip", t);
        }
    }
    bw_scenario_free(&a);
    bw_scenario_free(&b);
}

static void test_parse_errors(void)
{
    printf("  parser error reporting\n");
    const char *bad[] = {"T 1 1 - 10 10 RUNNING\n", "@ 0\nT 1 1 - 10 10 BOGUS\n",
                         "@ 0\nT 1 x - 10 10 READY\n", "@ 0\nT 1 1 - 10 10 MUTEX owner=1\n",
                         "@ 0\nX\n", "@ 0\nrepeat -1 5\n"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        FILE *tmp = tmpfile();
        if (!tmp) continue;
        fputs(bad[i], tmp);
        rewind(tmp);
        bw_scenario sc;
        bw_scenario_init(&sc);
        char err[256] = "";
        CHECK(bw_scenario_parse(&sc, tmp, err, sizeof err) != 0 && strstr(err, "line"),
              "bad input %zu should fail with a line number (got '%s')", i, err);
        bw_scenario_free(&sc);
        fclose(tmp);
    }
}

static void test_json_escape(void)
{
    printf("  json escaping\n");
    bw_buf b;
    bw_buf_init(&b);
    bw_buf_json_str(&b, "a\"b\\c\nd\x01");
    CHECK(!strcmp(b.data, "\"a\\\"b\\\\c\\nd\\u0001\""), "escaped as %s", b.data);
    bw_buf_free(&b);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "tests/scenarios";
    printf("blockwatch core tests\n");
    DIR *d = opendir(dir);
    if (!d) {
        perror(dir);
        return 1;
    }
    char *names[256];
    size_t n = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < 256) {
        size_t L = strlen(de->d_name);
        if (L > 4 && !strcmp(de->d_name + L - 4, ".bws")) names[n++] = strdup(de->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof *names, cmp_str);
    for (size_t i = 0; i < n; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        run_file(path);
        free(names[i]);
    }
    test_roundtrip(dir);
    test_parse_errors();
    test_json_escape();
    printf("%d check(s), %d failure(s), %zu scenario(s)\n", g_checks, g_fail, n);
    return g_fail ? 1 : 0;
}
