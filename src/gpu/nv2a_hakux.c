/*
 * Vulkan (HakuX) -- the hakuX renderer transplant (third_party/
 * hakux-hle, cleiltonBR/hakuX commit a6183db, GPL-3.0-or-later;
 * credits in NOTICE / Sobre > Licencas). The game stays native
 * recompiled; only the renderer is transplanted.
 *
 * Architectural decision (v24, recorded; v25 draws on it): the
 * executor stays owner of the ring/GET and of every side effect
 * (semaphore 0x1D70, software methods, KickOff latch, flip/pacing,
 * GET_REPORT/zpass, DMA offset resolution, surface guards, save
 * state). The tap in exec_word enqueues raw methods for this
 * adapter's decoder thread, which dispatches through the vendored
 * pbmode code in tap mode (hle_pb_tap_*): no pusher, no second GET,
 * duplicated side effects off. CAP_DRAW registered, the executor
 * suppresses only its expensive dispatch (clear/begin-end/inline/
 * draw-arrays/element/immediate become counters) and keeps
 * state/effects; zpass without a bridge reports ALWAYS, logged;
 * fences (semaphore/report/flip) drain this decoder first, so a
 * fence never claims work the renderer has not seen. The presenter
 * is display slots -> persistent readback RGBA -> the existing
 * host_px contract (CAS/overlay/plate downstream intact), gamma
 * identity named (the render thread bakes any ramp; no DAC here).
 *
 * Gates, in order, each refusal logged with reason= and falling back
 * exactly as v24 (observe tap + current Vulkan/GLES, plate naming
 * the API actually drawing): core absent, RECOMP_HAKUX_DRAW=0,
 * RECOMP_HAKUX_QUEUE=0, guest-memory aliases refused (devkit RAM /
 * anonymous contiguous fallback), loader null, Turnip selected but
 * its custom open failed, tap start failed, decoder thread failed,
 * CAP_DRAW registration refused. Fallback only at launch; a drawing
 * run never silently becomes another renderer mid-game, and a
 * fallback is never silent on screen either (PT-BR badge warning).
 *
 * v26: the gates run in nv2a_hakux_memory_ready(), at the end of
 * xbox_MemoryLayoutInit -- not in xbox_HostWindowMain before the
 * guest thread built the layout. v25 decided there, read
 * contig_is_view=0 from the unbuilt layout, refused the aliases,
 * cached the refusal in xbox_HostMemoryAliases, and drew the whole
 * session on the fallback while the log's own tiled-alias check
 * proved the contiguous window was a view 65 ms later. Phase 1
 * (install_from_env) now only records the selection and installs no
 * late back end; phase 2 decides against the real layout and only
 * then installs the drawer -- transplant or fallback -- so CAP_DRAW
 * registration cannot meet a late back end (impossible by
 * construction, and the preconditions are logged).
 *
 * v27: the v26 dark flickering frames were a present race -- the
 * display slot reaches FRONT before its blit is submitted and the
 * presenter's copy did not wait the slot's timeline value, so it
 * could read stale contents; read_front_into now waits (100 ms,
 * counted), swaps with no valid source reserve no slot, the tap
 * queue pushes in batches with chunked decoder broadcasts, and the
 * page hash takes two locks per chunk instead of two per page.
 *
 * v28: a GPU landing into guest memory was read as a guest write and
 * rt_cpu_sync uploaded guest memory over the finished image once a
 * frame; landings adopt clean, the flip presents the newest pending
 * swap, and the presenter guard holds repeated/abrupt-black frames.
 *
 * v29: the guard only held the stale frame, it never made the new
 * one arrive -- hakux_present drained the decoder, hle_pb_flipped
 * recorded `want`, and FRONT was read microseconds later, before the
 * render thread dispatched HLE_OP_SWAP/begin_write, so FRONT was
 * still the previous swap (stale_held=561, 19.6% of gameplay
 * presents, unique presents 22.0-24.8 fps against 27.5-29.8 flips).
 * hle_pb_flipped now returns the target swap (+ timeline value +
 * draws/clears) and the presenter waits, bounded at 20 ms (CPU
 * dispatch of one swap command, not a whole GPU frame; the frame
 * interval at ~28 fps is ~35 ms), for FRONT to reach it
 * (hle_disp_wait_front). Timeout/dropped/no-pend with FRONT at the
 * frame on screen holds WITHOUT the readback copy. The v28 guard
 * stays as the safety net, plus a counted relative-dark hold for
 * the measured incomplete frame (68-72% luminance, mean ~23-25,
 * invisible to the black guard), and mean_min/histogram +
 * draws/clears minima + rt-upload reasons in the 10 s log decide
 * its root cause on the single device test.
 */
#include "nv2a_hakux.h"

#include <ctype.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nv2a_backend.h"
#include "nv2a_raw_backend.h"
#include "nv2a_gl.h"
#include "nv2a_vk.h"
#include "xbox_dev_state.h"
#include "hw/xbox/hle/shader/ff.h"  /* vendored hakuX generator (GPL-3) */
#if defined(XBOXRECOMP_HAKUX_CORE)
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/pb/pbdraw.h"
#include "hw/xbox/hle/pb/pbmode.h"
#include "hw/xbox/hle/pb/pbstate.h"
#include "hw/xbox/hle/shader/glsl_compile.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/core/xbe.h"
#include "native/state/state.h"
extern void hle_init(void);
extern uint64_t hle_host_thread_widen(void);    /* v32, host.h */
extern void hle_pipe_set_options(bool, bool);   /* v32, pipeasync.h */
extern bool nc_pbd_state_save(NcBuf *);
extern bool nc_pbd_state_load(NcRd *, unsigned);
#endif

extern uint32_t xbox_ContiguousAllocatedBytes(void);
extern ptrdiff_t xbox_GetMemoryOffset(void);
extern uint32_t xbox_path_title_id(void) __attribute__((weak));

#define RAM_BYTES (64u * 1024u * 1024u)

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static uint64_t now_ns(void)            /* v29: front-wait timing */
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- observe L1 (kept from v24: DMA offsets vs the contiguous arena) ---- */

enum {
    OFF_IN_CONTIG = 0, OFF_RAM_ABOVE, OFF_CONTIG_VA, OFF_OUTSIDE, OFF_N
};
static uint64_t s_off[OFF_N];
static uint32_t s_off_max_above;
static int s_off_said[OFF_N];
static uint64_t s_dma_ctx_writes, s_dma_ctx_changes;
static uint32_t s_dma_ctx[9];
static uint64_t s_methods, s_flips;
static uint32_t s_subch_class[8];
static int s_drawing;
static Nv2aHakuxGate s_gate;    /* v26: pending -> decided (nv2a_hakux.h) */
static char s_warning[96];      /* PT-BR badge warning; "" = none */
static int s_present_proven;    /* first present_ok logged */

int nv2a_hakux_is_drawing(void) { return s_gate.drawing; }
int nv2a_hakux_warning_text(char *out, size_t n)
{
    if (!s_warning[0] || !out || !n)
        return 0;
    snprintf(out, n, "%s", s_warning);
    return 1;
}
static void set_warning(const char *fmt, const char *arg)
{
    snprintf(s_warning, sizeof s_warning, fmt, arg ? arg : "?");
}

static void observe_offset(uint32_t method, uint32_t param)
{
    uint32_t off = 0, alloc;
    int cat;
    if (!(method == 0x0210u || method == 0x0214u
            || (method >= 0x1720u && method < 0x1760u)
            || (method >= 0x1B00u && method < 0x1C00u)))
        return;
    alloc = xbox_ContiguousAllocatedBytes();
    cat = nv2a_hakux_offset_cat(method, param, alloc, &off);
    if (cat < 0)
        return;
    if (cat == OFF_RAM_ABOVE && off > s_off_max_above)
        s_off_max_above = off;
    s_off[cat]++;
    if (cat != OFF_IN_CONTIG && !s_off_said[cat]) {
        s_off_said[cat] = 1;
        fprintf(stderr, "  [GPUHAKUX] observe offset example cat=%d"
                        " method=0x%04x offset=0x%08x contig_alloc=%u\n",
                cat, method, off, alloc);
    }
}

/* ---- queue v2: executor -> decoder ---------------------------------------
 * Bounded ring. Observe: push drops + counts, never blocks the
 * executor. Draw: push blocks (drop would desync the renderer), with
 * a log every 2 s spent blocked. Markers run on the decoder thread;
 * sync markers ack. A generation counter discards methods queued
 * before a savestate restore. */

#define QUEUE_BITS 16
#define QUEUE_SIZE (1u << QUEUE_BITS)
enum { Q_METHOD = 0, Q_MARKER = 1 };
enum {
    MK_IDLE = 1, MK_FENCE, MK_FLUSH, MK_DROP, MK_CAPTURE, MK_RESTORE,
    MK_SEM, MK_REPORT   /* v33: async semaphore/report writes */
};
typedef struct MarkerAck {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    int result;
    void *ptr;                  /* CAPTURE: NcBuf* out */
    size_t len;
} MarkerAck;
/* v32: 16-byte queue item (was 48 with the marker payload inline).
 * Gameplay taps ~313k methods/flip (v30 heavy stretch); each item
 * is written by the executor into the batch, copied into the ring
 * and read by the decoder, so the item size is frame memory
 * traffic on both threads. Markers are rare: their payload lives
 * in a small side table and param carries the slot. */
typedef struct {
    uint32_t method, param, gen;
    uint32_t subch_kind;        /* subch | kind << 8 */
} QItem;
#define Q_KIND(it) ((it).subch_kind >> 8)
#define Q_SUBCH(it) ((it).subch_kind & 0xFFu)
typedef struct {
    MarkerAck *ack;
    void *ptr;                  /* RESTORE payload (owned) */
    size_t len;
    int used;
    uint32_t va, value, count;  /* v33: MK_SEM / MK_REPORT */
    uint64_t stamp;
} MarkerPayload;
#define MARKER_SLOTS 1024       /* v33: async sem/report markers in flight */
static MarkerPayload s_marker_payload[MARKER_SLOTS];

