/* SPDX-License-Identifier: Apache-2.0
 *
 * hog: a bursty CPU storm.  --threads busy threads at SCHED_FIFO --prio, each
 * spinning for --on-ms then sleeping --off-ms (--off-ms 0 = never yields).
 *
 * Options: --prio N (20)  --threads N (2)  --on-ms N (250)  --off-ms N (150)  --seconds N (0 = forever)
 */
#include "common.h"

static int prio, on_ms, off_ms;

static void *burn(void *arg)
{
    (void)arg;
    set_prio("hog", SCHED_FIFO, prio);
    pthread_setname_np(pthread_self(), "cpu-hog");
    for (;;) {
        spin_us(on_ms * 1000L);
        if (off_ms) usleep((useconds_t)off_ms * 1000);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    prio = (int)opt_long(argc, argv, "--prio", 20);
    int threads = (int)opt_long(argc, argv, "--threads", 2);
    on_ms = (int)opt_long(argc, argv, "--on-ms", 250);
    off_ms = (int)opt_long(argc, argv, "--off-ms", 150);
    long seconds = opt_long(argc, argv, "--seconds", 0);
    printf("hog: %d threads at SCHED_FIFO %d, %d ms on / %d ms off\n", threads, prio, on_ms, off_ms);
    fflush(stdout);
    for (int i = 0; i < threads; i++) {
        pthread_t t;
        pthread_create(&t, NULL, burn, NULL);
    }
    if (seconds) {
        sleep((unsigned)seconds);
        return 0;
    }
    for (;;) pause();
}
