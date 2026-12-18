/*
 * xbox_state_service.c - an Xbox title's save states in the console front end (XBA-249, xbox_state.h)
 *
 * The title attaches to recomp_states as console "xbox", slots in <save dir>/xbox-<TITLE ID>, so the in-game
 * menu's Save state / Load state, the quick save / load chords and the slot hotkeys reach xbox_StateSaveSlot /
 * xbox_StateLoadSlot as they reach a console runtime. A state is taken with every guest thread frozen at a
 * kernel call and loads within the run that saved it (xbox_StateLoad: every thread back at the same call), or,
 * when its verdict says so, in a fresh process before the game starts (xbox_StateResume, XBA-250): the automatic
 * slot (« Resume where I left off ») is saved only then, and loaded at start with RECOMP_STATE_RESUME
 * (xbox_StateResumeAtBoot).
 *
 * The callbacks run on whatever thread asked: the UI thread (the menu), this service's thread (the pad's
 * hotkeys: they come from the OHCI controller thread, which a capture holds, so they are queued here). The game
 * may be held by the in-game menu or the background (recomp_lifecycle: the flip parks, and threads waiting on
 * the GPU never reach a kernel call): the hold is lifted for the length of the capture or the load.
 *
 * Rewind (recomp_rewind.h): this thread captures every RECOMP_REWIND_MS (default 500 ms, at least 20 times the
 * last capture's cost so a capture never takes more than 5 % of the time) into an XOR-delta ring of the
 * XBXS blobs, and steps back one capture every 125 ms while the rewind chord is held. It arms on the first pad
 * report (a title playing) or xbox_StateRewindArm, and turns itself off, saying why, when a blob does not fit half
 * the ring's budget or captures fail three times in a row (a thread that never parks would otherwise be frozen
 * for the freeze's timeout at every attempt). RECOMP_REWIND=0: off; RECOMP_REWIND_MB: the ring's budget.
 *
 * POSIX hosts (recomp_states is not built on Windows).
 */
#include "xbox_state.h"
#include "kernel.h"
#include "kernel_park.h"
#include "recomp_stack_switch.h"
#include "platform/host_time.h"
#include "platform/recomp_hotkeys.h"
#include "platform/recomp_lifecycle.h"
#include "platform/recomp_rewind.h"
#include "platform/recomp_states.h"

int xbox_path_is_initialized(void);   /* kernel_path.c */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define OP_TIMEOUT_MS 500u       /* the freeze, and the waits in progress, for a slot */
#define OP_BUSY_WAIT_MS 1500u    /* a slot op colliding with a rewind capture waits for it, then retries */
#define RW_TIMEOUT_MS 20u        /* the freeze for a rewind capture: a stall the player would feel otherwise */
#define RW_STEP_MS 125u
#define RW_MIN_MS 250u
#define RW_FAILS_OFF 3

static char s_dir[1100];
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv;   /* made by cv_init: the service's 20 ms tick counts on the monotonic clock */
static pthread_once_t s_cv_once = PTHREAD_ONCE_INIT;

static void cv_init_once(void)
{
    xbox_HostCondInit(&s_cv);
}

static void cv_init(void)
{
    pthread_once(&s_cv_once, cv_init_once);
}
static uint32_t s_pressed;           /* hotkey actions queued for this thread */
static volatile int s_rw_held, s_armed;

/* Rewind (this thread's, the stats under s_mu). */
static recomp_rewind *s_ring;
static XboxRewindStats s_rw;
static double s_cap_ms_sum, s_step_ms_sum;

static uint64_t now_ms(void)
{
    return xbox_HostNowNs() / 1000000ull;
}

/* ---- The slots ------------------------------------------------------------------------------------------- */

/* The game held by the menu or the background is let go for the length of a capture or a load. A lift, not a
 * resume and a pause of the reasons read before: the menu closing or the app coming back meanwhile would
 * otherwise be undone at the end, and the game left held with nothing to let it go. */
static unsigned unhold(void)
{
    recomp_lifecycle_lift_begin();
    return 1;
}

static void rehold(unsigned r)
{
    (void)r;
    recomp_lifecycle_lift_end();
}

/* XBOX_STATE_* to what the menu shows: the first codes are recomp_states' own; a capture that cannot be taken
 * now (a thread that never parks, busy) is EREFUSED too. */