static QItem *s_queue;
static volatile uint32_t s_q_head, s_q_tail;
static volatile uint32_t s_q_gen = 1;
static pthread_mutex_t s_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_q_not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t s_q_not_full = PTHREAD_COND_INITIALIZER;
static pthread_cond_t s_q_decoded_cv = PTHREAD_COND_INITIALIZER;
static pthread_t s_decoder;
static int s_queue_on;
static volatile int s_idle_pending;
static uint64_t s_q_enqueued, s_q_dropped, s_q_decoded, s_q_max_depth;
static uint64_t s_q_blocked_waits, s_q_skipped_gen;
static uint64_t s_q_batches;            /* v27: batched tap flushes */
static uint64_t s_wait_decoded_ms, s_wait_decoded_calls; /* v27 */
static uint64_t s_perf_wait_max_ns, s_perf_drain_max_ns; /* v32 peaks */
static uint64_t s_perf_dec_busy_ns, s_perf_dec_idle_ns;  /* v32 decoder */
static int s_q_full_waiters, s_q_decoded_waiters;        /* v27 */
static uint64_t s_dec_class[6];
static uint64_t s_dec_methods, s_dec_runs, s_dec_run_words, s_dec_markers;
static uint64_t s_wait_timeouts[8];     /* by NV2A_RAW_SYNC_* + state */
static uint64_t s_get_drain_calls, s_get_drain_ms;  /* v30 GET drain */
static uint64_t s_async_sem, s_async_report, s_async_fallback;  /* v33 */
static uint64_t s_present_ok, s_present_no_front, s_present_stale,
                s_present_sync_ok, s_present_sync_refused;
static uint64_t s_present_stale_held, s_present_black_held,
                s_present_black_accepted;   /* v28 presenter guard */
static uint32_t s_present_last_swap, s_present_last_nonblack;
static uint32_t s_present_last_mean, s_present_black_run;   /* v28 */
static uint32_t s_present_dark_run;                         /* v29 */
/* v29 presenter synchronisation counters (10 s log present2). */
static uint64_t s_p2_want, s_p2_no_pend, s_p2_already_front,
                s_p2_waited, s_p2_ready, s_p2_wait_ms,
                s_p2_timeout, s_p2_dropped, s_p2_gen_wake,
                s_p2_skip_copy, s_p2_swaps_decoded,
                s_p2_dark_rel_held, s_p2_dark_rel_accepted;
/* v30 last dark/black event, joined per swap for the log: window
 * minima alone never prove which frame was dark or what it carried. */
static uint32_t s_ev_swap, s_ev_mean, s_ev_last_mean, s_ev_draws,
                s_ev_clears, s_ev_decision;
static uint32_t s_p2_wait_max_ms;
static uint64_t s_p2_wait_buckets[5];   /* <1, 1-3, 4-7, 8-15, >=16 ms */
/* v29 window stats, reset by window_log: the dark-incomplete frame
 * is invisible to a last-sample mean, so keep the window minimum
 * and a histogram, plus the smallest draws/clears decoded for a
 * presented swap (a frame captured before its final passes would
 * show up here). */
static uint32_t s_win_mean_min = UINT32_MAX, s_win_draws_min = UINT32_MAX,
                s_win_clears_min = UINT32_MAX;
static uint64_t s_win_mean_hist[6];     /* 0-8,9-16,17-24,25-31,32-63,64+ */
static uint64_t s_state_flushes, s_state_drops, s_state_captures,
                s_state_restores, s_state_skipped;

static void ack_init(MarkerAck *a)
{
    memset(a, 0, sizeof *a);
    pthread_mutex_init(&a->mu, NULL);
    pthread_cond_init(&a->cv, NULL);
}
static void ack_signal(MarkerAck *a, int result)
{
    if (!a)
        return;
    pthread_mutex_lock(&a->mu);
    a->result = result;
    a->done = 1;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);
}
static int ack_wait(MarkerAck *a, int timeout_ms, const char *what)
{
    struct timespec ts;
    int rc = 0;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&a->mu);
    while (!a->done && rc == 0)
        rc = pthread_cond_timedwait(&a->cv, &a->mu, &ts);
    if (!a->done)
        fprintf(stderr, "  [GPUHAKUX] marker %s ack timeout %d ms\n",
                what, timeout_ms);
    pthread_mutex_unlock(&a->mu);
    return a->done ? a->result : 0;
}

/* Push one item. blocking: wait for space (draw); else drop+count. */
static int queue_push(QItem it, int blocking)
{
    uint32_t head, depth;
    if (!s_queue_on)
        return 0;
    pthread_mutex_lock(&s_q_mu);
    for (;;) {
        head = __atomic_load_n(&s_q_head, __ATOMIC_RELAXED);
        depth = head - __atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE);
        if (depth > s_q_max_depth)
            s_q_max_depth = depth;
        if (depth < QUEUE_SIZE - 1)
            break;
        if (!blocking) {
            s_q_dropped++;
            pthread_mutex_unlock(&s_q_mu);
            return 0;
        }
        {
            struct timespec ts;
            int wrc;
            s_q_blocked_waits++;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            s_q_full_waiters++;
            wrc = pthread_cond_timedwait(&s_q_not_full, &s_q_mu, &ts);
            s_q_full_waiters--;
            if (wrc != 0)
                fprintf(stderr, "  [GPUHAKUX] queue full: executor blocked"
                                " 2 s (depth %u, decoded %llu); decoder"
                                " behind or stuck\n",
                        depth, (unsigned long long)s_q_decoded);
        }
    }
    it.gen = __atomic_load_n(&s_q_gen, __ATOMIC_ACQUIRE);
    s_queue[head & (QUEUE_SIZE - 1)] = it;
    __atomic_store_n(&s_q_head, head + 1, __ATOMIC_RELEASE);
    s_q_enqueued++;
    pthread_cond_signal(&s_q_not_empty);
    pthread_mutex_unlock(&s_q_mu);
    return 1;
}

/* v27: batched tap. The executor accumulated ~13-16k methods/frame
 * in v26, each taking s_q_mu + a cond signal in queue_push, and the
 * decoder took the same lock to broadcast after every method. Now
 * methods collect in a thread-local buffer and flush as one locked
 * run (one signal per batch); order and semantics are unchanged --
 * the batch flushes before every marker (queue_push_marker), flip,
 * idle, sync point, state op, present and display-mode change, so a
 * fence/marker never overtakes methods queued before it. Observe
 * keeps drop+count when the ring is full; draw keeps blocking. */
#define TAP_BATCH 1024
static _Thread_local QItem s_batch[TAP_BATCH];
static _Thread_local uint32_t s_batch_n;

static void queue_push_batch(QItem *items, uint32_t n, int blocking)
{
    uint32_t done = 0;
    if (!s_queue_on || !n)
        return;
    s_q_batches++;
    pthread_mutex_lock(&s_q_mu);
    while (done < n) {
        uint32_t head = __atomic_load_n(&s_q_head, __ATOMIC_RELAXED);
        uint32_t depth = head - __atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE);
        uint32_t space, take, i;
        if (depth > s_q_max_depth)
            s_q_max_depth = depth;
        space = depth < QUEUE_SIZE - 1 ? QUEUE_SIZE - 1 - depth : 0;
        if (!space) {
            if (!blocking) {
                s_q_dropped += n - done;
                break;
            }
            {
                struct timespec ts;
                int wrc;
                s_q_blocked_waits++;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += 2;
                s_q_full_waiters++;
                wrc = pthread_cond_timedwait(&s_q_not_full, &s_q_mu, &ts);
                s_q_full_waiters--;
                if (wrc != 0)
                    fprintf(stderr, "  [GPUHAKUX] queue full: executor "
                                    "blocked 2 s (batch, depth %u, "
                                    "decoded %llu)\n",
                            depth, (unsigned long long)s_q_decoded);
            }
            continue;
        }
        take = n - done < space ? n - done : space;
        for (i = 0; i < take; i++) {
            items[done + i].gen =
                __atomic_load_n(&s_q_gen, __ATOMIC_ACQUIRE);
            s_queue[(head + i) & (QUEUE_SIZE - 1)] = items[done + i];
        }
        __atomic_store_n(&s_q_head, head + take, __ATOMIC_RELEASE);
        s_q_enqueued += take;
        done += take;
        pthread_cond_signal(&s_q_not_empty);
    }
    pthread_mutex_unlock(&s_q_mu);
}

static void tap_flush(void)
{
    if (s_batch_n) {
        queue_push_batch(s_batch, s_batch_n, s_drawing);
        s_batch_n = 0;
    }
}

static int queue_push_marker(int marker, MarkerAck *ack, void *ptr,
                             size_t len, int blocking)
{
    QItem it;
    uint32_t slot;
    int pushed;
    tap_flush();                /* v27: methods before the marker stay before */
    pthread_mutex_lock(&s_q_mu);
    for (slot = 0; slot < MARKER_SLOTS; slot++)
        if (!s_marker_payload[slot].used)
            break;
    if (slot == MARKER_SLOTS) {
        pthread_mutex_unlock(&s_q_mu);
        fprintf(stderr, "  [GPUHAKUX] marker payload table full"
                        " (marker %d dropped)\n", marker);
        ack_signal(ack, 0);
        free(ptr);
        return 0;
    }
    s_marker_payload[slot].ack = ack;
    s_marker_payload[slot].ptr = ptr;
    s_marker_payload[slot].len = len;
    s_marker_payload[slot].used = 1;
    pthread_mutex_unlock(&s_q_mu);
    memset(&it, 0, sizeof it);
    it.subch_kind = Q_MARKER << 8;
    it.method = (uint32_t)marker;
    it.param = slot;            /* v32: payload side table */
    pushed = queue_push(it, blocking);
    if (!pushed) {
        pthread_mutex_lock(&s_q_mu);
        s_marker_payload[slot].used = 0;
        pthread_mutex_unlock(&s_q_mu);
        ack_signal(ack, 0);
        free(ptr);
    }
    return pushed;
}

