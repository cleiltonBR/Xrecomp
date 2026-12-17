/*
 * kernel_sync.c - Xbox Synchronization Primitives
 *
 * Implements events, semaphores, wait functions, kernel timers, and DPCs
 * using Win32 synchronization objects.
 *
 * Xbox synchronization model:
 *   - Events: notification (manual-reset) or synchronization (auto-reset)
 *   - Semaphores: standard counting semaphores
 *   - Wait functions: single and multiple, with optional timeout
 *   - Timers: kernel timers with optional DPC callback on expiry
 *   - DPCs: deferred procedure calls, executed via thread pool on Windows
 *
 * Time values use NT 100-nanosecond units (negative = relative).
 */

#include "kernel.h"
#include "guest_clock.h"   /* fast-forward: guest spans on the host (XBA-240) */
#include "kernel_park.h"   /* frozen time (WP-1) */
#include "xbox_memory_layout.h"   /* RECOMP_TLS */
#include "usb/ohci.h"      /* the controller's lateness, for the expired-wait line (WP-4) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Helper: Convert NT 100ns interval to Win32 milliseconds
 *
 * NT time intervals:
 *   - Negative = relative (most common), in 100ns units
 *   - Positive = absolute FILETIME
 *   - NULL = infinite wait
 * ============================================================================ */

static DWORD xbox_nt_timeout_to_ms(PLARGE_INTEGER Timeout)
{
    if (!Timeout)
        return INFINITE;

    if (Timeout->QuadPart == 0)
        return 0;

    /* XBA-240: a guest span, so it is the speed's share of it on the host
     * (xbox_GuestClockHostMs: as is at speed 1), and an absolute time is
     * against the guest's clock. */
    if (Timeout->QuadPart < 0) {
        /* Relative: negative 100ns units */
        LONGLONG relative_100ns = -Timeout->QuadPart;
        DWORD ms = (DWORD)(relative_100ns / 10000);
        if (ms == 0 && relative_100ns > 0)
            ms = 1;
        return xbox_GuestClockHostMs(ms);
    }

    /* Absolute: compute delta from now */
    LARGE_INTEGER now;
    GetSystemTimeAsFileTime((LPFILETIME)&now);
    now.QuadPart += (LONGLONG)xbox_GuestClockExtraUnits(10000000u);
    LONGLONG diff = Timeout->QuadPart - now.QuadPart;
    if (diff <= 0)
        return 0;
    return xbox_GuestClockHostMs((DWORD)(diff / 10000));
}

/* ============================================================================
 * Events
 *
 * Xbox event types:
 *   XboxNotificationEvent (0) = manual-reset (Win32: TRUE)
 *   XboxSynchronizationEvent (1) = auto-reset (Win32: FALSE)
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtCreateEvent(
    PHANDLE EventHandle,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    ULONG EventType,
    BOOLEAN InitialState)
{
    HANDLE hEvent;
    BOOL bManualReset;

    (void)ObjectAttributes;

    if (!EventHandle)
        return STATUS_INVALID_PARAMETER;

    /* XboxNotificationEvent = manual-reset, XboxSynchronizationEvent = auto-reset */
    bManualReset = (EventType == XboxNotificationEvent) ? TRUE : FALSE;

    hEvent = CreateEventW(NULL, bManualReset, InitialState, NULL);
    if (!hEvent) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtCreateEvent: CreateEventW failed (error %u)", GetLastError());
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *EventHandle = hEvent;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "NtCreateEvent: handle=%p, type=%s, initial=%d",
        hEvent, bManualReset ? "notification" : "synchronization", InitialState);

    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtSetEvent(HANDLE EventHandle, PLONG PreviousState)
{
    if (PreviousState)
        *PreviousState = 0; /* We don't track previous state */

    if (!SetEvent(EventHandle)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtSetEvent: SetEvent failed for handle %p (error %u)",
            EventHandle, GetLastError());
        return STATUS_INVALID_HANDLE;
    }

    return STATUS_SUCCESS;
}

/*
 * KeSetEvent - kernel-mode event signal.
 * On Xbox, this is the kernel-mode equivalent of NtSetEvent.
 * The Object parameter is treated as a Win32 event HANDLE.
 * Returns the previous signal state.
 */
LONG __stdcall xbox_KeSetEvent(PVOID Event, LONG Increment, BOOLEAN Wait)
{
    HANDLE hEvent = (HANDLE)Event;

    (void)Increment;
    (void)Wait;

    /* We can't easily query previous state, so just set and return 0 */
    SetEvent(hEvent);
    return 0;
}

