/* SPDX-License-Identifier: Apache-2.0
 *
 * chimed: the safety chime service.
 *
 * A resource manager at /dev/chime:
 *   echo seatbelt > /dev/chime     request a chime (seatbelt, door, collision,
 *                                  tick, tock, boot); "reset" clears statistics
 *   cat /dev/chime                 statistics (text)
 *
 * A SCHED_FIFO audio thread (default priority 60) owns its own PCM stream
 * through io-snd and renders every active chime into small periods
 * (default 5 ms).  Chimes start on the first period after the request.
 * Every period it measures how much audio is still queued ahead of the
 * device: the "margin".  A margin below one period is a near miss, and an
 * underrun (EPIPE) is a missed deadline.  If io-snd goes away (killed, crashed)
 * the thread reopens the PCM until it is back and records the gap.
 *
 * A watchdog thread covers the cases where io-snd is still there but has stopped
 * working: the audio thread makes no progress for --watchdog-ms while connected,
 * or a reconnect after a restart has not finished within 4 x --watchdog-ms.
 * The watchdog then kills io-snd; slm restarts it and the audio thread
 * reconnects, the same recovery as after a crash.  Time in which the watchdog
 * itself could not run (the whole system frozen) does not count as a stall.
 *
 * Options: --prio N (60)  --period-ms N (5)  --periods N (8)  --nominal-ms N (333,
 *          expected tick-to-tick interval)  --device NAME (default)  --volume PCT (100)
 *          --watchdog-ms N (250; 0 turns the watchdog off)
 *          --boot-chime  play the boot chime as soon as audio is up, and log when
 *                        (CLOCK_MONOTONIC, i.e. seconds since the kernel started)
 */
#include <alsa/asoundlib.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include "common.h"

/* ------------------------------------------------------------ voices */
enum vtype { V_TICK, V_TOCK, V_SEATBELT, V_DOOR, V_COLLISION, V_BOOT, V_TEST, V_NTYPES };
static const char *const vname[V_NTYPES] = { "tick", "tock", "seatbelt", "door", "collision", "boot", "test" };
static const double vlen_s[V_NTYPES] = { 0.030, 0.030, 1.40, 0.90, 1.00, 1.60, 30.0 };

struct voice { int type; int64_t start; int64_t len; };
#define MAX_VOICES 16
static struct voice voices[MAX_VOICES];
static int nvoices;
static double volume = 1.0;

static double env_exp(double t, double k) { return exp(-k * t); }
static double tone(double f, double t) { return sin(2.0 * M_PI * f * t); }

/* One sample (about -1..1) of voice v, t seconds after its start. */
static double voice_sample(int type, double t)
{
    switch (type) {
    case V_TICK:
        return 0.55 * env_exp(t, 160) * (tone(1250, t) + 0.5 * tone(2500, t));
    case V_TOCK:
        return 0.55 * env_exp(t, 160) * (tone(950, t) + 0.5 * tone(1900, t));
    case V_SEATBELT: {                          /* three bright "pings" */
        double u = fmod(t, 0.45);
        return t < 1.35 ? 0.45 * env_exp(u, 9) * (tone(1568, u) + 0.3 * tone(3136, u)) : 0.0;
    }
    case V_DOOR: {                              /* soft two-tone */
        if (t < 0.45) return 0.40 * env_exp(t, 5) * tone(784, t);
        double u = t - 0.45;
        return 0.40 * env_exp(u, 5) * tone(659.25, u);
    }
    case V_COLLISION: {                         /* urgent 2 kHz beeps, 5 x 100 ms */
        double u = fmod(t, 0.2);
        return (u < 0.1) ? 0.50 * (tone(2000, t) > 0 ? 1.0 : -1.0) * 0.6 : 0.0;
    }
    case V_TEST:                                /* 30 s steady 440 Hz: gap finder */
        return 0.30 * tone(440.0, t);
    case V_BOOT: {                              /* C5 E5 G5 C6 arpeggio, held */
        static const double f[4] = { 523.25, 659.25, 783.99, 1046.5 };
        double s = 0.0;
        for (int i = 0; i < 4; i++) {
            double u = t - 0.18 * i;
            if (u >= 0) s += 0.22 * env_exp(u, 2.2) * (tone(f[i], u) + 0.25 * tone(2 * f[i], u));
        }
        return s;
    }
    }
    return 0.0;
}

/* ------------------------------------------------------------ requests */
struct request { int type; int64_t t_req; };
#define QLEN 64
static struct request q[QLEN];
static unsigned q_head, q_tail;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;