static int to_recomp(int rc)
{
    if (rc <= 0 && rc >= RECOMP_STATE_EREFUSED)
        return rc;
    if (rc == XBOX_STATE_EFREEZE || rc == XBOX_STATE_EBUSY || rc == XBOX_STATE_EUNSTABLE)
        return RECOMP_STATE_EREFUSED;
    return RECOMP_STATE_EIO;
}

/* XBA-265: why the automatic slot was not written, beside it (<dir>/auto.why, one line), so the launcher can say it
 * on the title's Home; removed when the slot is written. why NULL: remove. */
static void auto_why(const char *slot_path, const char *why)
{
    char path[1210];
    size_t n = strlen(slot_path);
    FILE *f;

    if (n < 3 || n + 2 >= sizeof path)
        return;
    memcpy(path, slot_path, n - 3);            /* ".st" -> ".why" */
    memcpy(path + n - 3, ".why", 5);
    if (!why) {
        remove(path);
        return;
    }
    f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "%s\n", why);
    fclose(f);
}

static int resume_available(int attached, char *why, size_t why_n);

/* One [STATE] line per slot op (never per frame): slot, size, result and the detailed reason, so a shared
 * log names why a load was refused (another build, an earlier run, a freeze timeout, a section) instead of
 * the menu's generic message. mb < 0: unknown (no file). */
static void log_op(const char *op, int slot, const char *mode, double mb, int rc, const char *reason,
                   double freeze_ms, double settle_ms, int threads, int attempts)
{
    fprintf(stderr, "  [STATE] %s slot=%d mode=%s size=%.1f MB result=%d (%s) threads=%d attempts=%d"
                    " freeze=%.0f ms settle=%.0f ms reason=%s\n",
            op, slot, mode, mb, rc, xbox_StateError(rc), threads, attempts, freeze_ms, settle_ms,
            reason && reason[0] ? reason : "-");
    fflush(stderr);
}

static double slot_mb(const char *path)
{
    struct stat sb;
    return stat(path, &sb) == 0 ? (double)sb.st_size / 1048576.0 : -1.0;
}

/* A rewind capture holds the one-capture gate (s_capturing) for its whole blob: a menu save/load landing
 * inside it used to fail at once as « not possible right now ». Wait for that capture to finish and retry
 * the op, bounded; any other refusal is returned as it is. */
static int busy_retry(int rc, const char *reason, uint64_t t0)
{
    /* v31: also the interpreter refusal (a guest thread in code the
     * interpreter runs, e.g. the NV2A kick wait: result=-21 in the
     * v30 log, -8 in the menu): where the thread stands at the
     * freeze instant decides, so wait for it to park in kernel/
     * lifted code and recapture, bounded as below. The rewind
     * already recovers on its next cycle; a one-shot save did not. */
    /* v32: the load re-entry refusal for the same interpreter park
     * point is ECHAIN (-8), not EBUSY; retry it too. Any other -8
     * (earlier run, thread created/ended) has no such reason and
     * is returned as it is. */
    /* v34: also DISPATCH_LEVEL (the v33 log: slot 1 and the auto-resume
     * refused on the first attempt, result=-21, the main thread parked
     * in the NV2A kick wait with IRQL raised). Refusing that instant is
     * correct -- IRQL and the dispatch gate are not in the state -- but
     * where the thread stands a moment later may be capturable, and the
     * menu lift is held for the whole op, so the guest advances between
     * attempts. Same bound as the other transient refusals. */
    if (!reason ||
        !((rc == XBOX_STATE_EBUSY && strstr(reason, "already running")) ||
          ((rc == XBOX_STATE_EBUSY || rc == XBOX_STATE_ECHAIN) &&
           (strstr(reason, "interpreter runs") ||
            strstr(reason, "DISPATCH_LEVEL")))))
        return 0;
    if (now_ms() - t0 >= OP_BUSY_WAIT_MS)
        return 0;
    usleep(50u * 1000u);
    return 1;
}

/* A capture refusal that only says where a thread stood at that instant
 * (DISPATCH_LEVEL, interpreted code, a capture already running): the
 * auto-resume loop spends one of its attempts on it and recaptures,
 * instead of giving up on the first try (v34). */
