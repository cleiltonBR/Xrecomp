/*
 * MCPX APU Voice Processor - Standalone extraction from xemu
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "apu_state.h"
#include "apu.h"
#include "fpconv.h"
#include "apu_mix.h"   /* RECOMP_APU_MIXDOWN=hakux voice mix (v34) */
#include <time.h> /* diag v8: loop-notify coalescing clock */

/* #define DEBUG_MCPX */

#ifdef DEBUG_MCPX
#define DPRINTF(fmt, ...) fprintf(stderr, fmt, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/* A value the title wrote (a method argument, a voice handle, a segment
 * descriptor) that the hardware model cannot take. These were asserts
 * inherited from xemu: a build without NDEBUG (the default desktop build, the
 * Android debug variant) aborted the runtime, a release build indexed past
 * the VP's arrays. Now the method is ignored or the voice skipped, and the
 * site says so once. */
#define VP_GUEST_BAD(...) do { \
        static int vp_warned_; \
        if (!vp_warned_++) { \
            fprintf(stderr, "[APU] "); \
            fprintf(stderr, __VA_ARGS__); \
            fputc('\n', stderr); \
        } \
    } while (0)

/* Diag build v4 (logs-compartilhar): voice lifecycle transitions, deduped
 * by state key per voice and capped by a global budget, so a title waiting
 * on IDirectSoundBuffer::GetStatus leaves a trail of which voice never
 * finished and whether its completion notifier was posted. */
static unsigned s_voice_watch_budget = 600;
static uint32_t s_voice_watch_key[MCPX_HW_MAX_VOICES];
#define VOICE_WATCH(...) do { \
        if (s_voice_watch_budget) { \
            s_voice_watch_budget--; \
            fprintf(stderr, "  [VOICE] "); \
            fprintf(stderr, __VA_ARGS__); \
            fputc('\n', stderr); \
            fflush(stderr); \
        } \
    } while (0)

/* ============================================================
 * Voice list register table
 * ============================================================ */

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, /* 2D */
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, /* 3D */
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, /* MP */
};

/* ============================================================
 * Notify status helper
 * ============================================================ */

static hwaddr set_notify_status_ex(MCPXAPUState *d, uint32_t v, int notifier,
                                   int status, bool log)
{
    hwaddr notify_offset = d->regs[NV_PAPU_FENADDR];
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15;

    stb_phys(address_space_memory, notify_offset, (uint8_t)status);
    stb_phys(address_space_memory, notify_offset - 1, 1);
    if (log)
        VOICE_WATCH("notify v=%u notifier=%d status=%d fenaddr=0x%08X off=0x%08X class=%s",
                    v, notifier, status, (unsigned)d->regs[NV_PAPU_FENADDR],
                    (unsigned)notify_offset, mcpx_apu_phys_class(notify_offset));

    qatomic_or(&d->regs[NV_PAPU_ISTS],
               NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
    return notify_offset;
}

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    (void)set_notify_status_ex(d, v, notifier, status, true);
}

/* Diag build v6 (logs-compartilhar): a looping voice never reached
 * voice_off, so no completion notifier/IRQ was ever posted for it and a
 * title polling IDirectSoundBuffer::GetStatus in its audio teardown
 * (MOH EA: Play(DSBPLAY_LOOPING) on a 31-sample silent segment, then
 * GetStatus until PLAYING clears) spun forever -- the guest DSOUND lib
 * only clears its PLAYING word (voice+0x12) from its ISR, reacting to
 * this notifier. Post the same DONE notifier voice_off posts at every
 * completed loop wrap, so the ISR runs and can retire the buffer.
 * RECOMP_APU_LOOP_NOTIFY gates it; diag v7 makes it default ON in the
 * native code (only an explicit =0 turns it off), so it never depends on
 * the shell's setenv reaching this process. The v6 bundle could not prove
 * the switch state: its README did not list it and the log tail was
 * flooded. Logging is per voice at powers of two wraps (the first wrap
 * always logs): a 31-sample loop wraps ~1500x/s and must not flood the
 * log it is meant to explain; the fps heartbeat carries the total. */