/* v33: marker carrying a semaphore/report write for the decoder. */
static int queue_push_write_marker(int marker, uint32_t va, uint32_t value,
                                   uint64_t stamp, uint32_t count)
{
    QItem it;
    uint32_t slot;
    int pushed;
    tap_flush();
    pthread_mutex_lock(&s_q_mu);
    for (slot = 0; slot < MARKER_SLOTS; slot++)
        if (!s_marker_payload[slot].used)
            break;
    if (slot == MARKER_SLOTS) {
        pthread_mutex_unlock(&s_q_mu);
        return 0;               /* caller falls back to drain+write */
    }
    s_marker_payload[slot].ack = NULL;
    s_marker_payload[slot].ptr = NULL;
    s_marker_payload[slot].len = 0;
    s_marker_payload[slot].va = va;
    s_marker_payload[slot].value = value;
    s_marker_payload[slot].stamp = stamp;
    s_marker_payload[slot].count = count;
    s_marker_payload[slot].used = 1;
    pthread_mutex_unlock(&s_q_mu);
    memset(&it, 0, sizeof it);
    it.subch_kind = Q_MARKER << 8;
    it.method = (uint32_t)marker;
    it.param = slot;
    pushed = queue_push(it, 1);
    if (!pushed) {
        pthread_mutex_lock(&s_q_mu);
        s_marker_payload[slot].used = 0;
        pthread_mutex_unlock(&s_q_mu);
    }
    return pushed;
}

/* Wait until everything queued so far is decoded (the fence drain).
 * Timeout ~2 s: log, count by reason, and go on -- fallback is a
 * launch decision, never a mid-game renderer swap. */
static void wait_decoded(int why)
{
    uint32_t target;
    struct timespec ts;
    int rc = 0;
    uint64_t t0, t0ns;
    if (!s_queue_on)
        return;
    tap_flush();                /* v27: the drain target includes the batch */
    t0 = now_ms();
    t0ns = now_ns();            /* v32: peak wait */
    s_wait_decoded_calls++;
    pthread_mutex_lock(&s_q_mu);
    target = __atomic_load_n(&s_q_head, __ATOMIC_ACQUIRE);
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 2;
    s_q_decoded_waiters++;
    while (__atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE) != target
            && (int32_t)(target
                - __atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE)) > 0
            && rc == 0)
        rc = pthread_cond_timedwait(&s_q_decoded_cv, &s_q_mu, &ts);
    s_q_decoded_waiters--;
    if ((int32_t)(target - __atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE)) > 0) {
        if (why >= 0 && why < 8)
            s_wait_timeouts[why]++;
        fprintf(stderr, "  [GPUHAKUX] wait_decoded timeout why=%d"
                        " behind=%u (continuing; fence may be early)\n",
                why, target - __atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE));
    }
    pthread_mutex_unlock(&s_q_mu);
    s_wait_decoded_ms += now_ms() - t0; /* v27: fence drain cost, 10 s log */
    {
        uint64_t dt = now_ns() - t0ns;
        if (dt > s_perf_wait_max_ns)
            s_perf_wait_max_ns = dt;
        if (why == NV2A_RAW_SYNC_GET && dt > s_perf_drain_max_ns)
            s_perf_drain_max_ns = dt;
    }
}

#if defined(XBOXRECOMP_HAKUX_CORE)
static void decoder_marker(uint32_t method, MarkerAck *ack,
                           void *ptr, size_t len, const MarkerPayload *mp,
                           int stale_gen)
{
    s_dec_markers++;
    switch (method) {
    case MK_IDLE:
        __atomic_store_n(&s_idle_pending, 0, __ATOMIC_RELEASE);
        hle_pb_tap_idle();
        break;
    case MK_FENCE:
        hle_pbd_fence();
        hle_pb_tap_idle();
        break;
    case MK_SEM:
    case MK_REPORT: {
        /* v33: the fence the guest synchronises with, written by the
         * decoder when it reaches the point in the stream -- everything
         * before it has been decoded/copied (the tap stream already
         * fenced at the semaphore method itself). A marker queued
         * before a save-state restore is stale: writing it would
         * corrupt the restored guest, so it is dropped. */
        uint8_t *mem;
        if (stale_gen || !mp)
            break;
        hle_pbd_fence();
        nv2a_hakux_host_epoch_advance(method == MK_SEM
                                      ? NV2A_RAW_SYNC_SEMAPHORE
                                      : NV2A_RAW_SYNC_REPORT);
        mem = (uint8_t *)xbox_GetMemoryOffset();
        if (method == MK_SEM) {
            *(volatile uint32_t *)(mem + mp->va) = mp->value;
        } else {
            memcpy(mem + mp->va, &mp->stamp, 8);
            memcpy(mem + mp->va + 8, &mp->count, 4);
            memset(mem + mp->va + 12, 0, 4);
        }
        break;
    }
    case MK_FLUSH:
        hle_pb_tap_idle();
        hle_pbd_park();
        s_state_flushes++;
        fprintf(stderr, "  [GPUHAKUX] save-state FLUSH: decoder drained,"
                        " targets parked (flushes %llu)\n",
                (unsigned long long)s_state_flushes);
        ack_signal(ack, 1);
        break;
    case MK_DROP:
        hle_disp_invalidate();
        hle_pbd_restored();
        nv2a_hakux_host_invalidate_all(2);
        s_state_drops++;
        fprintf(stderr, "  [GPUHAKUX] save-state DROP: display invalidated,"
                        " renderer restored, hashes dropped (drops %llu)\n",
                (unsigned long long)s_state_drops);
        ack_signal(ack, 1);
        break;
    case MK_CAPTURE: {
        NcBuf *b = (NcBuf *)calloc(1, sizeof *b);
        int ok = b && nc_pbd_state_save(b) && !b->fail;
        if (ack) {
            ack->ptr = b;
            ack->len = b ? b->len : 0;
        }
        s_state_captures++;
        fprintf(stderr, "  [GPUHAKUX] save-state HAKUX capture: %zu bytes"
                        " ok=%d\n", b ? b->len : 0, ok);
        ack_signal(ack, ok);
        break;
    }
    case MK_RESTORE: {
        NcRd r;
        int ok;
        hle_disp_invalidate();
        r.p = (const uint8_t *)ptr;
        r.len = len;
        r.pos = 0;
        r.fail = false;
        ok = nc_pbd_state_load(&r, 3) && !r.fail;
        hle_pbd_restored();
        nv2a_hakux_host_invalidate_all(3);
        s_state_restores++;
        fprintf(stderr, "  [GPUHAKUX] save-state HAKUX restore: %zu bytes"
                        " ok=%d (decoder state back)\n", len, ok);
        free(ptr);
        ack_signal(ack, ok);
        break;
    }
    default:
        ack_signal(ack, 0);
        break;
    }
}
#endif

static void *decoder_main(void *arg)
{
#if defined(XBOXRECOMP_HAKUX_CORE)
    static uint32_t words[4096];
#endif
    (void)arg;
#if defined(XBOXRECOMP_HAKUX_CORE)
    /* v32: the decoder (and the hash tests it runs) off the guest's
     * fast cores, on every core the process was allowed. */
    {
        uint64_t mask = hle_host_thread_widen();
        fprintf(stderr, "  [GPUHAKUX] perf decoder cores mask=0x%llx%s\n",
                (unsigned long long)mask,
                mask ? " (wide; RECOMP_HAKUX_WIDE_CORES=0 undoes)"
                     : " (unchanged)");
    }
#endif
    for (;;) {
        uint32_t tail, head;
        uint64_t idle_t0 = now_ns();    /* v32: decoder busy/idle */
        pthread_mutex_lock(&s_q_mu);
        while (__atomic_load_n(&s_q_tail, __ATOMIC_ACQUIRE)
                == __atomic_load_n(&s_q_head, __ATOMIC_ACQUIRE))
            pthread_cond_wait(&s_q_not_empty, &s_q_mu);
        pthread_mutex_unlock(&s_q_mu);
        s_perf_dec_idle_ns += now_ns() - idle_t0;
        tail = __atomic_load_n(&s_q_tail, __ATOMIC_RELAXED);
        head = __atomic_load_n(&s_q_head, __ATOMIC_ACQUIRE);
        {
        uint64_t busy_t0 = now_ns();    /* v32 */
        uint32_t since_bc = 0;  /* v27: broadcast in chunks, not per method */
        while (tail != head) {
            QItem it = s_queue[tail & (QUEUE_SIZE - 1)];
            uint32_t consumed = 1;
            if (it.gen != __atomic_load_n(&s_q_gen, __ATOMIC_ACQUIRE)
                    && Q_KIND(it) == Q_METHOD) {
                s_q_skipped_gen++;
            } else if (Q_KIND(it) == Q_MARKER) {
                MarkerPayload mp;
                memset(&mp, 0, sizeof mp);
                if (it.param < MARKER_SLOTS) {
                    pthread_mutex_lock(&s_q_mu);
                    mp = s_marker_payload[it.param];
                    s_marker_payload[it.param].used = 0;
                    pthread_mutex_unlock(&s_q_mu);
                }
#if defined(XBOXRECOMP_HAKUX_CORE)
                if (s_drawing)
                    decoder_marker(it.method, mp.ack, mp.ptr, mp.len, &mp,
                                   it.gen != __atomic_load_n(&s_q_gen, __ATOMIC_ACQUIRE));
                else {
                    ack_signal(mp.ack, 1);
                    free(mp.ptr);
                }
#else
                ack_signal(mp.ack, 1);
                free(mp.ptr);
#endif
            } else if (!s_drawing) {
                uint32_t m = it.method;
                if (m >= 0x0B80u && m < 0x0C00u) s_dec_class[0]++;
                else if (m >= 0x0B00u && m < 0x0B80u) s_dec_class[1]++;
                else if (m == 0x1818u) s_dec_class[2]++;
                else if (m == 0x17FCu) s_dec_class[3]++;
                else if (m >= 0x0200u && m <= 0x021Cu) s_dec_class[4]++;
                else s_dec_class[5]++;
            }
#if defined(XBOXRECOMP_HAKUX_CORE)
            else {
                /* Coalesce a run of count-run methods (k_count_runs). */
                uint32_t n = 0;
                int noninc = 0, run_noninc = -1;
                uint32_t last = it.method;
                if (nv2a_hakux_count_run_method(it.method, 1)
                        || nv2a_hakux_count_run_method(it.method, 0)) {
                    while (tail + n != head && n < 4096) {
                        QItem *nx = &s_queue[(tail + n) & (QUEUE_SIZE - 1)];
                        int this_noninc;
                        if (Q_KIND(*nx) != Q_METHOD || Q_SUBCH(*nx) != Q_SUBCH(it)
                                || nx->gen != it.gen)
                            break;
                        if (n > 0) {
                            if (!nv2a_hakux_run_extends(last, nx->method,
                                                         &this_noninc))
                                break;
                            if (run_noninc >= 0 && this_noninc != run_noninc)
                                break;
                            run_noninc = this_noninc;
                        }
                        words[n++] = nx->param;
                        last = nx->method;
                    }
                }
                if (n > 1) {
                    noninc = run_noninc > 0;
                    hle_pb_tap_run(Q_SUBCH(it), it.method, noninc != 0,
                                   words, n);
                    s_dec_runs++;
                    s_dec_run_words += n;
                    s_dec_methods += n;
                    consumed = n;
                } else {
                    hle_pb_tap_method(Q_SUBCH(it), it.method, it.param);
                    s_dec_methods++;
                }
            }
#endif
            tail += consumed;
            s_q_decoded += consumed;
            __atomic_store_n(&s_q_tail, tail, __ATOMIC_RELEASE);
            since_bc += consumed;
            /* v27: wake producers/fence waiters when caught up or
             * every 512 consumed, and only if someone waits. A fence
             * target behind head is reached within one chunk; the
             * drain cannot stall (the decoder never blocks mid-run). */
            if (tail == head || since_bc >= 512) {
                pthread_mutex_lock(&s_q_mu);
                if (s_q_full_waiters)
                    pthread_cond_broadcast(&s_q_not_full);
                if (s_q_decoded_waiters)
                    pthread_cond_broadcast(&s_q_decoded_cv);
                pthread_mutex_unlock(&s_q_mu);
                since_bc = 0;
            }
            head = __atomic_load_n(&s_q_head, __ATOMIC_ACQUIRE);
        }
        s_perf_dec_busy_ns += now_ns() - busy_t0;   /* v32 */
        }
    }
    return NULL;
}

