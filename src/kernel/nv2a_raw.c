/*
 * Raw NV2A method tap (v23, hakuX transplant foundation): registry,
 * counters and the anti-flood flow log. See nv2a_raw_backend.h for the
 * contract and the cut decision (executor kept, raw back end beside it).
 */
#include "nv2a_raw_backend.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

const Nv2aRawBackend *nv2a_raw_active;
int nv2a_raw_draws_flag;

/* The executor's late back end (weak: host tests link this file alone,
 * and there no late back end exists). */
extern int nv2a_pb_exec_late_draws(void) __attribute__((weak));

static Nv2aRawStats s_stats;
static Nv2aRawStats s_window;       /* counts at the last log line */
static uint64_t s_window_start_ms;
static uint32_t s_since_check;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int nv2a_raw_register(const Nv2aRawBackend *backend)
{
    if (!backend) {
        nv2a_raw_active = 0;
        nv2a_raw_draws_flag = 0;
        return 1;
    }
    if (nv2a_raw_active) {
        fprintf(stderr, "  [GPUHAKUX] raw back end %s refused: %s already"
                        " registered (mutually exclusive)\n",
                backend->name ? backend->name : "?", nv2a_raw_active->name);
        return 0;
    }
    if ((backend->caps & NV2A_RAW_CAP_DRAW) && !backend->present) {
        fprintf(stderr, "  [GPUHAKUX] raw back end %s refused: CAP_DRAW"
                        " without a present hook would black-screen\n",
                backend->name ? backend->name : "?");
        return 0;
    }
    if ((backend->caps & NV2A_RAW_CAP_DRAW) && nv2a_pb_exec_late_draws
            && nv2a_pb_exec_late_draws()) {
        fprintf(stderr, "  [GPUHAKUX] raw back end %s refused: CAP_DRAW"
                        " while the late back end draws (exclusive)\n",
                backend->name ? backend->name : "?");
        return 0;
    }
    memset(&s_stats, 0, sizeof s_stats);
    memset(&s_window, 0, sizeof s_window);
    s_window_start_ms = now_ms();
    s_since_check = 0;
    nv2a_raw_active = backend;
    nv2a_raw_draws_flag = (backend->caps & NV2A_RAW_CAP_DRAW) != 0;
    fprintf(stderr, "  [GPUHAKUX] raw tap registered: %s caps=%s"
                    " (executor keeps side effects%s)\n",
            backend->name ? backend->name : "?",
            nv2a_raw_draws_flag ? "draw" : "observe",
            nv2a_raw_draws_flag ? ", raw back end draws, executor dispatch"
                                  " suppressed" : ", late back end draws");
    return 1;
}

const Nv2aRawBackend *nv2a_raw_registered(void)
{
    return nv2a_raw_active;
}

/* One line per >=10 s window, rates per second: proof the raw stream
 * flows (and how much of it is constants/inline data), never a flood. */
static void maybe_log(void)
{
    uint64_t t = now_ms(), dt = t - s_window_start_ms;
    double s;
    if (dt < 10000)
        return;
    s = (double)dt / 1000.0;
    fprintf(stderr,
        "  [GPUHAKUX] tap %.0f methods/s (subch0 %.0f subch1 %.0f"
        " subch2 %.0f subch3 %.0f subch4-7 %.0f) const %.0f/s prog %.0f/s"
        " inline %.0f/s begin_end %.0f/s surface %.0f/s other %.0f/s"
        " flips %.1f/s total %llu\n",
        (double)(s_stats.methods - s_window.methods) / s,
        (double)(s_stats.per_subch[0] - s_window.per_subch[0]) / s,
        (double)(s_stats.per_subch[1] - s_window.per_subch[1]) / s,
        (double)(s_stats.per_subch[2] - s_window.per_subch[2]) / s,
        (double)(s_stats.per_subch[3] - s_window.per_subch[3]) / s,
        (double)(s_stats.per_subch[4] + s_stats.per_subch[5]
                 + s_stats.per_subch[6] + s_stats.per_subch[7]
                 - s_window.per_subch[4] - s_window.per_subch[5]
                 - s_window.per_subch[6] - s_window.per_subch[7]) / s,
        (double)(s_stats.constants - s_window.constants) / s,
        (double)(s_stats.program - s_window.program) / s,
        (double)(s_stats.inline_array - s_window.inline_array) / s,
        (double)(s_stats.begin_end - s_window.begin_end) / s,
        (double)(s_stats.surface - s_window.surface) / s,
        (double)(s_stats.other - s_window.other) / s,
        (double)(s_stats.flips - s_window.flips) / s,
        (unsigned long long)s_stats.methods);
    s_window = s_stats;
    s_window_start_ms = t;
}

void nv2a_raw_tap_slow(uint32_t subch, uint32_t method, uint32_t param)
{
    s_stats.methods++;
    s_stats.per_subch[subch & 7]++;
    if (method >= 0x0B80u && method < 0x0C00u)
        s_stats.constants++;
    else if (method >= 0x0B00u && method < 0x0B80u)
        s_stats.program++;
    else if (method == 0x1818u)
        s_stats.inline_array++;
    else if (method == 0x17FCu)
        s_stats.begin_end++;
    else if (method >= 0x0200u && method <= 0x021Cu)
        s_stats.surface++;
    else
        s_stats.other++;
    if (nv2a_raw_active && nv2a_raw_active->method)
        nv2a_raw_active->method(subch, method, param);
    if (++s_since_check >= 8192) {
        s_since_check = 0;
        maybe_log();
    }
}

void nv2a_raw_flip(void)
{
    if (!nv2a_raw_active)
        return;
    s_stats.flips++;
    if (nv2a_raw_active->flip)
        nv2a_raw_active->flip();
    maybe_log();
}

void nv2a_raw_state(int op)
{
    if (nv2a_raw_active && nv2a_raw_active->state)
        nv2a_raw_active->state(op);
}

void nv2a_raw_idle(void)
{
    if (nv2a_raw_active && nv2a_raw_active->idle)
        nv2a_raw_active->idle();
}

void nv2a_raw_sync_point(int why)
{
    if (nv2a_raw_active && nv2a_raw_active->sync_point)
        nv2a_raw_active->sync_point(why);
}

int nv2a_raw_semaphore_release(uint32_t va, uint32_t value)
{
    if (nv2a_raw_draws_flag && nv2a_raw_active
            && nv2a_raw_active->semaphore_release)
        return nv2a_raw_active->semaphore_release(va, value);
    return 0;
}

int nv2a_raw_report(uint32_t at, uint64_t stamp, uint32_t count)
{
    if (nv2a_raw_draws_flag && nv2a_raw_active && nv2a_raw_active->report)
        return nv2a_raw_active->report(at, stamp, count);
    return 0;
}

int nv2a_raw_present(const Nv2aPresentSurface *now, int sync,
                     Nv2aPresentSurface *ready)
{
    if (nv2a_raw_draws_flag && nv2a_raw_active && nv2a_raw_active->present)
        return nv2a_raw_active->present(now, sync, ready);
    return 0;
}

void nv2a_raw_stats(Nv2aRawStats *out)
{
    *out = s_stats;
}
