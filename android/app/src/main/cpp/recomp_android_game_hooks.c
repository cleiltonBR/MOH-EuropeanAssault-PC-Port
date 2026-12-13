/*
 * Android-only adapters for the game's manually lifted functions.
 *
 * The core game update bodies are shared with the Windows build. Desktop-only
 * mouse aim, sprint injection, FOV experiments and profiling callbacks are
 * intentionally not enabled here until their Android input/UI counterparts
 * exist. The underlying lifted update routines still execute.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <android/log.h>
#include "platform/xbox_winnt.h"
#include "kernel/kernel.h"
#include "kernel/xbox_memory_layout.h"

/* The guest registers are thread-local globals in the runtime
 * (recomp_types.h); the _enter hooks below read the call argument
 * from g_ecx, and the sub_000BF900_enter hook reads its stack
 * argument through g_esp. */
/* Lote A: registers are g_cpu fields (xbox_memory_layout.h). */
/* Lote A: registers are g_cpu fields (xbox_memory_layout.h). */

void game_patch_000137C0(void);
void game_patch_0017B210(void);
void game_patch_001149E0(void);
void game_patch_00114B60(void);
void game_patch_0011AC60(void);
void game_patch_001AD630(void);
void game_patch_00196467(void);

/* The Windows launcher samples the game thread for profiling. Android has no
 * sampler yet; keep the shared frame-limiter patch independent of that tool. */
void game_sampler_note_thread(void) {}

extern void moh_android_note_frame(void);

/* Log to both logcat and moh-runtime.log (native_entry.cpp). The hook used
 * to bail silently (see sub_002DE0C0_enter): if it bails on the first
 * BlockOnTime the semaphore target is never installed and the guest's
 * fence spin can never exit — and nothing in the shared log said so. */
extern void moh_android_log(const char* message);

static void moh_hook_logf(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "MOH-Recomp", "%s", buf);
    moh_android_log(buf);
}

/* Note: this file previously used the g_xbox_mem_offset global in
 * moh_guest_read32() without declaring it, which broke the NDK build of
 * moh_generated_recomp_arm64 and turned CI red at 725a9d6 (2026-11-25).
 * Fixed in ac8923d by using the xbox_GetMemoryOffset() accessor instead;
 * no extern declaration for the global is needed here. */

void sub_000137C0(void)
{
    game_patch_000137C0();
    moh_android_note_frame();
}

void sub_0017B210(void) { game_patch_0017B210(); }
void sub_001149E0(void) { game_patch_001149E0(); }
void sub_00114B60(void) { game_patch_00114B60(); }
void sub_0011AC60(void) { game_patch_0011AC60(); }
void sub_001AD630(void) { game_patch_001AD630(); }
void sub_00196467(void) { game_patch_00196467(); }

/* Android equivalents for the small game-patch settings surface.
 * Desktop mouse/keyboard controls are not enabled on Android yet, so their
 * counters remain neutral and developer hotkeys stay opt-in. */
volatile unsigned g_mkb_rt_presses = 0;
volatile double g_mkb_gate_until_ms = 0.0;

int game_dev_keys(void)
{
    const char *value = getenv("RECOMP_DEV_KEYS");
    return value && *value && *value != '0';
}

int game_blood_get(void)
{
    const char *value = getenv("RECOMP_BLOOD");
    int level = value && *value ? atoi(value) : 0;
    return level < 0 ? 0 : level > 3 ? 3 : level;
}

/* Mouse-only aim correction has no Android counterpart yet. These report the
 * neutral, unscoped game view rather than inventing touch/gamepad state. */
int game_scope_up(void) { return 0; }
float game_view_fov_deg(void) { return 70.0f; }

extern int moh_android_is_foreground(void);

HWND GetForegroundWindow(void)
{
    return moh_android_is_foreground()
        ? (HWND)(uintptr_t)1 : (HWND)0;
}

DWORD GetWindowThreadProcessId(HWND window, LPDWORD process_id)
{
    if (!window) {
        if (process_id) *process_id = 0;
        return 0;
    }
    if (process_id) *process_id = (DWORD)getpid();
    /* The caller only compares the process id; no Win32 window thread exists. */
    return 1;
}

void recomp_osd_show(const char *message)
{
    __android_log_print(ANDROID_LOG_INFO, "MOH-Recomp", "%s",
                        message ? message : "");
}