static int queue_start(void)
{
    s_queue = (QItem *)calloc(QUEUE_SIZE, sizeof(QItem));
    if (!s_queue)
        return 0;
    if (pthread_create(&s_decoder, NULL, decoder_main, NULL) != 0) {
        free(s_queue);
        s_queue = NULL;
        return 0;
    }
    pthread_detach(s_decoder);
    s_queue_on = 1;
    return 1;
}

/* ---- raw back end callbacks ---------------------------------------------- */

static uint64_t s_last_log_ms;

static void window_log(void)
{
    /* v29: pend/rt counters from the vendor, window minima resolved
     * (0 = no sample this window), then the window stats reset. */
    uint64_t pend_dropped = 0, rt_reasons[4] = { 0, 0, 0, 0 };
    uint64_t regress_refused = 0;
    uint32_t dropped_up_to = 0;
    uint64_t vb_place = 0, vb_copied = 0, vb_bnd = 0, vb_unidx = 0;
#if defined(XBOXRECOMP_HAKUX_CORE)
    hle_pbd_present_counts(&pend_dropped, rt_reasons);
    hle_pbd_vb_counts(&vb_place, &vb_copied, &vb_bnd, &vb_unidx);
    regress_refused = hle_disp_stats().regress_refused;
    dropped_up_to = hle_disp_stats().dropped_up_to;
#endif
    fprintf(stderr,
        "  [GPUHAKUX] %s methods=%llu flips=%llu queue enq=%llu decoded=%llu"
        " dropped=%llu blocked=%llu max_depth=%llu skipped_gen=%llu"
        " dec_methods=%llu runs=%llu run_words=%llu markers=%llu"
        " wait_timeouts(sem=%llu report=%llu flip=%llu)"
        " present(ok=%llu no_front=%llu stale=%llu stale_held=%llu"
        " black_held=%llu black_accepted=%llu sync_ok=%llu"
        " sync_refused=%llu last_swap=%u nonblack=%u/4096 mean=%u)"
        " state(flush=%llu drop=%llu capture=%llu restore=%llu skipped=%llu)"
        " offsets(in_contig=%llu ram_above=%llu max=0x%08x contig_va=%llu"
        " outside=%llu) dma_ctx writes=%llu changes=%llu"
        " dec(const=%llu prog=%llu inline=%llu begin_end=%llu surface=%llu"
        " other=%llu) tap_batches=%llu wait_decoded(calls=%llu ms=%llu)"
        " disp(front_wait=%llu front_wait_timeout=%llu swap_no_blit=%llu"
        " written=%llu presented=%llu dropped=%llu"
        " regress_refused=%llu dropped_up_to=%u)\n",
        s_drawing ? "drawn" : "observe",
        (unsigned long long)s_methods, (unsigned long long)s_flips,
        (unsigned long long)s_q_enqueued, (unsigned long long)s_q_decoded,
        (unsigned long long)s_q_dropped,
        (unsigned long long)s_q_blocked_waits,
        (unsigned long long)s_q_max_depth,
        (unsigned long long)s_q_skipped_gen,
        (unsigned long long)s_dec_methods, (unsigned long long)s_dec_runs,
        (unsigned long long)s_dec_run_words,
        (unsigned long long)s_dec_markers,
        (unsigned long long)s_wait_timeouts[NV2A_RAW_SYNC_SEMAPHORE],
        (unsigned long long)s_wait_timeouts[NV2A_RAW_SYNC_REPORT],
        (unsigned long long)s_wait_timeouts[NV2A_RAW_SYNC_FLIP],
        (unsigned long long)s_present_ok,
        (unsigned long long)s_present_no_front,
        (unsigned long long)s_present_stale,
        (unsigned long long)s_present_stale_held,
        (unsigned long long)s_present_black_held,
        (unsigned long long)s_present_black_accepted,
        (unsigned long long)s_present_sync_ok,
        (unsigned long long)s_present_sync_refused,
        s_present_last_swap, s_present_last_nonblack,
        s_present_last_mean,
        (unsigned long long)s_state_flushes,
        (unsigned long long)s_state_drops,
        (unsigned long long)s_state_captures,
        (unsigned long long)s_state_restores,
        (unsigned long long)s_state_skipped,
        (unsigned long long)s_off[OFF_IN_CONTIG],
        (unsigned long long)s_off[OFF_RAM_ABOVE], s_off_max_above,
        (unsigned long long)s_off[OFF_CONTIG_VA],
        (unsigned long long)s_off[OFF_OUTSIDE],
        (unsigned long long)s_dma_ctx_writes,
        (unsigned long long)s_dma_ctx_changes,
        (unsigned long long)s_dec_class[0],
        (unsigned long long)s_dec_class[1],
        (unsigned long long)s_dec_class[2],
        (unsigned long long)s_dec_class[3],
        (unsigned long long)s_dec_class[4],
        (unsigned long long)s_dec_class[5],
        (unsigned long long)s_q_batches,
        (unsigned long long)s_wait_decoded_calls,
        (unsigned long long)s_wait_decoded_ms,
#if defined(XBOXRECOMP_HAKUX_CORE)
        (unsigned long long)hle_disp_stats().front_wait,
        (unsigned long long)hle_disp_stats().front_wait_timeout,
        (unsigned long long)hle_disp_stats().swap_no_blit,
        (unsigned long long)hle_disp_stats().written,
        (unsigned long long)hle_disp_stats().presented,
        (unsigned long long)hle_disp_stats().dropped,
#else
        0ull, 0ull, 0ull, 0ull, 0ull, 0ull,
#endif
        (unsigned long long)regress_refused, dropped_up_to);
    /* v30: second short line. The v29 single line was 1068 chars and
     * the Android logger cut it at 1023, dropping exactly present2's
     * tail (dark_rel_held/rt_up) from the prefixed line. */
    fprintf(stderr,
        "  [GPUHAKUX2] present2(want=%llu no_pend=%llu already_front=%llu waited=%llu"
        " ready=%llu wait_ms=%llu wait_max=%u"
        " wait_buckets=%llu/%llu/%llu/%llu/%llu timeout=%llu dropped=%llu"
        " gen_wake=%llu skip_copy=%llu pend_dropped=%llu"
        " swaps_decoded=%llu draws_min=%u clears_min=%u mean_min=%u"
        " mean_hist=%llu/%llu/%llu/%llu/%llu/%llu dark_rel_held=%llu"
        " rt_up(sync=%llu other=%llu coh=%llu cpu_disp=%llu))"
        " dark_rel_accepted=%llu vb(place=%llu copied=%llu bnd=%llu"
        " unidx=%llu) get_drain(calls=%llu ms=%llu timeout=%llu)"
        " ev(swap=%u mean=%u last=%u draws=%u clears=%u dec=%u)\n",
        (unsigned long long)s_p2_want,
        (unsigned long long)s_p2_no_pend,
        (unsigned long long)s_p2_already_front,
        (unsigned long long)s_p2_waited,
        (unsigned long long)s_p2_ready,
        (unsigned long long)s_p2_wait_ms, s_p2_wait_max_ms,
        (unsigned long long)s_p2_wait_buckets[0],
        (unsigned long long)s_p2_wait_buckets[1],
        (unsigned long long)s_p2_wait_buckets[2],
        (unsigned long long)s_p2_wait_buckets[3],
        (unsigned long long)s_p2_wait_buckets[4],
        (unsigned long long)s_p2_timeout,
        (unsigned long long)s_p2_dropped,
        (unsigned long long)s_p2_gen_wake,
        (unsigned long long)s_p2_skip_copy,
        (unsigned long long)pend_dropped,
        (unsigned long long)s_p2_swaps_decoded,
        s_win_draws_min == UINT32_MAX ? 0 : s_win_draws_min,
        s_win_clears_min == UINT32_MAX ? 0 : s_win_clears_min,
        s_win_mean_min == UINT32_MAX ? 0 : s_win_mean_min,
        (unsigned long long)s_win_mean_hist[0],
        (unsigned long long)s_win_mean_hist[1],
        (unsigned long long)s_win_mean_hist[2],
        (unsigned long long)s_win_mean_hist[3],
        (unsigned long long)s_win_mean_hist[4],
        (unsigned long long)s_win_mean_hist[5],
        (unsigned long long)s_p2_dark_rel_held,
        (unsigned long long)rt_reasons[0],
        (unsigned long long)rt_reasons[1],
        (unsigned long long)rt_reasons[2],
        (unsigned long long)rt_reasons[3],
        (unsigned long long)s_p2_dark_rel_accepted,
        (unsigned long long)vb_place, (unsigned long long)vb_copied,
        (unsigned long long)vb_bnd, (unsigned long long)vb_unidx,
        (unsigned long long)s_get_drain_calls,
        (unsigned long long)s_get_drain_ms,
        (unsigned long long)s_wait_timeouts[NV2A_RAW_SYNC_GET],
        s_ev_swap, s_ev_mean, s_ev_last_mean, s_ev_draws, s_ev_clears,
        s_ev_decision);
    s_win_mean_min = s_win_draws_min = s_win_clears_min = UINT32_MAX;
    memset(s_win_mean_hist, 0, sizeof s_win_mean_hist);
    /* v32: performance peaks/busy, short third line. Cumulative ms;
     * deltas over the 10 s window give ms/flip with flips above. */
    fprintf(stderr,
        "  [GPUHAKUX3] perf(dec_busy_ms=%llu dec_idle_ms=%llu"
        " wait_max_ms=%llu drain_max_ms=%llu queue_max_depth=%llu"
        " async_sem=%llu async_report=%llu async_fallback=%llu)\n",
        (unsigned long long)(s_perf_dec_busy_ns / 1000000ull),
        (unsigned long long)(s_perf_dec_idle_ns / 1000000ull),
        (unsigned long long)(s_perf_wait_max_ns / 1000000ull),
        (unsigned long long)(s_perf_drain_max_ns / 1000000ull),
        (unsigned long long)s_q_max_depth,
        (unsigned long long)s_async_sem,
        (unsigned long long)s_async_report,
        (unsigned long long)s_async_fallback);
    nv2a_hakux_host_log();
}