/* ============================================================================
 * Semaphores
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtCreateSemaphore(
    PHANDLE SemaphoreHandle,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    LONG InitialCount,
    LONG MaximumCount)
{
    HANDLE hSemaphore;

    (void)ObjectAttributes;

    if (!SemaphoreHandle)
        return STATUS_INVALID_PARAMETER;

    hSemaphore = CreateSemaphoreW(NULL, InitialCount, MaximumCount, NULL);
    if (!hSemaphore) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtCreateSemaphore: CreateSemaphoreW failed (error %u)", GetLastError());
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *SemaphoreHandle = hSemaphore;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "NtCreateSemaphore: handle=%p, initial=%d, max=%d",
        hSemaphore, InitialCount, MaximumCount);

    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReleaseSemaphore(
    HANDLE SemaphoreHandle,
    LONG ReleaseCount,
    PLONG PreviousCount)
{
    if (!ReleaseSemaphore(SemaphoreHandle, ReleaseCount, PreviousCount)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtReleaseSemaphore: failed for handle %p (error %u)",
            SemaphoreHandle, GetLastError());
        return STATUS_INVALID_HANDLE;
    }

    return STATUS_SUCCESS;
}

/* ============================================================================
 * Wait Functions
 * ============================================================================ */

/*
 * Map Win32 WaitFor* return codes to NTSTATUS.
 */
static NTSTATUS xbox_wait_result_to_ntstatus(DWORD result, ULONG count)
{
    if (result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + count)
        return (NTSTATUS)(STATUS_SUCCESS + (result - WAIT_OBJECT_0));

    switch (result) {
        case WAIT_TIMEOUT:          return STATUS_TIMEOUT;
        case WAIT_IO_COMPLETION:    return STATUS_ALERTED;
        case WAIT_ABANDONED_0:      return STATUS_ABANDONED;
        case WAIT_FAILED:           return STATUS_UNSUCCESSFUL;
        default:                    return STATUS_UNSUCCESSFUL;
    }
}

/*
 * RECOMP_WAIT_LOG=1: a debug aid, off by default. Logs each single-object wait
 * that timed out or lasted at least 500 ms, with the thread, handle, timeout and
 * result. It changes no wait's behaviour; it only adds a stderr line after the
 * wait. Use it to see what a title is blocked on.
 */
static int wait_log_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_WAIT_LOG");
        on = e && strcmp(e, "0") != 0;
    }
    return on;
}

static void wait_log(const char *who, HANDLE h, DWORD ms, DWORD result,
                     ULONGLONG t0)
{
    ULONGLONG waited = GetTickCount64() - t0;
    if (result != WAIT_TIMEOUT && waited < 500)
        return;
    fprintf(stderr, "  [WAIT] %s tid=%lu handle=%p timeout=%lu ms result=%lu waited=%llu ms\n",
            who, (unsigned long)GetCurrentThreadId(), (void *)h,
            (unsigned long)ms, (unsigned long)result, (unsigned long long)waited);
}

/* ============================================================================
 * Frozen time does not count against a guest timeout (WP-1 of the KOTOR pad report)
 *
 * A save-state or rewind capture freezes every guest thread (xbox_ParkFreeze) and holds the device threads
 * (xbox_DevStateFreeze): the guest's machine stands still. A guest thread already inside a timed wait is
 * parked there, and its host wait goes on counting: XAPI waits 50 ms for a USB control transfer, a first
 * capture on a slow host holds the OHCI controller longer than that, and the wait expires against hardware
 * that was stopped (KOTOR then closes the pad). So a timed wait from a guest thread that expired:
 *   1. waits out a freeze still in force (xbox_ParkWaitThaw: it stays inside its call, its park record
 *      unchanged, so the capture needs no second attempt);
 *   2. waits again for the frozen time that fell inside it, capped at its own timeout;
 *   3. repeats until a timeout with less than 1 ms of frozen time in it (FROZEN_ROUNDS at most).
 * A freeze that lets waits expire (a same-run load's settle, xbox_ParkFreezeLetWaitsExpire) and a thread not
 * parked (a wait inside a routine a bridge runs) end at their host timeout, as before. Untimed and zero-timeout
 * waits are untouched. KeSetTimer is not covered. RECOMP_WAIT_FROZEN=0 turns it off (A/B, the KOTOR
 * reproduction with RECOMP_STATE_CAPTURE_STALL_MS).
 * ============================================================================ */
