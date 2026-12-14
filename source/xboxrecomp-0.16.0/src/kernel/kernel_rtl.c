/*
 * kernel_rtl.c - Xbox Runtime Library Functions
 *
 * Implements Rtl* functions: critical sections, string init/conversion,
 * NTSTATUS→Win32 error mapping, time conversion, sprintf variants.
 *
 * Most of these map 1:1 to Win32 CRT functions.
 */

#include "kernel.h"
/* RECOMP_TLS, and the guest stack pointer the contention report walks. */
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#ifndef _WIN32
#include <pthread.h>
#endif

/* ============================================================================
 * String Initialization
 * ============================================================================ */

VOID __stdcall xbox_RtlInitAnsiString(PXBOX_ANSI_STRING DestinationString, const char* SourceString)
{
    if (SourceString) {
        USHORT len = (USHORT)strlen(SourceString);
        DestinationString->Length = len;
        DestinationString->MaximumLength = len + 1;
        DestinationString->Buffer = (PCHAR)SourceString;
    } else {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
    }
}

VOID __stdcall xbox_RtlInitUnicodeString(PXBOX_UNICODE_STRING DestinationString, const WCHAR* SourceString)
{
    if (SourceString) {
        USHORT len = (USHORT)(xbox_wcslen(SourceString) * sizeof(WCHAR));
        DestinationString->Length = len;
        DestinationString->MaximumLength = len + sizeof(WCHAR);
        DestinationString->Buffer = (PWCHAR)SourceString;
    } else {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
    }
}

/* ============================================================================
 * String Conversion (ANSI ↔ Unicode)
 * ============================================================================ */

NTSTATUS __stdcall xbox_RtlAnsiStringToUnicodeString(
    PXBOX_UNICODE_STRING DestinationString,
    PXBOX_ANSI_STRING SourceString,
    BOOLEAN AllocateDestinationString)
{
    ULONG unicode_len;

    if (!DestinationString || !SourceString)
        return STATUS_INVALID_PARAMETER;

    unicode_len = (SourceString->Length + 1) * sizeof(WCHAR);

    if (AllocateDestinationString) {
        DestinationString->Buffer = (PWCHAR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, unicode_len);
        if (!DestinationString->Buffer)
            return STATUS_NO_MEMORY;
        DestinationString->MaximumLength = (USHORT)unicode_len;
    } else if (DestinationString->MaximumLength < unicode_len) {
        return STATUS_BUFFER_OVERFLOW;
    }

    int result = MultiByteToWideChar(CP_ACP, 0,
        SourceString->Buffer, SourceString->Length,
        DestinationString->Buffer, DestinationString->MaximumLength / sizeof(WCHAR));

    if (result > 0) {
        DestinationString->Length = (USHORT)(result * sizeof(WCHAR));
        DestinationString->Buffer[result] = L'\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS __stdcall xbox_RtlUnicodeStringToAnsiString(
    PXBOX_ANSI_STRING DestinationString,
    PXBOX_UNICODE_STRING SourceString,
    BOOLEAN AllocateDestinationString)
{
    ULONG ansi_len;

    if (!DestinationString || !SourceString)
        return STATUS_INVALID_PARAMETER;

    ansi_len = SourceString->Length / sizeof(WCHAR) + 1;

    if (AllocateDestinationString) {
        DestinationString->Buffer = (PCHAR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ansi_len);
        if (!DestinationString->Buffer)
            return STATUS_NO_MEMORY;
        DestinationString->MaximumLength = (USHORT)ansi_len;
    } else if (DestinationString->MaximumLength < ansi_len) {
        return STATUS_BUFFER_OVERFLOW;
    }

    int result = WideCharToMultiByte(CP_ACP, 0,
        SourceString->Buffer, SourceString->Length / sizeof(WCHAR),
        DestinationString->Buffer, DestinationString->MaximumLength,
        NULL, NULL);

    if (result >= 0) {
        DestinationString->Length = (USHORT)result;
        if ((USHORT)result < DestinationString->MaximumLength)
            DestinationString->Buffer[result] = '\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
}

/* ============================================================================
 * String Comparison
 * ============================================================================ */

BOOLEAN __stdcall xbox_RtlEqualString(
    PXBOX_ANSI_STRING String1,
    PXBOX_ANSI_STRING String2,
    BOOLEAN CaseInSensitive)
{
    if (String1->Length != String2->Length)
        return FALSE;

    if (CaseInSensitive)
        return _strnicmp(String1->Buffer, String2->Buffer, String1->Length) == 0;
    else
        return strncmp(String1->Buffer, String2->Buffer, String1->Length) == 0;
}

/*
 * RtlCompareMemoryUlong - Scans memory for a ULONG pattern.
 * Returns the number of bytes that matched.
 */
ULONG __stdcall xbox_RtlCompareMemoryUlong(PVOID Source, ULONG Length, ULONG Pattern)
{
    PULONG src = (PULONG)Source;
    ULONG count = Length / sizeof(ULONG);

    for (ULONG i = 0; i < count; i++) {
        if (src[i] != Pattern)
            return i * sizeof(ULONG);
    }
    return count * sizeof(ULONG);
}

/* ============================================================================
 * Critical Sections (direct 1:1 mapping)
 * ============================================================================ */

/*
 * Critical sections, shadowed onto real host locks.
 *
 * These used to be no-ops, on the stated grounds that every Xbox thread ran
 * synchronously so there was no contention. That stopped being true when
 * PsCreateSystemThreadEx began spawning real threads: a title's worker and its
 * main thread now run at the same time on different host threads, and the
 * locks the title takes to keep them apart did nothing.
 *
 * The failure that produced is worth describing, because it looks like
 * anything but a lock. Half-Life 2's level load faulted intermittently -- four
 * runs, three different functions, one clean -- and any attempt to observe it
 * made it disappear, including two plain stores to globals. Registers held
 * fragments of strings where pointers belonged, which is what a half-updated
 * structure looks like from the other thread.
 *
 * The Xbox RTL_CRITICAL_SECTION is 20 bytes of 32-bit layout and a Win32
 * CRITICAL_SECTION is 40 bytes of 64-bit layout, so the guest's own structure
 * cannot back a host lock. Shadow it instead: the guest pointer is the key,
 * the host lock lives here, and the guest's bytes are left alone. Win32
 * critical sections are recursive, which matches RTL semantics.
 *
 * Lazily created on first use rather than in RtlInitializeCriticalSection,
 * because a title can perfectly well use a statically zeroed one it never
 * announced.
 */
#define XBOX_CS_TABLE_SIZE 4096

typedef struct {
    uintptr_t        key;        /* guest critical section; 0 means free */
    CRITICAL_SECTION cs;
    /* Who holds it, and the guest call site that took it.
     *
     * A deadlock report can already say which lock and which thread. What it
     * cannot say is where the holder took it, and that is the only part that
     * points at code. Written after the lock is held and cleared as the last
     * recursion is released, so a waiter reads a consistent pair or a stale
     * one -- never a torn address. Nothing depends on them being current;
     * they exist to be printed. */
    volatile uint32_t      owner_site;
    volatile unsigned long owner_tid;
    volatile long          depth;
    /* Round 6: levels taken through the re-entry fast path below, whose
     * pthread mutex was never locked for that level (the underlying mutex
     * refused a re-entry by the recorded owner). A Leave consumes one
     * bypassed level instead of unlocking, so the mutex is freed exactly
     * when the last mutex-backed level is released. */
    volatile long          bypassed;
} XBOX_CS_SLOT;

static XBOX_CS_SLOT g_cs_table[XBOX_CS_TABLE_SIZE];

/* The slot a shadow lock lives in, or NULL if it is not one of ours --
 * RECOMP_CS_MODE=single hands out a lock that belongs to no slot. */
static XBOX_CS_SLOT* xbox_cs_slot_of(CRITICAL_SECTION* cs)
{
    char* p = (char*)cs;
    if (p < (char*)&g_cs_table[0]
            || p >= (char*)&g_cs_table[XBOX_CS_TABLE_SIZE])
        return NULL;
    return (XBOX_CS_SLOT*)(p - offsetof(XBOX_CS_SLOT, cs));
}
static SRWLOCK      g_cs_table_lock = SRWLOCK_INIT;
static int          g_cs_table_full;

/* RECOMP_CS_MODE=single puts every guest critical section behind one recursive
 * lock.
 *
 * Deadlock-free by construction -- there is only one lock, so there is no order
 * to invert -- and deliberately NOT the default. A title that deadlocks under
 * real locks is telling you its threads are reaching a place the console's
 * would not, and collapsing the hierarchy hides that rather than answering it.
 * What it is good for is deciding whether a lock cycle is the last thing in the
 * way: if the title still does not get further with this on, the cycle was not
 * what was stopping it.
 *
 * Safe only because guest code here never holds a lock while waiting on another
 * guest thread to make progress -- the runtime's own I/O completes
 * synchronously. That would not hold in general.
 */
static CRITICAL_SECTION g_cs_single;
static INIT_ONCE g_cs_single_once = INIT_ONCE_STATIC_INIT;
static int g_cs_single_mode = -1;   /* 0 shadow, 1 single, 2 guest-struct */

/* ---- the guest-struct mode ---------------------------------------------
 *
 * The shadow mode maps every guest lock onto a host CRITICAL_SECTION --
 * correct, and it costs a host Enter and Leave per call, which a title
 * whose loader locks per block parsed pays a million times over (three
 * quarters of the process inside ntdll).
 *
 * This mode runs the lock on the guest's own bytes. The Xbox layout,
 * MEASURED from the structures the titles actually hand over (dumped at
 * first use -- see RECOMP_CS_DUMP): a 28-byte structure with the type/
 * size header and a self-linked LIST_ENTRY first, then the lock state:
 *
 *   +0x00  USHORT Type (=1), USHORT Size       0x00040001 as measured
 *   +0x04  reserved (zero)
 *   +0x08  LIST_ENTRY Flink/Blink (self-linked when initialised)
 *   +0x10  LONG LockCount    (-1 = free)
 *   +0x14  LONG RecursionCount
 *   +0x18  HANDLE OwningThread
 *
 * Not the NT layout: the state sits at +0x10, not +0x04. Structures that
 * do not read as critical sections at all (the XDK hands some over as
 * plain tokens) fall back to the shadow; which is which is the header
 * word at +0x00 -- the initialiser's own marker, written also by the
 * statically-zeroed claim -- so the classification lives in the lock and
 * cannot disagree with itself between threads. Waits sleep on a host
 * semaphore, one per lock for the lock's life. The owner field holds the
 * taking thread's TIB address: a guest pointer every thread that runs
 * guest code has. Off by default (RECOMP_CS_MODE=guest). */
extern ptrdiff_t g_xbox_mem_offset;   /* fully declared below */

static uint32_t xbox_cs_guest_tid(void)
{
    return g_fs_base ? g_fs_base : (uint32_t)GetCurrentThreadId();
}

/* A guest-bytes lock carries the header the XDK's own initialiser writes:
 * Type 1, Size 4. That word is the classification -- it lives in the lock
 * itself, so it cannot be evicted out from under a thread that holds the
 * lock, which is what a memoised classification suffered from: an evicted
 * entry sent the next Enter to the shadow path while another thread held
 * the guest bytes, and the two paths then guarded the same lock
 * independently. RtlInitializeCriticalSection writes the marker, the
 * statically-zeroed claim below writes it, and nothing else does -- a
 * token the XDK hands over that is not a critical section never carries
 * it and always takes the shadow. */
#define CS_GUEST_MARKER 0x00040001u

static int cs_guest_is_cs(const uint8_t* g)
{
    return *(volatile const uint32_t*)(g + 0x00) == CS_GUEST_MARKER;
}

#define CS_SEM_TABLE 4096u
static struct { uint32_t key; HANDLE sem; } g_cs_sem_memo[CS_SEM_TABLE];
static CRITICAL_SECTION g_cs_sem_lock;
static INIT_ONCE g_cs_sem_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK xbox_cs_sem_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_cs_sem_lock);
    return TRUE;
}