static void hakux_method(uint32_t subch, uint32_t method, uint32_t param)
{
    QItem it;
    s_methods++;
    if (method == 0x0000u)
        s_subch_class[subch & 7] = param & 0xFFu;
    if (method >= 0x0180u && method <= 0x01A0u && !(method & 3u)) {
        unsigned slot = (method - 0x0180u) / 4u;
        s_dma_ctx_writes++;
        if (s_dma_ctx[slot] != param) {
            s_dma_ctx[slot] = param;
            s_dma_ctx_changes++;
        }
    }
    observe_offset(method, param);
    it.method = method;
    it.param = param;
    it.gen = 0;                 /* stamped at queue push */
    it.subch_kind = subch & 0xFFu;
    s_batch[s_batch_n++] = it;   /* v27: one lock+signal per batch */
    if (s_batch_n == TAP_BATCH)
        tap_flush();
}

static void hakux_flip(void)
{
    uint64_t t;
    tap_flush();                /* v27: frame methods before the flip */
    s_flips++;
    if (s_drawing)
        nv2a_hakux_host_epoch_advance(1);
    /* v26 watchdog: drawing but never presented after ~4 s of flips is
     * a black screen with the plate saying HAKUX -- say so loudly, on
     * screen (PT-BR badge) and in the log, with the counters that
     * name where it stopped. No mid-game renderer swap (the vendor
     * holds the state); the warning clears if a frame lands. */
    if (s_drawing && nv2a_hakux_host_gpu_lost() && !s_warning[0]) {
        set_warning("HAKUX: DEVICE VULKAN PERDIDO %s", "");
        fprintf(stderr, "  [GPUHAKUX] WARNING device lost while drawing"
                        " (present ok=%llu flips=%llu); screen warning"
                        " shown\n",
                (unsigned long long)s_present_ok,
                (unsigned long long)s_flips);
    }
    if (s_drawing && s_flips == 240 && s_present_ok == 0) {
        set_warning("HAKUX SEM IMAGEM AINDA: VER LOG %s", "");
        fprintf(stderr, "  [GPUHAKUX] WARNING drawing but present ok=0"
                        " after %llu flips (no_front=%llu methods=%llu"
                        " decoded=%llu dec_methods=%llu gpu_lost=%d);"
                        " screen warning shown\n",
                (unsigned long long)s_flips,
                (unsigned long long)s_present_no_front,
                (unsigned long long)s_methods,
                (unsigned long long)s_q_decoded,
                (unsigned long long)s_dec_methods,
                nv2a_hakux_host_gpu_lost());
    }
    t = now_ms();
    if (t - s_last_log_ms >= 10000) {
        s_last_log_ms = t;
        window_log();
    }
}

static void hakux_idle(void)
{
    tap_flush();                /* v27 */
    if (!s_drawing)
        return;
    if (__atomic_exchange_n(&s_idle_pending, 1, __ATOMIC_ACQ_REL))
        return;                         /* one idle marker in flight */
    if (!queue_push_marker(MK_IDLE, NULL, NULL, 0, 0))
        __atomic_store_n(&s_idle_pending, 0, __ATOMIC_RELEASE);
}

static void hakux_sync_point(int why)
{
    tap_flush();                /* v27 */
    if (!s_drawing)
        return;
    if (why == NV2A_RAW_SYNC_GET) {
        /* v30: GET is about to advance (see nv2a_raw_backend.h).
         * Drain only -- no fence marker, no epoch advance: the point
         * is that every dynamic buffer the consumed pushbuffer
         * referenced has been copied before the guest may reuse it.
         * RECOMP_HAKUX_GET_DRAIN=0 reproduces the v29 race. */
        static int drain_on = -1;
        uint64_t t0;
        if (drain_on < 0) {
            const char *e = getenv("RECOMP_HAKUX_GET_DRAIN");
            drain_on = !(e && e[0] == '0' && !e[1]);
        }
        if (!drain_on)
            return;
        t0 = now_ms();
        s_get_drain_calls++;
        wait_decoded(why);
        s_get_drain_ms += now_ms() - t0;
        return;
    }
    queue_push_marker(MK_FENCE, NULL, NULL, 0, 1);
    wait_decoded(why);
    nv2a_hakux_host_epoch_advance(why);
}

/* v33: async semaphore/report (see nv2a_raw_backend.h). The executor
 * used to block in wait_decoded at every release/report -- 15.8 ms/flip
 * of executor wait in the v32 gameplay window, ~11.7 of it semaphore+
 * report -- while the decoder was the real bottleneck. Queue the write
 * instead; the guest polls the word in parallel, exactly as with the
 * real GPU. RECOMP_HAKUX_ASYNC_SEM=0 restores drain+write. */
static int async_sem_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_HAKUX_ASYNC_SEM");
        on = !(e && e[0] == '0' && !e[1]);
    }
    return on;
}
static int hakux_semaphore_release(uint32_t va, uint32_t value)
{
    if (!s_drawing || !async_sem_on())
        return 0;
    if (queue_push_write_marker(MK_SEM, va, value, 0, 0)) {
        s_async_sem++;
        return 1;
    }
    s_async_fallback++;
    return 0;
}
static int hakux_report(uint32_t at, uint64_t stamp, uint32_t count)
{
    if (!s_drawing || !async_sem_on())
        return 0;
    if (queue_push_write_marker(MK_REPORT, at, 0, stamp, count)) {
        s_async_report++;
        return 1;
    }
    s_async_fallback++;
    return 0;
}

static void hakux_state(int op)
{
    tap_flush();                /* v27 */
    if (!s_drawing) {
        fprintf(stderr, "  [GPUHAKUX] state op=%d (observe: nothing"
                        " GPU-held) methods=%llu flips=%llu"
                        " subch0_class=0x%02x queue_dropped=%llu\n",
                op, (unsigned long long)s_methods,
                (unsigned long long)s_flips, s_subch_class[0],
                (unsigned long long)s_q_dropped);
        window_log();
        return;
    }
    if (op == NV2A_BACKEND_STATE_FLUSH) {
        MarkerAck ack;
        ack_init(&ack);
        queue_push_marker(MK_FLUSH, &ack, NULL, 0, 1);
        ack_wait(&ack, 10000, "FLUSH");
    } else if (op == NV2A_BACKEND_STATE_DROP) {
        MarkerAck ack;
        s_present_last_swap = 0;        /* v28: swap ids restart */
        s_present_last_mean = 0;
        s_present_black_run = 0;
        s_present_dark_run = 0;         /* v29 */
        ack_init(&ack);
        tap_flush();            /* v27: old-gen methods out before the bump */
        __atomic_add_fetch(&s_q_gen, 1, __ATOMIC_ACQ_REL);
        queue_push_marker(MK_DROP, &ack, NULL, 0, 1);
        ack_wait(&ack, 10000, "DROP");
    }
    window_log();
}

/* ---- presenter ------------------------------------------------------------ */

#if defined(XBOXRECOMP_HAKUX_CORE)
static uint8_t *s_host_px;
static size_t s_host_px_cap;
static uint32_t s_gamma_seq_seen;
static int s_gamma_said;

