/*
 * Raw NV2A method back end (v23, hakuX transplant foundation).
 *
 * The late interface (nv2a_backend.h) hands a back end decoded batches.
 * A raw back end instead receives every pushbuffer method word exactly as
 * the title submitted it -- (subchannel, method, param) -- tapped in
 * exec_word (nv2a_pb_scan.c) BEFORE the SET_TRANSFORM_CONSTANT fast path,
 * so constants are not lost. This is the cut the hakuX renderer
 * (third_party/hakux-hle, GPL-3.0-or-later) is built on: Kelvin methods in,
 * its own state/shader/render thread behind them.
 *
 * The executor is NOT replaced: it keeps every side effect (semaphore
 * 0x1D70, software methods, KickOff latch, flip/pacing, GET_REPORT/zpass,
 * DMA offset->VA, surface guards, save state). A raw back end with
 * NV2A_RAW_CAP_OBSERVE only watches while the late back end draws (the v23
 * foundation: prove the stream, fall back honestly). NV2A_RAW_CAP_DRAW --
 * the raw back end draws and the executor suppresses its own expensive
 * dispatch -- registers only with a present hook and only while no late
 * back end draws (v25, the transplant draws; two drawers would
 * contaminate coherence). The exclusivity runs both ways: registering a
 * late back end while a raw drawer is active is refused in the executor.
 *
 * Registration is mutually exclusive: one raw back end at a time, and a
 * second registration fails instead of silently replacing the first.
 * When nothing is registered the tap is one predictable branch per word.
 */
#ifndef NV2A_RAW_BACKEND_H
#define NV2A_RAW_BACKEND_H

#include <stdint.h>
#include "nv2a_backend.h"   /* Nv2aPresentSurface (present contract) */

#define NV2A_RAW_CAP_OBSERVE 0x1u  /* watch only; late back end still draws */
#define NV2A_RAW_CAP_DRAW    0x2u  /* draws; executor dispatch suppressed */

typedef struct {
    /* One raw method word, on the executor thread, in submission order.
     * Must be cheap: this runs for every pushbuffer word. */
    void (*method)(uint32_t subch, uint32_t method, uint32_t param);
    /* Same contract as Nv2aBackend.flip: called at the flip, after the
     * late back end's flip. NULL: not interested. */
    void (*flip)(void);
    /* Same contract as Nv2aBackend.state: NV2A_BACKEND_STATE_FLUSH before
     * a save-state capture, NV2A_BACKEND_STATE_DROP after a load. */
    void (*state)(int op);
    /* CAP_DRAW only: same contract as the late back end's present
     * (nv2a_backend.h): at FLIP_STALL, make one finished frame available
     * and describe it in *ready (host_px only when sync == 0). NULL
     * refuses CAP_DRAW registration. */
    int (*present)(const Nv2aPresentSurface *now, int sync,
                   Nv2aPresentSurface *ready);
    /* CAP_DRAW only: the executor is about to publish a fence the guest
     * synchronises with (NV2A_RAW_SYNC_*); drain the raw decoder first,
     * so the fence never claims work the raw renderer has not seen.
     * NULL: no drain (observe). */
    void (*sync_point)(int why);
    /* CAP_DRAW only, optional (v33): take over the semaphore release /
     * visibility report write. Return 1 when queued: the raw decoder
     * writes the word/report in guest memory when it reaches the point
     * in the method stream (after fencing everything before it), so the
     * executor does not block draining the decoder at every release
     * (~11.7 ms/flip of executor wait in the v32 log). Return 0: the
     * executor drains (sync_point) and writes itself, as before. The
     * guarantee is identical either way: the guest never sees the fence
     * before the raw renderer has decoded/copied everything before it. */
    int (*semaphore_release)(uint32_t va, uint32_t value);
    int (*report)(uint32_t at, uint64_t stamp, uint32_t count);
    /* Walker caught up with PUT (executor idle): serve pending display
     * requests. Must be cheap and non-blocking. NULL: not interested. */
    void (*idle)(void);
    uint32_t caps;              /* NV2A_RAW_CAP_* */
    const char *name;           /* for the log, e.g. "vulkan-hakux" */
} Nv2aRawBackend;

enum { NV2A_RAW_SYNC_SEMAPHORE = 1, NV2A_RAW_SYNC_REPORT = 2,
       NV2A_RAW_SYNC_FLIP = 3,
       /* v30: executor is about to publish DMA_GET=PUT. GET advancing
        * is the guest's licence to reuse the ring and every dynamic
        * vertex/index buffer the consumed pushbuffer referenced, so a
        * CAP_DRAW raw back end drains its decoder first -- the copy of
        * those buffers into its arena must happen before the guest may
        * overwrite them (the barrier the original hakuX gets from page
        * protection, which this host does not have). */
       NV2A_RAW_SYNC_GET = 4 };

