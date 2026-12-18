/*
 * apu_ring.h -- the single-producer/single-consumer ring behind the AAudio
 * output (apu_aaudio.c, v34).
 *
 * Adapted from hakuX's APU output (native/dev/apu/out.c at a6183db,
 * GPL-3.0-or-later; see NOTICE): the frame thread pushes each EP period
 * (256 stereo frames) and AAudio's data callback drains it, so the ring is
 * two counters -- the producer publishes its writes with the head
 * (release), the callback its reads with the tail.
 *
 * Two differences from hakuX's, both for the xa2_* contract this runtime
 * already had (apu_xaudio2.h): a push is never refused and never asserts,
 * so a push that would overflow drops the oldest frames instead (counted);
 * and xa2_clear (a save state was loaded) must be callable from a thread
 * that is neither producer nor consumer, so it only raises clear_to and
 * the consumer jumps its tail there on the next pop. queued() already
 * discounts the cleared part, so pacing and samples_played see the clear
 * at once.
 *
 * Header-only and free of platform calls so tests/apu_ring can exercise
 * wrap, short pops, clear and the pacing marks on the host.
 */
#ifndef APU_RING_H
#define APU_RING_H

#include <stdint.h>
#include <string.h>

typedef struct {
    int16_t *buf;              /* cap stereo frames */
    uint32_t cap;              /* frames */
    uint64_t head;             /* frames written (producer) */
    uint64_t tail;             /* frames read (consumer) */
    uint64_t clear_to;         /* frames before this are dropped */
    uint64_t dropped;          /* frames dropped: overflow + clear */
} ApuRing;

static inline uint64_t apu_ring_ld(const uint64_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void apu_ring_st(uint64_t *p, uint64_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static inline void apu_ring_init(ApuRing *r, int16_t *buf, uint32_t cap_frames)
{
    r->buf = buf;
    r->cap = cap_frames;
    r->head = r->tail = r->clear_to = r->dropped = 0;
}

/* Frames queued and not yet played (the cleared part already discounted). */
static inline uint64_t apu_ring_queued(const ApuRing *r)
{
    uint64_t head = apu_ring_ld(&r->head);
    uint64_t tail = apu_ring_ld(&r->tail);
    uint64_t clear_to = apu_ring_ld(&r->clear_to);
    uint64_t from = tail > clear_to ? tail : clear_to;
    return head > from ? head - from : 0;
}

/* Producer: append n stereo frames, never refusing. What does not fit
 * drops the oldest queued frames (counted in dropped). */
static inline void apu_ring_push(ApuRing *r, const int16_t *samples, int n)
{
    uint64_t head, tail, clear_to, from;
    uint32_t at, first;

    if (n <= 0 || !r->buf || !r->cap)
        return;
    if ((uint32_t)n > r->cap) {          /* keep only the newest cap frames */
        samples += 2 * (n - (int)r->cap);
        __atomic_add_fetch(&r->dropped, (uint64_t)(n - (int)r->cap),
                           __ATOMIC_RELAXED);
        n = (int)r->cap;
    }
    head = r->head;                      /* only the producer writes head */
    tail = apu_ring_ld(&r->tail);
    clear_to = apu_ring_ld(&r->clear_to);
    from = tail > clear_to ? tail : clear_to;
    if (head + (uint64_t)n - from > r->cap) {
        uint64_t drop_to = head + (uint64_t)n - r->cap;
        __atomic_add_fetch(&r->dropped, drop_to - from, __ATOMIC_RELAXED);
        apu_ring_st(&r->clear_to, drop_to);
    }
    at = (uint32_t)(head % r->cap);
    first = (uint32_t)n < r->cap - at ? (uint32_t)n : r->cap - at;
    memcpy(r->buf + 2 * at, samples, first * 2 * sizeof(int16_t));
    memcpy(r->buf, samples + 2 * first,
           ((uint32_t)n - first) * 2 * sizeof(int16_t));
    apu_ring_st(&r->head, head + (uint64_t)n);
}

/* Consumer: take up to n stereo frames, return how many there were. Never
 * waits; the caller pads a short pop with silence. */
static inline int apu_ring_pop(ApuRing *r, int16_t *out, int n)
{
    uint64_t tail = r->tail;             /* only the consumer writes tail */
    uint64_t clear_to = apu_ring_ld(&r->clear_to);
    uint64_t avail;
    uint32_t at, first, got;

    if (tail < clear_to)
        tail = clear_to;
    avail = apu_ring_ld(&r->head) - tail;
    got = (uint64_t)n < avail ? (uint32_t)n : (uint32_t)avail;
    at = (uint32_t)(tail % r->cap);
    first = got < r->cap - at ? got : r->cap - at;
    memcpy(out, r->buf + 2 * at, first * 2 * sizeof(int16_t));
    memcpy(out + 2 * first, r->buf,
           (got - first) * 2 * sizeof(int16_t));
    apu_ring_st(&r->tail, tail + got);
    return (int)got;
}

/* Drop everything queued (xa2_clear). Returns the frames dropped, so the
 * caller can keep samples_played where it was. Any thread. */
static inline uint64_t apu_ring_clear(ApuRing *r)
{
    uint64_t queued = apu_ring_queued(r);
    uint64_t head = apu_ring_ld(&r->head);
    uint64_t clear_to = apu_ring_ld(&r->clear_to);

    if (head > clear_to)
        apu_ring_st(&r->clear_to, head);
    __atomic_add_fetch(&r->dropped, queued, __ATOMIC_RELAXED);
    return queued;
}

#endif /* APU_RING_H */