static int s_loop_notify = -1;
static uint32_t s_loop_wraps[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_notify_total;

/* Diag v8 (logs-compartilhar): the v7 device test proved the notifier
 * fires but the guest DSOUND lib never consumes it -- loop_notify stormed
 * at ~6000/s (52k by the first heartbeat, 536k total), the mission stayed
 * black and [CS-STORM] was unchanged, exactly like the MOH port's Lotes
 * H/I. Coalesce like the port's Lote I: post a new notifier for a voice
 * only once the previous slot's valid byte has been cleared by the guest
 * (consumed) or ~100 ms have passed, whichever comes first. The first
 * wrap of a voice always posts. RECOMP_APU_LOOP_COALESCE=0 restores the
 * v7 every-wrap behaviour. Expected rate if never consumed: <=10/s/voice.
 *
 * mcpx_apu_snd_state_log() (called from the fps heartbeat) samples the
 * consumption state, the port Lote J LOOPWATCH equivalent: per looping
 * voice the notifier slot valid/status bytes on BOTH candidate pages
 * (low RAM and the 0x80000000 contiguous window -- mcpx_apu_phys picks
 * one heuristically, and a wrong pick means the guest reads a page we
 * never write), the HW voice par_state/fmt words, ISTS/FENADDR, and --
 * diag-only, sanity-checked -- the MOH EA teardown word itself:
 * obj=MEM32(0x5239B8), voice=MEM32(obj+0x20), word=MEM16(voice+0x12),
 * the exact word sub_002F15BD (GetStatus) reads, plus its window/low
 * alias. That separates: valid stuck at 1 on the written page + 0 on the
 * other = wrong page; valid cleared but word unchanged = DPC/vtable+0x18
 * ran without retiring the buffer; word changed = consumption works. */
/* Diag v9 (logs-compartilhar): the v8 device test proved the dosed
 * notifier lands only on the contiguous-window page (slot_lo=0/0,
 * slot_win=1/1 on every looping voice) and the mission stayed black --
 * strong suspicion the guest DSOUND lib reads the notifier slot through
 * the low page and never sees it. mcpx_apu_phys picks the window here
 * because the contiguous allocator handed out that page
 * (xbox_ContiguousPageMap) before the image/RAM cases; whether that
 * heuristic is wrong in general (other titles rely on it) is not
 * provable from this title alone, so instead of changing the heuristic
 * globally this build writes the loop notifier slot (valid/status
 * bytes only, looping voices only) to BOTH candidate pages. If the
 * mission loads, it was the wrong page; the [SND] slot_lo/slot_win
 * readout then also shows which page the guest consumes (valid
 * cleared). Risk, bounded: the low page at that offset may be other
 * guest data, so two bytes of it get overwritten per dosed post --
 * accepted for a diagnostic build, gated by
 * RECOMP_APU_LOOP_NOTIFY_DUAL (default on, =0 restores v8). */
static int s_loop_dual = -1;
static int s_loop_coalesce = -1;
static uint64_t s_loop_last_post_ms[MCPX_HW_MAX_VOICES];
static uint8_t s_loop_pending[MCPX_HW_MAX_VOICES];
static uint8_t s_loop_seen[MCPX_HW_MAX_VOICES];
/* Diag v10: slot consumption, distinguished from our own dosed reposts.
 * Disasm of vtable+0x18 (0x2F16DE): the guest reads the slot STATUS byte
 * (+15, ==1 means done) and acks by writing 0x80 there; it never clears
 * the +14 byte this runtime calls valid. So consumption is the status
 * byte leaving 1 without us writing it, sampled on every wrap (cheap
 * byte reads) and counted per page. A repost after the ~100 ms timeout
 * with status still 1 on both pages counts as still_valid. v9's
 * slot_lo=slot_win=1/1 could not separate consumption from repost;
 * these counters can. */
static uint8_t s_loop_last_valid_lo[MCPX_HW_MAX_VOICES];
static uint8_t s_loop_last_valid_win[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_consumed_lo[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_consumed_win[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_still_valid[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_posts[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_coalesced_total;
static MCPXAPUState *s_loop_d;
/* Diag v11: slot esperado vs escrito. v10 [SND]: fen=0x00AC0000,
 * slots=0x80AC3820, nhw=3. slots offset 0xAC3820 == FENADDR slot base of
 * HW voice 224 (16*(2+224*4)=0x3820), so the teardown voice owns HW
 * voices 224-226 (not the 64-67 silent loops) and its slot array starts
 * at notifier index 0 of v224. The guest done method (vtable+0x18,
 * 0x2F16DE) checks slot index 3 (sub_002EF238 push 3: byte
 * slots+3*16+15 == 1, ack 0x80) -- but this runtime posts
 * MCPX_HW_NOTIFIER_SSLA_DONE == index 0. Hence slotb=0 / slotb_win=128
 * (stale ack) and zero consumption: we write index 0, the guest reads
 * index 3. Experiment, gated RECOMP_APU_LOOP_NOTIFY_IDX3 (default on):
 * also post notifier index 3 (dual page, same dosed cadence) and count
 * its consumption per page. If the mission loads, the index was the
 * cause; [LIST] sampling in mcpx_apu_snd_state_log() separately proves
 * whether the teardown voice is on the DPC-walked lists. */
static int s_loop_idx3 = -1;
static uint8_t s_loop_last3_lo[MCPX_HW_MAX_VOICES];
static uint8_t s_loop_last3_win[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_consumed3_lo[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_loop_consumed3_win[MCPX_HW_MAX_VOICES];
/* Diag v12: IDX3 on demand. The v11 device test proved index 3 is the
 * slot the guest reads (v67 cons3_win=1, word 0x0101 PLAYING cleared for
 * the first time) BUT posting it from boot retires voices early: the
 * title froze at the EA logo (flips 137, loop_notify=7), same as the
 * MOH port's VOICE_OFF Lote G. Right notice, wrong moment. So v12 makes
 * unconditional IDX3 opt-in (RECOMP_APU_LOOP_NOTIFY_IDX3=1 reproduces
 * v11; unset/=0 posts nothing at boot/menu, identical to v10) and arms
 * index-3 posting only when the CS-storm detector sees the teardown
 * spin itself (cs=0x002F48D8 caller=0x002EBF98, >=50k enters inside a
 * 1 s window sustained -- normal CS use never reaches that rate, so
 * the trigger cannot fire during ordinary gameplay/menu). While armed,
 * wraps post index 3 dual-page at the existing dosed cadence. Disarm
 * on first observed cons3 consumption, a 5 s window, or 64 on-demand
 * posts, whichever first; if the spin persists the CS-STORM summary
 * (~10 s) rearms. RECOMP_APU_LOOP_NOTIFY_IDX3_ONDEMAND=0 disables the
 * trigger. Arm runs on the guest thread (kernel_rtl.c), posting on the
 * APU thread: plain volatile state, no locks in the hot path. */
#define IDX3_OD_WINDOW_MS 5000ull
#define IDX3_OD_MAX_POSTS 64ull
static int s_loop_idx3_ondemand = -1;
static volatile int s_idx3_armed;
static volatile uint64_t s_idx3_deadline_ms;
static volatile unsigned long long s_idx3_od_posts;        /* total */
static volatile unsigned long long s_idx3_od_posts_window; /* since arm */
static volatile unsigned long long s_idx3_arm_count;
static volatile unsigned long long s_idx3_cons3_base;      /* at arm */
static volatile int s_idx3_ever_posted; /* keep sampling cons3 after disarm */
/* Diag v13: DPC done-method trace + list-member slot3 post (below,
 * after snd_ptr_sane). Prototypes here: arm/wrap paths call into it. */
static void idx3_list_post_maybe(const char *why);
static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument);
static void idle_retire_maybe(const char *why);
static volatile unsigned long long s_trace_armed_budget; /* reset on arm */

static uint64_t loop_now_ms(void);

static unsigned long long idx3_cons3_total(void)
{
    unsigned long long t = 0;
    for (uint32_t v = 0; v < MCPX_HW_MAX_VOICES; v++)
        t += s_loop_consumed3_lo[v] + s_loop_consumed3_win[v];
    return t;
}

static void idx3_disarm(const char *reason)
{
    s_idx3_armed = 0;
    fprintf(stderr, "  [VOICE] idx3 on-demand DISARMED reason=%s "
                    "posts_window=%llu od_posts=%llu arms=%llu cons3=%llu\n",
            reason, s_idx3_od_posts_window, s_idx3_od_posts,
            s_idx3_arm_count, idx3_cons3_total());
    fflush(stderr);
}

/* Called from the guest thread by the CS-storm detector (kernel_rtl.c)
 * on episode and on each ~10 s summary while the teardown spin lasts. */
void mcpx_apu_idx3_arm_ondemand(uint32_t cs, uint32_t caller)
{
    if (s_loop_idx3_ondemand < 0) {
        const char *od = getenv("RECOMP_APU_LOOP_NOTIFY_IDX3_ONDEMAND");
        s_loop_idx3_ondemand = !(od && *od == '0');
    }
    if (!s_loop_idx3_ondemand)
        return;
    s_idx3_cons3_base = idx3_cons3_total();
    s_idx3_od_posts_window = 0;
    s_idx3_deadline_ms = loop_now_ms() + IDX3_OD_WINDOW_MS;
    s_idx3_arm_count++;
    s_trace_armed_budget = 12;
    s_idx3_armed = 1;
    fprintf(stderr, "  [VOICE] idx3 on-demand ARMED arm=%llu src=%s "
                    "cs=0x%08X caller=0x%08X window_ms=%llu "
                    "max_posts=%llu od_posts=%llu cons3_base=%llu\n",
            s_idx3_arm_count, cs ? "storm" : "stuck-state", cs, caller,
            (unsigned long long)IDX3_OD_WINDOW_MS,
            (unsigned long long)IDX3_OD_MAX_POSTS,
            s_idx3_od_posts, s_idx3_cons3_base);
    fflush(stderr);
    idx3_list_post_maybe("arm");
}
/* Diag v11: FEV idle-voice event presentation. Disasm: the primary
 * voice-end channel is not the slot -- ISR reads ISTS, on FEV reads
 * FEDECMETH/FEDECPARAM; event 0x8000 (SE2FE_IDLE_VOICE) with hw index
 * routes to sub_002EEA7F -> retire sub_002EFF93, which unlinks the
 * voice, sets cls=0xFF and itself writes slot3=1 + queues the DPC.
 * Count idle detections in vp_frame vs traps actually presented
 * (FETFORCE1 gate) per voice, sampled in [SND]. */
static volatile unsigned long long s_idle_seen[MCPX_HW_MAX_VOICES];
static volatile unsigned long long s_idle_trapped[MCPX_HW_MAX_VOICES];

unsigned long long mcpx_apu_loop_notify_count(void)
{
    return s_loop_notify_total;
}

unsigned long long mcpx_apu_loop_coalesced_count(void)
{
    return s_loop_coalesced_total;
}

static uint64_t loop_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static hwaddr loop_slot_base_idx(MCPXAPUState *d, uint32_t v, int idx)
{
    return d->regs[NV_PAPU_FENADDR] +
           16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                 v * MCPX_HW_NOTIFIER_COUNT + idx);
}

static hwaddr loop_slot_base(MCPXAPUState *d, uint32_t v)
{
    return loop_slot_base_idx(d, v, MCPX_HW_NOTIFIER_SSLA_DONE);
}

static void voice_loop_wrap_notify(MCPXAPUState *d, uint32_t v)
{
    if (s_loop_notify < 0) {
        const char *e = getenv("RECOMP_APU_LOOP_NOTIFY");
        const char *c = getenv("RECOMP_APU_LOOP_COALESCE");
        const char *du = getenv("RECOMP_APU_LOOP_NOTIFY_DUAL");
        const char *i3 = getenv("RECOMP_APU_LOOP_NOTIFY_IDX3");
        const char *od = getenv("RECOMP_APU_LOOP_NOTIFY_IDX3_ONDEMAND");
        s_loop_notify = !(e && *e == '0');
        s_loop_coalesce = !(c && *c == '0');
        s_loop_dual = !(du && *du == '0');
        /* v12: unconditional IDX3 is opt-in (=1 reproduces v11, which
         * froze at the EA logo); default is on-demand only. */
        s_loop_idx3 = (i3 && *i3 && *i3 != '0');
        if (s_loop_idx3_ondemand < 0)
            s_loop_idx3_ondemand = !(od && *od == '0');
        VOICE_WATCH("loop-notify switch=%d (RECOMP_APU_LOOP_NOTIFY=%s, default on) coalesce=%d (RECOMP_APU_LOOP_COALESCE=%s, default on) dual=%d (RECOMP_APU_LOOP_NOTIFY_DUAL=%s, default on, v9 both-pages) idx3=%d (RECOMP_APU_LOOP_NOTIFY_IDX3=%s, v12 opt-in only, =1 reproduces v11) idx3_ondemand=%d (RECOMP_APU_LOOP_NOTIFY_IDX3_ONDEMAND=%s, default on, v12 arm on teardown CS spin)",
                    s_loop_notify, e ? e : "(unset)",
                    s_loop_coalesce, c ? c : "(unset)",
                    s_loop_dual, du ? du : "(unset)",
                    s_loop_idx3, i3 ? i3 : "(unset)",
                    s_loop_idx3_ondemand, od ? od : "(unset)");
    }
    if (!s_loop_notify)
        return;
    s_loop_d = d;
    s_loop_seen[v] = 1;
    uint32_t wraps = ++s_loop_wraps[v];
    if (s_loop_dual && g_apu_ram_ptr && s_loop_pending[v]) {
        uint32_t a = (uint32_t)loop_slot_base(d, v) & 0x03FFFFFFu;
        uint8_t vlo = (g_apu_ram_ptr + a)[15] == 1;
        uint8_t vwin = (g_apu_ram_ptr + 0x80000000u + a)[15] == 1;
        if (s_loop_last_valid_lo[v] && !vlo)
            s_loop_consumed_lo[v]++;
        if (s_loop_last_valid_win[v] && !vwin)
            s_loop_consumed_win[v]++;
        s_loop_last_valid_lo[v] = vlo;
        s_loop_last_valid_win[v] = vwin;
        if (s_loop_idx3 > 0 || s_idx3_ever_posted) {
            uint32_t a3 = (uint32_t)loop_slot_base_idx(d, v, 3) & 0x03FFFFFFu;
            uint8_t v3lo = (g_apu_ram_ptr + a3)[15] == 1;
            uint8_t v3win = (g_apu_ram_ptr + 0x80000000u + a3)[15] == 1;
            if (s_loop_last3_lo[v] && !v3lo)
                s_loop_consumed3_lo[v]++;
            if (s_loop_last3_win[v] && !v3win)
                s_loop_consumed3_win[v]++;
            s_loop_last3_lo[v] = v3lo;
            s_loop_last3_win[v] = v3win;
        }
    }
    if (s_idx3_armed) {
        if (idx3_cons3_total() > s_idx3_cons3_base)
            idx3_disarm("consumed");
        else if (loop_now_ms() > s_idx3_deadline_ms)
            idx3_disarm("timeout");
    }
    if (s_idx3_armed)
        idx3_list_post_maybe("wrap");
    if (s_loop_coalesce && s_loop_pending[v]) {
        /* Valid byte at slot+14, status at slot+15 (set_notify_status_ex).
         * Diag v9: with the dual write both pages carry valid=1 after a
         * post, so consumption is either page's valid byte cleared. */
        uint8_t valid;
        if (s_loop_dual && g_apu_ram_ptr) {
            uint32_t a = (uint32_t)loop_slot_base(d, v) & 0x03FFFFFFu;
            valid = (g_apu_ram_ptr + a)[15] == 1 &&
                    (g_apu_ram_ptr + 0x80000000u + a)[15] == 1;
        } else {
            valid = ldub_phys(address_space_memory,
                              loop_slot_base(d, v) + 14);
        }
        uint64_t now = loop_now_ms();
        if (valid && now - s_loop_last_post_ms[v] < 100) {
            s_loop_coalesced_total++;
            return;
        }
        if (valid)
            s_loop_still_valid[v]++;   /* timeout repost, never consumed */
    }
    s_loop_pending[v] = 1;
    s_loop_last_post_ms[v] = loop_now_ms();
    s_loop_notify_total++;
    hwaddr off = set_notify_status_ex(d, v, MCPX_HW_NOTIFIER_SSLA_DONE,
                                      NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS,
                                      false);
    if (s_loop_dual && g_apu_ram_ptr) {
        /* Diag v9: same slot bytes on both candidate pages (see the
         * s_loop_dual comment). Looping voices only, slot+14/+15 only. */
        uint32_t a = (uint32_t)loop_slot_base(d, v) & 0x03FFFFFFu;
        uint8_t *lo = g_apu_ram_ptr + a;
        uint8_t *win = g_apu_ram_ptr + 0x80000000u + a;
        lo[15] = win[15] = NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS;
        lo[14] = win[14] = 1;
        s_loop_last_valid_lo[v] = 1;
        s_loop_last_valid_win[v] = 1;
    }
    if (s_loop_idx3 > 0 || s_idx3_armed) {
        /* Diag v11/v12: also post notifier index 3, the slot the guest
         * done method actually reads (see s_loop_idx3 comment). v12:
         * only when opted in unconditionally or armed on demand by the
         * teardown-spin detector -- never at boot/menu by default. */
        s_idx3_ever_posted = 1;
        if (s_idx3_armed) {
            s_idx3_od_posts++;
            s_idx3_od_posts_window++;
        }
        (void)set_notify_status_ex(d, v, 3,
                                   NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS,
                                   false);
        if (s_loop_dual && g_apu_ram_ptr) {
            uint32_t a3 = (uint32_t)loop_slot_base_idx(d, v, 3) & 0x03FFFFFFu;
            uint8_t *lo3 = g_apu_ram_ptr + a3;
            uint8_t *win3 = g_apu_ram_ptr + 0x80000000u + a3;
            lo3[15] = win3[15] = NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS;
            lo3[14] = win3[14] = 1;
            s_loop_last3_lo[v] = 1;
            s_loop_last3_win[v] = 1;
        }
        if (s_idx3_armed && s_idx3_od_posts_window >= IDX3_OD_MAX_POSTS)
            idx3_disarm("maxposts");
    }
    s_loop_posts[v]++;
    if ((wraps & (wraps - 1)) == 0)
        VOICE_WATCH("loop-wrap notify v=%u wraps=%u fenaddr=0x%08X off=0x%08X class=%s coalesced=%llu",
                    v, wraps, (unsigned)d->regs[NV_PAPU_FENADDR],
                    (unsigned)off, mcpx_apu_phys_class(off),
                    s_loop_coalesced_total);
}

static int snd_ptr_sane(uint32_t p)
{
    return (p >= 0x10000 && p < 0x04000000) ||
           (p >= 0x80000000u && p < 0x84000000u);
}


/* ============================================================
 * Diag v13 (logs-compartilhar): trace do metodo done (vtable+0x18)
 * na janela armada vs consumo no boot + entrada BAD da L488.
 *
 * Veredito v12: armou no teardown, 4 posts, cons3=0, word PLAYING
 * nunca limpa; DPC rodou +4 e ignorou o slot idx3; [LIST] L488 n=2
 * BAD. Leitura do codigo nomeia a condicao candidata: os posts idx3
 * so saem de voice_loop_wrap_notify(), ou seja, nas vozes HW que dao
 * wrap (os loops de silencio 64-67). O buffer do teardown possui as
 * HW 224-226 (paradas/idle, sem wrap), logo o slot3 que o metodo
 * done le (slots+0x3F, slots=MEM32(voice+0x68)) nunca e escrito
 * nessa janela: o DPC visita o membro, le s3 != 1 e sai sem
 * consumir. No boot (v11) havia wraps e consumo em v67.
 *
 * Instrumentacao generica (sem enderecos do titulo): hooks fracos
 * no executor de DPC (kernel_bridge.c) chamam begin/end aqui; o
 * contexto do DPC e validado como ctx do DSOUND pelas 4 cabecas de
 * lista (layout da lib DSOUND do Xbox, igual p/ qualquer titulo).
 * Snapshot das listas antes/depois de cada execucao dentro do
 * orcamento (boot ref: 10 linhas; janela armada: 12/arm) com diff
 * de cls/word/s3 por membro; contadores sempre no heartbeat
 * [TRACE]. Mecanismo atras de switch (RECOMP_APU_IDX3_LIST_POST,
 * default on, =0 desliga): enquanto armado, escreve slot3=1 (dual
 * page, bytes +0x3E/+0x3F) direto nos membros das listas -- o
 * mesmo byte que o retire do guest escreve -- dosado a 500 ms.
 * Generico: vale p/ qualquer titulo DSOUND preso no spin; o
 * gatilho cs/caller segue sendo instrumento de diagnostico.
 * ============================================================ */
#define TRACE_MAX_MEMBERS 64
struct trace_member {
    uint32_t voice, slots;
    int list, cls, word, s3_lo, s3_win, nhw;
};
struct trace_snap {
    int n, bad, alias_end;
    uint32_t bad_node, bad_prev;
    int list_n[4], list_bad[4];
    struct trace_member m[TRACE_MAX_MEMBERS];
};
static const struct { uint32_t head, node; } s_trace_lists[4] = {
    { 0x488, 0x4C }, { 0x490, 0x4C }, { 0x498, 0x4C }, { 0x4A0, 0x54 },
};
static volatile uint32_t s_trace_ctx;      /* ultimo ctx DSOUND validado */
static volatile unsigned long long s_trace_ref_left = 10;
static volatile unsigned long long s_trace_dpc_total, s_trace_dpc_traced;
static volatile unsigned long long s_trace_members, s_trace_cls_hist[5];
static volatile unsigned long long s_trace_s3_eq1, s_trace_s3_consumed;
static volatile unsigned long long s_trace_word_changed, s_trace_bad;
static volatile unsigned long long s_trace_alias, s_trace_list_posts;
static volatile unsigned long long s_trace_list_post_calls;
static int s_list_post_switch = -1;
static uint64_t s_list_post_last_ms;
static struct trace_snap s_trace_pre;
static int s_trace_pre_valid;
static uint32_t s_trace_pre_routine;
static int s_trace_pre_armed;

static int trace_ctx_valid(uint32_t ctx)
{
    if (!g_apu_ram_ptr || !snd_ptr_sane(ctx))
        return 0;
    uint32_t ca = ctx & 0x03FFFFFFu;
    for (int li = 0; li < 4; li++) {
        uint32_t head = ctx + s_trace_lists[li].head;
        uint32_t flink = *(uint32_t *)(g_apu_ram_ptr + ca + s_trace_lists[li].head);
        uint32_t blink = *(uint32_t *)(g_apu_ram_ptr + ca + s_trace_lists[li].head + 4);
        int fl_ok = flink == head || (flink ^ 0x80000000u) == head ||
                    snd_ptr_sane(flink);
        int bl_ok = blink == head || (blink ^ 0x80000000u) == head ||
                    snd_ptr_sane(blink);
        if (!fl_ok || !bl_ok)
            return 0;
    }
    return 1;
}

static void trace_snapshot(uint32_t ctx, struct trace_snap *sn)
{
    memset(sn, 0, sizeof(*sn));
    uint32_t ca = ctx & 0x03FFFFFFu;
    for (int li = 0; li < 4; li++) {
        uint32_t head = ctx + s_trace_lists[li].head;
        uint32_t node = *(uint32_t *)(g_apu_ram_ptr + ca + s_trace_lists[li].head);
        uint32_t prev = head;
        int count = 0;
        while (node != head && count < 64) {
            if ((node ^ 0x80000000u) == head) { sn->alias_end++; break; }
            if (!snd_ptr_sane(node) || node < s_trace_lists[li].node) {
                sn->bad++; sn->list_bad[li] = 1;
                sn->bad_node = node; sn->bad_prev = prev;
                break;
            }
            uint32_t objv = node - s_trace_lists[li].node;
            uint32_t oa = objv & 0x03FFFFFFu;
            if (sn->n < TRACE_MAX_MEMBERS) {
                struct trace_member *m = &sn->m[sn->n++];
                m->voice = objv; m->list = li;
                m->cls = g_apu_ram_ptr[oa + 0x65];
                m->nhw = g_apu_ram_ptr[oa + 0x64];
                m->word = *(uint16_t *)(g_apu_ram_ptr + oa + 0x12);
                m->slots = *(uint32_t *)(g_apu_ram_ptr + oa + 0x68);
                m->s3_lo = m->s3_win = -1;
                if (snd_ptr_sane(m->slots)) {
                    uint32_t sa = m->slots & 0x03FFFFFFu;
                    m->s3_lo = g_apu_ram_ptr[sa + 0x3F];
                    m->s3_win = g_apu_ram_ptr[0x80000000u + sa + 0x3F];
                }
            }
            prev = node;
            node = *(uint32_t *)(g_apu_ram_ptr + (node & 0x03FFFFFFu));
            count++;
        }
        sn->list_n[li] = count;
    }
}

static const struct trace_member *trace_find(const struct trace_snap *sn,
                                             uint32_t voice)
{
    for (int i = 0; i < sn->n; i++)
        if (sn->m[i].voice == voice)
            return &sn->m[i];
    return NULL;
}

/* Mecanismo v13 (switch): slot3=1 nos membros das listas, armado. */
static void idx3_list_post_maybe(const char *why)
{
    if (s_list_post_switch < 0) {
        const char *e = getenv("RECOMP_APU_IDX3_LIST_POST");
        s_list_post_switch = !(e && *e == '0');
        fprintf(stderr, "  [VOICE] idx3 list-post switch=%d "
                        "(RECOMP_APU_IDX3_LIST_POST=%s, v13 default on)\n",
                s_list_post_switch, e ? e : "(unset)");
        fflush(stderr);
    }
    if (!s_list_post_switch || !s_idx3_armed || !g_apu_ram_ptr)
        return;
    uint32_t ctx = s_trace_ctx;
    if (!trace_ctx_valid(ctx))
        return;
    uint64_t now = loop_now_ms();
    if (now - s_list_post_last_ms < 500)
        return;
    s_list_post_last_ms = now;
    struct trace_snap sn;
    trace_snapshot(ctx, &sn);
    int posted = 0;
    for (int i = 0; i < sn.n; i++) {
        const struct trace_member *m = &sn.m[i];
        if (!snd_ptr_sane(m->slots))
            continue;
        if (m->s3_lo == 1 && m->s3_win == 1)
            continue;
        uint32_t sa = m->slots & 0x03FFFFFFu;
        g_apu_ram_ptr[sa + 0x3E] = 1;
        g_apu_ram_ptr[sa + 0x3F] = 1;
        g_apu_ram_ptr[0x80000000u + sa + 0x3E] = 1;
        g_apu_ram_ptr[0x80000000u + sa + 0x3F] = 1;
        posted++;
    }
    idle_retire_maybe(why);
    s_trace_list_posts += posted;
    s_trace_list_post_calls++;
    s_idx3_ever_posted = 1;
    if (s_trace_list_post_calls <= 8 || posted > 0)
        fprintf(stderr, "  [VOICE] idx3 list-post why=%s ctx=0x%08X "
                        "members=%d posted=%d bad=%d total_posts=%llu\n",
                why, ctx, sn.n, posted, sn.bad, s_trace_list_posts);
    fflush(stderr);
}


/* ============================================================
 * Diag v14 (logs-compartilhar): o que limpa o bit 0x8000.
 *
 * Veredito v13: LIST_POST consumiu no teardown (word 0x030B->0x8101,
 * s3_consumed=1) mas PLAYING nao limpa: (word&0x8001)==0x8001.
 * Disasm da secao DSOUND (XBE, objdump):
 * - done sub_002F0CEC: se (word&3)==3, ctx84++, word&=0x3111,
 *   word+2&=0xFD7F; se cls(voice+0x65)<3, word|=0x8000 (helper
 *   2F11D1) e para as HW voices via MMIO 0xFE820xxx. Senao, se
 *   !(word&0x8000) chama vtable+0x20. Repostar slot3 apos o consumo
 *   e inutil: word&3 vira 1, cai no ramo else e o 0x8000 barra.
 * - retire sub_002EFF93: unlink voice+0x4C, cls=0xFF; se
 *   word&0x8000, word&=0x7FFF e RETORNA (sem slot/DPC). Senao
 *   escreve slots+0x3F=1, enfileira ctx+0x4A0, ctx+0x4B8|=0x40 e
 *   agenda o DPC. E o UNICO lugar da secao com imm 0x7FFF: so o
 *   retire limpa o 0x8000.
 * - EEA7F(ctx,hw) -> retire, condicoes: hw<0x100, ctx+0x84==0
 *   (done/DPC incrementam ctx84: barrado durante eles), bit ativo
 *   da tabela guest de vozes ([global]+hw*0x80+4 & 0x800000)==0,
 *   voice=ctx+0x88+hw*4, hw == ultimo id (voice+0xA+nhw*2), no
 *   voice+0x4C linkado (flink != proprio endereco).
 * Boot v11 limpou (0x0101) porque o retire rodou ANTES do done:
 * cls=0xFF>=3, done nao seta 0x8000. No teardown o LIST_POST
 * escreveu slot3 sem retire: cls=0<3, done seta 0x8000 e espera o
 * retire -- que nunca vem, porque o trap idle (SE2FE_IDLE_VOICE)
 * so e apresentado p/ vozes ainda nas listas HW do vp_frame; a voz
 * parada pelo done sai da lista e ninguem apresenta o evento. No
 * HW real parar a voz gera o idle.
 *
 * Mecanismo v14 (switch RECOMP_APU_IDLE_RETIRE, default on, =0
 * desliga; generico, sem enderecos do titulo): apos o primeiro arm
 * do spin, membro das listas com (word&0x8001)==0x8001 e nhw>0
 * recebe o trap idle do seu ultimo HW (o unico que o EEA7F aceita),
 * dosado a 500 ms, um por ciclo, respeitando trap pendente
 * (FECTL) e o gate FETFORCE1 (dentro de fe_method). Log [RETIRE]
 * limitado com as pre-condicoes do EEA7F legiveis genericamente
 * (ctx84, mapa, no linkado, gate) e o resultado no ciclo seguinte
 * (word/cls depois). Contadores no [TRACE]. Se apresentar e nao
 * limpar, o elo e o bit da tabela guest ou o roteamento ISR/FEV
 * ([ISR] fev_acks discrimina).
 * ============================================================ */
static int s_idle_retire_switch = -1;
static uint64_t s_idle_retire_last_ms;
static volatile unsigned long long s_retire_presented, s_retire_cleared;
static volatile unsigned long long s_retire_still, s_retire_blocked;
static unsigned long long s_retire_log_left = 16;
static uint32_t s_retire_pending_voice;
static int s_retire_pending_word, s_retire_pending_hw;

static void idle_retire_maybe(const char *why)
{
    if (s_idle_retire_switch < 0) {
        const char *e = getenv("RECOMP_APU_IDLE_RETIRE");
        s_idle_retire_switch = !(e && *e == '0');
        fprintf(stderr, "  [RETIRE] idle-retire switch=%d "
                        "(RECOMP_APU_IDLE_RETIRE=%s, v14 default on)\n",
                s_idle_retire_switch, e ? e : "(unset)");
        fflush(stderr);
    }
    MCPXAPUState *d = s_loop_d;
    if (!s_idle_retire_switch || !d || !g_apu_ram_ptr)
        return;
    if (!s_idx3_armed && s_idx3_arm_count == 0)
        return; /* boot/menu intocados ate o primeiro spin */
    uint32_t ctx = s_trace_ctx;
    if (!trace_ctx_valid(ctx))
        return;
    uint64_t now = loop_now_ms();
    if (now - s_idle_retire_last_ms < 500)
        return;
    s_idle_retire_last_ms = now;
    uint32_t ca = ctx & 0x03FFFFFFu;
    /* Resultado da apresentacao anterior. */
    if (s_retire_pending_voice) {
        uint32_t va = s_retire_pending_voice & 0x03FFFFFFu;
        int w = *(uint16_t *)(g_apu_ram_ptr + va + 0x12);
        int cls = g_apu_ram_ptr[va + 0x65];
        if (!(w & 0x8000))
            s_retire_cleared++;
        else
            s_retire_still++;
        if (s_retire_log_left > 0) {
            s_retire_log_left--;
            fprintf(stderr, "  [RETIRE] result voice=0x%08X hw=%d "
                            "word %04X->%04X cls=%d %s presented=%llu "
                            "cleared=%llu still=%llu blocked=%llu\n",
                    s_retire_pending_voice, s_retire_pending_hw,
                    s_retire_pending_word, w, cls,
                    (w & 0x8000) ? "STILL-8000" : "CLEARED",
                    s_retire_presented, s_retire_cleared,
                    s_retire_still, s_retire_blocked);
            fflush(stderr);
        }
        s_retire_pending_voice = 0;
    }
    struct trace_snap sn;
    trace_snapshot(ctx, &sn);
    for (int i = 0; i < sn.n; i++) {
        const struct trace_member *m = &sn.m[i];
        if ((m->word & 0x8001) != 0x8001 || m->nhw <= 0 || m->cls >= 3)
            continue;
        uint32_t va = m->voice & 0x03FFFFFFu;
        int last_hw = *(uint16_t *)(g_apu_ram_ptr + va + m->nhw * 2 + 0xA);
        uint32_t ctx84 = *(uint32_t *)(g_apu_ram_ptr + ca + 0x84);
        uint32_t map = last_hw < 0x100 ?
            *(uint32_t *)(g_apu_ram_ptr + ca + 0x88 + last_hw * 4) : 0;
        uint32_t flink = *(uint32_t *)(g_apu_ram_ptr + va + 0x4C);
        int linked = flink != m->voice + 0x4C;
        int gate = !!(d->regs[NV_PAPU_FETFORCE1] &
                      NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE);
        int trapped = (d->regs[NV_PAPU_FECTL] &
                       NV_PAPU_FECTL_FEMETHMODE) ==
                      NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
        if (last_hw >= MCPX_HW_MAX_VOICES || trapped || !gate) {
            s_retire_blocked++;
            if (s_retire_log_left > 0) {
                s_retire_log_left--;
                fprintf(stderr, "  [RETIRE] blocked why=%s voice=0x%08X "
                                "cls=%d word=%04X nhw=%d last_hw=%d "
                                "ctx84=%u map_ok=%d linked=%d gate=%d "
                                "trapped=%d blocked=%llu\n",
                        why, m->voice, m->cls, m->word, m->nhw, last_hw,
                        ctx84, map == m->voice, linked, gate, trapped,
                        s_retire_blocked);
                fflush(stderr);
            }
            return;
        }
        fe_method(d, SE2FE_IDLE_VOICE, (uint32_t)last_hw);
        s_retire_presented++;
        s_retire_pending_voice = m->voice;
        s_retire_pending_word = m->word;
        s_retire_pending_hw = last_hw;
        if (s_retire_log_left > 0) {
            s_retire_log_left--;
            fprintf(stderr, "  [RETIRE] present why=%s voice=0x%08X "
                            "cls=%d word=%04X nhw=%d last_hw=%d ctx84=%u "
                            "map_ok=%d linked=%d gate=%d presented=%llu\n",
                    why, m->voice, m->cls, m->word, m->nhw, last_hw,
                    ctx84, map == m->voice, linked, gate,
                    s_retire_presented);
            fflush(stderr);
        }
        return; /* um trap por ciclo: FEDECPARAM nao sobrescreve */
    }
}

/* Hooks do executor de DPC (kernel_bridge.c, weak). Generico: qualquer
 * DPC cujo contexto valide como ctx DSOUND; orcamentos anti-flood. */
void mcpx_apu_dpc_trace_begin(uint32_t routine, uint32_t context)
{
    s_trace_pre_valid = 0;
    if (!g_apu_ram_ptr)
        return;
    s_trace_dpc_total++;
    if (!trace_ctx_valid(context))
        return;
    s_trace_ctx = context;
    int armed = s_idx3_armed;
    if (!armed && s_trace_ref_left == 0)
        return;
    if (armed && s_trace_armed_budget == 0)
        return;
    trace_snapshot(context, &s_trace_pre);
    s_trace_pre_routine = routine;
    s_trace_pre_armed = armed;
    s_trace_pre_valid = 1;
}

void mcpx_apu_dpc_trace_end(uint32_t routine, uint32_t context)
{
    if (!s_trace_pre_valid || routine != s_trace_pre_routine)
        return;
    s_trace_pre_valid = 0;
    struct trace_snap post;
    trace_snapshot(context, &post);
    if (s_trace_pre_armed) {
        if (s_trace_armed_budget > 0)
            s_trace_armed_budget--;
    } else if (s_trace_ref_left > 0) {
        s_trace_ref_left--;
    }
    s_trace_dpc_traced++;
    s_trace_bad += post.bad;
    s_trace_alias += post.alias_end;
    fprintf(stderr, "  [DONE] %s routine=0x%08X ctx=0x%08X "
                    "L488 n=%d%s L490 n=%d%s L498 n=%d%s L4A0 n=%d%s",
            s_trace_pre_armed ? "armed" : "boot-ref", routine, context,
            s_trace_pre.list_n[0], s_trace_pre.list_bad[0] ? " BAD" : "",
            s_trace_pre.list_n[1], s_trace_pre.list_bad[1] ? " BAD" : "",
            s_trace_pre.list_n[2], s_trace_pre.list_bad[2] ? " BAD" : "",
            s_trace_pre.list_n[3], s_trace_pre.list_bad[3] ? " BAD" : "");
    if (s_trace_pre.bad)
        fprintf(stderr, " bad_node=0x%08X bad_prev=0x%08X",
                s_trace_pre.bad_node, s_trace_pre.bad_prev);
    for (int i = 0; i < s_trace_pre.n && i < 10; i++) {
        const struct trace_member *a = &s_trace_pre.m[i];
        const struct trace_member *b = trace_find(&post, a->voice);
        s_trace_members++;
        s_trace_cls_hist[a->cls < 4 ? a->cls : 4]++;
        if (a->s3_win == 1 || a->s3_lo == 1)
            s_trace_s3_eq1++;
        fprintf(stderr, " | L%X %08X cls=%d nhw=%d w=%04X s3=%d/%d",
                s_trace_lists[a->list].head, a->voice, a->cls, a->nhw,
                a->word, a->s3_lo, a->s3_win);
        if (!b) {
            fprintf(stderr, " ->GONE");
        } else if (b->word != a->word || b->cls != a->cls ||
                   b->s3_lo != a->s3_lo || b->s3_win != a->s3_win) {
            fprintf(stderr, " ->cls=%d w=%04X s3=%d/%d",
                    b->cls, b->word, b->s3_lo, b->s3_win);
            if (b->word != a->word)
                s_trace_word_changed++;
            if ((a->s3_win == 1 && b->s3_win == 0x80) ||
                (a->s3_lo == 1 && b->s3_lo == 0x80))
                s_trace_s3_consumed++;
        } else {
            fprintf(stderr, " ->same");
        }
    }
    fprintf(stderr, " post_n=%d post_bad=%d\n", post.n, post.bad);
    fflush(stderr);
    /* Post logo apos o DPC: se o metodo acabou de ignorar s3 != 1,
     * o proximo DPC encontra o slot escrito (dosagem interna). */
    if (s_idx3_armed)
        idx3_list_post_maybe("dpc-end");
}

void mcpx_apu_snd_state_log(void)
{
    MCPXAPUState *d = s_loop_d;
    if (!d || !g_apu_ram_ptr)
        return;
    int any = 0;
    for (uint32_t v = 0; v < MCPX_HW_MAX_VOICES; v++)
        any |= s_loop_seen[v];
    if (!any)
        return;
    /* Diag v10: chain corrected by disasm of the DSOUND section.
     * MEM32(0x5239B8) is an INTERIOR pointer (buffer base+0x1C, as
     * CreateSoundBuffer returns it; every buffer thunk subtracts 0x1C).
     * So MEM32(obj) is a heap sub-object pointer -- the v8/v9 "vtable in
     * heap" -- and voice is MEM32(base+0x20) = MEM32(obj+4), not
     * obj+0x20 (outside the 0x24 allocation). Identity checks:
     * MEM32(base)==0x33CDDC (buffer vtable), MEM32(voice)==0x33CE5C
     * (voice vtable). word=MEM16(voice+0x12) is the exact GetStatus
     * word (sub_002F15BD). Also sampled: voice class/list byte +0x65
     * (0xFF=free, >=3 lets PLAYING clear in the done handler), HW voice
     * count +0x64, the notifier slot array MEM32(voice+0x68) and its
     * slot-3 status byte at +0x3F -- the byte vtable+0x18 (0x2F16DE)
     * actually reads (==1) and acks (writes 0x80) -- on both pages, to
     * compare against the FENADDR slot this runtime writes; and the
     * DSOUND ctx pending words +0x4B8/+0x4C0 the ISR/DPC merge. */
    uint32_t obj = *(uint32_t *)(g_apu_ram_ptr + 0x5239B8);
    uint32_t base = 0, vt = 0, voice = 0, vvt = 0, ctx = 0, slots = 0;
    int word = -1, word_win = -1, slotb = -1, slotb_win = -1;
    int cls = -1, nhw = -1;
    uint32_t pend_b8 = 0, pend_c0 = 0;
    if (snd_ptr_sane(obj) && obj >= 0x1001C) {
        uint32_t a = (obj - 0x1C) & 0x03FFFFFFu;
        base = obj - 0x1C;
        vt = *(uint32_t *)(g_apu_ram_ptr + a);
        voice = *(uint32_t *)(g_apu_ram_ptr + a + 0x20);
        if (snd_ptr_sane(voice)) {
            uint32_t va = voice & 0x03FFFFFFu;
            vvt = *(uint32_t *)(g_apu_ram_ptr + va);
            word = *(uint16_t *)(g_apu_ram_ptr + va + 0x12);
            word_win = *(uint16_t *)(g_apu_ram_ptr + 0x80000000u + va + 0x12);
            cls = g_apu_ram_ptr[va + 0x65];
            nhw = g_apu_ram_ptr[va + 0x64];
            ctx = *(uint32_t *)(g_apu_ram_ptr + va + 8);
            slots = *(uint32_t *)(g_apu_ram_ptr + va + 0x68);
            if (snd_ptr_sane(slots)) {
                uint32_t sa = slots & 0x03FFFFFFu;
                slotb = g_apu_ram_ptr[sa + 0x3F];
                slotb_win = g_apu_ram_ptr[0x80000000u + sa + 0x3F];
            }
            if (snd_ptr_sane(ctx)) {
                uint32_t ca = ctx & 0x03FFFFFFu;
                pend_b8 = *(uint32_t *)(g_apu_ram_ptr + ca + 0x4B8);
                pend_c0 = *(uint32_t *)(g_apu_ram_ptr + ca + 0x4C0);
            }
        } else {
            voice = 0;
        }
    }
    fprintf(stderr,
            "  [SND] ists=0x%02X fen=0x%08X coalesced=%llu dual=%d moh_obj=0x%08X base=0x%08X vt=0x%08X voice=0x%08X vvt=0x%08X word=0x%04X word_win=0x%04X cls=%d nhw=%d slots=0x%08X slotb=%d slotb_win=%d ctx=0x%08X pend_b8=0x%X pend_c0=0x%X idx3_armed=%d idx3_od_posts=%llu idx3_arms=%llu",
            (unsigned)(d->regs[NV_PAPU_ISTS] & 0xFF),
            (unsigned)d->regs[NV_PAPU_FENADDR],
            s_loop_coalesced_total, s_loop_dual, obj, base, vt, voice, vvt,
            word & 0xFFFF, word_win & 0xFFFF, cls, nhw, slots, slotb,
            slotb_win, ctx, pend_b8, pend_c0, s_idx3_armed,
            s_idx3_od_posts, s_idx3_arm_count);
    int shown = 0;
    for (uint32_t v = 0; v < MCPX_HW_MAX_VOICES && shown < 8; v++) {
        if (!s_loop_seen[v])
            continue;
        shown++;
        uint32_t a = (uint32_t)loop_slot_base(d, v) & 0x03FFFFFFu;
        const uint8_t *lo = g_apu_ram_ptr + a;
        const uint8_t *win = g_apu_ram_ptr + 0x80000000u + a;
        hwaddr vs = d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE;
        uint32_t a3 = (uint32_t)loop_slot_base_idx(d, v, 3) & 0x03FFFFFFu;
        fprintf(stderr,
                " | v%u slot_lo=%u/%u slot_win=%u/%u s3_lo=%u s3_win=%u par=0x%08X fmt=0x%08X wraps=%u posts=%llu cons_lo=%llu cons_win=%llu cons3_lo=%llu cons3_win=%llu still=%llu",
                v, lo[14], lo[15], win[14], win[15],
                (g_apu_ram_ptr + a3)[15],
                (g_apu_ram_ptr + 0x80000000u + a3)[15],
                (unsigned)ldl_le_phys(address_space_memory,
                                      vs + NV_PAVS_VOICE_PAR_STATE),
                (unsigned)ldl_le_phys(address_space_memory,
                                      vs + NV_PAVS_VOICE_CFG_FMT),
                s_loop_wraps[v], s_loop_posts[v], s_loop_consumed_lo[v],
                s_loop_consumed_win[v], s_loop_consumed3_lo[v],
                s_loop_consumed3_win[v], s_loop_still_valid[v]);
        fprintf(stderr, " idle=%llu trapped=%llu",
                s_idle_seen[v], s_idle_trapped[v]);
    }
    fprintf(stderr, " fetforce1=0x%X fectl=0x%X decmeth=0x%X decparam=0x%X",
            (unsigned)d->regs[NV_PAPU_FETFORCE1],
            (unsigned)d->regs[NV_PAPU_FECTL],
            (unsigned)d->regs[NV_PAPU_FEDECMETH],
            (unsigned)d->regs[NV_PAPU_FEDECPARAM]);
    fputc('\n', stderr);
    /* Diag v11: pertinence to the DPC-walked lists. Disasm sub_002EE885:
     * three LIST_ENTRY heads at ctx+0x488/0x490/0x498, node at voice+0x4C
     * (this = node-0x4C, vtable+0x18 per member); fourth head ctx+0x4A0,
     * node at voice+0x54, popped via RemoveEntryList (sub_002EBD40).
     * Walk each list (cap 64, sanity-checked) and report count, first
     * members (voice/cls/word) and whether the teardown voice belongs.
     * Members are exactly the buffers the DPC calls vtable+0x18 on, so
     * this is the per-buffer trace, sampled at heartbeat cadence. */
    if (snd_ptr_sane(ctx) && snd_ptr_sane(voice)) {
        static const struct { uint32_t head, node; } lists[4] = {
            { 0x488, 0x4C }, { 0x490, 0x4C },
            { 0x498, 0x4C }, { 0x4A0, 0x54 },
        };
        uint32_t ca = ctx & 0x03FFFFFFu;
        uint32_t va = voice & 0x03FFFFFFu;
        fprintf(stderr, "  [LIST] teardown_voice=0x%08X ctx84=%u last_hw=%u hw_ids=",
                voice, *(uint32_t *)(g_apu_ram_ptr + ca + 0x84),
                nhw > 0 ? *(uint16_t *)(g_apu_ram_ptr + va + nhw * 2 + 0xA) : 0);
        for (int i = 0; i < nhw && i < 8; i++) {
            uint16_t hw = *(uint16_t *)(g_apu_ram_ptr + va + 0xC + 2 * i);
            fprintf(stderr, "%s%u(map=%08X)", i ? "," : "", hw,
                    hw < 0x100 ? *(uint32_t *)(g_apu_ram_ptr + ca + 0x88 + hw * 4) : 0);
        }
        for (int li = 0; li < 4; li++) {
            uint32_t head = ctx + lists[li].head;
            uint32_t node = *(uint32_t *)(g_apu_ram_ptr + ca + lists[li].head);
            int count = 0, shown_m = 0, member = 0, bad = 0, alias = 0;
            uint32_t bad_node = 0, prev_node = head;
            fprintf(stderr, " | L%X:", lists[li].head);
            while (node != head && count < 64) {
                if ((node ^ 0x80000000u) == head) { alias = 1; break; }
                if (!snd_ptr_sane(node) || node < lists[li].node) {
                    bad = 1; bad_node = node; break;
                }
                uint32_t objv = node - lists[li].node;
                uint32_t oa = objv & 0x03FFFFFFu;
                if (objv == voice)
                    member = 1;
                if (shown_m < 6) {
                    fprintf(stderr, " %08X/c%d/w%04X", objv,
                            g_apu_ram_ptr[oa + 0x65],
                            *(uint16_t *)(g_apu_ram_ptr + oa + 0x12));
                    shown_m++;
                }
                prev_node = node;
                node = *(uint32_t *)(g_apu_ram_ptr + (node & 0x03FFFFFFu));
                count++;
            }
            fprintf(stderr, " n=%d%s teardown_in=%d", count,
                    bad ? " BAD" : alias ? " ALIAS-END" :
                    (count == 64 ? " CAP" : ""), member);
            if (bad) {
                uint32_t pa = prev_node & 0x03FFFFFFu;
                fprintf(stderr,
                        " bad_node=0x%08X prev=0x%08X prev_flink_lo=0x%08X "
                        "prev_flink_win=0x%08X prev_blink_lo=0x%08X "
                        "prev_blink_win=0x%08X head=0x%08X",
                        bad_node, prev_node,
                        *(uint32_t *)(g_apu_ram_ptr + pa),
                        *(uint32_t *)(g_apu_ram_ptr + 0x80000000u + pa),
                        *(uint32_t *)(g_apu_ram_ptr + pa + 4),
                        *(uint32_t *)(g_apu_ram_ptr + 0x80000000u + pa + 4),
                        head);
            }
        }
        fputc('\n', stderr);
    }
    /* Diag v10: ISR/ISTS counters (apu_core.c) + DPC queue/exec trace
     * (kernel_bridge.c, weak so executor tests link without it). This is
     * what separates "DPC never queued" from "queued, never executed"
     * from "executed, slot never consumed". */
    {
        extern void mcpx_apu_diag_counters(unsigned long long *,
                                           unsigned long long *,
                                           unsigned long long *,
                                           unsigned long long *,
                                           unsigned long long *,
                                           unsigned long long *,
                                           unsigned long long *,
                                           uint32_t *);
        extern void xbox_dpc_trace_log(void) __attribute__((weak));
        unsigned long long isr, claimed, declined, acks, fev, posted, held;
        uint32_t routine;
        mcpx_apu_diag_counters(&isr, &claimed, &declined, &acks, &fev,
                               &posted, &held, &routine);
        fprintf(stderr,
                "  [ISR] routine=0x%08X calls=%llu claimed=%llu declined=%llu ists_acks=%llu fev_acks=%llu irq_posted=%llu irq_held=%llu\n",
                routine, isr, claimed, declined, acks, fev, posted, held);
        if (xbox_dpc_trace_log)
            xbox_dpc_trace_log();
    }
    fprintf(stderr,
            "  [TRACE] dpc_total=%llu traced=%llu ref_left=%llu "
            "armed_budget=%llu members=%llu cls_hist=%llu,%llu,%llu,%llu,%llu "
            "s3_eq1=%llu s3_consumed=%llu word_changed=%llu bad=%llu "
            "alias=%llu list_post_calls=%llu list_posts=%llu ctx=0x%08X "
            "retire_presented=%llu retire_cleared=%llu retire_still=%llu "
            "retire_blocked=%llu\n",
            s_trace_dpc_total, s_trace_dpc_traced, s_trace_ref_left,
            s_trace_armed_budget, s_trace_members,
            s_trace_cls_hist[0], s_trace_cls_hist[1], s_trace_cls_hist[2],
            s_trace_cls_hist[3], s_trace_cls_hist[4], s_trace_s3_eq1,
            s_trace_s3_consumed, s_trace_word_changed, s_trace_bad,
            s_trace_alias, s_trace_list_post_calls, s_trace_list_posts,
            s_trace_ctx, s_retire_presented, s_retire_cleared,
            s_retire_still, s_retire_blocked);
    fflush(stderr);
    if (s_idx3_armed)
        idx3_list_post_maybe("heartbeat");
    idle_retire_maybe("heartbeat");
    /* Diag v15: state-based generic arm. A title stuck WITHOUT a CS
     * storm (waiting, not polling) never trips the detector, yet the
     * stuck DSOUND state is directly observable: a list member with
     * (word&0x8001)==0x8001, cls<3, nhw>0 persisting across two
     * consecutive heartbeats (~20 s) is the v13/v14 teardown state,
     * not a transient stop. Arm the same proven mechanisms from the
     * state itself; cs=caller=0 marks src=stuck-state in the ARMED
     * line. RECOMP_APU_STATE_ARM=0 disables. */
    {
        static int state_arm = -1;
        static uint32_t stuck_voice;
        static int stuck_beats;
        if (state_arm < 0) {
            const char *e = getenv("RECOMP_APU_STATE_ARM");
            state_arm = !(e && *e == '0');
            fprintf(stderr, "  [VOICE] state-arm switch=%d "
                            "(RECOMP_APU_STATE_ARM=%s, v15 default on)\n",
                    state_arm, e ? e : "(unset)");
            fflush(stderr);
        }
        if (state_arm && !s_idx3_armed && trace_ctx_valid(s_trace_ctx)) {
            struct trace_snap sn;
            uint32_t found = 0;
            trace_snapshot(s_trace_ctx, &sn);
            for (int i = 0; i < sn.n; i++) {
                const struct trace_member *m = &sn.m[i];
                if ((m->word & 0x8001) == 0x8001 && m->cls < 3 &&
                    m->nhw > 0) { found = m->voice; break; }
            }
            if (found && found == stuck_voice)
                stuck_beats++;
            else {
                stuck_voice = found;
                stuck_beats = found ? 1 : 0;
            }
            if (stuck_beats >= 2) {
                stuck_beats = 0;
                mcpx_apu_idx3_arm_ondemand(0, 0);
            }
        }
    }
}

/* ============================================================
 * Filter helpers
 * ============================================================ */

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    d->vp.filters[v].gain_valid = false;     /* a new voice starts at its level */
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    if (d->vp.filters[v].resampler) {
        src_reset(d->vp.filters[v].resampler);
    }
    d->vp.filters[v].rs_have = 0;
    d->vp.filters[v].rs_pos = 0.0f;
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);
    return m || mcpx_apu_debug_is_muted(v);
}

/* ============================================================
 * Utility functions
 * ============================================================ */

static float clampf(float v, float mn, float mx)
{
    if (v < mn) return mn;
    if (v > mx) return mx;
    return v;
}

static float attenuate(uint16_t vol)
{
    vol &= 0xFFF;
    return (vol == 0xFFF) ? 0.0f : powf(10.0f, vol / (64.0f * -20.0f));
}

/* ============================================================
 * Voice register accessors (read/write voice struct in RAM)
 * ============================================================ */

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    return (ldl_le_phys(address_space_memory, voice + offset) & mask) >>
           ctz32(mask);
}

static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    uint32_t v = ldl_le_phys(address_space_memory, voice + offset) & ~mask;
    stl_le_phys(address_space_memory, voice + offset,
                v | ((val << ctz32(mask)) & mask));
}

/* ============================================================
 * Voice off / lock
 * ============================================================ */

static void voice_off(MCPXAPUState *d, uint16_t v)
{
    VOICE_WATCH("off v=%u", v);
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (stream) {
        assert(v < MCPX_HW_MAX_VOICES);
        assert(d->vp.ssl[v].ssl_index <= 1);
        notifier += d->vp.ssl[v].ssl_index;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

/* Per voice, as in xemu. A title's VOICE_LOCK arrives on its own thread while
 * the frame thread holds d->lock across every voice of a frame, so taking
 * d->lock here made each lock wait out the whole frame. The title only has to
 * wait while the voice processor is working on the voice it locks. */
static void voice_spin_lock(MCPXAPUState *d, uint16_t v)
{
    while (InterlockedCompareExchange(&d->vp.voice_spin[v], 1, 0))
        SwitchToThread();
}

static void voice_spin_unlock(MCPXAPUState *d, uint16_t v)
{
    InterlockedExchange(&d->vp.voice_spin[v], 0);
}

static void voice_lock(MCPXAPUState *d, uint16_t v, bool lock)
{
    assert(v < MCPX_HW_MAX_VOICES);
    voice_spin_lock(d, v);
    d->vp.voice_locked[v] = lock;
    voice_spin_unlock(d, v);
    qemu_cond_signal(&d->cond);
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    return d->vp.voice_locked[v] != 0;
}

/* ============================================================
 * HRIR coefficient setter
 * ============================================================ */

static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               int8_t value)
{
    int entry = d->vp.hrtf.current_entry;
    d->vp.hrtf.entries[entry].hrir[channel][coeff_idx] = int8_to_float(value);
}

/* ============================================================
 * Front-End method dispatch
 * ============================================================ */

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;

    d->regs[NV_PAPU_FEDECMETH] = method;
    d->regs[NV_PAPU_FEDECPARAM] = argument;
    unsigned int selected_handle, list;

    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK:
        if (d->regs[NV_PAPU_FECV] >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("VOICE_LOCK on voice %u: no such voice; ignored",
                         d->regs[NV_PAPU_FECV]);
            break;
        }
        voice_lock(d, (uint16_t)d->regs[NV_PAPU_FECV], argument & 1);
        break;

    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = argument;
        break;

    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        if (selected_handle >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("VOICE_ON of voice %u: no such voice; ignored", selected_handle);
            break;
        }
        if (GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST) ==
                NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT &&
            GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE) >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("VOICE_ON of voice %u after antecedent voice %u: no such voice; ignored",
                         selected_handle, GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE));
            break;
        }

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           d->regs[top_reg]);
            d->regs[top_reg] = selected_handle;
        } else {
            unsigned int antecedent_voice =
                GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);

            uint32_t next_handle = voice_get_mask(
                d, (uint16_t)antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, (uint16_t)antecedent_voice,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0;
        d->vp.ssl[selected_handle].ssl_index = 0;

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }

        voice_reset_filters(d, (uint16_t)selected_handle);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);
        VOICE_WATCH("on v=%u fmt=0x%08X ebo=%u list=%u", selected_handle,
                    (unsigned)voice_get_mask(d, (uint16_t)selected_handle,
                        NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF),
                    (unsigned)voice_get_mask(d, (uint16_t)selected_handle,
                        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO),
                    list);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        if (selected_handle >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("VOICE_RELEASE of voice %u: no such voice; ignored", selected_handle);
            break;
        }

        VOICE_WATCH("guest VOICE_RELEASE v=%u", selected_handle);
        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        uint16_t rr;
        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_OFF:
        if ((argument & NV1BA0_PIO_VOICE_OFF_HANDLE) >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("VOICE_OFF of voice %u: no such voice; ignored",
                         argument & NV1BA0_PIO_VOICE_OFF_HANDLE);
            break;
        }
        VOICE_WATCH("guest VOICE_OFF v=%u",
                    argument & NV1BA0_PIO_VOICE_OFF_HANDLE);
        voice_off(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_OFF_HANDLE));
        break;

    case NV1BA0_PIO_VOICE_PAUSE:
        VOICE_WATCH("guest VOICE_PAUSE v=%u action=%d",
                    argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE,
                    (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        voice_set_mask(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE),
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        break;

    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry =
            GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        break;

    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = argument;
        break;

    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_VBIN, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV0, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV1, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVF, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF, argument);
        break;

    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE);
        int current_voice = d->regs[NV_PAPU_FECV];
        voice_set_mask(d, (uint16_t)current_voice,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE, handle);
        if (current_voice < MCPX_HW_MAX_3D_VOICES &&
            handle != HRTF_NULL_HANDLE && handle >= HRTF_ENTRY_COUNT) {
            VP_GUEST_BAD("voice %d: HRTF entry %d is past the %d entries; filter left as it was",
                         current_voice, handle, HRTF_ENTRY_COUNT);
        } else if (current_voice < MCPX_HW_MAX_3D_VOICES &&
            handle != HRTF_NULL_HANDLE) {
            hrtf_filter_set_target_params(&d->vp.filters[current_voice].hrtf,
                                          d->vp.hrtf.entries[handle].hrir,
                                          d->vp.hrtf.entries[handle].itd);
        }
        break;
    }

    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.inbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.outbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        uint32_t current_voice = d->regs[NV_PAPU_FECV];
        if (current_voice >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("SET_VOICE_SSL on voice %u: no such voice; ignored", current_voice);
            break;
        }
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        uint32_t current_voice = d->regs[NV_PAPU_FECV];
        if (current_voice >= MCPX_HW_MAX_VOICES) {
            VP_GUEST_BAD("SET_VOICE_SSL on voice %u: no such voice; ignored", current_voice);
            break;
        }
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_SSL: {
        if ((argument & 0x3f) != 0 || argument >= (MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE)) {
            VP_GUEST_BAD("SET_CURRENT_SSL 0x%X: not a 64-byte aligned page under 0x%X; ignored",
                         argument, (unsigned)(MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE));
            break;
        }
        d->vp.ssl_base_page = argument;
        break;
    }

    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (uint8_t)((argument >> 0) & 0x1f);
        d->vp.hrtf_submix[1] = (uint8_t)((argument >> 8) & 0x1f);
        d->vp.hrtf_submix[2] = (uint8_t)((argument >> 16) & 0x1f);
        d->vp.hrtf_submix[3] = (uint8_t)((argument >> 24) & 0x1f);
        break;

    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = (uint8_t)(argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        break;

    case SE2FE_IDLE_VOICE:
        if (d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
            if (argument < MCPX_HW_MAX_VOICES)
                s_idle_trapped[argument]++;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FETRAPREASON;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
            /* Latched here, once per trap; update_irq no longer re-derives
             * it from FECTL (see there). */
            qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
            d->set_irq = true;
            apu_irq_stats.traps++;
        }
        break;

    default:
        /* Handle range-based cases that can't use case ranges in MSVC */
        if ((method >= NV1BA0_PIO_SET_HRIR && method <= NV1BA0_PIO_SET_HRIR_X) &&
            d->vp.hrtf.current_entry >= HRTF_ENTRY_COUNT) {
            VP_GUEST_BAD("SET_HRIR on HRTF entry %u: past the %d entries; ignored",
                         (unsigned)d->vp.hrtf.current_entry, HRTF_ENTRY_COUNT);
        } else if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
            slot = (method - NV1BA0_PIO_SET_HRIR) / 4;
            int8_t left0 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
            int8_t right0 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
            int8_t left1 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
            int8_t right1 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
            int coeff_idx = slot * 2;
            set_hrir_coeff_tar(d, 0, coeff_idx, left0);
            set_hrir_coeff_tar(d, 1, coeff_idx, right0);
            set_hrir_coeff_tar(d, 0, coeff_idx + 1, left1);
            set_hrir_coeff_tar(d, 1, coeff_idx + 1, right1);
        } else if (method == NV1BA0_PIO_SET_HRIR_X) {
            int8_t left30 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
            int8_t right30 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
            int16_t itd = (int16_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
            set_hrir_coeff_tar(d, 0, 30, left30);
            set_hrir_coeff_tar(d, 1, 30, right30);
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
        } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
                   method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
            if ((method & 0x3) != 0) {
                VP_GUEST_BAD("method 0x%X: not word aligned; ignored", method);
                break;
            }
            hwaddr addr = d->regs[NV_PAPU_VPSSLADDR]
                          + (d->vp.ssl_base_page * 8)
                          + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
            stl_le_phys(address_space_memory, addr, argument);
        } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
                   method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
            if ((method & 3) != 0) {
                VP_GUEST_BAD("method 0x%X: not word aligned; ignored", method);
                break;
            }
            slot = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
            d->vp.submix_headroom[slot] =
                (uint8_t)(argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        } else if ((method >= NV1BA0_PIO_SET_OUTBUF_BA &&
                    method < NV1BA0_PIO_SET_OUTBUF_BA + 32) ||
                   (method >= NV1BA0_PIO_SET_OUTBUF_LEN &&
                    method < NV1BA0_PIO_SET_OUTBUF_LEN + 32)) {
            /* Outbuf base/length - ignore for now */
        } else {
            /* Unknown method - silently ignore */
            DPRINTF("Unknown FE method: 0x%08X arg=0x%08X\n", method, argument);
        }
        break;
    }
}

