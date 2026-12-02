/* SPDX-License-Identifier: Apache-2.0
 *
 * music: the infotainment player.  Synthesises an original, generic
 * I-vi-IV-V arpeggio loop (C, Am, F, G at 120 bpm; no recorded music) and
 * plays it through io-snd at a low priority.  Each period also burns
 * --work-pct of its duration to stand in for decoding.  It counts its own
 * underruns, and reconnects if io-snd restarts.
 *
 * Options: --prio N (10)  --work-pct N (25)  --period-ms N (10)  --periods N (4)  --volume PCT (60)
 */
#include <alsa/asoundlib.h>
#include <math.h>
#include "common.h"

static const double chords[4][3] = {
    { 261.63, 329.63, 392.00 },   /* C  */
    { 220.00, 261.63, 329.63 },   /* Am */
    { 174.61, 220.00, 261.63 },   /* F  */
    { 196.00, 246.94, 293.66 },   /* G  */
};

static double sample_at(int64_t n, double vol)
{
    double t = (double)n / CHIME_RATE;
    double bar = fmod(t, 8.0);                  /* 4 chords x 2 s */
    int c = (int)(bar / 2.0);
    double in_bar = fmod(bar, 2.0);
    int step = (int)(in_bar / 0.25);            /* eighth notes */
    double u = fmod(in_bar, 0.25);
    static const int pattern[8] = { 0, 1, 2, 1, 0, 2, 1, 2 };
    double f = chords[c][pattern[step]] * 2.0;  /* one octave up */
    double lead = exp(-6.0 * u) * (sin(2 * M_PI * f * u) + 0.2 * sin(4 * M_PI * f * u));
    double bass = 0.5 * sin(2 * M_PI * chords[c][0] / 2.0 * in_bar) * (1.0 - exp(-30.0 * in_bar));
    return vol * 0.35 * (lead + bass);
}

static snd_pcm_t *open_retry(int period_ms, int periods)
{
    snd_pcm_t *pcm;
    for (;;) {
        if (snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0) {
            if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                                   CHIME_RATE, 1, (unsigned)(period_ms * periods * 1000)) == 0)
                return pcm;
            snd_pcm_close(pcm);
        }
        usleep(20000);
    }
}

int main(int argc, char **argv)
{
    int prio = (int)opt_long(argc, argv, "--prio", 10);
    int work_pct = (int)opt_long(argc, argv, "--work-pct", 25);
    int period_ms = (int)opt_long(argc, argv, "--period-ms", 10);
    int periods = (int)opt_long(argc, argv, "--periods", 4);
    double vol = opt_long(argc, argv, "--volume", 60) / 100.0;
    set_prio("music", SCHED_RR, prio);
    pthread_setname_np(pthread_self(), "infotainment");

    const int frames = CHIME_RATE * period_ms / 1000;
    int16_t *buf = calloc((size_t)frames * 2, sizeof *buf);
    snd_pcm_t *pcm = open_retry(period_ms, periods);
    printf("music: playing (priority %d, %d%% decode load)\n", prio, work_pct);
    fflush(stdout);

    int64_t n = 0;
    unsigned long xruns = 0, reconnects = 0, periods_done = 0;
    for (;;) {
        for (int i = 0; i < frames; i++) {
            int16_t s = (int16_t)lrint(sample_at(n + i, vol) * 26000.0);
            buf[2 * i] = buf[2 * i + 1] = s;
        }
        spin_us((long)period_ms * 10L * work_pct);     /* "decode" */
        snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf, (snd_pcm_uframes_t)frames);
        if (w == -EPIPE) {
            xruns++;
            snd_pcm_prepare(pcm);
        } else if (w < 0 && snd_pcm_recover(pcm, (int)w, 1) < 0) {
            snd_pcm_close(pcm);
            pcm = open_retry(period_ms, periods);
            reconnects++;
        }
        n += frames;
        if (++periods_done % 500 == 0) {
            printf("music: %lu periods, %lu underruns, %lu reconnects\n", periods_done, xruns, reconnects);
            fflush(stdout);
        }
    }
}