static void note_present_ok(uint32_t w, uint32_t h, uint32_t swap_id,
                            uint32_t nonblack)
{
    s_present_ok++;
    if (!s_present_proven) {
        s_present_proven = 1;
        if (s_warning[0] && s_gate.drawing)
            s_warning[0] = 0;   /* the no-image warning, answered */
        fprintf(stderr, "  [GPUHAKUX] drawing PROVEN: first present"
                        " ok=1 %ux%u swap=%u nonblack=%u/4096"
                        " (plate HAKUX)\n", w, h, swap_id, nonblack);
    }
}
static int hakux_present(const Nv2aPresentSurface *now, int sync,
                         Nv2aPresentSurface *ready)
{
    uint32_t w = 0, h = 0, swap_id = 0, dw = 0, dh = 0, i;
    uint32_t nonblack = 0, samples = 0;
    size_t need;
    /* The fence first: everything the title submitted for this frame
     * decoded, learned targets landed, then the flip presents the
     * newest pending swap (v28) and returns it as the target (v29). */
    queue_push_marker(MK_FENCE, NULL, NULL, 0, 1);
    wait_decoded(NV2A_RAW_SYNC_FLIP);
    nv2a_hakux_host_epoch_advance(NV2A_RAW_SYNC_FLIP);
    uint64_t flip_value = 0;
    uint32_t flip_draws = 0, flip_clears = 0;
    uint32_t target = hle_pb_flipped(now->va & 0x0FFFFFFFu, &flip_value,
                                     &flip_draws, &flip_clears);
    if (target) {
        s_p2_want++;
        s_p2_swaps_decoded++;
        if (flip_draws < s_win_draws_min)
            s_win_draws_min = flip_draws;
        if (flip_clears < s_win_clears_min)
            s_win_clears_min = flip_clears;
    } else {
        s_p2_no_pend++;
    }
    /* v29: wait for FRONT to reach the target before reading it.
     * The decoder is drained, so this waits only for the render
     * thread to dispatch the already-queued HLE_OP_SWAP (CPU work:
     * close pass, begin_write promotion, record blit), not for the
     * GPU to finish the frame -- the readback's timeline wait (v27)
     * still covers the blit itself. 20 ms is under the ~35 ms frame
     * interval at the measured 27.5-29.8 flips fps, so a wait that
     * succeeds presents the new frame in the same flip instead of
     * holding the old one and skipping the new; a timeout holds the
     * frame on screen (below, without the copy) and the next flip
     * presents a newer swap. Sync/dump never waits. */
    if (nv2a_hakux_present_should_wait(target, s_present_last_swap, sync)) {
        uint32_t gen = 0, front_swap = 0;
        if (hle_disp_front(&gen, &front_swap) && front_swap >= target) {
            s_p2_already_front++;
        } else {
            uint64_t t0 = now_ns();
            uint32_t front_after = 0;
            int verdict = hle_disp_wait_front(target, flip_value, 20,
                                              &front_after);
            uint64_t waited_ns = now_ns() - t0;
            uint32_t waited_ms = (uint32_t)(waited_ns / 1000000ull);
            s_p2_waited++;
            s_p2_wait_ms += waited_ms;
            if (waited_ms > s_p2_wait_max_ms)
                s_p2_wait_max_ms = waited_ms;
            s_p2_wait_buckets[waited_ms < 1 ? 0 : waited_ms < 4 ? 1
                              : waited_ms < 8 ? 2 : waited_ms < 16 ? 3 : 4]++;
            if (verdict == HLE_DISP_WAIT_READY)
                s_p2_ready++;
            else if (verdict == HLE_DISP_WAIT_DROPPED)
                s_p2_dropped++;
            else if (verdict == HLE_DISP_WAIT_GEN)
                s_p2_gen_wake++;
            else
                s_p2_timeout++;
            (void)front_after;
        }
        (void)gen;
    }
    {
        uint32_t gen = 0, front_swap = 0;
        if (!hle_disp_front(&gen, &front_swap)) {
            s_present_no_front++;
            if ((s_present_no_front & 63u) == 1u)
                fprintf(stderr, "  [GPUHAKUX] present no_front=%llu"
                                " (no display frame yet; va=0x%08x)\n",
                        (unsigned long long)s_present_no_front, now->va);
            return 0;
        }
        /* v29 cheap pre-check: FRONT at/behind the frame on screen
         * (wait timed out, target dropped, or no pend) would only be
         * held by the guard after a full readback copy on the same
         * VkQueue -- hold it now, without the copy. Sync always
         * gets the real pixels. */
        if (!sync && nv2a_hakux_present_precheck_stale(
                         front_swap, s_present_last_swap)) {
            s_present_stale++;
            s_present_stale_held++;
            s_p2_skip_copy++;
            return 0;
        }
        (void)gen;
    }
    hle_disp_size(&dw, &dh);
    if (!dw || !dh) {
        s_present_no_front++;
        return 0;
    }
    need = (size_t)dw * dh * 4u;
    if (need > s_host_px_cap) {
        uint8_t *p = (uint8_t *)realloc(s_host_px, need);
        if (!p) {
            s_present_no_front++;
            return 0;
        }
        s_host_px = p;
        s_host_px_cap = need;
    }
    if (!hle_disp_read_front_into(s_host_px, dw * 4u, &w, &h, &swap_id)
            || !w || !h) {
        s_present_no_front++;
        return 0;
    }
    /* Nonblack + mean sample: proof the frame carries a picture, in
     * the log, and the v28 guard's input. */
    uint32_t mean_rgb = 0;
    {
        uint32_t total = w * h, step = total > 4096 ? total / 4096 : 1;
        uint64_t sum = 0;
        for (i = 0; i < total && samples < 4096; i += step) {
            const uint8_t *px = s_host_px + (size_t)i * 4u;
            samples++;
            sum += px[0] + px[1] + px[2];
            if (px[0] > 16 || px[1] > 16 || px[2] > 16)
                nonblack++;
        }
        s_present_last_nonblack = samples ? nonblack * 4096u / samples : 0;
        mean_rgb = samples ? (uint32_t)(sum / (samples * 3u)) : 0;
    }
    if (swap_id == s_present_last_swap && swap_id != 0)
        s_present_stale++;
    if (!sync) {                        /* v29 window mean stats */
        if (mean_rgb < s_win_mean_min)
            s_win_mean_min = mean_rgb;
        s_win_mean_hist[mean_rgb <= 8 ? 0 : mean_rgb <= 16 ? 1
                        : mean_rgb <= 24 ? 2 : mean_rgb <= 31 ? 3
                        : mean_rgb <= 63 ? 4 : 5]++;
    }
    /* v28 guard: never present a repeated/older swap or an abrupt
     * near-black slot as a new frame when a valid frame is already
     * on screen -- returning 0 keeps that frame. Sync (dump) always
     * gets the real pixels. Counters in the 10 s log prove it. */
    if (!sync) {
        int decision = nv2a_hakux_present_decision2(
            swap_id, s_present_last_swap, mean_rgb,
            s_present_last_mean, s_present_black_run,
            s_present_dark_run);
        if (decision != NV2A_HAKUX_PRESENT_ACCEPT
                || (s_present_last_mean >= 20u && mean_rgb > 8u
                    && mean_rgb * 8u < s_present_last_mean * 7u)) {   /* v31 line */
            /* v30 joined per-swap event for the log (ev=...). */
            s_ev_swap = swap_id; s_ev_mean = mean_rgb;
            s_ev_last_mean = s_present_last_mean;
            s_ev_draws = flip_draws; s_ev_clears = flip_clears;
            s_ev_decision = (uint32_t)decision;
            if (decision == NV2A_HAKUX_PRESENT_ACCEPT)
                s_p2_dark_rel_accepted++;  /* dark drop let through */
        }
        if (decision == NV2A_HAKUX_PRESENT_HOLD_STALE) {
            s_present_stale_held++;
            return 0;
        }
        if (decision == NV2A_HAKUX_PRESENT_HOLD_BLACK) {
            s_present_black_held++;
            s_present_black_run++;
            return 0;
        }
        if (decision == NV2A_HAKUX_PRESENT_HOLD_DARK_REL) {
            /* v29 safety net for the dark incomplete frame, counted
             * apart; last_swap/last_mean stay, so the next present
             * is judged against the same lit frame (max 2 holds). */
            s_p2_dark_rel_held++;
            s_present_dark_run++;
            return 0;
        }
        if (s_present_last_mean >= 32u && mean_rgb <= 8u)
            s_present_black_accepted++;  /* a real black transition */
    }
    s_present_black_run = 0;
    s_present_dark_run = 0;             /* v29 */
    s_present_last_swap = swap_id;
    s_present_last_mean = mean_rgb;
    /* Gamma: no DAC here. The render thread bakes a non-identity ramp
     * into the frame (no consumer registered); identity is named. */
    {
        uint32_t seq = hle_disp_gamma_seq();
        if (!s_gamma_said || seq != s_gamma_seq_seen) {
            uint8_t rgb[3][256];
            bool identity = true;
            uint32_t gen = 0;
            s_gamma_said = 1;
            s_gamma_seq_seen = seq;
            (void)hle_disp_gamma(rgb, &identity, &gen);
            fprintf(stderr, "  [GPUHAKUX] gamma %s (seq %u; %s)\n",
                    identity ? "identity" : "ramp", seq,
                    identity ? "no DAC, nothing to apply"
                             : "baked by the render thread, no DAC");
        }
    }
    *ready = *now;
    if (sync) {
        /* Pixels must land in guest memory at now (dump contract);
         * host_px in sync is refused by the executor, so convert or
         * refuse here, logged -- never hand host_px over. */
        uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
        uint32_t cw = w < now->w ? w : now->w;
        uint32_t ch = h < now->h ? h : now->h;
        uint32_t x, y;
        if (!mem || !now->va || !now->pitch || !cw || !ch
                || (now->bpp != 4 && now->bpp != 2)) {
            s_present_sync_refused++;
            fprintf(stderr, "  [GPUHAKUX] present sync refused: va=0x%08x"
                            " pitch=%u bpp=%u %ux%u (frame %ux%u swap %u)\n",
                    now->va, now->pitch, now->bpp, now->w, now->h,
                    w, h, swap_id);
            return 0;
        }
        for (y = 0; y < ch; y++) {
            const uint8_t *src = s_host_px + (size_t)y * dw * 4u;
            uint8_t *dst = mem + now->va
                + (size_t)(now->y + y) * now->pitch
                + (size_t)now->x * now->bpp;
            if (now->bpp == 4) {
                for (x = 0; x < cw; x++) {
                    dst[x * 4 + 0] = src[x * 4 + 2];    /* B */
                    dst[x * 4 + 1] = src[x * 4 + 1];    /* G */
                    dst[x * 4 + 2] = src[x * 4 + 0];    /* R */
                    dst[x * 4 + 3] = 0xFF;
                }
            } else {
                int x555 = (now->format & 0xF) == 0x1
                        || (now->format & 0xF) == 0x2;
                for (x = 0; x < cw; x++) {
                    uint32_t r = src[x * 4 + 0], g = src[x * 4 + 1],
                             b = src[x * 4 + 2];
                    uint16_t v = x555
                        ? (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5)
                                     | (b >> 3))
                        : (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5)
                                     | (b >> 3));
                    memcpy(dst + x * 2, &v, 2);
                }
            }
        }
        ready->host_px = NULL;
        s_present_sync_ok++;
        note_present_ok(w, h, swap_id, s_present_last_nonblack);
        return 1;
    }
    ready->host_px = s_host_px;
    ready->host_w = w;
    ready->host_h = h;
    ready->host_pitch = dw * 4u;
    ready->host_format = NV2A_HOST_FORMAT_RGBX8888;
    if (!ready->w)
        ready->w = w;
    if (!ready->h)
        ready->h = h;
    note_present_ok(w, h, swap_id, s_present_last_nonblack);
    return 1;
}
#endif

