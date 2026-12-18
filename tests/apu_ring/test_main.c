/* The AAudio output's SPSC ring (src/apu/apu_ring.h, v34) and the pacing
 * marks it is fed against: wrap-around, a short pop (the callback pads
 * silence), clear discarding the queued timeline, overflow dropping the
 * oldest instead of refusing, and queued/played accounting.
 *
 * Header-only ring, no runtime link: this is the exact code the device
 * callback runs, exercised on the host. */
#include "apu_ring.h"
#include "apu_xaudio2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void fill(int16_t *buf, int n, int base)
{
    for (int i = 0; i < n; i++) {
        buf[2 * i] = (int16_t)(base + i);
        buf[2 * i + 1] = (int16_t)(-(base + i));
    }
}

static int matches(const int16_t *buf, int n, int base)
{
    for (int i = 0; i < n; i++)
        if (buf[2 * i] != base + i || buf[2 * i + 1] != -(base + i))
            return 0;
    return 1;
}

int main(void)
{
    static int16_t storage[1024 * 2];
    static int16_t in[4096 * 2], out[4096 * 2];
    ApuRing r;
    int low, high;
    uint64_t submitted, played;

    /* Pacing marks: AAudio default 512x3 -> low 768, high 1536 (hakuX's
     * watermarks); the SDL v17 cushion 512x6 -> 1536/3072 unchanged. */
    xa2_pacing_marks(512, 3, 256, &low, &high);
    check(low == 768 && high == 1536, "marks 512x3 (AAudio): low=768 high=1536");
    xa2_pacing_marks(512, 6, 256, &low, &high);
    check(low == 1536 && high == 3072, "marks 512x6 (SDL v17): low=1536 high=3072");

    apu_ring_init(&r, storage, 1024);
    check(apu_ring_queued(&r) == 0, "empty ring queues 0");
    check(apu_ring_pop(&r, out, 512) == 0, "pop from empty is short (0)");

    /* Push/pop across the wrap boundary, in EP periods. */
    submitted = 0;
    for (int p = 0; p < 6; p++) {
        fill(in, 256, p * 256);
        apu_ring_push(&r, in, 256);
        submitted += 256;
    }
    check(apu_ring_queued(&r) == 1024, "overflow caps queued at capacity");
    check(r.dropped == 512, "overflow dropped the oldest 512, counted");
    check(apu_ring_pop(&r, out, 512) == 512 && matches(out, 512, 512),
          "oldest surviving frames pop first, across wrap");
    check(apu_ring_pop(&r, out, 512) == 512 && matches(out, 512, 1024),
          "rest pops in order");
    check(apu_ring_queued(&r) == 0, "drained ring queues 0");
    played = submitted - apu_ring_queued(&r) - r.dropped;
    check(played == 1024, "played = submitted - queued - dropped");

    /* Short pop: what there is, no wait, no invention. */
    fill(in, 256, 5000);
    apu_ring_push(&r, in, 256);
    check(apu_ring_pop(&r, out, 512) == 256 && matches(out, 256, 5000),
          "short pop returns the 256 there are");

    /* Clear: queued timeline discarded at once for pacing, consumer
     * jumps past it on the next pop, played stays put. */
    fill(in, 768, 6000);
    apu_ring_push(&r, in, 768);
    submitted = 768;
    check(apu_ring_clear(&r) == 768, "clear reports the 768 dropped");
    check(apu_ring_queued(&r) == 0, "queued is 0 right after clear");
    check(apu_ring_pop(&r, out, 512) == 0, "consumer pops nothing cleared");
    fill(in, 256, 7000);
    apu_ring_push(&r, in, 256);
    check(apu_ring_pop(&r, out, 256) == 256 && matches(out, 256, 7000),
          "frames pushed after clear play normally");

    /* A push larger than the ring keeps its newest capacity frames. */
    apu_ring_init(&r, storage, 1024);
    fill(in, 2048, 0);
    apu_ring_push(&r, in, 2048);
    check(apu_ring_queued(&r) == 1024 && r.dropped == 1024,
          "oversize push keeps newest 1024, drops counted");
    check(apu_ring_pop(&r, out, 1024) == 1024 && matches(out, 1024, 1024),
          "oversize push content is the newest frames");

    /* Many laps: head/tail counters never confuse queued. */
    apu_ring_init(&r, storage, 1024);
    for (int lap = 0; lap < 100; lap++) {
        fill(in, 256, lap);
        apu_ring_push(&r, in, 256);
        if (apu_ring_pop(&r, out, 256) != 256 || !matches(out, 256, lap))
            break;
        if (lap == 99)
            check(1, "100 push/pop laps keep order and queued");
    }
    check(apu_ring_queued(&r) == 0 && r.dropped == 0,
          "no drops across 100 laps");

    printf(failures ? "FAIL (%d)\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