/* One semaphore per lock, for the lock's life. Every path runs under one
 * host lock, and the table is probed and insert-only: a slot is never
 * re-keyed, so two racing first callers cannot each create a semaphore
 * and then have a waiter sleep on one while the releaser signals the
 * other, and a handle once handed out is the handle every future caller
 * gets. Lookup-only (create == 0) never inserts; a lock the fast path
 * runs on always has its entry, because the waiter that needed it passed
 * here first. */
static HANDLE xbox_cs_sem(uint32_t cs_va, int create)
{
    uint32_t home = (cs_va >> 4) & (CS_SEM_TABLE - 1u);
    HANDLE h = NULL;
    size_t i;

    InitOnceExecuteOnce(&g_cs_sem_once, xbox_cs_sem_init, NULL, NULL);
    EnterCriticalSection(&g_cs_sem_lock);
    for (i = 0; i < CS_SEM_TABLE; i++) {
        uint32_t slot = (home + (uint32_t)i) & (CS_SEM_TABLE - 1u);
        if (g_cs_sem_memo[slot].key == cs_va) {
            h = g_cs_sem_memo[slot].sem;
            break;
        }
        if (g_cs_sem_memo[slot].key == 0) {
            if (create) {
                h = CreateSemaphoreW(NULL, 0, 0x7FFFFFFF, NULL);
                if (h) {
                    g_cs_sem_memo[slot].sem = h;
                    g_cs_sem_memo[slot].key = cs_va;   /* published last */
                }
            }
            break;
        }
    }
    LeaveCriticalSection(&g_cs_sem_lock);
    return h;
}

static BOOL CALLBACK xbox_cs_single_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_cs_single);
    return TRUE;
}

static CRITICAL_SECTION* xbox_cs_shadow(PRTL_CRITICAL_SECTION guest)
{
    if (g_cs_single_mode < 0) {
        const char* mode = getenv("RECOMP_CS_MODE");
        g_cs_single_mode = !mode ? 0
                       : !strcmp(mode, "single") ? 1
                       : !strcmp(mode, "guest") ? 2 : 0;
        if (g_cs_single_mode == 1)
            fprintf(stderr, "  [CS] RECOMP_CS_MODE=single: every guest lock "
                            "shares one recursive lock\n");
    }
    if (g_cs_single_mode == 1) {
        if (!guest)
            return NULL;
        InitOnceExecuteOnce(&g_cs_single_once, xbox_cs_single_init, NULL, NULL);
        return &g_cs_single;
    }
    /* Mode 2 (guest bytes) falls through to the ordinary shadow: the fast
     * path owns the guest bytes of the locks it classified, and everything
     * else -- tokens the XDK hands over that are not critical sections --
     * needs exactly the per-address shadow mode 0 provides. The one
     * shared lock is wrong here: it serialises unrelated fallback objects
     * against each other, which mode 0 never did. */
    uintptr_t key = (uintptr_t)guest;
    CRITICAL_SECTION* found = NULL;
    size_t home, i;

    if (!key)
        return NULL;
    home = (size_t)((key >> 4) % XBOX_CS_TABLE_SIZE);

    /* Shared pass first: after start-up almost every call finds an existing
     * entry, and taking the table exclusively for each of those would put a
     * global serialisation point in front of the title's own locks. */
    AcquireSRWLockShared(&g_cs_table_lock);
    for (i = 0; i < XBOX_CS_TABLE_SIZE; i++) {
        XBOX_CS_SLOT* slot = &g_cs_table[(home + i) % XBOX_CS_TABLE_SIZE];
        if (slot->key == key) { found = &slot->cs; break; }
        if (slot->key == 0) break;
    }
    ReleaseSRWLockShared(&g_cs_table_lock);
    if (found)
        return found;

    AcquireSRWLockExclusive(&g_cs_table_lock);
    for (i = 0; i < XBOX_CS_TABLE_SIZE; i++) {
        XBOX_CS_SLOT* slot = &g_cs_table[(home + i) % XBOX_CS_TABLE_SIZE];
        if (slot->key == key) { found = &slot->cs; break; }
        if (slot->key == 0) {
            InitializeCriticalSection(&slot->cs);
            slot->key = key;             /* published last: a shared reader
                                          * that sees the key sees a live
                                          * lock behind it */
            found = &slot->cs;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_cs_table_lock);

    if (!found && !g_cs_table_full) {
        g_cs_table_full = 1;
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL,
                 "critical-section table full at %d entries; further locks "
                 "are unprotected", XBOX_CS_TABLE_SIZE);
    }
    return found;
}