/* ============================================================
 * VP MMIO read/write (exposed to apu_core.c)
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque; (void)size;

    switch (addr) {
    case NV1BA0_PIO_FREE:
        return 0x80; /* Always pretend queue is empty */
    default:
        break;
    }
    return 0;
}

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    /* Dispatch known methods through fe_method */
    fe_method(d, (uint32_t)addr, (uint32_t)val);
}

/* ============================================================
 * SGE data pointer resolution
 * ============================================================ */

static hwaddr get_data_ptr(hwaddr sge_base, unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address =
        ldl_le_phys(address_space_memory, sge_base + entry * 4 * 2);
    return prd_address + addr % TARGET_PAGE_SIZE;
}

/* Per-page caches for voice_get_samples: the SGE entry of the current linear
 * page, and the host pointer of the current physical page. A PCM sample used
 * to resolve its address two or three times (the SGE entry, then each
 * channel through mcpx_apu_phys, a heap page with a lock and a binary search
 * in xbox_PhysRamNamedAt); a frame of a voice stays on one or two pages. */
typedef struct VpSgeCache {
    uint32_t entry;           /* linear page, UINT32_MAX for none */
    uint32_t prd;             /* its physical page address */
} VpSgeCache;

typedef struct VpPageCache {
    uint32_t page;            /* physical page number, UINT32_MAX for none */
    uint8_t *host;            /* where its first byte is */
} VpPageCache;

