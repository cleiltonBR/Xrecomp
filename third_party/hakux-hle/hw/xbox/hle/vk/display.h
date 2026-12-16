/* Vendored from cleiltonBR/hakuX branch feature/sgsr2-build420 commit a6183db
 * (hw/xbox/hle), GPL-3.0-or-later -- see third_party/hakux-hle/README.md and
 * LICENSES/GPL-3.0.txt. Transplant patches: v25 persistent readback +
 * invalidate; v27 front timeline wait + swap_no_blit; v29 presenter
 * synchronisation (hle_disp_wait_front, no FRONT regression, dropped
 * watermark). Otherwise unmodified except this header. */
/*
 * hakuX HLE GPU — the display images (spec §5.11): the frames the render
 * thread writes at its swaps, and the window's presenter (vk/swapchain.c)
 * shows. Slot states are shared by the render thread (write), the timeline
 * watcher (complete), the DPC on the vCPU thread (present) and the window's
 * thread (acquire/release).
 */
#ifndef HW_XBOX_HLE_VK_DISPLAY_H
#define HW_XBOX_HLE_VK_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

/* The front image, the previous one until the presenter releases it, the
 * next frame (done, waiting for its vblank) and the one being rendered: with
 * the guest's lead of 2 swaps, three slots made the render thread wait for
 * a free one nearly every frame. */
#define HLE_DISP_SLOTS 4

/* Once, before the presenter may come (hle_back_start). */
void hle_disp_setup(void);
/* Render thread (CONFIG_VULKAN builds only). */
int hle_disp_init(uint32_t w, uint32_t h);
int hle_disp_begin_write(uint32_t swap_id, uint64_t value);
void hle_disp_size(uint32_t *w, uint32_t *h);
/* Watcher thread. */
void hle_disp_on_complete(uint64_t completed);
/* DPC (vCPU): make the slot holding swap_id the front image. */
bool hle_disp_present(uint32_t swap_id);
/* A present before its frame is written applies when it is (else it is
 * lost): push-buffer mode, where the title's own flips can run ahead of the
 * render thread (uncapped). */
void hle_disp_present_late(bool on);
/* The presenter's thread: a slot it acquired (back_int.h hle_disp_acquire)
 * and submitted its last read of: the render thread may write it again (the
 * one queue puts the write after the read). */
void hle_disp_release(int slot);
/* The front frame's pixels, RGBA, top row first (g_free them), for captures
 * without the app's window (native/run/capture.c); NULL when there is none. */
uint8_t *hle_disp_read_front(uint32_t *w, uint32_t *h);

/* XRecomp lean presenter (v25): the front frame's RGBA rows into dst
 * (dst_pitch bytes apart), reusing one buffer/pool/fence/command buffer
 * across calls (recreated only when the frame outgrows it). Waits
 * ~250 ms for the copy, logs a timeout and then waits it out (the fence
 * must complete before reuse). False: no front frame / device not
 * ready. *swap_id (when given) is the frame read, 0 when none. */
bool hle_disp_read_front_into(uint8_t *dst, uint32_t dst_pitch,
                              uint32_t *w, uint32_t *h, uint32_t *swap_id);
/* A savestate load: no front frame and no late present survives it. */
void hle_disp_invalidate(void);

typedef struct HleDispStats {
    uint64_t written, presented, dropped, write_waits;
    /* v27: front reads that found the slot's timeline value not yet
     * complete (the blit that fills it still in flight -- the slot is
     * promoted to FRONT at begin_write/present, before the blit is
     * even submitted), waits that timed out, and swaps that produced
     * no blit (no slot reserved for them). */
    uint64_t front_wait, front_wait_timeout, swap_no_blit;
    /* v29: promotions/presents refused because they would move FRONT
     * backwards, and the highest swap known dropped (no blit, freed
     * as superseded, or refused as a regression). */
    uint64_t regress_refused;
    uint32_t dropped_up_to;
} HleDispStats;
HleDispStats hle_disp_stats(void);
/* v27/v29: a swap that produced no blit (no valid source, or no free
 * slot); counted, no slot reserved, and swap_id joins the dropped
 * watermark so a presenter waiting for it wakes at once. */
void hle_disp_note_swap_no_blit(uint32_t swap_id);

/* v29 presenter synchronisation. The flip presents the newest pending
 * swap, but that swap's HLE_OP_SWAP may not have been dispatched by
 * the render thread yet: present_late only records `want`, and FRONT
 * is still the previous swap, so a synchronous read microseconds
 * later returns the previous frame (v28 device log: stale_held=561,
 * 19.6% of gameplay presents, each one a full readback discarded).
 * The presenter now waits, bounded, for FRONT to reach the flip's
 * target swap before reading. */
enum {
    HLE_DISP_WAIT_READY = 0,    /* FRONT >= target */
    HLE_DISP_WAIT_DROPPED = 1,  /* target will never reach FRONT */
    HLE_DISP_WAIT_TIMEOUT = 2,  /* budget spent, FRONT unchanged */
    HLE_DISP_WAIT_GEN = 3,      /* invalidate/mode change meanwhile */
};
/* Pure verdict (host-tested): -1 = keep waiting. A generation change
 * wins (swap ids restart, comparisons are meaningless); then READY;
 * then DROPPED by watermark or by the target's timeline value having
 * completed without it reaching FRONT (its dispatch already decided:
 * no blit / refused / superseded). */
static inline int hle_disp_wait_verdict(uint32_t target, uint32_t front,
                                        uint32_t dropped_up_to,
                                        int gen_changed, int value_done)
{
    if (gen_changed)
        return HLE_DISP_WAIT_GEN;
    if (target && front >= target)
        return HLE_DISP_WAIT_READY;
    if (target && (dropped_up_to >= target || value_done))
        return HLE_DISP_WAIT_DROPPED;
    return -1;
}
/* Pure no-regression rule (host-tested): FRONT never moves to an
 * older swap within one generation; a new generation (invalidate /
 * mode change, swap ids restart) may promote any id. */
static inline int hle_disp_front_may_promote(uint32_t swap_id,
                                             uint32_t front,
                                             int same_gen)
{
    return !same_gen || !front || swap_id >= front;
}
/* Wait up to timeout_ms for FRONT >= target (value: the target swap's
 * timeline value, 0 if unknown; its completion without FRONT reaching
 * the target proves the swap was dropped). *front_out (when given)
 * is FRONT at the verdict, 0 when there is none. */
int hle_disp_wait_front(uint32_t target, uint64_t value, int timeout_ms,
                        uint32_t *front_out);

/* The display's gamma ramp (SetGammaRamp). The Xbox applies it at scanout,
 * so a ramp that changes between swaps shows at once: Forza fades its
 * splash screens in and out with it, each presented once. A consumer that
 * applies the ramp where it draws says so before the first swap and gets
 * frames without it; otherwise the render thread bakes it into each frame. */
void hle_disp_gamma_by_consumer(bool on);
bool hle_disp_gamma_consumer(void);
/* Render thread: the ramp SetGammaRamp set (identity: no change). */
void hle_disp_set_gamma(const uint8_t rgb[3][256], bool identity);
/* Consumer: the ramp, when it changed since *gen (false: unchanged). */
bool hle_disp_gamma(uint8_t rgb[3][256], bool *identity, uint32_t *gen);
/* The ramp's sequence number now (what *gen becomes): a look, no copy. */
uint32_t hle_disp_gamma_seq(void);
/* The front frame's generation and swap id, without taking it (the
 * presenter's look for a new frame); false: none. */
bool hle_disp_front(uint32_t *gen, uint32_t *swap_id);

#endif
