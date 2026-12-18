/*
 * MCPX APU Audio Emulation - Public API
 *
 * Extracted from xemu (LGPL v2+), adapted for standalone use.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MCPXAPUState MCPXAPUState;

/* Initialize the APU emulation.
 * ram_ptr: pointer to the base of Xbox physical RAM (64MB).
 * Returns the APU state, or NULL on failure. */
MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);

/* Shut down and free the APU state. */
void mcpx_apu_shutdown(MCPXAPUState *d);

/* MMIO read from APU register space (addr is offset from 0xFE800000). */
uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size);

/* MMIO write to APU register space (addr is offset from 0xFE800000). */
void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size);

/* A diagnostic switch (RECOMP_APU_TRACE, RECOMP_APU_RING, ...) is on when
 * set, non-empty and not starting with '0'. */
int apu_env_on(const char *name);

/* Diag v7: total loop-wrap completion notifiers posted (apu_vp.c), for the
 * fps heartbeat. 0 with a looping voice running means the wrap path or the
 * RECOMP_APU_LOOP_NOTIFY switch never fired; >0 with the title still
 * polling GetStatus means the guest lib did not consume the completion. */
unsigned long long mcpx_apu_loop_notify_count(void);
/* v17 anti-crackling snapshot for the fps heartbeat ([AUD] line): device
 * buffer geometry, lifetime queue minimum / submit gap / dropped periods
 * (copies of the [APU] health window counters, so reading them never
 * consumes a health window), hard-clamp saturations and anti-click
 * fade-ins applied. Any pointer may be NULL. Weak-linked by the caller. */
void mcpx_apu_aud_snapshot(int *buf_samples, int *buf_count, int *q_min,
                           unsigned *underruns,
                           unsigned long long *gap_max_us,
                           unsigned long long *dropped,
                           unsigned long long *clip,
                           unsigned long long *fadeins,
                           const char **out_id, const char **mix_name,
                           int *hrtf_on,
                           unsigned long long *clip_mix,
                           unsigned long long *clip_sw,
                           float *peak_pre,
                           unsigned long long *short_cb);
/* Diag v8: wraps suppressed by coalescing + [SND] consumption sample. */
unsigned long long mcpx_apu_loop_coalesced_count(void);
void mcpx_apu_snd_state_log(void);
/* Diag v12: arm on-demand index-3 loop notifier posting (apu_vp.c).
 * Called by the CS-storm detector (kernel_rtl.c) when the MOH EA audio
 * teardown spin is detected; posts then happen on the APU thread and
 * disarm on consumption, a 5 s window, or 64 posts. */
void mcpx_apu_idx3_arm_ondemand(uint32_t cs, uint32_t caller);
void mcpx_apu_dpc_trace_begin(uint32_t routine, uint32_t context);
void mcpx_apu_dpc_trace_end(uint32_t routine, uint32_t context);
/* Diag v10: ISR/ISTS/IRQ consumption-path counters (apu_core.c). */
void mcpx_apu_diag_counters(unsigned long long *isr,
                            unsigned long long *claimed,
                            unsigned long long *declined,
                            unsigned long long *acks,
                            unsigned long long *fev_acks,
                            unsigned long long *posted,
                            unsigned long long *held, uint32_t *routine);

/* Play a 440Hz test tone through the APU pipeline to verify audio output.
 * Directly programs a voice without going through DirectSound. */
void mcpx_apu_play_test_tone(MCPXAPUState *d);

/* ============================================================
 * Software mixer - DirectSound buffer bridge
 *
 * DirectSound buffers register here. The APU frame thread
 * mixes active buffers directly into the waveOut output,
 * bypassing the VP hardware voice pipeline.
 * ============================================================ */

#define APU_MIXER_MAX_VOICES 64

typedef struct APUMixerVoice {
    volatile int     active;       /* 1 = playing, 0 = stopped */
    volatile int     looping;      /* 1 = loop, 0 = one-shot */
    const int16_t   *pcm_data;     /* Pointer to 16-bit PCM samples */
    uint32_t         pcm_bytes;    /* Total buffer size in bytes */
    uint32_t         num_channels;  /* 1=mono, 2=stereo */
    uint32_t         sample_rate;   /* e.g. 22050, 44100, 48000 */
    uint64_t         play_offset; /* Source frame position, 16 fractional bits */
    float            volume;       /* 0.0 to 1.0 */
    int              allocated;    /* handed out by apu_mixer_alloc_voice, until apu_mixer_free_voice */
} APUMixerVoice;

/* Allocate a mixer voice slot. Returns slot index or -1 if full. */
int apu_mixer_alloc_voice(void);

/* Free a mixer voice slot. */
void apu_mixer_free_voice(int slot);

/* Get pointer to a mixer voice for configuration. */
APUMixerVoice *apu_mixer_get_voice(int slot);

/* Give a voice its PCM (16-bit, NULL / 0 for none) and format, under the
 * mixer lock; the position goes back to the start. The voice is stopped first. */
void apu_mixer_set_pcm(int slot, const int16_t *pcm, uint32_t bytes,
                       uint32_t num_channels, uint32_t sample_rate);

/* Seek in PCM bytes (rounded down to a whole frame). Returns 0 if invalid. */
int apu_mixer_set_position(int slot, uint32_t byte_offset);

/* Snapshot playback state under the mixer lock; output pointers may be NULL. */
void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping);

/* Start/resume or stop playback without changing the current position. */
void apu_mixer_play(int slot, int looping);
void apu_mixer_stop(int slot);

#ifdef __cplusplus
}
#endif
