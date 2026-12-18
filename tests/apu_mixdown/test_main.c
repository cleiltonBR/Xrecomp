/* How the VP mix becomes stereo (RECOMP_APU_MIXDOWN), three arms, one
 * process each (apu_mix_mode caches its getenv):
 *
 *   routed  bins 6..10 reach the frame buffer (XBA-122); the I3DL2 send
 *           alone is audible dry at -6 dB.
 *   two     the same signal is lost (the negative control: bins 0/1 only).
 *   hakux   v34 default: the output is the VP's voice-once mix
 *           (sample_buf), not a sum of bins -- bin signal alone does not
 *           reach the output, sample_buf does, and the per-voice gain
 *           decision (apu_mix_max_gain) keeps a send-only voice audible
 *           and a multipass sub-voice out of the stereo mix while the
 *           destination voice mixes the sub-mix.
 *
 * Run with: ctest --test-dir <build> (see CMakeLists.txt) */
#include "apu_state.h"
#include "apu_mix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }
/* Host builds link the runtime without the vendored hakuX renderer core
 * (Android-only), but nv2a_hakux_host.c references its barrier notes.
 * Nothing here renders; no-op stubs keep the host test linking. */
void hle_mem_host_wrote(unsigned pa, unsigned len) { (void)pa; (void)len; }
void hle_barrier_freed(unsigned pa, unsigned len) { (void)pa; (void)len; }
void hle_barrier_unguard_range(unsigned pa, unsigned len) { (void)pa; (void)len; }


static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static MCPXAPUState *fresh_state(void)
{
    /* Zeroed is deliberately enough: ram_ptr NULL makes dsp_ack_frame
     * return before it touches guest memory, and monitor.point 0 is
     * MON_AC97, which is not MON_VP, so the mixdown runs. */
    return (MCPXAPUState *)calloc(1, sizeof(MCPXAPUState));
}

static int frame_nonzero(MCPXAPUState *d, int ch)
{
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (d->monitor.frame_buf[i][ch])
            return 1;
    return 0;
}

int main(void)
{
    const char *arm = getenv("RECOMP_TEST_MIXDOWN_EXPECT");
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    MCPXAPUState *d = fresh_state();
    int b, i;

    if (!d || !arm) { fprintf(stderr, "setup failed\n"); return 2; }
    printf("arm=%s mode=%s\n", arm, apu_mix_mode_name(apu_mix_mode()));

    if (!strcmp(arm, "routed") || !strcmp(arm, "two")) {
        /* Signal ONLY above bin 1 (the bins JSRF's 3D voices land in). */
        for (b = 6; b <= 10; b++)
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                mixbins[b][i] = 0.5f;
        mcpx_apu_dsp_frame(d, mixbins);
        if (!strcmp(arm, "routed")) {
            check(apu_mix_mode() == APU_MIXDOWN_ROUTED, "mode is routed");
            check(frame_nonzero(d, 0) && frame_nonzero(d, 1),
                  "bins 6..10 reach both channels");
        } else {
            check(apu_mix_mode() == APU_MIXDOWN_TWO, "mode is two");
            check(!frame_nonzero(d, 0) && !frame_nonzero(d, 1),
                  "bins above 1 are discarded (negative control)");
        }
    } else if (!strcmp(arm, "hakux")) {
        float gains[8];
        int bins[8];

        check(apu_mix_mode() == APU_MIXDOWN_HAKUX, "mode is hakux (default)");

        /* Bin signal alone must NOT reach the output: no bin summing. */
        for (b = 0; b < NUM_MIXBINS; b++)
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                mixbins[b][i] = 0.9f;
        mcpx_apu_dsp_frame(d, mixbins);
        check(!frame_nonzero(d, 0) && !frame_nonzero(d, 1),
              "bins are not summed into the output");

        /* The voice-once mix (sample_buf) is the output. */
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->vp.sample_buf[i][0] = 0.25f;
            d->vp.sample_buf[i][1] = -0.25f;
        }
        memset(mixbins, 0, sizeof(mixbins));
        mcpx_apu_dsp_frame(d, mixbins);
        check(frame_nonzero(d, 0) && frame_nonzero(d, 1),
              "sample_buf (voice-once mix) reaches both channels");
        check(d->monitor.frame_buf[0][0] > 8000 &&
              d->monitor.frame_buf[0][1] < -8000,
              "sample_buf level passes through unscaled");

        /* A voice routed only to the I3DL2 send (bin 10): its largest
         * gain is the send's, so it stays audible in hakux mode. */
        memset(gains, 0, sizeof(gains));
        for (b = 0; b < 8; b++) bins[b] = b;
        bins[7] = APU_MIXBIN_I3DL2;
        gains[7] = 0.4f;
        check(apu_mix_max_gain(gains, bins, -1) == 0.4f,
              "send-only voice: max gain is the send gain (audible)");

        /* Multipass sub-voice feeding bin 20, also routed front: the
         * submix gain is excluded (destination mixes it), the front
         * gain still counts once. */
        memset(gains, 0, sizeof(gains));
        bins[0] = 20; gains[0] = 0.9f;
        bins[1] = 0;  gains[1] = 0.3f;
        check(apu_mix_max_gain(gains, bins, 20) == 0.3f,
              "multipass sub-voice: submix gain excluded, front counts");

        /* Sub-voice feeding only the submix: silent in stereo (heard
         * through the destination), destination voice audible. */
        memset(gains, 0, sizeof(gains));
        gains[0] = 0.9f;
        check(apu_mix_max_gain(gains, bins, 20) == 0.0f,
              "sub-voice only into submix: no direct stereo mix");
        bins[0] = 0; bins[1] = 1;
        gains[0] = 0.8f; gains[1] = 0.8f;
        check(apu_mix_max_gain(gains, bins, -1) == 0.8f,
              "destination voice: sub-mix mixed once at max gain");

        /* The routed saturation this replaces: same source in front,
         * centre, back and send summed past full scale; hakux takes
         * the largest single gain. */
        memset(gains, 0, sizeof(gains));
        bins[0] = 0; bins[1] = 2; bins[2] = 4; bins[3] = 10;
        gains[0] = gains[1] = gains[2] = gains[3] = 0.6f;
        check(apu_mix_max_gain(gains, bins, -1) == 0.6f,
              "front+centre+back+send voice mixes once, not 4x");
    } else {
        fprintf(stderr, "unknown arm %s\n", arm);
        return 2;
    }

    free(d);
    printf(failures ? "FAIL (%d)\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
