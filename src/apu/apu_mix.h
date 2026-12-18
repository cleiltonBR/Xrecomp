/*
 * apu_mix.h -- what stands in for the GP's mix: the mixbin downmix to stereo
 * and a native I3DL2-style reverb (XBA-122).
 *
 * This project's own code (MIT, see LICENSE), not derived from xemu: the GP's
 * real job is a DSP56300 program (DirectSound's effects image) that this
 * runtime does not run. docs/technical/apu-dsp.md says why and what this
 * approximates.
 *
 * Mixbin numbering is DirectSound's public DSMIXBIN_* enumeration, which a
 * title's voices are routed by whatever image is loaded:
 *
 *    0 front L    1 front R    2 centre    3 LFE    4 back L    5 back R
 *    6..9  XTLK front L/R, back L/R (HRTF'd 3D voices, crosstalk stage)
 *   10     I3DL2 reverb send (mono)
 *   11..30 FX sends 0..19 (the effects image decides what they feed)
 *   31     unnamed
 */
#ifndef APU_MIX_H
#define APU_MIX_H

#include <stdint.h>

#define APU_MIX_BINS    32
#define APU_MIX_SAMPLES 32           /* one GP frame: 32 samples at 48 kHz */
#define APU_MIX_RATE    48000

#define APU_MIXBIN_I3DL2   10
#define APU_MIXBIN_FXSEND0 11

#ifdef __cplusplus
extern "C" {
#endif

/* How the mix becomes stereo (RECOMP_APU_MIXDOWN). */
enum {
    APU_MIXDOWN_TWO = 0,    /* bins 0/1 only (RECOMP_APU_MIXDOWN_ALL=0) */
    APU_MIXDOWN_SUM = 1,    /* every bin, even left / odd right, unity (before XBA-122) */
    APU_MIXDOWN_ROUTED = 2, /* by role, standard downmix coefficients (XBA-122) */
    APU_MIXDOWN_HAKUX = 3,  /* each voice once, at its largest bin gain (default, v34) */
};

/* The mode from RECOMP_APU_MIXDOWN (hakux|routed|sum|two), else
 * RECOMP_APU_MIXDOWN_ALL=0 -> two, else hakux. Re-read after
 * apu_mix_reset_config(). */
int apu_mix_mode(void);

/* "hakux" / "routed" / "sum" / "two", for the [AUD] line. */
const char *apu_mix_mode_name(int mode);

/* The hakuX voice mix (its VP monitor mix, the default output there with
 * use_dsp=false): a voice is mixed into stereo once, at the largest of
 * its eight bin gains, instead of once per bin it is routed to -- the
 * routed downmix summed the same source from front+centre+back+send and
 * saturated on peaks (v33 log: clip=487 with no underrun). bin_gains are
 * the per-bin gains (attenuate(vol)/headroom, before the amplitude
 * envelope); gains landing in mp_bin (the multipass bin a sub-voice
 * feeds, -1 for none) are excluded, because that sub-mix is mixed again
 * by the destination voice. A voice routed only to a send bin is still
 * audible: its largest gain is that send's. */
float apu_mix_max_gain(const float bin_gains[8], const int bins[8], int mp_bin);

/* Left/right gain of bin b in a mode. reverb_on: the I3DL2 send (bin 10) is
 * then the reverb's input and has no dry path. */
void apu_mix_bin_gain(int mode, int b, int reverb_on, float *gl, float *gr);

/* ── I3DL2 listener parameters (the I3DL2 guideline's units) ── */
typedef struct ApuI3dl2 {
    int32_t room, room_hf;              /* mB */
    float   room_rolloff;
    float   decay_time, decay_hf_ratio; /* s, ratio */
    int32_t reflections;                /* mB */
    float   reflections_delay;          /* s */
    int32_t reverb;                     /* mB */
    float   reverb_delay;               /* s */
    float   diffusion, density;         /* % */
    float   hf_reference;               /* Hz */
} ApuI3dl2;

/* The I3DL2 guideline's named presets ("generic", "room", "cave", ...);
 * returns 0 for an unknown name. */
int apu_i3dl2_preset(const char *name, ApuI3dl2 *out);
const char *apu_i3dl2_preset_name(int i);   /* NULL past the last */

/* The reverb. Opaque, allocated once: no allocation on the audio thread. */
typedef struct ApuReverb ApuReverb;
ApuReverb *apu_reverb_create(void);
void apu_reverb_destroy(ApuReverb *rv);
void apu_reverb_set(ApuReverb *rv, const ApuI3dl2 *p);
void apu_reverb_clear(ApuReverb *rv);
/* One frame: mono send in, stereo wet added to out[i][0..1]. */
void apu_reverb_process(ApuReverb *rv, const float *in, float (*out)[2], int n);

/* RECOMP_APU_REVERB: 0 = off (default), else the preset to run
 * (on/1 = generic). *p is filled when on. */
int apu_mix_reverb_config(ApuI3dl2 *p, const char **name);

/* Forget the cached environment (tests). */
void apu_mix_reset_config(void);

/* The whole stage: bins -> stereo float, the reverb fed from bin 10 when rv
 * is non-NULL. out is overwritten. */
void apu_mix_frame(int mode, const float bins[APU_MIX_BINS][APU_MIX_SAMPLES],
                   ApuReverb *rv, float out[APU_MIX_SAMPLES][2]);

#ifdef __cplusplus
}
#endif

#endif /* APU_MIX_H */
