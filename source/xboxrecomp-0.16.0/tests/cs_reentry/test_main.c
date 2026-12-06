/*
 * cs_reentry_test -- Round 6 regression (2026-12-06).
 *
 * The 15:47 device log froze with the main thread holding the heap lock
 * 0x00F81610 (Threads: holds=0x00F81610, cs_enters=621, cs_leaves=620)
 * and blocked re-entering it from malloc (blocked_caller=0x001F2D1A): a
 * self-deadlock on a lock the thread already owns. Win32 critical
 * sections are recursive, so re-entry by the owner must succeed; the
 * round-6 fix grants a re-entry on the shadow slot's owner record when
 * the pthread TryEnter refuses its owner, and counts the bypassed level
 * so the matching Leave skips the unlock instead of unlocking early.
 *
 * Cases 1-3 drive the REAL xbox_RtlEnter/LeaveCriticalSection from
 * kernel_rtl.c (linked in, with stubs below for its bridge/guest-CPU
 * collaborators). Case 4 pins the fast-path decision itself: the real
 * shadow table always creates a recursive mutex, so the bypass branch
 * cannot be reached through it -- a non-recursive mutex stand-in plus a
 * faithful replica of the decision (see rep_take/rep_leave, mirroring
 * kernel_rtl.c) proves the old sequence deadlocks and the new one
 * completes with balanced takes/leaves.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>

#include "kernel.h"

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("  %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* ── Stubs for kernel_rtl.c's collaborators (bridge / guest CPU) ── */
ptrdiff_t g_xbox_mem_offset = 0;
__thread uint32_t g_esp = 0;
__thread uint32_t g_xbox_kernel_caller = 0;
uint32_t g_xbox_code_lo = 0x00001000;
uint32_t g_xbox_code_hi = 0x00600000;
volatile uint32_t g_moh_blocked_cs_va = 0;

void moh_thread_hold_note(uint32_t cs_va, int take)
{
    (void)cs_va; (void)take;
}
void moh_thread_block_note(uint32_t stage)
{
    (void)stage;
}
void xbox_GuestCpuBlocked(void)
{
}
void xbox_log(int level, const char *subsystem, const char *fmt, ...)
{
    (void)level; (void)subsystem; (void)fmt;
}

/* A fake guest critical section: the shadow table keys on the pointer
 * value, and with g_xbox_mem_offset == 0 the pointer is the guest VA. */
static uint32_t g_fake_cs_storage[8];

static void counts(int *e, int *l)
{
    xbox_cs_counts(e, l);
}

/* ── Case 1: healthy nested re-entry through the real code ── */
static void case_nested_reentry(void)
{
    int e0, l0, e1, l1;
    counts(&e0, &l0);
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    counts(&e1, &l1);
    check(e1 - e0 == 2 && l1 - l0 == 2, "nested Enter/Enter/Leave/Leave balances");
    /* The mutex is free again: a fresh take from this thread succeeds. */
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    counts(&e1, &l1);
    check(e1 - e0 == 3 && l1 - l0 == 3, "lock free after balanced nested use");
}

/* ── Case 2: cross-thread exclusion still holds ── */
static _Atomic int g_worker_acquired = 0;

static void *worker_enter(void *arg)
{
    (void)arg;
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    atomic_store(&g_worker_acquired, 1);
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    return NULL;
}

static void case_exclusion(void)
{
    pthread_t th;
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    atomic_store(&g_worker_acquired, 0);
    pthread_create(&th, NULL, worker_enter, NULL);
    usleep(300 * 1000);
    check(atomic_load(&g_worker_acquired) == 0,
          "other thread blocks while the lock is held");
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    pthread_join(th, NULL);
    check(atomic_load(&g_worker_acquired) == 1,
          "other thread acquires after the holder leaves");
}

/* ── Case 3: unbalanced Leave from a non-owner is skipped ── */
static void *worker_leave(void *arg)
{
    (void)arg;
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    return NULL;
}