static hwaddr vp_sge_ptr(VpSgeCache *c, hwaddr sge_base, uint32_t addr)
{
    uint32_t entry = addr / TARGET_PAGE_SIZE;
    if (entry != c->entry) {
        c->prd = ldl_le_phys(address_space_memory, sge_base + (hwaddr)entry * 4 * 2);
        c->entry = entry;
    }
    return (hwaddr)c->prd + addr % TARGET_PAGE_SIZE;
}

/* The host bytes of [addr, addr + size), size <= 4. mcpx_apu_phys maps each
 * case as base + address, so a page is linear when its first and last bytes
 * resolve 4095 apart (a page split between two cases, which only a boundary
 * not on a page could do, is resolved byte by byte as before). */
static const uint8_t *vp_phys(VpPageCache *c, hwaddr addr, unsigned size)
{
    uint32_t a = (uint32_t)addr, page = a / TARGET_PAGE_SIZE, off = a % TARGET_PAGE_SIZE;
    if (off + size > TARGET_PAGE_SIZE)
        return mcpx_apu_phys(addr);
    if (page != c->page) {
        hwaddr base = addr - off;
        uint8_t *first = mcpx_apu_phys(base);
        if (mcpx_apu_phys(base + TARGET_PAGE_SIZE - 1) != first + TARGET_PAGE_SIZE - 1) {
            c->page = UINT32_MAX;
            return mcpx_apu_phys(addr);
        }
        c->page = page;
        c->host = first;
    }
    return c->host + off;
}