#define FROZEN_ROUNDS   8
#define FROZEN_MIN_NS   1000000ull    /* less frozen time than this in a timeout: a real one */
#define THAW_WAIT_MS    5000u         /* a freeze that lasts longer than this is a stuck freezer */

static int frozen_waits_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_WAIT_FROZEN");
        on = !(e && *e == '0');
    }
    return on;
}

extern RECOMP_TLS uint32_t g_xbox_kernel_caller;

/* WP-4: one line when a timed guest wait expired while a freeze overlapped it, or with the OHCI controller
 * thread held or overdue (the two ways a wait for a USB transfer expires without the guest's fault). The first
 * 10, then every 64th. who NULL: a delay, which always expires. */
static void expired_note(const char *who, HANDLE h, DWORD ms, uint64_t frozen_ns, int rounds)
{
    static volatile LONG n;
    uint32_t late_ms = 0;
    int late;
    LONG k;

    if (!who)
        return;   /* before xbox_OhciControllerLate: it reads the clock, and a delay expires every time */
    late = xbox_OhciControllerLate(&late_ms);
    if (frozen_ns < FROZEN_MIN_NS && late <= 0)
        return;
    k = InterlockedIncrement(&n);
    if (k > 10 && (k & 63) != 0)
        return;
    fprintf(stderr, "  [WAIT] %s expired: handle %p from 0x%08X, timeout %lu ms, frozen %.1f ms in it (%d extension%s)"
                    "%s%s; OHCI controller %s, last pass %u ms ago [%ld so far]\n",
            who, (void *)h, g_xbox_kernel_caller, (unsigned long)ms, (double)frozen_ns / 1e6, rounds,
            rounds == 1 ? "" : "s", frozen_waits_on() ? "" : ", RECOMP_WAIT_FROZEN=0",
            xbox_ParkFreezeInForce() ? ", a freeze in force" : "",
            late == 2 ? "held" : late == 1 ? "overdue" : late == 0 ? "on time" : "not running", late_ms, (long)k);
    fflush(stderr);
}

DWORD xbox_GuestTimedWait(DWORD (*wait)(void *ctx, DWORD ms), void *ctx, DWORD ms, const char *who, HANDLE h)
{
    uint64_t f0, frozen = 0;
    DWORD r, remaining = ms;
    int rounds = 0;

    if (ms == 0 || !xbox_ParkThisThreadIsGuest())
        return wait(ctx, ms);
    /* v33: guest waits run in 50 ms slices so a same-run load can wake
     * a thread parked in an untimed wait on an event only another guest
     * thread signals (xbox_ParkAbandonWait): while frozen that signal
     * can never come, and the load refused every time. The slice only
     * re-waits on WAIT_TIMEOUT, so signal consumption, wait-all/any and
     * alertable APC delivery keep their meaning; the abandon return is
     * internal (the load restores the thread's registers before the
     * thaw, so the guest never sees it). */
    f0 = xbox_ParkFrozenNs();
    for (;;) {
        DWORD slice;
        if (xbox_ParkWaitAbandoned())
            return XBOX_WAIT_LOAD_ABANDON;
        slice = remaining == INFINITE || remaining > 50 ? 50 : remaining;
        r = wait(ctx, slice);
        if (xbox_ParkWaitAbandoned())
            return XBOX_WAIT_LOAD_ABANDON;
        if (r != WAIT_TIMEOUT)
            return r;
        if (remaining == INFINITE)
            continue;
        remaining -= slice;
        if (remaining)
            continue;
        /* The guest timeout ran out: give back frozen time (WP-1). */
        if (!frozen_waits_on() || rounds >= FROZEN_ROUNDS)
            break;
        {
            uint64_t f1, d;
            xbox_ParkWaitThaw(THAW_WAIT_MS);
            if (xbox_ParkFreezeInForce())
                break;                  /* let expire, not parked, or a stuck freezer: as before */
            f1 = xbox_ParkFrozenNs();
            d = f1 - f0;
            if (d < FROZEN_MIN_NS)
                break;
            frozen += d;
            f0 = f1;
            remaining = (DWORD)((d + 999999ull) / 1000000ull);
            if (remaining > ms)
                remaining = ms;
            rounds++;
        }
    }
    if (who)   /* a delay (who NULL) always expires: nothing to note */
        expired_note(who, h, ms, frozen + (xbox_ParkFrozenNs() - f0), rounds);
    return WAIT_TIMEOUT;
}