/* Contention is worth saying out loud.
 *
 * Now that these locks are real, a title that leaks one -- or a thread of ours
 * that holds one somewhere the console's would not -- deadlocks instead of
 * sailing through. That looks like a hang with no output at all, so the first
 * time a lock is actually contended, say which one and who is waiting.
 * TryEnter first, so the common uncontended path costs nothing extra.
 */
/* The guest VA is what cross-references against a disassembly; the native
 * pointer does not. */
extern ptrdiff_t g_xbox_mem_offset;

/* Lote A: registers are g_cpu fields (xbox_memory_layout.h). */
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;

/* A guest backtrace, printed where the guest is standing.
 *
 * This runs on the guest thread -- g_esp is thread-local and therefore real
 * here, which it is not in the watchdog or any sampling thread. Lifted calls
 * push their guest return address before jumping, so scanning the stack for
 * words that land in the code range recovers the chain. Approximate by
 * construction: a stale value from an earlier call can look like a frame. It
 * is still the difference between knowing two threads are deadlocked and
 * knowing which two paths did it. */
static void xbox_guest_backtrace(int depth)
{
    uint32_t sp = g_esp;
    int shown = 0;
    int i;

    if (!sp || !g_xbox_code_hi)
        return;
    for (i = 0; i < 256 && shown < depth; i++) {
        uint32_t word = *(const uint32_t *)((uintptr_t)(sp + i * 4)
                                            + g_xbox_mem_offset);
        if (word >= g_xbox_code_lo && word < g_xbox_code_hi) {
            fprintf(stderr, "  [CS]     guest 0x%08X\n", word);
            shown++;
        }
    }
}

static LONG g_cs_contention_reports;
static LONG g_cs_enters, g_cs_leaves;

/* Round 5: heartbeat balance (enters - leaves = locks currently held). */
void xbox_cs_counts(int* enters, int* leaves)
{
    if (enters) *enters = (int)g_cs_enters;
    if (leaves) *leaves = (int)g_cs_leaves;
}

/* Holder of the lock a thread is currently blocked on (Android heartbeat).
 * Set in the contention path of xbox_RtlEnterCriticalSection; read by the
 * heartbeat alongside g_moh_blocked_cs_va. Never cleared: when the boot
 * freezes, these still name the holder. See kernel_bridge.c for the
 * matching blocked-call state. */
volatile uint32_t g_moh_blocked_holder_tid = 0;   /* host thread id holding the lock */
volatile uint32_t g_moh_blocked_owner_site = 0;   /* guest VA where the holder took it */
volatile uint32_t g_moh_blocked_depth = 0;        /* holder's recursion depth */
volatile uint32_t g_moh_blocked_waiter_tid = 0;   /* runtime thread id currently blocked on it */
/* Defined in kernel_bridge.c; cleared when a thread acquires the CS it
 * was waiting on. */
extern volatile uint32_t g_moh_blocked_cs_va;

#ifdef __ANDROID__
/* moh-runtime.log sink (native_entry.cpp). The [CS] contention report
 * previously went to stderr/logcat only, which the user never sees. */
extern void moh_android_log(const char *message);
#endif

/* Which CRT lock is this?
 *
 * MSVC keeps its internal locks in a table of {CRITICAL_SECTION*, refcount}
 * pairs, so a contended address can be named by its index rather than left as
 * a bare pointer. The index is what the CRT's own headers document: 1 is the
 * stdio scan lock, 4 the heap, and 16 upwards are the per-stream locks. The
 * table's address is per-title, so it is supplied rather than assumed.
 */
static uint32_t g_crt_lock_table, g_crt_lock_count;

void xbox_SetCrtLockTable(uint32_t table_va, uint32_t count)
{
    g_crt_lock_table = table_va;
    g_crt_lock_count = count;
}

static int xbox_crt_lock_index(uint32_t guest_va)
{
    uint32_t i;

    if (!g_crt_lock_table)
        return -1;
    for (i = 0; i < g_crt_lock_count; i++) {
        uint32_t slot = *(const uint32_t *)((uintptr_t)(g_crt_lock_table + i * 8)
                                            + g_xbox_mem_offset);
        if (slot == guest_va)
            return (int)i;
    }
    return -1;
}

/* Every acquisition and release of a lock the CRT names, in order.
 *
 * A deadlock report says which two locks are crossed but not how they got that
 * way, and the two candidate explanations need opposite fixes: the title really
 * does take them in two orders (its problem, and it shipped, so unlikely), or
 * this runtime dropped a release somewhere and a lock that should be free is
 * still held (our problem). The order in this log tells them apart.
 *
 * Gated on RECOMP_CS_TRACE_CRT because it is one table scan per lock operation
 * and the CRT locks are hot. */
static void crt_lock_trace(const char *what, PRTL_CRITICAL_SECTION guest)
{
    static int enabled = -1;
    int idx;

    static int all;
    uint32_t va;

    if (enabled < 0) {
        const char *v = getenv("RECOMP_CS_TRACE_CRT");
        enabled = v != NULL;
        all = v && !strcmp(v, "all");
    }
    if (!enabled)
        return;
    va = (uint32_t)((uintptr_t)guest - (uintptr_t)g_xbox_mem_offset);
    idx = xbox_crt_lock_index(va);
    /* "all" logs by address as well as index. Whether a lock's release is
     * missing or merely unrecognised by the index lookup are different bugs,
     * and only the raw address separates them. */
    if (all) {
        fprintf(stderr, "  [CSTRACE] t%-6lu %-4s 0x%08X idx %d\n",
                GetCurrentThreadId(), what, va, idx);
        fflush(stderr);
        return;
    }
    if (idx < 0)
        return;
    fprintf(stderr, "  [CSTRACE] t%-6lu %-4s lock %d\n",
            GetCurrentThreadId(), what, idx);
    fflush(stderr);
}

extern RECOMP_TLS uint32_t g_xbox_kernel_caller;

/* RECOMP_CS_WATCH=<guest address>: every initialise, take, wait and release
 * of that one lock, in either mode, with the lock's count, recursion and
 * owner as the guest bytes hold them, the kernel call's site and the guest
 * stack. A lock found free under a sleeping waiter was reset or released
 * by someone; this log says who. */
