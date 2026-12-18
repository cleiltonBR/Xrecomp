/*
 * apu_out.c -- which device backend stands behind xa2_* (v34).
 *
 * Android defaults to the AAudio output transplanted from hakuX
 * (apu_aaudio.c: callback + SPSC ring, LOW_LATENCY, reopen on route
 * change); RECOMP_AUDIO_OUT=sdl selects the SDL2 push queue that was the
 * only POSIX output through v33, unchanged. Other POSIX hosts keep SDL2
 * (asking for aaudio there logs and stays on SDL2). Windows keeps
 * XAudio2 (apu_xaudio2.c) and only the name/stats stubs below compile.
 *
 * The choice is read once, at xa2_init, and named in the log: a fallback
 * is never silent.
 */
#include "apu_xaudio2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)

/* 0 = SDL2, 1 = AAudio; -1 until xa2_init reads the environment. */
static int g_out_aaudio = -1;

static int out_is_aaudio(void)
{
    if (g_out_aaudio < 0) {
        const char *e = getenv("RECOMP_AUDIO_OUT");
#if defined(__ANDROID__)
        g_out_aaudio = 1;
#else
        g_out_aaudio = 0;
#endif
        if (e && *e) {
            if (!strcmp(e, "aaudio")) {
#if defined(__ANDROID__)
                g_out_aaudio = 1;
#else
                fprintf(stderr, "[APU] RECOMP_AUDIO_OUT=aaudio: AAudio is"
                        " Android-only, staying on SDL2\n");
                g_out_aaudio = 0;
#endif
            } else if (!strcmp(e, "sdl")) {
                g_out_aaudio = 0;
            } else {
                fprintf(stderr, "[APU] RECOMP_AUDIO_OUT=%s unknown"
                        " (aaudio|sdl): %s\n", e,
                        g_out_aaudio ? "aaudio" : "sdl");
            }
        }
    }
    return g_out_aaudio;
}

const char *xa2_backend_name(void)
{
    return out_is_aaudio() ? "AAudio (HakuX)" : "SDL2";
}

const char *xa2_out_id(void)
{
    return out_is_aaudio() ? "aaudio" : "sdl";
}

int xa2_init(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_init();
#endif
    return sdlxa2_init();
}

void xa2_shutdown(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio()) { aa_xa2_shutdown(); return; }
#endif
    sdlxa2_shutdown();
}

int xa2_is_active(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_is_active();
#endif
    return sdlxa2_is_active();
}

int xa2_submit_samples(const int16_t *samples, int num_samples)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_submit_samples(samples, num_samples);
#endif
    return sdlxa2_submit_samples(samples, num_samples);
}

int xa2_get_buffer_size(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_get_buffer_size();
#endif
    return sdlxa2_get_buffer_size();
}

int xa2_get_buffer_count(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_get_buffer_count();
#endif
    return sdlxa2_get_buffer_count();
}

int xa2_queued_samples(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_queued_samples();
#endif
    return sdlxa2_queued_samples();
}

void xa2_expect_drain(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio()) { aa_xa2_expect_drain(); return; }
#endif
    sdlxa2_expect_drain();
}

void xa2_clear(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio()) { aa_xa2_clear(); return; }
#endif
    sdlxa2_clear();
}

unsigned xa2_underruns(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_underruns();
#endif
    return sdlxa2_underruns();
}

uint64_t xa2_samples_played(void)
{
#if defined(__ANDROID__)
    if (out_is_aaudio())
        return aa_xa2_samples_played();
#endif
    return sdlxa2_samples_played();
}

void xa2_out_stats(Xa2OutStats *st)
{
    memset(st, 0, sizeof(*st));
    st->id = xa2_out_id();
#if defined(__ANDROID__)
    if (out_is_aaudio()) {
        aa_xa2_stats(&st->callbacks, &st->short_callbacks, &st->reopens,
                     &st->dropped, &st->rate, &st->burst, &st->stream_buf,
                     &st->stream_open);
        return;
    }
#endif
    sdlxa2_stats(&st->driver, &st->rate, &st->channels, &st->stream_buf,
                 &st->format);
    st->stream_open = sdlxa2_is_active();
}

#else /* _WIN32: apu_xaudio2.c is the backend; name/stats only */

const char *xa2_backend_name(void) { return "XAudio2"; }
const char *xa2_out_id(void) { return "xaudio2"; }

void xa2_out_stats(Xa2OutStats *st)
{
    memset(st, 0, sizeof(*st));
    st->id = "xaudio2";
    st->rate = 48000;
    st->channels = 2;
    st->stream_open = xa2_is_active();
}

#endif /* _WIN32 */