static void case_unbalanced_leave(void)
{
    int e0, l0, e1, l1;
    pthread_t th;
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    counts(&e0, &l0);
    pthread_create(&th, NULL, worker_leave, NULL);
    pthread_join(th, NULL);
    counts(&e1, &l1);
    check(l1 == l0, "unbalanced Leave from a non-owner is skipped");
    /* The holder can still release normally. */
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)g_fake_cs_storage);
    counts(&e1, &l1);
    check(l1 - l0 == 1, "holder's own Leave still releases the lock");
    (void)e1;
}

/* ── Case 4: the round-6 fast-path decision, with a defective mutex ──
 *
 * rep_take/rep_leave mirror the decision in kernel_rtl.c
 * xbox_RtlEnter/LeaveCriticalSection: the slot records owner/depth, a
 * re-entry by the recorded owner tries the mutex first, and when the
 * mutex refuses its owner the take proceeds on the slot record with the
 * level counted as bypassed; the matching Leave consumes a bypassed
 * level instead of unlocking. The mutex here is deliberately
 * NON-recursive (PTHREAD_MUTEX_DEFAULT) to stand in for the defective
 * path the 15:47 log hit; the real shadow table always creates a
 * recursive mutex, so this branch is unreachable through it. */
typedef struct {
    pthread_mutex_t *m;
    unsigned long owner;
    long depth;
    long bypassed;
} rep_slot_t;

static void rep_take(rep_slot_t *s)
{
    if (s->depth > 0 &&
        s->owner == (unsigned long)GetCurrentThreadId()) {
        if (pthread_mutex_trylock(s->m) == 0) {
            s->depth++;
            return;
        }
        /* RE-ENTRY: the mutex refused its owner -- proceed on the slot
         * record instead of deadlocking. */
        s->bypassed++;
        s->depth++;
        return;
    }
    pthread_mutex_lock(s->m);
    s->owner = (unsigned long)GetCurrentThreadId();
    s->depth++;
}

static void rep_leave(rep_slot_t *s)
{
    if (--s->depth <= 0) {
        s->depth = 0;
        s->owner = 0;
        s->bypassed = 0;
    }
    if (s->bypassed > 0) {
        s->bypassed--;
        return;
    }
    pthread_mutex_unlock(s->m);
}

static void case_defective_mutex(void)
{
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; /* non-recursive */
    rep_slot_t slot;
    int rc;

    memset(&slot, 0, sizeof(slot));
    slot.m = &m;

    /* The old sequence deadlocks on a non-recursive mutex: the owner
     * re-entering blocks forever. Prove it with a timed lock. */
    pthread_mutex_lock(&m);
    rc = pthread_mutex_trylock(&m);
    check(rc != 0, "non-recursive mutex refuses its owner (defect stand-in)");
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        rc = pthread_mutex_timedlock(&m, &ts);
    }
    check(rc != 0, "blocking re-entry on a non-recursive mutex times out");
    pthread_mutex_unlock(&m);

    /* The new decision completes the same nesting and balances. */
    rep_take(&slot);          /* mutex-backed take */
    rep_take(&slot);          /* re-entry: TryEnter fails, bypassed */
    check(slot.depth == 2 && slot.bypassed == 1,
          "re-entry by the owner proceeds on the slot record");
    rep_leave(&slot);         /* consumes the bypassed level, mutex held */
    rc = pthread_mutex_trylock(&m);
    check(rc != 0, "mutex still held after the bypassed level is left");
    if (rc == 0) pthread_mutex_unlock(&m);
    rep_leave(&slot);         /* unlocks the mutex-backed level */
    rc = pthread_mutex_trylock(&m);
    check(rc == 0, "mutex free after the matching Leave");
    if (rc == 0) pthread_mutex_unlock(&m);
    check(slot.depth == 0 && slot.bypassed == 0,
          "depth and bypassed return to zero");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("cs_reentry_test: round-6 CS re-entry regression\n");
    case_nested_reentry();
    case_exclusion();
    case_unbalanced_leave();
    case_defective_mutex();
    printf("%s\n", failures ? "FAILURES" : "ALL PASS");
    return failures ? 1 : 0;
}