static void enqueue(int type)
{
    pthread_mutex_lock(&q_lock);
    if (q_tail - q_head < QLEN) {
        q[q_tail % QLEN] = (struct request){ type, now_ns() };
        q_tail++;
    }
    pthread_mutex_unlock(&q_lock);
}

/* ------------------------------------------------------------ statistics */
static pthread_mutex_t st_lock = PTHREAD_MUTEX_INITIALIZER;
static double boot_chime_s;                     /* when the boot chime started (s since kernel start) */
static struct {
    int prio, period_frames, buffer_frames;
    uint64_t periods, near_miss, xruns, reconnects, watchdog, chimes[V_NTYPES];
    double min_margin_ms, last_gap_ms, max_gap_ms;
    /* tick timing (in output frames, so it is what a listener hears) */
    uint64_t ticks, ticks_late, ticks_dropped;
    double nominal_ms, tick_min_ms, tick_max_ms, tick_sum_ms;
    int64_t last_tick_frame;
    /* request-to-sound for safety chimes (seatbelt/door/collision) */
    double req_last_ms, req_max_ms;
    /* the last tick intervals, for the dashboard */
#define NRECENT 24
    float recent[NRECENT];
    unsigned nrecent_total;
} st;

static void stats_reset(void)
{
    pthread_mutex_lock(&st_lock);
    int prio = st.prio, pf = st.period_frames, bf = st.buffer_frames;
    double nominal = st.nominal_ms;
    memset(&st, 0, sizeof st);
    st.prio = prio; st.period_frames = pf; st.buffer_frames = bf; st.nominal_ms = nominal;
    st.min_margin_ms = 1e9; st.tick_min_ms = 1e9; st.last_tick_frame = -1;
    pthread_mutex_unlock(&st_lock);
}

static int format_stats(char *b, size_t n)
{
    pthread_mutex_lock(&st_lock);
    double tick_mean = st.ticks > 1 ? st.tick_sum_ms / (double)(st.ticks - 1) : 0.0;
    int len = snprintf(b, n,
        "chimed: audio thread priority %d, period %.1f ms, buffer %.1f ms\n"
        "periods %llu  on-time %llu  near-miss %llu  underruns %llu  min-margin %.1f ms\n"
        "io-snd reconnects %llu  last-gap %.0f ms  max-gap %.0f ms  watchdog restarts %llu\n"
        "ticks %llu  off-beat %llu (> 25 ms from %.0f ms)  stale-dropped %llu  interval min %.1f mean %.1f max %.1f ms\n"
        "chimes: tick %llu tock %llu seatbelt %llu door %llu collision %llu boot %llu\n"
        "safety chime request-to-sound: last %.1f ms, max %.1f ms\n"
        "boot chime: %s%.3f s after kernel start\n"
        "intervals %u:",
        st.prio, st.period_frames * 1000.0 / CHIME_RATE, st.buffer_frames * 1000.0 / CHIME_RATE,
        (unsigned long long)st.periods, (unsigned long long)(st.periods - st.near_miss - st.xruns),
        (unsigned long long)st.near_miss, (unsigned long long)st.xruns,
        st.min_margin_ms > 1e8 ? 0.0 : st.min_margin_ms,
        (unsigned long long)st.reconnects, st.last_gap_ms, st.max_gap_ms, (unsigned long long)st.watchdog,
        (unsigned long long)st.ticks, (unsigned long long)st.ticks_late, st.nominal_ms,
        (unsigned long long)st.ticks_dropped,
        st.tick_min_ms > 1e8 ? 0.0 : st.tick_min_ms, tick_mean, st.tick_max_ms,
        (unsigned long long)st.chimes[V_TICK], (unsigned long long)st.chimes[V_TOCK],
        (unsigned long long)st.chimes[V_SEATBELT], (unsigned long long)st.chimes[V_DOOR],
        (unsigned long long)st.chimes[V_COLLISION], (unsigned long long)st.chimes[V_BOOT],
        st.req_last_ms, st.req_max_ms, boot_chime_s > 0 ? "" : "(none) ", boot_chime_s, st.nrecent_total);
    if (len > 0 && len < (int)n) {              /* oldest first */
        unsigned have = st.nrecent_total < NRECENT ? st.nrecent_total : NRECENT;
        for (unsigned i = st.nrecent_total - have; i < st.nrecent_total && len < (int)n - 8; i++)
            len += snprintf(b + len, n - (size_t)len, " %.0f", st.recent[i % NRECENT]);
        if (len < (int)n - 1) b[len++] = '\n', b[len] = '\0';
    }
    pthread_mutex_unlock(&st_lock);
    return len < 0 ? 0 : (len >= (int)n ? (int)n - 1 : len);
}

