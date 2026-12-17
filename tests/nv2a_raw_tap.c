/* Host test for the raw tap + vendored hakuX generators (v23), the
 * observe-L1 offset classification and the transplant stubs' record
 * round-trip (v24).
 * Build: gcc -Wall -Wextra -Werror -Isrc/kernel -Isrc/gpu \
 *   -Ithird_party/hakux-hle tests/nv2a_raw_tap.c src/kernel/nv2a_raw.c \
 *   third_party/hakux-hle/hw/xbox/hle/shader/ff_gen.c \
 *   third_party/hakux-hle/hw/xbox/hle/shader/psh.c \
 *   third_party/hakux-hle/xrecomp/hakux_stubs.c -o /tmp/nv2a_raw_tap
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "nv2a_raw_backend.h"
#include "hw/xbox/hle/shader/ff.h"
#include "nv2a_hakux.h"
#include "native/state/state.h"
#include "hw/xbox/hle/tex/tex_dump.h"
#include "hw/xbox/hle/vk/display.h"  /* v29 wait verdict/promote rules */

static uint64_t seen;
static void method(uint32_t subch, uint32_t m, uint32_t p)
{ (void)subch; (void)m; (void)p; seen++; }
static int flips, states, idles, syncs;
static void flip(void) { flips++; }
static void state(int op) { states += op; }
static void idle(void) { idles++; }
static void sync_point(int why) { syncs += why; }
static int sems, reports;
static int semaphore_release(uint32_t va, uint32_t value)
{ sems += va == 0x1234 && value == 7; return 1; }
static int report(uint32_t at, uint64_t stamp, uint32_t count)
{ reports += at == 0x2000 && stamp == 42 && count == 1; return 1; }
static int present(const Nv2aPresentSurface *now, int sync,
                   Nv2aPresentSurface *ready)
{
    *ready = *now;
    ready->host_px = sync ? NULL : (const uint8_t *)ready;
    return 1;
}