static int capture_transient(int rc, const char *reason)
{
    return (rc == XBOX_STATE_EBUSY || rc == XBOX_STATE_ECHAIN) && reason &&
           (strstr(reason, "DISPATCH_LEVEL") ||
            strstr(reason, "interpreter runs") ||
            strstr(reason, "already running"));
}

static int op_save(int slot, void *user)
{
    char path[1200];
    XboxStateStats st;
    unsigned held;
    int rc;
    int attempts = 0;
    uint64_t t0 = now_ms();
    (void)user;

    if (recomp_states_slot_path(s_dir, slot, path, sizeof path) != 0)
        return RECOMP_STATE_ESLOT;
    /* v32: the lift spans the whole op, retries included. With the
     * menu holding the game, the main thread parks in the NV2A kick
     * wait inside interpreted code; re-holding between attempts put
     * it back at that same park point, so every retry photographed
     * the same refusal. Lifted, the guest advances between attempts
     * and the next freeze lands at a lifted park point. */
    held = unhold();
retry:
    attempts++;
    memset(&st, 0, sizeof st);
    if (slot == RECOMP_STATE_AUTO) {
        /* The automatic slot is loaded at the next start, in a fresh process (XBA-250): only a state that can be
         * resumed there is written; otherwise the older one goes too (it is not where the player left off).
         * XBA-265: the reason is kept beside it (auto.why) for the launcher. */
        uint8_t *blob = NULL;
        size_t n = 0;
        char why[220];
        if (!resume_available(1, why, sizeof why)) {   /* 1: under recomp_states' lock, see unavailable() */
            /* No capture: it could not be resumed anyway (code without resume entries, no states yet). */
            rc = XBOX_STATE_ECHAIN;
        } else {
            /* v33: a chain that cannot be re-entered in another run
             * (the v32 log: main thread frame 11 entered by a tail
             * jump) may be where the thread stands only for a moment;
             * the menu lift is held for the whole op, so let the guest
             * run and recapture a few times before giving up. The
             * validation itself is unchanged -- a state that still
             * cannot be resumed is still refused, with the reason. */
            {
                int attempt;
                for (attempt = 0; attempt < 4; attempt++) {
                    attempts = attempt + 1;   /* the [STATE] attempts= */
                    if (attempt)
                        usleep(250u * 1000u);
                    free(blob);
                    blob = NULL;
                    n = 0;
                    rc = xbox_StateCapture(OP_TIMEOUT_MS, &blob, &n, &st);
                    if (rc != XBOX_STATE_OK) {
                        /* v34: a transient refusal (DISPATCH_LEVEL in
                         * the kick wait, v33 log) consumes this attempt;
                         * the guest runs during the 250 ms wait and the
                         * next capture may land at a capturable point.
                         * The last attempt's reason is the one kept. */
                        if (capture_transient(rc, st.reason))
                            continue;
                        break;
                    }
                    if (xbox_StateResumable(blob, n, why, sizeof why))
                        break;
                    rc = XBOX_STATE_ECHAIN;
                }
            }
            if (rc == XBOX_STATE_OK) {
                rc = xbox_StateWriteSlot(path, blob, n, NULL, 0, 0);
                st.blob_bytes = n;
                if (rc != XBOX_STATE_OK) {
                    /* Captured and resumable, but not on the disk: say so (why is empty here, and an empty
                     * auto.why reads as « never tried » in the launcher). */
                    snprintf(why, sizeof why, "the state (%.1f MB) could not be written to the save folder",
                             (double)n / 1048576.0);
                    snprintf(st.reason, sizeof st.reason, "%s", why);
                }
            } else if (rc != XBOX_STATE_ECHAIN)
                snprintf(why, sizeof why, "%s%s%s", xbox_StateError(rc), st.reason[0] ? ": " : "", st.reason);
            free(blob);
        }
        if (rc == XBOX_STATE_ECHAIN) {
            snprintf(st.reason, sizeof st.reason, "not resumable in another run: %.160s", why);
            remove(path);
        }
        auto_why(path, rc == XBOX_STATE_OK ? NULL : why);
    } else {
        rc = xbox_StateSaveSlot(path, OP_TIMEOUT_MS, NULL, 0, 0, &st);
    }
    if (busy_retry(rc, st.reason, t0))
        goto retry;
    rehold(held);
    log_op("save", slot, slot == RECOMP_STATE_AUTO ? "auto-resume" : "slot",
           rc == XBOX_STATE_OK ? st.blob_bytes / 1048576.0 : slot_mb(path), rc, st.reason,
           st.freeze_ms, st.settle_ms, st.threads, attempts);
    return to_recomp(rc);
}