typedef struct { HANDLE h; BOOL alertable; } WaitOne;
typedef struct { DWORD count; const HANDLE *h; BOOL all, alertable; } WaitMany;

static DWORD wait_one(void *ctx, DWORD ms)
{
    WaitOne *w = (WaitOne *)ctx;
    return WaitForSingleObjectEx(w->h, ms, w->alertable);
}

static DWORD wait_many(void *ctx, DWORD ms)
{
    WaitMany *w = (WaitMany *)ctx;
    return WaitForMultipleObjectsEx(w->count, w->h, w->all, ms, w->alertable);
}

static DWORD guest_wait_one(const char *who, HANDLE h, DWORD ms, BOOL alertable)
{
    WaitOne w;
    w.h = h;
    w.alertable = alertable;
    return xbox_GuestTimedWait(wait_one, &w, ms, who, h);
}

static DWORD guest_wait_many(const char *who, DWORD count, const HANDLE *h, BOOL all, DWORD ms, BOOL alertable)
{
    WaitMany w;
    w.count = count;
    w.h = h;
    w.all = all;
    w.alertable = alertable;
    return xbox_GuestTimedWait(wait_many, &w, ms, who, count ? h[0] : NULL);
}

NTSTATUS __stdcall xbox_NtWaitForSingleObject(
    HANDLE Handle,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout)
{
    DWORD ms = xbox_nt_timeout_to_ms(Timeout);
    ULONGLONG t0 = wait_log_on() ? GetTickCount64() : 0;
    DWORD result = guest_wait_one("NtWaitForSingleObject", Handle, ms, Alertable);
    if (wait_log_on())
        wait_log("NtWaitForSingleObject", Handle, ms, result, t0);
    return xbox_wait_result_to_ntstatus(result, 1);
}

NTSTATUS __stdcall xbox_NtWaitForSingleObjectEx(
    HANDLE Handle,
    KPROCESSOR_MODE WaitMode,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout)
{
    DWORD ms = xbox_nt_timeout_to_ms(Timeout);
    DWORD result;

    /*
     * Same as NtWaitForSingleObject but with an explicit wait mode. We run
     * everything in one host process with no kernel/user split, so WaitMode
     * has nothing to select and is ignored.
     */
    (void)WaitMode;

    ULONGLONG t0 = wait_log_on() ? GetTickCount64() : 0;
    result = guest_wait_one("NtWaitForSingleObjectEx", Handle, ms, Alertable);
    if (wait_log_on())
        wait_log("NtWaitForSingleObjectEx", Handle, ms, result, t0);
    return xbox_wait_result_to_ntstatus(result, 1);
}

NTSTATUS __stdcall xbox_NtWaitForMultipleObjectsEx(
    ULONG Count,
    HANDLE Handles[],
    ULONG WaitType,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout)
{
    DWORD ms = xbox_nt_timeout_to_ms(Timeout);
    BOOL bWaitAll;
    DWORD result;

    /* WaitType: 0 = WaitAll, 1 = WaitAny (matches NT definitions) */
    bWaitAll = (WaitType == 0) ? TRUE : FALSE;

    result = guest_wait_many("NtWaitForMultipleObjectsEx", Count, Handles, bWaitAll, ms, Alertable);
    return xbox_wait_result_to_ntstatus(result, Count);
}

/*
 * KeWaitForSingleObject - kernel-mode wait on a dispatcher object.
 * On Xbox, Objects can be events, timers, threads, etc.
 * We treat the object pointer as a Win32 HANDLE.
 */
NTSTATUS __stdcall xbox_KeWaitForSingleObject(
    PVOID Object,
    ULONG WaitReason,
    KPROCESSOR_MODE WaitMode,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout)
{
    (void)WaitReason;
    (void)WaitMode;

    /* Object is the host handle the bridge resolved for the dispatcher object
     * (ke_guest_event / ke_shadow / a handle token), not the guest KEVENT
     * address. An unresolved object arrives as a value the shim does not know,
     * and the wait fails with STATUS_UNSUCCESSFUL -- which is what a title sees
     * on Win32 for a handle that is not one, and what BlockOnTime-style loops
     * are written against. It must not be dereferenced to find that out. */
    HANDLE hObject = (HANDLE)Object;
    DWORD ms = xbox_nt_timeout_to_ms(Timeout);
    ULONGLONG t0 = wait_log_on() ? GetTickCount64() : 0;
    DWORD result = guest_wait_one("KeWaitForSingleObject", hObject, ms, Alertable);
    if (wait_log_on())
        wait_log("KeWaitForSingleObject", hObject, ms, result, t0);
    return xbox_wait_result_to_ntstatus(result, 1);
}