/* Register (NULL unregisters). Returns 1 on success, 0 when refused:
 * another raw back end is registered, CAP_DRAW without present, or
 * CAP_DRAW while a late back end draws. The refusal is logged. */
int nv2a_raw_register(const Nv2aRawBackend *backend);
const Nv2aRawBackend *nv2a_raw_registered(void);

/* The tap. exec_word calls this for every word before any fast path;
 * with no raw back end it is a single predictable branch. Counting and
 * the anti-flood [GPUHAKUX] tap log live in nv2a_raw.c. */
extern const Nv2aRawBackend *nv2a_raw_active;
void nv2a_raw_tap_slow(uint32_t subch, uint32_t method, uint32_t param);
static inline void nv2a_raw_tap(uint32_t subch, uint32_t method, uint32_t param)
{
    if (__builtin_expect(nv2a_raw_active != 0, 0))
        nv2a_raw_tap_slow(subch, method, param);
}

/* Flip / save-state forwarding from the executor (no-ops when inactive). */
void nv2a_raw_flip(void);
void nv2a_raw_state(int op);
void nv2a_raw_idle(void);

/* 1 while a CAP_DRAW raw back end is registered (the executor suppresses
 * its expensive dispatch and presents through it). One predictable
 * branch on the executor's hot paths. */
extern int nv2a_raw_draws_flag;
static inline int nv2a_raw_draws(void) { return nv2a_raw_draws_flag; }

/* Fence drain + present forwarding (CAP_DRAW; no-ops / 0 otherwise). */
void nv2a_raw_sync_point(int why);
int nv2a_raw_semaphore_release(uint32_t va, uint32_t value);
int nv2a_raw_report(uint32_t at, uint64_t stamp, uint32_t count);
int nv2a_raw_present(const Nv2aPresentSurface *now, int sync,
                     Nv2aPresentSurface *ready);

/* Totals since registration, for tests and the log. */
typedef struct {
    uint64_t methods, flips;
    uint64_t per_subch[8];
    uint64_t constants;         /* 0x0B80-0x0BFC SET_TRANSFORM_CONSTANT */
    uint64_t program;           /* 0x0B00-0x0B7C SET_TRANSFORM_PROGRAM */
    uint64_t inline_array;      /* 0x1818 INLINE_ARRAY */
    uint64_t begin_end;         /* 0x17FC SET_BEGIN_END */
    uint64_t surface;           /* 0x0200-0x021C surface setup */
    uint64_t other;
} Nv2aRawStats;
void nv2a_raw_stats(Nv2aRawStats *out);


/* The host-alias gate's verdict (xbox_HostMemoryAliases) on one layout snapshot (v26). NOT_READY is
 * the v25 device state -- total_ram=67108864, contig_is_view=0 because
 * MemoryLayoutInit had not run -- and it must never become a fallback
 * or a cached refusal. REFUSED is a built layout that genuinely cannot
 * alias (devkit RAM, anonymous contiguous fallback, missing mapping):
 * drawing then would read wrong bytes, so it refuses, loudly. */
enum {
    NV2A_RAW_ALIAS_OK = 0,
    NV2A_RAW_ALIAS_NOT_READY = 1,
    NV2A_RAW_ALIAS_REFUSED = 2,
};
static inline int nv2a_raw_alias_verdict(int layout_ready,
                                           uint64_t total_ram,
                                           int ram_mapping,
                                           uint64_t memory_size,
                                           int contig_mapping,
                                           int contig_is_view)
{
    if (!layout_ready)
        return NV2A_RAW_ALIAS_NOT_READY;
    if (total_ram != 64ull * 1024 * 1024 || !ram_mapping
            || memory_size < 64ull * 1024 * 1024
            || !contig_mapping || !contig_is_view)
        return NV2A_RAW_ALIAS_REFUSED;
    return NV2A_RAW_ALIAS_OK;
}
/* Prove two pointers name the same bytes, both directions, restoring
 * the word. Run pre-title on the deciding thread (like the tiled-alias
 * check in MemoryLayoutInit): a host view of the wrong storage fails
 * here instead of feeding the renderer wrong bytes all session. */
static inline int nv2a_raw_alias_probe(volatile uint32_t *guest,
                                         volatile uint32_t *host)
{
    uint32_t saved = *guest;
    int ok;
    *host = 0xA5C30F17u;
    ok = *guest == 0xA5C30F17u;
    *guest = 0x5A3CF0E8u;
    ok = ok && *host == 0x5A3CF0E8u;
    *guest = saved;
    return ok && *host == saved;
}

#endif