static int op_load(int slot, void *user)
{
    char path[1200];
    XboxStateLoadStats st;
    unsigned held;
    int rc, guest_threads;
    int attempts = 0;
    const char *mode;
    uint64_t t0 = now_ms();
    (void)user;

    if (recomp_states_slot_path(s_dir, slot, path, sizeof path) != 0)
        return RECOMP_STATE_ESLOT;
    held = unhold();            /* v32: across retries, as in op_save */
retry:
    attempts++;
    memset(&st, 0, sizeof st);
    {
        /* Before the game started (no guest thread yet, nothing resumed): a fresh process, the state's threads
         * are made again and re-enter their chains (XBA-250). With the game already running the load is
         * same-run only: a state from an earlier run (or another build) is refused there, and the [STATE]
         * line below carries that reason. */
        XboxParkStats ps;
        xbox_ParkStatsGet(&ps, 0);
        guest_threads = ps.threads;
        if (ps.threads == 0 && !xbox_StateResumed()) {
            mode = "resume-fresh-process";
            rc = xbox_StateResumeSlot(path, &st);
        } else {
            mode = "same-run";
            rc = xbox_StateLoadSlot(path, OP_TIMEOUT_MS, &st);
        }
    }
    if (busy_retry(rc, st.reason, t0))
        goto retry;
    rehold(held);
    if (rc == XBOX_STATE_OK) {
        pthread_mutex_lock(&s_mu);
        if (s_ring)
            recomp_rewind_clear(s_ring);   /* what came after the load is not this timeline's past */
        pthread_mutex_unlock(&s_mu);
    }
    log_op("load", slot, mode, slot_mb(path), rc, st.reason, st.freeze_ms, st.settle_ms,
           st.threads ? st.threads : guest_threads, attempts);
    return to_recomp(rc);
}

/* Why no state can be taken now, or NULL. attached: the caller knows the title is attached to recomp_states:
 * op_save / op_load run under the registry's lock (recomp_states.c run_op), where asking it again would wait for
 * that lock for ever. */
static const char *unavailable(int attached, char *buf, size_t buf_n)
{
    XboxParkStats ps;

    xbox_ParkStatsGet(&ps, 0);
    if (!s_dir[0])
        return "no save folder";
    if (!attached && (!recomp_states_available() || strcmp(recomp_states_console(), "xbox") != 0))
        return "the title is not attached to the save states";
    if (recomp_stack_switch_started() > 0)
        return "the title switches stacks (fibers or hand-made contexts): a state cannot hold them";
    if (xbox_ParkDropped() > 0) {
        snprintf(buf, buf_n, "more than %d guest threads at once", XBOX_PARK_MAX_THREADS);
        return buf;
    }
    if (ps.threads == 0)
        return "no guest thread runs yet";
    return NULL;
}

static int resume_available(int attached, char *why, size_t why_n)
{
    char buf[160];
    const char *r = unavailable(attached, buf, sizeof buf);

    if (!r && !xbox_CallSiteCount())
        r = "generated code without resume entries (prepare the title again)";
    if (why && why_n)
        snprintf(why, why_n, "%s", r ? r : "");
    return r == NULL;
}

int xbox_StateAvailable(char *why, size_t why_n)
{
    char buf[160];
    const char *r = unavailable(0, buf, sizeof buf);

    if (why && why_n)
        snprintf(why, why_n, "%s", r ? r : "");
    return r == NULL;
}

int xbox_StateResumeAvailable(char *why, size_t why_n)
{
    return resume_available(0, why, why_n);
}

int xbox_StateResumeAtBoot(void)
{
    char path[1200];
    int rc;

    if (!recomp_states_resume_enabled() || !s_dir[0])
        return 0;
    if (recomp_states_slot_path(s_dir, RECOMP_STATE_AUTO, path, sizeof path) != 0 || access(path, R_OK) != 0)
        return 0;
    rc = recomp_states_resume();
    if (rc == RECOMP_STATE_OK && xbox_StateResumed()) {
        printf("xbox: resumed where the player left off (%s)\n", path);
        fflush(stdout);
        return 1;
    }
    if (xbox_StateResumed()) {
        /* Sections were loaded in part: nothing sane to start from. */
        fprintf(stderr, "  [STATE] resume failed after the threads were made: the game cannot start\n");
        exit(1);
    }
    printf("xbox: the automatic slot was not resumed (%s): the game starts from its beginning\n",
           recomp_states_error(rc));
    fflush(stdout);
    return 0;
}