/* ============================================================
 * Envelope processing
 * ============================================================ */

static float voice_step_envelope(MCPXAPUState *d, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    uint8_t cur = (uint8_t)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask);
    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        return 1.0f;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0x00);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 0.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t attack_rate =
            (uint16_t)voice_get_mask(d, v, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        float value;
        if (attack_rate == 0) {
            value = 255.0f;
        } else {
            if (count <= (uint32_t)(attack_rate * 16)) {
                value = (count * 0xFF) / (float)(attack_rate * 16);
            } else {
                value = 255.0f;
            }
        }
        voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        if (count == (uint32_t)(attack_rate * 16)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            count = hold_time * 16;
        } else {
            count++;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t decay_rate =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
            count = decay_rate * 16;
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 1.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t decay_rate =
            (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        float value;
        if (decay_rate == 0) {
            value = 0.0f;
        } else {
            value = 255.0f * powf(0.99988799f, (decay_rate * 16 - count) *
                                                   4096.0f / decay_rate);
        }
        if (value <= (sustain_level + 0.2f) || (value > 255.0f)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
            voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0x00);
        voice_set_mask(d, v, lvl_reg, lvl_mask, sustain_level);
        return sustain_level / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t release_rate = (uint16_t)voice_get_mask(d, v, rr_reg, rr_mask);
        if (release_rate == 0) count = 0;
        float value = 0;
        if (count == 0) {
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, ++cur);
        } else {
            float pos = clampf(1 - count / (release_rate * 16.0f), 0, 1);
            uint8_t lvl = (uint8_t)voice_get_mask(d, v, lvl_reg, lvl_mask);
            value = powf((float)M_E, -6.91f * pos) * lvl;
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT) {
            voice_off(d, v);
        }
        return 0.0f;

    default:
        fprintf(stderr, "[APU] Unknown envelope state 0x%x\n", cur);
        return 0.0f;
    }
}