static const Nv2aRawBackend s_raw_observe = {
    .method = hakux_method,
    .flip = hakux_flip,
    .state = hakux_state,
    .idle = hakux_idle,
    .caps = NV2A_RAW_CAP_OBSERVE,
    .name = "vulkan-hakux",
};
#if defined(XBOXRECOMP_HAKUX_CORE)
static const Nv2aRawBackend s_raw_draw = {
    .method = hakux_method,
    .flip = hakux_flip,
    .state = hakux_state,
    .present = hakux_present,
    .sync_point = hakux_sync_point,
    .semaphore_release = hakux_semaphore_release,
    .report = hakux_report,
    .idle = hakux_idle,
    .caps = NV2A_RAW_CAP_DRAW,
    .name = "vulkan-hakux",
};
#endif

void nv2a_hakux_display_mode(uint32_t pitch, uint32_t format, unsigned hz,
                             uint32_t fb_phys)
{
#if defined(XBOXRECOMP_HAKUX_CORE)
    if (!s_drawing)
        return;
    tap_flush();                /* v27: queued methods first */
    s_present_last_swap = 0;    /* v28: new mode, guard relearns */
    s_present_last_mean = 0;
    s_present_black_run = 0;
    s_present_dark_run = 0;     /* v29 */
    hle_pb_display_mode(pitch, format, hz);
    if (fb_phys)
        hle_pb_display_fb(fb_phys & 0x0FFFFFFFu);
    fprintf(stderr, "  [GPUHAKUX] AvSetDisplayMode pitch=%u format=0x%x"
                    " hz=%u fb=0x%08x -> renderer display mode\n",
            pitch, format, hz, fb_phys);
#else
    (void)pitch; (void)format; (void)hz; (void)fb_phys;
#endif
}

/* ---- save-state HAKUX section (weak hooks in xbox_dev_state.c) ---------- */

int nv2a_hakux_state_capture(XdsWriter *w)
{
#if defined(XBOXRECOMP_HAKUX_CORE)
    MarkerAck ack;
    NcBuf *b;
    if (!s_drawing)
        return 1;                       /* empty payload */
    ack_init(&ack);
    queue_push_marker(MK_CAPTURE, &ack, NULL, 0, 1);
    if (!ack_wait(&ack, 10000, "CAPTURE")) {
        b = (NcBuf *)ack.ptr;
        if (b) {
            nc_buf_free(b);
            free(b);
        }
        return 0;
    }
    b = (NcBuf *)ack.ptr;
    xds_put_u32(w, 3u);                 /* NC_STATE_V_PBD */
    if (b && b->len)
        xds_put_bytes(w, b->p, b->len);
    if (b) {
        nc_buf_free(b);
        free(b);
    }
    return !w->err;
#else
    (void)w;
    return 1;
#endif
}

int nv2a_hakux_state_restore(XdsReader *r, uint32_t version)
{
#if defined(XBOXRECOMP_HAKUX_CORE)
    uint32_t pbd_version;
    void *copy;
    size_t len;
    MarkerAck ack;
    (void)version;
    if (r->len == 0)
        return 1;                       /* saved without the renderer */
    if (!s_drawing) {
        s_state_skipped++;
        fprintf(stderr, "  [GPUHAKUX] save-state HAKUX section skipped:"
                        " renderer not drawing in this run (%zu bytes)\n",
                r->len);
        return 1;
    }
    pbd_version = xds_get_u32(r);
    if (r->err || pbd_version != 3u) {
        s_state_skipped++;
        fprintf(stderr, "  [GPUHAKUX] save-state HAKUX section skipped:"
                        " pbd version %u (want 3)\n", pbd_version);
        return 1;
    }
    len = r->len - r->pos;
    copy = malloc(len ? len : 1);
    if (!copy)
        return 0;
    memcpy(copy, r->p + r->pos, len);
    ack_init(&ack);
    tap_flush();                /* v27: old-gen methods out before the bump */
    __atomic_add_fetch(&s_q_gen, 1, __ATOMIC_ACQ_REL);
    queue_push_marker(MK_RESTORE, &ack, copy, len, 1);
    return ack_wait(&ack, 10000, "RESTORE");
#else
    (void)r; (void)version;
    return 1;
#endif
}

/* ---- install -------------------------------------------------------------- */

static int env_is_hakux(const char *e)
{
    char buf[24];
    size_t i, n;
    if (!e)
        return 0;
    n = strlen(e);
    if (n >= sizeof buf)
        return 0;
    for (i = 0; i < n; i++)
        buf[i] = (char)tolower((unsigned char)e[i]);
    buf[n] = 0;
    return strcmp(buf, "vulkan-hakux") == 0;
}

#if defined(XBOXRECOMP_HAKUX_CORE)
/* Entry points across the vendored modules, anchored so the linker
 * keeps the whole core in the binary and "linked" is provable in the
 * APK. The tap/display/state entries are called by the adapter; the
 * rest stay anchored uncalled (the full pusher route is not ours). */
extern void hle_pb_start(void);
extern int hle_back_start(void);
extern void hle_disp_setup(void);
extern void hle_kelvin_method(uint32_t, uint32_t);
void *const nv2a_hakux_core_anchors[] = {
    (void *)hle_init, (void *)hle_pb_start, (void *)hle_back_start,
    (void *)hle_disp_setup, (void *)hle_kelvin_method,
    (void *)hle_pbd_start, (void *)nc_pbd_state_save,
    (void *)hle_pb_tap_start, (void *)hle_pb_tap_method,
    (void *)hle_pb_tap_run, (void *)hle_pb_tap_idle,
    (void *)hle_disp_read_front_into, (void *)hle_disp_invalidate,
    (void *)nc_pbd_state_load, (void *)hle_pbd_park,
    (void *)hle_pbd_restored, (void *)hle_pb_flipped,
};

static void core_self_check(void)
{
    static const char *vs =
        "#version 450\nlayout(location=0) in vec3 p;\n"
        "void main(){ gl_Position = vec4(p, 1.0); }\n";
    static const char *fs =
        "#version 450\nlayout(location=0) out vec4 c;\n"
        "void main(){ c = vec4(1.0); }\n";
    size_t nv = 0, nf = 0;
    uint32_t *sv, *sf;
    hle_glsl_init();
    sv = hle_glsl_compile(HLE_SHADER_VERTEX, vs, &nv);
    sf = hle_glsl_compile(HLE_SHADER_FRAGMENT, fs, &nf);
    fprintf(stderr, "  [GPUHAKUX] core self-check: glslang VS=%zu words"
                    " FS=%zu words (vendored glsl_compile.c, glslang"
                    " 16.1.0 pinned), %zu core entry points anchored\n",
            nv, nf,
            sizeof nv2a_hakux_core_anchors
                / sizeof nv2a_hakux_core_anchors[0]);
    free(sv);
    free(sf);
}
#endif

/* Fallback (phase 2 only, memory ready): observe tap + the current
 * Vulkan back end (GLES if its probe fails), installed HERE -- phase 1
 * installed nothing, so until this decision no late back end existed
 * to refuse CAP_DRAW or to draw a single frame on the wrong API.
 * Never silent: reason= in the log, the plate names the API drawing,
 * and a PT-BR warning stays on screen (badge) for the session. */
static int install_fallback(const char *reason, int queue_allowed)
{
    const char *effective;
    nv2a_hakux_gate_decide(&s_gate, 0);
    s_drawing = 0;
    nv2a_hakux_host_set_drawing(0);
    set_warning("HAKUX NAO DESENHOU: %s", reason);
    if (queue_allowed && !s_queue_on && queue_start())
        fprintf(stderr, "  [GPUHAKUX] queue on: %u entries, decoder"
                        " thread classifying (observe; drops counted,"
                        " executor never blocked)\n", QUEUE_SIZE);
    if (!nv2a_raw_register(&s_raw_observe))
        fprintf(stderr, "  [GPUHAKUX] tap not armed (see above);"
                        " fallback still applies\n");
    setenv("RECOMP_GPU", "vulkan", 1);
    if (!nv2a_vk_install_from_env())
        nv2a_gl_install_from_env();     /* GLES, or CPU if that refuses */
    effective = getenv("RECOMP_GPU");
    fprintf(stderr, "  [RENDERER] selected=vulkan-hakux"
                    " effective=%s(fallback) tap=observe-l1"
                    " reason=%s (plate names the API drawing;"
                    " PT-BR warning on screen)\n",
            effective ? effective : "?", reason);
    return NV2A_HAKUX_FALLBACK;
}

extern int nv2a_pb_exec_late_draws(void) __attribute__((weak));
#if defined(XBOXRECOMP_HAKUX_CORE)
extern char g_hle_unavailable[256];     /* vendor: why back start failed */
#endif