static void cs_watch(const char *what, PRTL_CRITICAL_SECTION guest)
{
    static int watch = -1;
    static uint32_t watch_va;
    const uint8_t *g = (const uint8_t*)guest;
    uint32_t va;

    if (watch < 0) {
        const char *w = getenv("RECOMP_CS_WATCH");
        watch_va = w ? (uint32_t)strtoul(w, NULL, 0) : 0;
        watch = w != NULL;
    }
    if (!watch)
        return;
    va = (uint32_t)((uintptr_t)guest - (uintptr_t)g_xbox_mem_offset);
    if (va != watch_va)
        return;
    fprintf(stderr, "  [CSWATCH] t%-6lu %-5s 0x%08X count %ld rec %lu owner"
                    " 0x%08X site 0x%08X\n",
            GetCurrentThreadId(), what, va,
            (long)*(const volatile int32_t*)(g + 0x10),
            (unsigned long)*(const volatile uint32_t*)(g + 0x14),
            *(const volatile uint32_t*)(g + 0x18), g_xbox_kernel_caller);
    xbox_guest_backtrace(8);
    fflush(stderr);
}

static void xbox_cs_note_owner(CRITICAL_SECTION* cs)
{
    XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
    if (!slot)
        return;
    slot->owner_site = g_xbox_kernel_caller;
    slot->owner_tid  = GetCurrentThreadId();
    slot->depth++;
    /* Round 5: per-thread held set (kernel_bridge.c). The slot owner
     * alone cannot name the heap-lock holder -- the 15:07 log read
     * holder_tid=0 -- so the heartbeat prints holds= per thread. */
    moh_thread_hold_note(
        (uint32_t)((uintptr_t)slot->key - (uintptr_t)g_xbox_mem_offset), 1);
}

static void xbox_cs_clear_owner(CRITICAL_SECTION* cs)
{
    XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
    if (!slot)
        return;
    if (--slot->depth <= 0) {
        slot->depth = 0;
        slot->owner_tid = 0;
        /* Round 6: a fully released lock has no bypassed levels left;
         * clear any stale count so a later take cannot skip an unlock
         * it owes. Balanced code always reaches 0 here. */
        slot->bypassed = 0;
        /* Round 5: full release -- drop it from the thread's held set. */
        moh_thread_hold_note(
            (uint32_t)((uintptr_t)slot->key - (uintptr_t)g_xbox_mem_offset),
            0);
    }
}

/* RECOMP_CS_MODE=per-thread (Round 4, bisect only — never ship).
 *
 * Default mode (no env): one shared recursive pthread mutex per guest
 * CS, via xbox_cs_shadow — the same lock every guest thread contends
 * on, correct Win32 semantics. Verified in win32_compat.c:
 * InitializeCriticalSection creates the mutex with
 * PTHREAD_MUTEX_RECURSIVE, and the same mutex is locked for every
 * guest thread, so same-thread re-entry succeeds and only a different
 * thread blocks. That is why the 2026-12-06 boot hang cannot be a
 * self-deadlock: the main thread's malloc at 0x001F2D1A waits on the
 * heap lock because a WORKER thread holds it, not because it took the
 * lock itself earlier.
 *
 * per-thread mode gives each guest thread its own recursive mutex per
 * guest CS, so no thread ever blocks on another's heap lock. Unsafe to
 * ship: the guest's heap lock is shared precisely so two threads cannot
 * run the heap's linked-list surgery at once, and per-thread locks let
 * them. If the boot passes the malloc with per-thread mode and hangs
 * (or corrupts) later, the stall was the heap lock's holder, not the
 * lock itself; if it still stalls at the same malloc, the holder is
 * itself stuck on something else (check the Threads: line).
 *
 * RECOMP_CS_MODE=single (the pre-existing mode) is different again: it
 * collapses every guest lock into one global recursive mutex.
 * TryEnter (ordinal 306) still uses its own shared shadow in the
 * bridge (kernel_bridge.c); the heap path uses plain Enter (277), so
 * the bisect is unaffected for the boot hang.
 * Windows is untouched by any of this: the POSIX branches only. */
#ifndef _WIN32
static int g_cs_pt_mode = -1; /* -1 = undecided, 0 = off, 1 = per-thread */
static int xbox_cs_pt_mode(void)
{
    if (g_cs_pt_mode < 0) {
        const char *m = getenv("RECOMP_CS_MODE");
        g_cs_pt_mode = (m && !strcmp(m, "per-thread")) ? 1 : 0;
        if (g_cs_pt_mode)
            fprintf(stderr, "  [CS] RECOMP_CS_MODE=per-thread: BISECT ONLY, "
                            "each guest thread has its own heap lock\n");
    }
    return g_cs_pt_mode;
}

#define MOH_PT_LOCKS 64
typedef struct {
    uintptr_t key; /* guest VA of the critical section */
    pthread_t tid;
    pthread_mutex_t m;
    int used;
} moh_pt_lock_t;
static moh_pt_lock_t g_pt_locks[MOH_PT_LOCKS];

static pthread_mutex_t *xbox_pt_lock(PRTL_CRITICAL_SECTION guest, int create)
{
    pthread_t self = pthread_self();
    uintptr_t key = (uintptr_t)guest;
    int i, free_slot = -1;
    for (i = 0; i < MOH_PT_LOCKS; i++) {
        if (g_pt_locks[i].used && g_pt_locks[i].key == key &&
            pthread_equal(g_pt_locks[i].tid, self))
            return &g_pt_locks[i].m;
        if (free_slot < 0 && !g_pt_locks[i].used)
            free_slot = i;
    }
    if (!create || free_slot < 0)
        return NULL;
    {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&g_pt_locks[free_slot].m, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    g_pt_locks[free_slot].key = key;
    g_pt_locks[free_slot].tid = self;
    g_pt_locks[free_slot].used = 1;
    return &g_pt_locks[free_slot].m;
}
#endif /* _WIN32 */

/* Round 6: RECOMP_CS_REENTRY (default 1, 0 disables). A Win32 critical
 * section is recursive: re-entry by the owning thread must succeed. The
 * 15:47 device log froze with the main thread holding the heap lock
 * 0x00F81610 (Threads: holds=0x00F81610, cs_enters=621, cs_leaves=620)
 * and blocked re-entering it from malloc (blocked_caller=0x001F2D1A) --
 * a self-deadlock the code says cannot happen, because
 * InitializeCriticalSection creates a PTHREAD_MUTEX_RECURSIVE mutex and
 * xbox_cs_shadow returns the same slot for the same key. Whatever makes
 * the underlying mutex refuse its owner (a non-recursive mutex on some
 * creation path, a second mutex object answering for the same guest CS),
 * the slot record is the authority this layer has: it can only name this
 * thread because this thread took the lock and never released it to
 * depth 0. So when the recorded owner re-enters, the take is granted on
 * the slot record even if the pthread TryEnter fails (logged, first 8).
 * The bypassed level is counted in the slot so the matching Leave skips
 * the unlock instead of unlocking early. RECOMP_CS_REENTRY=0 restores
 * the pre-round-6 behaviour (block in EnterCriticalSection).
 *
 * Round 7 correction: the 16:20 log re-reads the 15:47 freeze. The main
 * thread was NOT blocked re-entering the lock: holder_tid=1003,
 * owner_site=0x001F2D1A, depth=1 -- it took the heap lock once, at the
 * malloc Enter itself (the same site blocked_caller names), and then
 * spun in the allocator body past the Enter, in pure guest code. The
 * fast path below therefore did not fire for that call (a first-level
 * Enter, not a re-entry), and it stays here only as a safety net.
 * What round 7 DID find in it is an unsound assumption: TryEnter
 * failing while the slot record says "me" does not prove this thread
 * holds the mutex. A stale record (owner "me", mutex held by another
 * thread) would grant this thread the lock it does not hold, letting
 * two threads run the CRT allocator body at once and corrupt the heap's
 * free lists -- the cyclic-list spin the 16:20 log shows. The bypass
 * below now requires the mutex itself to agree (cs->OwningThread names
 * this thread); otherwise the thread blocks in the normal Enter, which
 * is always correct. */
static int xbox_cs_reentry_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("RECOMP_CS_REENTRY");
        mode = (!v || strcmp(v, "0") != 0) ? 1 : 0;
    }
    return mode;
}