/* Optional desktop FOV instrumentation/overrides. */
void sub_0018B480_enter(void) {}
void sub_0018E150_enter(void) {}
void sub_001C68C0_enter(void) {}

/*
 * Android D3D_BlockOnTime bridge.
 *
 * The desktop hook registers the guest semaphore with the NV2A pushbuffer
 * executor and handles D3D software method 5 by signalling the device's busy
 * event. This is not timing instrumentation: without the semaphore target,
 * BACK_END_WRITE_SEMAPHORE_RELEASE cannot complete the guest fence; without
 * the software-method callback, a title that waits for the GPU interrupt can
 * sleep forever.
 *
 * Keep the guest addresses and callback semantics identical to the original
 * game patch, but use the Android runtime's already-linked kernel/NV2A code.
 */
#define MOH_GAME_D3D_DEVICE_PTR 0x002E9548u
#define MOH_GAME_D3D_BUSY_EVENT 0x1DCCu

extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);
extern void nv2a_pb_set_swmethod_handler(void (*fn)(uint32_t param));
extern void xbox_KeSetEventGuest(uint32_t guest_va);

static int s_d3d_pb_hooks_installed;

static int moh_guest_dword_readable(uint32_t va)
{
    const uint64_t end = (uint64_t)va + sizeof(uint32_t);
    const size_t mapped = xbox_GetMappedSize();

    if (!xbox_GetMemoryBase() || va < 0x1000u)
        return 0;
    if (end <= mapped)
        return 1;
    return va >= XBOX_CONTIG_BASE
        && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

static uint32_t moh_guest_read32(uint32_t va)
{
    /* Use the xbox_GetMemoryOffset() accessor (declared in
     * kernel/xbox_memory_layout.h, already included above) instead of the
     * g_xbox_mem_offset global: this file never declared that variable, so
     * using it here was a compile error ("'g_xbox_mem_offset' undeclared")
     * that broke the moh_generated_recomp_arm64 target in CI from 725a9d6
     * on. The accessor returns the same offset (g_memory_offset). */
    const uintptr_t host = (uintptr_t)((ptrdiff_t)(uintptr_t)va
                                       + xbox_GetMemoryOffset());
    return *(volatile uint32_t *)host;
}

static void moh_d3d_swmethod(uint32_t param)
{
    uint32_t device;
    uint64_t event_va;

    if ((param & 0x1Fu) != 5u
            || !moh_guest_dword_readable(MOH_GAME_D3D_DEVICE_PTR))
        return;

    device = moh_guest_read32(MOH_GAME_D3D_DEVICE_PTR);
    event_va = (uint64_t)device + MOH_GAME_D3D_BUSY_EVENT;
    if (!device || event_va > UINT32_MAX
            || !moh_guest_dword_readable((uint32_t)event_va))
        return;

    xbox_KeSetEventGuest((uint32_t)event_va);
}

static void moh_guest_write32(uint32_t va, uint32_t value)
{
    if (!moh_guest_dword_readable(va)) return;
    *(volatile uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset()) =
        value;
}

/* Round 16 (Android port): cap the sub_001C57D0 loop bound at entry.
 * The loop grinds over a garbage count at MEM32(next+0x10), where
 * next = MEM32(Q) and Q is the call argument in ecx
 * (recomp_0013.c:6084-6085). The recompiler emits the _enter call
 * only for functions the manual file defines a hook for at
 * GENERATION time (tools/recomp/manual_scan.py), so this takes
 * effect on the next recompilation; until then the Android runtime
 * redirects the call through the PLT/GOT (native_entry.cpp,
 * moh_57d0_hook_install). The cap (RECOMP_57D0_MAX_COUNT, default
 * 65536, 0 = diagnostic-only) is far above any sane resource
 * container, so a bound above it can only be a garbage count from
 * a mis-parsed record. */
void sub_001C57D0_enter(void)
{
    static int logged;
    const char *v = getenv("RECOMP_57D0_MAX_COUNT");
    uint32_t cap = (v && *v) ? (uint32_t)atoi(v) : 65536u;
    uint32_t q, next, bound;
    if (cap == 0) return;
    q = g_ecx;
    if (q == 0 || (q & 3u) != 0 || !moh_guest_dword_readable(q))
        return;
    next = moh_guest_read32(q);
    if (next == 0 || !moh_guest_dword_readable(next + 0x10u)) return;
    bound = moh_guest_read32(next + 0x10u);
    if (bound <= cap) return;
    moh_guest_write32(next + 0x10u, cap);
    if (!logged) {
        logged = 1;
        moh_hook_logf("[57D0] enter hook capped next=0x%08X bound"
                      " 0x%08X -> 0x%08X (Q=0x%08X)",
                      next, bound, cap, q);
    }
}

/* Round 19 (Android port): cap the sub_000BF900 vertex count at entry.
 * The loop grinds over a garbage count in arg2 = MEM32(ebp+0xC)
 * (recomp_0005.c:64404-64408); at _enter time g_esp points at the
 * guest return address, so arg2 is the stack slot [g_esp+8]. Same
 * pattern as sub_001C57D0_enter above: takes effect on the next
 * recompilation; until then the Android runtime redirects the call
 * through the PLT/GOT (native_entry.cpp, moh_bf900_hook_install).
 * The cap (RECOMP_BF900_MAX_COUNT, default 65536, 0 = diagnostic-only)
 * is far above any sane draw batch. */
void sub_000BF900_enter(void)
{
    static int logged;
    const char *v = getenv("RECOMP_BF900_MAX_COUNT");
    uint32_t cap = (v && *v) ? (uint32_t)atoi(v) : 65536u;
    uint32_t count;
    if (cap == 0) return;
    if (!moh_guest_dword_readable(g_esp + 8u)) return;
    count = moh_guest_read32(g_esp + 8u);
    if (count <= cap) return;
    moh_guest_write32(g_esp + 8u, cap);
    if (!logged) {
        logged = 1;
        moh_hook_logf("[BF900] enter hook capped count 0x%08X"
                      " -> 0x%08X",
                      count, cap);
    }
}

void sub_002DE0C0_enter(void)
{
    uint32_t device, semaphore;
    uint64_t semaphore_ptr_va;

    if (s_d3d_pb_hooks_installed)
        return;

    /* Every bail below is logged to moh-runtime.log: this hook runs at the
     * entry of every D3D_BlockOnTime, and if it bails on the FIRST call the
     * semaphore target is never installed, the guest's fence spin
     * (while fence < *semaphore) can never exit, and there is no retry
     * because the first BlockOnTime never returns. Silence here was the
     * difference between a diagnosable hang and a mystery. */
    if (!moh_guest_dword_readable(MOH_GAME_D3D_DEVICE_PTR)) {
        moh_hook_logf("D3D/NV2A sync NOT installed: device pointer 0x%08X unreadable",
                      MOH_GAME_D3D_DEVICE_PTR);
        return;
    }

    device = moh_guest_read32(MOH_GAME_D3D_DEVICE_PTR);
    semaphore_ptr_va = (uint64_t)device + 0x30u;
    if (!device) {
        moh_hook_logf("D3D/NV2A sync NOT installed: device pointer is 0");
        return;
    }
    if (semaphore_ptr_va > UINT32_MAX
            || !moh_guest_dword_readable((uint32_t)semaphore_ptr_va)) {
        moh_hook_logf("D3D/NV2A sync NOT installed: semaphore pointer 0x%08X unreadable (device=0x%08X)",
                      (uint32_t)semaphore_ptr_va, device);
        return;
    }

    semaphore = moh_guest_read32((uint32_t)semaphore_ptr_va);
    if (!semaphore) {
        moh_hook_logf("D3D/NV2A sync NOT installed: semaphore is 0 (device=0x%08X)",
                      device);
        return;
    }
    if ((semaphore & 3u)) {
        moh_hook_logf("D3D/NV2A sync NOT installed: semaphore 0x%08X unaligned (device=0x%08X)",
                      semaphore, device);
        return;
    }
    if (!moh_guest_dword_readable(semaphore)) {
        moh_hook_logf("D3D/NV2A sync NOT installed: semaphore word 0x%08X unreadable (device=0x%08X)",
                      semaphore, device);
        return;
    }

    nv2a_pb_set_semaphore_target(semaphore);
    nv2a_pb_set_swmethod_handler(moh_d3d_swmethod);
    s_d3d_pb_hooks_installed = 1;
    moh_hook_logf("D3D/NV2A synchronization installed: device=0x%08X semaphore=0x%08X",
                  device, semaphore);
}