/* ------------------------------------------------------------ audio thread */
static const char *device = "default";
static int period_ms = 5, nperiods = 8, audio_prio = 60, boot_chime = 0;
static volatile int audio_connected;            /* 1 while the audio thread writes to an open PCM */
static volatile int ever_connected;             /* the first connection (at boot) has been made */

static snd_pcm_t *pcm_open_retry(void)
{
    snd_pcm_t *pcm = NULL;
    for (;;) {
        if (snd_pcm_open(&pcm, device, SND_PCM_STREAM_PLAYBACK, 0) == 0) {
            int rc = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                                        CHIME_RATE, 1, (unsigned)(period_ms * nperiods * 1000));
            if (rc == 0) {
                snd_pcm_uframes_t buf = 0, per = 0;
                snd_pcm_get_params(pcm, &buf, &per);
                pthread_mutex_lock(&st_lock);
                st.buffer_frames = (int)buf;
                pthread_mutex_unlock(&st_lock);
                return pcm;
            }
            snd_pcm_close(pcm);
        }
        usleep(10000);                          /* io-snd not (yet) there */
    }
}

static void *audio_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "chime-audio");
    set_prio("chimed", SCHED_FIFO, audio_prio);
    const int frames = CHIME_RATE * period_ms / 1000;
    int16_t *buf = calloc((size_t)frames * 2, sizeof *buf);
    pthread_mutex_lock(&st_lock);
    st.period_frames = frames;
    pthread_mutex_unlock(&st_lock);

    snd_pcm_t *pcm = pcm_open_retry();
    audio_connected = ever_connected = 1;
    if (boot_chime) {
        enqueue(V_BOOT);
        boot_chime_s = (double)now_ns() / 1e9;
        printf("chimed: boot chime at %.3f s after kernel start\n", boot_chime_s);
        fflush(stdout);
    }
    int64_t frame = 0;                          /* frames handed to io-snd so far */
    int64_t since_open = 0;                     /* periods since the PCM was (re)opened */
    for (;;) {
        /* start the voices requested since the last period */
        pthread_mutex_lock(&q_lock);
        while (q_head != q_tail) {
            struct request r = q[q_head % QLEN];
            q_head++;
            if ((r.type == V_TICK || r.type == V_TOCK) &&
                (double)(now_ns() - r.t_req) / 1e6 > st.nominal_ms / 2.0) {
                pthread_mutex_lock(&st_lock);   /* a tick this stale would be off the beat: */
                st.ticks_dropped++;             /* skip it rather than bunch it up */
                pthread_mutex_unlock(&st_lock);
                continue;
            }
            snd_pcm_sframes_t delay = 0;
            if (snd_pcm_delay(pcm, &delay) < 0) delay = 0;
            if (nvoices == MAX_VOICES) {        /* drop the oldest */
                memmove(voices, voices + 1, sizeof voices[0] * (MAX_VOICES - 1));
                nvoices--;
            }
            voices[nvoices++] = (struct voice){ r.type, frame, (int64_t)(vlen_s[r.type] * CHIME_RATE) };
            pthread_mutex_lock(&st_lock);
            st.chimes[r.type]++;
            if (r.type == V_TICK || r.type == V_TOCK) {
                if (st.last_tick_frame >= 0) {
                    double ms = (double)(frame - st.last_tick_frame) * 1000.0 / CHIME_RATE;
                    if (ms < st.tick_min_ms) st.tick_min_ms = ms;
                    if (ms > st.tick_max_ms) st.tick_max_ms = ms;
                    st.tick_sum_ms += ms;
                    if (fabs(ms - st.nominal_ms) > 25.0) st.ticks_late++;  /* off the beat */
                    st.recent[st.nrecent_total++ % NRECENT] = (float)ms;
                }
                st.last_tick_frame = frame;
                st.ticks++;
            } else if (r.type != V_BOOT) {
                double ms = (double)(now_ns() - r.t_req) / 1e6 + (double)delay * 1000.0 / CHIME_RATE;
                st.req_last_ms = ms;
                if (ms > st.req_max_ms) st.req_max_ms = ms;
            }
            pthread_mutex_unlock(&st_lock);
        }
        pthread_mutex_unlock(&q_lock);

        /* render one period */
        for (int i = 0; i < frames; i++) {
            double s = 0.0;
            for (int v = 0; v < nvoices; v++) {
                int64_t k = frame + i - voices[v].start;
                if (k >= 0 && k < voices[v].len) s += voice_sample(voices[v].type, (double)k / CHIME_RATE);
            }
            s *= volume;
            if (s > 1.0) s = 1.0;
            if (s < -1.0) s = -1.0;
            buf[2 * i] = buf[2 * i + 1] = (int16_t)lrint(s * 26000.0);
        }
        for (int v = 0; v < nvoices;) {         /* retire finished voices */
            if (frame + frames - voices[v].start >= voices[v].len) voices[v] = voices[--nvoices];
            else v++;
        }

        /* how far ahead of the device are we? */
        snd_pcm_sframes_t delay = 0;
        int have_delay = snd_pcm_delay(pcm, &delay) == 0;
        if (have_delay && delay < 0 && since_open > nperiods) {
            /* The sound server already played past our write position: an
             * underrun it absorbed silently (the software mixer fills the gap).
             * Count it as the missed deadline it is, and re-sync the stream. */
            pthread_mutex_lock(&st_lock);
            st.xruns++;
            pthread_mutex_unlock(&st_lock);
            snd_pcm_drop(pcm);
            snd_pcm_prepare(pcm);
            since_open = 0;
            have_delay = 0;
        }

        snd_pcm_sframes_t n = snd_pcm_writei(pcm, buf, (snd_pcm_uframes_t)frames);
        pthread_mutex_lock(&st_lock);
        st.periods++;
        if (have_delay && ++since_open > nperiods) {   /* skip the refill after (re)open */
            double margin = (double)delay * 1000.0 / CHIME_RATE;
            if (margin < st.min_margin_ms) st.min_margin_ms = margin;
            if (delay < frames && n >= 0) st.near_miss++;
        }
        pthread_mutex_unlock(&st_lock);
        if (n == -EPIPE) {                      /* underrun: a missed deadline */
            pthread_mutex_lock(&st_lock);
            st.xruns++;
            pthread_mutex_unlock(&st_lock);
            snd_pcm_prepare(pcm);
        } else if (n < 0 && snd_pcm_recover(pcm, (int)n, 1) < 0) {
            int64_t t0 = now_ns();              /* io-snd is gone: wait for it to come back */
            audio_connected = 0;
            snd_pcm_close(pcm);
            pcm = pcm_open_retry();
            audio_connected = 1;
            since_open = 0;
            double gap = (double)(now_ns() - t0) / 1e6;
            pthread_mutex_lock(&st_lock);
            st.reconnects++;
            st.last_tick_frame = -1;            /* don't time a tick interval across the outage */
            st.last_gap_ms = gap;
            if (gap > st.max_gap_ms) st.max_gap_ms = gap;
            pthread_mutex_unlock(&st_lock);
        }
        frame += frames;
    }
    return NULL;
}