/* Round 6: live holder of a guest CS, for the Android heartbeat. The
 * contention path writes g_moh_blocked_* once, at the first contention;
 * a frozen boot then keeps showing that snapshot even if the owner
 * changed. The heartbeat calls this every sample so holder_tid /
 * owner_site / depth read the same live slot the [CS] line reads. 0s
 * when the CS has no shadow slot. cs_va is the guest VA. */
void xbox_cs_blocked_holder(uint32_t cs_va, uint32_t *tid, uint32_t *site,
                            uint32_t *depth)
{
    CRITICAL_SECTION *cs;
    XBOX_CS_SLOT *slot;

    if (tid) *tid = 0;
    if (site) *site = 0;
    if (depth) *depth = 0;
    if (!cs_va)
        return;
    cs = xbox_cs_shadow(
        (PRTL_CRITICAL_SECTION)((uintptr_t)cs_va + (uintptr_t)g_xbox_mem_offset));
    if (!cs)
        return;
    slot = xbox_cs_slot_of(cs);
    if (!slot)
        return;
    if (tid) *tid = (uint32_t)slot->owner_tid;
    if (site) *site = slot->owner_site;
    if (depth) *depth = (uint32_t)slot->depth;
}

VOID __stdcall xbox_RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
#ifndef _WIN32
    if (xbox_cs_pt_mode()) {
        pthread_mutex_t *m = xbox_pt_lock(CriticalSection, 1);
        if (m) {
            CRITICAL_SECTION* cs;
            InterlockedIncrement(&g_cs_enters);
            crt_lock_trace("take", CriticalSection);
            pthread_mutex_lock(m);
            /* Diagnostics only: the shadow slot can only name one
             * owner, and in this mode several threads "own" the lock
             * at once. */
            cs = xbox_cs_shadow(CriticalSection);
            if (cs) xbox_cs_note_owner(cs);
            g_moh_blocked_cs_va = 0;
            return;
        }
        /* Table full: fall through to the shared lock. */
    }
#endif
    /* Read RECOMP_CS_MODE before the guest check, as TryEnter does: the
     * mode is otherwise only read inside xbox_cs_shadow, so the first
     * Enter of the run would take the shadow lock for a lock every later
     * Enter/Leave runs on the guest bytes -- two locks for one CS. */
    if (g_cs_single_mode < 0)
        (void)xbox_cs_shadow(CriticalSection);
    if (g_cs_single_mode == 2) {           /* guest-struct mode */
        uint8_t* g = (uint8_t*)CriticalSection;
        uint32_t gva = (uint32_t)((uintptr_t)g - (uintptr_t)g_xbox_mem_offset);
        volatile LONG* lock = (volatile LONG*)(g + 0x10);
        uint32_t* rec  = (uint32_t*)(g + 0x14);
        volatile uint32_t* owner = (volatile uint32_t*)(g + 0x18);
        uint32_t me = xbox_cs_guest_tid();
        LONG v;
        cs_watch("take", CriticalSection);
        v = InterlockedCompareExchange(lock, 0, -1);
        if (cs_guest_is_cs(g)) {
            if (v == -1) {                 /* was free: ours */
                *owner = me;
                *rec = 1;
                return;
            }
            if (*owner == me) {            /* ours: recurse */
                InterlockedIncrement(lock);
                (*rec)++;
                return;
            }
            {
                LONG v2 = InterlockedIncrement(lock);
                if (v2 == 0 || *owner == me) {
                    if (*owner != me) { *owner = me; *rec = 1; }
                    else (*rec)++;
                    return;
                }
                HANDLE sem = xbox_cs_sem(gva, 1);
                if (sem) {
                    cs_watch("wait", CriticalSection);
                    WaitForSingleObject(sem, INFINITE);
                    *owner = me;
                    *rec = 1;
                    cs_watch("woke", CriticalSection);
                } else {
                    /* No semaphore room (table full): the bytes are still
                     * ours to wait on -- spin at yield priority rather than
                     * split the lock with the shadow path. */
                    while (InterlockedCompareExchange(lock, 0, -1) != -1)
                        SwitchToThread();
                    *owner = me;
                    *rec = 1;
                }
            }
            return;
        }
        if (v == 0 && *owner == 0 && *rec == 0
                  && *(volatile uint32_t*)(g + 0x08) == 0) {
            /* Statically zeroed, never announced: claim by ownership. The
             * list entry being nulled too keeps the claim conservative --
             * an initialised one is self-linked, not zero. The claim
             * writes the marker, which is what makes it a guest-bytes
             * lock from here on; the lock word goes to 0 (held, no
             * waiters) first, so a racing Enter that reads the marker
             * counts itself in and waits. -1 would mark it free while
             * owned, and the claimant's Leave would take it to -2. */
            if (InterlockedCompareExchange((volatile LONG*)owner,
                                           (LONG)me, 0) == 0) {
                *(volatile LONG*)lock = 0;          /* held by us, no waiters */
                *(volatile uint32_t*)(g + 0x00) = CS_GUEST_MARKER;
                *rec = 1;
                return;
            }
        }
        /* Not a guest-bytes lock and not claimable: the shadow owns it. */
    }
    {
    CRITICAL_SECTION* cs = xbox_cs_shadow(CriticalSection);
    if (!cs)
        return;
    InterlockedIncrement(&g_cs_enters);
    crt_lock_trace("take", CriticalSection);
    cs_watch("take", CriticalSection);
    /* Round 6 re-entry fast path (see xbox_cs_reentry_mode): the recorded
     * owner re-entering its own CS must succeed. Try the mutex first --
     * on a healthy recursive mutex this is the whole story. If it fails
     * while the slot says this thread owns the lock, proceed on the slot
     * record instead of deadlocking, and count the bypassed level so the
     * matching Leave does not unlock early. */
    if (xbox_cs_reentry_mode()) {
        XBOX_CS_SLOT *slot = xbox_cs_slot_of(cs);
        if (slot && slot->depth > 0 &&
            (unsigned long)slot->owner_tid ==
                (unsigned long)GetCurrentThreadId()) {
            if (TryEnterCriticalSection(cs)) {
                xbox_cs_note_owner(cs);
                return;
            }
            /* Round 7: TryEnter failing does NOT prove this thread holds
             * the mutex -- it only proves somebody does. The slot record
             * is a diagnostic cache, and a stale one saying "me" while
             * another thread holds the mutex would grant this thread a
             * lock it does not hold, letting two threads run the CRT
             * allocator body at once and corrupt the heap's free lists
             * (the 16:20 log's cyclic-list spin). The mutex itself is
             * the authority: win32_compat writes OwningThread on a
             * successful take and clears it at the depth-0 Leave. Bypass
             * only when it names this thread; otherwise fall through to
             * the contended path below and block, which is always
             * correct. */
            if ((void *)(uintptr_t)GetCurrentThreadId() !=
                cs->OwningThread) {
                static int refused_logs = 0;
                if (refused_logs < 8) {
                    refused_logs++;
                    fprintf(stderr,
                            "  [CS] RE-ENTRY refused cs=0x%08X: slot owner"
                            " is this thread %lu but mutex OwningThread is"
                            " %lu -- blocking instead (stale owner record)\n",
                            (uint32_t)((uintptr_t)CriticalSection
                                     - (uintptr_t)g_xbox_mem_offset),
                            (unsigned long)GetCurrentThreadId(),
                            (unsigned long)(uintptr_t)cs->OwningThread);
                    fflush(stderr);
#ifdef __ANDROID__
                    {
                        char buf[256];
                        snprintf(buf, sizeof(buf),
                                 "[CS] RE-ENTRY refused cs=0x%08X slot"
                                 " owner is this thread %lu but mutex"
                                 " OwningThread is %lu -- blocking",
                                 (uint32_t)((uintptr_t)CriticalSection
                                          - (uintptr_t)g_xbox_mem_offset),
                                 (unsigned long)GetCurrentThreadId(),
                                 (unsigned long)(uintptr_t)cs->OwningThread);
                        moh_android_log(buf);
                    }
#endif
                }
                /* Fall through to the contended path below. */
            } else {
                static int reentry_logs = 0;
                if (reentry_logs < 8) {
                    reentry_logs++;
                    fprintf(stderr,
                            "  [CS] RE-ENTRY cs=0x%08X owner is this thread"
                            " %lu but TryEnter failed -- proceeding on the"
                            " slot record (RECOMP_CS_REENTRY=0 restores the"
                            " old block)\n",
                            (uint32_t)((uintptr_t)CriticalSection
                                     - (uintptr_t)g_xbox_mem_offset),
                            (unsigned long)GetCurrentThreadId());
                    fflush(stderr);
#ifdef __ANDROID__
                    {
                        char buf[256];
                        snprintf(buf, sizeof(buf),
                                 "[CS] RE-ENTRY cs=0x%08X owner is this"
                                 " thread %lu but TryEnter failed --"
                                 " proceeding on the slot record",
                                 (uint32_t)((uintptr_t)CriticalSection
                                          - (uintptr_t)g_xbox_mem_offset),
                                 (unsigned long)GetCurrentThreadId());
                        moh_android_log(buf);
                    }
#endif
                }
                slot->bypassed++;
                xbox_cs_note_owner(cs);
                return;
            }
        }
    }
    if (TryEnterCriticalSection(cs)) {
        xbox_cs_note_owner(cs);
        return;
    }
    /* The holder is recorded for the heartbeat even when the stderr report
     * below is capped: a frozen boot's contention is usually the first one,
     * but the globals must name the holder whenever it happens. Updated
     * unconditionally (not inside the <=16 cap): the heartbeat's [DEADLOCK?]
     * line reads these long after the 16th report. Prefer the slot's owner
     * thread id: the host CRITICAL_SECTION's OwningThread was never written
     * on POSIX before round 4, so it read 0 for every holder and the
     * 2026-12-06 log said "held by thread 0". */
    {
        XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
        if (slot && slot->owner_tid) {
            g_moh_blocked_holder_tid = (uint32_t)slot->owner_tid;
            g_moh_blocked_owner_site = slot->owner_site;
            g_moh_blocked_depth = (uint32_t)slot->depth;
        } else {
            g_moh_blocked_holder_tid = (uint32_t)(uintptr_t)cs->OwningThread;
            /* Round 5: these are NOT left alone here. The old code only
             * wrote them in the if-branch, so when the slot owner was 0
             * the heartbeat printed whatever a previous, unrelated
             * contention had left behind -- in the 15:07 log they read
             * 0 only because nothing had ever written them. Zero them
             * so "owner unknown" is explicit, not stale. */
            g_moh_blocked_owner_site = 0;
            g_moh_blocked_depth = 0;
        }
        g_moh_blocked_waiter_tid = (uint32_t)GetCurrentThreadId();
    }
    if (InterlockedIncrement(&g_cs_contention_reports) <= 16) {
        fprintf(stderr, "  [CS] thread %lu waiting on guest lock 0x%08X"
                        " (held by thread %lu)\n",
                GetCurrentThreadId(),
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset),
                (unsigned long)(uintptr_t)cs->OwningThread);
        {
            int idx = xbox_crt_lock_index(
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset));
            if (idx >= 0)
                fprintf(stderr, "  [CS]   that is CRT lock %d\n", idx);
        }
        {
            /* Where the holder took it. The waiter's own backtrace below
             * says who is blocked; this is the half that says who to look
             * at. */
            XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
            if (slot && slot->owner_tid) {
                fprintf(stderr, "  [CS]   holder thread %lu took it at guest"
                                " 0x%08X (depth %ld)\n",
                        slot->owner_tid, slot->owner_site, slot->depth);
            }
        }
        /* NOTE: LONG is int32_t in this codebase (xbox_winnt.h), so %ld
         * on g_cs_enters/g_cs_leaves read 8 bytes and printed garbage
         * high halves (the 2026-12-06 log showed enters=506806141293).
         * %d with the real 32-bit counts. */
        fprintf(stderr, "  [CS] enters=%d leaves=%d (outstanding %d)\n",
                (int)g_cs_enters, (int)g_cs_leaves,
                (int)(g_cs_enters - g_cs_leaves));
        xbox_guest_backtrace(10);
        fflush(stderr);