NTSTATUS __stdcall xbox_KeWaitForMultipleObjects(
    ULONG Count,
    PVOID Objects[],
    ULONG WaitType,
    ULONG WaitReason,
    KPROCESSOR_MODE WaitMode,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout,
    PVOID WaitBlockArray)
{
    (void)WaitReason;
    (void)WaitMode;
    (void)WaitBlockArray;

    BOOL bWaitAll = (WaitType == 0) ? TRUE : FALSE;
    DWORD ms = xbox_nt_timeout_to_ms(Timeout);

    /* Objects[] is an array of PVOID which we treat as HANDLE[] */
    DWORD result = guest_wait_many("KeWaitForMultipleObjects", Count, (const HANDLE *)Objects,
                                   bWaitAll, ms, Alertable);
    return xbox_wait_result_to_ntstatus(result, Count);
}

/* ============================================================================
 * Kernel Timers
 *
 * Xbox kernel timers are dispatcher objects that can be waited on and
 * optionally queue a DPC when they expire.
 *
 * Implementation: Each XBOX_KTIMER contains a Win32 event (for waitable
 * behavior) and uses CreateTimerQueueTimer for the timing mechanism.
 * When the timer fires, it signals the event and optionally invokes the DPC.
 * ============================================================================ */

/* Global timer queue - created lazily on first timer use. Two guest threads
 * can make their first KeSetTimerEx together: a one-time init, not a plain
 * flag, decides who creates it. A failed creation is tried again next call. */
static HANDLE g_timer_queue = NULL;
static INIT_ONCE g_timer_queue_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK xbox_timer_queue_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)param; (void)ctx;
    g_timer_queue = CreateTimerQueue();
    if (!g_timer_queue) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "Failed to create timer queue (error %u)", GetLastError());
        return FALSE;
    }
    return TRUE;
}

static void xbox_ensure_timer_queue(void)
{
    InitOnceExecuteOnce(&g_timer_queue_once, xbox_timer_queue_init, NULL, NULL);
}

/*
 * Timer callback - called by the Windows timer queue thread.
 * Signals the event (for KeWaitForSingleObject) and fires the DPC if set.
 */
static VOID CALLBACK xbox_timer_callback(PVOID lpParameter, BOOLEAN TimerOrWaitFired)
{
    PXBOX_KTIMER timer = (PXBOX_KTIMER)lpParameter;

    (void)TimerOrWaitFired;

    /* Signal the event so waiters wake up */
    if (timer->win32_event)
        SetEvent(timer->win32_event);

    /* Fire the DPC if one is associated */
    if (timer->Dpc && timer->Dpc->DeferredRoutine) {
        xbox_log(XBOX_LOG_TRACE, XBOX_LOG_SYNC, "Timer DPC firing: routine=%p",
            timer->Dpc->DeferredRoutine);
        timer->Dpc->DeferredRoutine(
            timer->Dpc,
            timer->Dpc->DeferredContext,
            timer->Dpc->SystemArgument1,
            timer->Dpc->SystemArgument2);
    }

    /* If not periodic, mark as no longer inserted */
    if (timer->Period == 0)
        timer->Inserted = FALSE;
}

VOID __stdcall xbox_KeInitializeTimerEx(PXBOX_KTIMER Timer, XBOX_TIMER_TYPE Type)
{
    (void)Type;

    if (!Timer)
        return;

    memset(Timer, 0, sizeof(XBOX_KTIMER));

    /* Create a manual-reset event for notification timers,
     * auto-reset for synchronization timers */
    BOOL manual_reset = (Type == XboxNotificationTimer) ? TRUE : FALSE;
    Timer->win32_event = CreateEventW(NULL, manual_reset, FALSE, NULL);
    Timer->Inserted = FALSE;
    Timer->Period = 0;
    Timer->Dpc = NULL;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "KeInitializeTimerEx: timer=%p, type=%d, event=%p",
        Timer, Type, Timer->win32_event);
}