/* ---- Rewind ---------------------------------------------------------------------------------------------- */

static void rw_off(const char *fmt, const char *a, double b)
{
    pthread_mutex_lock(&s_mu);
    s_rw.on = 0;
    snprintf(s_rw.off_reason, sizeof s_rw.off_reason, fmt, a, b);
    if (s_ring) {
        recomp_rewind_destroy(s_ring);
        s_ring = NULL;
    }
    pthread_mutex_unlock(&s_mu);
    fprintf(stderr, "  [STATE] rewind off: %s\n", s_rw.off_reason);
    fflush(stderr);
}

static int s_fails;

static void rw_capture(void)
{
    XboxStateStats st;
    uint8_t *blob = NULL;
    size_t n = 0;
    uint64_t t0 = xbox_HostNowNs();
    int rc;

    if (recomp_lifecycle_reasons())
        return;                       /* held by the menu or the background: nothing moves */
    rc = xbox_StateCapture(RW_TIMEOUT_MS, &blob, &n, &st);
    if (rc == XBOX_STATE_EBUSY && strstr(st.reason, "already running"))
        return;                       /* a slot save or load: not a failure */
    if (rc != XBOX_STATE_OK) {
        pthread_mutex_lock(&s_mu);
        s_rw.failed++;
        pthread_mutex_unlock(&s_mu);
        if (++s_fails >= RW_FAILS_OFF)
            rw_off("%s (three captures in a row failed)", st.reason, 0);
        return;
    }
    s_fails = 0;
    pthread_mutex_lock(&s_mu);
    if (s_ring && n > recomp_rewind_budget(s_ring) / 2) {
        pthread_mutex_unlock(&s_mu);
        free(blob);
        rw_off("a state of %s%.1f MB does not fit half the ring (RECOMP_REWIND_MB raises it)", "",
               n / 1048576.0);
        return;
    }
    if (s_ring && recomp_rewind_push(s_ring, blob, n) == 0) {
        double ms = (double)(xbox_HostNowNs() - t0) / 1e6;
        s_rw.captures++;
        s_cap_ms_sum += ms;
        if (ms > s_rw.capture_ms_max)
            s_rw.capture_ms_max = ms;
        s_rw.capture_ms_avg = s_cap_ms_sum / (double)s_rw.captures;
        s_rw.blob_bytes = n;
        s_rw.ring_bytes = recomp_rewind_bytes(s_ring);
        s_rw.ring_count = recomp_rewind_count(s_ring);
    }
    pthread_mutex_unlock(&s_mu);
    free(blob);
}

/* One capture back: the newest is loaded, then dropped unless it is the last (as recomp_rewinder_step). */
static void rw_step(void)
{
    XboxStateLoadStats st;
    const uint8_t *top;
    uint8_t *copy;
    size_t n = 0;
    uint64_t t0 = xbox_HostNowNs();
    int rc;

    pthread_mutex_lock(&s_mu);
    top = s_ring ? recomp_rewind_top(s_ring, &n) : NULL;
    copy = top ? (uint8_t *)malloc(n) : NULL;
    if (copy)
        memcpy(copy, top, n);
    pthread_mutex_unlock(&s_mu);
    if (!copy)
        return;
    rc = xbox_StateLoad(copy, n, OP_TIMEOUT_MS, &st);
    free(copy);
    pthread_mutex_lock(&s_mu);
    if (rc == XBOX_STATE_OK) {
        s_rw.steps++;
        s_step_ms_sum += (double)(xbox_HostNowNs() - t0) / 1e6;
        s_rw.step_ms_avg = s_step_ms_sum / (double)s_rw.steps;
        if (s_ring && recomp_rewind_count(s_ring) > 1)
            recomp_rewind_pop(s_ring);
    } else if (s_ring) {
        /* The game moved on to where that capture cannot load (another chain): the past before it neither. */
        recomp_rewind_clear(s_ring);
    }
    if (s_ring) {
        s_rw.ring_bytes = recomp_rewind_bytes(s_ring);
        s_rw.ring_count = recomp_rewind_count(s_ring);
    }
    pthread_mutex_unlock(&s_mu);
}