/* ------------------------------------------------------------ watchdog */
static int watchdog_ms = 250;

/* The pid of the first process whose executable is named `base`, or -1. */
static pid_t find_process(const char *base)
{
    DIR *d = opendir("/proc");
    if (d == NULL) return -1;
    pid_t found = -1;
    struct dirent *e;
    while (found < 0 && (e = readdir(d)) != NULL) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end != '\0' || pid <= 1) continue;
        char path[64], exe[PATH_MAX];
        snprintf(path, sizeof path, "/proc/%ld/exefile", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, exe, sizeof exe - 1);
        close(fd);
        if (n <= 0) continue;
        exe[n] = '\0';
        exe[strcspn(exe, " \r\n")] = '\0';
        const char *b = strrchr(exe, '/');
        if (!strcmp(b ? b + 1 : exe, base)) found = (pid_t)pid;
    }
    closedir(d);
    return found;
}

static void *watchdog_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "chime-watchdog");
    set_prio("chimed", SCHED_FIFO, audio_prio + 1);
    const int64_t check_ns = 50 * 1000000LL;
    const int64_t write_limit_ns = (int64_t)watchdog_ms * 1000000LL;      /* connected, no progress */
    const int64_t reconnect_limit_ns = 4 * write_limit_ns;                /* reconnect not finished */
    uint64_t seen = 0;
    int64_t last = now_ns(), stalled = 0;
    for (;;) {
        struct timespec ts = { 0, (long)check_ns };
        nanosleep(&ts, NULL);
        int64_t now = now_ns(), dt = now - last;
        last = now;
        pthread_mutex_lock(&st_lock);
        uint64_t periods = st.periods;
        pthread_mutex_unlock(&st_lock);
        int connected = audio_connected;
        if (dt > 3 * check_ns || !ever_connected || (connected && periods != seen)) {
            stalled = 0;                        /* the watchdog itself was frozen, still booting, or moving */
        } else {
            stalled += dt;                      /* no audio is getting out */
        }
        seen = periods;
        if (stalled < (connected ? write_limit_ns : reconnect_limit_ns)) continue;

        const char *why = connected ? "audio stalled" : "reconnect stalled";
        int ms = (int)(stalled / 1000000LL);
        stalled = 0;
        pid_t pid = find_process("io-snd");
        if (pid > 0 && kill(pid, SIGKILL) == 0) {
            pthread_mutex_lock(&st_lock);
            st.watchdog++;
            pthread_mutex_unlock(&st_lock);
            printf("chimed: %s for %d ms, restarting io-snd (pid %d)\n", why, ms, (int)pid);
        } else {
            printf("chimed: %s for %d ms, but no io-snd to restart\n", why, ms);
        }
        fflush(stdout);
        struct timespec hold = { 1, 0 };        /* let slm restart io-snd and the audio thread reconnect */
        nanosleep(&hold, NULL);
        last = now_ns();
    }
    return NULL;
}

