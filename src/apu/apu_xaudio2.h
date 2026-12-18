/**
 * XAudio2 Audio Output Backend
 */
#ifndef APU_XAUDIO2_H
#define APU_XAUDIO2_H

#include <stdint.h>

/* The device backend behind these functions: XAudio2 on Windows
 * (apu_xaudio2.c); on POSIX apu_out.c dispatches between SDL2
 * (apu_sdl2.c) and, on Android by default, the AAudio output
 * transplanted from hakuX (apu_aaudio.c). RECOMP_AUDIO_OUT=aaudio|sdl
 * selects; same contract either way. */
const char *xa2_backend_name(void);   /* "AAudio (HakuX)" / "SDL2" / "XAudio2" */
const char *xa2_out_id(void);         /* "aaudio" / "sdl" / "xaudio2" */

/* Effective backend facts for the [APU] health / [AUD] lines: AAudio
 * callback counts and what the stream reports, or the SDL driver and
 * the spec it actually opened. Zero/NULL where a backend has none. */
typedef struct {
    const char *id;
    const char *driver;        /* SDL only */
    uint64_t callbacks;        /* AAudio only */
    uint64_t short_callbacks;  /* AAudio: callbacks the ring could not fill */
    uint64_t reopens;          /* AAudio: streams reopened after a loss */
    uint64_t dropped;          /* AAudio ring: frames dropped (overflow/clear) */
    int rate;                  /* stream/device sample rate as opened */
    int channels;              /* SDL only */
    int burst;                 /* AAudio frames per burst */
    int stream_buf;            /* AAudio buffer frames / SDL device samples */
    unsigned format;           /* SDL only */
    int stream_open;
} Xa2OutStats;
void xa2_out_stats(Xa2OutStats *st);

#if !defined(_WIN32)
/* The two POSIX backends behind the dispatcher (apu_out.c). */
int sdlxa2_init(void);
void sdlxa2_shutdown(void);
int sdlxa2_is_active(void);
int sdlxa2_submit_samples(const int16_t *samples, int num_samples);
int sdlxa2_get_buffer_size(void);
int sdlxa2_get_buffer_count(void);
int sdlxa2_queued_samples(void);
void sdlxa2_expect_drain(void);
void sdlxa2_clear(void);
unsigned sdlxa2_underruns(void);
uint64_t sdlxa2_samples_played(void);
void sdlxa2_stats(const char **driver, int *freq, int *channels,
                  int *samples, unsigned *format);
#if defined(__ANDROID__)
int aa_xa2_init(void);
void aa_xa2_shutdown(void);
int aa_xa2_is_active(void);
int aa_xa2_submit_samples(const int16_t *samples, int num_samples);
int aa_xa2_get_buffer_size(void);
int aa_xa2_get_buffer_count(void);
int aa_xa2_queued_samples(void);
void aa_xa2_expect_drain(void);
void aa_xa2_clear(void);
unsigned aa_xa2_underruns(void);
uint64_t aa_xa2_samples_played(void);
void aa_xa2_stats(uint64_t *callbacks, uint64_t *short_callbacks,
                  uint64_t *reopens, uint64_t *dropped,
                  int *rate, int *burst, int *stream_buf, int *stream_open);
#endif
#endif

/* Initialize the device backend. Returns 1 on success, 0 on failure. */
int xa2_init(void);

/* Shut down XAudio2 and release all resources. */
void xa2_shutdown(void);

/* Returns 1 if XAudio2 is active. */
int xa2_is_active(void);

/* Submit interleaved stereo 16-bit samples. Returns 1 if accepted. */
int xa2_submit_samples(const int16_t *samples, int num_samples);

/* Get the preferred buffer size in samples. */
int xa2_get_buffer_size(void);

/* Number of device buffers the voice may hold. */
int xa2_get_buffer_count(void);

/* Samples handed over and not yet played (queued buffers plus the partly
 * filled one). Also counts underruns: see xa2_underruns. */
int xa2_queued_samples(void);

/* The queue is about to drain on purpose (the frame thread is pausing):
 * the dry spell that follows is not an underrun. */
void xa2_expect_drain(void);

/* Drop every sample queued and not yet played (a save state was loaded:
 * what was queued belongs to the timeline the load left). The drain that
 * follows is not an underrun. */
void xa2_clear(void);

/* Pacing marks in samples for count buffers of buf_samples, fed one period
 * (period samples) at a time. A period is submitted only while queued <
 * high, so high is capped where that period could fill a buffer the voice
 * has no slot for: queued + period must stay below (count + 1) buffers
 * (count on the voice, one staging). Exact in samples, so buffer sizes that
 * are not multiples of the period work too. low is half of high. */
static inline void xa2_pacing_marks(int buf_samples, int count, int period,
                                    int *low, int *high)
{
    int h = buf_samples * count;
    int cap = buf_samples * (count + 1) - period;
    if (h > cap) h = cap;
    if (h < 1) h = 1;
    *high = h;
    *low = h / 2;
}

/* Times the voice ran dry after audio started ([XA2] underrun x%u). */
unsigned xa2_underruns(void);

/* Samples the device has consumed since init: XAudio2's SamplesPlayed, or
 * on SDL2 everything queued minus what is still queued. Read against the
 * wall clock this is the host-side starvation measure: while the device
 * plays, it advances 48000 a second; whatever it falls behind is silence
 * the device inserted (an underrun the WAV tap, which records submissions,
 * cannot see). */
uint64_t xa2_samples_played(void);

#endif /* APU_XAUDIO2_H */