/* ============================================================
 * Per-voice source statistics (RECOMP_APU_VOICE_TRACE, v34)
 *
 * What each voice fed the mixer over the last second: its format word, where
 * its data was read from and how that address resolved, the amplitude
 * envelope and the first two volumes/bins, plus the RMS and zero-crossing
 * rate of the fetched samples. The zero-crossing rate separates music
 * (~0.1-0.2) from white noise (~0.5) without a spectrum, so a voice that
 * reads garbage shows up by itself.
 *
 * RECOMP_APU_VOICE_DUMP=<voice> also writes that voice's fetched samples,
 * before gain, as raw s16 stereo 48 kHz to RECOMP_APU_VOICE_DUMP_FILE
 * (default voice_dump.raw in the working directory).
 * ============================================================ */

struct VpVoiceStat {
    uint32_t frames, zc;
    double   sq;
    float    last, ea, rate;
    uint32_t addr, fmt;
    uint16_t vol0, vol1;
    uint8_t  bin0, bin1;
    const char *cls;
};
static struct VpVoiceStat s_vstat[MCPX_HW_MAX_VOICES];
static int s_vstat_on = -1;
static int s_vdump_voice = -1;      /* -2: every voice, one file each */
static FILE *s_vdump;
static FILE *s_vdump_all[MCPX_HW_MAX_VOICES];
static uint8_t s_vdump_failed[MCPX_HW_MAX_VOICES]; /* open failed: no retry */
static char s_vdump_prefix[512];
static unsigned s_vstat_frames, s_vstat_secs;

static void vp_stat_init(void)
{
    const char *e;
    /* v34: the per-voice lines (VSTAT, voice pos) have their own switch.
     * RECOMP_APU_TRACE used to turn them on and the logs build forced it:
     * ~40 voices every 60 VP frames flooded the shared log (89k lines in
     * the v33 session) and pushed the init lines out. [APU] health/[AUD]
     * are always on and carry the aggregates. */
    s_vstat_on = apu_env_on("RECOMP_APU_VOICE_TRACE");
    e = getenv("RECOMP_APU_VOICE_DUMP");
    if (e && *e) {
        const char *path = getenv("RECOMP_APU_VOICE_DUMP_FILE");
        if (!strcmp(e, "all")) {
            /* RECOMP_APU_VOICE_DUMP=all: <file>.<voice>.raw for each voice
             * that renders anything (voice slots are not stable between
             * runs, so a sound cannot be picked by number in advance). */
            s_vdump_voice = -2;
            snprintf(s_vdump_prefix, sizeof(s_vdump_prefix), "%s",
                     path && *path ? path : "voice_dump");
            fprintf(stderr, "[APU] voice dump: every voice -> %s.<voice>.raw\n",
                    s_vdump_prefix);
            return;
        }
        s_vdump_voice = atoi(e);
        s_vdump = fopen(path && *path ? path : "voice_dump.raw", "wb");
        fprintf(stderr, "[APU] voice dump: voice %d -> %s\n", s_vdump_voice,
                s_vdump ? (path && *path ? path : "voice_dump.raw") : "(open failed)");
    }
}

static void vp_stat_samples(uint32_t v, const float samples[][2], int n,
                            hwaddr first_addr, uint32_t fmt)
{
    struct VpVoiceStat *s = &s_vstat[v];
    if (s_vstat_on < 0) vp_stat_init();
    if (!s_vstat_on && (int)v != s_vdump_voice && s_vdump_voice != -2) return;
    if (n <= 0) return;
    if (s->frames == 0) {
        s->addr = (uint32_t)first_addr;
        s->cls = mcpx_apu_phys_class(first_addr);
        s->fmt = fmt;
    }
    for (int i = 0; i < n; i++) {
        float x = samples[i][0];
        s->sq += (double)x * x;
        if ((x < 0) != (s->last < 0)) s->zc++;
        s->last = x;
    }
    s->frames += (uint32_t)n;
    if (s_vdump_voice == -2 && !s_vdump_all[v] && !s_vdump_failed[v]) {
        char name[600];
        snprintf(name, sizeof(name), "%s.%u.raw", s_vdump_prefix, (unsigned)v);
        s_vdump_all[v] = fopen(name, "wb");
        s_vdump_failed[v] = s_vdump_all[v] == NULL;
    }
    {
        FILE *df = s_vdump_voice == -2 ? s_vdump_all[v]
                 : (int)v == s_vdump_voice ? s_vdump : NULL;
        int16_t out[NUM_SAMPLES_PER_FRAME * 2];
        int m = n < NUM_SAMPLES_PER_FRAME ? n : NUM_SAMPLES_PER_FRAME;
        if (!df)
            return;
        for (int i = 0; i < m; i++) {
            for (int c = 0; c < 2; c++) {
                float x = samples[i][c] * 32767.0f;
                if (x > 32767.0f) x = 32767.0f;
                if (x < -32768.0f) x = -32768.0f;
                out[2 * i + c] = (int16_t)x;
            }
        }
        fwrite(out, sizeof(int16_t) * 2, (size_t)m, df);
    }
}

/* Stream dry time, always on (the [APU] health line, apu_core.c): a
 * persistent stream voice the VP finds with no segment left to play -- the
 * title has not refilled its list in time -- plays silence. Counted once per
 * VP frame (32 samples) and voice, with the voice's spells of consecutive
 * dry frames; the frame thread reads and clears the totals with
 * mcpx_apu_vp_dry_take. One compare and a few stores per dry voice and
 * frame, nothing on a voice that plays. */
static uint32_t s_dry_frame;                        /* VP frames run, from 1 */
static uint32_t s_dry_last[MCPX_HW_MAX_VOICES];     /* frame the voice was last dry */
static uint32_t s_dry_run[MCPX_HW_MAX_VOICES];      /* frames in its current spell */
static unsigned s_dry_frames, s_dry_spells, s_dry_max;

static void vp_dry_note(uint32_t v)
{
    uint32_t f = s_dry_frame + 1;                   /* this frame */

    if (s_dry_last[v] == f)                         /* fetched twice this frame */
        return;
    if (s_dry_last[v] == 0 || s_dry_last[v] != f - 1) {
        s_dry_run[v] = 0;
        s_dry_spells++;
    }
    s_dry_last[v] = f;
    s_dry_frames++;
    if (++s_dry_run[v] > s_dry_max)
        s_dry_max = s_dry_run[v];
}

void mcpx_apu_vp_dry_take(unsigned *frames, unsigned *spells, unsigned *max_frames)
{
    *frames = s_dry_frames;
    *spells = s_dry_spells;
    *max_frames = s_dry_max;
    s_dry_frames = s_dry_spells = s_dry_max = 0;
}

static void vp_stat_report(void)
{
    if (s_vstat_on <= 0 && s_vdump_voice == -1) return;
    if (++s_vstat_frames % 1500) return;
    /* Flush the dumps once a second, trace or not: a watchdog _exit or a
     * crash skips the stdio buffers. */
    if (s_vdump) fflush(s_vdump);
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (s_vdump_all[v]) fflush(s_vdump_all[v]);
    if (s_vstat_on <= 0) return;
    s_vstat_secs++;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpVoiceStat *s = &s_vstat[v];
        if (!s->frames) continue;
        fprintf(stderr, "[APU-VSTAT] t=%us v=%u fmt=%08X stream=%u st=%u ss=%u cs=%u spb=%u"
                " rate=%.3f ea=%.2f vol=%03X/%03X bin=%u/%u addr=%08X %s"
                " frames=%u rms=%.0f zcr=%.2f\n",
                s_vstat_secs, v, s->fmt,
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK)),
                s->rate, s->ea, s->vol0, s->vol1, s->bin0, s->bin1, s->addr,
                s->cls ? s->cls : "?", s->frames,
                sqrt(s->sq / s->frames) * 32768.0, (double)s->zc / s->frames);
        s->frames = 0; s->zc = 0; s->sq = 0;
    }
}

/* ============================================================
 * Ring monitor (RECOMP_APU_RING)
 *
 * A title that streams compressed audio decodes it on the CPU into a looping
 * PCM buffer voice and keeps writing ahead of the play cursor. If the writer
 * falls behind, the VP plays the previous lap's data again: no digital zero,
 * nothing a check on the mix can see, and only a stutter to the ear.
 *
 * Each looping PCM buffer is split into 1 KB blocks, and the samples the VP
 * fetches are hashed per block as it plays them. When the cursor leaves a
 * block it played whole, that hash is compared with the one from the
 * block's previous play. Once some block of a buffer has played differently
 * on two laps, the buffer is a ring (one loaded once and looped -- a sound
 * effect -- never changes and is never judged). In a ring, a non-silent
 * block that plays exactly as it did one lap before is a stale-lap replay.
 *
 * "lead" is how far ahead of the cursor the writer is: the blocks after the
 * one being entered whose memory has changed since they were last played,
 * in source frames.
 *
 *   [APU-RING] stale v=<voice> blk=<b>/<n> lap=<laps> ms=<wall ms>
 *       first 200 stale-lap replays
 *   [APU-RING] t=<s> v=<voice> bytes=<ring size> entries=<blocks played>
 *       stale=<this second> stale_total=<run> lead_min=<frames> lead_avg=<frames>
 *       once a VP second for each ring that played
 * ============================================================ */

#define RING_BLK      1024u
#define RING_MAX_BLKS 1024u

struct VpRing {
    uint32_t ba, bytes, nblk;
    uint32_t cur;                 /* block being played, ~0: none */
    uint32_t cur_frames;          /* frames of it played so far */
    uint64_t acc;                 /* hash of those frames */
    bool     acc_sound;
    uint32_t laps;
    bool     dynamic;
    uint32_t entries, stale, stale_total;
    uint32_t lead_min, lead_n;
    uint64_t lead_sum;
    uint64_t played[RING_MAX_BLKS];   /* hash of its last whole play */
    uint64_t mem[RING_MAX_BLKS];      /* memory hash when it was last entered */
    uint8_t  seen[RING_MAX_BLKS];     /* bit 0: played, bit 1: mem valid */
};
static struct VpRing *s_ring[MCPX_HW_MAX_VOICES];
static int s_ring_on = -1;
static unsigned s_ring_logged;
static unsigned s_ring_frames, s_ring_secs;

static uint64_t ring_hash_block(MCPXAPUState *d, uint32_t ba, uint32_t off,
                                uint32_t len)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    while (len) {
        uint32_t lin = ba + off;
        uint32_t run = TARGET_PAGE_SIZE - lin % TARGET_PAGE_SIZE;
        if (run > len) run = len;
        const uint8_t *p = mcpx_apu_phys(
            get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, lin));
        uint32_t i = 0;
        for (; i + 8 <= run; i += 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < run; i++)
            h = (h ^ p[i]) * 0x100000001B3ull;
        off += run;
        len -= run;
    }
    return h;
}

/* The cursor left block r->cur. */
static void ring_close_block(struct VpRing *r, uint32_t v, uint32_t frames_per_blk)
{
    uint32_t b = r->cur;
    if (b == ~0u || r->cur_frames < frames_per_blk)
        return;                              /* not played whole */
    if (r->seen[b] & 1) {
        if (r->acc != r->played[b]) {
            r->dynamic = true;
        } else if (r->dynamic && r->acc_sound) {
            r->stale++;
            r->stale_total++;
            if (s_ring_logged < 200) {
                s_ring_logged++;
                fprintf(stderr, "[APU-RING] stale v=%u blk=%u/%u lap=%u ms=%llu\n",
                        v, b, r->nblk, r->laps,
                        (unsigned long long)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) / 1000));
            }
        }
    }
    r->played[b] = r->acc;
    r->seen[b] |= 1;
}

/* The VP fetched n frames of a looping PCM buffer voice, the first at
 * offset first; frames are frame_bytes apart in the buffer. */