#ifdef __ANDROID__
        {
            /* Same facts, in moh-runtime.log: the user shares that file,
             * not logcat. The backtrace stays stderr-only; the caller VA
             * is already in the heartbeat's blocked_caller field. The
             * holder runtime thread id comes from the slot (the only
             * truthful source before round 4 fixed OwningThread); the
             * waiter's id is GetCurrentThreadId() — a runtime-assigned
             * id, NOT the Linux tid printed on worker-started lines. */
            char buf[512];
            int idx = xbox_crt_lock_index(
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset));
            XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
            snprintf(buf, sizeof(buf),
                     "[CS] thread %lu waiting on guest lock 0x%08X (held by thread %lu)%s holder_tid=%lu holder took it at guest 0x%08X (depth %u) enters=%d leaves=%d",
                     GetCurrentThreadId(),
                     (uint32_t)((uintptr_t)CriticalSection
                                - (uintptr_t)g_xbox_mem_offset),
                     (unsigned long)(uintptr_t)cs->OwningThread,
                     idx >= 0 ? " [CRT lock]" : "",
                     slot ? (unsigned long)slot->owner_tid : 0ul,
                     g_moh_blocked_owner_site, g_moh_blocked_depth,
                     (int)g_cs_enters, (int)g_cs_leaves);
            moh_android_log(buf);
        }
#endif
    }
    /* Contended: the holder is a guest thread that needs the CPU to leave
     * it (RECOMP_GUEST_LOCK), so tell the waiters the CPU is free now. */
    xbox_GuestCpuBlocked();
    /* Round 6: name the stage for the heartbeat (Threads: blocked=cs).
     * blocked_caller/cs alone cannot say whether the thread is inside
     * this EnterCriticalSection or already past it and waiting for the
     * guest CPU -- the 15:47 log's main thread could be either. */
    moh_thread_block_note(1);
    EnterCriticalSection(cs);
    moh_thread_block_note(0);
    xbox_cs_note_owner(cs);
    if (g_cs_contention_reports <= 16) {
        fprintf(stderr, "  [CS] thread %lu acquired 0x%08X\n",
                GetCurrentThreadId(),
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset));
        fflush(stderr);
    }
    }
}

/* Takes the same lock Enter and Leave use, in either mode: a lock taken
 * here is released by Leave, so a table of its own left Leave releasing a
 * host lock the thread never took. */
BOOLEAN __stdcall xbox_RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    CRITICAL_SECTION* cs;

    cs_watch("try", CriticalSection);