/* Phase 2: guest memory exists. Every gate runs against the real
 * layout; the first refusal falls back loudly, success registers
 * CAP_DRAW with no late back end installed (by construction). */
static int decide_now(void)
{
    const char *draw = getenv("RECOMP_HAKUX_DRAW");
    const char *queue_env = getenv("RECOMP_HAKUX_QUEUE");
    int queue_allowed = !(queue_env && strcmp(queue_env, "0") == 0);
    fprintf(stderr, "  [GPUHAKUX] launch decision (memory ready):"
                    " preconditions raw=%s late_draws=%d"
                    " RECOMP_HAKUX_DRAW=%s RECOMP_HAKUX_QUEUE=%s\n",
            nv2a_raw_registered() ? "REGISTERED" : "none",
            nv2a_pb_exec_late_draws ? nv2a_pb_exec_late_draws() : -1,
            draw ? draw : "unset", queue_env ? queue_env : "unset");
    if (nv2a_raw_registered())
        return install_fallback("raw-already-registered", 0);
#if !defined(XBOXRECOMP_HAKUX_CORE)
    fprintf(stderr, "  [GPUHAKUX] core not built in this binary"
                    " (XBOXRECOMP_HAKUX=OFF or non-Android); tap only\n");
    return install_fallback("core-absent", queue_allowed);
#else
    if (draw && strcmp(draw, "0") == 0)
        return install_fallback("draw-disabled", queue_allowed);
    if (!queue_allowed)
        return install_fallback("queue-disabled", 0);
    {
        void *ram_host = NULL, *contig_host = NULL;
        const char *reason = NULL;
        void *gipa;
        int custom = 0;
        if (!nv2a_hakux_host_prepare(&ram_host, &contig_host, &reason))
            return install_fallback(reason ? reason : "aliases-refused", 1);
        setenv("HAKUX_HLE_MODE", "replace", 1);
        setenv("HAKUX_HLE_PB_NOVIS", "1", 1);
        /* v32: the async-shaders setting (global/per-game, exported
         * as RECOMP_GPU_ASYNC_SHADERS) finally reaches the
         * transplant. It never did: the shell logged async=on while
         * the vendor logged "pipelines: asynchronous off, prebuild
         * off", and 61 pipelines compiled synchronously in the v30
         * session (1,245 ms total, max 41.5 ms, clustered at
         * gameplay start with 91-143 ms front hitches). Async on
         * also prebuilds the recorded pipelines at start (the
         * one-shot preparation the user asked for), async off
         * keeps both off exactly as before. */
        {
            /* v32: two options, each global + per-game in Settings,
             * both on by default, each reaching the transplant:
             * async compilation and pipeline prebuild (Cleilton
             * asked for prebuild as its own option at both levels). */
            const char *ae = getenv("RECOMP_GPU_ASYNC_SHADERS");
            const char *pe = getenv("RECOMP_GPU_PREBUILD_PIPELINES");
            int async_on = !(ae && strcmp(ae, "0") == 0);
            int prebuild_on = !(pe && strcmp(pe, "0") == 0);
            hle_pipe_set_options(async_on != 0, prebuild_on != 0);
            fprintf(stderr, "  [GPUHAKUX] perf pipelines async=%s"
                            " prebuild=%s (RECOMP_GPU_ASYNC_SHADERS=%s"
                            " RECOMP_GPU_PREBUILD_PIPELINES=%s)\n",
                    async_on ? "on" : "off",
                    prebuild_on ? "on" : "off",
                    ae ? ae : "unset", pe ? pe : "unset");
        }
        hle_guestmem_init((uint8_t *)contig_host, RAM_BYTES, 0);
        hle_init();
        /* v32: fill the title identity the prebuild/record path keys
         * on. core/title.c was not transplanted (hle_title_start is
         * a stub), so g_hle.title.xbe.title_id stayed 0 and
         * hle_draw_prebuild returned at once -- prebuild was dead
         * even once async was wired, and no pipeline record was
         * ever written for the next start. The executor has already
         * mapped the XBE header at guest VA 0x10000; parse it with
         * the vendor's own parser, before tap start (back start
         * prebuilds there). */
        {
            /* v33: the header lives at guest VA 0x10000 in RAM storage,
             * reached through xbox_GetMemoryOffset() -- v32 read the
             * contiguous window at offset 0x10000 instead (a different
             * backing, unallocated then), so the parse died on the magic
             * and prebuild/record stayed off on the device (log v32:
             * "title header parse failed", prebuilt=0 both sessions).
             * Fallback: the title id the layout already read from the
             * certificate, so the record/cache key is never 0. */
            const uint8_t *hdr = (const uint8_t *)xbox_GetMemoryOffset() + 0x10000;
            uint32_t hdr_len = 0;
            int perr;
            memcpy(&hdr_len, hdr + 0x108, 4);
            if (hdr_len < 0x1000 || hdr_len > 0x10000)
                hdr_len = 0x1000;
            perr = hle_xbe_parse(hdr, hdr_len, &g_hle.title.xbe);
            if (perr == HLE_XBE_OK && g_hle.title.xbe.title_id)
                fprintf(stderr, "  [GPUHAKUX] perf title_id=%08X"
                                " timedate=%08X (prebuild/record key)\n",
                        g_hle.title.xbe.title_id,
                        g_hle.title.xbe.timedate);
            else {
                uint32_t tid = xbox_path_title_id ? xbox_path_title_id() : 0;
                fprintf(stderr, "  [GPUHAKUX] perf title header parse"
                                " err=%d magic=%02X%02X%02X%02X;"
                                " title_id fallback=%08X\n",
                        perr, hdr[0], hdr[1], hdr[2], hdr[3], tid);
                if (tid) {
                    g_hle.title.xbe.title_id = tid;
                    memcpy(&g_hle.title.xbe.timedate, hdr + 0x114, 4);
                }
            }
        }
        gipa = nv2a_hakux_host_loader(&custom);
        if (!gipa)
            return install_fallback("loader-null", 1);
        if (nv2a_vk_custom_selected() && !custom)
            return install_fallback("turnip-open-failed", 1);
        if (!hle_pb_tap_start()) {
            fprintf(stderr, "  [GPUHAKUX] tap start failed: %s\n",
                    g_hle_unavailable[0] ? g_hle_unavailable
                                         : "(vendor gave no reason)");
            return install_fallback("tap-start-failed", 1);
        }
        s_drawing = 1;
        nv2a_hakux_host_set_drawing(1);
        if (!queue_start()) {
            s_drawing = 0;
            nv2a_hakux_host_set_drawing(0);
            return install_fallback("decoder-thread-failed", 0);
        }
        if (!nv2a_raw_register(&s_raw_draw)) {
            s_drawing = 0;
            nv2a_hakux_host_set_drawing(0);
            return install_fallback("register-refused", 1);
        }
        nv2a_hakux_gate_decide(&s_gate, 1);
        if (custom)
            nv2a_vk_shared_driver_done("ok");
        fprintf(stderr, "  [DRIVER] api=Vulkan(HakuX) selected=%s"
                        " applied=%s (shared loader; device created by"
                        " the transplant)\n",
                custom ? nv2a_vk_shared_driver_id() : "system",
                custom ? "yes" : "no");
        fprintf(stderr, "  [RENDERER] selected=vulkan-hakux"
                        " effective=vulkan-hakux tap=draw queue=%u"
                        " (executor keeps ring/GET/effects, dispatch"
                        " suppressed, plate HAKUX)\n", QUEUE_SIZE);
        window_log();
        return NV2A_HAKUX_DRAWING;
    }
#endif
}

/* End of xbox_MemoryLayoutInit (weak hook there). Also the entry for
 * paths that never called install_from_env (headless title boot):
 * the selection is read from the environment here, so the decision
 * happens exactly once, with memory ready, on every path. */
void nv2a_hakux_memory_ready(void)
{
    if (!s_gate.selected && env_is_hakux(getenv("RECOMP_GPU"))) {
        setenv("HAKUX_NO_PROPS", "1", 1);
        nv2a_hakux_gate_select(&s_gate, 1);
        fprintf(stderr, "  [GPUHAKUX] selected at memory-ready"
                        " (no presenter phase 1 on this path)\n");
    }
    if (!s_gate.selected)
        return;
    s_gate.memory_ready = 1;
    if (s_gate.decided) {
        fprintf(stderr, "  [GPUHAKUX] WARNING second memory layout in"
                        " one process; renderer decision from the first"
                        " stands (drawing=%d)\n", s_gate.drawing);
        return;
    }
    if (nv2a_hakux_gate_may_decide(&s_gate))
        decide_now();
}

/* Phase 1 (xbox_HostWindowMain, before the guest): record the
 * selection ONLY. Guest memory does not exist yet, so no gate that
 * reads it may run here -- that was the v25 bug. Returns 3 pending
 * (caller installs no late back end; phase 2 installs the drawer)
 * or 0 not selected. */
int nv2a_hakux_install_from_env(void)
{
    if (!env_is_hakux(getenv("RECOMP_GPU")))
        return NV2A_HAKUX_NOT_SELECTED;
    setenv("HAKUX_NO_PROPS", "1", 1);
    {   /* The vendored generators actually run (no memory needed). */
        HleFfVsKey k;
        static char glsl[65536];
        size_t n;
        memset(&k, 0, sizeof k);
        n = hle_ff_vs_glsl(&k, glsl, sizeof glsl);
        fprintf(stderr, "  [GPUHAKUX] vendored hakuX ff_gen self-check:"
                        " %zu bytes of GLSL (a6183db, GPL-3.0-or-later)\n",
                n);
    }
#if defined(XBOXRECOMP_HAKUX_CORE)
    core_self_check();
#endif
    nv2a_hakux_gate_select(&s_gate, 1);
    fprintf(stderr, "  [RENDERER] selected=vulkan-hakux"
                    " decision=deferred-until-memory-layout"
                    " (no late back end installed yet; gates run at"
                    " MemoryLayoutInit complete)\n");
    return NV2A_HAKUX_PENDING;
}
