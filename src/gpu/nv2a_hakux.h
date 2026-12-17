/* Vulkan (HakuX) selection: RECOMP_GPU=vulkan-hakux.
 * v25: the transplanted hakuX renderer draws (CAP_DRAW) when every gate
 * passes -- core built, kill-switches clear, guest-memory aliases real,
 * shared Turnip/system loader, tap start, registration -- and then
 * RECOMP_GPU stays "vulkan-hakux" and the plate says HAKUX. Any gate
 * refusing falls back exactly as v24 did (observe tap + current Vulkan,
 * RECOMP_GPU rewritten to "vulkan", reason= logged), so the plate names
 * the API actually drawing.
 *
 * v26: the decision is DEFERRED until guest memory exists. v25 decided
 * in xbox_HostWindowMain, before the guest thread ran
 * xbox_MemoryLayoutInit, so the alias gate read contig_is_view=0 from
 * a layout that had not been built yet, refused, cached the refusal,
 * and the whole session drew on the fallback (device log
 * 2026-12-15: aliases REFUSED at 21:42:18.209, MemoryLayoutInit
 * complete at 21:42:18.274, tiled alias verified -- the contiguous
 * window WAS a view, 65 ms later). Now install_from_env only records
 * the selection (returns 3, pending: the caller installs NO late back
 * end yet) and nv2a_hakux_memory_ready(), called at the end of
 * xbox_MemoryLayoutInit, runs every gate against the real layout and
 * only then installs either the transplant (drawing) or the fallback
 * late back end (current Vulkan, else GLES). A fallback also puts a
 * PT-BR warning on screen (nv2a_hakux_warning_text, the badge), so it
 * is never silent. Returns: 0 not selected, 3 selected-pending. */
#ifndef XBOXRECOMP_NV2A_HAKUX_H
#define XBOXRECOMP_NV2A_HAKUX_H

#include <stddef.h>
#include <stdint.h>

int nv2a_hakux_install_from_env(void);
/* Guest memory is mapped (end of xbox_MemoryLayoutInit, weak hook):
 * run the launch gates now. Idempotent; no-op when not selected. */
void nv2a_hakux_memory_ready(void);
/* 1 only while the transplant is the registered drawer (the plate). */
int nv2a_hakux_is_drawing(void);
/* PT-BR on-screen warning (ASCII, the badge font): fallback reason or
 * drawing-but-never-presented. 1 and *out filled when there is one. */
int nv2a_hakux_warning_text(char *out, size_t n);

/* AvSetDisplayMode (weak hook in kernel_bridge.c): pitch/format/Hz and
 * the physical framebuffer. No-op unless the transplant draws. */
void nv2a_hakux_display_mode(uint32_t pitch, uint32_t format, unsigned hz,
                             uint32_t fb_phys);

/* Contiguous alloc/claim/free (weak hook in xbox_memory_layout.c):
 * write-tracking invalidation. why: 1 alloc, 2 claim, 3 free. */
void nv2a_hakux_mem_invalidated(uint32_t pa, uint32_t len, int why);

/* Host half (nv2a_hakux_host.c), used by the adapter's start gates. */
/* Guest-memory aliases + total-RAM gate; sets the resolver bases.
 * 1 ok, 0 refused with *reason set (static string). */
int nv2a_hakux_host_prepare(void **ram_host, void **contig_host,
                            const char **reason);
/* The shared Vulkan loader (Turnip custom or system), opened once;
 * *custom says which. NULL: no loader. */
void *nv2a_hakux_host_loader(int *custom);
void nv2a_hakux_host_set_drawing(int on);
int nv2a_hakux_host_gpu_lost(void);
/* Advance the write-tracking hash epoch (flip/fence/drop): pages are
 * rehashed on their next test instead of answering from cache. */
void nv2a_hakux_host_epoch_advance(int why);
void nv2a_hakux_host_invalidate_all(int why);

/* One [GPUHAKUX] host line (vblank, contiguous high-water, shadow
 * write-tracking counters, base path): the observe window's host
 * half, called from nv2a_hakux.c's log. */
void nv2a_hakux_host_log(void);


/* Observe L1 offset classification (v24, pure so a host test pins it):
 * where a DMA-object offset lives relative to the contiguous
 * allocation's high-water mark. -1: not an offset-bearing method (or
 * offset 0). Categories match nv2a_hakux.c's [GPUHAKUX] observe line. */