#ifndef _WIN32
    /* Per-thread mode first, as in Enter: a lock taken here is released
     * by Leave's per-thread branch, so TryEnter must take the same
     * per-thread mutex, not the guest bytes or the shadow. The mutex is
     * recursive and only this thread ever holds it, so the try succeeds
     * unless the table is full -- then fall through, as Enter does. */
    if (xbox_cs_pt_mode()) {
        pthread_mutex_t *m = xbox_pt_lock(CriticalSection, 1);
        if (m) {
            CRITICAL_SECTION* shadow;
            if (pthread_mutex_trylock(m) != 0)
                return FALSE;
            InterlockedIncrement(&g_cs_enters);
            crt_lock_trace("take", CriticalSection);
            shadow = xbox_cs_shadow(CriticalSection);
            if (shadow) xbox_cs_note_owner(shadow);
            g_moh_blocked_cs_va = 0;
            return TRUE;
        }
        /* Table full: fall through to the shared lock. */
    }
#endif
    if (g_cs_single_mode < 0)
        (void)xbox_cs_shadow(CriticalSection);      /* reads the mode */
    if (g_cs_single_mode == 2) {
        uint8_t* g = (uint8_t*)CriticalSection;
        volatile LONG* lock = (volatile LONG*)(g + 0x10);
        uint32_t* rec  = (uint32_t*)(g + 0x14);
        volatile uint32_t* owner = (volatile uint32_t*)(g + 0x18);
        uint32_t me = xbox_cs_guest_tid();
        if (cs_guest_is_cs(g)) {
            if (InterlockedCompareExchange(lock, 0, -1) == -1) {
                *owner = me;
                *rec = 1;
                return TRUE;
            }
            if (*owner == me) {
                InterlockedIncrement(lock);
                (*rec)++;
                return TRUE;
            }
            return FALSE;
        }
        if (*lock == 0 && *owner == 0 && *rec == 0
                       && *(volatile uint32_t*)(g + 0x08) == 0
                       && InterlockedCompareExchange((volatile LONG*)owner,
                                                     (LONG)me, 0) == 0) {
            /* Statically zeroed: claimed as Enter claims it. */
            *(volatile LONG*)lock = 0;
            *(volatile uint32_t*)(g + 0x00) = CS_GUEST_MARKER;
            *rec = 1;
            return TRUE;
        }
    }
    cs = xbox_cs_shadow(CriticalSection);
    if (!cs || !TryEnterCriticalSection(cs))
        return FALSE;
    InterlockedIncrement(&g_cs_enters);
    xbox_cs_note_owner(cs);
    return TRUE;
}

/* Round 5: RECOMP_CS_GUARD (default 1, 0 disables). A Leave from a thread
 * that is not the recorded owner is unbalanced: on the real Xbox kernel
 * RtlLeaveCriticalSection does not validate the owner, but here the
 * pthread unlock by a non-owner fails with EPERM while the old code had
 * already cleared the slot owner -- so the mutex stayed locked with
 * owner_tid=0 and the heartbeat could not name the holder. That is the
 * 15:07 log's state (heap lock 0x00F81610, holder_tid=0, depth=0). The
 * guard skips the clear and the unlock for such a Leave and logs it, so
 * the owner record survives and the culprit is visible; the owner thread's
 * own later Leave still releases the lock. A Leave on a lock nobody holds
 * is skipped the same way. */
static int xbox_cs_leave_guard(void)
{
    static int guard = -1;
    if (guard < 0) {
        const char* v = getenv("RECOMP_CS_GUARD");
        guard = (!v || strcmp(v, "0") != 0) ? 1 : 0;
    }
    return guard;
}

VOID __stdcall xbox_RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
#ifndef _WIN32
    if (xbox_cs_pt_mode()) {
        pthread_mutex_t *m = xbox_pt_lock(CriticalSection, 0);
        if (m) {
            CRITICAL_SECTION* cs = xbox_cs_shadow(CriticalSection);
            InterlockedIncrement(&g_cs_leaves);
            crt_lock_trace("drop", CriticalSection);
            if (cs) xbox_cs_clear_owner(cs);
            pthread_mutex_unlock(m);
            return;
        }
        /* No per-thread lock for this CS: it was taken on the shared
         * lock (table full at Enter time) — fall through. */
    }
#endif
    /* As in Enter: read the mode first, so a first-call Leave cannot
     * release the shadow for a lock held on the guest bytes. */
    if (g_cs_single_mode < 0)
        (void)xbox_cs_shadow(CriticalSection);
    if (g_cs_single_mode == 2 && cs_guest_is_cs((const uint8_t*)CriticalSection)) {
        uint8_t* g = (uint8_t*)CriticalSection;
        uint32_t gva = (uint32_t)((uintptr_t)g - (uintptr_t)g_xbox_mem_offset);
        volatile LONG* lock = (volatile LONG*)(g + 0x10);
        uint32_t* rec  = (uint32_t*)(g + 0x14);
        volatile uint32_t* owner = (volatile uint32_t*)(g + 0x18);
        cs_watch("drop", CriticalSection);
        if (*owner != xbox_cs_guest_tid())
            return;                        /* not ours: ignore, as the shadow does */
        if (--(*rec) == 0) {
            *owner = 0;
            if (InterlockedDecrement(lock) >= 0) {  /* waiters pending */
                /* Created here if need be: a waiter counts itself in before
                 * it makes the semaphore, and a release in between was lost. */
                HANDLE sem = xbox_cs_sem(gva, 1);
                if (sem)
                    ReleaseSemaphore(sem, 1, NULL);
            }
        } else {
            InterlockedDecrement(lock);
        }
        return;
    }
    {
    CRITICAL_SECTION* cs = xbox_cs_shadow(CriticalSection);
    if (cs) {
        if (xbox_cs_leave_guard()) {
            XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
            if (slot && slot->depth > 0 &&
                (unsigned long)slot->owner_tid !=
                    (unsigned long)GetCurrentThreadId()) {
                static int unbalanced_logs = 0;
                if (unbalanced_logs < 8) {
                    unbalanced_logs++;
                    fprintf(stderr, "  [CS] UNBALANCED LEAVE cs=0x%08X"
                                    " caller=0x%08X owner_tid=%lu depth=%ld"
                                    " -- skipped, lock stays with its owner\n",
                            (uint32_t)((uintptr_t)CriticalSection
                                     - (uintptr_t)g_xbox_mem_offset),
                            g_xbox_kernel_caller,
                            slot->owner_tid, slot->depth);
                    fflush(stderr);
#ifdef __ANDROID__
                    {
                        char buf[256];
                        snprintf(buf, sizeof(buf),
                                 "[CS] UNBALANCED LEAVE cs=0x%08X caller=0x%08X"
                                 " owner_tid=%lu depth=%ld -- skipped",
                                 (uint32_t)((uintptr_t)CriticalSection
                                          - (uintptr_t)g_xbox_mem_offset),
                                 g_xbox_kernel_caller,
                                 slot->owner_tid, slot->depth);
                        moh_android_log(buf);
                    }
#endif
                }
                return;
            }
            if (slot && slot->depth <= 0) {
                static int unheld_logs = 0;
                if (unheld_logs < 8) {
                    unheld_logs++;
                    fprintf(stderr, "  [CS] LEAVE on unheld lock cs=0x%08X"
                                    " caller=0x%08X -- skipped\n",
                            (uint32_t)((uintptr_t)CriticalSection
                                     - (uintptr_t)g_xbox_mem_offset),
                            g_xbox_kernel_caller);
                    fflush(stderr);
                }
                return;
            }
        }
        InterlockedIncrement(&g_cs_leaves);
        crt_lock_trace("drop", CriticalSection);
        cs_watch("drop", CriticalSection);
        xbox_cs_clear_owner(cs);
        /* Round 6: a level taken through the re-entry fast path never
         * locked the pthread mutex, so there is nothing to unlock for
         * it. Consume one bypassed level instead; unlocking here would
         * free the mutex while an outer mutex-backed level still holds
         * it (or fail with EPERM on a mutex this thread never locked). */
        {
            XBOX_CS_SLOT *slot = xbox_cs_slot_of(cs);
            if (slot && slot->bypassed > 0) {
                slot->bypassed--;
            } else {
                LeaveCriticalSection(cs);
            }
        }
    }
    }
}

