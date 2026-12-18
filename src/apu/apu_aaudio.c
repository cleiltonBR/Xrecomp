/*
 * apu_aaudio.c -- the AAudio output backend (Android, v34).
 *
 * Transplanted and adapted from hakuX's APU output (native/dev/apu/out.c
 * at a6183db, GPL-3.0-or-later; see NOTICE and LICENSES/GPL-3.0.txt): the
 * frame thread pushes each EP period (256 stereo frames) into an SPSC
 * ring (apu_ring.h) and AAudio's data callback drains it on the device's
 * real-time thread -- 48 kHz PCM I16 stereo, LOW_LATENCY, the callback
 * never waits (what the ring has, the rest silence, counted). A stream
 * lost (headset/Bluetooth/route change) or none opened: a reopen thread
 * drains the ring at the device's rate (the sound goes nowhere, the APU
 * keeps its timing) and opens a stream again every second. The activity
 * pausing pauses the stream (requestPause/start), as in hakuX.
 *
 * What this runtime needed on top, to satisfy the xa2_* contract
 * (apu_xaudio2.h) whole: pacing marks (512 frames/callback x 3 by
 * default, so low=768/high=1536 queued -- hakuX's watermarks, half the
 * SDL push queue's v17 cushion; RECOMP_AUDIO_BUF_SAMPLES still sets the
 * frames per callback and RECOMP_AUDIO_BUF_COUNT the count), the
 * underrun detector with xa2_expect_drain, xa2_clear discarding the
 * queued timeline, and samples_played = submitted - queued. Opening
 * failing is not fatal and never falls back to SDL silently: the silent
 * drain + reopen runs and the log names it (RECOMP_AUDIO_OUT=sdl is the
 * explicit way back to the v33 output).
 *
 * The callback touches only the ring's atomics and counters: no runtime
 * lock is ever taken on the device's thread.
 */
#include "apu_xaudio2.h"

#if defined(__ANDROID__)

#include "apu_ring.h"
#include "platform/recomp_lifecycle.h"

#include <aaudio/AAudio.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AA_RATE        48000
#define AA_BUF_DEFAULT 512     /* frames per callback, as in hakuX */
#define AA_COUNT_DEFAULT 3     /* pacing: low 768, high 1536 queued */
#define AA_BUF_MIN     128
#define AA_BUF_MAX     4096
#define AA_COUNT_MIN   2
#define AA_COUNT_MAX   8
#define AA_RING_MIN    12288   /* hakuX's ring: 48 EP periods, 256 ms */
#define AA_REOPEN_NS   1000000000LL

static struct {
    ApuRing ring;
    int16_t *ring_buf;
    int buf_samples;           /* frames per callback */
    int buf_count;             /* pacing count */
    int initialized;
    int started;               /* a period has been submitted */
    int dry;                   /* underrun spell in progress / expected */
    unsigned underruns;
    uint64_t submitted;        /* frames handed over, ever (minus clears) */
    uint64_t callbacks, short_callbacks, reopens;
    int stream_rate;           /* what the opened stream reports */
    int stream_burst;          /* frames per burst it reports */
    int stream_buf;            /* its buffer size in frames */
    pthread_mutex_t mu;        /* stream, app_paused, stop */
    AAudioStream *stream;      /* NULL: none (reopen thread drains) */
    int app_paused;
    int stop;                  /* shutdown: reopen thread exits */
    int reopening;             /* reopen thread runs (atomic) */
    pthread_t reopen_thread;
    int reopen_thread_valid;
} g_aa = { .mu = PTHREAD_MUTEX_INITIALIZER };

static int env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v;
    if (!e || !*e) return def;
    v = atoi(e);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

/* One callback's worth: what the ring has, the rest silence (a short
 * callback, counted). Never waits. App paused: silence, ring kept (the
 * frame thread stops at its high watermark). */
static void aa_fill(int16_t *out, int frames)
{
    int n;
    /* atomic: the callback never takes a lock */
    int paused = __atomic_load_n(&g_aa.app_paused, __ATOMIC_RELAXED);
    if (paused) {
        memset(out, 0, (size_t)frames * 2 * sizeof(int16_t));
        return;
    }
    n = apu_ring_pop(&g_aa.ring, out, frames);
    __atomic_add_fetch(&g_aa.callbacks, 1, __ATOMIC_RELAXED);
    if (n < frames) {
        __atomic_add_fetch(&g_aa.short_callbacks, 1, __ATOMIC_RELAXED);
        memset(out + 2 * n, 0, (size_t)(frames - n) * 2 * sizeof(int16_t));
    }
}