enum {
    NV2A_HAKUX_OFF_IN_CONTIG = 0,
    NV2A_HAKUX_OFF_RAM_ABOVE = 1,
    NV2A_HAKUX_OFF_CONTIG_VA = 2,
    NV2A_HAKUX_OFF_OUTSIDE = 3,
};
static inline int nv2a_hakux_offset_cat(uint32_t method, uint32_t param,
                                        uint32_t contig_alloc,
                                        uint32_t *off_out)
{
    uint32_t off;
    if (method == 0x0210u || method == 0x0214u)
        off = param;                            /* surface colour/zeta */
    else if (method >= 0x1720u && method < 0x1760u)
        off = param;                            /* vertex array offsets */
    else if (method >= 0x1B00u && method < 0x1C00u
             && (method & 0x3Fu) == 0x00u)
        off = param;                            /* texture offset/stage */
    else if (method >= 0x1B00u && method < 0x1C00u
             && (method & 0x3Fu) == 0x20u)
        off = param & ~0x3Fu;                   /* texture palette */
    else
        return -1;
    if (!off)
        return -1;
    if (off_out)
        *off_out = off;
    if (off >= 0x80000000u && off < 0x84000000u)
        return NV2A_HAKUX_OFF_CONTIG_VA;
    if (off < contig_alloc)
        return NV2A_HAKUX_OFF_IN_CONTIG;
    if (off < 64u * 1024u * 1024u)
        return NV2A_HAKUX_OFF_RAM_ABOVE;
    return NV2A_HAKUX_OFF_OUTSIDE;
}

#endif

/* ---- pure helpers (host-tested in tests/nv2a_raw_tap.c) ------------------ */

/* Which storage a physical address names (v25 resolver): RAM-named heap
 * page first, then an allocated contiguous page, else the executor's
 * dma_resolve verdict (a contiguous-window VA means the window). */
enum { NV2A_HAKUX_STORE_RAM = 0, NV2A_HAKUX_STORE_CONTIG = 1 };
static inline int nv2a_hakux_storage_choice(int ram_named, int contig_page,
                                            uint32_t dma_va)
{
    if (ram_named)
        return NV2A_HAKUX_STORE_RAM;
    if (contig_page)
        return NV2A_HAKUX_STORE_CONTIG;
    return dma_va >= 0x80000000u ? NV2A_HAKUX_STORE_CONTIG
                                 : NV2A_HAKUX_STORE_RAM;
}

/* Page-hash snapshot verdict: changed when there is no snapshot, the
 * storage moved, or the bytes hash differently. */
static inline int nv2a_hakux_page_changed(int valid, uint64_t old_hash,
                                          int old_storage, uint64_t new_hash,
                                          int new_storage)
{
    return !valid || old_storage != new_storage || old_hash != new_hash;
}

/* Presenter guard (v28, pure so a host test pins it): a repeated or
 * older swap is never presented again as a new frame (the window keeps
 * the valid frame it already has), and an abrupt near-black frame
 * after a lit one is held for up to 15 presents -- a real black
 * transition (loading/cutscene) is then accepted, a one-frame black
 * slot never reaches the screen. A swap id far behind the last one is
 * a renderer restart, not stale. */
enum {
    NV2A_HAKUX_PRESENT_ACCEPT = 0,
    NV2A_HAKUX_PRESENT_HOLD_STALE = 1,
    NV2A_HAKUX_PRESENT_HOLD_BLACK = 2,
    NV2A_HAKUX_PRESENT_HOLD_DARK_REL = 3,   /* v29 */
};
/* v29: the measured dark-incomplete frame (video: ~0.19/s, 33-67 ms,
 * 68-72% of the neighbouring luminance, geometry/HUD present, fog/
 * light missing; mean ~23-25, so the mean<=8 black guard is blind to
 * it). Safety net, counted separately (dark_rel_held), never a
 * substitute for the root cause: hold a frame whose mean drops under
 * 75% of the last accepted mean (lit scene only) for at most 2
 * consecutive presents, then accept -- a real darkening (entering a
 * tunnel, a fade) is delayed by at most 2 frames. Sync/dump never
 * holds (the caller does not ask). */
static inline int nv2a_hakux_present_decision2(uint32_t swap_id,
                                               uint32_t last_swap,
                                               uint32_t mean_rgb,
                                               uint32_t last_mean_rgb,
                                               uint32_t black_run,
                                               uint32_t dark_run)
{
    /* v30: stale first (a repeated black swap is stale, not a black
     * transition); gates lowered 32 -> 20 because v29 gameplay lived
     * at mean 25-39 and dark frames leaked when last_mean was 27-31;
     * black hold capped at 4 presents (v29 held a lit frame ~0.5 s
     * through a real loading transition: 15 holds at ~30 flips/s). */
    if (swap_id && last_swap && swap_id <= last_swap
            && last_swap - swap_id < 1000u)
        return NV2A_HAKUX_PRESENT_HOLD_STALE;
    if (last_mean_rgb >= 20u && mean_rgb <= 8u && black_run < 4u)
        return NV2A_HAKUX_PRESENT_HOLD_BLACK;
    /* v31: line raised 75% -> 87.5%: the v30 video's incomplete
     * frames (world without HUD/weapon/fog, t=3.08/4.53 s) measured
     * only ~18% under their neighbours, above the old line, so they
     * were neither held nor counted (dark_rel_accepted never moved
     * in the video window). A real darkening is gradual frame to
     * frame; at most 2 presents are delayed either way. */
    if (last_mean_rgb >= 20u && mean_rgb > 8u
            && mean_rgb * 8u < last_mean_rgb * 7u && dark_run < 2u)
        return NV2A_HAKUX_PRESENT_HOLD_DARK_REL;
    return NV2A_HAKUX_PRESENT_ACCEPT;
}
static inline int nv2a_hakux_present_decision(uint32_t swap_id,
                                              uint32_t last_swap,
                                              uint32_t mean_rgb,
                                              uint32_t last_mean_rgb,
                                              uint32_t black_run)
{
    return nv2a_hakux_present_decision2(swap_id, last_swap, mean_rgb,
                                        last_mean_rgb, black_run, 2u);
}