/* ------------------------------------------------------------ resource manager */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int rc = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (rc != EOK) return rc;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;
    char text[2048];
    int len = format_stats(text, sizeof text);
    size_t nbytes = 0;
    if (o->offset < len) {
        nbytes = (size_t)(len - o->offset);
        if (nbytes > msg->i.nbytes) nbytes = msg->i.nbytes;
    }
    MsgReply(ctp->rcvid, (long)nbytes, text + o->offset, nbytes);
    o->offset += nbytes;
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int rc = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (rc != EOK) return rc;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t n = _IO_WRITE_GET_NBYTES(msg);
    char text[256];
    size_t take = n < sizeof text - 1 ? n : sizeof text - 1;
    if (resmgr_msgread(ctp, text, take, sizeof msg->i) < 0) return errno;
    text[take] = '\0';
    int bad = 0;
    for (char *save = NULL, *w = strtok_r(text, " \t\r\n,", &save); w; w = strtok_r(NULL, " \t\r\n,", &save)) {
        if (!strcmp(w, "reset")) { stats_reset(); continue; }
        int t;
        for (t = 0; t < V_NTYPES && strcmp(w, vname[t]); t++) {
        }
        if (t < V_NTYPES) enqueue(t);
        else bad = 1;
    }
    if (bad) return EINVAL;
    _IO_SET_WRITE_NBYTES(ctp, n);
    return _RESMGR_NPARTS(0);
}

int main(int argc, char **argv)
{
    audio_prio = (int)opt_long(argc, argv, "--prio", 60);
    period_ms = (int)opt_long(argc, argv, "--period-ms", 5);
    nperiods = (int)opt_long(argc, argv, "--periods", 8);
    volume = opt_long(argc, argv, "--volume", 100) / 100.0;
    boot_chime = opt_flag(argc, argv, "--boot-chime");
    watchdog_ms = (int)opt_long(argc, argv, "--watchdog-ms", 250);
    if (opt_str(argc, argv, "--device")) device = opt_str(argc, argv, "--device");
    st.prio = audio_prio;
    st.nominal_ms = (double)opt_long(argc, argv, "--nominal-ms", 333);
    stats_reset();

    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t iofuncs;
    static iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = io_read;
    iofuncs.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    dispatch_t *dpp = dispatch_create();
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (!dpp || resmgr_attach(dpp, &rattr, CHIME_PATH, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) {
        perror("chimed: resmgr_attach " CHIME_PATH);
        return 1;
    }
    pthread_t th, wd;
    pthread_create(&th, NULL, audio_thread, NULL);
    if (watchdog_ms > 0) pthread_create(&wd, NULL, watchdog_thread, NULL);
    printf("chimed: %s ready (audio thread SCHED_FIFO %d, %d ms periods x %d, watchdog %d ms)\n",
           CHIME_PATH, audio_prio, period_ms, nperiods, watchdog_ms);
    fflush(stdout);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            perror("chimed: dispatch_block");
            return 1;
        }
        dispatch_handler(ctp);
    }
}