BOOLEAN __stdcall xbox_KeSetTimer(PXBOX_KTIMER Timer, LARGE_INTEGER DueTime, PXBOX_KDPC Dpc)
{
    return xbox_KeSetTimerEx(Timer, DueTime, 0, Dpc);
}

BOOLEAN __stdcall xbox_KeSetTimerEx(
    PXBOX_KTIMER Timer,
    LARGE_INTEGER DueTime,
    LONG Period,
    PXBOX_KDPC Dpc)
{
    BOOLEAN was_inserted;
    DWORD due_ms;
    DWORD period_ms;

    if (!Timer)
        return FALSE;

    xbox_ensure_timer_queue();

    was_inserted = Timer->Inserted;

    /* Cancel existing timer if re-arming */
    if (was_inserted && Timer->win32_timer) {
        DeleteTimerQueueTimer(g_timer_queue, Timer->win32_timer, NULL);
        Timer->win32_timer = NULL;
    }

    /* Reset the event */
    if (Timer->win32_event)
        ResetEvent(Timer->win32_event);

    Timer->Dpc = Dpc;
    Timer->Period = Period;

    /* Convert DueTime (100ns units) to milliseconds */
    if (DueTime.QuadPart < 0) {
        LONGLONG relative_100ns = -DueTime.QuadPart;
        due_ms = (DWORD)(relative_100ns / 10000);
        if (due_ms == 0 && relative_100ns > 0)
            due_ms = 1;
    } else if (DueTime.QuadPart == 0) {
        due_ms = 0;
    } else {
        LARGE_INTEGER now;
        GetSystemTimeAsFileTime((LPFILETIME)&now);
        now.QuadPart += (LONGLONG)xbox_GuestClockExtraUnits(10000000u);   /* XBA-240 */
        LONGLONG diff = DueTime.QuadPart - now.QuadPart;
        due_ms = (diff > 0) ? (DWORD)(diff / 10000) : 0;
    }

    period_ms = (Period > 0) ? (DWORD)Period : 0;
    /* XBA-240: guest spans, on the host's clock at the speed of the moment. */
    due_ms = xbox_GuestClockHostMs(due_ms);
    if (period_ms)
        period_ms = xbox_GuestClockHostMs(period_ms);

    DWORD flags = 0;
    if (period_ms == 0)
        flags |= WT_EXECUTEONLYONCE;

    if (!CreateTimerQueueTimer(&Timer->win32_timer, g_timer_queue,
                               xbox_timer_callback, Timer,
                               due_ms, period_ms, flags)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "KeSetTimerEx: CreateTimerQueueTimer failed (error %u)", GetLastError());
        return was_inserted;
    }

    Timer->Inserted = TRUE;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "KeSetTimerEx: timer=%p, due=%ums, period=%ums, dpc=%p",
        Timer, due_ms, period_ms, Dpc);

    return was_inserted;
}

BOOLEAN __stdcall xbox_KeCancelTimer(PXBOX_KTIMER Timer)
{
    BOOLEAN was_inserted;

    if (!Timer)
        return FALSE;

    was_inserted = Timer->Inserted;

    if (was_inserted && Timer->win32_timer) {
        DeleteTimerQueueTimer(g_timer_queue, Timer->win32_timer, INVALID_HANDLE_VALUE);
        Timer->win32_timer = NULL;
        Timer->Inserted = FALSE;
    }

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "KeCancelTimer: timer=%p, was_inserted=%d", Timer, was_inserted);

    return was_inserted;
}

/* ============================================================================
 * Deferred Procedure Calls (DPCs)
 *
 * Xbox DPCs are typically queued from ISRs or timer callbacks to run at
 * DISPATCH_LEVEL. On Windows, we execute them immediately or via thread pool
 * since we don't have real IRQL levels.
 * ============================================================================ */

VOID __stdcall xbox_KeInitializeDpc(
    PXBOX_KDPC Dpc,
    PKDEFERRED_ROUTINE DeferredRoutine,
    PVOID DeferredContext)
{
    if (!Dpc)
        return;

    Dpc->DeferredRoutine = DeferredRoutine;
    Dpc->DeferredContext = DeferredContext;
    Dpc->SystemArgument1 = NULL;
    Dpc->SystemArgument2 = NULL;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "KeInitializeDpc: dpc=%p, routine=%p", Dpc, DeferredRoutine);
}

/*
 * Thread pool callback for executing DPCs.
 */