static aaudio_data_callback_result_t aa_on_data(AAudioStream *s, void *user,
                                                void *data, int32_t frames)
{
    (void)s; (void)user;
    aa_fill((int16_t *)data, frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void aa_on_error(AAudioStream *s, void *user, aaudio_result_t error);

/* A stream on the default device, not started; NULL (*r: why) if none. */
static AAudioStream *aa_open_stream(aaudio_result_t *r)
{
    AAudioStreamBuilder *b = NULL;
    AAudioStream *s = NULL;

    *r = AAudio_createStreamBuilder(&b);
    if (*r == AAUDIO_OK) {
        AAudioStreamBuilder_setSampleRate(b, AA_RATE);
        AAudioStreamBuilder_setChannelCount(b, 2);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
        AAudioStreamBuilder_setPerformanceMode(b,
                                               AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setFramesPerDataCallback(b, g_aa.buf_samples);
        AAudioStreamBuilder_setDataCallback(b, aa_on_data, NULL);
        AAudioStreamBuilder_setErrorCallback(b, aa_on_error, NULL);
        *r = AAudioStreamBuilder_openStream(b, &s);
        AAudioStreamBuilder_delete(b);
        if (*r != AAUDIO_OK)
            s = NULL;
    }
    if (s) {
        g_aa.stream_rate = AAudioStream_getSampleRate(s);
        g_aa.stream_burst = AAudioStream_getFramesPerBurst(s);
        g_aa.stream_buf = AAudioStream_getBufferSizeInFrames(s);
    }
    return s;
}

/* g_aa.mu held: the stream started (false: it would not) */
static int aa_start_locked(void)
{
    aaudio_result_t r = AAudioStream_requestStart(g_aa.stream);
    if (r != AAUDIO_OK)
        fprintf(stderr, "[AAUDIO] output stream: start failed (%s)\n",
                AAudio_convertResultToText(r));
    return r == AAUDIO_OK;
}

/* The stream lost or none opened: close the old one, then open again
 * every second until one starts, draining the ring at the device's rate
 * meanwhile (one consumer at a time: the old stream is closed before,
 * the new one started after). */
static void *aa_reopen_thread(void *arg)
{
    AAudioStream *old;
    int16_t *buf;
    int frames = g_aa.buf_samples;
    long period_ns = (long)((int64_t)frames * 1000000000LL / AA_RATE);
    struct timespec next;
    int64_t waited_ns = AA_REOPEN_NS;    /* try at once */
    int said = 0;

    (void)arg;
    pthread_mutex_lock(&g_aa.mu);
    old = g_aa.stream;
    g_aa.stream = NULL;
    pthread_mutex_unlock(&g_aa.mu);
    if (old) {
        AAudioStream_requestStop(old);
        AAudioStream_close(old);         /* no more callbacks from it */
    }

    buf = (int16_t *)malloc((size_t)frames * 2 * sizeof(int16_t));
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        int stop;
        pthread_mutex_lock(&g_aa.mu);
        stop = g_aa.stop;
        pthread_mutex_unlock(&g_aa.mu);
        if (stop)
            break;
        if (waited_ns >= AA_REOPEN_NS) {
            aaudio_result_t r;
            AAudioStream *s;
            waited_ns = 0;
            s = aa_open_stream(&r);
            if (s) {
                int ok;
                pthread_mutex_lock(&g_aa.mu);
                g_aa.stream = s;
                ok = !g_aa.stop && (__atomic_load_n(&g_aa.app_paused, __ATOMIC_RELAXED) || aa_start_locked());
                if (ok)
                    __atomic_store_n(&g_aa.reopening, 0, __ATOMIC_RELEASE);
                else
                    g_aa.stream = NULL;
                pthread_mutex_unlock(&g_aa.mu);
                if (ok) {
                    __atomic_add_fetch(&g_aa.reopens, 1, __ATOMIC_RELAXED);
                    fprintf(stderr, "[AAUDIO] output stream open again"
                            " (rate=%d burst=%d buf=%d)\n",
                            g_aa.stream_rate, g_aa.stream_burst,
                            g_aa.stream_buf);
                    free(buf);
                    return NULL;
                }
                AAudioStream_close(s);
            } else if (!said) {
                said = 1;
                fprintf(stderr, "[AAUDIO] no output stream (%s); draining"
                        " without sound, trying again each second"
                        " (RECOMP_AUDIO_OUT=sdl is the explicit fallback)\n",
                        AAudio_convertResultToText(r));
            }
        }
        next.tv_nsec += period_ns;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        if (buf)
            aa_fill(buf, frames);
        waited_ns += period_ns;
    }
    free(buf);
    __atomic_store_n(&g_aa.reopening, 0, __ATOMIC_RELEASE);
    return NULL;
}

static void aa_reopen(void)
{
    if (__atomic_exchange_n(&g_aa.reopening, 1, __ATOMIC_ACQ_REL))
        return;
    if (pthread_create(&g_aa.reopen_thread, NULL, aa_reopen_thread, NULL) == 0)
        g_aa.reopen_thread_valid = 1;
    else
        __atomic_store_n(&g_aa.reopening, 0, __ATOMIC_RELEASE);
}

/* AAudio's own thread, after the stream is lost: closed and opened again
 * on another thread, never in this callback. */
static void aa_on_error(AAudioStream *s, void *user, aaudio_result_t error)
{
    int current, stop;
    (void)user;
    pthread_mutex_lock(&g_aa.mu);
    current = s == g_aa.stream;
    stop = g_aa.stop;
    pthread_mutex_unlock(&g_aa.mu);
    if (current && !stop) {
        fprintf(stderr, "[AAUDIO] output stream lost (%s); opening it again\n",
                AAudio_convertResultToText(error));
        aa_reopen();
    }
}

/* App in the background: the stream stops pulling, ring kept; resuming
 * starts it again (or reopens it if that fails), as in hakuX. */
static void aa_on_lifecycle(int paused, void *user)
{
    (void)user;
    pthread_mutex_lock(&g_aa.mu);
    __atomic_store_n(&g_aa.app_paused, paused, __ATOMIC_RELAXED);
    if (g_aa.stream && g_aa.initialized && !g_aa.stop) {
        if (paused)
            AAudioStream_requestPause(g_aa.stream);
        else if (!aa_start_locked()) {
            pthread_mutex_unlock(&g_aa.mu);
            aa_reopen();
            return;
        }
    }
    pthread_mutex_unlock(&g_aa.mu);
}

int aa_xa2_init(void)
{
    aaudio_result_t r;
    AAudioStream *s;
    int ok, cap, low, high;
    static int listening;

    if (g_aa.initialized)
        return 1;
    g_aa.buf_samples = env_int("RECOMP_AUDIO_BUF_SAMPLES", AA_BUF_DEFAULT,
                               AA_BUF_MIN, AA_BUF_MAX);
    g_aa.buf_count = env_int("RECOMP_AUDIO_BUF_COUNT", AA_COUNT_DEFAULT,
                             AA_COUNT_MIN, AA_COUNT_MAX);
    cap = g_aa.buf_samples * g_aa.buf_count + 512;
    if (cap < AA_RING_MIN)
        cap = AA_RING_MIN;
    g_aa.ring_buf = (int16_t *)calloc((size_t)cap, 2 * sizeof(int16_t));
    if (!g_aa.ring_buf) {
        fprintf(stderr, "[AAUDIO] ring allocation failed (%d frames)\n", cap);
        return 0;
    }
    apu_ring_init(&g_aa.ring, g_aa.ring_buf, (uint32_t)cap);
    g_aa.started = 0;
    g_aa.dry = 0;
    g_aa.submitted = 0;
    pthread_mutex_lock(&g_aa.mu);
    g_aa.stop = 0;
    pthread_mutex_unlock(&g_aa.mu);

    s = aa_open_stream(&r);
    pthread_mutex_lock(&g_aa.mu);
    g_aa.initialized = 1;
    g_aa.stream = s;
    ok = s && (__atomic_load_n(&g_aa.app_paused, __ATOMIC_RELAXED) || aa_start_locked());
    pthread_mutex_unlock(&g_aa.mu);
    if (!listening)
        listening = recomp_lifecycle_listen(aa_on_lifecycle, NULL) == 0;
    xa2_pacing_marks(g_aa.buf_samples, g_aa.buf_count, 256, &low, &high);
    if (ok)
        fprintf(stderr, "[AAUDIO] audio initialized: 48000 Hz stereo 16-bit"
                " LOW_LATENCY, %d frames/callback x %d (pacing %d..%d queued),"
                " stream rate=%d burst=%d buf=%d, ring=%d frames\n",
                g_aa.buf_samples, g_aa.buf_count, low, high,
                g_aa.stream_rate, g_aa.stream_burst, g_aa.stream_buf, cap);
    else {
        /* Not fatal, and no silent SDL fallback: the reopen thread drains
         * the ring at the device's rate until a stream opens. */
        fprintf(stderr, "[AAUDIO] no output stream at init (%s); silent"
                " drain + reopen (RECOMP_AUDIO_OUT=sdl for the SDL output)\n",
                s ? "start failed" : AAudio_convertResultToText(r));
        aa_reopen();
    }
    return 1;
}

void aa_xa2_shutdown(void)
{
    AAudioStream *s;
    if (!g_aa.initialized)
        return;
    pthread_mutex_lock(&g_aa.mu);
    g_aa.stop = 1;
    s = g_aa.stream;
    g_aa.stream = NULL;
    pthread_mutex_unlock(&g_aa.mu);
    if (s) {
        AAudioStream_requestStop(s);
        AAudioStream_close(s);
    }
    if (g_aa.reopen_thread_valid) {
        pthread_join(g_aa.reopen_thread, NULL);
        g_aa.reopen_thread_valid = 0;
    }
    fprintf(stderr, "[AAUDIO] shut down (submitted=%llu underruns=%u"
            " callbacks=%llu short_callbacks=%llu reopens=%llu dropped=%llu)\n",
            (unsigned long long)g_aa.submitted, g_aa.underruns,
            (unsigned long long)__atomic_load_n(&g_aa.callbacks, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_aa.short_callbacks, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_aa.reopens, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&g_aa.ring.dropped, __ATOMIC_RELAXED));
    free(g_aa.ring_buf);
    g_aa.ring_buf = NULL;
    g_aa.initialized = 0;
}

int aa_xa2_is_active(void)
{
    return g_aa.initialized;
}

/* Hand one EP period to the ring. The ring copies; nothing is refused by
 * depth (overflow drops the oldest, counted). */
int aa_xa2_submit_samples(const int16_t *samples, int num_samples)
{
    if (!g_aa.initialized || num_samples <= 0)
        return 0;
    apu_ring_push(&g_aa.ring, samples, num_samples);
    g_aa.submitted += (uint64_t)num_samples;
    g_aa.started = 1;
    return 1;
}

int aa_xa2_get_buffer_size(void)
{
    return g_aa.buf_samples;
}

int aa_xa2_get_buffer_count(void)
{
    return g_aa.buf_count;
}

/* Queued and not yet played; also the underrun detector, with the SDL
 * backend's semantics: an empty ring after audio started is one dry
 * spell (the callback padded silence), unless xa2_expect_drain announced
 * it. short_callbacks counts the finer grain. */
int aa_xa2_queued_samples(void)
{
    uint64_t q;
    if (!g_aa.initialized)
        return 0;
    q = apu_ring_queued(&g_aa.ring);
    if (q == 0 && g_aa.started) {
        if (!g_aa.dry) {
            g_aa.dry = 1;
            g_aa.underruns++;
        }
    } else {
        g_aa.dry = 0;
    }
    return (int)q;
}

void aa_xa2_expect_drain(void)
{
    g_aa.dry = 1;
}

void aa_xa2_clear(void)
{
    uint64_t dropped;
    if (!g_aa.initialized)
        return;
    dropped = apu_ring_clear(&g_aa.ring);
    /* Played stays where it was: the cleared samples were never played. */
    g_aa.submitted -= dropped < g_aa.submitted ? dropped : g_aa.submitted;
    g_aa.dry = 1;
}

unsigned aa_xa2_underruns(void)
{
    return g_aa.underruns;
}

uint64_t aa_xa2_samples_played(void)
{
    uint64_t q;
    if (!g_aa.initialized)
        return 0;
    q = apu_ring_queued(&g_aa.ring);
    return g_aa.submitted > q ? g_aa.submitted - q : 0;
}

void aa_xa2_stats(uint64_t *callbacks, uint64_t *short_callbacks,
                  uint64_t *reopens, uint64_t *dropped,
                  int *rate, int *burst, int *stream_buf, int *stream_open)
{
    if (callbacks)
        *callbacks = __atomic_load_n(&g_aa.callbacks, __ATOMIC_RELAXED);
    if (short_callbacks)
        *short_callbacks = __atomic_load_n(&g_aa.short_callbacks, __ATOMIC_RELAXED);
    if (reopens)
        *reopens = __atomic_load_n(&g_aa.reopens, __ATOMIC_RELAXED);
    if (dropped)
        *dropped = __atomic_load_n(&g_aa.ring.dropped, __ATOMIC_RELAXED);
    if (rate) *rate = g_aa.stream_rate;
    if (burst) *burst = g_aa.stream_burst;
    if (stream_buf) *stream_buf = g_aa.stream_buf;
    if (stream_open) {
        pthread_mutex_lock(&g_aa.mu);
        *stream_open = g_aa.stream != NULL;
        pthread_mutex_unlock(&g_aa.mu);
    }
}

#endif /* __ANDROID__ */