static int rw_interval_ms(void)
{
    static int base = -1;
    int ms;
    if (base < 0) {
        const char *e = getenv("RECOMP_REWIND_MS");
        base = e && atoi(e) > 0 ? atoi(e) : 500;
        if (base < (int)RW_MIN_MS)
            base = (int)RW_MIN_MS;
    }
    ms = base;
    pthread_mutex_lock(&s_mu);
    if (s_rw.capture_ms_avg * 20.0 > (double)ms)
        ms = (int)(s_rw.capture_ms_avg * 20.0);
    pthread_mutex_unlock(&s_mu);
    return ms;
}

/* ---- The service's thread -------------------------------------------------------------------------------- */

static void *service_main(void *arg)
{
    uint64_t last_cap = 0, last_step = 0;
    int was_held = 0;
    (void)arg;

    for (;;) {
        uint32_t pressed;
        int held;

        pthread_mutex_lock(&s_mu);
        if (!s_pressed)
            xbox_HostCondWaitNs(&s_cv, &s_mu, 20u * 1000000u);
        pressed = s_pressed;
        s_pressed = 0;
        pthread_mutex_unlock(&s_mu);

        if (pressed)
            recomp_hotkeys_run(pressed);   /* quick save / load, slots: recomp_states, on this thread */

        if (!s_rw.on || !s_armed)
            continue;
        held = s_rw_held;
        if (held != was_held) {
            fprintf(stderr, "  [STATE] rewind %s\n", held ? "starts" : "ends");
            fflush(stderr);
            was_held = held;
            last_cap = now_ms();        /* playing on: the next capture a full interval after the last step */
        }
        if (held) {
            if (now_ms() - last_step >= RW_STEP_MS) {
                last_step = now_ms();
                rw_step();
            }
        } else if (now_ms() - last_cap >= (uint64_t)rw_interval_ms()) {
            last_cap = now_ms();
            rw_capture();
        }
    }
    return NULL;
}

void xbox_StateServiceHotkeys(uint32_t pressed, int rewind_held)
{
    s_armed = 1;
    s_rw_held = rewind_held;
    if (!pressed)
        return;
    cv_init();
    pthread_mutex_lock(&s_mu);
    s_pressed |= pressed;
    pthread_cond_signal(&s_cv);
    pthread_mutex_unlock(&s_mu);
}

void xbox_StateRewindArm(void)
{
    s_armed = 1;
}

void xbox_StateRewindStats(XboxRewindStats *out)
{
    pthread_mutex_lock(&s_mu);
    *out = s_rw;
    pthread_mutex_unlock(&s_mu);
}

void xbox_StateServiceStart(void)
{
    static int started;
    recomp_rewind_cfg cfg;
    recomp_state_ops ops;
    const char *save;
    pthread_t t;

    /* Again once the paths are there (a host that sets them after the bridge): the attach only. */
    if (started && s_dir[0])
        return;
    save = xbox_path_is_initialized() ? xbox_path_save_dir_utf8() : NULL;
    if (!save || !*save || snprintf(s_dir, sizeof s_dir, "%s/xbox-%08X", save, xbox_path_title_id())
                                >= (int)sizeof s_dir)
        s_dir[0] = 0;
    memset(&ops, 0, sizeof ops);
    ops.console = "xbox";
    ops.save = op_save;
    ops.load = op_load;
    recomp_states_attach(&ops, s_dir);
    if (started)
        return;
    started = 1;

    recomp_rewind_config("xbox", &cfg);
    memset(&s_rw, 0, sizeof s_rw);
    if (cfg.on) {
        s_ring = recomp_rewind_create(cfg.budget);
        s_rw.on = s_ring != NULL;
    }
    fprintf(stderr, "  [STATE] save states %s%s; rewind %s (%zu MB ring, a capture every %d ms or more, from the"
                    " first pad report)\n", s_dir[0] ? "in " : "off (no save dir)", s_dir,
            s_rw.on ? "on" : "off", cfg.budget >> 20, rw_interval_ms());
    fflush(stderr);
    cv_init();
    if (pthread_create(&t, NULL, service_main, NULL) == 0)
        pthread_detach(t);
}