static VOID CALLBACK xbox_dpc_work_callback(PTP_CALLBACK_INSTANCE Instance,
                                            PVOID Context)
{
    PXBOX_KDPC dpc = (PXBOX_KDPC)Context;

    (void)Instance;

    if (dpc && dpc->DeferredRoutine) {
        dpc->DeferredRoutine(dpc, dpc->DeferredContext,
                            dpc->SystemArgument1, dpc->SystemArgument2);
    }
}

BOOLEAN __stdcall xbox_KeInsertQueueDpc(
    PXBOX_KDPC Dpc,
    PVOID SystemArgument1,
    PVOID SystemArgument2)
{
    if (!Dpc || !Dpc->DeferredRoutine)
        return FALSE;

    Dpc->SystemArgument1 = SystemArgument1;
    Dpc->SystemArgument2 = SystemArgument2;

    /* Submit to the Windows thread pool for async execution */
    if (!TrySubmitThreadpoolCallback(xbox_dpc_work_callback, Dpc, NULL)) {
        /* Fallback: execute synchronously */
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_SYNC,
            "KeInsertQueueDpc: threadpool submit failed, executing synchronously");
        Dpc->DeferredRoutine(Dpc, Dpc->DeferredContext,
                            SystemArgument1, SystemArgument2);
    }

    return TRUE;
}

BOOLEAN __stdcall xbox_KeRemoveQueueDpc(PXBOX_KDPC Dpc)
{
    /*
     * On Windows, once submitted to the thread pool we can't easily cancel.
     * DPCs are typically very short-lived, so this is rarely called.
     * Return FALSE to indicate the DPC was not in the queue (may have already run).
     */
    (void)Dpc;
    return FALSE;
}

/* ============================================================================
 * KeSynchronizeExecution
 *
 * On Xbox, this raises IRQL to the interrupt's level and executes a routine.
 * Since we don't have real IRQLs, we just call the routine directly.
 * ============================================================================ */

BOOLEAN __stdcall xbox_KeSynchronizeExecution(
    PXBOX_KINTERRUPT Interrupt,
    PVOID SynchronizeRoutine,
    PVOID SynchronizeContext)
{
    typedef BOOLEAN (__stdcall *PKSYNCHRONIZE_ROUTINE)(PVOID);
    PKSYNCHRONIZE_ROUTINE routine = (PKSYNCHRONIZE_ROUTINE)SynchronizeRoutine;

    (void)Interrupt;

    if (!routine)
        return FALSE;

    return routine(SynchronizeContext);
}

/* ============================================================================
 * Events (continued)
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtClearEvent(HANDLE EventHandle)
{
    if (!ResetEvent(EventHandle)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtClearEvent: ResetEvent failed (error %u)", GetLastError());
        return STATUS_INVALID_HANDLE;
    }
    return STATUS_SUCCESS;
}

/* ============================================================================
 * Mutants (mutexes)
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtCreateMutant(
    PHANDLE MutantHandle,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    BOOLEAN InitialOwner)
{
    HANDLE hMutex;

    (void)ObjectAttributes;

    if (!MutantHandle)
        return STATUS_INVALID_PARAMETER;

    hMutex = CreateMutexW(NULL, InitialOwner, NULL);
    if (!hMutex) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtCreateMutant: CreateMutexW failed (error %u)", GetLastError());
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *MutantHandle = hMutex;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_SYNC,
        "NtCreateMutant: handle=%p initial_owner=%d", hMutex, InitialOwner);

    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReleaseMutant(HANDLE MutantHandle, PLONG PreviousCount)
{
    /*
     * ReleaseMutex reports the previous count only through its own bookkeeping,
     * which Win32 does not expose. Callers overwhelmingly use PreviousCount as
     * an ignore-me out-param; report 0 (the count before this release took it
     * to unheld) rather than leaving the caller's storage uninitialised.
     */
    if (!ReleaseMutex(MutantHandle)) {
        DWORD err = GetLastError();
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_SYNC,
            "NtReleaseMutant: ReleaseMutex failed (error %u)", err);
        /* Releasing a mutex this thread does not own is the common failure. */
        return (err == ERROR_NOT_OWNER) ? STATUS_MUTANT_NOT_OWNED
                                        : STATUS_INVALID_HANDLE;
    }

    if (PreviousCount)
        *PreviousCount = 0;

    return STATUS_SUCCESS;
}