static void vp_ring_check(MCPXAPUState *d, uint32_t v, uint32_t ba,
                          uint32_t ebo, uint32_t frame_bytes, uint32_t first,
                          const float samples[][2], int n)
{
    struct VpRing *r;
    uint32_t bytes = (ebo + 1) * frame_bytes;
    uint32_t fpb;

    if (s_ring_on < 0)
        s_ring_on = apu_env_on("RECOMP_APU_RING");
    if (!s_ring_on || v >= MCPX_HW_MAX_VOICES || bytes < 2 * RING_BLK ||
        frame_bytes == 0 || RING_BLK % frame_bytes)
        return;
    fpb = RING_BLK / frame_bytes;
    r = s_ring[v];
    if (!r) {
        r = s_ring[v] = calloc(1, sizeof(*r));
        if (!r) return;
        r->ba = ~0u;
    }
    if (r->ba != ba || r->bytes != bytes) {   /* a new buffer on this voice */
        uint32_t keep_total = r->stale_total;
        memset(r, 0, sizeof(*r));
        r->ba = ba;
        r->bytes = bytes;
        r->nblk = bytes / RING_BLK;           /* a partial last block is skipped */
        if (r->nblk > RING_MAX_BLKS) r->nblk = RING_MAX_BLKS;
        r->cur = ~0u;
        r->lead_min = ~0u;
        r->stale_total = keep_total;
    }

    for (int i = 0; i < n; i++) {
        uint32_t b = (first + (uint32_t)i) / fpb;
        if (b != r->cur) {
            ring_close_block(r, v, fpb);
            if (b < r->cur && r->cur != ~0u)
                r->laps++;
            r->cur = b;
            r->cur_frames = 0;
            r->acc = 0x9E3779B97F4A7C15ull;
            r->acc_sound = false;
            if (b < r->nblk) {
                /* Entering b: the writer's lead, then b's memory hash. */
                uint64_t h = ring_hash_block(d, ba, b * RING_BLK, RING_BLK);
                r->entries++;
                if (r->dynamic) {
                    uint32_t k, lead = 0;
                    for (k = 1; k < r->nblk; k++) {
                        uint32_t bb = (b + k) % r->nblk;
                        if (!(r->seen[bb] & 2))
                            break;
                        if (ring_hash_block(d, ba, bb * RING_BLK, RING_BLK) == r->mem[bb])
                            break;
                        lead++;
                    }
                    lead *= fpb;
                    if (lead < r->lead_min) r->lead_min = lead;
                    r->lead_sum += lead;
                    r->lead_n++;
                }
                r->mem[b] = h;
                r->seen[b] |= 2;
            }
        }
        if (b >= r->nblk)
            continue;
        {
            uint32_t w[2];
            memcpy(w, samples[i], sizeof(w));
            r->acc = (r->acc ^ (((uint64_t)w[0] << 32) | w[1])) * 0x100000001B3ull;
            r->acc ^= r->acc >> 29;
            if (w[0] | w[1]) r->acc_sound = true;
            r->cur_frames++;
        }
    }
}

static void vp_ring_report(unsigned secs)
{
    if (s_ring_on <= 0) return;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpRing *r = s_ring[v];
        if (!r || !r->entries || !r->dynamic) {
            if (r) r->entries = 0;
            continue;
        }
        fprintf(stderr, "[APU-RING] t=%us v=%u bytes=%u entries=%u stale=%u"
                " stale_total=%u lead_min=%u lead_avg=%llu\n",
                secs, v, r->bytes, r->entries, r->stale, r->stale_total,
                r->lead_n ? r->lead_min : 0,
                (unsigned long long)(r->lead_n ? r->lead_sum / r->lead_n : 0));
        r->entries = 0;
        r->stale = 0;
        r->lead_min = ~0u;
        r->lead_sum = 0;
        r->lead_n = 0;
    }
}

/* ============================================================
 * Sample fetching from voice buffers
 * ============================================================ */

static int voice_get_samples(MCPXAPUState *d, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 };
    unsigned int container_size_index = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool paused = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    bool loop = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                               NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    uint32_t ebo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    unsigned int samples_per_block =
        1 + voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;

    int ssl_index = 0, ssl_seg = 0, page = 0, count = 0;
    int seg_len = 0, seg_cs = 0, seg_spb = 0, seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;

    int adpcm_block_index = -1;
    VpSgeCache sge_cache = { UINT32_MAX, 0 };
    VpPageCache page_cache = { UINT32_MAX, NULL };
    /* Room for the largest block the MCPX accepts (see the check below). */
    uint32_t adpcm_block[36 * ADPCM_MAX_BLOCKS / 4];
    int16_t adpcm_decoded[65 * ADPCM_MAX_BLOCKS * 2];

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) return -1;

    if (stream) {
        if (!persist) {
            int eacur = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                voice_off(d, (uint16_t)v);
                return -1;
            }
        }

        if (loop) /* not a stream's mode: played without it, as a release build did */
            VP_GUEST_BAD("voice %u: a stream voice with the loop bit; loop ignored", v);
        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        if (count == 0) {
            voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                voice_off(d, (uint16_t)v);
            } else {
                vp_dry_note(v);
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE +
                                  d->vp.ssl[v].ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            return -1;
        }

        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] + page * 8;
        segment_offset = ldl_le_phys(address_space_memory, addr);
        segment_length = ldl_le_phys(address_space_memory, addr + 4);
        if (segment_offset == 0 || (segment_length & 0xffff) == 0) {
            VP_GUEST_BAD("voice %u: SSL segment at page %d has offset 0x%X, length 0x%X; voice skipped",
                         v, page, (unsigned)segment_offset, segment_length);
            return -1;
        }
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }
        ebo = seg_len - 1;
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    if (adpcm) {
        /* The block is 36 bytes per channel times the descriptor's 5-bit
         * samples-per-block field, read into the fixed buffers above. A
         * value past what they hold overran the stack. */
        if (samples_per_block > ADPCM_MAX_BLOCKS) {
            static int warned;
            if (!warned++)
                fprintf(stderr, "[APU] voice %u: ADPCM samples per block %u "
                        "is above %d; voice skipped\n",
                        v, samples_per_block, ADPCM_MAX_BLOCKS);
            return -1;
        }
        block_size = 36;
    } else {
        block_size = container_size;
    }
    block_size *= samples_per_block;

    int sample_count = 0;
    hwaddr stat_addr = 0;
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        if (sample_count == 0 && s_vstat_on != 0) {
            uint32_t lin = adpcm ? (cbo / ADPCM_SAMPLES_PER_BLOCK) * (uint32_t)block_size
                                 : cbo * (uint32_t)block_size;
            stat_addr = stream ? segment_offset + lin
                               : get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                              0xFFFFFFFF, ba + lin);
        }
        if (adpcm) {
            unsigned int block_index = cbo / ADPCM_SAMPLES_PER_BLOCK;
            unsigned int block_position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            if (adpcm_block_index != (int)block_index) {
                uint32_t linear_addr = block_index * (uint32_t)block_size;
                if (stream) {
                    hwaddr addr = segment_offset + linear_addr;
                    memcpy(adpcm_block, mcpx_apu_phys(addr),
                           block_size);
                } else {
                    linear_addr += ba;
                    for (unsigned int word_index = 0;
                         word_index < (9 * samples_per_block); word_index++) {
                        hwaddr addr = vp_sge_ptr(&sge_cache, d->regs[NV_PAPU_VPSGEADDR],
                                                 linear_addr);
                        memcpy(&adpcm_block[word_index], vp_phys(&page_cache, addr, 4), 4);
                        linear_addr += 4;
                    }
                }
                adpcm_decode_block(adpcm_decoded, (uint8_t *)adpcm_block,
                                   block_size, channels);
                adpcm_block_index = block_index;
            }

            samples[sample_count][0] =
                int16_to_float(adpcm_decoded[block_position * channels]);
            if (stereo) {
                samples[sample_count][1] = int16_to_float(
                    adpcm_decoded[block_position * channels + 1]);
            }
        } else {
            hwaddr addr;
            if (stream) {
                addr = segment_offset + cbo * block_size;
            } else {
                uint32_t linear_addr = ba + cbo * (uint32_t)block_size;
                addr = vp_sge_ptr(&sge_cache, d->regs[NV_PAPU_VPSGEADDR], linear_addr);
            }

            for (unsigned int channel = 0; channel < channels; channel++) {
                uint32_t ival;
                uint16_t hval;
                float fval;
                switch (sample_size) {
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                    ival = *vp_phys(&page_cache, addr, 1);
                    fval = uint8_to_float((uint8_t)(ival & 0xff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                    memcpy(&hval, vp_phys(&page_cache, addr, 2), 2);
                    fval = int16_to_float((int16_t)hval);
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                    memcpy(&ival, vp_phys(&page_cache, addr, 4), 4);
                    fval = int24_to_float(ival);
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                    memcpy(&ival, vp_phys(&page_cache, addr, 4), 4);
                    fval = int32_to_float(ival);
                    break;
                default:
                    fval = 0.0f;
                    break;
                }
                samples[sample_count][channel] = fval;
                addr += container_size;
            }
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    vp_stat_samples(v, samples, sample_count, stat_addr,
                    voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                   0xFFFFFFFF));
    if (!stream && loop && !adpcm && sample_count > 0)
        vp_ring_check(d, v, ba, ebo, (uint32_t)block_size,
                      cbo - (uint32_t)sample_count, samples, sample_count);

    if (cbo >= ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                /* Move to next segment */
            } else {
                int next_index = (ssl_index + 1) % 2;
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                cbo = lbo;
                voice_loop_wrap_notify(d, v);
            } else {
                cbo = ebo;
                voice_off(d, (uint16_t)v);
            }
        }
    }

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

/* ============================================================
 * Voice resampling (linear interpolation in place of libsamplerate)
 *
 * libsamplerate is stubbed; voice_resample below interpolates linearly
 * between source frames at the pitch's ratio, keeping its position and
 * the last frame across calls in the voice's filter state.
 * ============================================================ */

static int voice_resample(MCPXAPUState *d, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    /* Linear interpolation in place of libsamplerate. `rate` is the output
     * to source ratio the VP's pitch encodes (libsamplerate's src_ratio):
     * 1.088 for 44.1 kHz material at the 48 kHz frame rate, so
     * each output consumes 1/rate source samples. Fetching one source sample
     * per output, as the stub before did, played everything a semitone and a
     * half high, 8.8 % too fast -- and drained each stream buffer faster than
     * the title filled it, which is where the periodic dropouts came from.
     *
     * State per voice: the two source samples the output sits between
     * (rs_last at 0, rs_next at 1) and the output's position rs_pos in
     * [0,1). Source samples arrive from voice_get_samples in the voice's own
     * units; a shortfall (the voice ended or its stream ran dry) returns the
     * outputs that could be made, and a fetch failure with nothing made is
     * passed through as it was. */
    MCPXAPUVoiceFilter *f = &d->vp.filters[v];
    float src[NUM_SAMPLES_PER_FRAME * 4 + 2][2];
    const int max_src = (int)(sizeof(src) / sizeof(src[0]));
    float step;
    int need, got, in, out;

    if (!(rate > 0.0f)) rate = 1.0f;
    step = 1.0f / rate;

    if (!f->rs_have) {
        got = voice_get_samples(d, v, src, 2);
        /* A first fetch that gets one sample returns no output and drops
         * that sample: the next call fetches two afresh. A voice whose
         * stream starts one sample at a time loses its first sample. */
        if (got < 2) return got < 0 ? got : 0;
        f->rs_last[0] = src[0][0]; f->rs_last[1] = src[0][1];
        f->rs_next[0] = src[1][0]; f->rs_next[1] = src[1][1];
        f->rs_pos = 0.0f;
        f->rs_have = 1;
    }

    /* Source samples the next requested_num outputs will step past, exactly:
     * output k sits at rs_pos + k * step, and every whole unit that position
     * reaches before the last output is a source sample consumed. The last
     * output's own step is left pending in rs_pos for the next call, so
     * nothing fetched here goes unused -- fetching floor(rs_pos + n * step)
     * instead over-read by up to one sample a frame, which was dropped: the
     * music came out 3 % fast. A step above about 4.2 (rate below 0.24, a
     * voice pitched more than two octaves up) wants more than the 130-frame
     * buffer holds over 31 steps; make fewer outputs rather than lose
     * source, so such a voice comes out short (and late) each frame. */
    for (;;) {
        need = (int)floorf(f->rs_pos + (float)(requested_num - 1) * step);
        if (need <= max_src || requested_num <= 1) break;
        requested_num /= 2;
    }
    if (need > max_src) need = max_src;
    if (need < 0) need = 0;

    got = need > 0 ? voice_get_samples(d, v, src, need) : 0;
    if (got < 0) got = 0;

    for (in = 0, out = 0; out < requested_num; out++) {
        while (f->rs_pos >= 1.0f) {
            if (in >= got) goto done;
            f->rs_last[0] = f->rs_next[0]; f->rs_last[1] = f->rs_next[1];
            f->rs_next[0] = src[in][0];    f->rs_next[1] = src[in][1];
            in++;
            f->rs_pos -= 1.0f;
        }
        samples[out][0] = f->rs_last[0] + f->rs_pos * (f->rs_next[0] - f->rs_last[0]);
        samples[out][1] = f->rs_last[1] + f->rs_pos * (f->rs_next[1] - f->rs_last[1]);
        f->rs_pos += step;
    }
done:
    if (out == 0 && got == 0) {
        /* Nothing new and nothing left to interpolate: the voice has stopped
         * or its stream is empty. voice_process treats 0 as an underrun and
         * a negative as the end; the voice's active bit says which. */
        int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                    NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        return active ? 0 : -1;
    }
    return out;
}

/* Voice counts for the [APU] health line (v34), always on: active voices
 * processed, of those the 3D ones (handle < 64) and the ones the HRTF
 * filter actually ran on, summed over VP frames; the health window takes
 * the averages. Frame thread only. */
static unsigned long long s_voice_frames, s_voices_sum, s_voices3d_sum,
                          s_hrtf_sum;
static int s_hrtf_effective = -1;  /* config on and env not off; -1: no voice yet */