/* v29 presenter synchronisation (pure, host-tested). The flip's
 * target swap is presented by hle_pb_flipped, but its HLE_OP_SWAP may
 * not be dispatched yet, so FRONT is still the previous swap and a
 * synchronous read returns it (v28: stale_held=561, 19.6% of gameplay
 * presents, each a full readback discarded on the same VkQueue).
 * Wait (bounded) only when there is a target newer than the frame on
 * screen; sync/dump never waits, no-pend never waits, and a target
 * far behind the last swap is a renderer restart (ids restarted),
 * which does wait. */
static inline int nv2a_hakux_present_should_wait(uint32_t target,
                                                 uint32_t last_swap,
                                                 int sync)
{
    if (sync || !target)
        return 0;
    if (last_swap && target <= last_swap && last_swap - target < 1000u)
        return 0;
    return 1;
}
/* Cheap stale pre-check before the readback copy, reusing the guard's
 * rule: FRONT at or behind the frame already on screen (same
 * session) would only be held after a full copy -- hold it now,
 * without the copy. */
static inline int nv2a_hakux_present_precheck_stale(uint32_t front_swap,
                                                    uint32_t last_swap)
{
    return front_swap && last_swap && front_swap <= last_swap
        && last_swap - front_swap < 1000u;
}

/* Run coalescing (pbmode k_count_runs): methods the decoder may take as
 * one run -- the transform program/constants window increasing or not,
 * and the three non-increasing vertex-data methods. */
static inline int nv2a_hakux_count_run_method(uint32_t method, int noninc)
{
    if (method >= 0x0B00u && method <= 0x0FFCu)
        return 1;
    return noninc && (method == 0x1800u || method == 0x1808u
                      || method == 0x1818u);
}
/* The i-th method of a run starting at base. */
static inline uint32_t nv2a_hakux_run_method(uint32_t base, int noninc,
                                             uint32_t i)
{
    return noninc ? base : base + i * 4u;
}
/* Whether `next` continues a run whose last method was `last`
 * (same subchannel is the caller's check): a repeated method is a
 * non-increasing run; last+4 inside the program/constants window is an
 * increasing one. *noninc_out receives the run's kind. */
static inline int nv2a_hakux_run_extends(uint32_t last, uint32_t next,
                                         int *noninc_out)
{
    if (next == last && nv2a_hakux_count_run_method(next, 1)) {
        *noninc_out = 1;
        return 1;
    }
    if (next == last + 4u && last >= 0x0B00u && next <= 0x0FFCu) {
        *noninc_out = 0;
        return 1;
    }
    return 0;
}

/* ---- launch-gate state machine (v26, pure so a host test pins it) ------
 * The v25 failure in one rule: a gate may only DECIDE once guest memory
 * exists. Before that the selection is pending -- never a fallback, and
 * a refusal read from an unbuilt layout is never cached. */
enum {
    NV2A_HAKUX_NOT_SELECTED = 0,
    NV2A_HAKUX_FALLBACK = 1,
    NV2A_HAKUX_DRAWING = 2,
    NV2A_HAKUX_PENDING = 3,
};
typedef struct {
    int selected;               /* RECOMP_GPU=vulkan-hakux seen */
    int memory_ready;           /* xbox_MemoryLayoutInit completed */
    int decided;                /* gates ran (drawing or fallback) */
    int drawing;                /* decided && transplant registered */
} Nv2aHakuxGate;
/* Phase 1 (before the guest): record the selection. PENDING means the
 * caller must install no late back end yet -- the decision, and with it
 * which back end draws, happens in phase 2. */
static inline int nv2a_hakux_gate_select(Nv2aHakuxGate *g, int selected)
{
    g->selected = selected != 0;
    return g->selected ? NV2A_HAKUX_PENDING : NV2A_HAKUX_NOT_SELECTED;
}
/* Phase 2 may run exactly once, only with memory ready. */
static inline int nv2a_hakux_gate_may_decide(const Nv2aHakuxGate *g)
{
    return g->selected && g->memory_ready && !g->decided;
}
static inline int nv2a_hakux_gate_decide(Nv2aHakuxGate *g, int drawing)
{
    g->decided = 1;
    g->drawing = drawing != 0;
    return g->drawing ? NV2A_HAKUX_DRAWING : NV2A_HAKUX_FALLBACK;
}
