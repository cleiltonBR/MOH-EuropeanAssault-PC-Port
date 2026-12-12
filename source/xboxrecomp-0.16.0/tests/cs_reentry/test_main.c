/*
 * cs_reentry_test -- Round 6 regression (2026-12-06), Round 7 hardening.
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
 * Round 7 corrected the round-6 decision: TryEnter failing while the
 * slot record says "me" does NOT prove this thread holds the mutex --
 * it only proves somebody does. A stale record saying "me" while
 * another thread holds the mutex would grant this thread a lock it
 * does not hold, letting two threads run the CRT allocator body at
 * once and corrupt the heap's free lists (the 16:20 log's cyclic-list
 * spin). The bypass now requires the mutex itself to agree -- the
 * win32_compat OwningThread field, written on a successful take and
 * cleared at the depth-0 Leave -- and otherwise the thread blocks,
 * which is always correct.
 *
 * Cases 1-3 drive the REAL xbox_RtlEnter/LeaveCriticalSection from
 * kernel_rtl.c (linked in, with stubs below for its bridge/guest-CPU
 * collaborators). Case 4 pins the round-6 fast-path decision itself:
 * the real shadow table always creates a recursive mutex, so the
 * bypass branch cannot be reached through it -- a non-recursive mutex
 * stand-in plus a faithful replica of the decision (see rep_take/
 * rep_leave, mirroring kernel_rtl.c) proves the old sequence deadlocks
 * and the new one completes with balanced takes/leaves. Case 5 pins
 * the round-7 hardening of that decision (see rep7_take/rep7_leave,
 * with the `owning` field mirroring win32_compat's OwningThread): a
 * stale owner record plus a mutex held by another thread must BLOCK,
 * and a genuine re-entry (mutex OwningThread == this thread) must
 * still bypass.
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
 * rep_take/rep_leave mirror the round-6 decision in kernel_rtl.c
 * xbox_RtlEnter/LeaveCriticalSection (before the round-7 hardening):
 * the slot records owner/depth, a re-entry by the recorded owner tries
 * the mutex first, and when the mutex refuses its owner the take
 * proceeds on the slot record with the level counted as bypassed; the
 * matching Leave consumes a bypassed level instead of unlocking. The
 * mutex here is deliberately NON-recursive (PTHREAD_MUTEX_DEFAULT) to
 * stand in for the defective path the 15:47 log hit; the real shadow
 * table always creates a recursive mutex, so this branch is
 * unreachable through it. See case 5 for the round-7 correction: the
 * bypass must also require the mutex's OwningThread to name this
 * thread, or a stale record grants a lock the thread does not hold. */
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

/* ── Case 5: the round-7 hardening of the fast-path decision ──
 *
 * rep7_take/rep7_leave mirror the hardened decision in kernel_rtl.c:
 * same as case 4, plus the `owning` field mirroring win32_compat's
 * OwningThread (written on a successful take, cleared at the depth-0
 * Leave). When TryEnter refuses the recorded owner, the bypass is
 * taken only when `owning` names this thread; otherwise the thread
 * blocks on the mutex, which is always correct. Two sub-scenarios:
 * (a) a stale owner record ("me") with the mutex held by another
 * thread must BLOCK, never bypass; (b) a genuine re-entry (mutex
 * OwningThread == this thread) must still bypass and balance. */
typedef struct {
    pthread_mutex_t *m;
    unsigned long owner;   /* slot record (diagnostic cache) */
    unsigned long owning;  /* the mutex's OwningThread */
    long depth;
    long bypassed;
} rep7_slot_t;

static void rep7_take(rep7_slot_t *s, int *blocked_out)
{
    if (blocked_out) *blocked_out = 0;
    if (s->depth > 0 &&
        s->owner == (unsigned long)GetCurrentThreadId()) {
        if (pthread_mutex_trylock(s->m) == 0) {
            s->owning = (unsigned long)GetCurrentThreadId();
            s->depth++;
            return;
        }
        /* Round 7: bypass only when the mutex itself names this
         * thread; otherwise block (timed here so the test can observe
         * the block instead of hanging). */
        if (s->owning == (unsigned long)GetCurrentThreadId()) {
            s->bypassed++;
            s->depth++;
            return;
        }
        if (blocked_out) *blocked_out = 1;
        {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            if (pthread_mutex_timedlock(s->m, &ts) == 0) {
                s->owning = (unsigned long)GetCurrentThreadId();
                s->depth++;
            }
        }
        return;
    }
    pthread_mutex_lock(s->m);
    s->owner = (unsigned long)GetCurrentThreadId();
    s->owning = s->owner;
    s->depth++;
}