int main(void)
{
    static const Nv2aRawBackend observe = {
        .method = method, .flip = flip, .state = state,
        .caps = NV2A_RAW_CAP_OBSERVE, .name = "test-observe" };
    static const Nv2aRawBackend draw_no_present = {
        .method = method, .caps = NV2A_RAW_CAP_DRAW,
        .name = "test-draw-no-present" };
    static const Nv2aRawBackend draw = {
        .method = method, .present = present, .sync_point = sync_point,
        .semaphore_release = semaphore_release, .report = report,
        .idle = idle, .caps = NV2A_RAW_CAP_DRAW, .name = "test-draw" };
    Nv2aRawStats st;
    HleFfVsKey k;
    static char glsl[65536];
    size_t n;

    /* Inactive: tap is a no-op. */
    nv2a_raw_tap(0, 0x0B80, 0);
    assert(seen == 0);
    /* DRAW without a presenter is refused; observe accepted once. */
    assert(nv2a_raw_register(&draw_no_present) == 0);
    assert(!nv2a_raw_draws());
    assert(nv2a_raw_register(&observe) == 1);
    assert(nv2a_raw_register(&observe) == 0);   /* mutually exclusive */
    nv2a_raw_tap(0, 0x0B80, 1);                /* constant */
    nv2a_raw_tap(0, 0x0B00, 1);                /* program */
    nv2a_raw_tap(0, 0x1818, 1);                /* inline array */
    nv2a_raw_tap(0, 0x17FC, 1);                /* begin/end */
    nv2a_raw_tap(2, 0x0210, 1);                /* surface, subch 2 */
    nv2a_raw_tap(1, 0x0100, 1);                /* other, subch 1 */
    nv2a_raw_flip();
    nv2a_raw_state(1);
    nv2a_raw_state(2);
    nv2a_raw_stats(&st);
    assert(seen == 6 && st.methods == 6 && st.flips == 1);
    assert(st.constants == 1 && st.program == 1 && st.inline_array == 1);
    assert(st.begin_end == 1 && st.surface == 1 && st.other == 1);
    assert(st.per_subch[0] == 4 && st.per_subch[1] == 1 && st.per_subch[2] == 1);
    assert(flips == 1 && states == 3);
    assert(nv2a_raw_register(NULL) == 1);
    nv2a_raw_tap(0, 0x0100, 1);
    assert(seen == 6);
    /* v25: CAP_DRAW with a presenter is accepted (no late back end in
     * this host test), draws flag set, forwards reach it, a second
     * registration is refused, unregister clears the flag. */
    {
        Nv2aPresentSurface now, ready;
        memset(&now, 0, sizeof now);
        now.va = 0x1000;
        assert(nv2a_raw_register(&draw) == 1);
        assert(nv2a_raw_draws());
        assert(nv2a_raw_register(&observe) == 0);
        nv2a_raw_idle();
        nv2a_raw_sync_point(NV2A_RAW_SYNC_SEMAPHORE);
        assert(idles == 1 && syncs == NV2A_RAW_SYNC_SEMAPHORE);
        assert(nv2a_raw_present(&now, 0, &ready) == 1 && ready.host_px);
        assert(nv2a_raw_present(&now, 1, &ready) == 1 && !ready.host_px);
        /* v33: async semaphore/report forwarding, CAP_DRAW only. */
        assert(nv2a_raw_semaphore_release(0x1234, 7) == 1 && sems == 1);
        assert(nv2a_raw_report(0x2000, 42, 1) == 1 && reports == 1);
        assert(nv2a_raw_register(NULL) == 1);
        assert(!nv2a_raw_draws());
        assert(nv2a_raw_present(&now, 0, &ready) == 0);
        assert(nv2a_raw_semaphore_release(0x1234, 7) == 0 && sems == 1);
        assert(nv2a_raw_report(0x2000, 42, 1) == 0 && reports == 1);
    }
    /* v25 pure helpers: storage resolver (named RAM wins, then the
     * contiguous page map, then dma_resolve's VA). */
    assert(nv2a_hakux_storage_choice(1, 1, 0x80001000)
           == NV2A_HAKUX_STORE_RAM);
    assert(nv2a_hakux_storage_choice(0, 1, 0x00001000)
           == NV2A_HAKUX_STORE_CONTIG);
    assert(nv2a_hakux_storage_choice(0, 0, 0x80001000)
           == NV2A_HAKUX_STORE_CONTIG);
    assert(nv2a_hakux_storage_choice(0, 0, 0x00001000)
           == NV2A_HAKUX_STORE_RAM);
    /* Page hash: invalid snapshot or a storage move is a change; the
     * same hash in the same storage is clean (rearm keeps the hash,
     * so an unchanged page rechecks clean and a written one not). */
    assert(nv2a_hakux_page_changed(0, 7, 0, 7, 0) == 1);
    assert(nv2a_hakux_page_changed(1, 7, 0, 7, 0) == 0);
    assert(nv2a_hakux_page_changed(1, 7, 0, 8, 0) == 1);
    assert(nv2a_hakux_page_changed(1, 7, 0, 7, 1) == 1);
    /* Run coalescing (k_count_runs): constants/program inc+noninc,
     * inline/draw-arrays noninc only, nothing else coalesces. */
    {
        int noninc = -1;
        assert(nv2a_hakux_count_run_method(0x0B80, 0));
        assert(nv2a_hakux_count_run_method(0x0B80, 1));
        assert(nv2a_hakux_count_run_method(0x1818, 1));
        assert(!nv2a_hakux_count_run_method(0x1818, 0));
        assert(!nv2a_hakux_count_run_method(0x17FC, 1));
        assert(nv2a_hakux_run_method(0x0B80, 0, 3) == 0x0B8C);
        assert(nv2a_hakux_run_method(0x1818, 1, 3) == 0x1818);
        assert(nv2a_hakux_run_extends(0x1818, 0x1818, &noninc)
               && noninc == 1);
        assert(nv2a_hakux_run_extends(0x0B80, 0x0B84, &noninc)
               && noninc == 0);
        assert(!nv2a_hakux_run_extends(0x0B80, 0x0B88, &noninc));
        assert(!nv2a_hakux_run_extends(0x17FC, 0x17FC, &noninc));
    }
    /* v28 presenter guard: repeated/older swap held, abrupt black
     * held up to 15 then accepted, restart (far-behind id) accepted,
     * normal new lit frame accepted. */
    assert(nv2a_hakux_present_decision(10, 10, 40, 40, 0)
           == NV2A_HAKUX_PRESENT_HOLD_STALE);
    assert(nv2a_hakux_present_decision(9, 10, 40, 40, 0)
           == NV2A_HAKUX_PRESENT_HOLD_STALE);
    assert(nv2a_hakux_present_decision(11, 0, 0, 40, 0)
           == NV2A_HAKUX_PRESENT_HOLD_BLACK);
    /* v30: black hold capped at 4 (was 15: ~0.5 s of held lit frame
     * through a real loading transition in the v29 log). */
    assert(nv2a_hakux_present_decision(11, 10, 0, 40, 3)
           == NV2A_HAKUX_PRESENT_HOLD_BLACK);
    assert(nv2a_hakux_present_decision(11, 10, 0, 40, 4)
           == NV2A_HAKUX_PRESENT_ACCEPT);
    /* v30: stale judged before black; gates at last_mean>=20 (v29
     * gameplay mean 25-39 leaked dark frames at last 27-31). */
    assert(nv2a_hakux_present_decision(10, 10, 0, 40, 0)
           == NV2A_HAKUX_PRESENT_HOLD_STALE);
    assert(nv2a_hakux_present_decision2(11, 10, 19, 27, 0, 0)
           == NV2A_HAKUX_PRESENT_HOLD_DARK_REL);
    assert(nv2a_hakux_present_decision(11, 10, 40, 40, 0)
           == NV2A_HAKUX_PRESENT_ACCEPT);
    assert(nv2a_hakux_present_decision(3, 5000, 40, 40, 0)
           == NV2A_HAKUX_PRESENT_ACCEPT);
    assert(nv2a_hakux_present_decision(1, 0, 0, 0, 0)
           == NV2A_HAKUX_PRESENT_ACCEPT);
    /* v29 dark-relative hold: the measured incomplete frame (mean
     * 23-25 against a lit ~34, 68-72%) is held at most twice, then
     * accepted; a mild dip, a dark scene and a black frame (the
     * black guard's job) are not held by this rule. */
    assert(nv2a_hakux_present_decision2(11, 10, 24, 34, 0, 0)
           == NV2A_HAKUX_PRESENT_HOLD_DARK_REL);
    assert(nv2a_hakux_present_decision2(12, 10, 23, 34, 0, 1)
           == NV2A_HAKUX_PRESENT_HOLD_DARK_REL);
    assert(nv2a_hakux_present_decision2(13, 10, 23, 34, 0, 2)
           == NV2A_HAKUX_PRESENT_ACCEPT);
    /* v31: the v30 incomplete frame measured ~82% of its neighbours
     * (mean 28 against 34), above the old 75% line and unheld; the
     * line is 87.5% now, a mild 91% dip still passes. */
    assert(nv2a_hakux_present_decision2(11, 10, 28, 34, 0, 0)
           == NV2A_HAKUX_PRESENT_HOLD_DARK_REL);   /* 82%: v30 residue */
    assert(nv2a_hakux_present_decision2(11, 10, 31, 34, 0, 0)
           == NV2A_HAKUX_PRESENT_ACCEPT);   /* 91%: mild dip */
    assert(nv2a_hakux_present_decision2(11, 10, 14, 19, 0, 0)
           == NV2A_HAKUX_PRESENT_ACCEPT);   /* scene not lit enough */
    assert(nv2a_hakux_present_decision2(11, 10, 4, 34, 4, 0)
           == NV2A_HAKUX_PRESENT_ACCEPT);   /* black transition, run spent */
    /* v29 wait decision: wait only for a target newer than the frame
     * on screen; sync and no-pend never wait; a far-behind target is
     * a restart and waits; target at/behind last does not. */
    assert(nv2a_hakux_present_should_wait(11, 10, 0));
    assert(nv2a_hakux_present_should_wait(1, 0, 0));
    assert(!nv2a_hakux_present_should_wait(11, 10, 1));   /* sync */
    assert(!nv2a_hakux_present_should_wait(0, 10, 0));    /* no pend */
    assert(!nv2a_hakux_present_should_wait(10, 10, 0));
    assert(!nv2a_hakux_present_should_wait(9, 10, 0));
    assert(nv2a_hakux_present_should_wait(3, 5000, 0));   /* restart */
    /* v29 stale pre-check (skip the copy): FRONT at/behind the frame
     * on screen in the same session; restart ids pass. */
    assert(nv2a_hakux_present_precheck_stale(10, 10));
    assert(nv2a_hakux_present_precheck_stale(9, 10));
    assert(!nv2a_hakux_present_precheck_stale(11, 10));
    assert(!nv2a_hakux_present_precheck_stale(0, 10));
    assert(!nv2a_hakux_present_precheck_stale(10, 0));
    assert(!nv2a_hakux_present_precheck_stale(3, 5000));
    /* v29 display wait verdict (the vendor's own pure rule): gen
     * change wins, FRONT>=target is READY (also FRONT past target),
     * dropped watermark / completed value is DROPPED, else wait. */
    assert(hle_disp_wait_verdict(11, 11, 0, 0, 0)
           == HLE_DISP_WAIT_READY);
    assert(hle_disp_wait_verdict(11, 12, 0, 0, 0)
           == HLE_DISP_WAIT_READY);
    assert(hle_disp_wait_verdict(11, 10, 11, 0, 0)
           == HLE_DISP_WAIT_DROPPED);
    assert(hle_disp_wait_verdict(11, 10, 0, 0, 1)
           == HLE_DISP_WAIT_DROPPED);
    assert(hle_disp_wait_verdict(11, 11, 11, 1, 1)
           == HLE_DISP_WAIT_GEN);
    assert(hle_disp_wait_verdict(11, 10, 10, 0, 0) == -1);
    assert(hle_disp_wait_verdict(0, 10, 10, 0, 1) == -1);
    /* v29 FRONT never regresses in one generation; a new generation
     * (ids restart) may promote any id. */
    assert(hle_disp_front_may_promote(11, 10, 1));
    assert(hle_disp_front_may_promote(10, 10, 1));
    assert(!hle_disp_front_may_promote(9, 10, 1));
    assert(hle_disp_front_may_promote(1, 0, 1));
    assert(hle_disp_front_may_promote(3, 5000, 0));
    /* Vendored generator runs. */
    memset(&k, 0, sizeof k);
    n = hle_ff_vs_glsl(&k, glsl, sizeof glsl);
    assert(n > 100 && strstr(glsl, "#version 450") == glsl);
    /* Observe L1: offset categories against a 16 MiB contiguous mark. */
    {
        uint32_t off = 0, alloc = 16u * 1024u * 1024u;
        assert(nv2a_hakux_offset_cat(0x0210, 0x100000, alloc, &off)
               == NV2A_HAKUX_OFF_IN_CONTIG && off == 0x100000);
        assert(nv2a_hakux_offset_cat(0x1B00, 0x2000000, alloc, &off)
               == NV2A_HAKUX_OFF_RAM_ABOVE);
        assert(nv2a_hakux_offset_cat(0x1720, 0x80100000, alloc, &off)
               == NV2A_HAKUX_OFF_CONTIG_VA);
        assert(nv2a_hakux_offset_cat(0x0214, 0xC532311B, alloc, &off)
               == NV2A_HAKUX_OFF_OUTSIDE);
        assert(nv2a_hakux_offset_cat(0x1B20, 0x10003F, alloc, &off)
               == NV2A_HAKUX_OFF_IN_CONTIG && off == 0x100000);
        assert(nv2a_hakux_offset_cat(0x0210, 0, alloc, &off) == -1);
        assert(nv2a_hakux_offset_cat(0x17FC, 5, alloc, &off) == -1);
        assert(nv2a_hakux_offset_cat(0x1B04, 0x100000, alloc, &off) == -1);
    }
    /* Stubs: tex dump disabled honestly; content hash deterministic. */
    {
        uint64_t h1 = 0, h2 = 0;
        uint32_t c1 = 0, c2 = 0;
        static const uint8_t px[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        assert(hle_tex_dump_submit(1, 0, 2, 2, 1, 1, 1, px, 8) == 0);
        hle_tex_content_hash(0x0B, 2, 2, px, 8, &h1, &c1);
        hle_tex_content_hash(0x0B, 2, 2, px, 8, &h2, &c2);
        assert(h1 == h2 && h1 != 0 && c1 == c2 && c1 != 0);
    }
    /* Stubs: NcBuf/NcRd record round-trip, versioned fields kept. */
    {
        typedef struct { uint32_t a; uint16_t b; uint8_t c; float d; } Rec;
        static const NcField fields[] = {
            { "a", 0, NC_FT_U32, 4, 1, 1, 0, NULL },
            { "b", 4, NC_FT_U16, 2, 1, 1, 0, NULL },
            { "c", 6, NC_FT_U8, 1, 1, 2, 0, NULL },
            { "d", 8, NC_FT_F32, 4, 1, 1, 0, NULL },
        };
        static const NcRecord rec = { "Rec", fields, 4 };
        Rec in = { 0xDEADBEEF, 0x1234, 0x5A, 1.5f }, out;
        NcBuf buf = { 0, 0, 0, 0 };
        NcRd rd;
        nc_rec_put(&buf, &rec, &in);
        assert(!buf.fail && buf.len == 4 + 2 + 1 + 4);
        memset(&out, 0, sizeof out);
        rd.p = buf.p; rd.len = buf.len; rd.pos = 0; rd.fail = 0;
        nc_rec_get(&rd, &rec, &out, 2);
        assert(!rd.fail && out.a == in.a && out.b == in.b
               && out.c == in.c && out.d == in.d);
        /* A v1 reader keeps its default for the v2 field -- here the
         * same bytes read as v1 must not consume c's byte as d. */
        memset(&out, 0, sizeof out);
        out.c = 0x77;
        rd.pos = 0; rd.fail = 0;
        nc_rec_get(&rd, &rec, &out, 1);
        assert(out.c == 0x77);
        nc_buf_free(&buf);
    }
    /* v26 launch gates: the v25 device layout, replayed. Log
     * 2026-12-15 21:42:18: aliases asked BEFORE MemoryLayoutInit
     * (total_ram=67108864 contig_is_view=0) refused and fell back all
     * session; 65 ms later the layout completed and the tiled check
     * proved the contiguous window WAS a view. The decision must be
     * pending until memory-ready, then draw. */
    {
        Nv2aHakuxGate g = { 0, 0, 0, 0 };
        const uint64_t ram64 = 67108864ull;     /* the log's total_ram */
        /* Phase 1, pre-guest: pending, never a fallback. */
        assert(nv2a_hakux_gate_select(&g, 1) == NV2A_HAKUX_PENDING);
        assert(!nv2a_hakux_gate_may_decide(&g));
        /* The exact v25 snapshot: not ready -- not refused. */
        assert(nv2a_raw_alias_verdict(0, ram64, 0, 0, 0, 0)
               == NV2A_RAW_ALIAS_NOT_READY);
        /* Layout completes (contiguous is a view, as the tiled check
         * proved): the same total_ram now aliases fine. */
        g.memory_ready = 1;
        assert(nv2a_hakux_gate_may_decide(&g));
        assert(nv2a_raw_alias_verdict(1, ram64, 1, ram64, 1, 1)
               == NV2A_RAW_ALIAS_OK);
        assert(nv2a_hakux_gate_decide(&g, 1) == NV2A_HAKUX_DRAWING);
        assert(g.drawing && !nv2a_hakux_gate_may_decide(&g));
        /* Built layouts that genuinely cannot alias still refuse:
         * anonymous contiguous fallback, devkit RAM, missing mapping. */
        assert(nv2a_raw_alias_verdict(1, ram64, 1, ram64, 1, 0)
               == NV2A_RAW_ALIAS_REFUSED);
        assert(nv2a_raw_alias_verdict(1, 2 * ram64, 1, 2 * ram64, 1, 1)
               == NV2A_RAW_ALIAS_REFUSED);
        assert(nv2a_raw_alias_verdict(1, ram64, 0, ram64, 1, 1)
               == NV2A_RAW_ALIAS_REFUSED);
        assert(nv2a_raw_alias_verdict(1, ram64, 1, ram64, 0, 0)
               == NV2A_RAW_ALIAS_REFUSED);
        /* Not selected: no decision ever. */
        {
            Nv2aHakuxGate h = { 0, 1, 0, 0 };
            assert(nv2a_hakux_gate_select(&h, 0)
                   == NV2A_HAKUX_NOT_SELECTED);
            assert(!nv2a_hakux_gate_may_decide(&h));
        }
    }
    /* v26 alias probe on real mappings: two MAP_SHARED views of one
     * memfd (the device layout: guest window + host view) probe ok
     * and restore the word; a distinct anonymous storage (the
     * fallback the gate refuses) probes false. */
    {
        const size_t len = 64u * 1024u * 1024u;
        int fd = memfd_create("hakux-alias-test", 0);
        uint8_t *guest, *host, *anon;
        assert(fd >= 0 && ftruncate(fd, (off_t)len) == 0);
        guest = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        host = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        anon = mmap(NULL, len, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(guest != MAP_FAILED && host != MAP_FAILED
               && anon != MAP_FAILED);
        *(volatile uint32_t *)(guest + 0x1000) = 0x12345678u;
        assert(nv2a_raw_alias_probe(
                   (volatile uint32_t *)(guest + 0x1000),
                   (volatile uint32_t *)(host + 0x1000)));
        assert(*(volatile uint32_t *)(guest + 0x1000) == 0x12345678u);
        assert(!nv2a_raw_alias_probe(
                   (volatile uint32_t *)(guest + 0x1000),
                   (volatile uint32_t *)(anon + 0x1000)));
        assert(*(volatile uint32_t *)(guest + 0x1000) == 0x12345678u);
        munmap(guest, len); munmap(host, len); munmap(anon, len);
        close(fd);
    }
    printf("nv2a_raw_tap OK (ff_gen %zu bytes GLSL, observe cats,"
           " CAP_DRAW, resolver/hash/coalesce, stubs round-trip,"
           " v26 deferred gates + alias probe)\n", n);
    return 0;
}