VOID __stdcall xbox_RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    cs_watch("init", CriticalSection);
    if (g_cs_single_mode == 2) {
        uint8_t* g = (uint8_t*)CriticalSection;
        *(uint32_t*)(g + 0x00) = 0x00040001u;   /* Type 1, Size 4 (as measured) */
        *(uint32_t*)(g + 0x04) = 0;
        *(uint32_t*)(g + 0x08) = (uint32_t)((uintptr_t)g + 0x08 - (uintptr_t)g_xbox_mem_offset);  /* Flink: self */
        *(uint32_t*)(g + 0x0C) = (uint32_t)((uintptr_t)g + 0x08 - (uintptr_t)g_xbox_mem_offset);  /* Blink: self */
        *(uint32_t*)(g + 0x10) = (uint32_t)-1;  /* LockCount: free */
        *(uint32_t*)(g + 0x14) = 0;              /* RecursionCount */
        *(uint32_t*)(g + 0x18) = 0;              /* OwningThread */
        return;
    }
    /* Creating the shadow here is not required -- Enter does it -- but doing
     * it now keeps the first Enter off the exclusive path. */
    (void)xbox_cs_shadow(CriticalSection);
}

/* ============================================================================
 * NTSTATUS → Win32 Error Code Mapping
 * ============================================================================ */

ULONG __stdcall xbox_RtlNtStatusToDosError(NTSTATUS Status)
{
    switch (Status) {
        case STATUS_SUCCESS:                    return ERROR_SUCCESS;
        case STATUS_INVALID_PARAMETER:          return ERROR_INVALID_PARAMETER;
        case STATUS_NO_MEMORY:                  return ERROR_NOT_ENOUGH_MEMORY;
        case STATUS_INSUFFICIENT_RESOURCES:     return ERROR_NO_SYSTEM_RESOURCES;
        case STATUS_ACCESS_DENIED:              return ERROR_ACCESS_DENIED;
        case STATUS_OBJECT_NAME_NOT_FOUND:      return ERROR_FILE_NOT_FOUND;
        case STATUS_OBJECT_PATH_NOT_FOUND:      return ERROR_PATH_NOT_FOUND;
        case STATUS_OBJECT_NAME_COLLISION:      return ERROR_ALREADY_EXISTS;
        case STATUS_NO_SUCH_FILE:               return ERROR_FILE_NOT_FOUND;
        case STATUS_END_OF_FILE:                return ERROR_HANDLE_EOF;
        case STATUS_INVALID_HANDLE:             return ERROR_INVALID_HANDLE;
        case STATUS_NOT_IMPLEMENTED:            return ERROR_CALL_NOT_IMPLEMENTED;
        case STATUS_UNSUCCESSFUL:               return ERROR_GEN_FAILURE;
        case STATUS_PENDING:                    return ERROR_IO_PENDING;
        case STATUS_BUFFER_OVERFLOW:            return ERROR_MORE_DATA;
        case STATUS_NO_MORE_FILES:              return ERROR_NO_MORE_FILES;
        case STATUS_NOT_SUPPORTED:              return ERROR_NOT_SUPPORTED;
        case STATUS_CANCELLED:                  return ERROR_CANCELLED;
        case STATUS_ALREADY_COMMITTED:          return ERROR_COMMITMENT_LIMIT;
        case STATUS_CONFLICTING_ADDRESSES:      return ERROR_INVALID_ADDRESS;
        default:
            /* Fall back to RtlNtStatusToDosError from ntdll if available */
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_RTL,
                "RtlNtStatusToDosError: unmapped status 0x%08X", Status);
            return ERROR_MR_MID_NOT_FOUND;
    }
}

/* ============================================================================
 * Time Conversion
 * ============================================================================ */

BOOLEAN __stdcall xbox_RtlTimeFieldsToTime(PXBOX_TIME_FIELDS TimeFields, PLARGE_INTEGER Time)
{
    SYSTEMTIME st;
    FILETIME ft;

    st.wYear         = (WORD)TimeFields->Year;
    st.wMonth        = (WORD)TimeFields->Month;
    st.wDayOfWeek    = (WORD)TimeFields->Weekday;
    st.wDay          = (WORD)TimeFields->Day;
    st.wHour         = (WORD)TimeFields->Hour;
    st.wMinute       = (WORD)TimeFields->Minute;
    st.wSecond       = (WORD)TimeFields->Second;
    st.wMilliseconds = (WORD)TimeFields->Milliseconds;

    if (!SystemTimeToFileTime(&st, &ft))
        return FALSE;

    Time->LowPart  = ft.dwLowDateTime;
    Time->HighPart = ft.dwHighDateTime;
    return TRUE;
}

VOID __stdcall xbox_RtlTimeToTimeFields(PLARGE_INTEGER Time, PXBOX_TIME_FIELDS TimeFields)
{
    FILETIME ft;
    SYSTEMTIME st;

    ft.dwLowDateTime  = Time->LowPart;
    ft.dwHighDateTime = Time->HighPart;

    if (FileTimeToSystemTime(&ft, &st)) {
        TimeFields->Year         = (SHORT)st.wYear;
        TimeFields->Month        = (SHORT)st.wMonth;
        TimeFields->Day          = (SHORT)st.wDay;
        TimeFields->Hour         = (SHORT)st.wHour;
        TimeFields->Minute       = (SHORT)st.wMinute;
        TimeFields->Second       = (SHORT)st.wSecond;
        TimeFields->Milliseconds = (SHORT)st.wMilliseconds;
        TimeFields->Weekday      = (SHORT)st.wDayOfWeek;
    } else {
        memset(TimeFields, 0, sizeof(XBOX_TIME_FIELDS));
    }
}

/* ============================================================================
 * Exception Handling
 * ============================================================================ */

VOID __stdcall xbox_RtlUnwind(PVOID TargetFrame, PVOID TargetIp, PVOID ExceptionRecord, PVOID ReturnValue)
{
    /* Delegate to Win32 RtlUnwind */
    RtlUnwind(TargetFrame, TargetIp, (PEXCEPTION_RECORD)ExceptionRecord, ReturnValue);
}

VOID __stdcall xbox_RtlRaiseException(PVOID ExceptionRecord)
{
    RaiseException(
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionCode,
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionFlags,
        ((PEXCEPTION_RECORD)ExceptionRecord)->NumberParameters,
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionInformation);
}

VOID __stdcall xbox_RtlRip(PCHAR ApiName, PCHAR Expression, PCHAR Message)
{
    xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL, "RtlRip: %s - %s: %s",
        ApiName ? ApiName : "?",
        Expression ? Expression : "?",
        Message ? Message : "?");

#ifdef _DEBUG
    DebugBreak();
#endif
}

/* ============================================================================
 * String Formatting (Rtl sprintf variants → CRT)
 * ============================================================================ */

int __cdecl xbox_RtlSnprintf(char* buffer, size_t count, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsnprintf(buffer, count, format, args);
    va_end(args);
    return result;
}

int __cdecl xbox_RtlSprintf(char* buffer, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsprintf(buffer, format, args);
    va_end(args);
    return result;
}

int __cdecl xbox_RtlVsnprintf(char* buffer, size_t count, const char* format, va_list argptr)
{
    return vsnprintf(buffer, count, format, argptr);
}

int __cdecl xbox_RtlVsprintf(char* buffer, const char* format, va_list argptr)
{
    return vsprintf(buffer, format, argptr);
}