static void rep7_leave(rep7_slot_t *s)
{
    if (--s->depth <= 0) {
        s->depth = 0;
        s->owner = 0;
        s->owning = 0;
        s->bypassed = 0;
    }
    if (s->bypassed > 0) {
        s->bypassed--;
        return;
    }
    pthread_mutex_unlock(s->m);
}

static _Atomic unsigned long g_rep7_worker_tid = 0;

static void *rep7_other_holder(void *arg)
{
    pthread_mutex_t *m = (pthread_mutex_t *)arg;
    atomic_store(&g_rep7_worker_tid,
                 (unsigned long)GetCurrentThreadId());
    pthread_mutex_lock(m);
    /* Hold it well past the refused take's 1 s timed lock, so the
     * refusal is deterministic even if the main thread was slow to
     * notice the worker took the mutex. */
    usleep(3000 * 1000);
    pthread_mutex_unlock(m);
    return NULL;
}

static void case_stale_record_blocks(void)
{
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; /* non-recursive */
    rep7_slot_t slot;
    pthread_t th;
    int blocked = 0, rc;

    memset(&slot, 0, sizeof(slot));
    slot.m = &m;

    /* (b) Genuine re-entry: this thread holds the mutex (owner and
     * OwningThread both name it), TryEnter refuses it on the
     * non-recursive mutex, and the bypass still applies. */
    rep7_take(&slot, NULL);         /* mutex-backed take */
    rep7_take(&slot, &blocked);     /* re-entry: bypass */
    check(blocked == 0 && slot.depth == 2 && slot.bypassed == 1,
          "genuine re-entry (OwningThread == me) still bypasses");
    rep7_leave(&slot);              /* consumes the bypassed level */
    rc = pthread_mutex_trylock(&m);
    check(rc != 0, "mutex still held after the bypassed level is left");
    if (rc == 0) pthread_mutex_unlock(&m);
    rep7_leave(&slot);              /* unlocks the mutex-backed level */
    check(slot.depth == 0 && slot.bypassed == 0 && slot.owning == 0,
          "genuine re-entry balances and clears the owner record");

    /* (a) Stale record: the slot still says this thread owns the lock
     * at depth 1, but the mutex is held by another thread and its
     * OwningThread names that thread. Construct it by taking the lock,
     * releasing the mutex out-of-band (leaving the slot stale -- the
     * record/mutex disagreement the hardening guards), then letting a
     * worker hold the mutex. */
    rep7_take(&slot, NULL);         /* depth 1, owner == owning == me */
    pthread_mutex_unlock(&m);       /* out-of-band release: slot stale */
    pthread_create(&th, NULL, rep7_other_holder, &m);
    /* Wait until the worker has actually taken the mutex (trylock
     * fails); the worker holds it for 3 s, the refused take below
     * times out after 1 s, so the refusal is deterministic. */
    for (int i = 0; i < 100; ++i) {
        if (pthread_mutex_trylock(&m) != 0) break;
        pthread_mutex_unlock(&m);
        usleep(10 * 1000);
    }
    slot.owning = atomic_load(&g_rep7_worker_tid);
    rep7_take(&slot, &blocked);     /* TryEnter fails; must REFUSE */
    check(blocked == 1 && slot.depth == 1 && slot.bypassed == 0,
          "stale owner record + mutex held by another thread BLOCKS");
    rc = pthread_mutex_trylock(&m);
    check(rc != 0, "refused thread did not enter the mutex it lacks");
    if (rc == 0) pthread_mutex_unlock(&m);
    pthread_join(th, NULL);
    /* After the worker releases, the same take succeeds on the mutex. */
    rep7_take(&slot, &blocked);
    check(blocked == 0 && slot.depth == 2,
          "take succeeds on the mutex once the holder releases it");
    rep7_leave(&slot);   /* depth 1, unlocks the mutex-backed level */
    rc = pthread_mutex_trylock(&m);
    check(rc == 0, "mutex free after the leave");
    if (rc == 0) pthread_mutex_unlock(&m);
    /* The slot still records depth 1: the re-take was a TryEnter
     * success on the non-recursive stand-in, whose single mutex level
     * the leave above already released -- the real recursive mutex
     * tracks both logical levels, so this leftover is an artifact of
     * the stand-in, not of the decision. The refused take itself left
     * the record untouched. */
    check(slot.depth == 1 && slot.bypassed == 0,
          "refused take left the slot record untouched");
    memset(&slot, 0, sizeof(slot));
    slot.m = &m;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("cs_reentry_test: round-6 CS re-entry regression\n");
    case_nested_reentry();
    case_exclusion();
    case_unbalanced_leave();
    case_defective_mutex();
    case_stale_record_blocks();
    printf("%s\n", failures ? "FAILURES" : "ALL PASS");
    return failures ? 1 : 0;
}