int mcpx_apu_hrtf_effective(void)
{
    if (s_hrtf_effective < 0) {
        const char *e = getenv("RECOMP_APU_HRTF");
        return g_config.audio.hrtf && !(e && e[0] == '0');
    }
    return s_hrtf_effective;
}

void mcpx_apu_vp_voice_take(double *voices_avg, double *voices3d_avg,
                            double *hrtf_avg, int *hrtf_on)
{
    double n = s_voice_frames ? (double)s_voice_frames : 1.0;
    if (voices_avg)   *voices_avg = s_voices_sum / n;
    if (voices3d_avg) *voices3d_avg = s_voices3d_sum / n;
    if (hrtf_avg)     *hrtf_avg = s_hrtf_sum / n;
    if (hrtf_on)      *hrtf_on = mcpx_apu_hrtf_effective();
    s_voice_frames = s_voices_sum = s_voices3d_sum = s_hrtf_sum = 0;
}

/* The multipass bin the destination voice ahead of v on the MP list will
 * read, or -1 (hakuX's peek_ahead_multipass_bin, vp.c at a6183db): a
 * sub-voice feeding that bin must not also mix into stereo at that bin's
 * gain, or the sub-mix is heard twice. */
static int peek_ahead_multipass_bin(MCPXAPUState *d, uint16_t v)
{
    uint32_t h = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
    for (int i = 0; h != 0xFFFF && h < MCPX_HW_MAX_VOICES &&
                    i < MCPX_HW_MAX_VOICES; i++) {
        if (voice_get_mask(d, (uint16_t)h, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_MULTIPASS))
            return (int)voice_get_mask(d, (uint16_t)h, NV_PAVS_VOICE_CFG_FMT,
                                       NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        h = voice_get_mask(d, (uint16_t)h, NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
    }
    return -1;
}

/* ============================================================
 * Voice processing (main per-voice function)
 * ============================================================ */

static void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int output_channels = channels;
    bool paused = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;

    {
        uint32_t fmt = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF);
        uint32_t key = 1u | (paused ? 2u : 0u)
            | ((fmt & NV_PAVS_VOICE_CFG_FMT_LOOP) ? 4u : 0u)
            | ((fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) ? 8u : 0u)
            | ((fmt & NV_PAVS_VOICE_CFG_FMT_PERSIST) ? 16u : 0u)
            | (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                              NV_PAVS_VOICE_PAR_STATE_EACUR) << 8)
            | (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                              NV_PAVS_VOICE_PAR_STATE_EFCUR) << 16);
        if (s_voice_watch_key[v] != key) {
            s_voice_watch_key[v] = key;
            VOICE_WATCH("state v=%u paused=%d loop=%d stream=%d persist=%d "
                        "ea=%u ef=%u cbo=%u ebo=%u fmt=0x%08X", v, paused,
                        !!(fmt & NV_PAVS_VOICE_CFG_FMT_LOOP),
                        !!(fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE),
                        !!(fmt & NV_PAVS_VOICE_CFG_FMT_PERSIST),
                        (unsigned)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                            NV_PAVS_VOICE_PAR_STATE_EACUR),
                        (unsigned)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                            NV_PAVS_VOICE_PAR_STATE_EFCUR),
                        (unsigned)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                            NV_PAVS_VOICE_PAR_OFFSET_CBO),
                        (unsigned)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT,
                            NV_PAVS_VOICE_PAR_NEXT_EBO),
                        fmt);
        }
    }

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (paused) return;

    /* Step filter envelope */
    float ef_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    if (ef_value < 0.0f) ef_value = 0.0f;
    if (ef_value > 1.0f) ef_value = 1.0f;

    int16_t p = (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                         NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = (int8_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_ENV0,
                                        NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    float rate = 1.0f / powf(2.0f, (p + ps * 32 * ef_value) / 4096.0f);
    dbg->rate = rate;

    /* Step amplitude envelope */
    float ea_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    if (ea_value < 0.0f) ea_value = 0.0f;
    if (ea_value > 1.0f) ea_value = 1.0f;

    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));

    bool multipass = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    dbg->multipass = multipass;

    if (multipass) {
        /* Read from multipass bin */
        int mp_bin = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        dbg->multipass_bin = (uint8_t)mp_bin;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            samples[i][0] = mixbins[mp_bin][i];
            samples[i][1] = mixbins[mp_bin][i];
        }
        bool clear_mix = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX) != 0;
        if (clear_mix) {
            memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
        }
    } else {
        int empty = 0;
        for (int sample_count = 0; sample_count < NUM_SAMPLES_PER_FRAME;) {
            int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) return;
            int count = voice_resample(d, v, &samples[sample_count],
                                       NUM_SAMPLES_PER_FRAME - sample_count, rate);
            if (count < 0) break;
            /* An active voice that keeps producing nothing is an underrun,
             * not a reason to spin. Asking it again at once cannot change the
             * answer, and this loop holds d->lock: Burnout 3's vehicle select
             * sat here indefinitely while the title waited in voice_lock. */
            if (count == 0 && ++empty > 4) break;
            sample_count += count;
        }
    }

    int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    if (!active) return;
    s_voices_sum++;
    if (v < MCPX_HW_MAX_3D_VOICES)
        s_voices3d_sum++;

    /* Get volume bins */
    int bin[8];
    bin[0] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    }

    uint16_t vol[8];
    vol[0] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
    vol[6] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8);
    vol[6] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4);
    vol[6] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8);
    vol[7] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4);
    vol[7] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = (uint8_t)bin[i];
        dbg->vol[i] = vol[i];
    }
    if (s_vstat_on > 0) {
        s_vstat[v].ea = ea_value;
        s_vstat[v].rate = rate;
        s_vstat[v].vol0 = vol[0]; s_vstat[v].vol1 = vol[1];
        s_vstat[v].bin0 = (uint8_t)bin[0]; s_vstat[v].bin1 = (uint8_t)bin[1];
    }

    if (voice_should_mute(v)) return;

    /* Low-pass filter */
    int fmode = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);
    bool lpf = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        lpf = (fmode == 1);
    } else {
        lpf = stereo ? (fmode == 1) : (fmode & 1) != 0;
    }
    if (lpf) {
        for (int ch = 0; ch < 2; ch++) {
            int16_t fc = (int16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC0);
            float fc_f = clampf(powf(2, fc / 4096.0f), 0.003906f, 1.0f);
            uint16_t q = (uint16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC1);
            float q_f = clampf(q / (1.0f * 0x8000), 0.079407f, 1.0f);
            sv_filter *filter = &d->vp.filters[v].svf[ch];
            setup_svf(filter, fc_f, q_f, F_LP);
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                samples[i][ch] = run_svf(filter, samples[i][ch]);
                samples[i][ch] = fminf(fmaxf(samples[i][ch], -1.0f), 1.0f);
            }
        }
    }

    /* HRTF processing for 3D voices. RECOMP_APU_HRTF=0 turns it off: it is
     * on by default (xemu's), and so far checked on one title. */
    static int hrtf_on = -1;
    if (hrtf_on < 0) {
        const char *e = getenv("RECOMP_APU_HRTF");
        hrtf_on = !(e && e[0] == '0');
    }
    s_hrtf_effective = g_config.audio.hrtf && hrtf_on;
    if (v < MCPX_HW_MAX_3D_VOICES && g_config.audio.hrtf && hrtf_on) {
        uint16_t hrtf_handle =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                     NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        if (hrtf_handle != HRTF_NULL_HANDLE) {
            hrtf_filter_process(&d->vp.filters[v].hrtf, samples, samples);
            output_channels = 2;
            s_hrtf_sum++;
        }
    }

    /* Mix into bins */
    for (int b = 0; b < 8; b++) {
        float g = ea_value;
        float hr;
        if ((v < MCPX_HW_MAX_3D_VOICES) && (b < 4)) {
            hr = (float)(1 << d->vp.hrtf_headroom);
        } else {
            hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
        }
        g *= attenuate(vol[b]) / hr;
        /* The volumes are target registers: the hardware moves the level
         * toward them rather than jumping. Stepping to each frame's level
         * every 32 samples turned a voice whose volume the title changes
         * every frame (an engine that follows the revs) into a buzz at the
         * frame rate. Ramp from the gain the last frame ended on. */
        MCPXAPUVoiceFilter *f = &d->vp.filters[v];
        float g0 = f->gain_valid ? f->gain_prev[b] : g;
        float step = (g - g0) / NUM_SAMPLES_PER_FRAME;
        f->gain_prev[b] = g;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            mixbins[bin[b]][i] +=
                (g0 + step * (i + 1)) * samples[i][b % output_channels];
        }
    }
    d->vp.filters[v].gain_valid = true;

    /* The voice-once stereo mix: hakuX's VP monitor mix, which is its
     * default output (use_dsp=false) and, since v34, this runtime's too
     * (RECOMP_APU_MIXDOWN=hakux; apu_dsp.c takes sample_buf as the frame's
     * output then). Each voice is mixed once at its largest bin gain
     * instead of once per bin routed to; a multipass sub-voice's gain
     * into the destination's bin is excluded (the destination mixes the
     * sub-mix), every other gain still counts, so a voice routed only to
     * a send stays audible. The bins above are still mixed in every mode:
     * the multipass destination reads its bin, and the DSP watch / bin
     * peaks keep seeing what the title routed. Also the MON_VP debug
     * monitor point, as before. */
    if (apu_mix_mode() == APU_MIXDOWN_HAKUX ||
        d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        float bin_gains[8];
        int mp_bin = voice_list == 2 ? peek_ahead_multipass_bin(d, v) : -1;
        float g;
        for (int b = 0; b < 8; b++) {
            float hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
            bin_gains[b] = attenuate(vol[b]) / hr;
        }
        g = apu_mix_max_gain(bin_gains, bin, mp_bin) * ea_value;
        if (g != 0.0f) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                sample_buf[i][0] += g * samples[i][0];
                sample_buf[i][1] += g * samples[i][1];
            }
        }
    }
}

/* ============================================================
 * VP Frame - Process all voice lists
 *
 * Simplified single-threaded version (no worker threads initially)
 * ============================================================ */

/* RECOMP_APU_VOICE_TRACE: every 60 VP frames, each active voice's play offset and
 * end offset, in samples (CBO and EBO as the VP holds them). A title that
 * times video or game events off a voice's play position follows this
 * clock; set against the flip count it shows whether audio runs fast or
 * slow relative to the frames. */
static unsigned s_pos_frames;

static void vp_trace_positions(MCPXAPUState *d)
{
    if (s_vstat_on < 0)
        vp_stat_init();
    if (s_vstat_on <= 0 || ++s_pos_frames % 60)
        return;

    for (int list = 0; list < 3; list++) {
        uint32_t h = d->regs[voice_list_regs[list].top];
        for (int i = 0; h != 0xFFFF && i < MCPX_HW_MAX_VOICES; i++) {
            uint16_t v = (uint16_t)h;
            if (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                               NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE))
                fprintf(stderr, "[APU] voice %u pos=%u/%u\n", (unsigned)v,
                        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                                       NV_PAVS_VOICE_PAR_OFFSET_CBO),
                        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT,
                                       NV_PAVS_VOICE_PAR_NEXT_EBO));
            h = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
        }
    }
}

void mcpx_apu_vp_frame(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));

    for (int list = 0; list < 3; list++) {
        hwaddr top, current, next;
        top = voice_list_regs[list].top;
        current = voice_list_regs[list].current;
        next = voice_list_regs[list].next;

        d->regs[current] = d->regs[top];

        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            if (i >= MCPX_HW_MAX_VOICES) {
                DPRINTF("Voice list contains invalid entry!\n");
                break;
            }

            if (d->regs[current] >= MCPX_HW_MAX_VOICES) {
                VP_GUEST_BAD("voice list %d names voice %u: no such voice; rest of the list skipped",
                             list, d->regs[current]);
                break;
            }
            uint16_t v = (uint16_t)d->regs[current];
            d->regs[next] = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);

            if (!voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
                /* One trap at a time: once the front end is trapped, a second
                 * idle voice in the same frame would overwrite FEDECPARAM
                 * before the ISR has read the first. The rest trap on later
                 * frames, after the ISR has resumed the front end. */
                s_idle_seen[v]++;
                if ((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                        != NV_PAPU_FECTL_FEMETHMODE_TRAPPED)
                    fe_method(d, SE2FE_IDLE_VOICE, v);
            } else {
                /* Process voice directly (single-threaded) */
                voice_spin_lock(d, v);
                voice_process(d, mixbins, d->vp.sample_buf, v, list);
                voice_spin_unlock(d, v);
            }
            d->regs[current] = d->regs[next];
        }
    }

    s_dry_frame++;
    s_voice_frames++;
    vp_trace_positions(d);
    vp_stat_report();
    if (s_ring_on > 0 && ++s_ring_frames % 1500 == 0)
        vp_ring_report(++s_ring_secs);

    /* VP monitor output */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        src_float_to_short_array((float *)d->vp.sample_buf, isamp,
                                 NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2 * i];
            d->monitor.frame_buf[off + i][1] += isamp[2 * i + 1];
        }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
}

/* ============================================================
 * VP Init / Finalize / Reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    /* Single-threaded - no worker dispatch needed */
    (void)d;
}

/* Shutdown, after the frame thread has stopped: close the voice dumps, free
 * the ring monitors and clear the statistics, so a new instance reads the
 * switches again and starts from nothing. */
void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    (void)d;
    if (s_vdump)
        fclose(s_vdump);
    s_vdump = NULL;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        if (s_vdump_all[v])
            fclose(s_vdump_all[v]);
        s_vdump_all[v] = NULL;
        free(s_ring[v]);
        s_ring[v] = NULL;
    }
    memset(s_vdump_failed, 0, sizeof(s_vdump_failed));
    memset(s_dry_last, 0, sizeof(s_dry_last));
    memset(s_dry_run, 0, sizeof(s_dry_run));
    s_dry_frame = s_dry_frames = s_dry_spells = s_dry_max = 0;
    memset(s_vstat, 0, sizeof(s_vstat));
    s_vstat_on = -1;
    s_vdump_voice = -1;
    s_vstat_frames = s_vstat_secs = s_pos_frames = 0;
    s_ring_on = -1;
    s_ring_logged = 0;
    s_ring_frames = s_ring_secs = 0;
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset((void *)d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }
}
