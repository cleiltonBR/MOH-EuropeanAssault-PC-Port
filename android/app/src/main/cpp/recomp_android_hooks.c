/*
 * Android adaptations for title-specific entry hooks.
 *
 * Keep these hooks separate from the desktop implementation in
 * source/mygame/src/recomp_manual.c: that file depends on Win32 APIs and
 * desktop runtime state. Each hook here must preserve the original guest
 * behavior while using Android/POSIX host facilities.
 */
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* Match the generated runtime's per-thread x86 register state. */
#include "kernel/xbox_memory_layout.h"   /* Lote A: g_esp is g_cpu.r_esp */
extern ptrdiff_t g_xbox_mem_offset;

/* DirectSound FlushEx bookkeeping mirrored from the desktop manual hook.
 * This is diagnostic state only: it never edits the APU stream state or
 * forces a stream to stop. */
static volatile uint32_t s_flush_mcpx;
static volatile uint64_t s_flush_monotonic_ms;

static uint64_t monotonic_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;

    return (uint64_t)now.tv_sec * 1000u
         + (uint64_t)now.tv_nsec / 1000000u;
}

/*
 * sub_002ECCBF_enter:
 * FlushEx(iface, rt, flags). The desktop hook obtains the CMcpxStream pointer
 * from *(iface + 4), equivalent to iface - 0x1C + 0x20. Preserve the guest
 * offset's sign when translating the 32-bit guest address to host memory.
 */
void sub_002ECCBF_enter(void)
{
    uint32_t stack_arg = (uint32_t)(g_esp + 4u);
    uintptr_t stack_host = (uintptr_t)((ptrdiff_t)(uintptr_t)stack_arg
                                       + g_xbox_mem_offset);
    uint32_t iface = *(volatile uint32_t *)stack_host;
    uint32_t mcpx_guest;
    uintptr_t mcpx_host;

    if (!iface) {
        s_flush_mcpx = 0;
        s_flush_monotonic_ms = monotonic_ms();
        return;
    }

    mcpx_guest = iface + 4u;
    mcpx_host = (uintptr_t)((ptrdiff_t)(uintptr_t)mcpx_guest
                            + g_xbox_mem_offset);
    s_flush_mcpx = *(volatile uint32_t *)mcpx_host;
    s_flush_monotonic_ms = monotonic_ms();
}

/*
 * sub_002ECD1F_enter:
 * The title polls DirectSound GetStatus in a tight loop while waiting for a
 * flushed stream to stop. Yield after 64 consecutive polls of the same
 * interface so the audio service thread can make progress.
 */
void sub_002ECD1F_enter(void)
{
    static _Thread_local uint32_t last_iface;
    static _Thread_local unsigned streak;
    uint32_t stack_arg = (uint32_t)(g_esp + 4u);
    uintptr_t host_addr = (uintptr_t)((ptrdiff_t)(uintptr_t)stack_arg
                                      + g_xbox_mem_offset);
    uint32_t iface = *(volatile uint32_t *)host_addr;

    if (iface != last_iface) {
        last_iface = iface;
        streak = 0;
        return;
    }

    if (++streak > 64u) {
        struct timespec delay = { 0, 1000000L };
        (void)nanosleep(&delay, NULL);
    }
}

/*
 * Lote A: the XRecomp-tools translator emits entry-hook calls for every
 * _enter hook declared in recomp_manual.c, including these two, which the
 * previous generated code never referenced from the Android build. Both
 * are implemented for real below, mirroring the desktop hooks.
 *
 * sub_002F3C24_enter: AC'97 channel reset. The guest writes RR to the
 * channel control byte and spins while it reads back set; the runtime
 * write trap clears RR as the write lands, but only while the page is
 * still protected. Re-arm the trap before the write, exactly like the
 * desktop hook.
 */
void xbox_Ac97EnsureTrap(void);

void sub_002F3C24_enter(void)
{
    xbox_Ac97EnsureTrap();
}

/*
 * sub_002F15BD_enter: CMcpxStream::GetStatus. Diagnostic only, matching
 * this file's FlushEx bookkeeping contract: if the stream flushed by
 * sub_002ECCBF_enter is still active 2 s later, log it once. It never
 * edits the APU stream state or forces a stop (the desktop hook's
 * force-stop path is opt-in via RECOMP_DS_FORCE_STOP and stays off).
 */
extern void moh_android_log(const char *message);

void sub_002F15BD_enter(void)
{
    static volatile uint32_t dumped;
    uint32_t mcpx = g_ecx;
    uint16_t state;
    uintptr_t state_host;
    char buf[160];

    if (!mcpx || mcpx != s_flush_mcpx)
        return;
    if (dumped == mcpx)
        return;
    if (monotonic_ms() - s_flush_monotonic_ms <= 2000u)
        return;

    state_host = (uintptr_t)((ptrdiff_t)(uintptr_t)(mcpx + 0x12u)
                             + g_xbox_mem_offset);
    state = *(volatile uint16_t *)state_host;
    if ((state & 3u) != 3u)
        return;

    dumped = mcpx;
    __builtin_snprintf(buf, sizeof(buf),
                       "[LOTE-A][DSOUND] stream 0x%08X still active 2 s "
                       "after FlushEx (state 0x%04X)",
                       mcpx, state);
    moh_android_log(buf);
}
