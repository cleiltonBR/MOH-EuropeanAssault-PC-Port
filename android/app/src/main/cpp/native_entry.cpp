#include <jni.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include "d3d8_xbox.h"
#include "kernel.h"
#include "kernel/xbox_memory_layout.h"
#include "apu/apu.h"
#include "moh_android_input.h"
#include "ohci.h"
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <mutex>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <cstdint>
#include <fstream>
#include <vector>
#include <csignal>
#include <cstring>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <ucontext.h>
#if defined(__aarch64__)
#include "platform/mmio_decode_a64.h"  /* Round 34: mmio_emulate_a64 for the -1 read */
#endif
#include <dlfcn.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <linux/elf.h>
#include "heap_audit.h"

extern "C" void (*recomp_lookup(uint32_t xbox_va))(void);
#if defined(MOH_GENERATED_RECOMP_LINKED)
extern "C" int recomp_dispatch_init(void);
#endif
/* APU model (apu/apu.h): assigned by the Android bootstrap in main.c order.
 * g_apu_state has no header declaration; it is defined in apu_mmio_hook.c. */
extern "C" MCPXAPUState* g_apu_state;
/* The recompiler models x86 registers as thread-local state. MemoryLayoutInit
 * initializes ESP to XBOX_STACK_TOP on this render/guest thread. */
/* Lote A: registers are g_cpu fields via kernel/xbox_memory_layout.h
 * (included above); the old per-register TLS globals are gone. */
#if defined(MOH_GENERATED_RECOMP_LINKED)
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;
/* Blocked-call state (kernel_bridge.c / kernel_rtl.c): the most recent
 * kernel thunk entered by any guest thread, the CS it waits on, and the
 * holder of that CS. Shared, not TLS — the heartbeat samples the render
 * thread's registers, which say nothing about a worker blocked in a
 * kernel call. */
extern volatile uint32_t g_moh_blocked_caller;
extern volatile uint32_t g_moh_blocked_ordinal;
extern volatile uint32_t g_moh_blocked_slot;
extern volatile uint32_t g_moh_blocked_cs_va;
extern volatile uint32_t g_moh_blocked_holder_tid;
extern volatile uint32_t g_moh_blocked_owner_site;
extern volatile uint32_t g_moh_blocked_depth;
extern volatile uint32_t g_moh_blocked_waiter_tid;
/* Per-thread last kernel call (kernel_bridge.c): one line per guest
 * thread that has dispatched a kernel call, so a worker holding a lock
 * is visible even though the heartbeat samples the render thread. */
extern "C" void moh_thread_calls_snapshot(char* buf, size_t len);
/* CS take/release balance (kernel_rtl.c): enters - leaves = locks held. */
extern "C" void xbox_cs_counts(int* enters, int* leaves);
/* Round 6: live holder of the blocked CS (kernel_rtl.c) and guest-CPU
 * state (kernel_guest_cpu.c), so the heartbeat reads the same live
 * source as the [CS] line instead of the first-contention snapshot. */
extern "C" void xbox_cs_blocked_holder(uint32_t cs_va, uint32_t* tid,
                                       uint32_t* site, uint32_t* depth);
extern "C" int xbox_GuestCpuOn(void);
extern "C" unsigned long xbox_GuestCpuOwner(void);
extern "C" int xbox_GuestCpuWaiting(void);
/* Lote B: back-edge hand-off (kernel_guest_cpu.c) and its request flag,
 * for the sub_00149400 yield wrapper below. */
extern "C" void xbox_GuestCpuPreempt(uint32_t va);
extern "C" int32_t g_xbox_guest_cpu_preempt;
#endif
extern "C" int moh_android_is_foreground(void);

extern "C" void d3d8_android_set_egl_surface(
    EGLDisplay display, EGLSurface surface, int width, int height);
/* Lote D: guest-frame presentation (fb_present_android.c). */
extern "C" void xbox_FramebufferAndroidSetEgl(void* display, void* surface,
                                              void* context);
extern "C" void xbox_FramebufferPresentStats(
    unsigned long long* flips, unsigned long long* presents,
    unsigned long long* shown, unsigned long long* fail,
    unsigned int* draws, unsigned int* fb_va, unsigned int* pitch,
    long long* age_ms, unsigned int* px_nonzero, unsigned int* px_max);
/* Lote F: AAudio underrun/queue stats for the crackling diagnosis. */
extern "C" unsigned xa2_underruns(void);
extern "C" int xa2_queued_samples(void);
/* Lote G: loop-wrap notifier fire count (apu_vp.c). The Lote F log
 * could not prove the notifier fired: its line went to stderr, which
 * the log ZIP does not capture. */
extern "C" volatile long g_apu_loop_notify_fired;
/* Lote K: IDX3 on-demand + LIST_POST + IDLE_RETIRE (apu_vp.c). */
extern "C" void mcpx_apu_idx3_heartbeat(long*, long*, long*, long*, long*, long*);
/* Lote L: espelho C de g_game_frames p/ o gate de progresso do
 * detector de spin (kernel_bridge.c) e contador de spins barrados. */
extern "C" volatile unsigned long g_moh_game_frames = 0;
extern "C" volatile long g_moh_idx3_gate_blocked;
/* Lote M: contadores do detector de spin (kernel_bridge.c). */
extern "C" volatile long g_moh_idx3_spin_enters;
extern "C" volatile long g_moh_idx3_hot_windows;
extern "C" volatile long g_moh_idx3_accum;

namespace {
std::atomic<bool> g_running{false};
std::thread g_thread;
std::atomic<int> g_stage{0};
std::atomic<int> g_error{0};
std::atomic<unsigned long long> g_frames{0};
std::atomic<unsigned long long> g_game_frames{0};
std::mutex g_game_dir_mutex;
std::atomic<bool> g_runtime_init_requested{false};
/* Background mode: the guest runtime is decoupled from the EGL window
 * surface. When the app goes to the background (or the surface is
 * recreated on rotation) the render thread keeps looping and the guest
 * keeps running with no surface; presenting resumes on the next
 * nativeStart. The UI thread only queues requests here — all EGL calls
 * stay on the render thread, which owns the surface. */
std::mutex g_surface_mutex;
ANativeWindow* g_pending_window = nullptr;  // guarded by g_surface_mutex
bool g_detach_requested = false;            // guarded by g_surface_mutex
std::string g_game_dir;
uint32_t g_xbe_entry = 0;
uint32_t g_xbe_kernel_thunk = 0;
std::string g_xbe_validation = "XBE not inspected";
std::atomic<int> g_runtime_stage{0};
std::string g_runtime_status = "waiting for a valid XBE";
bool g_memory_started = false;
bool g_kernel_started = false;
std::vector<uint8_t> g_xbe_image;

/* Lock-free status snapshot for nativeStatus().
 *
 * The render thread holds g_game_dir_mutex for the whole duration of
 * entry(), so nativeStatus() must never take that mutex: the previous
 * try_to_lock version answered "runtime ocupado" exactly while the guest
 * was running, i.e. exactly when the status mattered. These cached values
 * are written (under the mutex) by nativeSetGameDirectory at import time
 * and are stable afterwards; nativeStatus() reads them plus the atomics
 * with no lock at all. */
uint32_t g_xbe_entry_cached = 0;
uint32_t g_xbe_thunk_cached = 0;
size_t g_xbe_bytes_cached = 0;
char g_xbe_validation_cached[64] = "XBE not inspected";

/* Boot clock: monotonic milliseconds since the render thread started. Every
 * step log and heartbeat line carries it, so the next device log shows not
 * just the last step reached but how long each step took. */
std::chrono::steady_clock::time_point g_boot_start = std::chrono::steady_clock::now();
std::atomic<long long> g_entry_start_ms{-1};
std::atomic<bool> g_entry_running{false};
std::atomic<bool> g_heartbeat_stop{false};

/* Round 7: host-PC sampler for a guest thread spinning in pure guest
 * code. The heartbeat reads the render thread's guest registers through
 * TLS pointers, but those are only updated at kernel calls -- a thread
 * spinning in the CRT heap allocator's free-list walks (no kernel call
 * since its Enter) shows the same stale ESP/registers forever, and the
 * EBP chain only names the malloc call chain, never the loop it spins
 * in. So the heartbeat asks the render thread itself: SIGUSR1 (unused
 * by anything else here) interrupts it, the handler records the host PC
 * and SP from the signal context with plain stores only (async-signal
 * safe: no libc calls), and the heartbeat thread symbolicates with
 * dladdr in normal context. RECOMP_PC_SAMPLE=0 disables it. */
pthread_t g_render_pthread{};
bool g_render_pthread_valid = false;
/* Round 8: Linux TID of the render thread, for the ptrace fallback of
 * the PC sampler (pthread_kill/SIGUSR1 never delivered in the 16:57
 * log -- see the install site below). Captured alongside pthread_self()
 * before entry() runs. */
pid_t g_render_tid = 0;
volatile sig_atomic_t g_sample_valid = 0;
volatile uintptr_t g_sample_pc = 0;
volatile uintptr_t g_sample_sp = 0;
/* Round 10: the render thread's link register and frame pointer at the
 * sampled instant. The 18:19 log proved the PC alone does not name the
 * spinning function: every sample lands inside __emutls_get_address
 * (the TLS accessor every recompiled function calls), so the PC only
 * says "some guest code touching TLS". The LR is the return address
 * into the CALLER -- dladdr on it names the spinning guest function
 * (sub_001F2CC5 + offset) and its call site, which maps through
 * llvm-addr2line to a recomp_*.c line and an x86 loc_ label. The FP is
 * recorded alongside so the frame chain can be walked if the LR ever
 * turns out to be clobbered (nested call inside the TLS slow path). */
volatile uintptr_t g_sample_lr = 0;
volatile uintptr_t g_sample_fp = 0;
/* Round 12: the return address from the render thread's own AArch64
 * frame record ([FP+8]), captured by the SIGUSR1 handler alongside
 * x30/x29. The 08:32 log proved x30 alone cannot name the spinning
 * code: every sample had an INVALID LR (x30 held a guest value, not a
 * return address, when the signal landed mid-helper), and the one
 * in-module LR (0x7647BFF938 -> num_put) was a stale value from an
 * earlier call, not the current caller. The frame record's saved LR
 * is the true return address into the function that called the code
 * the PC is in -- [FP] is the caller's FP, [FP+8] the address after
 * the BL that entered the current frame -- so it names the spinning
 * guest function even when x30 is clobbered. Read in the handler
 * only when FP passes the guard below (aligned, inside the stack
 * window above SP); otherwise left 0. */
volatile uintptr_t g_sample_frame_lr = 0;
volatile uintptr_t g_sample_frame_fp = 0;

static int pc_sample_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("RECOMP_PC_SAMPLE");
        enabled = (!v || strcmp(v, "0") != 0) ? 1 : 0;
    }
    return enabled;
}

static void pcSampleHandler(int sig, siginfo_t* info, void* rawContext)
{
    (void)sig;
    (void)info;
#if defined(__aarch64__)
    ucontext_t* uc = (ucontext_t*)rawContext;
    if (!uc) return;
    /* Plain stores only: no libc call is safe here, including backtrace
     * and dladdr. The heartbeat thread does the symbolication. Round
     * 10: also store x30 (LR) and x29 (FP) -- the PC alone lands inside
     * __emutls_get_address on every sample, so only the LR names the
     * spinning guest function. A BL through the PLT does not touch LR,
     * so regs[30] is the return address into the direct caller. */
    g_sample_pc = (uintptr_t)uc->uc_mcontext.pc;
    g_sample_sp = (uintptr_t)uc->uc_mcontext.sp;
    g_sample_lr = (uintptr_t)uc->uc_mcontext.regs[30];
    g_sample_fp = (uintptr_t)uc->uc_mcontext.regs[29];
    /* Round 12: also read the frame record's saved LR -- [FP+8] on
     * AArch64. x30 is unreliable as the caller (see the globals above);
     * the saved LR is the true return address into the caller of the
     * frame the PC is in. Guard: FP must be 16-byte aligned and lie
     * in the stack window just above SP (a frame record is always
     * above the current SP and within the thread's stack); a garbage
     * FP from a guest value essentially never satisfies all three,
     * and a faulting load here would crash the render thread, so an
     * implausible FP leaves the frame LR at 0 instead. */
    g_sample_frame_lr = 0;
    g_sample_frame_fp = 0;
    {
        const uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29];
        const uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp;
        if (fp != 0 && (fp & 15) == 0 && fp > sp && fp < sp + 0x100000) {
            g_sample_frame_fp = *(const uintptr_t*)fp;
            g_sample_frame_lr = *(const uintptr_t*)(fp + 8);
        }
    }
    g_sample_valid = 1;
#else
    (void)rawContext;
#endif
}

/* Render-thread guest TLS, captured just before entry() runs (the kernel
 * watchdog does the same hand-over). The heartbeat thread reads through
 * these pointers; the values are word-sized guest registers, so a torn read
 * is not possible on AArch64 and a slightly stale sample is harmless for
 * diagnostics. */
uint32_t* g_hb_esp = nullptr;
uint32_t* g_hb_eax = nullptr;
uint32_t* g_hb_ecx = nullptr;
uint32_t* g_hb_edx = nullptr;
uint32_t* g_hb_ebp = nullptr;
/* Round 12: guest ebx -- the CRT allocator's heap pointer (sub_001F2CC5
 * keeps the heap struct in ebx). The 08:32 log's heap picture changed
 * (bin 26 empty, corruption in bins 110-114), so the next log must say
 * whether the allocator is still operating on heap 0x00F81090 or on a
 * different (second?) heap. Read through this pointer by the heartbeat
 * only when frozen inside the allocator. */
uint32_t* g_hb_ebx = nullptr;
/* Round 31: guest esi/edi -- the sub_001B9FC5 free-list insert's walk
 * cursors (esi walks the +0x10 chain, edi the +0x14 chain). The
 * heartbeat reads the live cursor through these pointers and, as a
 * fallback when the chain cannot be cut in memory, writes the cursor
 * to the terminator's predecessor so the walk's next load exits. Same
 * hand-over as g_hb_ebx above. */
uint32_t* g_hb_esi = nullptr;
uint32_t* g_hb_edi = nullptr;

/* Round 34: -1 read emulation (fault-handler recovery). A LOAD from
 * guest VA 0xFFFFFFFF spans the top of the 4 GB guest window and
 * faults at base+0x100000000 (the 13:06 log's SIGSEGV in the 26E380
 * walk advance). The fault handler emulates that load as 0 (see
 * moh_neg1_read_emulated, near mmioFaultHandler); the count is
 * published to the heartbeat log so the next log proves it fired.
 * The switch cache is populated at handler install: getenv is not
 * async-signal-safe, so the handler only ever reads the cache.
 * Round 55: the same boundary fault can arrive on a STORE (the
 * 17:56 log's SIGSEGV in the 26E240 rehash re-link,
 * `MEM32(eax) = ebp` with eax == 0xFFFFFFFF -- the load half of
 * the same iteration was already emulated invisibly, and the
 * store half then faulted and died because stores were declined).
 * A store at this exact boundary is now skipped as a no-op (the
 * decoder's neg1_write_never); g_neg1_writes_skipped counts it,
 * published by the heartbeat as the [NEG1] write line. No
 * legitimate guest access can span the top of the 4 GB window,
 * so the destination address is poisoned and the value is
 * discarded safely -- the node being re-linked does not exist. */
static volatile sig_atomic_t g_neg1_reads_emulated = 0;
static volatile sig_atomic_t g_neg1_writes_skipped = 0;
static int g_neg1_read_zero_enabled = -1;  /* -1 = uninitialized, default on */

static void moh_neg1_read_zero_init(void)
{
    if (g_neg1_read_zero_enabled < 0) {
        const char* v = getenv("RECOMP_NEG1_READ_ZERO");
        g_neg1_read_zero_enabled = (v && *v && atoi(v) == 0) ? 0 : 1;
    }
}

static bool moh_neg1_read_zero_enabled(void)
{
    /* Signal-safe: plain read of the cached value. An uninitialized
     * cache (-1) reads as enabled (the default). */
    return g_neg1_read_zero_enabled != 0;
}

/* Round 52: luaT_typenames out-of-range tag emulation (fault-handler
 * recovery). A LOAD in luaG_typeerror (sub_002708D0,
 * recomp_0016.c:41611, `edi = MEM32(eax * 4 + 0x34B1A0)`) indexes
 * the type-name table by the operand's tag; a corrupt tag reads a
 * wild address and faults (the 14:27 log's SIGSEGV at guest VA
 * 0x414B398, tag 0xF8007E). The fault handler emulates that one
 * load as a pointer to a static "unknown" string seeded in low
 * scratch (see moh_typename_read_emulated, near mmioFaultHandler);
 * the count and the last garbage tag are published to the
 * heartbeat log so the next log proves it fired. Same switch
 * discipline as the round-34 NEG1 emulation: getenv is cached at
 * handler install, the handler only ever reads the cache. */
static volatile sig_atomic_t g_typename_reads_emulated = 0;
static volatile sig_atomic_t g_typename_last_tag = 0;
static int g_typename_guard_enabled = -1;  /* -1 = uninitialized, default on */

static void moh_typename_guard_init(void)
{
    if (g_typename_guard_enabled < 0) {
        const char* v = getenv("RECOMP_TYPENAME_GUARD");
        g_typename_guard_enabled = (v && *v && atoi(v) == 0) ? 0 : 1;
    }
}

static bool moh_typename_guard_enabled(void)
{
    /* Signal-safe: plain read of the cached value. An uninitialized
     * cache (-1) reads as enabled (the default). */
    return g_typename_guard_enabled != 0;
}

char g_log_path[PATH_MAX] = {0};
char g_crash_marker_path[PATH_MAX] = {0};
char g_crash_report_path[PATH_MAX] = {0};
volatile sig_atomic_t g_crash_report_fd = -1;
volatile sig_atomic_t g_crash_logged = 0;

/* Round 9: backtrace() is only in libc from API 33 (minSdk is 26), so
 * the fatal-signal handler cannot call it directly -- it is resolved
 * once here at install time and skipped when libc lacks it. */
typedef int (*moh_backtrace_fn)(void**, int);
static moh_backtrace_fn g_moh_backtrace_fn = nullptr;

void writeCrashData(int fd, const void* data, size_t size) {
    if (fd >= 0) (void)write(fd, data, size);
    const int reportFd = g_crash_report_fd;
    if (reportFd >= 0 && reportFd != fd) (void)write(reportFd, data, size);
}

void writeHexValue(int fd, uintptr_t value) {
    char buffer[2 * sizeof(uintptr_t)];
    size_t count = 0;
    do {
        buffer[count++] = "0123456789ABCDEF"[value & 0xFu];
        value >>= 4;
    } while (value && count < sizeof(buffer));
    while (count) {
        char ch = buffer[--count];
        writeCrashData(fd, &ch, 1);
    }
}


void appendRuntimeLog(const char* message);

void appendGuestLayoutDiagnostics(void (*entry)(void)) {
    char message[512];
    const uintptr_t hostEntry = reinterpret_cast<uintptr_t>(entry);
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(hostEntry), &info) && info.dli_fname) {
        snprintf(message, sizeof(message),
            "Diagnostics: dispatcher host_entry=%p module=%s module_base=%p symbol=%s symbol_addr=%p",
            reinterpret_cast<void*>(hostEntry), info.dli_fname, info.dli_fbase,
            info.dli_sname ? info.dli_sname : "(unknown)", info.dli_saddr);
    } else {
        snprintf(message, sizeof(message),
            "Diagnostics: dispatcher host_entry=%p module=(dladdr unavailable)",
            reinterpret_cast<void*>(hostEntry));
    }
    appendRuntimeLog(message);
    snprintf(message, sizeof(message),
        "Diagnostics: guest image=0x%08X..0x%08X code=0x%08X..0x%08X region=0x%08X stack=0x%08X..0x%08X size=%u ESP=0x%08X mem_offset=%lld mapped=%zu",
        g_xbox_image_lo, g_xbox_image_hi, g_xbox_code_lo, g_xbox_code_hi,
        g_xbox_region_base, g_xbox_stack_base,
        g_xbox_stack_base + g_xbox_stack_size, g_xbox_stack_size, g_esp,
        static_cast<long long>(xbox_GetMemoryOffset()), xbox_GetMappedSize());
    appendRuntimeLog(message);
}

void appendRuntimeLog(const char* message) {
    if (!g_log_path[0] || !message) return;
    int fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    (void)write(fd, message, strlen(message));
    (void)write(fd, "\n", 1);
    close(fd);
}

long long bootElapsedMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_boot_start).count();
}

/* One timestamped step line: "[+12.34s] BEGIN MemoryLayoutInit". Every
 * initialize step logs BEGIN before it runs and END after it returns, so
 * the last BEGIN line in the next device log names the blocking step and
 * the gap between lines bounds how long it took. */
void logStep(const char* mark, const char* step) {
    char line[256];
    const long long ms = bootElapsedMs();
    snprintf(line, sizeof(line), "[+%lld.%03llds] %s %s",
             ms / 1000, ms % 1000, mark, step);
    appendRuntimeLog(line);
}

/* Short /proc/self/maps summary. The previous full snapshots (hundreds of
 * lines each, twice per boot) drowned moh-runtime.log: the device log's
 * "last 48 KiB" was almost entirely maps, and the runtime lines that name
 * the blocking step were omitted from the share. Keep only the mappings
 * that diagnose the guest window (ashmem guest RAM, the native libraries)
 * plus the total count; the full maps still go to the crash report, where
 * the Kotlin exporter filters them. */
void appendMapsSummary(const char* title) {
    std::ifstream maps("/proc/self/maps");
    if (!maps) {
        appendRuntimeLog("Maps: /proc/self/maps unavailable");
        return;
    }
    std::string line;
    long total = 0;
    std::vector<std::string> kept;
    while (std::getline(maps, line)) {
        ++total;
        if (kept.size() < 12
            && (line.find("moh_xbox_map") != std::string::npos
                || line.find("libmoh") != std::string::npos
                || line.find("base.apk") != std::string::npos
                || line.find("libGLESv2") != std::string::npos
                || line.find("libEGL") != std::string::npos)) {
            kept.push_back(line);
        }
    }
    appendRuntimeLog(title);
    for (const auto& keptLine : kept) appendRuntimeLog(keptLine.c_str());
    char summary[160];
    snprintf(summary, sizeof(summary),
             "Maps: %ld total, %zu shown (guest window / native libs only;"
             " full maps live in the crash report)",
             total, kept.size());
    appendRuntimeLog(summary);
}

/* Round 8: the round-7 bin auditor moved to heap_audit.c
 * (moh_heap_audit_bins) so the host test suite can pin it; the
 * region-descriptor list auditor lives there too
 * (moh_heap_audit_slist). This adapter lets both read guest memory
 * through the local heapMem32 below. */
/* Round 19: a guest VA is readable/writable through va + offset when it
 * lands in base RAM (va < xbox_GetMappedSize()) OR in the contiguous
 * window (0x80000000-0x83FFFFFF, MmAllocateContiguousMemory blocks).
 * The old check only allowed base RAM, so heapMem32 failed on every
 * contig pointer -- the 14:44 log's "[57D0] entry hook call #1
 * Q=0x83978900 next=0 ... (read-failed)": Q is a render object in the
 * contig window (same 0x839xxxxx family as the heap CS lock 0x83912EF0
 * and the old alloc_heap 0x839EC6C0), and the contig window is mapped
 * at the SAME host offset (xbox_memory_layout.c:
 * contig_native = XBOX_CONTIG_BASE + g_memory_offset), so va + offset
 * already reaches it -- only the range check was wrong. Same
 * contig-aware check as fence_readable() in xbox_memory_layout.c and
 * moh_guest_dword_readable() in recomp_android_game_hooks.c. The RAM
 * mirrors (0x04000000-0x73FFFFFF) are still rejected: a mirror view
 * that failed to map would fault the calling thread, and no hook
 * needs one yet -- a mirror Q still logs read-failed honestly. */
static bool heapMemInContig(uint32_t va, uint32_t bytes)
{
    return va >= XBOX_CONTIG_BASE &&
           (uint64_t)va + bytes <=
               (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

static bool heapMem32(uint32_t va, uint32_t* out)
{
    if (va < 4 ||
        ((size_t)va + 4 > xbox_GetMappedSize() &&
         !heapMemInContig(va, 4)))
        return false;
    memcpy(out, reinterpret_cast<const void*>(
                    static_cast<uintptr_t>(va) + xbox_GetMemoryOffset()),
           sizeof(*out));
    return true;
}

/* Round 13: byte read (the container flag at Q+0xC) and the single
 * aligned 32-bit write used to cap a container's loop bound (Q+0x10).
 * Both go through the same mapped-range check as heapMem32; a bad
 * address fails instead of faulting the heartbeat thread. */
static bool heapMem8(uint32_t va, uint8_t* out)
{
    if (va < 1 ||
        ((size_t)va + 1 > xbox_GetMappedSize() &&
         !heapMemInContig(va, 1)))
        return false;
    memcpy(out, reinterpret_cast<const void*>(
                    static_cast<uintptr_t>(va) + xbox_GetMemoryOffset()),
           sizeof(*out));
    return true;
}

static bool heapMem32Write(uint32_t va, uint32_t value)
{
    if (va < 4 ||
        ((size_t)va + 4 > xbox_GetMappedSize() &&
         !heapMemInContig(va, 4)))
        return false;
    *reinterpret_cast<volatile uint32_t*>(
         static_cast<uintptr_t>(va) + xbox_GetMemoryOffset()) = value;
    return true;
}

/* Round 13: cap for the sub_001C57D0 container count (Q+0x10, see the
 * heartbeat). Default 65536 entries -- far above any sane resource
 * container (the game indexes a string table of a few hundred entries
 * at most), so a bound above it can only be a garbage count from a
 * mis-parsed record. 0 disables the cap (diagnostic-only mode). */
static uint32_t moh_57d0_max_count(void)
{
    static int cap = -1;
    if (cap < 0) {
        const char* v = getenv("RECOMP_57D0_MAX_COUNT");
        cap = (v && *v) ? atoi(v) : 65536;
        if (cap < 0) cap = 0;
    }
    return (uint32_t)cap;
}

extern "C" void sub_001C57D0(void);

/* Round 16: entry hook for sub_001C57D0 through the PLT/GOT -- a
 * DIFFERENT anchor from the guest-stack scan (rounds 14-15), which the
 * 12:10 log proved unworkable as designed: "[57D0] in-flight: no valid
 * frame on guest stack (esp=0x00F7F998, 1 candidate(s) rejected)".
 * The reason is in the generated code, not the window: the round 15
 * cross-check read Q from [E0+0x04], the slot the prologue pushes as
 * the CALLER's esi (recomp_0013.c:5206-5209 -- PUSH esi happens BEFORE
 * esi=ecx). The argument Q travels in ecx (edi at the call site, line
 * 6084: ecx=edi, where edi was loaded from [esp+0x24], the Q stored at
 * line 5442) and is never pushed, so Q is not on the guest stack at
 * all: [E0+0x04] holds the caller's esi, MEM32(ebx+0x1C) (line 5429),
 * a different pointer, so MEM32(MEM32(that)+0x10) never equals the
 * bound and every candidate fails the cross-check. The stack scan
 * stays as a fallback with the cross-check removed (see the
 * heartbeat), but the primary anchor is this hook, which intercepts
 * the call itself.
 *
 * Why a GOT patch and not a sub_001C57D0_enter hook: the recompiler
 * emits the _enter call only for functions the manual file defines a
 * hook for at GENERATION time (tools/recomp/manual_scan.py), and the
 * generated code in the private repo has no sub_001C57D0_enter call
 * site (grep over gen/ finds none); regenerating needs the XBE, which
 * is not on this VM. The manual-file hook is still added
 * (recomp_manual.c, recomp_android_game_hooks.c) for the next
 * regeneration. Until then, the call from sub_001C58E0 reaches
 * sub_001C57D0 through its PLT stub (local .so: bl 0x38c1d40
 * <sub_001C57D0@plt> at 58E0+0x4AF8; a R_AARCH64_JUMP_SLOT relocation
 * for sub_001C57D0 is in .rela.plt), so rewriting that GOT slot
 * redirects every call to the wrapper below. The wrapper runs on the
 * render thread with g_ecx == Q (the call argument, set at
 * recomp_0013.c:6084), caps MEM32(next+0x10) BEFORE the prologue reads
 * the bound (lines 5219-5224) -- so it fixes the CURRENT call, not
 * just the next container -- then calls the real function through a
 * dlsym'd pointer (never through the patched PLT, which would
 * recurse). RECOMP_ABI_CALL is a plain call in this build (no
 * RECOMP_ABI_CHECK / RECOMP_CALL_PROFILE), so the wrapper's direct
 * call is exactly equivalent to the generated one. The PLT stub does
 * `br x17` (a tail jump, x30 untouched), so the wrapper returns
 * straight to sub_001C58E0 and the guest return address on the guest
 * stack (0x001C5D4D) is untouched. Install is once, just before
 * entry(); RECOMP_57D0_HOOK=0 skips it. A failed install only logs --
 * the list walk + stack scan remain as fallbacks. */
static void (*g_57d0_real_fn)(void) = nullptr;
static bool g_57d0_hook_capped_logged = false;
static unsigned g_57d0_hook_calls_logged = 0;

extern "C" void moh_57d0_entry_hook(void)
{
    const uint32_t cap = moh_57d0_max_count();
    const uint32_t q = g_ecx;
    uint32_t next = 0, bound = 0;
    const bool readOk = heapMem32(q, &next) && next != 0 &&
                        heapMem32(next + 0x10u, &bound);
    /* Round 17: log EVERY invocation (first 8) -- the 13:29 log
     * proved the hook runs (samples name moh_57d0_entry_hook+0x128
     * as frameLR) but never logs what it saw, so a no-cap is blind:
     * a sane bound here means the spin is not the container bound
     * at all, and a failed read means the hook's Q is wrong. */
    if (g_57d0_hook_calls_logged < 8) {
        ++g_57d0_hook_calls_logged;
        /* Round 18: the guest return address identifies WHICH caller
         * made this call -- the 13:59 log's call #1 (Q=0x83978900,
         * next=0) cannot be the spinning sub_001C58E0 call unless its
         * ret is 0x001C5D4D. At wrapper entry g_esp points at the
         * guest return address. */
        uint32_t ret = 0;
        (void)heapMem32(g_esp, &ret);
        char line[192];
        snprintf(line, sizeof(line),
                 "[57D0] entry hook call #%u Q=0x%08X next=0x%08X"
                 " bound=0x%08X ret=0x%08X (%s)",
                 g_57d0_hook_calls_logged, q, next, bound, ret,
                 !readOk ? "read-failed"
                         : (cap != 0 && bound > cap ? "over-cap"
                                                    : "ok"));
        appendRuntimeLog(line);
    }
    if (cap != 0 && readOk && bound > cap &&
        heapMem32Write(next + 0x10u, cap) &&
        !g_57d0_hook_capped_logged) {
        g_57d0_hook_capped_logged = true;
        char line[192];
        snprintf(line, sizeof(line),
                 "[57D0] entry hook capped next=0x%08X bound"
                 " 0x%08X -> 0x%08X (Q=0x%08X)",
                 next, bound, cap, q);
        appendRuntimeLog(line);
    }
    if (g_57d0_real_fn) g_57d0_real_fn();
}

#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif

static bool moh_57d0_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_57D0_HOOK");
    if (off && *off == '0') {
        appendRuntimeLog("[57D0] entry hook skipped"
                         " (RECOMP_57D0_HOOK=0)");
        return false;
    }
    dlerror();
    void* real = dlsym(RTLD_DEFAULT, "sub_001C57D0");
    if (!real) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " dlsym(sub_001C57D0) failed");
        return false;
    }
    g_57d0_real_fn = reinterpret_cast<void (*)(void)>(real);
    Dl_info info{};
    if (!dladdr(real, &info) || !info.dli_fbase) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " dladdr failed");
        return false;
    }
    const uintptr_t base = (uintptr_t)info.dli_fbase;
    const Elf64_Ehdr* ehdr =
        reinterpret_cast<const Elf64_Ehdr*>(base);
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " not a 64-bit LE ELF");
        return false;
    }
    const Elf64_Phdr* phdrs =
        reinterpret_cast<const Elf64_Phdr*>(base + ehdr->e_phoff);
    const Elf64_Phdr* dynPh = nullptr;
    const Elf64_Phdr* firstLoad = nullptr;
    for (int i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type == PT_LOAD && !firstLoad)
            firstLoad = &phdrs[i];
        if (phdrs[i].p_type == PT_DYNAMIC) dynPh = &phdrs[i];
    }
    if (!dynPh || !firstLoad || firstLoad->p_vaddr != 0) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " no PT_DYNAMIC or first LOAD vaddr != 0");
        return false;
    }
    const Elf64_Dyn* dyn =
        reinterpret_cast<const Elf64_Dyn*>(base + dynPh->p_vaddr);
    uintptr_t symtab = 0, strtab = 0, jmprel = 0, pltrelsz = 0,
              pltrel = 0;
    for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = (uintptr_t)d->d_un.d_ptr; break;
            case DT_STRTAB: strtab = (uintptr_t)d->d_un.d_ptr; break;
            case DT_JMPREL: jmprel = (uintptr_t)d->d_un.d_ptr; break;
            case DT_PLTRELSZ:
                pltrelsz = (uintptr_t)d->d_un.d_val; break;
            case DT_PLTREL: pltrel = (uintptr_t)d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab || !jmprel || !pltrelsz ||
        pltrel != DT_RELA) {
        appendRuntimeLog("[57D0] entry hook NOT installed: missing"
                         " DT_JMPREL/DT_SYMTAB/DT_STRTAB or"
                         " PLTREL != RELA");
        return false;
    }
    const Elf64_Sym* syms =
        reinterpret_cast<const Elf64_Sym*>(base + symtab);
    const char* strs = reinterpret_cast<const char*>(base + strtab);
    const Elf64_Rela* rels =
        reinterpret_cast<const Elf64_Rela*>(base + jmprel);
    const size_t nrel = pltrelsz / sizeof(Elf64_Rela);
    uintptr_t gotSlot = 0;
    for (size_t i = 0; i < nrel; ++i) {
        if (ELF64_R_TYPE(rels[i].r_info) != R_AARCH64_JUMP_SLOT)
            continue;
        const uint32_t si = ELF64_R_SYM(rels[i].r_info);
        if (strcmp(strs + syms[si].st_name, "sub_001C57D0") == 0) {
            gotSlot = base + rels[i].r_offset;
            break;
        }
    }
    if (!gotSlot) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " no JUMP_SLOT for sub_001C57D0");
        return false;
    }
    const uintptr_t oldVal =
        *reinterpret_cast<volatile uintptr_t*>(gotSlot);
    const uintptr_t hookAddr = (uintptr_t)&moh_57d0_entry_hook;
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " bad page size");
        return false;
    }
    const uintptr_t ps = (uintptr_t)pageSize;
    const uintptr_t firstPage = gotSlot & ~(ps - 1);
    const uintptr_t lastPage =
        (gotSlot + sizeof(uintptr_t) - 1) & ~(ps - 1);
    /* Write the slot: if its page is already writable (lazy binding),
     * write directly; otherwise add PROT_WRITE and restore the exact
     * original protection afterwards (read from /proc/self/maps), so
     * a RELRO page goes back to read-only. Only mprotect when the
     * page is read-only: with lazy binding there can be no concurrent
     * GOT write to a read-only page, and with BIND_NOW every slot is
     * already resolved, so the mprotect cannot race a lazy
     * resolution. */
    bool needMprotect = true;
    int origProt = PROT_READ;
    {
        FILE* maps = fopen("/proc/self/maps", "r");
        if (maps) {
            char mline[512];
            while (fgets(mline, sizeof(mline), maps)) {
                unsigned long lo = 0, hi = 0;
                char perms[8] = {0};
                if (sscanf(mline, "%lx-%lx %7s", &lo, &hi,
                           perms) == 3 &&
                    gotSlot >= (uintptr_t)lo &&
                    gotSlot < (uintptr_t)hi) {
                    needMprotect = (strchr(perms, 'w') == nullptr);
                    origProt = 0;
                    if (strchr(perms, 'r')) origProt |= PROT_READ;
                    if (strchr(perms, 'w')) origProt |= PROT_WRITE;
                    if (strchr(perms, 'x')) origProt |= PROT_EXEC;
                    break;
                }
            }
            fclose(maps);
        }
    }
    uintptr_t changedUpTo = firstPage;
    if (needMprotect) {
        for (uintptr_t p = firstPage; p <= lastPage; p += ps) {
            if (mprotect(reinterpret_cast<void*>(p), ps,
                         PROT_READ | PROT_WRITE) != 0) {
                for (uintptr_t q = firstPage; q < p; q += ps)
                    (void)mprotect(reinterpret_cast<void*>(q), ps,
                                   origProt);
                appendRuntimeLog("[57D0] entry hook NOT installed:"
                                 " mprotect RW failed");
                return false;
            }
            changedUpTo = p;
        }
    }
    *reinterpret_cast<volatile uintptr_t*>(gotSlot) = hookAddr;
    if (needMprotect) {
        for (uintptr_t p = firstPage; p <= changedUpTo; p += ps)
            (void)mprotect(reinterpret_cast<void*>(p), ps, origProt);
    }
    if (*reinterpret_cast<volatile uintptr_t*>(gotSlot) != hookAddr) {
        appendRuntimeLog("[57D0] entry hook NOT installed:"
                         " GOT write did not stick");
        return false;
    }
    char line[256];
    snprintf(line, sizeof(line),
             "[57D0] entry hook installed: GOT slot 0x%08lX"
             " (was 0x%016lX) -> wrapper 0x%016lX",
             (unsigned long)(gotSlot - base),
             (unsigned long)oldVal, (unsigned long)hookAddr);
    appendRuntimeLog(line);
    return true;
}

extern "C" void sub_001D0EA0(void);

/* Round 18: entry hook for sub_001D0EA0 (game_render) through the
 * PLT/GOT, same mechanism as the round-16 sub_001C57D0 hook (see
 * above) -- the generated code has no sub_001D0EA0_enter call site
 * (no regeneration without the XBE), but every call reaches it
 * through its R_AARCH64_JUMP_SLOT (verified in the local .so:
 * .rela.plt has a JUMP_SLOT for sub_001D0EA0 at GOT 0x3940220), so
 * rewriting that GOT slot redirects all ~50 call sites to the
 * wrapper below. No sub_001D0EA0_enter is added to recomp_manual.c:
 * an _enter hook cannot skip the call, and the GOT hook is
 * generation-independent, so it stays the mechanism.
 *
 * WHY: the 13:59 log's crash is a SIGSEGV at guest VA 0x100000000
 * in this function (recomp_0013.c:33787, ecx = MEM32(edx), the
 * source read of a 16-byte vertex copy). The disassembly pins edx:
 * edx = MEM32(esp+0xC) -- the third stack argument, a pointer to a
 * caller-local float struct -- and the crash report's guest edx is
 * 0xFFFFFFFF (-1). The caller (sub_000BF900, recomp_0005.c:64529-
 * 64539) pushes a VALID stack pointer for that argument (esp+0x10
 * evaluated at push time, ~0x00F7F5E0), and the callee's esp
 * accounting is verified balanced (frameless prologue pushes esi/
 * edi only, sub_001D0A30 is ret 0, the sub_002DDEB0 tail chain is
 * ret 4, the function itself is ret 12), so the slot is clobbered
 * to -1 between the push and the read -- the same garbage-data
 * family as the round-13 garbage container count and the heap
 * corruption, writer not provable statically. The fault address
 * 0x762C5F0000 is the page boundary of a 4-byte load at guest VA
 * 0xFFFFFFFF (base+0xFFFFFFFF = 0x762C5EFFFF, crossing into the
 * unmapped page at 0x762C5F0000), so fault_guest_va=0x100000000 is
 * a page-boundary artifact; the real poison is -1.
 *
 * WHAT THE WRAPPER DOES: at entry (guest esp = E, pointing at the
 * guest return address) it reads the three stack arguments --
 * arg3=[E+4] (16-byte source), arg2=[E+8] (4-byte source),
 * arg1=[E+0xC] (8-byte source) -- and validates each pointer
 * against the mapped guest range (heapMem32 reads; a -1 or any
 * unmapped pointer fails). If all three are readable it calls the
 * real function. If any is bad it LOGS the call (args + guest
 * return address, so the next log names the caller passing the bad
 * pointer) and SKIPS the vertex emit -- returning WITHOUT calling
 * the real function, after emulating the callee's `ret 12`
 * epilogue (g_esp += 16: pop the return address + 3 arguments, so
 * the caller's esp is exactly as if the call had run; without this
 * the caller's esp drifts 16 bytes per skipped call and its
 * [esp+...] locals misalign). Skipping leaves the vertex buffer
 * consistent (cursor and count untouched) and drops one vertex --
 * a missing triangle, not a corrupt stream -- which is the
 * least-bad behaviour for a garbage pointer: on a real Xbox the
 * pointer is valid and the vertex IS emitted, but there is no
 * correct data to emit from -1, and crashing is worse.
 * RECOMP_1D0EA0_GUARD=0 skips the install (crash as before, for
 * A/B). */
static void (*g_1d0ea0_real_fn)(void) = nullptr;
static unsigned g_1d0ea0_calls_logged = 0;
static unsigned g_1d0ea0_skips_logged = 0;
static unsigned g_1d0ea0_skips_total = 0;
/* Round 19: total calls (not just the first 8 logged) -- the
 * heartbeat's [BF900] diagnostic reports the call/skip totals as an
 * iteration-rate proxy for the sub_000BF900 loop. */
static unsigned g_1d0ea0_calls_total = 0;

extern "C" void moh_1d0ea0_entry_hook(void)
{
    ++g_1d0ea0_calls_total;
    const uint32_t esp = g_esp;
    uint32_t a3 = 0, a2 = 0, a1 = 0, ret = 0;
    const bool argsOk = heapMem32(esp + 4u, &a3) &&
                        heapMem32(esp + 8u, &a2) &&
                        heapMem32(esp + 0xCu, &a1);
    (void)heapMem32(esp, &ret);
    bool ptrsOk = false;
    if (argsOk) {
        uint32_t w = 0;
        /* && short-circuits: the base read fails first for a wild
         * pointer, so the +12/+4 offsets never wrap around. */
        ptrsOk = heapMem32(a3, &w) && heapMem32(a3 + 12u, &w) &&
                 heapMem32(a2, &w) &&
                 heapMem32(a1, &w) && heapMem32(a1 + 4u, &w);
    }
    if (g_1d0ea0_calls_logged < 8) {
        ++g_1d0ea0_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[1D0EA0] entry hook call #%u a3=0x%08X a2=0x%08X"
                 " a1=0x%08X ret=0x%08X (%s)",
                 g_1d0ea0_calls_logged, a3, a2, a1, ret,
                 !argsOk ? "args-unreadable"
                         : (!ptrsOk ? "bad-ptr" : "ok"));
        appendRuntimeLog(line);
    }
    if (!argsOk || !ptrsOk) {
        ++g_1d0ea0_skips_total;
        if (g_1d0ea0_skips_logged < 8) {
            ++g_1d0ea0_skips_logged;
            char line[256];
            snprintf(line, sizeof(line),
                     "[1D0EA0] SKIP bad arg #%u a3=0x%08X a2=0x%08X"
                     " a1=0x%08X ret=0x%08X (total skips %u)",
                     g_1d0ea0_skips_logged, a3, a2, a1, ret,
                     g_1d0ea0_skips_total);
            appendRuntimeLog(line);
        }
        /* Emulate `ret 12` (recomp_0013.c:33833: esp += 16). */
        g_esp = esp + 16u;
        return;
    }
    if (g_1d0ea0_real_fn) g_1d0ea0_real_fn();
}

static bool moh_1d0ea0_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_1D0EA0_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[1D0EA0] entry hook skipped"
                         " (RECOMP_1D0EA0_GUARD=0)");
        return false;
    }
    dlerror();
    void* real = dlsym(RTLD_DEFAULT, "sub_001D0EA0");
    if (!real) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " dlsym(sub_001D0EA0) failed");
        return false;
    }
    g_1d0ea0_real_fn = reinterpret_cast<void (*)(void)>(real);
    Dl_info info{};
    if (!dladdr(real, &info) || !info.dli_fbase) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " dladdr failed");
        return false;
    }
    const uintptr_t base = (uintptr_t)info.dli_fbase;
    const Elf64_Ehdr* ehdr =
        reinterpret_cast<const Elf64_Ehdr*>(base);
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " not a 64-bit LE ELF");
        return false;
    }
    const Elf64_Phdr* phdrs =
        reinterpret_cast<const Elf64_Phdr*>(base + ehdr->e_phoff);
    const Elf64_Phdr* dynPh = nullptr;
    const Elf64_Phdr* firstLoad = nullptr;
    for (int i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type == PT_LOAD && !firstLoad)
            firstLoad = &phdrs[i];
        if (phdrs[i].p_type == PT_DYNAMIC) dynPh = &phdrs[i];
    }
    if (!dynPh || !firstLoad || firstLoad->p_vaddr != 0) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " no PT_DYNAMIC or first LOAD vaddr != 0");
        return false;
    }
    const Elf64_Dyn* dyn =
        reinterpret_cast<const Elf64_Dyn*>(base + dynPh->p_vaddr);
    uintptr_t symtab = 0, strtab = 0, jmprel = 0, pltrelsz = 0,
              pltrel = 0;
    for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = (uintptr_t)d->d_un.d_ptr; break;
            case DT_STRTAB: strtab = (uintptr_t)d->d_un.d_ptr; break;
            case DT_JMPREL: jmprel = (uintptr_t)d->d_un.d_ptr; break;
            case DT_PLTRELSZ:
                pltrelsz = (uintptr_t)d->d_un.d_val; break;
            case DT_PLTREL: pltrel = (uintptr_t)d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab || !jmprel || !pltrelsz ||
        pltrel != DT_RELA) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed: missing"
                         " DT_JMPREL/DT_SYMTAB/DT_STRTAB or"
                         " PLTREL != RELA");
        return false;
    }
    const Elf64_Sym* syms =
        reinterpret_cast<const Elf64_Sym*>(base + symtab);
    const char* strs = reinterpret_cast<const char*>(base + strtab);
    const Elf64_Rela* rels =
        reinterpret_cast<const Elf64_Rela*>(base + jmprel);
    const size_t nrel = pltrelsz / sizeof(Elf64_Rela);
    uintptr_t gotSlot = 0;
    for (size_t i = 0; i < nrel; ++i) {
        if (ELF64_R_TYPE(rels[i].r_info) != R_AARCH64_JUMP_SLOT)
            continue;
        const uint32_t si = ELF64_R_SYM(rels[i].r_info);
        if (strcmp(strs + syms[si].st_name, "sub_001D0EA0") == 0) {
            gotSlot = base + rels[i].r_offset;
            break;
        }
    }
    if (!gotSlot) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " no JUMP_SLOT for sub_001D0EA0");
        return false;
    }
    const uintptr_t oldVal =
        *reinterpret_cast<volatile uintptr_t*>(gotSlot);
    const uintptr_t hookAddr = (uintptr_t)&moh_1d0ea0_entry_hook;
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " bad page size");
        return false;
    }
    const uintptr_t ps = (uintptr_t)pageSize;
    const uintptr_t firstPage = gotSlot & ~(ps - 1);
    const uintptr_t lastPage =
        (gotSlot + sizeof(uintptr_t) - 1) & ~(ps - 1);
    /* Same write protocol as moh_57d0_hook_install: write directly
     * if the page is already writable, else mprotect RW and restore
     * the exact original protection from /proc/self/maps. */
    bool needMprotect = true;
    int origProt = PROT_READ;
    {
        FILE* maps = fopen("/proc/self/maps", "r");
        if (maps) {
            char mline[512];
            while (fgets(mline, sizeof(mline), maps)) {
                unsigned long lo = 0, hi = 0;
                char perms[8] = {0};
                if (sscanf(mline, "%lx-%lx %7s", &lo, &hi,
                           perms) == 3 &&
                    gotSlot >= (uintptr_t)lo &&
                    gotSlot < (uintptr_t)hi) {
                    needMprotect = (strchr(perms, 'w') == nullptr);
                    origProt = 0;
                    if (strchr(perms, 'r')) origProt |= PROT_READ;
                    if (strchr(perms, 'w')) origProt |= PROT_WRITE;
                    if (strchr(perms, 'x')) origProt |= PROT_EXEC;
                    break;
                }
            }
            fclose(maps);
        }
    }
    uintptr_t changedUpTo = firstPage;
    if (needMprotect) {
        for (uintptr_t p = firstPage; p <= lastPage; p += ps) {
            if (mprotect(reinterpret_cast<void*>(p), ps,
                         PROT_READ | PROT_WRITE) != 0) {
                for (uintptr_t q = firstPage; q < p; q += ps)
                    (void)mprotect(reinterpret_cast<void*>(q), ps,
                                   origProt);
                appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                                 " mprotect RW failed");
                return false;
            }
            changedUpTo = p;
        }
    }
    *reinterpret_cast<volatile uintptr_t*>(gotSlot) = hookAddr;
    if (needMprotect) {
        for (uintptr_t p = firstPage; p <= changedUpTo; p += ps)
            (void)mprotect(reinterpret_cast<void*>(p), ps, origProt);
    }
    if (*reinterpret_cast<volatile uintptr_t*>(gotSlot) != hookAddr) {
        appendRuntimeLog("[1D0EA0] entry hook NOT installed:"
                         " GOT write did not stick");
        return false;
    }
    char line[256];
    snprintf(line, sizeof(line),
             "[1D0EA0] entry hook installed: GOT slot 0x%08lX"
             " (was 0x%016lX) -> wrapper 0x%016lX",
             (unsigned long)(gotSlot - base),
             (unsigned long)oldVal, (unsigned long)hookAddr);
    appendRuntimeLog(line);
    return true;
}

/* Round 19: shared PLT/GOT installer, factored out of the round 16/18
 * installers (which stay untouched -- proven code). Installs `hookAddr`
 * as the JUMP_SLOT target for `symbol` in the loaded .so and returns
 * the real function pointer, or nullptr (logging the reason with the
 * tag). Same mechanics as moh_57d0_hook_install: parse PT_DYNAMIC
 * (no section headers, works stripped), find the slot by symbol name,
 * write it (mprotect only when the page is read-only), verify the
 * write stuck. */
static void* moh_install_got_hook(const char* tag, const char* symbol,
                                  uintptr_t hookAddr)
{
    dlerror();
    void* real = dlsym(RTLD_DEFAULT, symbol);
    if (!real) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: dlsym(%s) failed",
                 tag, symbol);
        appendRuntimeLog(line);
        return nullptr;
    }
    Dl_info info{};
    if (!dladdr(real, &info) || !info.dli_fbase) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: dladdr failed", tag);
        appendRuntimeLog(line);
        return nullptr;
    }
    const uintptr_t base = (uintptr_t)info.dli_fbase;
    const Elf64_Ehdr* ehdr =
        reinterpret_cast<const Elf64_Ehdr*>(base);
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: not a 64-bit LE ELF",
                 tag);
        appendRuntimeLog(line);
        return nullptr;
    }
    const Elf64_Phdr* phdrs =
        reinterpret_cast<const Elf64_Phdr*>(base + ehdr->e_phoff);
    const Elf64_Phdr* dynPh = nullptr;
    const Elf64_Phdr* firstLoad = nullptr;
    for (int i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type == PT_LOAD && !firstLoad)
            firstLoad = &phdrs[i];
        if (phdrs[i].p_type == PT_DYNAMIC) dynPh = &phdrs[i];
    }
    if (!dynPh || !firstLoad || firstLoad->p_vaddr != 0) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: no PT_DYNAMIC or"
                 " first LOAD vaddr != 0",
                 tag);
        appendRuntimeLog(line);
        return nullptr;
    }
    const Elf64_Dyn* dyn =
        reinterpret_cast<const Elf64_Dyn*>(base + dynPh->p_vaddr);
    uintptr_t symtab = 0, strtab = 0, jmprel = 0, pltrelsz = 0,
              pltrel = 0;
    for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = (uintptr_t)d->d_un.d_ptr; break;
            case DT_STRTAB: strtab = (uintptr_t)d->d_un.d_ptr; break;
            case DT_JMPREL: jmprel = (uintptr_t)d->d_un.d_ptr; break;
            case DT_PLTRELSZ:
                pltrelsz = (uintptr_t)d->d_un.d_val; break;
            case DT_PLTREL: pltrel = (uintptr_t)d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab || !jmprel || !pltrelsz ||
        pltrel != DT_RELA) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: missing"
                 " DT_JMPREL/DT_SYMTAB/DT_STRTAB or PLTREL != RELA",
                 tag);
        appendRuntimeLog(line);
        return nullptr;
    }
    const Elf64_Sym* syms =
        reinterpret_cast<const Elf64_Sym*>(base + symtab);
    const char* strs = reinterpret_cast<const char*>(base + strtab);
    const Elf64_Rela* rels =
        reinterpret_cast<const Elf64_Rela*>(base + jmprel);
    const size_t nrel = pltrelsz / sizeof(Elf64_Rela);
    uintptr_t gotSlot = 0;
    for (size_t i = 0; i < nrel; ++i) {
        if (ELF64_R_TYPE(rels[i].r_info) != R_AARCH64_JUMP_SLOT)
            continue;
        const uint32_t si = ELF64_R_SYM(rels[i].r_info);
        if (strcmp(strs + syms[si].st_name, symbol) == 0) {
            gotSlot = base + rels[i].r_offset;
            break;
        }
    }
    if (!gotSlot) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: no JUMP_SLOT for %s",
                 tag, symbol);
        appendRuntimeLog(line);
        return nullptr;
    }
    const uintptr_t oldVal =
        *reinterpret_cast<volatile uintptr_t*>(gotSlot);
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed: bad page size", tag);
        appendRuntimeLog(line);
        return nullptr;
    }
    const uintptr_t ps = (uintptr_t)pageSize;
    const uintptr_t firstPage = gotSlot & ~(ps - 1);
    const uintptr_t lastPage =
        (gotSlot + sizeof(uintptr_t) - 1) & ~(ps - 1);
    bool needMprotect = true;
    int origProt = PROT_READ;
    {
        FILE* maps = fopen("/proc/self/maps", "r");
        if (maps) {
            char mline[512];
            while (fgets(mline, sizeof(mline), maps)) {
                unsigned long lo = 0, hi = 0;
                char perms[8] = {0};
                if (sscanf(mline, "%lx-%lx %7s", &lo, &hi,
                           perms) == 3 &&
                    gotSlot >= (uintptr_t)lo &&
                    gotSlot < (uintptr_t)hi) {
                    needMprotect = (strchr(perms, 'w') == nullptr);
                    origProt = 0;
                    if (strchr(perms, 'r')) origProt |= PROT_READ;
                    if (strchr(perms, 'w')) origProt |= PROT_WRITE;
                    if (strchr(perms, 'x')) origProt |= PROT_EXEC;
                    break;
                }
            }
            fclose(maps);
        }
    }
    uintptr_t changedUpTo = firstPage;
    if (needMprotect) {
        for (uintptr_t p = firstPage; p <= lastPage; p += ps) {
            if (mprotect(reinterpret_cast<void*>(p), ps,
                         PROT_READ | PROT_WRITE) != 0) {
                for (uintptr_t q = firstPage; q < p; q += ps)
                    (void)mprotect(reinterpret_cast<void*>(q), ps,
                                   origProt);
                char line[192];
                snprintf(line, sizeof(line),
                         "[%s] entry hook NOT installed:"
                         " mprotect RW failed",
                         tag);
                appendRuntimeLog(line);
                return nullptr;
            }
            changedUpTo = p;
        }
    }
    *reinterpret_cast<volatile uintptr_t*>(gotSlot) = hookAddr;
    if (needMprotect) {
        for (uintptr_t p = firstPage; p <= changedUpTo; p += ps)
            (void)mprotect(reinterpret_cast<void*>(p), ps, origProt);
    }
    if (*reinterpret_cast<volatile uintptr_t*>(gotSlot) != hookAddr) {
        char line[192];
        snprintf(line, sizeof(line),
                 "[%s] entry hook NOT installed:"
                 " GOT write did not stick",
                 tag);
        appendRuntimeLog(line);
        return nullptr;
    }
    char line[256];
    snprintf(line, sizeof(line),
             "[%s] entry hook installed: GOT slot 0x%08lX"
             " (was 0x%016lX) -> wrapper 0x%016lX",
             tag, (unsigned long)(gotSlot - base),
             (unsigned long)oldVal, (unsigned long)hookAddr);
    appendRuntimeLog(line);
    return real;
}

/* Round 20: esp-restoring wrapper for sub_002DDEB0 (the vertex-buffer
 * realloc helper, called from sub_001D0EA0's counter==0 path at
 * recomp_0013.c:33760 and three sibling sites). WHY: the round 17/20
 * crash is deterministic on the FIRST realloc-path call (4th BF900
 * loop call, counter+1 > limit, flush sets counter=0). The 1D0EA0
 * entry hook validates the three source pointers at entry ([E+4]/
 * [E+8]/[E+12]), yet the fault reads edx=-1 from [esp+0xC] at
 * loc_001D0F19 (recomp_0013.c:33786-33787) -- because the 2DDEB0 call
 * in between does NOT restore guest esp. sub_002DDEB0 pushes 0 +
 * retaddr and calls sub_002E4780, whose epilogues return esp 4-20
 * bytes below entry (fall-through leaks 4; its three tail-call exits
 * 0x002E4909/0x002E4908/0x002E4898 are UNRESOLVED STUBS doing a bare
 * `g_esp += 8` without restoring the frame), then tail-calls
 * sub_002DE380 (`ret 4`, pops only 8). So sub_001D0EA0 resumes at
 * loc_001D0ED2 with esp below E-8 and the loc_001D0F19 block reads
 * SHIFTED slots -- not the hook-validated [E+4]/[E+8]/[E+12]. The
 * entry hook cannot see this: it runs before the realloc call.
 *
 * FIX (two halves, both only corrective):
 *  1. esp: every caller pushes 1 arg + retaddr (8 bytes) and does no
 *     post-call cleanup (recomp_0013.c:33760-33762), so a balanced
 *     callee returns esp = entry+8. If the real call returns lower
 *     (a leak), force g_esp back to entry+8; never reduce esp.
 *  2. arg slots: the callee chain's shifted esp can also OVERWRITE
 *     the caller's [E+4]/[E+8]/[E+12] (the pointers loc_001D0F19
 *     will read: [entry+20]/[entry+24]/[entry+28]). Save them at
 *     entry and restore any that changed during the call -- they are
 *     the caller's own read-only inputs (the entry hook already
 *     validated them) and the callee has no business writing them.
 * The first 8 calls log entry/exit esp and any slot restore, which
 * proves in the next device log whether the leak/overwrite is real
 * and how big it is. Gated on RECOMP_1D0EA0_GUARD (same switch as
 * the 1D0EA0 guard): =0 skips the install. */
static void (*g_2ddeb0_real_fn)(void) = nullptr;
static unsigned g_2ddeb0_calls_logged = 0;

extern "C" void moh_2ddeb0_entry_hook(void)
{
    const uint32_t e2 = g_esp;
    uint32_t saved[3] = {0, 0, 0};
    bool savedOk[3] = {false, false, false};
    const uint32_t slotOff[3] = {20u, 24u, 28u};
    for (int i = 0; i < 3; ++i)
        savedOk[i] = heapMem32(e2 + slotOff[i], &saved[i]);
    if (g_2ddeb0_real_fn) g_2ddeb0_real_fn();
    const uint32_t exitEsp = g_esp;
    uint32_t espFixed = 0;
    if (exitEsp < e2 + 8u) {
        espFixed = (e2 + 8u) - exitEsp;
        g_esp = e2 + 8u;
    }
    unsigned restored = 0;
    uint32_t restoredOff = 0, restoredOld = 0, restoredNew = 0;
    for (int i = 0; i < 3; ++i) {
        if (!savedOk[i]) continue;
        uint32_t cur = 0;
        if (!heapMem32(e2 + slotOff[i], &cur)) continue;
        if (cur != saved[i]) {
            if (heapMem32Write(e2 + slotOff[i], saved[i])) {
                ++restored;
                restoredOff = slotOff[i];
                restoredOld = cur;
                restoredNew = saved[i];
            }
        }
    }
    if (g_2ddeb0_calls_logged < 8) {
        ++g_2ddeb0_calls_logged;
        char line[384];
        int n = snprintf(line, sizeof(line),
                 "[2DDEB0] call #%u entry=0x%08X exit=0x%08X"
                 " espFix=+%u slotsRestored=%u",
                 g_2ddeb0_calls_logged, e2, exitEsp, espFixed,
                 restored);
        if (restored && n > 0 && (size_t)n < sizeof(line)) {
            snprintf(line + n, sizeof(line) - (size_t)n,
                     " slot+0x%X 0x%08X->0x%08X",
                     restoredOff, restoredOld, restoredNew);
        }
        appendRuntimeLog(line);
    }
}

static bool moh_2ddeb0_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_1D0EA0_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[2DDEB0] entry hook skipped"
                         " (RECOMP_1D0EA0_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "2DDEB0", "sub_002DDEB0",
        (uintptr_t)&moh_2ddeb0_entry_hook);
    if (!real) return false;
    g_2ddeb0_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 21: entry hook for sub_002E4780 (D3D state helper) through
 * the PLT/GOT, same mechanism as rounds 16/18/19/20 -- the generated
 * code has no sub_002E4780_enter call site, but all 4 calls reach it
 * through its R_AARCH64_JUMP_SLOT (verified in the local .so: GOT
 * 0x3949ba8).
 *
 * WHY: the 16:19 log's new freeze (icall stuck at 13841, thread
 * oscillating between the BF900/1D0EA0/2DDEB0 hooks) is a loop-counter
 * clobber, not a garbage count. sub_000BF900's vertex loop
 * (recomp_0005.c:64424-64541) is counted by ebx (the TLS global
 * g_ebx), loaded once from arg2 (=4, sane, proven by the hook) and
 * decremented per iteration; it exits only when ebx hits 0. Each
 * iteration calls sub_001D0EA0, whose realloc path calls
 * sub_002DDEB0, which calls sub_002E4780. sub_002E4780 PUSHes
 * ebx/esi/edi/ebp, then overwrites ebx with the D3D state flags word
 * MEM32(0x2E90A8) and uses esi/edi/ebp as scratch. Its normal
 * epilogue (loc_002E4888, recomp_0021.c:5562) POPs them all back --
 * but ALL THREE early exits go through the unresolved stubs
 * sub_002E4909 / sub_002E4908 / sub_002E4898
 * (recomp_stubs_unresolved.c:212-214), which do only `g_esp += 8`
 * and never POP anything. So on every early exit the caller sees
 * ebx = the flags word (or 0, on the 2E4898 path) instead of its loop
 * counter, and the BF900 loop can never reach 0: ebx is
 * re-randomized on every iteration. The same clobber destroys
 * sub_001D0EA0's esi (its buffer-object pointer, g_esi): the
 * counter++ at [esi+0xA8] lands on a garbage object, which is why
 * the counter reads 0 at every 1D0EA0 entry and every call takes the
 * realloc path (8/8 logged 2DDEB0 calls). Round 19's claim that
 * "neither callee clobbers ebx" checked sub_001D0EA0's own code but
 * did not follow the call chain into 2DDEB0/2E4780.
 *
 * THE FIX: the wrapper saves the caller's ebx/esi/edi/ebp (the
 * callee-saved guest registers) before the real call and restores
 * them after it -- exactly what the original x86 function does on
 * its normal path, and what every caller already assumes (the
 * callers PUSH/POP these registers around the call). eax/ecx/edx
 * are caller-saved and are deliberately NOT restored. esp is forced
 * back to entry+8 if below it (ret 4, 1 arg -- the same rule as the
 * 2DDEB0 wrapper; the leak measured live in round 20, +40/+44, is
 * mostly this function's stub exits). Nothing legitimate is skipped:
 * no call is suppressed and no argument is rewritten; the wrapper
 * only enforces the callee-saved ABI the recompiler's stubs break.
 * Gated on RECOMP_1D0EA0_GUARD (same switch as the 1D0EA0 guard and
 * the 2DDEB0 wrapper): =0 skips the install. */
static void (*g_2e4780_real_fn)(void) = nullptr;
static unsigned g_2e4780_calls_logged = 0;

extern "C" void moh_2e4780_entry_hook(void)
{
    const uint32_t e = g_esp;
    const uint32_t saveEbx = g_ebx, saveEsi = g_esi,
                   saveEdi = g_edi, saveEbp = g_ebp;
    if (g_2e4780_real_fn) g_2e4780_real_fn();
    const uint32_t exitEsp = g_esp;
    const uint32_t exitEbx = g_ebx, exitEsi = g_esi,
                   exitEdi = g_edi, exitEbp = g_ebp;
    uint32_t espFixed = 0;
    if (exitEsp < e + 8u) {
        espFixed = (e + 8u) - exitEsp;
        g_esp = e + 8u;
    }
    unsigned restored = 0;
    if (exitEbx != saveEbx) { g_ebx = saveEbx; ++restored; }
    if (exitEsi != saveEsi) { g_esi = saveEsi; ++restored; }
    if (exitEdi != saveEdi) { g_edi = saveEdi; ++restored; }
    if (exitEbp != saveEbp) { g_ebp = saveEbp; ++restored; }
    if (g_2e4780_calls_logged < 8) {
        ++g_2e4780_calls_logged;
        char line[384];
        snprintf(line, sizeof(line),
                 "[2E4780] call #%u entry=0x%08X exit=0x%08X"
                 " espFix=+%u regsRestored=%u"
                 " ebx=0x%08X->0x%08X esi=0x%08X->0x%08X",
                 g_2e4780_calls_logged, e, exitEsp, espFixed,
                 restored, exitEbx, saveEbx, exitEsi, saveEsi);
        appendRuntimeLog(line);
    }
}

static bool moh_2e4780_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_1D0EA0_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[2E4780] entry hook skipped"
                         " (RECOMP_1D0EA0_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "2E4780", "sub_002E4780",
        (uintptr_t)&moh_2e4780_entry_hook);
    if (!real) return false;
    g_2e4780_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 42: recursion guard for sub_0026DDE0 (the Lua chunk
 * constant loader: it interns one constant per call via
 * sub_0026E380, then dispatches on the constant-type tag).
 *
 * WHY (19:37 log, build 41, SIGSEGV): the game advanced past
 * icall 15069 (the round-41 gate fix works -- the 26E380 repair
 * fired three more times and icall reached 15102), then crashed
 * with a HOST + GUEST stack overflow from runaway recursion in
 * the loader: sub_0026DDE0 -> sub_0026EC00 -> sub_0026F430 ->
 * sub_002708D0 -> sub_002706B0 -> sub_0026DDE0 (the backtrace
 * names 26DDE0 twice, and the 2706B0->26DDE0 and 2708D0->2706B0
 * edges are confirmed in recomp_0016.c). Proof it is runaway
 * recursion, not merely deep nesting: guest esp collapsed
 * 0x00F7F2A8 -> 0x00000028 between t=+180 s and t=+188 s (the
 * 8 MB guest stack, 0x00780000..0x00F80000, fully consumed, then
 * esp ran down through low guest memory and WRAPPED to
 * 0xFFFF2D20 at crash time), while the host sp descended ~1 MB
 * to 0x763D62CC40 and the fault address 0x763D62CF30 sits in the
 * render thread's stack guard page (si_code=2 SEGV_ACCERR).
 * A finite chunk cannot nest ~50k levels; only a cycle in the
 * loaded prototype/constant data recurses forever. The exact
 * cyclic structure is not proven from the log (the chunk being
 * loaded is not identified); the strings interned just before
 * the crash ("attempt to ", "concatenate", " a ") are fragments
 * of a Lua error message, i.e. constants of the chunk under
 * load.
 *
 * NOT a round-41 regression: round 41 only widened the 26E380
 * repair gate to accept caller 26DDE0; the repair's write
 * (nulling the back edge of node 0x00F8007E) is unchanged and
 * was already proven safe in rounds 25-40, and the crash happens
 * AFTER the last cut, in prototype loading -- a different code
 * path driven by corrupt chunk data. Round 41 did its job (the
 * game advanced 15069 -> 15102) and revealed the next
 * corruption.
 *
 * THE FIX: a depth cap on re-entrant sub_0026DDE0 entries via
 * the GOT hook (the slot is resolved by symbol name at install
 * time -- local .so: 0x394F9F8, device install log: 0x394FA28;
 * layouts differ per build, so no GOT address is hardcoded).
 * Legitimate Lua chunk nesting is at most a few dozen levels.
 * When it trips, the wrapper SKIPS the load and returns
 * g_eax=0 with g_esp advanced by 4 -- the balanced return for
 * this callee: its own epilogue is a plain `ret` (it pops the
 * retaddr only, recomp_0016.c: `esp += 4; return;`) and all
 * four callers pop the 3 args themselves (`esp += 0xC` right
 * after the call). Round 46 corrects the round-42 value of
 * +16, which double-popped the args: the +16 came from a
 * misread of the prologue/epilogue arithmetic, and it is NOT
 * the rule of the 1-arg stdcall wrappers (1D0EA0 `ret 12` ->
 * +16, 2DDEB0 `ret 4` -> +8), whose callers pop nothing --
 * 26DDE0 is cdecl, its callers pop the args. The return value
 * is dead: all four callers ignore eax
 * after the call (sub_00267C40/267C70/26E0B0 clean up without
 * reading it; sub_002706B0 pushes it to sub_002705A0, which
 * never reads that stack slot -- verified by grep). The skipped
 * constant slot stays unloaded, so the cyclic nested function
 * simply never loads and the recursion unwinds instead of
 * overflowing both stacks; the chunk is corrupt anyway, so
 * surviving the load is strictly better than the guaranteed
 * SIGSEGV. Like the 2E4780 wrapper, the normal path also
 * saves/restores the callee-saved guest registers and forces
 * esp back to entry+4 if below it (round 46: entry+16 was
 * the same +12 error as the skip).
 * Gated on RECOMP_26DDE0_GUARD (default 1): =0 skips the
 * install. The cap is RECOMP_26DDE0_GUARD_DEPTH (default 64;
 * =0 disables the trip, hook still logs).
 *
 * Round 43 (20:23 log, build 42, 938 s, NO crash): the guard
 * did NOT trip at cap 128 -- zero guard lines, only one
 * wrapper call (#1, t~78 s, a normal early return). The
 * recursion is THROTTLED, not free-running: it advances ~1
 * level per [26E380] repair firing (~7.5 s apart, 103 firings),
 * because each level's loader spins on the same re-forming
 * string-table cycle (node 0x00F8007E, identical garbage header
 * hash 0x400F8 len 0 "DGK!.tenate." after every cut) and only
 * the repair's cut lets it advance one step. Depth at log end
 * is ~103 by firing count, just under 128 -- the user stopped
 * the run ~3 min before the guard would have tripped. Host sp
 * fell 332 KB over the session (first sample 0x763D53A5E0 ->
 * last 0x763D4E76A0), non-monotonic (+/-3-6 KB per sample, i.e.
 * partial unwinds). The guard is NOT bypassed: all four call
 * sites to sub_0026DDE0 are PLT calls in the local .so
 * (267C40 @0xB0B110, 267C70 @0xB0E1A4, 2706B0 @0xB5A414,
 * 26E0B0 @0xB9126C), zero direct calls, and the CI workflow
 * sets no LTO/-Bsymbolic/-fno-plt, so the device build binds
 * the same way. Cap 128 was simply too high for a recursion
 * that advances one level per ~7.5 s repair firing. Cap 64
 * trips ~8 min into the run (depth 64 at ~64 firings) with a
 * wide margin over legitimate chunk nesting (a few levels).
 * Depth marks at 16/32/48 log the climb so the next log proves
 * the depth model instead of inferring it from sp. */
static void (*g_26dde0_real_fn)(void) = nullptr;
static __thread unsigned g_26dde0_depth = 0;
static unsigned g_26dde0_guard_trips_logged = 0;
static unsigned g_26dde0_calls_logged = 0;
static unsigned g_26dde0_marks_logged = 0;

static unsigned moh_26dde0_guard_depth(void)
{
    static int cap = -1;
    if (cap < 0) {
        const char* v = getenv("RECOMP_26DDE0_GUARD_DEPTH");
        cap = (v && *v) ? atoi(v) : 64;
        if (cap < 0) cap = 0;
    }
    return (unsigned)cap;
}

/* Round 45: corrupt-entry-esp repair.
 *
 * WHY (22:30 log, build 44, 1559 lines, ~856 s, NO crash): the
 * round-44 longjmp guard NEVER fired -- zero [LONGJMP] lines --
 * yet the guest esp still JUMPED 0x00F7F34C -> 0x6E6173FD
 * between t=+103.2 s and t=+111.3 s (2 s earlier than the
 * round-43 jump, same value +-4: deterministic heap garbage),
 * exactly as the game left free() (1B9FC5 cut) and entered the
 * loader. The loader then recursed from the corrupt base
 * (depth marks 16/32/48, guard tripped 4x at cap 64 ~t=+615 s
 * with the SAME trip entries as round 43: 0x6E6150B9,
 * 0x6E615049, 0x6E614E79, 0x6E614E09) and fell into the SAME
 * post-trip spin (esp frozen 0x6D203DB1, RtlUnwind ord 312
 * caller 0x002C0184, CS 0x00535740 depth 109593 frozen,
 * icall_count exploding to 190,027,644 by t=+855.6 s,
 * game_frames=3). The longjmp theory as implemented in round
 * 44 is therefore REFUTED: the guard validates only the
 * runtime path (recomp_guest_longjmp), but the generated code
 * falls back to the game's own longjmp (sub_002C1494) whenever
 * no setjmp slot matches -- and that path restores esp from
 * buf+0x10 in generated code with NO validation and NO log
 * (recomp_0017.c: sub_002C1494 loc_002C14EE). The end-state
 * proves the fallback ran: the thread is stuck inside
 * RtlUnwind called from sub_002C016C (return address
 * 0x002C0184), which sub_002C1494 calls to unwind the SEH
 * chain before restoring the regs.
 *
 * THE REPAIR (this hook, the one place that runs on the render
 * thread at every loader entry and already owns esp): an entry
 * esp outside the guest stack (0x00780000..0x00F80000, from
 * the log's memory-map line; a legitimate entry esp is always
 * inside it) means the caller's stack is corrupt. Instead of
 * running the loader on it -- which only recurses, trips the
 * guard, and spins in RtlUnwind -- restore esp to the last
 * known-good stack top (the post-call top of the most recent
 * valid depth-0 entry/exit: call #1 entered 0x00F7F3F0 and
 * exited 0x00F7F3F4, fixed to 0x00F7F400) and SKIP the load
 * (eax=0, the same balanced skip the guard trip uses; all four
 * callers ignore eax). The caller chain then unwinds via C
 * returns -- which never touch the guest stack -- back to
 * luaD_pcall with a sane esp, instead of recursing on garbage.
 * Residual risk, stated plainly: the loader's args were pushed
 * onto the corrupt stack and are lost, so the caller's
 * esp-relative reads after the skip see stale (but mapped)
 * data from the previous top-level frame, and one
 * callee-saved register may come back stale from a POP in an
 * unwinding epilogue. That is bounded damage against the
 * proven alternative (an infinite RtlUnwind spin), and the
 * next log shows whether the game advances or fails cleanly.
 *
 * The exit fix is made corruption-aware too: the old rule
 * repaired only downward drift against the entry esp (e+4
 * after the round-46 correction; the round-45 text said e+16,
 * the same error as the skip), so when the entry esp itself
 * was corrupt, the target was still corrupt and the fix
 * re-corrupted the stack on every unwind.
 * For a corrupt entry the target is now the last known-good
 * top. For a valid entry the rule is unchanged apart from the
 * corrected target.
 * Gated on RECOMP_26DDE0_ESP_REPAIR (default 1); =0 disables
 * just this repair (the guard and its trip stay). */
#define MOH_GUEST_STACK_LO 0x00780000u
#define MOH_GUEST_STACK_HI 0x00F80000u
static __thread uint32_t g_26dde0_last_good_top = 0;
static unsigned g_26dde0_esp_repairs_logged = 0;

static bool moh_guest_esp_in_stack(uint32_t esp)
{
    return esp >= MOH_GUEST_STACK_LO && esp <= MOH_GUEST_STACK_HI;
}

static bool moh_26dde0_esp_repair_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("RECOMP_26DDE0_ESP_REPAIR");
        enabled = (!v || atoi(v) != 0) ? 1 : 0;
    }
    return enabled != 0;
}

extern "C" void moh_26dde0_entry_hook(void)
{
    const uint32_t e = g_esp;
    if (moh_26dde0_esp_repair_enabled() && !moh_guest_esp_in_stack(e)) {
        if (g_26dde0_esp_repairs_logged < 4) {
            ++g_26dde0_esp_repairs_logged;
            char line[256];
            snprintf(line, sizeof(line),
                     "[26DDE0] corrupt entry esp 0x%08X at depth %u"
                     " -- restoring last good top 0x%08X, skipping load",
                     e, g_26dde0_depth, g_26dde0_last_good_top);
            appendRuntimeLog(line);
        }
        if (g_26dde0_last_good_top != 0 &&
            moh_guest_esp_in_stack(g_26dde0_last_good_top)) {
            g_esp = g_26dde0_last_good_top;
            g_eax = 0;
            return;
        }
        /* No known-good top yet: fall through unrepaired (logged). */
    }
    const unsigned cap = moh_26dde0_guard_depth();
    if (cap > 0 && g_26dde0_depth >= cap) {
        if (g_26dde0_guard_trips_logged < 4) {
            ++g_26dde0_guard_trips_logged;
            char line[256];
            snprintf(line, sizeof(line),
                     "[26DDE0] recursion guard: depth %u (cap %u)"
                     " entry=0x%08X -- skipping load, eax=0 esp+4",
                     g_26dde0_depth, cap, e);
            appendRuntimeLog(line);
        }
        g_eax = 0;
        g_esp = e + 4u;
        return;
    }
    /* Round 45: remember the stack top of a valid top-level entry
     * (pre-call top = entry esp + 16: retaddr + 3 args). */
    if (g_26dde0_depth == 0 && moh_guest_esp_in_stack(e))
        g_26dde0_last_good_top = e + 16u;
    const uint32_t saveEbx = g_ebx, saveEsi = g_esi,
                   saveEdi = g_edi, saveEbp = g_ebp;
    ++g_26dde0_depth;
    if ((g_26dde0_depth == 16u || g_26dde0_depth == 32u ||
         g_26dde0_depth == 48u) &&
        !(g_26dde0_marks_logged & (1u << (g_26dde0_depth / 16u)))) {
        g_26dde0_marks_logged |= (1u << (g_26dde0_depth / 16u));
        char line[256];
        snprintf(line, sizeof(line),
                 "[26DDE0] depth %u (entry, cap %u)",
                 g_26dde0_depth, cap);
        appendRuntimeLog(line);
    }
    if (g_26dde0_real_fn) g_26dde0_real_fn();
    --g_26dde0_depth;
    const uint32_t exitEsp = g_esp;
    uint32_t espFixed = 0;
    /* Round 45: corruption-aware exit fix (see the repair comment
     * above). For a valid entry the target is unchanged (e+16);
     * for a corrupt entry the target is the last known-good top,
     * so the unwind does not re-corrupt the stack. */
    uint32_t espTarget = e + 4u;
    if (!moh_guest_esp_in_stack(e) &&
        g_26dde0_last_good_top != 0 &&
        moh_guest_esp_in_stack(g_26dde0_last_good_top))
        espTarget = g_26dde0_last_good_top;
    if (exitEsp < espTarget) {
        espFixed = espTarget - exitEsp;
        g_esp = espTarget;
    }
    /* Round 46: the top is the pre-call esp (e+16) -- the stack
     * position after a clean top-level call completes, once the
     * caller has popped the 3 args. Record e+16, not g_esp:
     * with the corrected exit target g_esp here is e+4 (retaddr
     * popped, args still on the stack), 12 bytes into the args
     * area, and restoring to it would re-corrupt the stack. */
    if (g_26dde0_depth == 0 && moh_guest_esp_in_stack(e + 16u))
        g_26dde0_last_good_top = e + 16u;
    unsigned restored = 0;
    if (g_ebx != saveEbx) { g_ebx = saveEbx; ++restored; }
    if (g_esi != saveEsi) { g_esi = saveEsi; ++restored; }
    if (g_edi != saveEdi) { g_edi = saveEdi; ++restored; }
    if (g_ebp != saveEbp) { g_ebp = saveEbp; ++restored; }
    if (g_26dde0_calls_logged < 4) {
        ++g_26dde0_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[26DDE0] call #%u entry=0x%08X exit=0x%08X"
                 " espFix=+%u regsRestored=%u depth=%u",
                 g_26dde0_calls_logged, e, exitEsp, espFixed,
                 restored, g_26dde0_depth);
        appendRuntimeLog(line);
    }
}

static bool moh_26dde0_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_26DDE0_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[26DDE0] entry hook skipped"
                         " (RECOMP_26DDE0_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "26DDE0", "sub_0026DDE0",
        (uintptr_t)&moh_26dde0_entry_hook);
    if (!real) return false;
    g_26dde0_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Lote B: guest-CPU yield at sub_00149400 entry (PLT/GOT redirect).
 *
 * WHY: the Lote A device log (2026-12-13) boots clean past every old
 * guard, installs D3D/NV2A sync and then freezes before the menu:
 * game_frames=3, cpu_owner=main, cpu_waiting=3-4 for 5 minutes. The
 * main thread spins in sub_000C77A0, the EA stream object's
 * wait-for-completion (obj 0x003C96F8, state +0x24 set to 1=open /
 * 2=read by sub_000C8320/sub_000C83C0, cleared to 0 or 5 only by the
 * XAPI overlapped completion routines sub_000C77E0/sub_000C78B0).
 * That completion runs on the XAPI worker thread (tid 1011, parked in
 * NtWaitForSingleObject on the queue event), which needs the guest
 * CPU to run guest code. The wait loop's body -- sub_000115F0 (timer
 * callback pump) and sub_00149400(0) (audio update) -- makes no
 * kernel call (the thread snapshot's caller and cs_enters stay frozen
 * for the whole session), and the generated code contains zero
 * RECOMP_BACK_EDGE yields, so the holder never hands the CPU over:
 * the exact deadlock kernel_guest_cpu.c's header warns about. On the
 * console the scheduler preempts the spin; here nothing does. The CS
 * in the heartbeat (holder 0, depth 0, enters==leaves) is stale
 * snapshot state, not a CS deadlock.
 *
 * FIX: sub_00149400 is defined in recomp_0010.c and called cross-TU
 * from the wait loop in recomp_0006.c, so a GOT wrapper sees every
 * iteration. The wrapper applies RECOMP_BACK_EDGE semantics at that
 * entry: only when a waiter past its quantum has raised
 * g_xbox_guest_cpu_preempt does it hand the CPU over
 * (xbox_GuestCpuPreempt, which itself refuses at DISPATCH_LEVEL and
 * queues this thread behind the waiters), then runs the real audio
 * update. No flag, no cost beyond one relaxed atomic load -- the
 * same price a lifted back edge pays. Gated on RECOMP_149400_YIELD
 * (default 1): =0 skips the install and the boot freezes as in the
 * Lote A log. The generic root fix remains regenerating with
 * --back-edge-yield; this is the incremental step that unblocks the
 * boot without a new archive. */
static void (*g_149400_real_fn)(void) = nullptr;
static unsigned g_149400_yields_logged = 0;

extern "C" void moh_149400_entry_hook(void)
{
    if (__atomic_load_n(&g_xbox_guest_cpu_preempt, __ATOMIC_RELAXED)) {
        if (g_149400_yields_logged < 8) {
            ++g_149400_yields_logged;
            char line[192];
            snprintf(line, sizeof(line),
                     "[149400] guest CPU yield #%u (cpu_waiting=%d)",
                     g_149400_yields_logged, xbox_GuestCpuWaiting());
            appendRuntimeLog(line);
        }
        xbox_GuestCpuPreempt(0x00149400u);
    }
    if (g_149400_real_fn) g_149400_real_fn();
}

static bool moh_149400_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_149400_YIELD");
    if (off && *off == '0') {
        appendRuntimeLog("[149400] entry hook skipped"
                         " (RECOMP_149400_YIELD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "149400", "sub_00149400",
        (uintptr_t)&moh_149400_entry_hook);
    if (!real) return false;
    g_149400_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 19: cap for the sub_000BF900 vertex count (arg2, see the
 * heartbeat). Default 65536 vertices -- far above any sane draw
 * batch, so a count above it can only be a garbage count. 0 disables
 * both the entry cap and the in-flight exit-write (diagnostic-only). */
static uint32_t moh_bf900_max_count(void)
{
    static int cap = -1;
    if (cap < 0) {
        const char* v = getenv("RECOMP_BF900_MAX_COUNT");
        cap = (v && *v) ? atoi(v) : 65536;
        if (cap < 0) cap = 0;
    }
    return (uint32_t)cap;
}

/* Round 23: the bin-0 free-list repair (see the heartbeat). Default 1
 * (on) -- it only ever fires on a frozen beat with the sampler naming
 * the allocator and the auditor confirming the heap, and it writes a
 * single flink slot; 0 disables it (diagnostic-only). */
static bool moh_heap_repair_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("RECOMP_HEAP_REPAIR");
        enabled = (v && *v) ? atoi(v) : 1;
    }
    return enabled != 0;
}

/* Round 25 (generalized round 28): the sub_0026E380 string-table
 * chain repair (see the heartbeat). Default 1 (on) -- it only fires
 * on a frozen beat with the sampler naming the lookup (or its
 * callers sub_00270B60 / sub_0026BD60) and the chain verified live
 * to cycle, and it breaks the cycle at its back edge (register cut
 * for a heap-header back edge, a single memory write to the
 * terminator the walk already handles otherwise); 0 disables it
 * (diagnostic-only). */
static bool moh_26e380_repair_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("RECOMP_26E380_REPAIR");
        enabled = (v && *v) ? atoi(v) : 1;
    }
    return enabled != 0;
}

/* Round 31: the sub_001B9FC5 free-list insert repair (see the
 * heartbeat). Default 1 (on) -- it only fires on a frozen beat with
 * the sampler naming the insert (or its caller sub_001BA030) and the
 * address-ordered free-list chain verified live to cycle or run into
 * garbage, and it breaks the chain at its back edge (memory cut to a
 * terminator the walk already handles, register cut as fallback);
 * 0 disables it (diagnostic-only). */
static bool moh_1b9fc5_repair_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("RECOMP_1B9FC5_REPAIR");
        enabled = (v && *v) ? atoi(v) : 1;
    }
    return enabled != 0;
}

/* Round 33: the sub_001D2AA0 zero-stride chain-walk repair (see the
 * heartbeat). Default 1 (on) -- it only fires on a frozen beat with
 * the sampler naming the walk (or its caller sub_001D2B50) and the
 * walked node's header verified live to have a zero low 16 bits
 * (stride 0: the advance reads the header itself and never moves),
 * and it writes 0 to the header -- the walk's own exit value, so the
 * advance reads 0 and 001D2AA0 returns. Never writes the object
 * itself (the node==object case is declined: sub_001D2B50 subtracts
 * 4 from MEM32(object) after the walk returns), a bin head, or the
 * CRT heap header; 0 disables it (diagnostic-only). */
static bool moh_1d2aa0_repair_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("RECOMP_1D2AA0_REPAIR");
        enabled = (v && *v) ? atoi(v) : 1;
    }
    return enabled != 0;
}

extern "C" void sub_000BF900(void);

/* Round 19: entry hook for sub_000BF900 (game_render) through the
 * PLT/GOT, same mechanism as rounds 16/18 -- the generated code has
 * no sub_000BF900_enter call site (no regeneration without the XBE),
 * but every call reaches it through its R_AARCH64_JUMP_SLOT
 * (verified in the local .so: GOT 0x3939768).
 *
 * WHY: the 14:44 log's new freeze (icall stuck at 13802 for 980 s,
 * render_frames 641, game_frames 0) is a grind in this function's
 * vertex loop (recomp_0005.c:64424-64541, loc_000BF970-000BFACB).
 * The loop is counted: ebx = MEM32(ebp+0xC) (arg2, the vertex
 * count), checked signed-<= 0 at entry (64404-64408, loc_000BF93B),
 * then `esi += 0x18; ebx--; if (ebx != 0) goto loc_000BF970` at the
 * back-edge (64541-64548). ebx is the TLS global g_ebx
 * (recomp_types.h:1365: #define ebx g_ebx), loaded once before the
 * loop; the body never uses ebx except the decrement, and neither
 * callee clobbers it -- sub_001D0EA0 never touches ebx (verified
 * recomp_0013.c:33727-33845) and sub_002BEC1D PUSHes/POPs it
 * (recomp_0017.c:144784/144933). So the loop runs exactly arg2 times
 * and a garbage arg2 in the billions grinds for thousands of seconds
 * -- the same family as the round 13 garbage container count. The
 * thread is proven to be cycling, not stuck in a callee: direct PC
 * hits at the loop head (recomp_0005.c:64428) and the back-edge
 * (64543), frameLRs inside the loop region, and the [1D0EA0] hook
 * logging 8 ok calls with ret=0x000BFACB (the call site after the
 * vertex append). icall_count is frozen because the loop makes only
 * direct calls (RECOMP_ABI_CALL); the last icall attempts
 * (0x00000000, then 0x6C000000) each failed RECOMP_ICALL_IS_CODE and
 * were safely rejected once by RECOMP_ICALL_SAFE_AT (which records
 * the target and increments icall_count per attempt -- so the frozen
 * count proves no icall has been attempted since, and 0x6C000000 is
 * a stale garbage vtable target from the pre-freeze phase, not the
 * spin mechanism).
 *
 * THE CAP: at entry (guest esp = E, pointing at the guest return
 * address) arg2 is [E+8] -- the prologue reads it as MEM32(ebp+0xC)
 * with ebp = E-4 -- so the wrapper rewrites the stack slot before
 * the prologue reads it, capping the CURRENT call's loop, not just
 * the next one. A capped batch renders fewer vertices (missing
 * triangles), never a corrupt stream. The in-flight exit-write in
 * the heartbeat (below) unblocks a call already grinding.
 * RECOMP_BF900_GUARD=0 skips the install. */
static void (*g_bf900_real_fn)(void) = nullptr;
static unsigned g_bf900_hook_calls_logged = 0;
static bool g_bf900_hook_capped_logged = false;

extern "C" void moh_bf900_entry_hook(void)
{
    const uint32_t cap = moh_bf900_max_count();
    const uint32_t esp = g_esp;
    uint32_t a1 = 0, a2 = 0, a3 = 0, ret = 0;
    const bool argsOk = heapMem32(esp + 4u, &a1) &&
                        heapMem32(esp + 8u, &a2) &&
                        heapMem32(esp + 0xCu, &a3);
    (void)heapMem32(esp, &ret);
    if (g_bf900_hook_calls_logged < 8) {
        ++g_bf900_hook_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[BF900] entry hook call #%u a1=0x%08X a2=0x%08X"
                 " a3=0x%08X ret=0x%08X (%s)",
                 g_bf900_hook_calls_logged, a1, a2, a3, ret,
                 !argsOk ? "args-unreadable"
                         : (cap != 0 && a2 > cap ? "over-cap" : "ok"));
        appendRuntimeLog(line);
    }
    if (cap != 0 && argsOk && a2 > cap &&
        heapMem32Write(esp + 8u, cap) && !g_bf900_hook_capped_logged) {
        g_bf900_hook_capped_logged = true;
        char line[192];
        snprintf(line, sizeof(line),
                 "[BF900] entry hook capped count 0x%08X -> 0x%08X"
                 " (a1=0x%08X a3=0x%08X)",
                 a2, cap, a1, a3);
        appendRuntimeLog(line);
    }
    if (g_bf900_real_fn) g_bf900_real_fn();
}

static bool moh_bf900_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_BF900_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[BF900] entry hook skipped"
                         " (RECOMP_BF900_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "BF900", "sub_000BF900",
        (uintptr_t)&moh_bf900_entry_hook);
    if (!real) return false;
    g_bf900_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 60: entry guard for sub_0026C660 (luaV_concat).
 *
 * WHY (14:34 log, build 59, 417 lines, NO crash): the round-59
 * rehash memory cut fired exactly as designed
 * (`[26E380] rehash cursor 0x00F9007E self-loop (garbage,
 * heap-header) -- memory cut`, new bucket 27) and icall passed
 * the old freeze (14008 -> 14065 -> 14117), then froze at
 * 14117 from t=+103 s to the last heartbeat t=+336 s,
 * game_frames=3, no [LONGJMP]/KeBugCheck/D3D sync -- the
 * luaD_throw point was never reached. The sampler puts the
 * render thread inside luaV_concat's string-copy loop
 * (recomp_0016.c:32216-32218, the rep movsd/movsb element
 * loop) called from luaO_pushvfstring (sub_0026DDE0+0x2BCC),
 * with edx (dest) walking 0x00F94854 -> 0x0195CDF4 and eax
 * holding copied data patterns: one operand's TString length
 * (MEM32(str+0xC)) is garbage-huge, so the copy sweeps
 * through unmapped guest space dword by dword. The fault
 * recoveries prove the sweep: [NEG1] writes skipped x5,
 * reads emulated x2, and the round-52 typename emulation --
 * whose gate also matches a plain dword load through
 * 0x34B1A0+tag*4 -- fired 102,400 times. The heap auditor
 * shows all 128 bins corrupt and the lock slot cycling
 * garbage while icall is frozen: the copy is trashing guest
 * memory, not waiting. The 26DDE0 recursion guard never
 * logged a depth mark, so this is one concat call grinding,
 * not recursion.
 *
 * THE GUARD: at entry (guest esp = E) luaV_concat(L, total,
 * last) has L=[E+4], total=[E+8], last=[E+0xC] (stack index;
 * operands are TValues at MEM32(L+0xC) + (last-total+1+i)*8,
 * verified against the prologue/tail of recomp_0016.c
 * sub_0026C660). Validate before the copy starts: total in
 * [2,256], last in [0,1024], every operand readable, no tag
 * > 8, no string length > 1 MiB, summed lengths <= 4 MiB.
 * Legitimate concats in this boot path are error-message
 * fragments of a few dozen bytes, so the caps have orders of
 * magnitude of headroom. On violation, skip the concat and
 * leave a valid empty-string TValue (tag 4 -> zeroed TString
 * seeded at scratch 0x1300, len at +0xC, chars at +0x10) in
 * the result slot, returning esp+4 (cdecl; callers pop the
 * args). The error path then reaches luaD_throw with an
 * empty message instead of copying garbage forever, which
 * finally exercises the round-58 sole-slot trust. If total
 * itself is garbage the result slot is not computable; the
 * empty string goes to the last operand slot when that is
 * sane, else nothing is written -- bounded damage against a
 * proven infinite copy. Gated on RECOMP_26C660_GUARD
 * (default 1); =0 skips the install. */
static void (*g_26c660_real_fn)(void) = nullptr;
static unsigned g_26c660_calls_logged = 0;
static unsigned g_26c660_skips_logged = 0;

extern "C" void moh_26c660_entry_hook(void)
{
    const uint32_t esp = g_esp;
    uint32_t luaState = 0, totalRaw = 0, lastRaw = 0;
    const bool argsOk = heapMem32(esp + 4u, &luaState) &&
                        heapMem32(esp + 8u, &totalRaw) &&
                        heapMem32(esp + 0xCu, &lastRaw);
    const int32_t total = (int32_t)totalRaw;
    const int32_t last = (int32_t)lastRaw;
    uint32_t base = 0;
    bool bad = !argsOk || total < 2 || total > 256 ||
               last < 0 || last > 1024 || last - total + 1 < 0 ||
               !heapMem32(luaState + 0xCu, &base) || base == 0;
    uint64_t sumLen = 0;
    uint32_t badTag = 0, badLen = 0;
    if (!bad) {
        for (int32_t i = 0; i < total; ++i) {
            const uint32_t slot =
                base + (uint32_t)(last - total + 1 + i) * 8u;
            uint32_t tag = 0, value = 0;
            if (!heapMem32(slot, &tag) ||
                !heapMem32(slot + 4u, &value)) {
                bad = true;
                break;
            }
            if (tag > 8u) {
                bad = true;
                badTag = tag;
                break;
            }
            if (tag == 4u) {
                uint32_t len = 0;
                if (!heapMem32(value + 0xCu, &len) ||
                    len > 0x100000u) {
                    bad = true;
                    badLen = len;
                    break;
                }
                sumLen += len;
                if (sumLen > 0x400000u) {
                    bad = true;
                    badLen = (uint32_t)sumLen;
                    break;
                }
            }
        }
    }
    if (g_26c660_calls_logged < 4) {
        ++g_26c660_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[26C660] entry hook call #%u total=%d last=%d"
                 " sumLen=%llu (%s)",
                 g_26c660_calls_logged, total, last,
                 (unsigned long long)sumLen, bad ? "bad" : "ok");
        appendRuntimeLog(line);
    }
    if (!bad) {
        if (g_26c660_real_fn) g_26c660_real_fn();
        return;
    }
    /* Seed the empty TString in low scratch (0x1300: clear of
     * the typename "unknown" at 0x1200 and the 1D2AA0 scratch
     * scan at 0x1004..0x1100). */
    for (uint32_t off = 0; off <= 0x10u; off += 4u)
        (void)heapMem32Write(0x1300u + off, 0u);
    uint32_t resultSlot = 0;
    if (base != 0 && total >= 2 && total <= 256 && last >= 0 &&
        last <= 1024 && last - total + 1 >= 0)
        resultSlot = base + (uint32_t)(last - total + 1) * 8u;
    else if (base != 0 && last >= 0 && last <= 1024)
        resultSlot = base + (uint32_t)last * 8u;
    bool wrote = false;
    if (resultSlot != 0)
        wrote = heapMem32Write(resultSlot, 4u) &&
                heapMem32Write(resultSlot + 4u, 0x1300u);
    if (g_26c660_skips_logged < 4) {
        ++g_26c660_skips_logged;
        char line[320];
        snprintf(line, sizeof(line),
                 "[26C660] concat guard: total=%d last=%d"
                 " badTag=0x%08X badLen=0x%08X -- skipping concat,"
                 " empty string result (wrote=%d)",
                 total, last, badTag, badLen, wrote ? 1 : 0);
        appendRuntimeLog(line);
    }
    g_eax = 0;
    g_esp = esp + 4u;
}

static bool moh_26c660_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_26C660_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[26C660] entry hook skipped"
                         " (RECOMP_26C660_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "26C660", "sub_0026C660",
        (uintptr_t)&moh_26c660_entry_hook);
    if (!real) return false;
    g_26c660_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 61: entry guard for sub_001B9FC5 (game-heap free-list
 * insert).
 *
 * WHY (15:19 log, build 60, 388 lines, NO crash): the round-60
 * concat guard did not need to trip -- its one entry logged
 * total=6 last=8 sumLen=36 (ok) -- and icall passed the old
 * freeze (14117 -> 14456 -> 14630), the 1D2AA0 null-head cut
 * fired, then the game froze at icall 14630 from t=+132 s to
 * the last heartbeat t=+365 s, game_frames=3, no
 * [LONGJMP]/KeBugCheck/D3D sync -- luaD_throw still not
 * reached. The sampler puts the render thread inside
 * sub_001B9FC5's address-ordered insert walk (caller
 * sub_001BA030+0x19B8, the game free()), heartbeat registers
 * frozen at eax=0xC1C89B24 ecx=0x756C6188 edx=0xFFFFFFFF.
 * The round-31 heartbeat repair declined: "[1B9FC5] bin 0
 * head unreadable (block 0x756C6188, mid 0xC1C89B24) -- no
 * trace". The block being inserted is itself garbage
 * (0x756C6188 is the ASCII bytes "halu"), so the walk
 * follows +0x10/+0x14 links through mapped garbage forever
 * -- 1B9FC5 has no null test -- and the repair, which keys
 * off the block, cannot even name the bin. Whether free()
 * was handed a garbage pointer or coalescing adopted a
 * garbage neighbour (ebx=MEM32(ebx+0xC)), the insert is the
 * choke point: every free() passes through it exactly once.
 *
 * THE GUARD: at entry eax=head, ecx=block (register args, no
 * stack args; the function returns with esp+=4). Validate
 * before the walk: head must be one of the 64 bin heads in
 * the table at 0x5247F8 (free() loads it from there); block
 * must lie in the game-heap arena, the 64 MiB physical alias
 * [0x80000000, 0x84000000) where every observed block lives
 * (0x81000010 sentinel region, 0x838xxxxx, 0x839xxxxx); and
 * the sentinel's first/last (MEM32(head+0x20),
 * MEM32(head+0x24)) must each be the sentinel itself
 * (head+0x10) or an arena address -- anything else cannot
 * walk safely and the tail writes (MEM32(edi+0x10)=ecx,
 * MEM32(esi+0x14)=ecx) would be wild. On violation, skip the
 * insert and return esp+4: the block leaks instead of
 * spinning, and free() still runs its callback check and
 * unlock, so no lock is leaked. Cycles in an otherwise sane
 * list stay with the proven round-31/32/36 heartbeat repair
 * (RECOMP_1B9FC5_REPAIR). Gated on RECOMP_1B9FC5_GUARD
 * (default 1); =0 skips the install. */
static void (*g_1b9fc5_real_fn)(void) = nullptr;
static unsigned g_1b9fc5_calls_logged = 0;
static unsigned g_1b9fc5_skips_logged = 0;

static bool moh_1b9fc5_arena_addr(uint32_t va)
{
    return va >= 0x80000000u && va < 0x84000000u;
}

extern "C" void moh_1b9fc5_entry_hook(void)
{
    const uint32_t head = g_eax;
    const uint32_t block = g_ecx;
    bool headOk = false;
    if (head != 0) {
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t entry = 0;
            if (heapMem32(0x5247F8u + i * 4u, &entry) &&
                entry == head) {
                headOk = true;
                break;
            }
        }
    }
    uint32_t first = 0, last = 0;
    const bool linksOk = headOk &&
        heapMem32(head + 0x20u, &first) &&
        heapMem32(head + 0x24u, &last) &&
        (first == head + 0x10u || moh_1b9fc5_arena_addr(first)) &&
        (last == head + 0x10u || moh_1b9fc5_arena_addr(last));
    const bool bad = !headOk || !moh_1b9fc5_arena_addr(block) ||
                     !linksOk;
    if (g_1b9fc5_calls_logged < 4) {
        ++g_1b9fc5_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[1B9FC5] entry hook call #%u head=0x%08X"
                 " block=0x%08X first=0x%08X last=0x%08X (%s)",
                 g_1b9fc5_calls_logged, head, block, first, last,
                 bad ? "bad" : "ok");
        appendRuntimeLog(line);
    }
    if (!bad) {
        if (g_1b9fc5_real_fn) g_1b9fc5_real_fn();
        return;
    }
    if (g_1b9fc5_skips_logged < 8) {
        ++g_1b9fc5_skips_logged;
        char line[320];
        snprintf(line, sizeof(line),
                 "[1B9FC5] insert guard: head=0x%08X (in table=%d)"
                 " block=0x%08X first=0x%08X last=0x%08X"
                 " -- skipping insert, block leaked",
                 head, headOk ? 1 : 0, block, first, last);
        appendRuntimeLog(line);
    }
    g_eax = 0;
    g_esp += 4u;
}

static bool moh_1b9fc5_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_1B9FC5_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[1B9FC5] entry hook skipped"
                         " (RECOMP_1B9FC5_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "1B9FC5", "sub_001B9FC5",
        (uintptr_t)&moh_1b9fc5_entry_hook);
    if (!real) return false;
    g_1b9fc5_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 62: entry guard for sub_0026E380 (luaS_newlstr, the Lua
 * string-table lookup).
 *
 * WHY (16:21 log, build 61, 420 lines, NO crash): the round-61
 * insert guard fired 5x, the round-60 concat guard 2x, and the
 * round-58 sole-slot trust fired for the first time -- the game
 * resumed after luaD_throw, icall 14941 -- then froze inside
 * sub_0026E380 (caller sub_0026DDE0+0xC20) looking up
 * "attempt to " (len 11), eax=0x00F9007E ecx=2 (bucket)
 * edx=0x5183C1C2 (hash), frozen t=+82 s..+334 s. The heartbeat
 * chain repair fired once (~t=+88 s): 1-node self-loop at
 * 0x00F9007E, bucket-2 slot 0x00F94D08 zeroed, register cursor
 * cut -- and never freed the walk, though by code the gate
 * stays open every frozen beat (sampleFunc stays
 * sub_0026DDE0, frozenSamples only grows: the [DEADLOCK?]
 * count climbs 6..240 s) and *g_hb_eax = 0 repeats every beat.
 * The cut is a race: the generated walk (recomp_0016.c
 * loc_0026E3E5) is `eax = MEM32(eax); cmp eax,0; jne` with
 * eax = g_eax (TLS), so the heartbeat's 0 only wins if it
 * lands between the advance store and the compare's reload;
 * a write at any other point is overwritten by the next
 * advance store (MEM32(0x00F9007E) == 0x00F9007E). It won
 * within one beat in the three earlier episodes of the same
 * log ("__gc", "end", "or") and lost ~125 beats in a row
 * here -- the window is a few instructions of an iteration
 * dominated by __emutls_get_address calls (most samples land
 * there), so the register cut cannot be the mechanism of
 * record for a header/garbage back edge.
 *
 * THE GUARD: validate the target bucket's chain at entry,
 * before the walk loads the head -- deterministic, no race,
 * every caller covered. Args at entry (esp = E): L=[E+4],
 * str=[E+8], len=[E+0xC] (prologue: ebx=len, esi=str,
 * table=MEM32(L+0x10), base=MEM32(table), count=MEM32(table+8),
 * head=MEM32(base + ((count-1) & hash)*4)). The hash is
 * replicated exactly from the generated code (step=(len>>5)+1;
 * for i=len; i>=step; i-=step: hash ^= str[i-1] + (hash<<5) +
 * (hash>>2), hash seeded with len) -- verified against the
 * log's edx values: "end"=0x3246B, "or"=0x162B,
 * "__gc"=0x71CC66, "attempt to "=0x5183C1C2. The chain is
 * traced with a 128-node visited set; a cycle, a misaligned
 * node (a TString from the allocator is at least 4-aligned;
 * 0x00F9007E is not), an unreadable link, or a chain longer
 * than 128 (the table holds dozens of names) means the bucket
 * cannot be walked safely, so the slot is zeroed (re-read
 * first, never blind) and the real lookup then sees an empty
 * bucket and inserts a fresh entry. Orphaned entries stay
 * valid memory; a later lookup re-interns. Nothing in the
 * heap header is ever written. Any validation failure of the
 * frame itself (unreadable args/table, non-power-of-two
 * count, len > 64 KiB) passes through untouched -- the guard
 * only ever zeroes a slot it proved corrupt. The heartbeat
 * repair stays as backstop. Gated on RECOMP_26E380_GUARD
 * (default 1); =0 skips the install. */
static void (*g_26e380_real_fn)(void) = nullptr;
static unsigned g_26e380_calls_logged = 0;
static unsigned g_26e380_trips_logged = 0;

extern "C" void moh_26e380_entry_hook(void)
{
    const uint32_t esp = g_esp;
    uint32_t luaState = 0, str = 0, len = 0;
    uint32_t table = 0, base = 0, count = 0;
    bool frameOk = heapMem32(esp + 4u, &luaState) &&
                   heapMem32(esp + 8u, &str) &&
                   heapMem32(esp + 0xCu, &len) &&
                   len <= 0x10000u &&
                   heapMem32(luaState + 0x10u, &table) &&
                   heapMem32(table, &base) && base != 0 &&
                   heapMem32(table + 8u, &count) &&
                   count != 0 && count <= 4096u &&
                   (count & (count - 1u)) == 0;
    uint32_t bucket = 0, head = 0;
    bool bad = false;
    const char* why = "";
    if (frameOk) {
        uint32_t hash = len;
        const uint32_t step = (len >> 5) + 1u;
        for (uint32_t i = len; i >= step; i -= step) {
            uint8_t b = 0;
            if (!heapMem8(str + i - 1u, &b)) {
                frameOk = false;
                break;
            }
            hash ^= (uint32_t)b + (hash << 5) + (hash >> 2);
            if (i < step + step)
                break;
        }
        if (frameOk) {
            bucket = (count - 1u) & hash;
            if (!heapMem32(base + bucket * 4u, &head))
                frameOk = false;
        }
    }
    if (frameOk && head != 0) {
        uint32_t visited[128];
        uint32_t nvis = 0;
        uint32_t cur = head;
        while (cur != 0) {
            if ((cur & 3u) != 0) {
                bad = true;
                why = "misaligned node";
                break;
            }
            bool repeat = false;
            for (uint32_t i = 0; i < nvis; ++i)
                if (visited[i] == cur)
                    repeat = true;
            if (repeat) {
                bad = true;
                why = "chain cycle";
                break;
            }
            if (nvis >= 128u) {
                bad = true;
                why = "chain exceeds 128 nodes";
                break;
            }
            visited[nvis++] = cur;
            uint32_t next = 0;
            if (!heapMem32(cur, &next)) {
                bad = true;
                why = "unreadable link";
                break;
            }
            cur = next;
        }
    }
    if (g_26e380_calls_logged < 4) {
        ++g_26e380_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[26E380] entry hook call #%u len=%u bucket=%u"
                 " head=0x%08X (%s)",
                 g_26e380_calls_logged, len, bucket, head,
                 !frameOk ? "frame unreadable, pass"
                          : (bad ? "bad" : "ok"));
        appendRuntimeLog(line);
    }
    if (bad) {
        uint32_t slotNow = 0;
        const bool zeroed =
            heapMem32(base + bucket * 4u, &slotNow) &&
            slotNow == head &&
            heapMem32Write(base + bucket * 4u, 0);
        if (g_26e380_trips_logged < 8) {
            ++g_26e380_trips_logged;
            char line[320];
            snprintf(line, sizeof(line),
                     "[26E380] entry guard: bucket %u slot"
                     " 0x%08X head 0x%08X len %u -- %s, slot %s"
                     " (lookup will insert)",
                     bucket, base + bucket * 4u, head, len, why,
                     zeroed ? "zeroed" : "NOT zeroed (changed)");
            appendRuntimeLog(line);
        }
    }
    if (g_26e380_real_fn) g_26e380_real_fn();
}

static bool moh_26e380_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_26E380_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[26E380] entry hook skipped"
                         " (RECOMP_26E380_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "26E380", "sub_0026E380",
        (uintptr_t)&moh_26e380_entry_hook);
    if (!real) return false;
    g_26e380_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

static int heapRead32Adapter(uint32_t va, uint32_t* out, void* ctx)
{
    (void)ctx;
    return heapMem32(va, out) ? 1 : 0;
}

/* Round 23: write adapter for moh_heap_repair_bin0 -- the same
 * mapped-range check as heapMem32Write, so a bad address fails
 * instead of faulting the heartbeat thread. */
static int heapWrite32Adapter(uint32_t va, uint32_t value, void* ctx)
{
    (void)ctx;
    return heapMem32Write(va, value) ? 1 : 0;
}

/* Round 63: entry guard for sub_0026E240 (luaS_resize, the Lua
 * string-table grow/rehash).
 *
 * WHY (16:48 log, build 62, 405 lines, NO crash): the round-62
 * lookup entry guard fired 8x (bucket-6 chain cycle, then the
 * misaligned 0x00F9007E head in buckets 23/20/11/24/17), but
 * this session then stalled EARLIER than the last one, inside
 * the rehash itself: icall frozen at 14016 from t~+35 s to
 * +408 s, sampler in sub_0026E240 (caller sub_0026E2E0, the
 * insert), eax alternating 0x00F9006C <-> 0x00F90308 -- a
 * 2-cycle between two heap-HEADER addresses (bucket 6's head
 * was 0x00F9006C, bucket 23's was 0x00F90308). The heartbeat
 * rehash repair zeroed 8 old bucket slots but its cursor cut
 * DECLINED and latched: both cursor values are 4-aligned and
 * >= the heap base, so `garb` is false and neither memory-cut
 * branch applies (round 59 only widened it to MISALIGNED
 * self-loops), and the register-cut fallback still requires
 * MEM32(8)==0. The inner loop (loc_0026E290: next=MEM32(eax);
 * MEM32(eax)=newHead; MEM32(newBucket)=eax; eax=next) then
 * walks the 2-cycle forever -- next is never 0.
 *
 * THE GUARD: same deterministic pattern as rounds 60-62 --
 * validate every old bucket chain at grow entry, before the
 * rehash walks it. Args at entry (esp = E): L=[E+4],
 * newCount=[E+8] (prologue: edi=L, table=MEM32(L+0x10)=ebx,
 * oldBase=MEM32(table), oldCount=MEM32(table+8)). Each chain
 * is traced with a 128-node visited set; a cycle, a misaligned
 * node, a heap-header node (when the heap base resolves from
 * the blocked CS), an unreadable link, or a chain longer than
 * 128 means the rehash cannot walk that bucket safely, so the
 * slot is zeroed (re-read first, never blind) and the rehash
 * skips it -- the old array is discarded after the grow, so
 * zeroing an old slot orphans only entries a later lookup
 * re-interns. Frame validation failure (unreadable args/table,
 * non-power-of-two counts) passes through untouched. The
 * heartbeat rehash repair stays as backstop. Gated on
 * RECOMP_26E240_GUARD (default 1); =0 skips the install.
 *
 * Round 67: that pass-through was the hole. In the 18:42 log
 * (build 66) the round-66 free guard fired and repaired 11 bad
 * bin heads, but execution then reached luaS_resize with a
 * garbage frame -- call #3 oldCount=0 newCount=0, call #4
 * oldCount=196857 newCount=393714, both logged "frame
 * unreadable, pass" -- and the real rehash spun forever walking
 * garbage chains (icall frozen 14053, sampler in sub_0026E240,
 * eax cycling ASCII values). A resize whose frame is
 * implausible (unreadable args/table, non-power-of-two or
 * absurd counts, oldCount without an old array) cannot be a
 * real grow, so the guard now SKIPS it (eax=0, esp+4, the
 * rounds 60/61 skip pattern) instead of passing it through.
 * A plausible grow above the scan caps still passes through
 * unscanned, heartbeat repair as backstop. */
static void (*g_26e240_real_fn)(void) = nullptr;
static unsigned g_26e240_calls_logged = 0;
static unsigned g_26e240_trips_logged = 0;

extern "C" void moh_26e240_entry_hook(void)
{
    const uint32_t esp = g_esp;
    uint32_t luaState = 0, newCount = 0;
    uint32_t table = 0, oldBase = 0, oldCount = 0;
    const bool readable = heapMem32(esp + 4u, &luaState) &&
                          heapMem32(esp + 8u, &newCount) &&
                          heapMem32(luaState + 0x10u, &table) &&
                          heapMem32(table, &oldBase) &&
                          heapMem32(table + 8u, &oldCount);
    /* Round 67: an implausible frame is not a real grow -- skip
     * the resize instead of passing it to a rehash that spins
     * on garbage chains. Plausible-but-huge still passes. */
    const bool plausible = readable &&
                           oldCount <= (1u << 20) &&
                           (oldCount & (oldCount - 1u)) == 0 &&
                           newCount != 0 && newCount <= (1u << 20) &&
                           (newCount & (newCount - 1u)) == 0 &&
                           !(oldCount != 0 && oldBase == 0);
    if (!plausible) {
        static unsigned skipsLogged = 0;
        if (skipsLogged < 8) {
            ++skipsLogged;
            char line[256];
            snprintf(line, sizeof(line),
                     "[26E240] resize guard: implausible frame"
                     " L=0x%08X table=0x%08X oldCount=%u"
                     " newCount=%u -- skipping resize",
                     luaState, table, oldCount, newCount);
            appendRuntimeLog(line);
        }
        g_eax = 0;
        g_esp = esp + 4u;
        return;
    }
    bool frameOk = oldCount <= 4096u && newCount <= 8192u;
    unsigned zeroedCount = 0;
    if (frameOk && oldBase != 0 && oldCount != 0) {
        const uint32_t heapBase = g_moh_blocked_cs_va
            ? moh_heap_resolve_base(heapRead32Adapter, nullptr,
                                    g_moh_blocked_cs_va)
            : 0;
        for (uint32_t i = 0; i < oldCount; ++i) {
            uint32_t head = 0;
            if (!heapMem32(oldBase + i * 4u, &head) || head == 0)
                continue;
            uint32_t visited[128];
            uint32_t nvis = 0;
            uint32_t cur = head;
            const char* why = nullptr;
            while (cur != 0) {
                if ((cur & 3u) != 0) {
                    why = "misaligned node";
                    break;
                }
                if (heapBase != 0 && cur >= heapBase &&
                    cur < heapBase + 0x580u) {
                    why = "heap-header node";
                    break;
                }
                bool repeat = false;
                for (uint32_t j = 0; j < nvis; ++j)
                    if (visited[j] == cur)
                        repeat = true;
                if (repeat) {
                    why = "chain cycle";
                    break;
                }
                if (nvis >= 128u) {
                    why = "chain exceeds 128 nodes";
                    break;
                }
                visited[nvis++] = cur;
                uint32_t next = 0;
                if (!heapMem32(cur, &next)) {
                    why = "unreadable link";
                    break;
                }
                cur = next;
            }
            if (why) {
                uint32_t slotNow = 0;
                const bool zeroed =
                    heapMem32(oldBase + i * 4u, &slotNow) &&
                    slotNow == head &&
                    heapMem32Write(oldBase + i * 4u, 0);
                if (zeroed)
                    ++zeroedCount;
                if (g_26e240_trips_logged < 8) {
                    ++g_26e240_trips_logged;
                    char line[320];
                    snprintf(line, sizeof(line),
                             "[26E240] entry guard: bucket %u slot"
                             " 0x%08X head 0x%08X -- %s, slot %s"
                             " (rehash will skip)",
                             i, oldBase + i * 4u, head, why,
                             zeroed ? "zeroed"
                                    : "NOT zeroed (changed)");
                    appendRuntimeLog(line);
                }
            }
        }
    }
    if (g_26e240_calls_logged < 4) {
        ++g_26e240_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[26E240] entry hook call #%u oldCount=%u"
                 " newCount=%u zeroed=%u (%s)",
                 g_26e240_calls_logged, oldCount, newCount,
                 zeroedCount,
                 frameOk ? "ok" : "above scan caps, pass");
        appendRuntimeLog(line);
    }
    if (g_26e240_real_fn) g_26e240_real_fn();
}

static bool moh_26e240_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_26E240_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[26E240] entry hook skipped"
                         " (RECOMP_26E240_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "26E240", "sub_0026E240",
        (uintptr_t)&moh_26e240_entry_hook);
    if (!real) return false;
    g_26e240_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 66: entry guard for sub_001F25F7 (the CRT heap free /
 * free-block insert, RtlFreeHeap family).
 *
 * WHY (18:21 log, build 65, 464 lines, NO crash): the round-65
 * errorJmp repair WORKED -- "[26A530] luaD_throw call #1 ...
 * (errorJmp repaired from live pcall slot)", longjmp restored
 * setjmp-time regs, NO panic/abort, NO KeBugCheck. But the main
 * thread then parked in the CRT heap free path: icall frozen at
 * 14058 from t~+36 s to +632 s, game_frames=3, sampler frameLR
 * in sub_001F25F7 (59 samples), heartbeat ecx=0x00F90180 (the
 * bin-0 head), thread holding the heap CS. The auditor proves
 * why: bin-0 head flink=0x00F900A6 (misaligned, blink=
 * 0x00F94CDC, header 0) and +12 more corrupt bins -- the
 * address-ordered bin-0 insert walk (loc_001F285E: esi=
 * MEM32(esi) until esi==ecx=head or size fits) follows the
 * corrupt links forever. The heartbeat heap repair never fired
 * here: its gate only accepts the sampler naming the allocator
 * sub_001F2CC5 or the malloc wrappers, and this spin is in the
 * FREE path. The early repair (t~+24 s, 22 fixes/11 bins) ran
 * before this corruption landed.
 *
 * THE GUARD: same deterministic pattern as rounds 60-63 --
 * validate before the walk, at free entry. Args at entry
 * (esp=E): heap=[E+4] (prologue ebx=MEM32(ebp+8), lock slot at
 * heap+0x580). Cheap scan of the 128 bin-head flinks
 * (heap+0x180+8*i): a head whose flink is neither itself nor
 * an aligned readable node means the insert walk cannot be
 * trusted, so run the proven bin repairs (rounds 23/24:
 * moh_heap_repair_bin0 + moh_heap_repair_all_bins) BEFORE the
 * real free walks anything. Clean heads cost 128 guest reads
 * and no writes. The heartbeat repair gate is also widened to
 * the free-path sampler names as backstop. Gated on
 * RECOMP_1F25F7_GUARD (default 1); =0 skips the install. */
static void (*g_1f25f7_real_fn)(void) = nullptr;
static unsigned g_1f25f7_calls_logged = 0;
static unsigned g_1f25f7_trips_logged = 0;

extern "C" void moh_1f25f7_entry_hook(void)
{
    const uint32_t esp = g_esp;
    uint32_t heap = 0, lockSlot = 0;
    const bool frameOk = heapMem32(esp + 4u, &heap) &&
                         (heap & 0xFFFu) == 0 && heap != 0 &&
                         heapMem32(heap + 0x580u, &lockSlot) &&
                         lockSlot >= heap &&
                         lockSlot < heap + 0x10000u;
    unsigned badHeads = 0;
    if (frameOk) {
        for (uint32_t i = 0; i < 128u; ++i) {
            const uint32_t head = heap + 0x180u + i * 8u;
            uint32_t flink = 0;
            if (!heapMem32(head, &flink)) {
                ++badHeads;
                continue;
            }
            if (flink == head)
                continue;
            uint32_t probe = 0;
            if ((flink & 3u) != 0 || flink < heap + 0x580u ||
                !heapMem32(flink, &probe))
                ++badHeads;
        }
        if (badHeads != 0) {
            const uint32_t mapped =
                (uint32_t)xbox_GetMappedSize();
            char repair[1024];
            (void)moh_heap_repair_bin0(heapRead32Adapter,
                                       heapWrite32Adapter,
                                       nullptr, heap, mapped,
                                       repair, sizeof(repair));
            char repairRest[1024];
            const int restFixes = moh_heap_repair_all_bins(
                heapRead32Adapter, heapWrite32Adapter, nullptr,
                heap, mapped, repairRest, sizeof(repairRest));
            if (g_1f25f7_trips_logged < 8) {
                ++g_1f25f7_trips_logged;
                char line[1200];
                snprintf(line, sizeof(line),
                         "[1F25F7] entry guard: %u bad bin head(s)"
                         " on heap 0x%08X -- repaired before free"
                         " walk (rest fixes=%d) %s",
                         badHeads, heap, restFixes, repair);
                appendRuntimeLog(line);
                if (restFixes != 0)
                    appendRuntimeLog(repairRest);
            }
        }
    }
    if (g_1f25f7_calls_logged < 4) {
        ++g_1f25f7_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[1F25F7] entry hook call #%u heap=0x%08X"
                 " badHeads=%u (%s)",
                 g_1f25f7_calls_logged, heap, badHeads,
                 frameOk ? "ok" : "frame unreadable, pass");
        appendRuntimeLog(line);
    }
    if (g_1f25f7_real_fn) g_1f25f7_real_fn();
}

static bool moh_1f25f7_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_1F25F7_GUARD");
    if (off && *off == '0') {
        appendRuntimeLog("[1F25F7] entry hook skipped"
                         " (RECOMP_1F25F7_GUARD=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "1F25F7", "sub_001F25F7",
        (uintptr_t)&moh_1f25f7_entry_hook);
    if (!real) return false;
    g_1f25f7_real_fn = reinterpret_cast<void (*)(void)>(real);
    return true;
}

/* Round 64: diagnostic entry hooks for sub_0026A530 (luaD_throw)
 * and sub_002BE46B (the CRT abort/exit wrapper that reaches
 * KeBugCheck(0) through sub_002BE3A7/doexit).
 *
 * WHY (17:19 log, build 63, NO crash): the round-63 rehash guard
 * completed the grow (oldCount=32 newCount=64), the round-58
 * sole-slot trust resumed the pcall after luaD_throw
 * (status=5 sole=1, slot buf 0x00F7F3DC), one more error
 * message formatted cleanly ([26C660] call #4 ok total=6
 * sumLen=36, [26DDE0] call #4) -- then KeBugCheck(0) parked
 * the main thread (caller 0x002BE455, ord 95, stack_ret
 * 0x002BE474). Generated code proves the fatal chain:
 * sub_0026A530 with L->errorJmp == NULL (or a refused longjmp)
 * falls to loc_0026A550 (panic callback) and calls
 * sub_002BE46B, which calls sub_002BE3A7 (doexit) with (0,0);
 * doexit with [ebp+0xC] == 0 indirect-calls the kernel thunk
 * at 0x2FE798 with 0 -- ordinal 95, KeBugCheck(0), return
 * address 0x002BE455, exactly the heartbeat caller. No second
 * [LONGJMP] line precedes the halt, so the second throw (if
 * any) never reached recomp_guest_longjmp: errorJmp was NULL
 * on that path, or sub_002BE46B was reached from one of its
 * three non-Lua callers (0x00013B46, 0x0023F5F0, 0x002450E8).
 * The trust line also proves the resumed pcall frame was
 * corrupt ([ebp+8] L = 0xFFFFD8EF, [ebp]/[ebp+4]/[ebp-72] all
 * 0x00F94700); the round-64 frame repair in
 * xbox_memory_layout.c rewrites those cells from the
 * arming-time snapshot. These hooks are the decisive
 * diagnostic if the halt recurs: every luaD_throw logs L,
 * L->errorJmp, status and the guest return address, and every
 * sub_002BE46B entry logs its guest return address
 * (0x0026A561 = luaD_throw panic; anything else names the
 * abort caller). Diagnostic only; guest state untouched.
 * Gated on RECOMP_26A530_HOOK (default 1); =0 skips both
 * installs. JUMP_SLOTs for both symbols confirmed in the
 * local build19 .so. */
static void (*g_26a530_real_fn)(void) = nullptr;
static unsigned g_26a530_calls_logged = 0;

/* Round 65: errorJmp repair. The 17:38 log (build 64) proves
 * L->errorJmp is already NULL at the first luaD_throw while
 * the sole pcall slot is still armed, so the throw panics
 * into doexit; the atexit chain throws again, the round-58
 * trust longjmps out of the exit path, and the next throw
 * panics into KeBugCheck(0). The round-64 frame repair fired
 * as designed but cannot help a throw that never reaches the
 * pcall. If a live pcall frame for this exact L is still on
 * the stack (recomp_longjmp_live_pcall_errorjmp in
 * xbox_memory_layout.c), restore L->errorJmp = buf-4 before
 * the real luaD_throw runs, so it longjmps to the pcall and
 * the caller sees the error status. A genuinely unprotected
 * throw (no live pcall, or pcall already returned) is left
 * alone and still panics. Gated on RECOMP_26A530_REPAIR
 * (default 1); =0 restores the diagnostic-only hook. */
extern "C" uint32_t recomp_longjmp_live_pcall_errorjmp(
    uint32_t lua_state, uint32_t cur_esp);
extern "C" uint32_t recomp_longjmp_any_live_pcall(
    uint32_t cur_esp, uint32_t* out_lua_state);

extern "C" void moh_26a530_entry_hook(void)
{
    const uint32_t esp = g_esp;
    uint32_t ret = 0, luaState = 0, status = 0, errorJmp = 0;
    heapMem32(esp, &ret);
    heapMem32(esp + 4u, &luaState);
    heapMem32(esp + 8u, &status);
    if (luaState)
        heapMem32(luaState + 0x50u, &errorJmp);
    bool repaired = false;
    bool repairedL = false;
    if (errorJmp == 0) {
        const char* off = getenv("RECOMP_26A530_REPAIR");
        if (!off || *off != '0') {
            const uint32_t live = luaState
                ? recomp_longjmp_live_pcall_errorjmp(luaState, esp)
                : 0;
            if (live && heapMem32Write(luaState + 0x50u, live)) {
                errorJmp = live;
                repaired = true;
            } else {
                /* Round 68: garbage L. The 22:30 log (build
                 * 67) shows throw #2 with L=0x00F94820 and
                 * throw #3 (atexit) with L=0x0034B2A8, both
                 * errorJmp NULL, panicking into KeBugCheck(0)
                 * while the real pcall slot was still live.
                 * Rewrite the L argument on the guest stack
                 * to the live slot's snapshot L and restore
                 * its errorJmp, so the throw longjmps to the
                 * pcall instead of panicking. Same switch. */
                uint32_t liveL = 0;
                const uint32_t anyLive =
                    recomp_longjmp_any_live_pcall(esp, &liveL);
                if (anyLive && liveL &&
                    heapMem32Write(esp + 4u, liveL) &&
                    heapMem32Write(liveL + 0x50u, anyLive)) {
                    luaState = liveL;
                    errorJmp = anyLive;
                    repaired = true;
                    repairedL = true;
                }
            }
        }
    }
    if (g_26a530_calls_logged < 16) {
        ++g_26a530_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[26A530] luaD_throw call #%u L=0x%08X"
                 " errorJmp=0x%08X status=%u ret=0x%08X%s",
                 g_26a530_calls_logged, luaState, errorJmp,
                 status, ret,
                 repairedL
                     ? " (L+errorJmp repaired from live pcall slot)"
                     : repaired
                     ? " (errorJmp repaired from live pcall slot)"
                     : errorJmp == 0
                           ? " (PANIC PATH: no errorJmp)" : "");
        appendRuntimeLog(line);
    }
    if (g_26a530_real_fn) g_26a530_real_fn();
}

static void (*g_2be46b_real_fn)(void) = nullptr;
static unsigned g_2be46b_calls_logged = 0;

extern "C" void moh_2be46b_entry_hook(void)
{
    const uint32_t esp = g_esp;
    uint32_t ret = 0, arg = 0;
    heapMem32(esp, &ret);
    heapMem32(esp + 4u, &arg);
    if (g_2be46b_calls_logged < 16) {
        ++g_2be46b_calls_logged;
        char line[256];
        snprintf(line, sizeof(line),
                 "[2BE46B] abort/exit call #%u ret=0x%08X"
                 " arg=%u%s",
                 g_2be46b_calls_logged, ret, arg,
                 ret == 0x0026A561u
                     ? " (luaD_throw panic path)" : "");
        appendRuntimeLog(line);
    }
    if (g_2be46b_real_fn) g_2be46b_real_fn();
}

static bool moh_26a530_hook_install(void)
{
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const char* off = getenv("RECOMP_26A530_HOOK");
    if (off && *off == '0') {
        appendRuntimeLog("[26A530] entry hooks skipped"
                         " (RECOMP_26A530_HOOK=0)");
        return false;
    }
    void* real = moh_install_got_hook(
        "26A530", "sub_0026A530",
        (uintptr_t)&moh_26a530_entry_hook);
    if (real)
        g_26a530_real_fn = reinterpret_cast<void (*)(void)>(real);
    void* real2 = moh_install_got_hook(
        "2BE46B", "sub_002BE46B",
        (uintptr_t)&moh_2be46b_entry_hook);
    if (real2)
        g_2be46b_real_fn = reinterpret_cast<void (*)(void)>(real2);
    return real != nullptr;
}

/* Heartbeat while entry() runs: every 2 s one line with the stage, the
 * frame counters and the guest registers sampled through the captured TLS
 * pointers, plus the indirect-call ring. A stuck boot now shows exactly
 * how far it got (runtime_stage), for how long (t=+Ns), and whether the
 * guest PC/ESP is moving between samples. Started just before entry(),
 * stopped just after it returns. */
void heartbeatThreadMain() {
    /* Consecutive samples with no guest progress (same last icall, same
     * blocked call, same CS, same icall count). Three samples = 6 s
     * frozen. Round 26: the count is part of the signature. Before,
     * only the last icall ADDRESS was compared -- and a thread that
     * advances 48 icalls through a stretch whose last recorded icall
     * target stays 0 (the 22:07 log: last_icall=0x00000000 before AND
     * after the round-25 cut) never reset frozenSamples, so every
     * once-per-episode gate (chain repair, heap repair, BF900/57D0
     * diagnostics) stayed latched after its first fire and could never
     * re-arm for the next freeze. */
    uint32_t frozenSamples = 0;
    uint32_t lastSeenIcall = 0;
    uint32_t lastSeenCaller = 0;
    uint32_t lastSeenCs = 0;
    uint64_t lastSeenIcallCount = 0;
    /* Round 27: the last heap base validated by the lock-slot
     * invariant (see the heap block below). g_moh_blocked_cs_va
     * tracks whichever thread last blocked, not the render thread,
     * so a worker's wait on a game CS can make the fresh resolve
     * return 0 even though the heap never moved (0x00F81000 all
     * run); the heap block falls back to this, and the hoisted
     * 26E380 repair uses it to recognise a heap-header node. */
    static uint32_t lastKnownHeapBase = 0;
    /* Round 13: name of the guest function the PC sampler last resolved
     * the render thread to be spinning in (frameLR first, x30 fallback),
     * written by logSample below. The heartbeat uses it as ground truth
     * for WHERE the thread is -- the stale blocked_caller/alloc_* fields
     * are no longer trusted for that (09:38 log: blocked_caller still
     * named the allocator while the thread was spinning in
     * sub_001C57D0). Empty until the first sample lands. */
    char sampleFunc[64] = {0};
    /* Round 23: the function the PC itself resolves to. sampleFunc
     * above is the CALLER (frameLR), so the alloc gate and the
     * frozen-beat gates never saw the function the PC is actually in
     * -- the 17:40 log's samples name sub_002BED7C (the allocator's
     * caller) while every PC is inside sub_001F2CC5, which is why no
     * alloc_* field was ever published while frozen in the
     * allocator. Set by logSample from dladdr(pc); empty until the
     * first sample lands. */
    char samplePcFunc[64] = {0};
    /* Round 13: whether the container list walk below has logged its
     * first snapshot. */
    bool reported57d0 = false;
    /* Round 14: whether the in-flight loop-2 frame scan below has
     * logged its first snapshot for this freeze. */
    bool reported57d0Inflight = false;
    /* Round 17: the round 15 liveness-pending state is gone (the
     * exit-write below needs no liveness gate -- it writes exit
     * values to a frame's own slots, which is safe on a live frame
     * and a no-op on dead stack). inflightCapped now only guards
     * the loop-1 bound cap; inflightExitLogged guards the
     * exit-write's log line (the WRITE itself repeats every frozen
     * beat while the sampler names 57D0/5360, so a write clobbered
     * by the render thread's own counter write-back is retried --
     * see the race note at the exit-write). */
    bool inflightNoFrameLogged = false;
    bool inflightCapped = false;
    bool inflightExitLogged = false;
    /* Round 19: same once-per-freeze log guards for the sub_000BF900
     * exit-write below (the WRITE itself repeats every frozen beat,
     * like round 17's -- only the log lines are once). */
    bool bf900DiagLogged = false;
    bool bf900ExitLogged = false;
    while (!g_heartbeat_stop.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        if (g_heartbeat_stop.load()) break;
        /* Round 34: publish emulated -1 reads (fault-handler
         * recoveries). The counter only moves when the handler
         * emulates a boundary-spanning load as 0; a rising count
         * with advancing icall_count is the fix working. */
        {
            static int neg1Logged = -1;
            const int n = (int)g_neg1_reads_emulated;
            if (n != neg1Logged) {
                neg1Logged = n;
                if (n > 0) {
                    char nline[128];
                    snprintf(nline, sizeof(nline),
                             "[NEG1] guest -1 read emulated as 0 (%d total)",
                             n);
                    appendRuntimeLog(nline);
                }
            }
        }
        /* Round 55: publish skipped -1 writes (fault-handler
         * recoveries). The counter only moves when the handler
         * skips a boundary-spanning store as a no-op; a rising
         * count with advancing icall_count is the fix working.
         * Note the counter is only published on the next
         * heartbeat beat (2 s): the 17:56 log's crash came
         * <2 s after its (invisible) load emulation, so zero
         * [NEG1] lines in a log does not prove the handler
         * never fired -- only that no beat ran after it did. */
        {
            static int neg1WriteLogged = -1;
            const int n = (int)g_neg1_writes_skipped;
            if (n != neg1WriteLogged) {
                neg1WriteLogged = n;
                if (n > 0) {
                    char nline[128];
                    snprintf(nline, sizeof(nline),
                             "[NEG1] guest -1 write skipped as no-op (%d total)",
                             n);
                    appendRuntimeLog(nline);
                }
            }
        }
        /* Round 52: publish emulated typename-table loads (fault-handler
         * recoveries). The counter only moves when the handler emulates
         * the luaG_typeerror table load with a garbage tag as "unknown";
         * a rising count with advancing icall_count is the fix working. */
        {
            static int typenameLogged = -1;
            const int n = (int)g_typename_reads_emulated;
            if (n != typenameLogged) {
                typenameLogged = n;
                if (n > 0) {
                    char tline[160];
                    snprintf(tline, sizeof(tline),
                             "[TYPENAME] garbage tag 0x%08X emulated as \"unknown\" (%d total)",
                             (unsigned)g_typename_last_tag, n);
                    appendRuntimeLog(tline);
                }
            }
        }
        char line[1024];
        const long long ms = bootElapsedMs();
        const uint32_t esp = g_hb_esp ? *g_hb_esp : 0;
        const uint32_t eax = g_hb_eax ? *g_hb_eax : 0;
        const uint32_t ecx = g_hb_ecx ? *g_hb_ecx : 0;
        const uint32_t edx = g_hb_edx ? *g_hb_edx : 0;
#if defined(MOH_GENERATED_RECOMP_LINKED)
        const uint32_t lastIcall =
            g_icall_trace[(g_icall_trace_idx - 1u) & 15u];
        /* Top 4 return addresses on the render (main) thread's guest
         * stack, from the EBP chain: [EBP] is the saved frame pointer,
         * [EBP+4] the return address. Round 3 read the raw dwords at
         * [ESP], which are locals — the 14:32 log's stack_ret
         * 0xAE39F78F is not a guest code address at all. A chain link
         * is used only if EBP is inside the guest stack and the return
         * address is inside the guest code range; if the chain yields
         * nothing (frame-pointer omission), fall back to scanning the
         * top of the stack for dwords in the code range, as the kernel
         * watchdog's backtrace does. */
        uint32_t stackRet[4] = {0, 0, 0, 0};
        {
            const ptrdiff_t offset = xbox_GetMemoryOffset();
            const uint32_t stackLo = g_xbox_stack_base;
            const uint32_t stackHi = g_xbox_stack_base + g_xbox_stack_size;
            auto mem32 = [&](uint32_t va, uint32_t* out) -> bool {
                if (va < 4 || (size_t)va + 4 > xbox_GetMappedSize())
                    return false;
                memcpy(out, reinterpret_cast<const void*>(
                                static_cast<uintptr_t>(va) + offset),
                       sizeof(*out));
                return true;
            };
            const uint32_t ebp = g_hb_ebp ? *g_hb_ebp : 0;
            uint32_t cur = ebp;
            int found = 0;
            for (int step = 0; step < 8 && found < 4; ++step) {
                uint32_t nextEbp = 0, ret = 0;
                if (cur < stackLo + 8 || cur + 8 > stackHi)
                    break;
                if (!mem32(cur, &nextEbp) || !mem32(cur + 4, &ret))
                    break;
                if (ret >= g_xbox_code_lo && ret < g_xbox_code_hi)
                    stackRet[found++] = ret;
                if (nextEbp <= cur || nextEbp >= stackHi)
                    break;
                cur = nextEbp;
            }
            if (found == 0 && esp != 0) {
                /* Fallback: scan the top 256 stack dwords for code
                 * addresses. Stale values are possible; a value outside
                 * the code range is never reported. */
                for (int i = 0; i < 256 && found < 4; ++i) {
                    uint32_t v = 0;
                    if (!mem32(esp + (uint32_t)i * 4, &v))
                        break;
                    if (v >= g_xbox_code_lo && v < g_xbox_code_hi)
                        stackRet[found++] = v;
                }
            }
        }
        /* Round 12: when frozen with the last kernel call inside the
         * CRT allocator (sub_001F2CC5, 0x001F2CC5-0x001F342D), name the
         * heap the allocator is working on (guest ebx), the requested
         * size ([ebp+0x10]) and the flags ([ebp+0xC], bit 8 = zero the
         * block). The 08:32 log froze after the allocator's Leave with
         * the heap picture changed (bin 26 empty, bins 110-114
         * corrupt), so the next log must say whether it is the same
         * heap (0x00F81090) and what this malloc asked for -- the
         * zero-fill hypothesis stands or falls on alloc_flags bit 8.
         * EBP is trusted only inside the guest stack; anything else
         * leaves the suffix empty.
         * Round 13 CORRECTS round 12: the 09:38 log proved this gate
         * was wrong -- blocked_caller is STALE (it still named
         * 0x001F32CB inside the allocator while the sampler proved
         * the thread had left it and was spinning in sub_001C57D0),
         * so the gate published caller-loop garbage as alloc_heap
         * (alternating 0x839EC6C0/0x00000000). The gate is now the
         * sampler's last resolved function: the fields are published
         * only while a sample actually names sub_001F2CC5. Before the
         * first sample (or with RECOMP_PC_SAMPLE=0) the suffix is
         * omitted -- honest, because the location is unknowable
         * then.
         * Round 23 CORRECTS round 13's gate the same way: sampleFunc
         * is the CALLER (frameLR), so while frozen in the allocator
         * it names sub_002BED7C and the gate never fired -- the
         * 17:40 log has no alloc_* fields even though every sample
         * PC is inside sub_001F2CC5. The gate now also accepts the
         * PC's own function (samplePcFunc). */
        char allocInfo[128] = {0};
        if ((strcmp(sampleFunc, "sub_001F2CC5") == 0 ||
             strcmp(samplePcFunc, "sub_001F2CC5") == 0) &&
            g_hb_ebp && g_hb_ebx) {
            const uint32_t ebp = *g_hb_ebp;
            const uint32_t stackLo = g_xbox_stack_base;
            const uint32_t stackHi = g_xbox_stack_base + g_xbox_stack_size;
            uint32_t allocSize = 0, allocFlags = 0;
            if (ebp >= stackLo + 8 && ebp + 0x14 <= stackHi &&
                heapMem32(ebp + 0x10, &allocSize) &&
                heapMem32(ebp + 0xC, &allocFlags)) {
                snprintf(allocInfo, sizeof(allocInfo),
                         " alloc_heap=0x%08X alloc_size=0x%08X"
                         " alloc_flags=0x%08X",
                         *g_hb_ebx, allocSize, allocFlags);
            }
        }
        /* Every guest thread's last kernel call (kernel_bridge.c), so a
         * worker holding a lock is visible even though the registers
         * above are the render thread's. Round 5: each thread also
         * reports holds= (CSs it owns) and wait= (object it waits on),
         * because the 15:07 log proved the sticky cs= alone cannot name
         * the heap-lock holder. */
        char threadCalls[1024] = {0};
        moh_thread_calls_snapshot(threadCalls, sizeof(threadCalls));
        int csEnters = 0, csLeaves = 0;
        xbox_cs_counts(&csEnters, &csLeaves);
        /* Round 6: live holder from the shadow slot (the same source the
         * [CS] line reads), not the first-contention snapshot in the
         * globals -- the 15:47 log's holder_tid stayed 0 while the [CS]
         * line named thread 1003. Plus the guest-CPU state: a thread
         * that already holds the CS and waits for the CPU looks
         * identical to one blocked in the CS Enter without it. */
        uint32_t liveHolderTid = g_moh_blocked_holder_tid;
        uint32_t liveOwnerSite = g_moh_blocked_owner_site;
        uint32_t liveDepth = g_moh_blocked_depth;
        if (g_moh_blocked_cs_va)
            xbox_cs_blocked_holder(g_moh_blocked_cs_va, &liveHolderTid,
                                   &liveOwnerSite, &liveDepth);
        const int cpuOn = xbox_GuestCpuOn();
        const unsigned long cpuOwner = cpuOn ? xbox_GuestCpuOwner() : 0;
        const int cpuWaiting = cpuOn ? xbox_GuestCpuWaiting() : 0;
        if (g_icall_count > 0 && lastIcall == lastSeenIcall &&
            g_moh_blocked_caller == lastSeenCaller &&
            g_moh_blocked_cs_va == lastSeenCs &&
            g_icall_count == lastSeenIcallCount) {
            ++frozenSamples;
        } else {
            frozenSamples = 0;
            lastSeenIcall = lastIcall;
            lastSeenCaller = g_moh_blocked_caller;
            lastSeenCs = g_moh_blocked_cs_va;
            lastSeenIcallCount = g_icall_count;
            /* Round 21: the [BF900] frozen line is per freeze
             * episode, not per boot -- a new freeze after an
             * unblock must log its own live ebx/arg2 again. */
            bf900DiagLogged = false;
            bf900ExitLogged = false;
        }
        /* Round 22: vblank delivery state -- the runtime's raised
         * count (xbox_VblankCount, 0 while RECOMP_VBLANK is off or
         * no raise ever happened) and the title's own counter at
         * 0x38DC8C, which only game_vblank_callback advances. */
        /* Lote D: presentation counters (fb_present_android.c) --
         * flips=guest FLIP_STALLs, presents=Present calls, shown=frames
         * that reached the screen, present_fail, last draws/fb/pitch and
         * age of the last shown frame. */
        char presentInfo[640] = {0};
        {
            unsigned long long pFlips = 0, pPresents = 0, pShown = 0, pFail = 0;
            unsigned int pDraws = 0, pFb = 0, pPitch = 0;
            unsigned int pPxNz = 0, pPxMax = 0;
            long long pAge = -1;
            uint64_t padReads = 0, padDelivered = 0;
            xbox_FramebufferPresentStats(&pFlips, &pPresents, &pShown, &pFail,
                                         &pDraws, &pFb, &pPitch, &pAge,
                                         &pPxNz, &pPxMax);
            moh_android_pad_stats(&padReads, &padDelivered);
            /* Lote J: sample the DirectSound teardown buffer chain
             * obj=MEM32(0x5239B8), voice=MEM32(obj+0x20), state word
             * MEM16(voice+0x12) -- the word GetStatus spins on
             * (PLAYING while (state&3)==3). -1 when unreadable. */
            uint32_t sndObj = 0, sndVoice = 0, sndDword = 0;
            long sndState = -1;
            if (heapMem32(0x5239B8u, &sndObj) && sndObj &&
                heapMem32(sndObj + 0x04u, &sndVoice) && sndVoice &&
                heapMem32(sndVoice + 0x10u, &sndDword))
                sndState = (long)((sndDword >> 16) & 0xFFFFu);
            long idx3Armed=0, idx3Arms=0, idx3Posts=0, listPosts=0,
                 retirePres=0, retireClr=0;
            mcpx_apu_idx3_heartbeat(&idx3Armed, &idx3Arms, &idx3Posts,
                                    &listPosts, &retirePres, &retireClr);
            snprintf(presentInfo, sizeof(presentInfo),
                     " flips=%llu presents=%llu shown=%llu present_fail=%llu"
                     " last_draws=%u fb=0x%08X pitch=%u present_age_ms=%lld"
                     " px_nonzero=%u px_max=0x%06X"
                     " pad_reads=%llu pad_delivered=%llu"
                     " au_underruns=%u au_queued=%d au_loop_notify=%ld"
                     " snd_obj=0x%08X snd_voice=0x%08X snd_state=0x%04lX"
                     " idx3_armed=%ld idx3_arms=%ld idx3_posts=%ld"
                     " list_posts=%ld retire=%ld/%ld idx3_gate_blocked=%ld"
                     " idx3_spin_enters=%ld idx3_hot_windows=%ld"
                     " idx3_accum=%ld",
                     pFlips, pPresents, pShown, pFail, pDraws, pFb, pPitch,
                     pAge, pPxNz, pPxMax,
                     (unsigned long long)padReads,
                     (unsigned long long)padDelivered,
                     xa2_underruns(), xa2_queued_samples(),
                     (long)g_apu_loop_notify_fired,
                     sndObj, sndVoice, (unsigned long)sndState,
                     idx3Armed, idx3Arms, idx3Posts, listPosts,
                     retirePres, retireClr, (long)g_moh_idx3_gate_blocked,
                     (long)g_moh_idx3_spin_enters,
                     (long)g_moh_idx3_hot_windows,
                     (long)g_moh_idx3_accum);
        }
        const uint32_t vblankCount = xbox_VblankCount();
        uint32_t gameVb = 0;
        (void)heapMem32(0x38DC8Cu, &gameVb);
        snprintf(line, sizeof(line),
                 "Heartbeat: t=+%lld.%03llds runtime_stage=%d render_frames=%llu"
                 " game_frames=%llu vblank=%u game_vb=%u esp=0x%08X eax=0x%08X ecx=0x%08X edx=0x%08X"
                 " icall_count=%llu last_icall=0x%08X"
                 " blocked_caller=0x%08X blocked_cs=0x%08X blocked_ord=%u blocked_slot=%u"
                 " holder_tid=%u waiter_tid=%u owner_site=0x%08X depth=%u"
                 " cs_enters=%d cs_leaves=%d"
                 " cpu_owner=%lu cpu_waiting=%d"
                 " stack_ret=0x%08X,0x%08X,0x%08X,0x%08X"
                 " icall_ring=0x%08X,0x%08X,0x%08X,0x%08X%s%s",
                 ms / 1000, ms % 1000, g_runtime_stage.load(),
                 g_frames.load(), g_game_frames.load(), vblankCount, gameVb, esp, eax, ecx, edx,
                 (unsigned long long)g_icall_count, lastIcall,
                 g_moh_blocked_caller, g_moh_blocked_cs_va,
                 g_moh_blocked_ordinal, g_moh_blocked_slot,
                 liveHolderTid, g_moh_blocked_waiter_tid,
                 liveOwnerSite,
                 liveDepth,
                 csEnters, csLeaves,
                 cpuOwner, cpuWaiting,
                 stackRet[0], stackRet[1], stackRet[2], stackRet[3],
                 g_icall_trace[(g_icall_trace_idx - 1u) & 15u],
                 g_icall_trace[(g_icall_trace_idx - 2u) & 15u],
                 g_icall_trace[(g_icall_trace_idx - 3u) & 15u],
                 g_icall_trace[(g_icall_trace_idx - 4u) & 15u],
                 allocInfo, presentInfo);
        /* Round 7: rate-limit identical heartbeats while frozen. The
         * 16:20 shared log was 48 KiB of identical 2 s heartbeats and
         * the early lines (init, [WAIT] caps, [CS] RE-ENTRY) were cut
         * off -- the evidence the next round needs was lost to the
         * heartbeat's own volume. While frozen, print the full
         * heartbeat only for the first 3 samples and then every 10 s
         * (frozenSamples % 5 == 0); the [DEADLOCK?] line above and the
         * [SAMPLE]/[HEAP] lines below are never throttled, so no
         * diagnostic evidence is lost -- only the repeated identical
         * line is. While making progress, every sample still prints. */
        const bool printHeartbeat = (frozenSamples == 0 ||
                                     frozenSamples <= 3 ||
                                     frozenSamples % 5 == 0);
        if (printHeartbeat) appendRuntimeLog(line);
        if (printHeartbeat && threadCalls[0]) {
            char threads[1100];
            snprintf(threads, sizeof(threads), "Threads: %s", threadCalls);
            appendRuntimeLog(threads);
        }
        if (frozenSamples == 3 ||
            (frozenSamples > 3 && frozenSamples % 10 == 0)) {
            /* Round 5: never print "held by host thread 0" again. A 0
             * holder id means the owner record is empty (the 15:07 log:
             * a spurious Leave cleared it while the pthread unlock
             * failed), not that thread 0 holds the lock -- say so. */
            char holder[192];
            if (liveHolderTid)
                snprintf(holder, sizeof(holder),
                         "thread %u (took it at guest 0x%08X, depth %u)",
                         liveHolderTid,
                         liveOwnerSite, liveDepth);
            else
                snprintf(holder, sizeof(holder),
                         "unknown thread (owner record empty -- see [CS]"
                         " UNBALANCED LEAVE / Threads: holds=)");
            char dead[1024];
            snprintf(dead, sizeof(dead),
                     "[DEADLOCK?] no guest progress for %us: last_icall=0x%08X"
                     " blocked_caller=0x%08X blocked_cs=0x%08X (ordinal %u slot %u)"
                     " held by %s cs_enters=%d cs_leaves=%d"
                     " stack_ret=0x%08X,0x%08X,0x%08X,0x%08X",
                     frozenSamples * 2, lastIcall, g_moh_blocked_caller,
                     g_moh_blocked_cs_va, g_moh_blocked_ordinal,
                     g_moh_blocked_slot, holder, csEnters, csLeaves,
                     stackRet[0], stackRet[1], stackRet[2], stackRet[3]);
            appendRuntimeLog(dead);
        }
        /* Round 7/8: while frozen, sample the render thread's actual
         * host PC every 10 s of freeze (frozenSamples 3, 8, 13, ...).
         * The heartbeat's ESP/registers are stale for a thread spinning
         * in pure guest code (TLS is only updated at kernel calls), so
         * this line is the one that names the stuck function: [SAMPLE]
         * gives the exact guest function the main thread spins in
         * (resolve the host PC against libmoh_android.so with
         * addr2line). Round 8: SIGUSR1 never delivered in the 16:57
         * log, so a missed signal now falls back to a ptrace GETREGS
         * sample of the render thread's Linux TID (same process, own
         * thread -- no PC or ADB needed), and a failed pthread_kill
         * logs its errno instead of failing silently. Round 10: the
         * [SAMPLE] line also carries the caller's LR (x30) and FP --
         * the PC alone lands inside __emutls_get_address on every
         * sample (the 18:19 log), so only the LR names the spinning
         * guest function and its call site. Round 12: the frame
         * record's saved LR ([FP+8]) is the primary caller -- x30
         * proved unreliable (INVALID on every 08:32 sample, stale
         * num_put on one) -- and the heartbeat prints the
         * allocator's heap/size/flags (alloc_heap/alloc_size/
         * alloc_flags) when frozen inside sub_001F2CC5, so the next
         * log names the post-Leave spin loop and settles the
         * zero-fill question. */
        if (frozenSamples >= 3 && (frozenSamples - 3) % 5 == 0) {
            if (pc_sample_enabled() && g_render_pthread_valid) {
                /* Shared symbolication for both mechanisms. Round 10:
                 * the LR (x30) is symbolicated too: the PC alone lands
                 * inside __emutls_get_address on every sample (the
                 * 18:19 log), so only the caller's return address
                 * names the spinning guest function. Both addresses
                 * carry their file offset so they resolve offline with
                 * llvm-addr2line to a recomp_*.c line and x86 loc_. */
                auto logSample = [&sampleFunc, &samplePcFunc](
                                       uintptr_t pc, uintptr_t sp,
                                       uintptr_t lr, uintptr_t fp,
                                       uintptr_t frameLr,
                                       const char* via) {
                    Dl_info info{};
                    Dl_info lrInfo{};
                    const bool hasPc =
                        dladdr((const void*)pc, &info) && info.dli_sname;
                    /* Round 12: the caller is the FRAME record's saved
                     * LR first ([FP+8] -- the true return address into
                     * the caller of the frame the PC is in). x30 is
                     * only the fallback: the 08:32 log proved it holds
                     * a guest value when the signal lands mid-helper,
                     * and a stale in-module value (num_put) otherwise.
                     * Round 11's same-module rule is dropped for x30:
                     * it wrongly rejected a valid cross-module LR --
                     * the 08:32 sample 0x7647BFF938 resolves to
                     * num_put in libmoh_android.so while the PC was in
                     * libc (pthread_getspecific). An LR is trusted
                     * when dladdr resolves it to a symbol in ANY
                     * loaded module; garbage guest values resolve to
                     * nothing and are reported INVALID as before. */
                    Dl_info flInfo{};
                    const bool hasFrameLr =
                        frameLr != 0 &&
                        dladdr((const void*)frameLr, &flInfo) &&
                        flInfo.dli_sname;
                    const bool lrResolves =
                        lr != 0 && dladdr((const void*)lr, &lrInfo);
                    const bool hasLr = lrResolves && lrInfo.dli_sname;
                    /* Round 13: remember the resolved caller so the
                     * heartbeat can gate on the thread's real
                     * location (alloc_* fields, container walk below)
                     * instead of the stale blocked_caller. Only a
                     * resolved symbol overwrites it; an INVALID sample
                     * keeps the last known function. */
                    if (hasFrameLr) {
                        strncpy(sampleFunc, flInfo.dli_sname,
                                sizeof(sampleFunc) - 1);
                        sampleFunc[sizeof(sampleFunc) - 1] = '\0';
                    } else if (hasLr) {
                        strncpy(sampleFunc, lrInfo.dli_sname,
                                sizeof(sampleFunc) - 1);
                        sampleFunc[sizeof(sampleFunc) - 1] = '\0';
                    }
                    /* Round 23: remember the function the PC itself
                     * is in, not just its caller -- the alloc gate
                     * and the frozen-beat gates need the PC's
                     * function (see samplePcFunc above). Only a
                     * resolved symbol overwrites it. */
                    if (hasPc) {
                        strncpy(samplePcFunc, info.dli_sname,
                                sizeof(samplePcFunc) - 1);
                        samplePcFunc[sizeof(samplePcFunc) - 1] = '\0';
                    }
                    char sample[1024];
                    char caller[384];
                    if (hasFrameLr) {
                        snprintf(caller, sizeof(caller),
                                 " caller frameLR=0x%016llX %s+0x%llX"
                                 " (file offset 0x%llX)",
                                 (unsigned long long)frameLr,
                                 flInfo.dli_sname,
                                 (unsigned long long)((uintptr_t)frameLr -
                                     (uintptr_t)flInfo.dli_saddr),
                                 (unsigned long long)((uintptr_t)frameLr -
                                     (uintptr_t)flInfo.dli_fbase));
                    } else if (hasLr) {
                        snprintf(caller, sizeof(caller),
                                 " caller LR=0x%016llX %s+0x%llX"
                                 " (file offset 0x%llX)",
                                 (unsigned long long)lr,
                                 lrInfo.dli_sname,
                                 (unsigned long long)((uintptr_t)lr -
                                     (uintptr_t)lrInfo.dli_saddr),
                                 (unsigned long long)((uintptr_t)lr -
                                     (uintptr_t)lrInfo.dli_fbase));
                    } else if (lr != 0) {
                        if (lrResolves) {
                            snprintf(caller, sizeof(caller),
                                     " caller LR=0x%016llX (in a loaded"
                                     " module but no symbol; resolve"
                                     " with addr2line)"
                                     " (file offset 0x%llX)",
                                     (unsigned long long)lr,
                                     (unsigned long long)((uintptr_t)lr -
                                         (uintptr_t)lrInfo.dli_fbase));
                        } else {
                            snprintf(caller, sizeof(caller),
                                     " caller LR=0x%016llX INVALID"
                                     " (no symbol in any loaded module"
                                     " -- x30 held a guest value, not a"
                                     " return address)",
                                     (unsigned long long)lr);
                        }
                    } else {
                        snprintf(caller, sizeof(caller),
                                 " caller LR=0 (none recorded)");
                    }
                    if (hasPc) {
                        snprintf(sample, sizeof(sample),
                                 "[SAMPLE] render thread host PC=0x%016llX"
                                 " sp=0x%016llX %s+0x%llX (so base"
                                 " 0x%016llX, file offset 0x%llX)%s"
                                 " fp=0x%016llX frameLR=0x%016llX via %s"
                                 " -- guest function spinning in pure"
                                 " guest code",
                                 (unsigned long long)pc,
                                 (unsigned long long)sp,
                                 info.dli_sname,
                                 (unsigned long long)((uintptr_t)pc -
                                                      (uintptr_t)info.dli_saddr),
                                 (unsigned long long)(uintptr_t)info.dli_fbase,
                                 (unsigned long long)((uintptr_t)pc -
                                                      (uintptr_t)info.dli_fbase),
                                 caller,
                                 (unsigned long long)fp,
                                 (unsigned long long)frameLr,
                                 via);
                    } else {
                        snprintf(sample, sizeof(sample),
                                 "[SAMPLE] render thread host PC=0x%016llX"
                                 " sp=0x%016llX (no symbol; resolve with"
                                 " addr2line against libmoh_android.so)%s"
                                 " fp=0x%016llX frameLR=0x%016llX via %s",
                                 (unsigned long long)pc,
                                 (unsigned long long)sp, caller,
                                 (unsigned long long)fp,
                                 (unsigned long long)frameLr, via);
                    }
                    appendRuntimeLog(sample);
                };
                g_sample_valid = 0;
                const int killRc =
                    pthread_kill(g_render_pthread, SIGUSR1);
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(100));
                if (g_sample_valid) {
                    const uintptr_t pc = g_sample_pc;
                    const uintptr_t sp = g_sample_sp;
                    const uintptr_t lr = g_sample_lr;
                    const uintptr_t fp = g_sample_fp;
                    const uintptr_t frameLr = g_sample_frame_lr;
                    g_sample_valid = 0;
                    logSample(pc, sp, lr, fp, frameLr, "SIGUSR1");
                } else if (killRc != 0) {
                    char missed[256];
                    snprintf(missed, sizeof(missed),
                             "[SAMPLE] render thread PC sample missed:"
                             " pthread_kill failed (errno=%d)",
                             killRc);
                    appendRuntimeLog(missed);
                } else if (g_render_tid > 0) {
                    /* Signal sent but the handler never ran within
                     * 100 ms -- read the registers directly. ptrace
                     * on an own-process thread needs no privileges
                     * beyond same-UID; every failure mode logs its
                     * errno so the next log says why it could not. */
                    bool traced = false;
                    uintptr_t pc = 0, sp = 0, lr = 0, fp = 0, frameLr = 0;
                    if (ptrace(PTRACE_ATTACH, g_render_tid, nullptr,
                               nullptr) == 0) {
                        int status = 0;
                        pid_t w = 0;
                        do {
                            w = waitpid(g_render_tid, &status, __WALL);
                        } while (w < 0 && errno == EINTR);
                        if (w == g_render_tid) {
                            /* PTRACE_GETREGS is not defined for
                             * aarch64 in Bionic's NDK headers; the
                             * arm64 way is GETREGSET with NT_PRSTATUS
                             * into a user_regs_struct (regs[31], sp,
                             * pc, pstate). Round 10: regs[30] is the
                             * LR (return into the spinning guest
                             * function) and regs[29] the FP, same
                             * as the SIGUSR1 handler records. */
                            struct user_regs_struct regs{};
                            struct iovec regset{&regs, sizeof(regs)};
                            if (ptrace(PTRACE_GETREGSET, g_render_tid,
                                       reinterpret_cast<void*>(
                                           NT_PRSTATUS),
                                       &regset) == 0) {
                                pc = (uintptr_t)regs.pc;
                                sp = (uintptr_t)regs.sp;
                                lr = (uintptr_t)regs.regs[30];
                                fp = (uintptr_t)regs.regs[29];
                                /* Round 12: same frame-record LR as the
                                 * SIGUSR1 handler. PTRACE_PEEKDATA
                                 * reads the traced thread's stack from
                                 * the heartbeat thread; a bad address
                                 * returns -1 with errno instead of
                                 * faulting the reader, so the same FP
                                 * guard applies. */
                                if (fp != 0 && (fp & 15) == 0 && fp > sp &&
                                    fp < sp + 0x100000) {
                                    errno = 0;
                                    const long peek = ptrace(
                                        PTRACE_PEEKDATA, g_render_tid,
                                        reinterpret_cast<void*>(fp + 8),
                                        nullptr);
                                    if (peek != -1 || errno == 0)
                                        frameLr = (uintptr_t)peek;
                                }
                                traced = true;
                            } else {
                                char fail[256];
                                snprintf(fail, sizeof(fail),
                                         "[SAMPLE] ptrace GETREGSET failed"
                                         " (errno=%d)", errno);
                                appendRuntimeLog(fail);
                            }
                        } else {
                            char fail[256];
                            snprintf(fail, sizeof(fail),
                                     "[SAMPLE] ptrace waitpid failed"
                                     " (errno=%d)", errno);
                            appendRuntimeLog(fail);
                        }
                        (void)ptrace(PTRACE_DETACH, g_render_tid,
                                     nullptr, nullptr);
                    } else {
                        char fail[256];
                        snprintf(fail, sizeof(fail),
                                 "[SAMPLE] ptrace attach failed"
                                 " (errno=%d)", errno);
                        appendRuntimeLog(fail);
                    }
                    if (traced) logSample(pc, sp, lr, fp, frameLr, "ptrace");
                } else {
                    appendRuntimeLog("[SAMPLE] render thread PC sample"
                                     " missed (no signal delivery, no"
                                     " TID for ptrace fallback)");
                }
            }
        }
        /* Round 13: walk and cap the sub_001C57D0 container list while
         * the sampler proves the thread spins there. THE SPIN (09:38
         * log, round 12 sampler): frameLR names sub_001C58E0
         * (recomp_0013.c:6089, return after its call to sub_001C57D0)
         * and sub_001C57D0 (recomp_0013.c:5306, return after its call
         * to sub_001C5360) -- the thread oscillates between
         * sub_001C57D0 and sub_001C5360. Round 14 CORRECTS the round
         * 13 bound model: sub_001C57D0's loops are bounded by ebp =
         * MEM32(MEM32(Q)+0x10) -- the count of the NEXT container
         * after Q (recomp_0013.c:5209-5227: eax = MEM32(esi); if
         * non-zero, ebp = MEM32(eax+0x10)), NOT by MEM32(Q+0x10)
         * as round 13 said. Loop 1 (loc_001C5800, line 5237) uses
         * the ebp register copy; loop 2 (loc_001C5857, line 5353)
         * re-reads the same count from the guest stack slot
         * [esp+0x10] every iteration. Q+0x10 is set in
         * sub_001C4C40 (loc_001C4D9A, line 3210) as
         * (MEM32(record-4)+15)>>4 -- ceil(record_size/16) from a
         * size field of the parsed resource record -- so a
         * mis-parsed record hands the loop a garbage count in the
         * millions and the loop grinds for minutes in recompiled
         * code (it does terminate: the counter increments toward
         * the bound; this is a grind, not a deadlock). The count's
         * provenance (which record, which file) is still unknown --
         * the round 14 in-flight diagnostic below logs the live
         * Q/next/bound/counter so the next log names them.
         * THE CAP: every listed container's bound above
         * RECOMP_57D0_MAX_COUNT (default 65536) is rewritten to the
         * cap in place. Safe by construction: (1) a container is
         * linked only at the END of sub_001C4C40 (loc_001C509D), so
         * its parse is complete and +0x10 is never read as a pointer
         * afterwards -- its only later readers are the loop bound
         * (57D0) and the per-call bounds check (5360); (2) the
         * allocations sized by the count (Q+0x420 = count*4,
         * Q+0x424 = count, loc_001C4FA9) already happened inside
         * sub_001C4C40, before listing, so the cap cannot shrink a
         * live allocation; (3) the CURRENT call's loops use
         * register/stack copies of the bound (ebp for loop 1,
         * [esp+0x10] for loop 2), so the patch does not disturb the
         * in-flight iteration -- it takes effect on the NEXT
         * container (read at entry) and makes out-of-range
         * sub_001C5360 calls early-return for the current one; the
         * current call still finishes on its own. Round 14 CORRECTS
         * (3): the list cap only helps containers reached through
         * the list, and the 11:15 log shows the list EMPTY (n=0) at
         * freeze time -- the in-flight Q comes from the
         * game_camera object (sub_001C58E0: ebx = MEM32(this),
         * Q = MEM32(ebx+0x18)+0x14), not from the list, so no list
         * cap can reach it. The round 14 in-flight cap below is the
         * fix for the current call. A single aligned
         * 32-bit store is atomic on AArch64 and the list is stable
         * while the render thread spins (no mutation mid-spin), so
         * the walk cannot race the game. Gated twice: only while
         * frozen (6 s no progress) AND only while the sampler names
         * 57D0/5360 -- a normal fast pass never reaches here, and a
         * sane bound (< cap) is never rewritten. */
        if (frozenSamples >= 3 &&
            (strcmp(sampleFunc, "sub_001C57D0") == 0 ||
             strcmp(sampleFunc, "sub_001C5360") == 0 ||
             /* Round 21: same gate bug as the BF900 gate -- the
              * sampler can name the GOT wrapper instead of the
              * wrapped function. 57D0 has a single call site, so
              * the wrapper name proves the location. */
             strcmp(sampleFunc, "moh_57d0_entry_hook") == 0)) {
            const uint32_t k57d0ListHead = 0x005286A8u;
            const uint32_t cap = moh_57d0_max_count();
            uint32_t head = 0;
            if (heapMem32(k57d0ListHead, &head) && head != 0) {
                const bool logThis = !reported57d0;
                char line[512];
                int off = 0;
                int n = 0;
                uint32_t node = head;
                if (logThis)
                    off += snprintf(line + off, sizeof(line) - (size_t)off,
                                    "[57D0] containers:");
                for (int step = 0; step < 64 && node != 0; ++step) {
                    uint32_t next = 0, bound = 0;
                    uint8_t flag = 0;
                    if (!heapMem32(node, &next) ||
                        !heapMem32(node + 0x10u, &bound) ||
                        !heapMem8(node + 0xCu, &flag))
                        break;
                    if (logThis)
                        off += snprintf(
                            line + off, sizeof(line) - (size_t)off,
                            " [node=0x%08X bound=0x%08X flag=%u]",
                            node, bound, (unsigned)flag);
                    if (cap != 0 && bound > cap &&
                        heapMem32Write(node + 0x10u, cap)) {
                        char capLine[192];
                        snprintf(capLine, sizeof(capLine),
                                 "[57D0] bound capped node=0x%08X"
                                 " 0x%08X -> 0x%08X"
                                 " (RECOMP_57D0_MAX_COUNT=%u)",
                                 node, bound, cap, cap);
                        appendRuntimeLog(capLine);
                    }
                    ++n;
                    node = next;
                }
                if (logThis) {
                    snprintf(line + off, sizeof(line) - (size_t)off,
                             " (n=%d)", n);
                    appendRuntimeLog(line);
                    reported57d0 = true;
                }
            }
            /* Round 15: rewrite of the round 14 in-flight scan.
             * The 11:49 log proves the round 14 scan matched a
             * WRONG slot: "[57D0] in-flight loop2 Q=0 next=0
             * bound=0 counter=0x86A3A5D0 cross=MISMATCH". bound=0
             * cannot be live (loop 1 exits at recomp_0013.c:5232
             * when bound <= 0, so loop 2 is never reached) and
             * Q=0 would have faulted at line 5210 (MEM32(esi)).
             * The live loop-2 counter starts at 0 (line 5296) and
             * cannot reach 0x86A3A5D0 in this session either: the
             * first heartbeat (t=+20.166s, ~1.2 s after entry)
             * already shows eax=0x83BD1FF0, which would need
             * ~2e9 loop iterations in ~1 s -- physically
             * impossible for a body that calls sub_001C5360 plus
             * hash lookups per iteration. (Corollary: the
             * heartbeat eax is NOT the loop counter, despite
             * rising steadily -- its identity is unknown; do not
             * use it as a counter sanity check.) What went wrong:
             * (1) the scan took the FIRST (lowest) 0x001C5864 /
             * 0x001C580D match in a wide [esp-256, esp+4096]
             * window -- stale return addresses from EARLIER
             * sub_001C57D0 invocations linger below the current
             * esp (sub_001C58E0/game_camera runs per camera
             * object; sub_001C57D0 has a single call site, line
             * 6085, but 58E0 is called from several constructors,
             * so several stale frames can sit on the stack) and
             * the lowest match shadows the live slot; (2) the
             * cross-check was logged but did NOT gate anything,
             * so garbage was reported as data; (3) Q came from
             * [retaddr-0x18], sub_001C5360's saved-esi slot,
             * which deeper callees (hash calls, icall) overwrite
             * -- the correct Q is sub_001C57D0's OWN saved esi
             * at [E0+0x04] = retaddr+0x10, written once in the
             * prologue and never touched afterwards.
             * Round 16 CORRECTS (3): [E0+0x04] is the CALLER's
             * esi, not Q. The prologue pushes esi BEFORE esi=ecx
             * (recomp_0013.c:5206-5209), so [E0+0x04] holds
             * sub_001C58E0's esi -- MEM32(ebx+0x1C), line 5429 --
             * while Q travels in ecx (edi at the call, line 6084)
             * and is never pushed: Q is not on the guest stack at
             * all, so the cross-check MEM32(MEM32(Q)+0x10)==bound
             * could never pass and every candidate was rejected --
             * that is the 12:10 log's "1 candidate(s) rejected".
             * The cross-check is therefore REMOVED in round 16;
             * validation is bound > 0 (signed) plus the loop's own
             * still-running condition (int32)(counter+1) <
             * (int32)(bound). A stale slot from a completed
             * invocation has counter == bound, so it fails the
             * second check; the liveness gate below (counter must
             * advance) is the live/stale discriminator. The
             * rejection diagnostic now names the failing check and
             * the candidate's values, so the next "no valid frame"
             * is evidence instead of a shrug.
             * THE FIX: narrow window [esp-0x40, esp+0x80] (the
             * live slot is at E_frame-12; the sampled esp is
             * within [E_frame-0x2C, E_frame] inside 5360 and
             * within ~0x50 below E_frame inside 57D0's callees,
             * while two distinct 57D0 invocations are >= 0xB8
             * apart -- 58E0's frame alone is 0xB8, line 6095 --
             * so this window cannot contain two invocations'
             * slots); collect ALL candidates and VALIDATE each
             * before believing it: bound > 0 (signed) and the
             * loop's own still-running condition
             * (int32)(counter+1) < (int32)(bound); prefer the
             * candidate nearest the sampled esp. (Round 16: no
             * Q cross-check -- Q is not on the guest stack, see
             * above.) Nothing is logged as data until a candidate
             * validates; with no valid candidate the log says so
             * honestly, naming the rejected candidate and the
             * failing check.
             * LIVENESS: a validated loop-2 candidate is only
             * capped after its counter is observed ADVANCING on
             * the next frozen beat (a stale slot's counter is
             * frozen; a live one advances by millions per beat).
             * A validated loop-1 candidate is capped at once
             * (its patch only affects the loop 2 that follows;
             * patching a stale slot is harmless dead stack).
             * The container's +0x10 field is NOT touched. Same
             * double gate as the list walk (frozen 6 s + sampler
             * names 57D0/5360); RECOMP_57D0_MAX_COUNT=0 disables
             * the write (diagnostic-only). Round 16: the primary
             * anchor is now the PLT/GOT entry hook above, which
             * caps the bound before the prologue reads it; this
             * scan stays as a fallback for a call that somehow
             * bypasses the hook.
             * Round 17 -- ESP TRACE (recomp_0013.c, sub_001C57D0
             * lines 5192-5385; sub_001C5360 lines 4269-4470;
             * recomp_types.h PUSH32/POP32/RECOMP_ABI_CALL): esp is
             * the SHARED TLS global g_esp, and RECOMP_ABI_CALL is a
             * plain C call, so a callee's esp changes DO reach the
             * caller. Prologue: entry esp = E_entry (retaddr
             * 0x001C5D4D); esp -= 0x18, PUSH ebx/ebp/esi/edi ->
             * E0 = E_entry-0x28; bound slot [E0+0x10] (written
             * lines 5219/5224), counter slot [E0+0x14] (zeroed
             * line 5296). Loop-2 call (5299-5303): PUSH eax, PUSH
             * (esp+0x1C), PUSH 0x001C5864 -> callee entry esp =
             * E0-0x0C; all three 5360 epilogues end `esp += 12`
             * (ret 8: retaddr + 8 args) -> esp = E0 on return.
             * Loop-2 check (5353-5361, loc_001C58B0) reads
             * [esp+0x14]/[esp+0x10]. Path A (flag==0, je from
             * 5309): esp = E0 at the check. Path B (flag!=0):
             * the hash calls 2C90/2CB0 are BOTH ret 4 (lines
             * 37924, 37962), so each returns esp to E0; the icall
             * (5336) is followed by the caller's explicit
             * `esp += 0xC` (5345, cdecl cleanup of 3 args), so
             * its target must be plain-ret -- a ret-12 target
             * would double-clean, and the original game works on
             * Windows. Hence esp = E0 at the check on BOTH paths
             * and the check ALWAYS reads the prologue slots
             * [E0+0x10]/[E0+0x14]. The round 17 brief's
             * shifted-slot hypothesis (check reads [E0+0x1C]/
             * [E0+0x20]) is REFUTED -- it would need esp = E0+0xC
             * at the check, i.e. a ret-12 icall target. (Caveat:
             * the target is data-dependent (ebx = hash result), so
             * this is proven for the standard case, not for every
             * conceivable target; the exit-write below only
             * touches the proven slots.)
             * SIGNED-COMPARISON MECHANISM (confirmed): the 13:29
             * log's live slot reads bound=0, counter=0x8BDF085C.
             * The check's `jl` is SIGNED: counter+1 = 0x8BDF085D
             * is NEGATIVE as int32, so it is < bound=0 and the
             * loop keeps going -- ~1.96e9 more iterations toward
             * 0. That is why bound=0 does NOT exit the loop, and
             * why the round 15/16 validation (bound<=0 rejects)
             * was rejecting the live frame.
             * OPEN CONTRADICTION (not resolved statically): the
             * prologue bound must have been > 0 (loop 1 ran -- its
             * bound is ebp, read from [E0+0x10] at line 5227, and
             * line 5232 returns at once if <= 0), yet the live
             * slot reads 0; and the counter 0x8BDF085C cannot be a
             * live iteration count (2.35e9 iterations in ~15 s of
             * spinning is physically impossible for a body that
             * calls sub_001C5360 + hash lookups per iteration --
             * same rate argument that killed the eax-as-counter
             * idea in round 15). Leading candidates: the slot is
             * stale after all (an older invocation's frame, whose
             * prologue wrote 0 on the next==0 path and whose
             * counter was never zeroed), or a wild write through a
             * corrupt pointer overwrote the live slots. The hook's
             * per-invocation log (round 17) names the entry bound
             * the prologue actually received and discriminates
             * these on the next log; the exit-write does not depend
             * on resolving it. */
            {
                const uint32_t cap = moh_57d0_max_count();
                const uint32_t kRetLoop2 = 0x001C5864u;
                const uint32_t kRetLoop1 = 0x001C580Du;
                const uint32_t stackLo = g_xbox_stack_base;
                const uint32_t stackHi =
                    g_xbox_stack_base + g_xbox_stack_size;
                /* Round 17: no capped-skip and no liveness-pending
                 * arm anymore. The old code stopped scanning after a
                 * cap and waited a beat to confirm liveness before
                 * writing; the exit-write below replaces both -- it
                 * is idempotent, safe on dead stack, and retried
                 * every frozen beat, so the scan runs directly. */
                    uint32_t scanLo =
                        esp > 0x40u ? esp - 0x40u : stackLo;
                    if (scanLo < stackLo) scanLo = stackLo;
                    uint32_t scanHi = esp + 0x80u;
                    if (scanHi > stackHi) scanHi = stackHi;
                    uint32_t bestSlot = 0, bestVal = 0;
                    uint32_t bestBound = 0, bestCounter = 0;
                    uint32_t bestDist = 0xFFFFFFFFu;
                    int rejected = 0;
                    /* Round 16: the first rejected candidate, for
                     * the diagnostic below -- the 12:10 log only
                     * said "1 candidate(s) rejected", which says
                     * nothing about WHY. */
                    uint32_t rejSlot = 0, rejVal = 0, rejBound = 0,
                             rejCounter = 0;
                    const char* rejWhy = nullptr;
                    /* Round 17: first loop-2 slot found, for the
                     * exit-write below -- recorded whether or not
                     * it validates. Validation was rejecting the
                     * live frame (13:29 log: bound<=0), and the
                     * exit-write does not need a valid bound. */
                    uint32_t exitSlot = 0, exitBound = 0,
                             exitCounter = 0;
                    for (uint32_t a = scanLo & ~3u;
                         a + 4 <= scanHi; a += 4) {
                        uint32_t v = 0;
                        if (!heapMem32(a, &v)) break;
                        if (v != kRetLoop2 && v != kRetLoop1)
                            continue;
                        uint32_t bound = 0, counter = 0;
                        const bool slotsOk =
                            heapMem32(a + 0x1Cu, &bound) &&
                            heapMem32(a + 0x20u, &counter);
                        if (v == kRetLoop2 && slotsOk &&
                            exitSlot == 0) {
                            exitSlot = a;
                            exitBound = bound;
                            exitCounter = counter;
                        }
                        const char* why = nullptr;
                        if (!slotsOk) {
                            why = "slots unreadable";
                        } else if ((int32_t)bound <= 0) {
                            why = "bound<=0";
                        } else if (!((int64_t)(int32_t)counter + 1 <
                                     (int64_t)(int32_t)bound)) {
                            why = "counter>=bound";
                        }
                        if (why) {
                            ++rejected;
                            if (!rejWhy) {
                                rejSlot = a; rejVal = v;
                                rejBound = bound;
                                rejCounter = counter; rejWhy = why;
                            }
                            continue;
                        }
                        const uint32_t dist =
                            a >= esp ? a - esp : esp - a;
                        if (dist < bestDist) {
                            bestDist = dist;
                            bestSlot = a;
                            bestVal = v;
                            bestBound = bound;
                            bestCounter = counter;
                        }
                    }
                    /* Round 17: EXIT-WRITE -- force the loop-2
                     * check to exit at once, instead of capping a
                     * bound the check may never read. The check at
                     * loc_001C58B0 (recomp_0013.c:5353-5361) is
                     *   eax = MEM32(esp+0x14); ecx = MEM32(esp+0x10);
                     *   eax++; cmp eax,ecx; MEM32(esp+0x14)=eax;
                     *   jl loop   (SIGNED less-than)
                     * with esp == E0 (prologue esp) on both paths --
                     * see the esp trace in the scan comment: the
                     * 13:29 log's bound=0 does NOT exit the loop
                     * because the counter read from the live slot
                     * (0x8BDF085C) is NEGATIVE as int32, so the
                     * signed compare stays true for ~2e9 more
                     * iterations toward 0. Writing counter=-1
                     * (0xFFFFFFFF) and bound=0 makes the next check
                     * compute eax=0, and 0 < 0 is false, so the loop
                     * falls through to loc_001C58C1 and returns.
                     * The slots are the check's own -- [A+0x1C] is
                     * [E0+0x10] (bound) and [A+0x20] is [E0+0x14]
                     * (counter) for the retaddr slot A = E0-0x0C.
                     * Safe: the slots are per-iteration temporaries
                     * of the spinning frame (loop 1 already finished
                     * -- its bound lives in ebp, a register -- and
                     * nothing reads them after the loop exits); a
                     * write to dead stack is a no-op. RACE: the
                     * render thread writes the counter back after
                     * each check, so a write landing between the
                     * check's read and its write-back is clobbered
                     * -- that is why the write repeats on EVERY
                     * frozen beat while the sampler names 57D0/5360
                     * (only the log line is once). Once the loop
                     * exits, sampleFunc changes and this block stops
                     * running. RECOMP_57D0_MAX_COUNT=0 disables the
                     * write (diagnostic-only). No validation gate:
                     * validation was rejecting the live frame. */
                    if (exitSlot != 0 && cap != 0) {
                        const bool w1 = heapMem32Write(
                            exitSlot + 0x1Cu, 0);
                        const bool w2 = heapMem32Write(
                            exitSlot + 0x20u, 0xFFFFFFFFu);
                        if (!inflightExitLogged) {
                            char wline[256];
                            snprintf(wline, sizeof(wline),
                                     "[57D0] in-flight exit written"
                                     " slot=0x%08X bound=0x%08X -> 0"
                                     " counter=0x%08X -> 0xFFFFFFFF"
                                     " (%s)",
                                     exitSlot, exitBound, exitCounter,
                                     (w1 && w2) ? "ok"
                                                : "WRITE FAILED");
                            appendRuntimeLog(wline);
                            inflightExitLogged = true;
                        }
                    }
                    if (bestSlot == 0) {
                        if (!inflightNoFrameLogged &&
                            !inflightExitLogged) {
                            char l2[256];
                            snprintf(l2, sizeof(l2),
                                     "[57D0] in-flight: no valid"
                                     " frame on guest stack"
                                     " (esp=0x%08X, %d candidate(s)"
                                     " rejected; e.g. slot=0x%08X"
                                     " ret=0x%08X bound=0x%08X"
                                     " counter=0x%08X reason=%s)",
                                     esp, rejected, rejSlot, rejVal,
                                     rejBound, rejCounter,
                                     rejWhy ? rejWhy : "none");
                            appendRuntimeLog(l2);
                            inflightNoFrameLogged = true;
                        }
                    } else if (!reported57d0Inflight) {
                        char l2[256];
                        snprintf(l2, sizeof(l2),
                                 "[57D0] in-flight %s slot=0x%08X"
                                 " bound=0x%08X counter=0x%08X",
                                 bestVal == kRetLoop2 ? "loop2"
                                                      : "loop1",
                                 bestSlot, bestBound, bestCounter);
                        appendRuntimeLog(l2);
                        reported57d0Inflight = true;
                        inflightNoFrameLogged = false;
                        if (bestVal == kRetLoop1) {
                            if (cap != 0 && bestBound > cap &&
                                heapMem32Write(bestSlot + 0x1Cu,
                                               cap)) {
                                char capLine[192];
                                snprintf(capLine, sizeof(capLine),
                                         "[57D0] in-flight bound"
                                         " capped 0x%08X -> 0x%08X"
                                         " (RECOMP_57D0_MAX_COUNT"
                                         "=%u)",
                                         bestBound, cap, cap);
                                appendRuntimeLog(capLine);
                                inflightCapped = true;
                            }
                        }
                        /* Round 17: no loop-2 pending arm -- the
                         * exit-write above already fired for any
                         * loop-2 slot found. */
                    }
            }
        }
        /* Round 19: sub_000BF900 vertex-loop exit-write. The 14:44
         * log freezes at icall 13802 with the sampler naming
         * sub_00137950+0x2A1C (the BF900 call site, recomp_0008.c:
         * 90825-90830) in 86/100 samples and sub_000BF900's loop
         * region in the rest -- the thread cycles BF900's counted
         * loop (recomp_0005.c:64424-64541) over a garbage arg2. The
         * loop counter is the TLS global g_ebx (loaded once from
         * arg2 = MEM32(ebp+0xC); the body never uses ebx except the
         * back-edge `ebx--; if (ebx != 0) goto loop`), so writing 1
         * to the render thread's g_ebx (through the captured
         * g_hb_ebx pointer, same hand-over as the heartbeat's esp
         * reads) lets the current iteration finish and exits at the
         * back-edge (1-- -> 0). Safe: ebx is not read anywhere else
         * in the loop body, and the epilogue restores esp from ebp
         * (`esp = ebp`, line 64562), so the trashed guest esp the
         * 14:44 log shows (0x00000004/0x00000008/0xFFFFFFF8) -- the
         * same trash the 8 all-zero [1D0EA0] SKIP calls read their
         * args from -- self-heals on return; the skip path's
         * g_esp += 16 only ever touches g_esp, never ebx, and is
         * discarded by that same epilogue. RACE: the render thread's
         * ebx-- is a load/modify/store, so a write landing between
         * its load and store is lost -- the write therefore repeats
         * on EVERY frozen beat while the sampler names the BF900
         * subtree (only the log line is once). If the thread is
         * inside sub_002BEC1D when a beat fires, that callee's POP
         * restores the old ebx on return and the write is undone --
         * retried next beat. If the thread is in sub_00137950's tail
         * (a few instructions after BF900 returns), ebx is only a
         * flag byte there (LO8(ebx) != 0 skips two vtable icalls) --
         * setting it to 1 skips those two calls once, a bounded
         * side effect against an infinite freeze; the tail is a
         * negligible fraction of the samples. Same double gate as
         * the 57D0 exit-write (frozen 6 s + sampler names the
         * subtree); RECOMP_BF900_MAX_COUNT=0 disables the write
         * (diagnostic-only). The [BF900] diagnostic line names the
         * live counter, the original arg2 and the 1D0EA0 call/skip
         * totals, so the next log discriminates a huge count (grind)
         * from a stuck callee (ebx small and not advancing). */
        if (frozenSamples >= 3 &&
            (strcmp(sampleFunc, "sub_000BF900") == 0 ||
             strcmp(sampleFunc, "sub_00137950") == 0 ||
             strcmp(sampleFunc, "sub_001D0EA0") == 0 ||
             /* Round 21: the sampler's frameLR names the GOT
              * wrappers, not the wrapped functions, so the gate
              * never matched in the 16:19 log (samples were
              * moh_1d0ea0_entry_hook+0x344, moh_2ddeb0_entry_hook
              * +0x1B0, moh_bf900_entry_hook+0x284). The wrapper
              * names mean the same location. moh_2e4780_entry_hook
              * is deliberately NOT here: 2E4780 has 4 call sites,
              * 3 of them in other D3D functions, so its name alone
              * does not prove the BF900 loop. */
             strcmp(sampleFunc, "moh_bf900_entry_hook") == 0 ||
             strcmp(sampleFunc, "moh_1d0ea0_entry_hook") == 0 ||
             strcmp(sampleFunc, "moh_2ddeb0_entry_hook") == 0)) {
            const uint32_t cap = moh_bf900_max_count();
            if (cap != 0 && g_hb_ebx) {
                const uint32_t ebx = *g_hb_ebx;
                if (!bf900DiagLogged) {
                    uint32_t arg2 = 0;
                    bool arg2Ok = false;
                    if (g_hb_ebp) {
                        const uint32_t ebp = *g_hb_ebp;
                        const uint32_t stackLo = g_xbox_stack_base;
                        const uint32_t stackHi =
                            g_xbox_stack_base + g_xbox_stack_size;
                        if (ebp >= stackLo + 8 &&
                            ebp + 0x14 <= stackHi)
                            arg2Ok = heapMem32(ebp + 0xCu, &arg2);
                    }
                    char dline[256];
                    snprintf(dline, sizeof(dline),
                             "[BF900] frozen ebx=0x%08X arg2=%s0x%08X"
                             " (1D0EA0 calls=%u skips=%u)",
                             ebx, arg2Ok ? "" : "?",
                             arg2, g_1d0ea0_calls_total,
                             g_1d0ea0_skips_total);
                    appendRuntimeLog(dline);
                    bf900DiagLogged = true;
                }
                *g_hb_ebx = 1;
                if (!bf900ExitLogged) {
                    char wline[192];
                    snprintf(wline, sizeof(wline),
                             "[BF900] in-flight exit written"
                             " ebx=0x%08X -> 1",
                             ebx);
                    appendRuntimeLog(wline);
                    bf900ExitLogged = true;
                }
            }
        }
        /* Round 8: audit the heap on EVERY heartbeat beat, not only
         * while frozen -- the 16:57 log's bin-26 corruption was only
         * found after the freeze, so nothing bracketed WHEN it
         * appeared. Both audits run every 2 s (a few hundred host
         * reads; the guest mutates the lists concurrently, so a result
         * is only logged once the SAME string repeats on two beats --
         * a transient mid-unlink read never logs). The logged line
         * carries the first-seen time, bracketing the writer to the
         * window between the last clean beat and that beat.
         * [HEAP] covers the 128 small-bin free lists (round 7);
         * [REGION] covers the heap's region-descriptor list headed at
         * heap+0x38 -- the list sub_001F19DF walks in the heap-grow
         * path. Round 10 CORRECTS round 8: the 18:19 log shows the
         * region list EMPTY, not cyclic -- sub_001F19DF is exonerated
         * and the spin is back in the allocator itself (sub_001F2CC5's
         * loc_001F2EE5 loop: a zero header takes the loc_001F2F10
         * small-block path, which advances only the flink -- a flink
         * cycle there spins forever). So [HEAP-CYCLE] now walks the
         * flink chains ignoring headers and reports the cycle itself,
         * and the first frozen beat also dumps the heap header words
         * and all 128 bin-head flinks ([HEAP-HEAD]/[HEAP-BINS], once)
         * -- that pattern discriminates the three live hypotheses
         * about the 22+ zeroed headers: heap never initialized
         * (header words zero), zeroed after init (valid signature,
         * zeroed lists), or wrong heap base (garbage throughout).
         * heapBase is the blocked CS minus 0x580 (the heap lock lives
         * at heap+0x580); audits only run once a block has named it.
         * Round 23 CORRECTS that derivation: the allocator passes
         * MEM32(heap+0x580) as the CS argument (loc_001F2D0E), so the
         * true base B satisfies MEM32(B+0x580) == blocked_cs -- the
         * naive B = blocked_cs - 0x580 assumes the slot holds itself.
         * In the 17:40 log the naive base 0x00F81090 made the auditor
         * read the heap 0x90 too high, so its "bin 110" WAS the lock
         * slot (0x00F81580 holds 0x00F81610) and its "bins 110-114
         * corruption" was the lock/region area, not free lists; the
         * true base is 0x00F81000 (moh_heap_resolve_base scans for
         * the slot that actually holds blocked_cs). The [HEAP-BASE]
         * line below logs the correction once, so the next log shows
         * which base the auditor is actually using.
         * Round 19: heapBase is only a heap when blocked_cs IS the
         * heap lock. The 14:44 log's "[HEAP] bin 0 first flink out
         * of range ... (+127 more corrupt bins)" is a FALSE positive:
         * blocked_cs had moved to 0x00382804 (a
         * KeWaitForMultipleObjects lock, not the heap lock), so
         * heapBase 0x00382284 is not a heap at all and its "bins"
         * are whatever bytes happen to be there. Only audit a base
         * whose bin-0 head is self-consistent (empty bin points at
         * itself, or a node inside the heap); cache the first
         * accepted base and audit only it afterwards, so a later
         * blocked_cs on a different lock cannot re-point the
         * auditor at a random object. (Trade-off: a genuine second
         * CRT heap later in the boot would be skipped -- none has
         * ever been observed; the CRT heap is 0x00F81000 in every
         * log so far.) */
        auto heapBasePlausible = [](uint32_t heapBase) -> bool {
            static uint32_t knownHeapBase = 0;
            if (knownHeapBase != 0)
                return heapBase == knownHeapBase;
            uint32_t bin0 = 0;
            if (!heapMem32(heapBase + 0x180u, &bin0))
                return false;
            if (bin0 != heapBase + 0x180u &&
                !(bin0 >= heapBase && bin0 < heapBase + 0x10000u))
                return false;
            knownHeapBase = heapBase;
            return true;
        };
        {
            const uint32_t naiveBase = g_moh_blocked_cs_va
                ? g_moh_blocked_cs_va - 0x580u : 0;
            /* Round 27: fall back to the latched base when the fresh
             * resolve fails (see lastKnownHeapBase above) -- the
             * heap never moves, only the last-blocking thread does. */
            uint32_t heapBase = g_moh_blocked_cs_va
                ? moh_heap_resolve_base(heapRead32Adapter, nullptr,
                                        g_moh_blocked_cs_va)
                : 0;
            const bool freshBase = heapBase != 0;
            if (!freshBase)
                heapBase = lastKnownHeapBase;
            static bool heapBaseLogged = false;
            if (freshBase && heapBase && naiveBase &&
                heapBase != naiveBase && !heapBaseLogged) {
                heapBaseLogged = true;
                char bline[192];
                snprintf(bline, sizeof(bline),
                         "[HEAP-BASE] heap=0x%08X (blocked_cs=0x%08X;"
                         " naive base 0x%08X was wrong: the lock slot"
                         " is at heap+0x580, not at blocked_cs)",
                         heapBase, g_moh_blocked_cs_va, naiveBase);
                appendRuntimeLog(bline);
            }
            if (heapBase && heapBasePlausible(heapBase)) {
                lastKnownHeapBase = heapBase;
                const uint32_t mapped =
                    (uint32_t)xbox_GetMappedSize();
                /* One confirmed-change logger shared by both audits. */
                auto confirmAndLog = [](const char* cur,
                                        char* lastLogged,
                                        size_t lastLen,
                                        char* pending,
                                        size_t pendingLen,
                                        long long* firstSeenMs,
                                        long long nowMs) {
                    if (strcmp(cur, lastLogged) == 0) {
                        pending[0] = '\0';
                        return;
                    }
                    if (strcmp(cur, pending) != 0) {
                        snprintf(pending, pendingLen, "%s", cur);
                        if (*firstSeenMs < 0) *firstSeenMs = nowMs;
                        return;
                    }
                    /* Same string on two consecutive beats: real. */
                    char logged[768];
                    if (*firstSeenMs >= 0 && *firstSeenMs != nowMs)
                        snprintf(logged, sizeof(logged),
                                 "%s (first seen t=+%.3fs)", cur,
                                 (double)*firstSeenMs / 1000.0);
                    else
                        snprintf(logged, sizeof(logged), "%s", cur);
                    appendRuntimeLog(logged);
                    snprintf(lastLogged, lastLen, "%s", cur);
                    pending[0] = '\0';
                    *firstSeenMs = -1;
                };
                static char lastHeap[640] = {0};
                static char pendingHeap[640] = {0};
                static long long firstHeapMs = -1;
                static char lastRegion[640] = {0};
                static char pendingRegion[640] = {0};
                static long long firstRegionMs = -1;
                static char lastCycle[640] = {0};
                static char pendingCycle[640] = {0};
                static long long firstCycleMs = -1;
                char audit[512];
                (void)moh_heap_audit_bins(heapRead32Adapter, nullptr,
                                          heapBase, mapped,
                                          audit, sizeof(audit));
                confirmAndLog(audit, lastHeap, sizeof(lastHeap),
                              pendingHeap, sizeof(pendingHeap),
                              &firstHeapMs, ms);
                char region[512];
                (void)moh_heap_audit_slist(heapRead32Adapter, nullptr,
                                           heapBase + 0x38u, mapped,
                                           "[REGION]", region,
                                           sizeof(region));
                confirmAndLog(region, lastRegion, sizeof(lastRegion),
                              pendingRegion, sizeof(pendingRegion),
                              &firstRegionMs, ms);
                char cycle[512];
                (void)moh_heap_audit_flink_cycles(heapRead32Adapter,
                                                  nullptr, heapBase,
                                                  mapped, cycle,
                                                  sizeof(cycle));
                confirmAndLog(cycle, lastCycle, sizeof(lastCycle),
                              pendingCycle, sizeof(pendingCycle),
                              &firstCycleMs, ms);
                /* Round 11: compact per-beat heap state, logged only
                 * when it CHANGES. The 22:23 log's contradiction --
                 * bin 0 empty in the first-beat [HEAP-BINS] dump, yet
                 * the thread spinning in the bin-0 walk at t=+27s --
                 * means the heap mutated between beats, and nothing
                 * re-dumped it. bin-0's flink + the heap lock slot
                 * are the two words that name that mutation. */
                static char lastState[256] = {0};
                static char pendingState[256] = {0};
                static long long firstStateMs = -1;
                {
                    uint32_t bin0 = 0, lockSlot = 0;
                    char state[256];
                    heapMem32(heapBase + 0x180u, &bin0);
                    heapMem32(heapBase + 0x580u, &lockSlot);
                    snprintf(state, sizeof(state),
                             "[HEAP-STATE] bin0 flink=0x%08X lock slot"
                             " (heap+0x580)=0x%08X (heap 0x%08X)",
                             bin0, lockSlot, heapBase);
                    confirmAndLog(state, lastState, sizeof(lastState),
                                  pendingState, sizeof(pendingState),
                                  &firstStateMs, ms);
                }
                /* Round 23: bin-0 free-list repair. The 17:40 log
                 * freezes for 525 s with the sampler naming the
                 * allocator (PCs in sub_001F2CC5+0x3328/+0x3400,
                 * recomp_0014.c:20633-20640) and the thread holding
                 * the heap lock -- it spins in the second bin-0
                 * search walk (loc_001F3117-001F312C), which follows
                 * flinks until the node returns to the head or its
                 * size fits, with no bound and no exit on a corrupt
                 * link. The walk starts at the TRUE bin-0 head
                 * (heap+0x180, 0x00F81180 here, one node at
                 * 0x00F83418), so moh_heap_repair_bin0 traces that
                 * list and cuts the first bad flink back to the head
                 * -- the walk then exits to the head and the malloc
                 * proceeds to its normal return with the block it
                 * already found (the grown region in [ebp-56]).
                 * Double gate: frozen 6 s AND the sampler names the
                 * allocator (frameLR or PC function -- round 23's
                 * samplePcFunc, since the frameLR names the caller
                 * sub_002BED7C). Once per freeze episode: the write
                 * is a single flink store the guest only reads, so
                 * repeating it is pointless, and a still-frozen next
                 * log then proves the spin was NOT a bin-0 list
                 * defect instead of masking it. RECOMP_HEAP_REPAIR=0
                 * disables the write (diagnostic-only). The repair
                 * never touches the heap lock (heap+0x580) -- a
                 * flink pointing at it is cut at the node that
                 * points at it -- and never returns a corrupt block:
                 * it only removes a link the allocator could not
                 * have followed to a valid block.
                 *
                 * Round 24 (2026-12-07): the 19:02 device log proves
                 * the round-23 repair is NECESSARY but NOT SUFFICIENT
                 * (see the rescue block below: the walk's cursor had
                 * already fallen off the list before the repair).
                 * The repair below therefore (a) cuts EVERY bad flink
                 * and restores the blink invariant, re-verifying the
                 * list is well-formed before stopping, and (b)
                 * repairs bins 1-127 too (the log proves bins 2, 4,
                 * 5, 6 corrupt); and (c) the once-per-episode guard
                 * still stands for the bin-0 repair, but the rescue
                 * write repeats every frozen beat -- a rescue is not
                 * a list mutation, it only forces the walk to take
                 * its own "bin exhausted" exit. */
                /* Round 37 (2026-12-08): the 15:12 device log proves
                 * the gate above is too narrow and cost ~71 s. The
                 * game froze at icall 13890 (allocator bin-0 walk:
                 * eax=0, ecx=bin-0 head, edx=0xFFFFFFFD, heap bins
                 * 0,2,4,5,6 corrupt from t=+35 s) but the repair
                 * fired only at ~t=+106 s. Seven consecutive
                 * [SAMPLE]s named the caller sub_002BED7C (frameLR
                 * in the malloc wrapper sub_002BEDA3, resolved by
                 * dladdr to the nearest symbol below it) with the
                 * PC in __emutls_get_address -- the recompiled
                 * code's TLS helper -- so neither sampleFunc nor
                 * samplePcFunc was ever sub_001F2CC5 until one
                 * sample finally landed inside the allocator's
                 * body. The PC sits in the TLS helper on most
                 * beats, so keying the gate on the PC function is
                 * a lottery. The wrappers sub_002BED7C/sub_002BEDA3
                 * only ever run on the allocation path (2BEDCF ->
                 * 2BEDA3 -> 2BED7C -> malloc), and the auditor
                 * independently proves the heap corrupt, so naming
                 * them opens the gate ~65 s earlier at no extra
                 * risk: the repair only cuts links the auditor
                 * proved bad and re-verifies the list. The rescue
                 * below keeps its own register check (ecx == bin-0
                 * head), so a spin in 2BEDA3's retry helper
                 * (sub_002C430E) can never trigger a bogus cursor
                 * write. */
                static bool heapRepairAttempted = false;
                if (frozenSamples == 0)
                    heapRepairAttempted = false;
                /* Round 66: the gate also accepts the CRT heap
                 * FREE path (sub_001F25F7 insert walk, its callee
                 * sub_001F1E0F): the 18:21 log froze there for
                 * ~596 s with corrupt bins proven by the auditor
                 * and this repair never fired because the sampler
                 * named neither the allocator nor the wrappers.
                 * The rescue below keeps the allocator-only gate:
                 * its eax=head write is specific to the allocator
                 * search walk, the free walk's cursor is esi. */
                if (!heapRepairAttempted && frozenSamples >= 3 &&
                    (strcmp(sampleFunc, "sub_001F2CC5") == 0 ||
                     strcmp(samplePcFunc, "sub_001F2CC5") == 0 ||
                     strcmp(sampleFunc, "sub_002BED7C") == 0 ||
                     strcmp(samplePcFunc, "sub_002BED7C") == 0 ||
                     strcmp(sampleFunc, "sub_002BEDA3") == 0 ||
                     strcmp(samplePcFunc, "sub_002BEDA3") == 0 ||
                     strcmp(sampleFunc, "sub_001F25F7") == 0 ||
                     strcmp(samplePcFunc, "sub_001F25F7") == 0 ||
                     strcmp(sampleFunc, "sub_001F1E0F") == 0 ||
                     strcmp(samplePcFunc, "sub_001F1E0F") == 0) &&
                    moh_heap_repair_enabled()) {
                    heapRepairAttempted = true;
                    char repair[1024];
                    (void)moh_heap_repair_bin0(heapRead32Adapter,
                                               heapWrite32Adapter,
                                               nullptr, heapBase, mapped,
                                               repair, sizeof(repair));
                    appendRuntimeLog(repair);
                    /* Round 24: bins 1-127 the same way. The 19:02 log
                     * proves bins 2, 4, 5, 6 (and more) are corrupt
                     * while the spin is in bin 0 -- the next malloc of
                     * a different size searches one of those bins
                     * instead, so leaving them means the next round is
                     * the same freeze in another bin. Only logged when
                     * it fixed something (or could not): a clean
                     * "well-formed" line every freeze would be noise. */
                    char repairRest[1024];
                    int restFixes = moh_heap_repair_all_bins(
                        heapRead32Adapter, heapWrite32Adapter, nullptr,
                        heapBase, mapped, repairRest, sizeof(repairRest));
                    if (restFixes != 0)
                        appendRuntimeLog(repairRest);
                }
                /* Round 24: rescue the CURRENT bin-0 walk, not just
                 * the next one. The 19:02 log proves the round-23
                 * list repair is necessary but not sufficient: it
                 * fired ("cut bad flink 0x00000000 at node
                 * 0x00F85E50 -> head") yet the thread stayed in the
                 * allocator for 100+ s after, at identical registers
                 * (eax=0, ecx=0x00F81180, edx=0xFFFFFFFD). The walk's
                 * cursor (eax) had already fallen off the list
                 * through that null flink BEFORE the repair (freeze
                 * from t=+132 s, repair at t=+190 s) and now spins
                 * reading MEM16(0xFFFFFFF8) / MEM32(0), both below
                 * the 0xFFFD size it wants -- edx=0xFFFFFFFD is the
                 * split remainder underflowing (the block being split
                 * had a zero-size header, so remainder = 0 - 3 = -3).
                 * Repairing the list cannot rescue a walk whose
                 * cursor is past the cut. So, on the same gate as
                 * the repair (frozen 6 s + sampler names the
                 * allocator) plus the register check (ecx is the
                 * bin-0 head, so the thread is in the walk; eax is
                 * not the head, so it cannot exit on the next
                 * iteration), write eax = head through the captured
                 * g_hb_eax pointer -- the same hand-over as the
                 * BF900 exit-write's g_hb_ebx. That reproduces the
                 * walk's own "bin 0 exhausted" exit (loc_001F3130
                 * -> loc_001F3067 -> return of the grown block in
                 * [ebp-56]): the path the original code takes
                 * whenever bin 0 is empty, so the 3067 unlink with
                 * the head as the "found" node is a case the code
                 * already handles (its list then holds the heap+8
                 * sentinel as the sole node, which still terminates
                 * future walks at the head; the repair above resets
                 * it to empty on the next frozen beat if the
                 * auditor still reports corruption). The write
                 * repeats every frozen beat (the guest may overwrite
                 * it between load and store); only the log line is
                 * once per freeze episode. RECOMP_HEAP_REPAIR=0
                 * disables it. */
                static bool heapRescueLogged = false;
                if (frozenSamples == 0)
                    heapRescueLogged = false;
                if (frozenSamples >= 3 &&
                    (strcmp(sampleFunc, "sub_001F2CC5") == 0 ||
                     strcmp(samplePcFunc, "sub_001F2CC5") == 0 ||
                     strcmp(sampleFunc, "sub_002BED7C") == 0 ||
                     strcmp(samplePcFunc, "sub_002BED7C") == 0 ||
                     strcmp(sampleFunc, "sub_002BEDA3") == 0 ||
                     strcmp(samplePcFunc, "sub_002BEDA3") == 0) &&
                    moh_heap_repair_enabled() && g_hb_eax && g_hb_ecx) {
                    const uint32_t bin0Head = heapBase + 0x180u;
                    const uint32_t curEax = *g_hb_eax;
                    const uint32_t curEcx = *g_hb_ecx;
                    if (moh_heap_walk_rescue_needed(curEax, curEcx,
                                                    bin0Head)) {
                        *g_hb_eax = bin0Head;
                        if (!heapRescueLogged) {
                            char rline[192];
                            snprintf(rline, sizeof(rline),
                                     "[HEAP-RESCUE] walk cursor"
                                     " eax=0x%08X -> head 0x%08X"
                                     " (heap 0x%08X)", curEax, bin0Head,
                                     heapBase);
                            appendRuntimeLog(rline);
                            heapRescueLogged = true;
                        }
                    }
                }
                /* Round 10: one-time dump of the heap header words and
                 * every bin-head flink, on the first beat the heap is
                 * known. The [HEAP] line alone cannot say whether the
                 * 22+ zeroed headers mean "never initialized",
                 * "zeroed after init" or "wrong heap base" -- the raw
                 * words do. 22 short lines, once per boot. */
                static bool heapDumped = false;
                if (!heapDumped) {
                    heapDumped = true;
                    for (uint32_t off = 0; off < 0x180u; off += 0x40u) {
                        char line[512];
                        int n = snprintf(line, sizeof(line),
                                         "[HEAP-HEAD] heap+0x%03X:",
                                         off);
                        for (uint32_t w = 0; w < 16u; ++w) {
                            uint32_t v = 0;
                            if (heapMem32(heapBase + off + w * 4u, &v))
                                n += snprintf(line + n, sizeof(line) - n,
                                              " %08X", v);
                            else
                                n += snprintf(line + n, sizeof(line) - n,
                                              " ????????");
                            if (n >= (int)sizeof(line) - 10)
                                break;
                        }
                        appendRuntimeLog(line);
                    }
                    for (int bin = 0; bin < 128; bin += 8) {
                        char line[512];
                        int n = snprintf(line, sizeof(line),
                                         "[HEAP-BINS] bins %d-%d flinks:",
                                         bin, bin + 7);
                        for (int b = 0; b < 8; ++b) {
                            uint32_t v = 0;
                            if (heapMem32(heapBase + 0x180u +
                                              (uint32_t)(bin + b) * 8u,
                                          &v))
                                n += snprintf(line + n, sizeof(line) - n,
                                              " %08X", v);
                            else
                                n += snprintf(line + n, sizeof(line) - n,
                                              " ????????");
                            if (n >= (int)sizeof(line) - 10)
                                break;
                        }
                        appendRuntimeLog(line);
                    }
                }
            }
        }
                /* Round 27: the string-table chain repair, HOISTED out
                 * of the heap-base block above. Round 25 put it there
                 * ("next to the heap rescue"), and it worked while the
                 * thread's last kernel call still named the heap lock
                 * (blocked_cs 0x00F81610, so heapBase resolved and the
                 * block ran). The 00:03 log proves it never ran once
                 * blocked_cs changed: after the allocator exit a
                 * WORKER thread's wait overwrote
                 * g_moh_blocked_cs_va with a game CS (0x83912EF0), so
                 * moh_heap_resolve_base returned 0 (no word in the
                 * +-0x1000 window around 0x83912970 equals the CS
                 * address -- a CRITICAL_SECTION's fields never
                 * self-reference), the `if (heapBase && ...)` was
                 * false, and the whole block -- heap audit, heap
                 * repair, rescue AND this repair -- never executed
                 * for the entire 555 s freeze, even though 8 samples
                 * named sub_0026E380 as the PC function with
                 * frozenSamples 3..270. The round-26 "gate requires
                 * the 00270B60 caller" hypothesis is REFUTED by those
                 * samples: the PC condition (samplePcFunc ==
                 * sub_0026E380) would have opened the gate -- the
                 * block simply never ran. This repair needs no heap
                 * state (heapMem32 / heapMem32Write work on any
                 * mapped guest address), so it lives here, in the
                 * heartbeat's main scope, and fires whenever frozen
                 * in the lookup, whatever blocked_cs names. The gate
                 * also accepts the second interning caller
                 * sub_0026BD60 (15 names from 0x34B1C4, called by
                 * sub_002687B0 just before sub_00270B60's 21 names).
                 *
                 * Round 27 also handles a heap-header node. This
                 * log's cursor is eax=0x00F811B8 = heap+0x1B8, the
                 * CRT heap's bin-7 head: the bucket-6 chain wandered
                 * into the heap header, and an empty bin's flink is
                 * a self-pointer by design (flink == head), so the
                 * walk spins forever. Writing 0 there would break
                 * bin 7's free list (the allocator's search at
                 * loc_001F303F / loc_001F3117 follows the flink; 0
                 * leads it to read MEM16(0xFFFFFFF8)) -- so a node
                 * inside the heap header [heapBase, heapBase+0x580)
                 * is cut in the REGISTER instead: *g_hb_eax = 0,
                 * repeated every frozen beat until progress (the
                 * round-24 rescue pattern -- the write wins in the
                 * window between the walk's advance store and its
                 * loop-back test). The heap is untouched; the
                 * corrupt link stays, so the next lookup in the same
                 * bucket re-freezes and the repair fires again (one
                 * lookup per cycle, as in round 26). A node OUTSIDE
                 * the header is cut in memory as before (permanent
                 * for that chain). The live self-loop check is the
                 * real gate in both paths; a failed memory write is
                 * now logged instead of silently latching the gate.
                 * RECOMP_26E380_REPAIR=0 disables it. It never
                 * touches the heap lock, and never returns a corrupt
                 * entry: the lookup inserts a fresh one.
                 *
                 * Round 28: generalize from a 1-cycle to any cycle.
                 * The 07:55 log proves the chain is now a 2-cycle
                 * between the bin-4 head (0x00F811A0) and the bin-7
                 * head (0x00F811B8): MEM32(A0)=B8, MEM32(B8)=A0, the
                 * heartbeat cursor alternates between them, and the
                 * 1-cycle check refused to cut ("chain not
                 * self-looped", log line 371). The trace follows the
                 * chain from the cursor with a 64-node visited set
                 * (the table holds 36 names, so a legitimate chain
                 * cannot exceed 64 nodes) and cuts at the BACK EDGE
                 * -- the link that closes the cycle -- so the walk
                 * visits every entry (prefix + cycle), reads 0 at
                 * the back edge, and takes its own "not found" exit
                 * to insert a fresh entry, instead of truncating the
                 * chain at the cursor and orphaning the entries
                 * after it. A back edge inside the heap header is
                 * cut in the register (round-27 rule); outside,
                 * MEM32(back edge) = 0. Likely origin of the
                 * 2-cycle (code, not log): the heap repair's
                 * repair_one_bin writes MEM32(prev) = head when it
                 * cuts a cycle, and bin_link_bad admits bin heads as
                 * list nodes (it rejects only the lock slot, the
                 * sentinel, and out-of-range/unaligned addresses) --
                 * so a repair pass can cross-link two bin heads (bin
                 * 4's repair writing MEM32(bin-7 head) = bin-4 head,
                 * bin 7's writing MEM32(bin-4 head) = bin-7 head).
                 * Round 29 guards the heap repair against header
                 * nodes (heap_audit.c: bin_link_bad rejects the whole
                 * header [heapBase, heapBase+0x580]); a repair pass
                 * can no longer cross-link bin heads, and a cycle-cut
                 * never writes a header address as a flink.
                 * Two diagnostics ride along (read-only, once per
                 * episode): the bucket head (from the walk's frame)
                 * and the string being looked up (pointer + first
                 * bytes) -- they settle whether the bucket-11 slot
                 * itself holds a header address and which name hash
                 * 0x162B is. */
                static bool chainRepairLogged = false;
                static uint32_t chainVerifyNode = 0;
                static bool chainRegCutLogged = false;
                static bool chainDiagLogged = false;
                static bool slotZeroed = false;
                if (frozenSamples == 0) {
                    chainRepairLogged = false;
                    chainRegCutLogged = false;
                    chainDiagLogged = false;
                    slotZeroed = false;
                }
                /* Round 28: the post-cut verification read now lives
                 * inside the gate below, trace-based (round 26
                 * required the cursor to equal the cut node, which no
                 * longer holds once the cut lands on the back edge of
                 * a multi-node cycle).
                 * Round 41: the gate also accepts sub_0026DDE0, the
                 * Lua constant loader whose per-constant loop calls
                 * sub_0026E380 (recomp_0016.c:33388, return
                 * 0x0026DE74). The 18:46 log froze at icall 15069
                 * inside the lookup for ~122 s with the frozen eax
                 * the same 1-node self-loop (0x00F8007E) the repair
                 * cuts -- but every sample named the caller 26DDE0
                 * (frameLR = return into 26DDE0; PC in the TLS
                 * helper), so the gate never opened. Same family as
                 * round 37 (allocator wrappers) and round 38
                 * (rehash insert frame): the sampler names the
                 * caller, the gate needs the callee's callers. The
                 * trace below is self-validating (it cuts only on a
                 * cycle found from curEax), and the slot-zeroing
                 * keeps its own bucket/hash validation, so widening
                 * the gate cannot write blind.
                 * Round 47: the gate also accepts sub_0026DD90, the
                 * string-push helper (lua_pushstring) whose strlen
                 * loop feeds sub_0026E380 (recomp_0016.c:33243,
                 * return 0x0026DDB1). The 06:55 log froze at icall
                 * 15032 inside the lookup for ~81 s with the frozen
                 * eax the same 1-node self-loop (0x00F8007E) -- but
                 * every sample named the caller 26DD90 (frameLR =
                 * return into 26DD90 just after its 26E380 call;
                 * PC in the TLS helper), so the gate never opened.
                 * The +126 s repair HAD fired for the previous
                 * lookup ("attempt to ", called from 26DDE0 -- gate
                 * open), icall advanced 15025 -> 15032, then the
                 * next constant went through 26DD90 and froze on
                 * the re-formed cycle. Same family as rounds 37/38/
                 * 41. Only 26DD90 is added: it is the caller the
                 * log names. The other 26E380 callers (26A4B0 x2,
                 * 267B80, 267BD0, 268410, 2687B0, 26A8A0, 26ADC0,
                 * 26BE90, 26C660, 26CA90, 271200, 2714A0, 2719A0,
                 * 272320, 275070, 2753E0) are next-round candidates
                 * if a freeze ever names one of them. */
                if (frozenSamples >= 3 &&
                    (strcmp(sampleFunc, "sub_0026E380") == 0 ||
                     strcmp(samplePcFunc, "sub_0026E380") == 0 ||
                     strcmp(sampleFunc, "sub_00270B60") == 0 ||
                     strcmp(samplePcFunc, "sub_00270B60") == 0 ||
                     strcmp(sampleFunc, "sub_0026BD60") == 0 ||
                     strcmp(samplePcFunc, "sub_0026BD60") == 0 ||
                     strcmp(sampleFunc, "sub_0026DDE0") == 0 ||
                     strcmp(samplePcFunc, "sub_0026DDE0") == 0 ||
                     strcmp(sampleFunc, "sub_0026DD90") == 0 ||
                     strcmp(samplePcFunc, "sub_0026DD90") == 0) &&
                    moh_26e380_repair_enabled() && g_hb_eax) {
                    const uint32_t curEax = *g_hb_eax;
                    const uint32_t curEcx = g_hb_ecx ? *g_hb_ecx : 0;
                    const uint32_t curEdx = g_hb_edx ? *g_hb_edx : 0;
                    if (curEax != 0) {
                        /* Round 28: trace the chain from the cursor
                         * with a visited set (bounded 64 -- the same
                         * pattern as the heap repair's repair_one_bin,
                         * which traces bin lists with a 512-node
                         * visited set). The table holds 36 names, so
                         * a legitimate chain cannot exceed 64 nodes:
                         * a longer trace without a repeat or a
                         * terminator is not a chain to cut. The cut
                         * lands on the BACK EDGE -- the link that
                         * closes the cycle (the node visited just
                         * before the first repeat) -- so the walk
                         * visits every entry (prefix + cycle), reads
                         * 0 at the back edge, and takes its own "not
                         * found" exit to insert a fresh entry, instead
                         * of truncating the chain at the cursor and
                         * orphaning the entries after it. */
                        uint32_t visited[64];
                        uint32_t nvis = 0;
                        uint32_t cur = curEax;
                        uint32_t back = 0;
                        uint32_t repeat = 0;
                        int cyc = 0, term = 0, unrd = 0, toolong = 0;
                        while (nvis < 64u) {
                            uint32_t i = 0;
                            for (; i < nvis; ++i) {
                                if (visited[i] == cur) {
                                    cyc = 1;
                                    repeat = cur;
                                    back = visited[nvis - 1];
                                    break;
                                }
                            }
                            if (cyc)
                                break;
                            visited[nvis++] = cur;
                            uint32_t nx = 0;
                            if (!heapMem32(cur, &nx)) {
                                unrd = 1;
                                break;
                            }
                            if (nx == 0) {
                                term = 1;
                                break;
                            }
                            cur = nx;
                        }
                        if (!cyc && !term && !unrd && nvis >= 64u)
                            toolong = 1;
                        /* Round 28: post-cut verification, now
                         * trace-based. Round 26 required the cursor
                         * to equal the cut node, which no longer
                         * holds once the cut lands on the back edge
                         * of a multi-node cycle. When this frozen
                         * walk's chain contains the node cut last
                         * time, report what the writer left there
                         * (re-formed / cut stuck / other) and clear
                         * it; otherwise the node stays pending for a
                         * later freeze. */
                        if (chainVerifyNode != 0) {
                            for (uint32_t i = 0; i < nvis; ++i) {
                                if (visited[i] == chainVerifyNode) {
                                    uint32_t vnext = 0;
                                    const bool vok = heapMem32(
                                        chainVerifyNode, &vnext);
                                    char vline[256];
                                    if (vok) {
                                        /* Round 37: read the node's
                                         * header too (hash at +8, len
                                         * at +0xC, string bytes at
                                         * +0x10). The 15:12 log proves
                                         * the cycle re-forms after a
                                         * landed cut -- the next lookup
                                         * in bucket 11 freezes on the
                                         * same node -- but the writer
                                         * is NOT provable from the
                                         * log: if the header is the
                                         * just-inserted entry (hash
                                         * 0x3246B, len 3, "end"), the
                                         * insert's malloc returned the
                                         * garbage address and linked
                                         * it with a stale head; if the
                                         * words are garbage, another
                                         * writer re-planted the node.
                                         * Read-only; the line still
                                         * reports re-formed / cut
                                         * stuck / other. */
                                        uint32_t vhash = 0, vlen = 0;
                                        char vstr[13] = {0};
                                        (void)heapMem32(chainVerifyNode + 8u,
                                                        &vhash);
                                        (void)heapMem32(chainVerifyNode + 0xCu,
                                                        &vlen);
                                        for (uint32_t k = 0; k < 12u; ++k) {
                                            uint8_t b = 0;
                                            if (!heapMem8(chainVerifyNode +
                                                              0x10u + k,
                                                          &b))
                                                break;
                                            vstr[k] = (b >= 0x20 && b < 0x7F)
                                                          ? (char)b
                                                          : '.';
                                            vstr[k + 1] = '\0';
                                        }
                                        vstr[12] = '\0';
                                        snprintf(vline, sizeof(vline),
                                                 "[26E380] verify node"
                                                 " 0x%08X next 0x%08X"
                                                 " after cut (%s) hash"
                                                 " 0x%08X len %u \"%s\"",
                                                 chainVerifyNode, vnext,
                                                 vnext == chainVerifyNode
                                                     ? "re-formed"
                                                     : (vnext == 0
                                                            ? "cut stuck"
                                                            : "other"),
                                                 vhash, vlen, vstr);
                                    } else
                                        snprintf(vline, sizeof(vline),
                                                 "[26E380] verify node"
                                                 " 0x%08X unreadable"
                                                 " after cut",
                                                 chainVerifyNode);
                                    appendRuntimeLog(vline);
                                    chainVerifyNode = 0;
                                    break;
                                }
                            }
                        }
                        if (cyc) {
                            const bool backInHeader =
                                lastKnownHeapBase != 0 &&
                                back >= lastKnownHeapBase &&
                                back < lastKnownHeapBase + 0x580u;
                            /* Diagnostics once per episode: the
                             * traced cycle, the bucket head, and the
                             * string being looked up. */
                            if (!chainDiagLogged) {
                                chainDiagLogged = true;
                                char cline[512];
                                int n = snprintf(
                                    cline, sizeof(cline),
                                    "[26E380] chain cycle: %u node%s,"
                                    " repeat 0x%08X, back edge"
                                    " 0x%08X -> 0x%08X [",
                                    nvis, nvis == 1 ? "" : "s", repeat,
                                    back, repeat);
                                for (uint32_t i = 0;
                                     i < nvis && i < 8u; ++i)
                                    n += snprintf(
                                        cline + n, sizeof(cline) - n,
                                        "%s0x%08X", i ? " " : "",
                                        visited[i]);
                                if (nvis > 8u)
                                    n += snprintf(cline + n,
                                                  sizeof(cline) - n,
                                                  " ...");
                                n += snprintf(cline + n,
                                              sizeof(cline) - n, "]");
                                (void)n;
                                appendRuntimeLog(cline);
                                /* Round 28 (a): where does the chain
                                 * start? The lookup loads the bucket
                                 * head as MEM32(bucketBase +
                                 * bucket*4) (recomp_0016.c:34415-34421:
                                 * table = MEM32(arg1+0x10), base =
                                 * MEM32(table), count = MEM32(table+8),
                                 * head = MEM32(base + ((count-1) &
                                 * hash)*4)). Read it from the walk's
                                 * frame: at the walk esp = E-16, so
                                 * arg1 = MEM32(esp+0x14). The count
                                 * must be a power of two and (count-1)
                                 * & hash must equal the heartbeat's
                                 * bucket -- a wrong frame fails the
                                 * check instead of logging a wrong
                                 * head. Read-only; the slot is never
                                 * written this round. */
                                if (g_hb_esp && g_hb_ecx && g_hb_edx) {
                                    const uint32_t wesp = *g_hb_esp;
                                    const uint32_t bucket = curEcx;
                                    const uint32_t hash = curEdx;
                                    uint32_t arg1 = 0, tbl = 0, base = 0;
                                    uint32_t cnt = 0, head = 0;
                                    char hline[256];
                                    if (wesp != 0 &&
                                        heapMem32(wesp + 0x14u, &arg1) &&
                                        heapMem32(arg1 + 0x10u, &tbl) &&
                                        heapMem32(tbl, &base) &&
                                        heapMem32(tbl + 8u, &cnt) &&
                                        cnt != 0 &&
                                        (cnt & (cnt - 1u)) == 0 &&
                                        ((cnt - 1u) & hash) == bucket &&
                                        heapMem32(base + bucket * 4u,
                                                  &head)) {
                                        const bool headInHeader =
                                            lastKnownHeapBase != 0 &&
                                            head >= lastKnownHeapBase &&
                                            head < lastKnownHeapBase +
                                                         0x580u;
                                        snprintf(hline, sizeof(hline),
                                                 "[26E380] bucket %u head"
                                                 " 0x%08X (table 0x%08X"
                                                 " base 0x%08X count %u)%s",
                                                 bucket, head, tbl, base,
                                                 cnt,
                                                 headInHeader
                                                     ? " -- head is a"
                                                       " heap-header"
                                                       " address"
                                                     : (head == 0
                                                            ? " -- head is"
                                                              " null (empty"
                                                              " bucket)"
                                                            : ""));
                                        appendRuntimeLog(hline);
                                    } else {
                                        snprintf(hline, sizeof(hline),
                                                 "[26E380] bucket %u head"
                                                 " unreadable (frame/table"
                                                 " read failed)", bucket);
                                        appendRuntimeLog(hline);
                                    }
                                    /* Round 29: make the cut permanent.
                                     * A cycle whose bucket-head slot
                                     * holds a heap-header address (a
                                     * bin head -- buckets 6 and 11 in
                                     * the 08:38 log) or a garbage
                                     * address (odd, or below the heap
                                     * -- bucket 24's 0x00F80075)
                                     * re-forms from the same slot every
                                     * boot: the register cut only frees
                                     * this walk. Zeroing the SLOT (a
                                     * table write at base + bucket*4,
                                     * never a header write) empties the
                                     * bucket, so the next lookup inserts
                                     * a fresh entry and the rehash
                                     * (sub_0026E240) skips it; nothing
                                     * valid is lost, because the chain
                                     * hanging off a corrupt head holds
                                     * only the cycle itself. Once per
                                     * episode (this block runs once per
                                     * episode); a valid-looking head
                                     * (bucket 14's 0x0078656C) is left
                                     * alone -- the register cut still
                                     * frees that walk. The slot is
                                     * re-read before the write, so a
                                     * slot that changed under us is
                                     * never zeroed blind. */
                                    if (!slotZeroed && head != 0) {
                                        const bool headIsHeader =
                                            lastKnownHeapBase != 0 &&
                                            head >= lastKnownHeapBase &&
                                            head < lastKnownHeapBase +
                                                         0x580u;
                                        const bool headIsGarbage =
                                            (head & 7u) != 0 ||
                                            (lastKnownHeapBase != 0 &&
                                             head < lastKnownHeapBase);
                                        uint32_t slotNow = 0;
                                        if ((headIsHeader ||
                                             headIsGarbage) &&
                                            heapMem32(base + bucket * 4u,
                                                      &slotNow) &&
                                            slotNow == head &&
                                            heapMem32Write(
                                                base + bucket * 4u, 0)) {
                                            slotZeroed = true;
                                            char zline[192];
                                            snprintf(zline, sizeof(zline),
                                                     "[26E380] bucket %u slot"
                                                     " 0x%08X zeroed (was"
                                                     " 0x%08X%s)",
                                                     bucket,
                                                     base + bucket * 4u,
                                                     head,
                                                     headIsHeader
                                                         ? ", heap-header address"
                                                         : ", garbage address");
                                            appendRuntimeLog(zline);
                                        }
                                    }
                                }
                                /* Round 28 (b): which string is this?
                                 * The names live in the XBE's .rdata
                                 * (the batch functions hold only
                                 * POINTERS: 0x34B1C4 for the 15-name
                                 * 0026BD60 batch, 0x34B660 for the
                                 * 21-name 00270B60 batch), so the code
                                 * alone cannot name hash 0x162B. Read
                                 * it from the walk's frame: arg2 =
                                 * MEM32(esp+0x18) is the string
                                 * pointer, length is ebx. Best effort;
                                 * a wrong frame fails the sanity
                                 * checks instead of logging garbage. */
                                if (g_hb_esp && g_hb_ebx) {
                                    const uint32_t wesp = *g_hb_esp;
                                    const uint32_t slen = *g_hb_ebx;
                                    uint32_t sptr = 0;
                                    char sline[256];
                                    if (wesp != 0 && slen >= 1u &&
                                        slen <= 256u &&
                                        heapMem32(wesp + 0x18u, &sptr) &&
                                        sptr != 0) {
                                        char buf[33];
                                        const uint32_t n =
                                            slen < 32u ? slen : 32u;
                                        bool ok = true;
                                        for (uint32_t i = 0; i < n; ++i) {
                                            uint8_t b = 0;
                                            if (!heapMem8(sptr + i, &b)) {
                                                ok = false;
                                                break;
                                            }
                                            buf[i] = (b >= 0x20 && b < 0x7F)
                                                         ? (char)b
                                                         : '.';
                                        }
                                        if (ok) {
                                            buf[n] = '\0';
                                            snprintf(sline, sizeof(sline),
                                                     "[26E380] lookup str"
                                                     " 0x%08X len %u"
                                                     " \"%s\"%s",
                                                     sptr, slen, buf,
                                                     slen > 32u
                                                         ? " (truncated)"
                                                         : "");
                                        } else {
                                            snprintf(sline, sizeof(sline),
                                                     "[26E380] lookup str"
                                                     " 0x%08X unreadable",
                                                     sptr);
                                        }
                                        appendRuntimeLog(sline);
                                    } else {
                                        snprintf(sline, sizeof(sline),
                                                 "[26E380] lookup str"
                                                 " unreadable (len %u)",
                                                 slen);
                                        appendRuntimeLog(sline);
                                    }
                                }
                            }
                            if (backInHeader) {
                                /* Round 27 rule, generalized: a back
                                 * edge inside the heap header is a
                                 * heap structure, never a string
                                 * entry -- never write 0 to it. Cut
                                 * the walk's cursor register instead;
                                 * the write repeats every frozen beat
                                 * until the walk exits. */
                                *g_hb_eax = 0;
                                if (!chainRegCutLogged) {
                                    chainRegCutLogged = true;
                                    char rline[256];
                                    if (back >= lastKnownHeapBase +
                                                     0x180u &&
                                        ((back -
                                          (lastKnownHeapBase + 0x180u)) %
                                         8u) == 0)
                                        snprintf(rline, sizeof(rline),
                                                 "[26E380] cycle back edge"
                                                 " 0x%08X (bin %u head)"
                                                 " -- register cursor cut,"
                                                 " heap untouched",
                                                 back,
                                                 (back -
                                                  (lastKnownHeapBase +
                                                   0x180u)) / 8u);
                                    else
                                        snprintf(rline, sizeof(rline),
                                                 "[26E380] cycle back edge"
                                                 " 0x%08X (heap header"
                                                 " +0x%03X) -- register"
                                                 " cursor cut, heap"
                                                 " untouched",
                                                 back,
                                                 back - lastKnownHeapBase);
                                    appendRuntimeLog(rline);
                                }
                            } else if (!chainRepairLogged) {
                                chainRepairLogged = true;
                                if (heapMem32Write(back, 0)) {
                                    char cline[192];
                                    snprintf(cline, sizeof(cline),
                                             "[26E380] cycle back edge"
                                             " 0x%08X -> null cut"
                                             " (lookup will insert)",
                                             back);
                                    appendRuntimeLog(cline);
                                    /* Round 26: remember the node so
                                     * a later re-freeze on a chain
                                     * containing it verifies what the
                                     * cut left behind (see above). */
                                    chainVerifyNode = back;
                                } else {
                                    /* Round 27: a failed write used to
                                     * latch the gate silently (the log
                                     * line was inside the success
                                     * branch only). Say so. */
                                    char cline[192];
                                    snprintf(cline, sizeof(cline),
                                             "[26E380] cycle back edge"
                                             " 0x%08X cut FAILED"
                                             " (no write)", back);
                                    appendRuntimeLog(cline);
                                }
                            }
                        } else if (!chainRepairLogged) {
                            chainRepairLogged = true;
                            char cline[192];
                            if (term)
                                snprintf(cline, sizeof(cline),
                                         "[26E380] chain terminates"
                                         " after %u nodes (no cycle,"
                                         " no cut)", nvis);
                            else if (unrd)
                                snprintf(cline, sizeof(cline),
                                         "[26E380] chain unreadable at"
                                         " 0x%08X after %u nodes"
                                         " (no cut)", cur, nvis);
                            else if (toolong)
                                snprintf(cline, sizeof(cline),
                                         "[26E380] chain exceeds 64"
                                         " nodes without repeat"
                                         " (no cut)");
                            else
                                snprintf(cline, sizeof(cline),
                                         "[26E380] chain trace"
                                         " inconclusive (no cut)");
                            appendRuntimeLog(cline);
                        }
                    }
                }
                /* Round 29: the rehash freeze (sub_0026E240). The
                 * 08:38 log froze at icall 14099 with the PC inside
                 * the grow/rehash inner loop (loc_0026E290,
                 * recomp_0016.c:34147-34153): eax=edx=0x00F811B8, the
                 * bin-7 head, whose flink points to itself by design,
                 * so edx (MEM32(eax)) is never 0 and the loop never
                 * exits. The lookup-path slot-zeroing above prevents
                 * this when the corrupt bucket was already zeroed
                 * during a lookup episode, but the rehash walks ALL
                 * 32 old buckets -- including ones no lookup ever
                 * touched -- so it needs its own repair, gated on
                 * the PC actually being inside grow (samplePcFunc),
                 * not just the insert frame.
                 *
                 * ebx is the table struct in grow (MEM32(ebx) = old
                 * bucket-array base, MEM32(ebx+8) = old count, read
                 * every outer iteration; the inner loop never touches
                 * ebx). Validate it the way the lookup does (count a
                 * power of two, 1..1024) and scan the old buckets,
                 * zeroing any slot whose head is a heap-header
                 * address or garbage (same rule as the lookup
                 * zeroing). The old array is discarded after the
                 * rehash, so zeroing an old slot is always safe.
                 *
                 * Round 30: the current inner loop is broken by a
                 * MEMORY cut, not the register cut. The 09:28 log
                 * froze at icall 14059 with eax=edx=0x00F8007E and
                 * the register cut DECLINED (MEM32(8) != 0). That
                 * gate does not apply here: the register cut forces
                 * eax=0, which runs an iteration with node address 0
                 * (hash from MEM32(8), next from MEM32(0)), so it
                 * needs MEM32(8)==0 to confine the write to new
                 * bucket 0. The memory cut never touches eax -- it
                 * writes 0 to the self-looping node's own next
                 * field, and the loop reads MEM32(eax) at the top
                 * of every iteration, so the next iteration reads
                 * edx=0 and exits. Gate: the cursor must be
                 * self-looping (MEM32(cursor)==cursor, re-read
                 * live) and garbage (below the heap base or
                 * misaligned, never a heap-header address). A
                 * self-loop has nothing after it, so the write
                 * orphans no valid entry, and the node was already
                 * linked into the new bucket by the current
                 * iteration. The cut repeats every frozen beat: a
                 * single write races the loop's own MEM32(eax)=
                 * newHead store, which re-plants the self-loop, so
                 * one write has only ~even odds of landing between
                 * that store and the loop's next MEM32(eax) read;
                 * retrying each beat breaks the fixed point within
                 * a few beats. The exit iteration re-plants the node
                 * as its new bucket's head (self-looping again) --
                 * the loop still exits, because eax becomes 0. That
                 * new-bucket head is left for the lookup repair: the
                 * next lookup hashing there freezes, traces the
                 * 1-node cycle, zeroes the slot (garbage head) and
                 * memory-cuts the node, exactly as rounds 28-29 did.
                 * The new bucket index (MEM32(cursor+8) &
                 * (2*oldCount-1) -- the grow doubles) is logged so
                 * the next log can confirm the node reappears there.
                 * Why the loop spins: each iteration does next=
                 * MEM32(eax), newBucket=MEM32(eax+8)&mask, MEM32(eax)
                 * =newBucketHead, MEM32(newBucket)=eax, eax=next.
                 * Once the garbage node is already the head of its
                 * new bucket (planted there by an earlier old bucket
                 * holding the same node), every iteration reads
                 * next=node, writes next=node, writes newBucket=node
                 * -- a fixed point, never 0. Non-self-looping
                 * cursors keep the round 29 register cut. Never
                 * writes to a bin head, never touches the heap.
                 * RECOMP_26E380_REPAIR=0 disables it with the
                 * lookup repair. */
                static bool rehashRepairDone = false;
                static bool rehashMemCutLogged = false;
                static bool rehashCursorLogged = false;
                if (frozenSamples == 0) {
                    rehashRepairDone = false;
                    rehashMemCutLogged = false;
                    rehashCursorLogged = false;
                }
                /* Round 30: the slot scan stays once per episode;
                 * the cursor cut below runs every frozen beat (it
                 * races the loop's own re-planting store -- see the
                 * comment above) and is logged once per path. */
                /* Round 38: the 15:51 log's grow/rehash phase
                 * lasted ~220 s of no icall progress (icall 14087,
                 * t=+59 s to t=+285 s) before the scan + memory cut
                 * fired and the game advanced -- the gate starved.
                 * The gen tree has no RC_REGS_PROLOGUE, so every
                 * register access goes through
                 * __emutls_get_address and the sampler's PC almost
                 * never lands in the rehash body itself (one sample
                 * in ~22 named sub_0026E240; the rest named the TLS
                 * helper with the caller frame in sub_0026E2E0).
                 * Same family as the round-37 allocator gate: accept
                 * the caller frame (sampleFunc == sub_0026E2E0) as
                 * well as the PC. This cannot fire on a lookup: a
                 * lookup freeze's frame is the interning batch
                 * (sub_00270B60), and the insert is only the caller
                 * frame while grow is on the stack -- exactly the
                 * intended condition. The table validation and the
                 * garbage-only zeroing rule still bound the blast
                 * radius, and the one-shot latch resets whenever
                 * icall advances, so episodes stay separate. */
                if (frozenSamples >= 3 && !rehashRepairDone &&
                    (strcmp(samplePcFunc, "sub_0026E240") == 0 ||
                     strcmp(sampleFunc, "sub_0026E2E0") == 0) &&
                    moh_26e380_repair_enabled() && g_hb_ebx) {
                    const uint32_t tbl = *g_hb_ebx;
                    uint32_t oldBase = 0, oldCnt = 0;
                    if (tbl != 0 && heapMem32(tbl, &oldBase) &&
                        heapMem32(tbl + 8u, &oldCnt) && oldCnt != 0 &&
                        oldCnt <= 1024u && (oldCnt & (oldCnt - 1u)) == 0) {
                        for (uint32_t i = 0; i < oldCnt; ++i) {
                            uint32_t h = 0;
                            if (!heapMem32(oldBase + i * 4u, &h) || h == 0)
                                continue;
                            const bool hdr = lastKnownHeapBase != 0 &&
                                             h >= lastKnownHeapBase &&
                                             h < lastKnownHeapBase + 0x580u;
                            const bool garb = (h & 7u) != 0 ||
                                              (lastKnownHeapBase != 0 &&
                                               h < lastKnownHeapBase);
                            if ((hdr || garb) &&
                                heapMem32Write(oldBase + i * 4u, 0)) {
                                char zline[192];
                                snprintf(zline, sizeof(zline),
                                         "[26E380] rehash bucket %u slot"
                                         " 0x%08X zeroed (was 0x%08X%s)",
                                         i, oldBase + i * 4u, h,
                                         hdr ? ", heap-header address"
                                             : ", garbage address");
                                appendRuntimeLog(zline);
                            }
                        }
                    } else {
                        char rline[192];
                        snprintf(rline, sizeof(rline),
                                 "[26E380] rehash table unreadable"
                                 " (ebx 0x%08X, count %u) -- no scan",
                                 tbl, oldCnt);
                        appendRuntimeLog(rline);
                    }
                    rehashRepairDone = true;
                }
                if (frozenSamples >= 3 &&
                    (strcmp(samplePcFunc, "sub_0026E240") == 0 ||
                     strcmp(sampleFunc, "sub_0026E2E0") == 0) &&
                    moh_26e380_repair_enabled() && g_hb_eax &&
                    *g_hb_eax != 0) {
                    const uint32_t curEax = *g_hb_eax;
                    uint32_t w8 = 0, curNext = 0;
                    char rline[256];
                    const bool hdr =
                        lastKnownHeapBase != 0 &&
                        curEax >= lastKnownHeapBase &&
                        curEax < lastKnownHeapBase + 0x580u;
                    const bool garb =
                        (curEax & 7u) != 0 ||
                        (lastKnownHeapBase != 0 &&
                         curEax < lastKnownHeapBase);
                    /* Round 59 (first 0.19.0 device log,
                     * 2026-12-12): the heap moved to 0x00F90000
                     * under the new runtime layout, so the same
                     * bogus node family now lands at heap+0x7E --
                     * INSIDE the header region. The round-30 gate
                     * (!hdr && garb) therefore declined, the
                     * register-cut fallback declined on MEM32(8),
                     * and the rehash self-loop spun ~586 s at
                     * icall 14008. A misaligned self-looping
                     * cursor cannot be a real string node wherever
                     * it sits, and the guest loop itself stomps
                     * MEM32(cursor) every iteration, so the memory
                     * cut is no worse -- provided the 4-byte write
                     * cannot reach the bin heads / lock slot at
                     * [heap+0x180, heap+0x584). If it would, fall
                     * back to retrying the register cut each beat
                     * instead of latching a decline. */
                    const bool writeHitsBins =
                        hdr && curEax + 4u > lastKnownHeapBase + 0x180u &&
                        curEax < lastKnownHeapBase + 0x584u;
                    if (garb && !writeHitsBins &&
                        heapMem32(curEax, &curNext) &&
                        curNext == curEax) {
                        /* Self-looping garbage node: memory cut,
                         * retried every frozen beat (see above). */
                        const bool wrote = heapMem32Write(curEax, 0);
                        if (!rehashMemCutLogged) {
                            rehashMemCutLogged = true;
                            char btxt[32];
                            uint32_t hashField = 0, oc = 0;
                            (void)heapMem32(curEax + 8u, &hashField);
                            if (g_hb_ebx && *g_hb_ebx != 0 &&
                                heapMem32(*g_hb_ebx + 8u, &oc) &&
                                oc != 0 && oc <= 1024u &&
                                (oc & (oc - 1u)) == 0)
                                snprintf(btxt, sizeof(btxt), "%u",
                                         hashField & (2u * oc - 1u));
                            else
                                snprintf(btxt, sizeof(btxt), "?");
                            snprintf(rline, sizeof(rline),
                                     "[26E380] rehash cursor 0x%08X"
                                     " self-loop (garbage%s) -- memory"
                                     " cut%s, retrying each beat (new"
                                     " bucket %s)",
                                     curEax,
                                     hdr ? ", heap-header" : "",
                                     wrote ? "" : " FAILED (no write)",
                                     btxt);
                            appendRuntimeLog(rline);
                        }
                    } else if (garb && writeHitsBins &&
                               heapMem32(curEax, &curNext) &&
                               curNext == curEax) {
                        /* Round 59: memory cut would stomp bin
                         * heads/lock; retry the register cut every
                         * frozen beat instead of declining once. */
                        *g_hb_eax = 0;
                        if (!rehashCursorLogged) {
                            rehashCursorLogged = true;
                            snprintf(rline, sizeof(rline),
                                     "[26E380] rehash cursor 0x%08X"
                                     " self-loop (garbage, heap-header,"
                                     " write would hit bins) --"
                                     " register cut, retrying each beat",
                                     curEax);
                            appendRuntimeLog(rline);
                        }
                    } else if (!rehashCursorLogged) {
                        if (heapMem32(8u, &w8) && w8 == 0 &&
                            heapMem32(curEax, &curNext)) {
                            rehashCursorLogged = true;
                            *g_hb_eax = 0;
                            snprintf(rline, sizeof(rline),
                                     "[26E380] rehash cursor 0x%08X"
                                     " (next 0x%08X%s) -- register"
                                     " cut, new bucket 0 only",
                                     curEax, curNext,
                                     curNext == curEax
                                         ? ", self-loop"
                                         : "");
                            appendRuntimeLog(rline);
                        } else {
                            rehashCursorLogged = true;
                            snprintf(rline, sizeof(rline),
                                     "[26E380] rehash cursor 0x%08X"
                                     " cut DECLINED (MEM32(8) != 0"
                                     " -- new bucket unknown);"
                                     " slots above still zeroed",
                                     curEax);
                            appendRuntimeLog(rline);
                        }
                    }
                }
                /* Round 31: the sub_001B9FC5 free-list insert freeze.
                 * The 10:03 log's breakthrough (rehash completed,
                 * icall 14050 -> 14407) ends in a NEW freeze at icall
                 * 14407 (~263 s, 30 beats): the thread spins in
                 * sub_001B9FC5 (loop loc_001B9FF4, recomp_0012.c:55155-
                 * 55159; sampled PCs +0x4B0-0x4EC map to lines
                 * 55157-55162) under caller sub_001BA030 (frameLR
                 * 0x001BB9A8, a vtable-destructor in the 001BB993
                 * family), holding a new CS 0x81000050 at depth 1
                 * while worker 1010 waits on it. Registers: eax=
                 * 0xC1C488CA, ecx=0x83911200, edx=0xFFFFFFFF.
                 *
                 * What these functions are (recomp_0012.c): 001BA030
                 * is the game's free(): it takes the pointer being
                 * freed, computes the block (ebx = ptr-16), looks up
                 * the bin head in the global 64-entry table at
                 * 0x5247F8 by (MEM8(block+2) & 0x3F), enters the heap
                 * lock (sub_001C01C3; blocked_caller 0x001C01D1 is
                 * the return inside it), unlinks neighbouring free
                 * blocks for coalescing (tests the 0x40 "in free
                 * list" bit at +3, writes 'BO' 0x424F), then calls
                 * 001B9FC5 to insert the block into the free list.
                 * 001B9FC5 inserts block ecx into the ADDRESS-
                 * ORDERED doubly-linked free list: links at +0x10
                 * (successor, higher address) and +0x14 (predecessor,
                 * lower address), the bin head holding first at +0x20
                 * and last at +0x24, with the sentinel at head+0x10
                 * (its +0x10 is first, its +0x14 is last). It picks
                 * a direction from the midpoint of [first, last]:
                 * ecx <= midpoint walks +0x10 from first (loc_001B9FF4:
                 * esi = MEM32(esi+0x10); while (ecx > esi) repeat),
                 * ecx > midpoint walks +0x14 from last (loc_001B9FE8).
                 * The loop has NO null check -- it exits only when it
                 * loads a node whose address is on the far side of
                 * ecx (or the sentinel, which a healthy list keeps
                 * above every block). At the freeze ecx=0x83911200
                 * <= mid=0xC1C488CA, so the thread is in the +0x10
                 * walk; edx=-1 is the cdq of (last-first), i.e. the
                 * head's range is INVERTED (last < first), and the
                 * midpoint 0xC1C488CA is nowhere near any block --
                 * the head's first/last fields are corrupt (or the
                 * bin byte is wrong and this is the wrong bin's head).
                 *
                 * This is NOT the CRT heap's bin-0 flink the auditor
                 * reports at the same instant (bin 0 flink 0x00F801B6,
                 * +12 corrupt bins): the auditor walks the CRT heap
                 * (0x00F81000, 128 bins at +0x180, links at +0/+4)
                 * while 001B9FC5 walks the GAME heap's address-ordered
                 * list (64-bin global table at 0x5247F8, links at
                 * +0x10/+0x14, blocks at 0x839xxxxx). Two different
                 * heaps, same 0x00F800xx garbage family -- the
                 * corruption writer sprays both. The 002BED7C frameLR
                 * samples (11x) are the EARLIER allocator phase
                 * (002BED7C is the game's malloc wrapper calling
                 * sub_001F2CC5), not this freeze.
                 *
                 * The repair traces the walk's chain live from the
                 * head (bin from MEM8(block+2), head from the table,
                 * first/last from head+0x20/+0x24), bounded 64 with
                 * a visited set, mirroring the game's walk exactly
                 * (exit when a node reaches the far side of the
                 * block). If the trace finds a cycle, the MEMORY cut
                 * re-points the back edge (the link closing the cycle)
                 * to a terminator the walk already handles: the last
                 * node (if on the far side of the block), else the
                 * sentinel (if on the far side), else the block itself
                 * (self-cut: the walk exits at once with esi=block;
                 * the insert then splices it in, leaving a self-loop
                 * the same repair fixes on the next freeze -- kick the
                 * can, clearly logged). The cut is once per episode:
                 * unlike the rehash cut (round 30), this loop only
                 * READS links, so a cut on a chain the walk revisits
                 * (a cycle) lands permanently. A linear walk into
                 * garbage never revisits the cut point, so for a
                 * non-cyclic trace the REGISTER cut is the fallback:
                 * it writes the walk cursor (esi for +0x10, edi for
                 * +0x14, via the g_hb_esi/g_hb_edi hand-over) to the
                 * terminator's predecessor, so the walk's next load
                 * returns the terminator and exits; it retries every
                 * frozen beat (the loop overwrites the cursor each
                 * iteration, same race as the 26E380 register cut)
                 * and is skipped for a few beats after a memory cut
                 * to let that land. Both cuts validate the terminator
                 * live (far side of the block, 4-aligned, not in the
                 * traced chain, predecessor link readable) and never
                 * write into a bin head, the CRT heap header, or the
                 * head struct. If the trace terminates normally the
                 * walk should have exited on its own, so no cut fires
                 * -- the diagnostic alone decides the next round.
                 * RECOMP_1B9FC5_REPAIR=0 disables it
                 * (diagnostic-only). */
                static bool b9fc5DiagLogged = false;
                static bool b9fc5MemCutDone = false;
                static bool b9fc5RegCutLogged = false;
                /* Round 36: post-cut liveness latch -- which
                 * episode the cuts last fired for, and how many
                 * times each fired. Keyed on (block, mid), NOT
                 * cleared by the frozenSamples==0 reset below:
                 * worker icalls reset frozenSamples mid-episode
                 * (rounds 32/33), which would clear the latch
                 * exactly when the post-cut beats need it. A
                 * stale latch is harmless: the live block below
                 * only runs when the current block/mid match it,
                 * and the next cut overwrites it. */
                static uint32_t b9fc5CutBlock = 0;
                static uint32_t b9fc5CutMid = 0;
                static uint32_t b9fc5CutBack = 0;
                static uint32_t b9fc5CutLinkOff = 0;
                static uint32_t b9fc5CutTerm = 0;
                static uint32_t b9fc5CutPred = 0;
                static bool b9fc5CutAsc = false;
                static uint32_t b9fc5MemCutCount = 0;
                static uint32_t b9fc5RegCutCount = 0;
                if (frozenSamples == 0) {
                    b9fc5DiagLogged = false;
                    b9fc5MemCutDone = false;
                    b9fc5RegCutLogged = false;
                }
                if (frozenSamples >= 3 &&
                    (strcmp(samplePcFunc, "sub_001B9FC5") == 0 ||
                     strcmp(sampleFunc, "sub_001BA030") == 0) &&
                    moh_1b9fc5_repair_enabled() && g_hb_ecx &&
                    g_hb_eax) {
                    const uint32_t block = *g_hb_ecx;
                    const uint32_t mid = *g_hb_eax;
                    const uint32_t curEdx =
                        g_hb_edx ? *g_hb_edx : 0;
                    if (block != 0 && (block & 3u) == 0) {
                        uint32_t hdr0 = 0;
                        uint32_t head = 0, first = 0, last = 0;
                        bool headOk = false;
                        uint32_t bin = 0;
                        if (heapMem32(block, &hdr0)) {
                            bin = (hdr0 >> 16) & 0x3Fu;
                            headOk =
                                heapMem32(0x5247F8u + bin * 4u, &head) &&
                                head != 0 &&
                                heapMem32(head + 0x20u, &first) &&
                                heapMem32(head + 0x24u, &last);
                        }
                        const uint32_t sentinel = head + 0x10u;
                        /* Direction the game took: ecx <= midpoint
                         * walks +0x10 from first, else +0x14 from
                         * last. The walk exits when a node reaches
                         * the far side of the block. */
                        const bool asc = block <= mid;
                        const uint32_t linkOff = asc ? 0x10u : 0x14u;
                        const uint32_t predOff = asc ? 0x14u : 0x10u;
                        const uint32_t start = asc ? first : last;
                        uint32_t visited[64];
                        uint32_t nvis = 0;
                        uint32_t cur = start;
                        int cyc = 0, term = 0, unrd = 0, toolong = 0;
                        uint32_t repeat = 0, badNode = 0;
                        if (headOk) {
                            while (nvis < 64u) {
                                if (asc ? (cur >= block)
                                        : (cur <= block)) {
                                    term = 1;
                                    break;
                                }
                                uint32_t i = 0;
                                for (; i < nvis; ++i)
                                    if (visited[i] == cur)
                                        break;
                                if (i < nvis) {
                                    cyc = 1;
                                    repeat = cur;
                                    break;
                                }
                                if ((cur & 3u) != 0) {
                                    unrd = 1;
                                    badNode = cur;
                                    break;
                                }
                                visited[nvis++] = cur;
                                uint32_t nx = 0;
                                if (!heapMem32(cur + linkOff, &nx)) {
                                    unrd = 1;
                                    badNode = cur;
                                    break;
                                }
                                cur = nx;
                            }
                            if (!cyc && !term && !unrd &&
                                nvis >= 64u)
                                toolong = 1;
                        }
                        if (!b9fc5DiagLogged) {
                            b9fc5DiagLogged = true;
                            char dline[512];
                            if (!headOk) {
                                snprintf(dline, sizeof(dline),
                                         "[1B9FC5] bin %u head"
                                         " unreadable (block 0x%08X,"
                                         " mid 0x%08X) -- no trace",
                                         bin, block, mid);
                            } else {
                                int n = snprintf(
                                    dline, sizeof(dline),
                                    "[1B9FC5] bin %u head 0x%08X"
                                    " first 0x%08X last 0x%08X"
                                    " sentinel 0x%08X block 0x%08X"
                                    " mid 0x%08X edx 0x%08X dir %s"
                                    " range %s -- chain %s: %u nodes [",
                                    bin, head, first, last, sentinel,
                                    block, mid, curEdx,
                                    asc ? "+0x10" : "+0x14",
                                    (int32_t)(last - first) < 0
                                        ? "inverted"
                                        : "ok",
                                    cyc     ? "cycle"
                                    : term    ? "terminates"
                                    : unrd    ? "garbage"
                                    : toolong ? "too long"
                                              : "?",
                                    nvis);
                                for (uint32_t i = 0;
                                     i < nvis && i < 8u; ++i)
                                    n += snprintf(
                                        dline + n, sizeof(dline) - n,
                                        "%s0x%08X", i ? " " : "",
                                        visited[i]);
                                if (nvis > 8u)
                                    n += snprintf(dline + n,
                                                  sizeof(dline) - n,
                                                  " ...");
                                n += snprintf(dline + n,
                                              sizeof(dline) - n, "]");
                                if (cyc)
                                    n += snprintf(dline + n,
                                                  sizeof(dline) - n,
                                                  " repeat 0x%08X",
                                                  repeat);
                                if (unrd)
                                    n += snprintf(dline + n,
                                                  sizeof(dline) - n,
                                                  " bad 0x%08X",
                                                  badNode);
                                (void)n;
                            }
                            appendRuntimeLog(dline);
                        }
                        /* Terminator: a node the walk already
                         * handles -- on the far side of the block,
                         * 4-aligned, not in the traced chain, with a
                         * readable predecessor link (the insert reads
                         * it right after the exit). Last first, then
                         * the sentinel, then the block itself
                         * (self-cut, see above). */
                        uint32_t termNode = 0;
                        int termKind = 0; /* 1=last 2=sentinel 3=self */
                        if (headOk && (cyc || unrd)) {
                            uint32_t far = asc ? last : first;
                            const bool farSide =
                                asc ? (far >= block) : (far <= block);
                            bool farInChain = false;
                            for (uint32_t i = 0; i < nvis; ++i)
                                if (visited[i] == far)
                                    farInChain = true;
                            uint32_t farPred = 0;
                            if (farSide && (far & 3u) == 0 &&
                                !farInChain &&
                                heapMem32(far + predOff, &farPred)) {
                                termNode = far;
                                termKind = 1;
                            } else if ((asc ? (sentinel >= block)
                                           : (sentinel <= block))) {
                                bool senInChain = false;
                                for (uint32_t i = 0; i < nvis; ++i)
                                    if (visited[i] == sentinel)
                                        senInChain = true;
                                uint32_t senPred = 0;
                                if (!senInChain &&
                                    heapMem32(sentinel + predOff,
                                            &senPred)) {
                                    termNode = sentinel;
                                    termKind = 2;
                                }
                            }
                            if (termNode == 0) {
                                /* Self-cut: the block itself is the
                                 * terminator (block >= block). Only
                                 * when its far-side link is a known
                                 * list node, so the insert's edi/esi
                                 * after the exit is valid. */
                                uint32_t selfFar = 0;
                                if (heapMem32(block + predOff,
                                              &selfFar) &&
                                    (selfFar & 3u) == 0) {
                                    bool selfOk = false;
                                    if (selfFar == first ||
                                        selfFar == last ||
                                        selfFar == sentinel)
                                        selfOk = true;
                                    for (uint32_t i = 0;
                                         i < nvis && !selfOk; ++i)
                                        if (visited[i] == selfFar)
                                            selfOk = true;
                                    if (selfOk) {
                                        termNode = block;
                                        termKind = 3;
                                    }
                                }
                            }
                        }
                        /* Round 32: the no-terminator cycle (10:35
                         * log). The trace proved a 5-node cycle with
                         * every node below the block (0x83911200):
                         * [0x00000310 0x81048BA0 0x83844ABC
                         * 0x83890E84 0x81000020] repeat 0x00000310.
                         * last (0x83890E84) and the sentinel are both
                         * IN the cycle, so neither can terminate the
                         * walk; and the block itself failed the
                         * self-cut validation above because its
                         * far-side link MEM32(block+0x14) is stale --
                         * free() never writes the block's free-list
                         * links before the insert, so it is not a
                         * known list node, and the insert's
                         * MEM32(edi+0x10)=block after the exit would
                         * be a wild write.
                         *
                         * Why the walk cannot exit on its own: the
                         * forward (+0x10) walk exits only when it
                         * loads a node >= block (loc_001B9FF4:
                         * esi=MEM32(esi+0x10); while (ecx > esi)
                         * repeat -- recomp_0012.c:55157-55162, so
                         * the exit test is ecx <= esi, NOT
                         * strictly-greater: loading the block itself
                         * DOES exit). Every node in the cycle is
                         * below the block, and the direction was
                         * chosen wrong: first (0x00000310) is
                         * garbage, so (last-first) is negative as a
                         * signed 32-bit value, cdq sets edx=-1, and
                         * the signed halving yields the garbage
                         * midpoint 0xC1C488CA, above every real
                         * block -- so the walk went forward when it
                         * should have gone backward (a backward walk
                         * from last exits at once: last < block). A
                         * null terminator is NOT an option: this
                         * walk has no null test, so loading
                         * MEM32(0+0x10) would fault. A node from
                         * ANOTHER bin is NOT an option either: the
                         * insert splices the block between the exit
                         * node's neighbours, so it would corrupt
                         * that bin's list.
                         *
                         * The safe cut for this shape, three writes,
                         * once per episode, in this order:
                         *  (1) stage the insert's far-side link:
                         *      MEM32(block+0x14) = pred, the highest
                         *      validated chain node below the block
                         *      (0x83890E84 here). The block's +0x14
                         *      is stale, and the insert reads it as
                         *      edi right after the exit, then writes
                         *      MEM32(edi+0x10)=block -- so it must
                         *      be a known node in THIS bin first.
                         *  (2) repair the head's range:
                         *      MEM32(head+0x20) = lowest (the lowest
                         *      validated chain node) and
                         *      MEM32(head+0x24) = block (the new
                         *      highest). These ARE the sentinel's
                         *      links (sentinel=head+0x10, so
                         *      head+0x20=sentinel+0x10=first and
                         *      head+0x24=sentinel+0x14=last) -- the
                         *      same fields the game's own insert
                         *      writes on every end-insert, now set
                         *      to their semantically correct values.
                         *  (3) break the cycle: MEM32(pred+0x10) =
                         *      block -- the back edge (last's next,
                         *      which pointed at the sentinel). The
                         *      walk's next lap loads the block and
                         *      exits (block <= block). A seq-cst
                         *      fence sits between the preparatory
                         *      writes and (3): the walk can only
                         *      reach the block through (3), so (1)
                         *      and (2) must be visible first.
                         * Without (2), the midpoint stays
                         * garbage-high and every future walk in this
                         * bin goes forward into the block's
                         * self-loop (below) -- a freeze this repair
                         * could not then fix, because a block
                         * self-loop's back edge is the block itself.
                         * With (2), the midpoint is
                         * (lowest+block)/2, future walks take the
                         * correct direction, and the next insert
                         * that exits at the block rewrites the
                         * block's links, healing the self-loop.
                         * The insert leaves the block self-looped
                         * (MEM32(block+0x10)=esi=block and
                         * MEM32(block+0x14)=block -- loc_001B9FFE
                         * with esi=block); that is unavoidable --
                         * no node above the block exists in this
                         * bin, so the walk can only exit at the
                         * block itself. Residual window, stated
                         * honestly: a later free in this bin of a
                         * block with address in (midpoint, block)
                         * takes the backward walk and spins on the
                         * block's self-looped +0x14; the same trace
                         * will diagnose it and the next round can
                         * add a post-insert fixup of the block's
                         * links. The head lock byte (+0x38), the
                         * table pointer and the head address itself
                         * are never touched. Validated nodes only:
                         * a chain node counts as a free-list block
                         * when MEM16(node)==0x4246 ('FB', written
                         * by the insert itself) and
                         * (MEM8(node+2)&0x3F)==bin, 4-aligned,
                         * below the block, and >= 0x80000000 (the
                         * game-heap range -- this also rejects the
                         * garbage first 0x310 and the sentinel,
                         * whose "header" is the head struct
                         * itself). Ascending walk only -- a
                         * descending no-terminator cycle falls
                         * through to the DECLINED branch below. */
                        if (headOk && cyc && asc && termNode == 0 &&
                            !b9fc5MemCutDone) {
                            uint32_t pred = 0, lowest = 0;
                            for (uint32_t i = 0; i < nvis; ++i) {
                                const uint32_t node = visited[i];
                                if (node == sentinel ||
                                    node == head ||
                                    (node & 3u) != 0 ||
                                    node < 0x80000000u ||
                                    node >= block)
                                    continue;
                                uint32_t hw = 0;
                                if (!heapMem32(node, &hw))
                                    continue;
                                if ((hw & 0xFFFFu) != 0x4246u)
                                    continue;
                                if (((hw >> 16) & 0x3Fu) != bin)
                                    continue;
                                if (lowest == 0 || node < lowest)
                                    lowest = node;
                                if (node > pred)
                                    pred = node;
                            }
                            if (pred != 0 && lowest != 0 &&
                                pred < block && lowest <= pred) {
                                const bool staged =
                                    heapMem32Write(block + predOff,
                                                   pred);
                                const bool headFixed =
                                    staged &&
                                    heapMem32Write(head + 0x20u,
                                                   lowest) &&
                                    heapMem32Write(head + 0x24u,
                                                   block);
                                std::atomic_thread_fence(
                                    std::memory_order_seq_cst);
                                const bool cut =
                                    headFixed &&
                                    heapMem32Write(pred + linkOff,
                                                   block);
                                b9fc5MemCutDone = true;
                                char cline[512];
                                if (cut) {
                                    snprintf(
                                        cline, sizeof(cline),
                                        "[1B9FC5] self-cut: staged"
                                        " block+0x14=0x%08X, head"
                                        " first 0x%08X last"
                                        " 0x%08X, back edge"
                                        " 0x%08X -> block 0x%08X"
                                        " -- memory cut + head"
                                        " repair",
                                        pred, lowest, block, pred,
                                        block);
                                } else {
                                    snprintf(
                                        cline, sizeof(cline),
                                        "[1B9FC5] self-cut DECLINED"
                                        " (write failed: staged=%d"
                                        " head=%d cut=%d)",
                                        staged ? 1 : 0,
                                        headFixed ? 1 : 0,
                                        cut ? 1 : 0);
                                }
                                appendRuntimeLog(cline);
                            } else {
                                b9fc5MemCutDone = true;
                                char cline[256];
                                snprintf(
                                    cline, sizeof(cline),
                                    "[1B9FC5] self-cut DECLINED"
                                    " (no validated pred/lowest:"
                                    " pred 0x%08X lowest 0x%08X,"
                                    " %u nodes traced)",
                                    pred, lowest, nvis);
                                appendRuntimeLog(cline);
                            }
                        }
                        /* Memory cut (cycle only -- a linear walk
                         * into garbage never revisits the cut point):
                         * re-point the back edge to the terminator.
                         * The back edge is the last traced node's
                         * link (cycle: it points at the repeat; the
                         * walk revisits it every lap). Never write
                         * into the head struct, the sentinel, or the
                         * CRT heap header.
                         * Round 33: retried EVERY frozen beat, not
                         * once per episode. The round-32 log proved
                         * the once-per-episode latch is defeated by
                         * the global icall counter: worker threads
                         * advance icall (+43) while the render thread
                         * is still frozen, which resets frozenSamples
                         * and re-arms the latch, so the cut fired
                         * twice in one episode -- and the first cut
                         * did not unblock the walk (the trace re-read
                         * [back+linkOff] live at the second cut and
                         * still found the self-loop). No guest writer
                         * (the walk is read-only -- recomp_0012.c
                         * loc_001B9FE8/loc_001B9FF4 -- and the
                         * insert's five writes never touch the back
                         * edge for this exit) and no heartbeat writer
                         * can revert it, so the log cannot say whether
                         * the first write failed to land or was
                         * reverted. The cut now verifies itself: after
                         * the store it re-reads the slot and logs the
                         * value (STALE if it is not the terminator),
                         * so the next log distinguishes "write did not
                         * stick" from "write reverted later". The
                         * write is idempotent (same address, same
                         * value), so retrying is safe.
                         * Round 35: the 13:23 log proved the retry
                         * works -- the back-edge cut fired twice for
                         * block 0x83910980 with verify 0x81048BA0
                         * both times, and the second cut unblocked
                         * the walk (game to 14512). Why the first
                         * verified write did not unblock it is still
                         * NOT proven: MEM32 is volatile (the walk
                         * reloads [back+linkOff] every lap), the
                         * write and the walk share one mapping
                         * (heapMem32Write and MEM32 both use
                         * xbox_GetMemoryOffset()), the walk is
                         * read-only, and the insert's five writes
                         * never touch the back edge for this exit
                         * (esi is 0x83844ABC, not the block) -- so
                         * no writer can revert it and no cached load
                         * can miss it, yet the log shows the walk
                         * frozen ~8 s after a verified write. The
                         * remaining candidates are a cursor register
                         * loaded before the cut (refuted as the sole
                         * mechanism: the volatile load reloads the
                         * address every lap) and the render thread
                         * not executing loop loads in that window
                         * (samples in pthread_getspecific/emutls are
                         * consistent with time in the TLS path, not
                         * proof). The fix is both channels live every
                         * beat: this retry, plus the register cut
                         * below, un-starved -- the log will show
                         * which one unblocks the next freeze.
                         * The round-32 self-cut (termNode==0) is a separate block
                         * above and stays once per episode: it rewrites
                         * head first/last, which must not repeat after
                         * the free completes. */
                        if (headOk && cyc && termNode != 0) {
                            const uint32_t back = visited[nvis - 1];
                            const bool backOk =
                                back != 0 && back != sentinel &&
                                back != head &&
                                !(back >= head && back < head + 0x28u) &&
                                !(lastKnownHeapBase != 0 &&
                                  back + linkOff >= lastKnownHeapBase &&
                                  back + linkOff <
                                      lastKnownHeapBase + 0x580u);
                            uint32_t verify = 0;
                            const bool wrote =
                                backOk &&
                                heapMem32Write(back + linkOff,
                                               termNode) &&
                                heapMem32(back + linkOff, &verify);
                            if (wrote) {
                                b9fc5MemCutDone = true;
                                /* Round 36: latch the cut episode
                                 * for the post-cut liveness block
                                 * below (new episode resets the
                                 * counts; same episode accumulates).
                                 * back/linkOff/term are the slot the
                                 * walk must read next. */
                                if (block != b9fc5CutBlock ||
                                    mid != b9fc5CutMid) {
                                    b9fc5CutBlock = block;
                                    b9fc5CutMid = mid;
                                    b9fc5CutBack = back;
                                    b9fc5CutLinkOff = linkOff;
                                    b9fc5CutTerm = termNode;
                                    b9fc5CutAsc = asc;
                                    b9fc5CutPred = 0;
                                    b9fc5MemCutCount = 0;
                                    b9fc5RegCutCount = 0;
                                }
                                ++b9fc5MemCutCount;
                                char cline[256];
                                snprintf(cline, sizeof(cline),
                                         "[1B9FC5] back edge 0x%08X"
                                         " -> 0x%08X (terminator %s)"
                                         " -- memory cut (verify"
                                         " 0x%08X%s)",
                                         back, termNode,
                                         termKind == 1   ? "last"
                                         : termKind == 2 ? "sentinel"
                                                         : "self",
                                         verify,
                                         verify == termNode ? ""
                                                            : " STALE");
                                appendRuntimeLog(cline);
                            } else if (!b9fc5MemCutDone) {
                                char cline[256];
                                snprintf(cline, sizeof(cline),
                                         "[1B9FC5] back edge 0x%08X"
                                         " memory cut DECLINED (%s)",
                                         back,
                                         backOk ? "no write"
                                                : "back edge unsafe");
                                appendRuntimeLog(cline);
                                b9fc5MemCutDone = true;
                            }
                        } else if (headOk && (cyc || unrd) &&
                                   termNode == 0 &&
                                   !b9fc5MemCutDone) {
                            b9fc5MemCutDone = true;
                            char cline[256];
                            snprintf(cline, sizeof(cline),
                                     "[1B9FC5] cut DECLINED (no"
                                     " terminator: last 0x%08X"
                                     " sentinel 0x%08X block 0x%08X)",
                                     last, sentinel, block);
                            appendRuntimeLog(cline);
                        }
                        /* Register-cut fallback: teleport the walk
                         * cursor to the terminator's predecessor, so
                         * the next load returns the terminator and
                         * exits. Only when a real terminator exists
                         * (not the self-cut -- it needs no cursor
                         * move) and the memory cut did not resolve
                         * the freeze (declined, or still frozen after
                         * it fired). Retried every frozen beat; the
                         * loop overwrites the cursor each iteration,
                         * same race as the 26E380 register cut.
                         * Round 35: NO suppression any more -- the
                         * register cut runs every frozen beat
                         * alongside the memory cut. The round-33
                         * one-beat wait starved it: the memory cut
                         * fires at frozenSamples==3, so the register
                         * cut was suppressed at exactly the beat it
                         * could first run; the next beat is either
                         * "walk done" or a frozenSamples reset
                         * (worker icalls advance the global
                         * counter), and when frozenSamples reaches 3
                         * again the memory cut re-fires and
                         * re-suppresses it. The 13:23 log proved it:
                         * no "[1B9FC5] register cut:" line in 11
                         * beats across two episodes, while the
                         * memory cut fired twice. Both cuts are
                         * idempotent and independent (one writes the
                         * list, the other the cursor), so running
                         * both every beat is safe; the memory cut's
                         * verify still distinguishes the channels. */
                        if (headOk && (cyc || unrd || term) &&
                            termNode != 0 && termKind != 3 &&
                            ((asc && g_hb_esi) ||
                             (!asc && g_hb_edi))) {
                            /* pred = terminator's predecessor; the
                             * walk's next load from pred must return
                             * a far-side node, and that node's far
                             * link must be readable (the insert reads
                             * it right after the exit). */
                            uint32_t pred = 0, loaded = 0, farLink = 0;
                            const bool predOk =
                                heapMem32(termNode + predOff, &pred) &&
                                pred != 0 && (pred & 3u) == 0 &&
                                heapMem32(pred + linkOff, &loaded) &&
                                (asc ? (loaded >= block)
                                     : (loaded <= block)) &&
                                (loaded & 3u) == 0 &&
                                heapMem32(loaded + predOff, &farLink);
                            if (predOk) {
                                if (asc)
                                    *g_hb_esi = pred;
                                else
                                    *g_hb_edi = pred;
                                /* Round 36: latch the pred for the
                                 * post-cut re-application below (new
                                 * episode resets the counts). */
                                if (block != b9fc5CutBlock ||
                                    mid != b9fc5CutMid) {
                                    b9fc5CutBlock = block;
                                    b9fc5CutMid = mid;
                                    b9fc5CutBack = 0;
                                    b9fc5CutLinkOff = linkOff;
                                    b9fc5CutTerm = termNode;
                                    b9fc5CutAsc = asc;
                                    b9fc5MemCutCount = 0;
                                    b9fc5RegCutCount = 0;
                                }
                                b9fc5CutPred = pred;
                                ++b9fc5RegCutCount;
                                if (!b9fc5RegCutLogged) {
                                    b9fc5RegCutLogged = true;
                                    char rline[256];
                                    snprintf(rline, sizeof(rline),
                                             "[1B9FC5] register"
                                             " cut: %s -> pred 0x%08X"
                                             " (next 0x%08X) --"
                                             " retrying each beat",
                                             asc ? "esi" : "edi",
                                             pred, loaded);
                                    appendRuntimeLog(rline);
                                }
                            }
                        }
                        /* Round 36: post-cut liveness. The 14:29
                         * log (round 35 build) proved BOTH cuts
                         * fire -- memory cut verified 0x81048BA0
                         * AND the register cut (first ever) -- yet
                         * the walk was still frozen 5 s later with
                         * identical eax/ecx/esp and the heap lock
                         * still held. The disassembly of the loop
                         * (sub_001B9FC5+0x3BC-0x430) proves the
                         * walk reloads edi from TLS and MEM32
                         * (edi+0x14) from memory EVERY lap (the
                         * load is volatile; the sample PC
                         * 0x2C8A03C is the loop's emutls call for
                         * ecx), so a landed cut MUST unblock it
                         * on the next lap -- unless the thread is
                         * not executing laps at all. The old code
                         * goes silent after the cut lands: the
                         * next beat's trace terminates (the chain
                         * now leads to the terminator), termNode
                         * drops to 0, and neither cut fires again
                         * -- so the log cannot say whether the
                         * cursor moved, the slot reverted, or the
                         * thread stalled. This block runs every
                         * frozen beat while the CURRENT block/mid
                         * still match the latched cut episode: it
                         * logs the LIVE cursor (edi/esi via the
                         * hand-over) and the LIVE back-link slot,
                         * and it re-applies the register cut from
                         * the latched pred after re-validating
                         * live that [pred+linkOff] is still the
                         * terminator (so a stale pred can never
                         * send the walk elsewhere). Read the next
                         * log this way: slot==term and
                         * cursor==back means the thread is not
                         * executing laps; slot reverted to the
                         * self-loop means a writer exists;
                         * cursor==pred/term means the walk exited
                         * and the freeze moved on. */
                        if (b9fc5MemCutCount > 0 &&
                            block == b9fc5CutBlock &&
                            mid == b9fc5CutMid) {
                            const uint32_t liveCur =
                                b9fc5CutAsc
                                    ? (g_hb_esi ? *g_hb_esi : 0)
                                    : (g_hb_edi ? *g_hb_edi : 0);
                            uint32_t liveSlot = 0;
                            const bool slotOk =
                                b9fc5CutBack != 0 &&
                                heapMem32(b9fc5CutBack +
                                              b9fc5CutLinkOff,
                                          &liveSlot);
                            char lline[256];
                            snprintf(lline, sizeof(lline),
                                     "[1B9FC5] live beat: %s"
                                     " 0x%08X slot [0x%08X+0x%02X]"
                                     "=%s0x%08X mem#%u reg#%u",
                                     b9fc5CutAsc ? "esi" : "edi",
                                     liveCur, b9fc5CutBack,
                                     b9fc5CutLinkOff,
                                     slotOk ? "" : "unreadable ",
                                     liveSlot, b9fc5MemCutCount,
                                     b9fc5RegCutCount);
                            appendRuntimeLog(lline);
                            /* Re-apply the register cut from the
                             * latched pred, only while the pred's
                             * link still reads the terminator. */
                            if (b9fc5CutPred != 0) {
                                uint32_t predLink = 0;
                                const bool predStillOk =
                                    heapMem32(b9fc5CutPred +
                                                  b9fc5CutLinkOff,
                                              &predLink) &&
                                    predLink == b9fc5CutTerm;
                                if (predStillOk) {
                                    if (b9fc5CutAsc) {
                                        if (g_hb_esi)
                                            *g_hb_esi = b9fc5CutPred;
                                    } else {
                                        if (g_hb_edi)
                                            *g_hb_edi = b9fc5CutPred;
                                    }
                                    ++b9fc5RegCutCount;
                                }
                            }
                        }
                    }
                }
                /* Round 33: sub_001D2AA0 zero-stride chain walk
                 * (recomp_0013.c:37472-37557, original 0x001D2AA0-
                 * 0x001D2AFE, 94 bytes). Called from sub_001D2B50
                 * (the Release/destructor: if MEM32(object+0x28)!=0
                 * it calls 001D2AA0, then MEM32(object)-=4 and an
                 * indirect call through MEM32(0x37DB6C)); 001D2B50
                 * is called from sub_002D7CA0, which releases the
                 * global object at 0x523624. 001D2AA0 walks a
                 * child-pointer chain: esi=MEM32(arg); each node
                 * header MEM32(esi) splits into high word (compared
                 * to 0xB0000, the releasable-child marker) and low 16
                 * bits edi (child index/stride); advance is
                 * eax=MEM32(esi+edi*4), esi+=edi*4, loop while eax.
                 * The 2026-12-08 11:49 log froze here at icall 14537
                 * (game_frames 3) with eax=0x10010000: the header's
                 * low 16 bits are 0, so edi=0, the advance reads
                 * MEM32(esi+0) -- the header itself, non-zero -- and
                 * esi+=0: a zero-stride self-loop. Sample PCs (shift
                 * +0x20, confirmed by the 57D0, 1D2B50 and 1D2AA0
                 * anchors) resolve to the loop head
                 * (recomp_0013.c:37510, loc_001D2AB2) and the advance
                 * (37546-37549, loc_001D2AEF); no sample ever lands
                 * in the release branch (high word 0x1001 never
                 * equals 0xB0000). ecx=0x83978600 is the object
                 * being released, edx=0x83949B00 another game-heap
                 * object pointer. Same corrupt-chain family as
                 * 26E380/1B9FC5, not a counter wait or a lock (the
                 * deadlock detector's owner record is empty -- an
                 * unbalanced leave -- so its blocked record names no
                 * holder).
                 * The repair writes 0 to the walked node's header
                 * -- the walk's own exit value: the advance then
                 * reads 0 and 001D2AA0 returns, and 001D2B50
                 * continues with the game's own post-walk path.
                 * Gated on the sampler naming the walk (or its
                 * caller), frozen, and the header verified LIVE each
                 * beat (non-zero, low 16 bits zero); declined when
                 * the node is the object itself (001D2B50 later
                 * does MEM32(object)-4, so zeroing the object's
                 * first field would fault), unaligned, unreadable,
                 * or inside the CRT heap header. Retried every
                 * frozen beat (like the round-30 rehash cut) until
                 * the walk advances. Never writes a bin head, the
                 * CRT heap header, the string table, or the 1B9FC5
                 * state. RECOMP_1D2AA0_REPAIR=0 disables it
                 * (diagnostic-only).
                 * Round 35: the node NO LONGER comes from *g_hb_esi.
                 * The 13:23 log proved that snapshot reads 0 while
                 * the walk is frozen with eax=0x10010000
                 * ("[1D2AA0] zero-stride cut DECLINED (node
                 * 0x00000000 ...)") -- the TLS hand-over disagrees
                 * with the walk state for esi, mechanism unknown:
                 * eax/ecx snapshots are live, the walk's esi IS the
                 * global g_esi (recomp_types.h: "#define esi
                 * g_esi", plain TLS global, no RC_REGS_PROLOGUE in
                 * this gen tree), and the hand-over runs on the
                 * render thread just before entry() -- so the
                 * snapshot should be live, and it is not. The node
                 * now comes from the object: 001D2B50 passes the
                 * object as the stack argument (PUSH32(esp, esi)
                 * with esi=object, recomp_0013.c:37644-37647) and
                 * 001D2AA0 loads its cursor from it at entry
                 * (esi=MEM32(eax), eax=MEM32(esp+4)=object,
                 * recomp_0013.c:37486-37489). With stride 0 the
                 * cursor never advances, so the frozen cursor IS
                 * the chain head MEM32(object). The frozen-header
                 * cross-check (hdr == frozen eax) proves the node
                 * is the cursor the walk is on, not just the head:
                 * eax is MEM32(cursor), reloaded every lap at the
                 * loop head (loc_001D2AB2). The TLS snapshot stays
                 * only as a fallback, under the same validation.
                 * Both sources are logged, so the next log decides
                 * whether the snapshot is stale.
                 * Round 38: the 15:51 log REFUTES the round-35
                 * model -- and proves the snapshots are live. The
                 * repair DECLINED with objhead 0 and esi 0 while
                 * the game sat in the walk for 240+ s at icall
                 * 14522. The slots are live (the 1B9FC5 register
                 * cut writes *g_hb_esi and the walk answered; the
                 * eax snapshot is the mid the 1B9FC5 trace
                 * matched), so esi==0 and MEM32(object)==0 are
                 * REAL, not stale reads. The walk loaded esi=0
                 * from a NULL head (MEM32(object)==0 -- the
                 * object's child-array pointer is NULL, itself a
                 * corruption: 001D2B50 only calls the walk when
                 * MEM32(object+0x28)!=0) and spins on MEM32(0):
                 * the loop head reloads eax=MEM32(esi) every lap,
                 * so the frozen eax 0x10010000 IS the null page's
                 * stale word at VA 0 (the 64 MB window starts at
                 * VA 0 and the walk reads it without faulting).
                 * The walk's own exit is MEM32(esi)==0, i.e.
                 * MEM32(0)==0 -- but 001D2B50 then does
                 * MEM32(object)-=4 and dereferences the result,
                 * so zeroing VA 0 alone would fault at
                 * MEM32(0xFFFFFFFC) (NEG1 only covers
                 * base+0x100000000). The fix seeds the object
                 * first: MEM32(object)=0x1004 points the
                 * post-walk code at a zeroed scratch word in the
                 * unused low page (VA 0x1000, below the image at
                 * 0x11000), so it reads esi=0x1000, eax=0 and
                 * calls the release callback with a zero-filled
                 * object; only then is VA 0 zeroed. Order
                 * matters: the walk can exit the instant VA 0 is
                 * zeroed. The cut fires only when the live VA-0
                 * word equals the frozen header and the scratch
                 * reads clean; a dirty scratch blocks it and the
                 * probe line names another address for the next
                 * round. */
                static bool d2aa0DiagLogged = false;
                static bool d2aa0NullProbeLogged = false;
                static bool d2aa0NullNoScratchLogged = false;
                static uint32_t d2aa0CutCount = 0;
                if (frozenSamples == 0) {
                    d2aa0DiagLogged = false;
                    d2aa0NullProbeLogged = false;
                    d2aa0NullNoScratchLogged = false;
                    d2aa0CutCount = 0;
                }
                if (frozenSamples >= 3 &&
                    (strcmp(samplePcFunc, "sub_001D2AA0") == 0 ||
                     strcmp(sampleFunc, "sub_001D2AA0") == 0 ||
                     strcmp(sampleFunc, "sub_001D2B50") == 0) &&
                    moh_1d2aa0_repair_enabled() && g_hb_esi &&
                    g_hb_ecx) {
                    const uint32_t object = *g_hb_ecx;
                    const uint32_t frozenEax =
                        g_hb_eax ? *g_hb_eax : 0;
                    /* Round 35: node from the object (see the
                     * comment above), TLS snapshot only as a
                     * fallback. Both candidates must pass the same
                     * validation: non-zero, 4-aligned, not the
                     * object itself, outside the CRT heap header,
                     * header readable, non-zero, low 16 bits zero
                     * (the zero stride), and equal to the frozen
                     * header the walk just loaded (when the
                     * snapshot is available). */
                    uint32_t objHead = 0, objHdr = 0;
                    const bool objHeadOk =
                        heapMem32(object, &objHead) &&
                        objHead != 0 && (objHead & 3u) == 0 &&
                        objHead != object &&
                        !(lastKnownHeapBase != 0 &&
                          objHead >= lastKnownHeapBase &&
                          objHead < lastKnownHeapBase + 0x580u) &&
                        heapMem32(objHead, &objHdr) &&
                        objHdr != 0 && (objHdr & 0xFFFFu) == 0 &&
                        (frozenEax == 0 || objHdr == frozenEax);
                    const uint32_t snapNode = *g_hb_esi;
                    uint32_t snapHdr = 0;
                    const bool snapOk =
                        snapNode != 0 && (snapNode & 3u) == 0 &&
                        snapNode != object &&
                        !(lastKnownHeapBase != 0 &&
                          snapNode >= lastKnownHeapBase &&
                          snapNode < lastKnownHeapBase + 0x580u) &&
                        heapMem32(snapNode, &snapHdr) &&
                        snapHdr != 0 && (snapHdr & 0xFFFFu) == 0 &&
                        (frozenEax == 0 || snapHdr == frozenEax);
                    const uint32_t node =
                        objHeadOk ? objHead : snapNode;
                    const uint32_t hdr =
                        objHeadOk ? objHdr : snapHdr;
                    const bool nodeOk = objHeadOk || snapOk;
                    const int nodeSrc =
                        objHeadOk ? 1 : (snapOk ? 2 : 0);
                    if (nodeOk) {
                        uint32_t verify = 0;
                        const bool wrote =
                            heapMem32Write(node, 0) &&
                            heapMem32(node, &verify);
                        ++d2aa0CutCount;
                        char dline[256];
                        snprintf(dline, sizeof(dline),
                                 "[1D2AA0] zero-stride cut: node"
                                 " 0x%08X hdr 0x%08X object 0x%08X"
                                 " src %s (verify 0x%08X%s)"
                                 " #%u",
                                 node, hdr, object,
                                 nodeSrc == 1 ? "obj" : "esi",
                                 verify,
                                 !wrote ? " WRITE FAILED"
                                 : verify == 0 ? ""
                                               : " STALE",
                                 d2aa0CutCount);
                        appendRuntimeLog(dline);
                    } else if (objHead == 0 && snapNode == 0 &&
                               frozenEax != 0 &&
                               (frozenEax & 0xFFFFu) == 0) {
                        /* Round 40: null-head case, scratch scan
                         * (round 38's cut never fired: the 18:04
                         * log's probe showed scratch[0x1000] =
                         * 0x00100100, so the hardcoded 0x1004 seed
                         * was blocked by its own clean-scratch gate
                         * and the walk spun ~790 s. The walk only
                         * needs a seed word W with MEM32(W)==0 and
                         * MEM32(W-4)==0: the next call returns at
                         * once (MEM32(W)==0), and 001D2B50's
                         * post-walk MEM32(object)-=4 lands on W-4,
                         * whose word is 0, so the release callback
                         * gets a zero-filled object -- the same
                         * shape round 38 designed for W=0x1004.
                         * Scan W in 0x1004..0x1100 and take the
                         * first qualifying pair; nothing in the
                         * scratch is ever written, so a dirty
                         * [0x1000] can no longer block the cut.
                         * heapMem32 rejects va<4 by design (NULL
                         * guard), so VA 0 is read/written directly
                         * through the memory offset -- the walk
                         * itself reads MEM32(0) every lap without
                         * faulting, so the address is mapped. */
                        const uintptr_t memBase =
                            static_cast<uintptr_t>(0u) +
                            xbox_GetMemoryOffset();
                        uint32_t v0 = 0, o28 = 0;
                        uint32_t stEsi = 0, stRet = 0, stArg = 0;
                        bool v0Ok = false;
                        if (memBase != 0) {
                            memcpy(&v0,
                                   reinterpret_cast<const void*>(
                                       memBase),
                                   sizeof(v0));
                            v0Ok = true;
                        }
                        (void)heapMem32(object + 0x28u, &o28);
                        /* Scratch scan: 65 words, 0x1000..0x1100. */
                        uint32_t scr[65];
                        bool scrOk[65];
                        for (int i = 0; i < 65; ++i) {
                            scr[i] = 0xFFFFFFFFu;
                            scrOk[i] = heapMem32(0x1000u + 4u * (uint32_t)i,
                                                 &scr[i]);
                        }
                        if (g_hb_esp) {
                            const uint32_t sp = *g_hb_esp;
                            (void)heapMem32(sp + 12u, &stEsi);
                            (void)heapMem32(sp + 16u, &stRet);
                            (void)heapMem32(sp + 20u, &stArg);
                        }
                        if (!d2aa0NullProbeLogged) {
                            d2aa0NullProbeLogged = true;
                            char pline[256];
                            snprintf(pline, sizeof(pline),
                                     "[1D2AA0] null-head probe: VA0"
                                     " 0x%08X obj 0x%08X o28 0x%08X"
                                     " scratch[0x1000]=0x%08X"
                                     " [0x1004]=0x%08X stack"
                                     " savedEsi 0x%08X ret 0x%08X"
                                     " arg 0x%08X",
                                     v0, object, o28, scr[0], scr[1],
                                     stEsi, stRet, stArg);
                            appendRuntimeLog(pline);
                            char sline[256];
                            snprintf(sline, sizeof(sline),
                                     "[1D2AA0] null-head scratch:"
                                     " %08X %08X %08X %08X %08X"
                                     " %08X %08X %08X %08X %08X"
                                     " %08X %08X %08X %08X %08X"
                                     " %08X",
                                     scr[0], scr[1], scr[2], scr[3],
                                     scr[4], scr[5], scr[6], scr[7],
                                     scr[8], scr[9], scr[10], scr[11],
                                     scr[12], scr[13], scr[14],
                                     scr[15]);
                            appendRuntimeLog(sline);
                        }
                        uint32_t seedW = 0;
                        for (int i = 1; i < 65; ++i) {
                            if (scrOk[i] && scrOk[i - 1] &&
                                scr[i] == 0 && scr[i - 1] == 0) {
                                seedW = 0x1000u + 4u * (uint32_t)i;
                                break;
                            }
                        }
                        if (v0Ok && v0 == frozenEax && seedW != 0) {
                            bool ok = heapMem32Write(object, seedW);
                            if (memBase != 0)
                                *reinterpret_cast<volatile uint32_t*>(
                                     memBase) = 0;
                            else
                                ok = false;
                            uint32_t vObj = 0, v0b = 0, vW = 0,
                                     vWm4 = 0;
                            const bool verObj =
                                heapMem32(object, &vObj);
                            if (memBase != 0) {
                                memcpy(&v0b,
                                       reinterpret_cast<const void*>(
                                           memBase),
                                       sizeof(v0b));
                            }
                            (void)heapMem32(seedW, &vW);
                            (void)heapMem32(seedW - 4u, &vWm4);
                            ++d2aa0CutCount;
                            char dline[256];
                            snprintf(dline, sizeof(dline),
                                     "[1D2AA0] null-head cut: VA0"
                                     " 0x%08X -> 0, obj head ->"
                                     " 0x%08X (verify obj 0x%08X"
                                     " VA0 0x%08X w 0x%08X"
                                     " w-4 0x%08X%s) #%u",
                                     frozenEax, seedW, vObj, v0b, vW,
                                     vWm4,
                                     !ok ? " WRITE FAILED"
                                     : (verObj && vObj == seedW &&
                                        v0b == 0 && vW == 0 &&
                                        vWm4 == 0)
                                         ? ""
                                         : " STALE",
                                     d2aa0CutCount);
                            appendRuntimeLog(dline);
                        } else if (v0Ok && v0 == frozenEax &&
                                   !d2aa0NullNoScratchLogged) {
                            d2aa0NullNoScratchLogged = true;
                            char dline[256];
                            snprintf(dline, sizeof(dline),
                                     "[1D2AA0] null-head NO SCRATCH:"
                                     " VA0 0x%08X obj 0x%08X no zero"
                                     " pair in 0x1004..0x1100",
                                     v0, object);
                            appendRuntimeLog(dline);
                        }
                    } else if (!d2aa0DiagLogged) {
                        d2aa0DiagLogged = true;
                        const char* why =
                            objHead == 0 ? " objhead unreadable"
                            : objHdr == 0
                                ? " objhead hdr unreadable"
                            : (objHdr & 0xFFFFu) != 0
                                ? " objhead not zero-stride"
                            : frozenEax != 0 && objHdr != frozenEax
                                ? " objhead hdr != frozen eax"
                            : " esi bad";
                        char dline[256];
                        snprintf(dline, sizeof(dline),
                                 "[1D2AA0] zero-stride cut DECLINED"
                                 " (node 0x%08X hdr 0x%08X object"
                                 " 0x%08X esi 0x%08X objhead"
                                 " 0x%08X eax 0x%08X%s)",
                                 node, hdr, object, snapNode, objHead,
                                 frozenEax, why);
                        appendRuntimeLog(dline);
                    }
                }
#else
        snprintf(line, sizeof(line),
                 "Heartbeat: t=+%lld.%03llds runtime_stage=%d render_frames=%llu"
                 " game_frames=%llu esp=0x%08X eax=0x%08X ecx=0x%08X edx=0x%08X",
                 ms / 1000, ms % 1000, g_runtime_stage.load(),
                 g_frames.load(), g_game_frames.load(), esp, eax, ecx, edx);
        appendRuntimeLog(line);
#endif
    }
}
void fatalSignalHandler(int signalNumber, siginfo_t* info, void* rawContext) {
    if (g_crash_logged) _exit(128 + signalNumber);
    g_crash_logged = 1;

    /* Persist the crash marker before attempting the optional /proc snapshot.
     * If snapshot collection stalls or fails, the app still reports the crash. */
    if (g_crash_marker_path[0]) {
        int marker = open(g_crash_marker_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (marker >= 0) {
            static const char crashed[] = "native-crash\\n";
            (void)write(marker, crashed, sizeof(crashed) - 1);
            close(marker);
        }
    }

    const int reportFd = g_crash_report_path[0]
        ? open(g_crash_report_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    g_crash_report_fd = reportFd;
    const int fd = g_log_path[0]
        ? open(g_log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
    if (fd >= 0 || reportFd >= 0) {
            const int outputFd = fd >= 0 ? fd : reportFd;
            static const char prefix[] = "\nFATAL NATIVE SIGNAL: ";
            (void)writeCrashData(outputFd, prefix, sizeof(prefix) - 1);
            writeHexValue(fd, (uintptr_t)signalNumber);
            static const char addressPrefix[] = " fault_addr=0x";
            (void)writeCrashData(outputFd, addressPrefix, sizeof(addressPrefix) - 1);
            writeHexValue(fd, info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0);
            /* Round 6: the guest VA the faulting host address translates
             * to (fault_addr - guest window base). The 15:47 crash faulted
             * at 0x75A6F5445C, which is guest VA 0x7665445C -- a host .so
             * address that leaked into guest code (sub_00151FD0 wrote
             * through it), not a guest mapping. Printing the translation
             * here makes the next crash log say so directly instead of
             * needing the arithmetic by hand. xbox_GetMemoryOffset is a
             * plain global read, safe in a signal handler. */
            static const char guestVaPrefix[] = " fault_guest_va=0x";
            (void)writeCrashData(outputFd, guestVaPrefix, sizeof(guestVaPrefix) - 1);
            {
                const uintptr_t faultAddr =
                    info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
                const uintptr_t memOffset =
                    static_cast<uintptr_t>(xbox_GetMemoryOffset());
                writeHexValue(fd, faultAddr >= memOffset && memOffset != 0
                                  ? faultAddr - memOffset : faultAddr);
            }
            static const char codePrefix[] = " si_code=";
            (void)writeCrashData(outputFd, codePrefix, sizeof(codePrefix) - 1);
            writeHexValue(fd, info ? (uintptr_t)info->si_code : 0);

            /* Round 9: name the aborting thread. The 17:40 SIGABRT
             * (signal 6, status 6) arrived with all-zero guest TLS,
             * so the aborting thread never ran guest code -- but the
             * report carried no thread id and no host backtrace, so
             * WHICH host thread aborted stayed unknown. gettid() is
             * async-signal-safe; the backtrace is best-effort (the
             * handler already does file I/O) and its addresses resolve
             * offline against libmoh_android.so / libc using the
             * dispatcher line's module base -- subtract 1 from each
             * return address before addr2line, as usual. backtrace()
             * is only declared from API 33 (minSdk is 26), so it is
             * resolved once via dlsym at install time and skipped
             * (empty host_bt) on devices where libc lacks it. */
            static const char tidPrefix[] = " abort_tid=0x";
            (void)writeCrashData(outputFd, tidPrefix, sizeof(tidPrefix) - 1);
            writeHexValue(fd, (uintptr_t)syscall(SYS_gettid));
            {
                void* bt[12];
                int nbt = 0;
                if (g_moh_backtrace_fn) nbt = g_moh_backtrace_fn(bt, 12);
                static const char btPrefix[] = " host_bt=";
                (void)writeCrashData(outputFd, btPrefix, sizeof(btPrefix) - 1);
                for (int i = 0; i < nbt; ++i) {
                    if (i) {
                        static const char comma[] = ",";
                        (void)writeCrashData(outputFd, comma, sizeof(comma) - 1);
                    }
                    writeHexValue(fd, (uintptr_t)bt[i]);
                }
            }

#if defined(__aarch64__)
            const ucontext_t* context = static_cast<const ucontext_t*>(rawContext);
            if (context) {
                static const char pcPrefix[] = " pc=0x";
                static const char spPrefix[] = " sp=0x";
                static const char lrPrefix[] = " lr=0x";
                static const char x0Prefix[] = " x0=0x";
                static const char x1Prefix[] = " x1=0x";
                static const char x2Prefix[] = " x2=0x";
                static const char x3Prefix[] = " x3=0x";
                static const char x4Prefix[] = " x4=0x";
                static const char x5Prefix[] = " x5=0x";
                static const char x6Prefix[] = " x6=0x";
                static const char x7Prefix[] = " x7=0x";
                static const char x8Prefix[] = " x8=0x";
                static const char x9Prefix[] = " x9=0x";
                static const char x10Prefix[] = " x10=0x";
                static const char x11Prefix[] = " x11=0x";
                static const char x12Prefix[] = " x12=0x";
                static const char x13Prefix[] = " x13=0x";
                static const char x14Prefix[] = " x14=0x";
                static const char x15Prefix[] = " x15=0x";
                static const char x16Prefix[] = " x16=0x";
                static const char x17Prefix[] = " x17=0x";
                static const char x18Prefix[] = " x18=0x";
                static const char x19Prefix[] = " x19=0x";
                static const char x20Prefix[] = " x20=0x";
                static const char x21Prefix[] = " x21=0x";
                static const char x22Prefix[] = " x22=0x";
                static const char x23Prefix[] = " x23=0x";
                static const char x24Prefix[] = " x24=0x";
                static const char x25Prefix[] = " x25=0x";
                static const char x26Prefix[] = " x26=0x";
                static const char x27Prefix[] = " x27=0x";
                static const char x28Prefix[] = " x28=0x";
                static const char x29Prefix[] = " x29=0x";
                (void)writeCrashData(outputFd, pcPrefix, sizeof(pcPrefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.pc);
                (void)writeCrashData(outputFd, spPrefix, sizeof(spPrefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.sp);
                (void)writeCrashData(outputFd, lrPrefix, sizeof(lrPrefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[30]);
                (void)writeCrashData(outputFd, x0Prefix, sizeof(x0Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[0]);
                (void)writeCrashData(outputFd, x1Prefix, sizeof(x1Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[1]);
                (void)writeCrashData(outputFd, x2Prefix, sizeof(x2Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[2]);
                (void)writeCrashData(outputFd, x3Prefix, sizeof(x3Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[3]);
                (void)writeCrashData(outputFd, x4Prefix, sizeof(x4Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[4]);
                (void)writeCrashData(outputFd, x5Prefix, sizeof(x5Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[5]);
                (void)writeCrashData(outputFd, x6Prefix, sizeof(x6Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[6]);
                (void)writeCrashData(outputFd, x7Prefix, sizeof(x7Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[7]);
                (void)writeCrashData(outputFd, x8Prefix, sizeof(x8Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[8]);
                (void)writeCrashData(outputFd, x9Prefix, sizeof(x9Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[9]);
                (void)writeCrashData(outputFd, x10Prefix, sizeof(x10Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[10]);
                (void)writeCrashData(outputFd, x11Prefix, sizeof(x11Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[11]);
                (void)writeCrashData(outputFd, x12Prefix, sizeof(x12Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[12]);
                (void)writeCrashData(outputFd, x13Prefix, sizeof(x13Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[13]);
                (void)writeCrashData(outputFd, x14Prefix, sizeof(x14Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[14]);
                (void)writeCrashData(outputFd, x15Prefix, sizeof(x15Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[15]);
                (void)writeCrashData(outputFd, x16Prefix, sizeof(x16Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[16]);
                (void)writeCrashData(outputFd, x17Prefix, sizeof(x17Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[17]);
                (void)writeCrashData(outputFd, x18Prefix, sizeof(x18Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[18]);
                (void)writeCrashData(outputFd, x19Prefix, sizeof(x19Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[19]);
                (void)writeCrashData(outputFd, x20Prefix, sizeof(x20Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[20]);
                (void)writeCrashData(outputFd, x21Prefix, sizeof(x21Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[21]);
                (void)writeCrashData(outputFd, x22Prefix, sizeof(x22Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[22]);
                (void)writeCrashData(outputFd, x23Prefix, sizeof(x23Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[23]);
                (void)writeCrashData(outputFd, x24Prefix, sizeof(x24Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[24]);
                (void)writeCrashData(outputFd, x25Prefix, sizeof(x25Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[25]);
                (void)writeCrashData(outputFd, x26Prefix, sizeof(x26Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[26]);
                (void)writeCrashData(outputFd, x27Prefix, sizeof(x27Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[27]);
                (void)writeCrashData(outputFd, x28Prefix, sizeof(x28Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[28]);
                (void)writeCrashData(outputFd, x29Prefix, sizeof(x29Prefix) - 1);
                writeHexValue(fd, (uintptr_t)context->uc_mcontext.regs[29]);
                /* Do not dereference the interrupted SP in a signal handler.
                 * The stack may be the cause of the fault or may no longer be
                 * mapped; a second SIGSEGV here destroys the original report. */
                static const char stackNote[] = " stack_words=(not-read; unsafe in signal handler)";
                (void)writeCrashData(outputFd, stackNote, sizeof(stackNote) - 1);
#if defined(MOH_GENERATED_RECOMP_LINKED)
                static const char guestPrefix[] = " guest_x86{eax=0x";
                static const char ecxPrefix[] = " ecx=0x";
                static const char edxPrefix[] = " edx=0x";
                static const char ebxPrefix[] = " ebx=0x";
                static const char esiPrefix[] = " esi=0x";
                static const char ediPrefix[] = " edi=0x";
                static const char espPrefix[] = " esp=0x";
                static const char tracePrefix[] = " icall_count=0x";
                (void)writeCrashData(outputFd, guestPrefix, sizeof(guestPrefix) - 1);
                writeHexValue(fd, g_eax);
                (void)writeCrashData(outputFd, ecxPrefix, sizeof(ecxPrefix) - 1);
                writeHexValue(fd, g_ecx);
                (void)writeCrashData(outputFd, edxPrefix, sizeof(edxPrefix) - 1);
                writeHexValue(fd, g_edx);
                (void)writeCrashData(outputFd, ebxPrefix, sizeof(ebxPrefix) - 1);
                writeHexValue(fd, g_ebx);
                (void)writeCrashData(outputFd, esiPrefix, sizeof(esiPrefix) - 1);
                writeHexValue(fd, g_esi);
                (void)writeCrashData(outputFd, ediPrefix, sizeof(ediPrefix) - 1);
                writeHexValue(fd, g_edi);
                (void)writeCrashData(outputFd, espPrefix, sizeof(espPrefix) - 1);
                writeHexValue(fd, g_esp);
                (void)writeCrashData(outputFd, tracePrefix, sizeof(tracePrefix) - 1);
                writeHexValue(fd, g_icall_count);
                const uint32_t traceEnd = g_icall_trace_idx;
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint32_t target = g_icall_trace[(traceEnd - 1u - i) & 15u];
                    static const char targetPrefix[] = " icall=0x";
                    (void)writeCrashData(outputFd, targetPrefix, sizeof(targetPrefix) - 1);
                    writeHexValue(fd, target);
                }
                static const char guestEnd[] = "}";
                (void)writeCrashData(outputFd, guestEnd, sizeof(guestEnd) - 1);
#endif
            }
#endif
            (void)writeCrashData(outputFd, "\n", 1);

            if (fd >= 0) close(fd);
            if (reportFd >= 0) close(reportFd);
            g_crash_report_fd = -1;
    }
    /*
     * SA_RESETHAND has already restored SIG_DFL for this signal. Return to
     * the interrupted instruction without changing its context: a synchronous
     * fault is raised again on sigreturn and the kernel applies the default
     * fatal disposition. This avoids _exit(139), which Android classifies as
     * REASON_EXIT_SELF and for which it omits the native tombstone.
     */
    struct sigaction defaultAction{};
    defaultAction.sa_handler = SIG_DFL;
    sigemptyset(&defaultAction.sa_mask);
    (void)sigaction(signalNumber, &defaultAction, nullptr);
    return;
}
void installCrashDiagnostics() {
    /* Round 9: resolve backtrace() once, here, so the fatal handler
     * never calls dlsym (and never references a symbol older devices
     * lack -- minSdk 26, backtrace() is API 33+). */
    g_moh_backtrace_fn =
        (moh_backtrace_fn)dlsym(RTLD_DEFAULT, "backtrace");
    struct sigaction action{};
    action.sa_sigaction = fatalSignalHandler;
    sigfillset(&action.sa_mask);
    action.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGABRT, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
    sigaction(SIGILL, &action, nullptr);
    sigaction(SIGFPE, &action, nullptr);
}

/*
 * POSIX trapped-MMIO fault handler — the Android half the desktop gets
 * from its VEH, which never existed here.
 *
 * The runtime traps three device models by faulting on their registers:
 * the APU window (first 0x30000 bytes of the MCPX aperture, PROT_NONE
 * when RECOMP_AC97_READY is set), the AC'97 bus-master page (PROT_READ)
 * and the two OHCI blocks (PROT_NONE, xbox_OhciInit). Each fault is only
 * servable through xbox_PosixMmioFault, which decodes the faulting A64
 * instruction and resumes the thread after the emulated access — but
 * nothing in production ever called it: its only caller was a unit test.
 * The only SIGSEGV/SIGBUS handler installed was fatalSignalHandler above,
 * which logs the fault and re-raises it, i.e. the process dies on the
 * first device-register access the guest makes.
 *
 * That is why the APU bootstrap alone cannot fix the boot: with
 * g_apu_state set but no handler, the first APU access still dies; and
 * with no handler at all, the OHCI/AC97 traps are lethal from the moment
 * they are armed. This handler is installed just before entry() runs
 * (after MemoryLayoutInit/OhciInit have armed the traps) and replaces the
 * crash handler for SIGSEGV/SIGBUS only. A fault xbox_PosixMmioFault
 * declines (genuine bad access) falls through to fatalSignalHandler, so
 * real crashes still produce the marker, the register dump and the
 * tombstone exactly as before.
 *
 * Only on AArch64: xbox_PosixMmioFault returns 0 everywhere else (no
 * decoder), so installing it there would only add a hop before the same
 * crash report.
 */
#if defined(__aarch64__)
/* Round 34: emulate a LOAD from the -1 poison address as 0.
 *
 * WHY: the 13:06 log's previous session died with SIGSEGV at
 * fault_guest_va=0x100000000, pc in sub_0026E380's walk advance
 * (recomp_0016.c:34423, `eax = MEM32(eax)`), guest eax=0xFFFFFFFF.
 * The 4-byte load at guest VA 0xFFFFFFFF spans the top of the 4 GB
 * guest window: byte 0xFFFFFFFF is the last mapped byte, the fault
 * is reported at the first unmapped byte (base+0x100000000) -- the
 * same page-boundary artifact the round 18 comment documents for
 * the 1D0EA0 crash ("the real poison is -1"). The -1 is a
 * garbage-writer product (same family as round 18's -1 stack slot
 * and the corrupt heap lists); the 26E380 repair is exonerated as
 * the writer -- its two writes are both 0 (heapMem32Write(back, 0)
 * and heapMem32Write(slot, 0)) -- and the crash is latent, not a
 * round 33 regression: round 33 did not touch the 26E380 lookup
 * path, and the same cut fired without crashing in rounds 29/30/32.
 * A heartbeat repair cannot win this race reliably (the walk reads
 * the poisoned link and faults within ~2 iterations, microseconds;
 * the heartbeat beats every 2 s), so the fix lives in the fault
 * handler: the fault is caught AFTER it happens and the load is
 * emulated as 0, so the walk takes its own "not found" exit and
 * calls the insert.
 *
 * SCOPE (deliberately narrow): only a LOAD whose faulting byte is
 * exactly base+0x100000000 (rel == 0x100000000, i.e. the access
 * spans the top of the guest address space -- no legitimate guest
 * access can do that; only a poisoned -1-ish pointer can) is
 * emulated, and only as 0. Stores are NEVER emulated (a store to
 * -1 is a worse corruption and still dies with a crash report, as
 * before). FP/SIMD loads are declined (the observed fault is a
 * plain 32-bit LDR). Anything the decoder does not understand
 * falls through to xbox_PosixMmioFault / the crash report exactly
 * as before. The emulation reuses the runtime's own A64 decoder
 * (mmio_emulate_a64), the same one the trapped-MMIO path uses, so
 * the destination register and pc advance are the decoder's, not
 * hand-rolled.
 *
 * RECOMP_NEG1_READ_ZERO=0 disables it (the -1 load crashes as
 * before, for A/B).
 *
 * Round 55: the same boundary fault can arrive on a STORE, and
 * the load-only gate let the game die one instruction past the
 * fix -- the 17:56 log's SIGSEGV at fault_guest_va=0x100000000
 * in the 26E240 rehash re-link (`MEM32(eax) = ebp`,
 * recomp_0016.c:34154, eax == 0xFFFFFFFF). The same iteration's
 * preceding load `edx = MEM32(eax)` (34148) was emulated as 0
 * by this path -- program order proves it, since execution
 * reached the store -- but the counter is only published on the
 * next heartbeat beat and the process died <2 s later, so the
 * log shows zero [NEG1] lines. moh_neg1_read_emulated now
 * accepts integer stores too (op 7 opc 0, op 5 L==0); the
 * decoder skips them as a no-op (neg1_write_never) and advances
 * pc, counted separately as g_neg1_writes_skipped. FP/SIMD
 * stays declined; RECOMP_NEG1_READ_ZERO=0 now restores the
 * crash for both loads and stores. */
static uint64_t neg1_read_zero(void*, uint32_t, int) { return 0; }
static void neg1_write_never(void*, uint32_t, uint64_t, int) {}

static bool moh_neg1_read_emulated(void* rawContext, uintptr_t fault)
{
    if (!moh_neg1_read_zero_enabled())
        return false;
    const uintptr_t base = (uintptr_t)xbox_GetMemoryOffset();
    if (base == 0 || fault < base)
        return false;
    if ((uint64_t)fault - (uint64_t)base != 0x100000000ull)
        return false;
    ucontext_t* uc = static_cast<ucontext_t*>(rawContext);
    if (!uc)
        return false;
    /* Round 34: the faulting instruction must be a LOAD (never
     * emulate a store). Single load/store-register class (op 7):
     * opc 1/2/3 are loads, opc 0 a store. Pair class (op 5): L==1
     * is a load pair. FP/SIMD (V==1) is declined. This mirrors
     * the decoder's own classification (mmio_decode_a64.h) but
     * only gates direction; the decoder itself does the emulation.
     * Round 55: STORES are now emulated too -- as a no-op skip
     * (the decoder calls neg1_write_never and advances pc).
     * WHY: the 17:56 log's previous session died with SIGSEGV
     * (SEGV_ACCERR, fault_guest_va=0x100000000) at pc
     * sub_0026E240+0x8D4 (device file offset 0xB2C470; local
     * 0xB2C450 after the measured +0x20 shift), i.e.
     * recomp_0016.c:34154 in the string-table rehash, the
     * re-link `MEM32(eax) = ebp` -- a STORE
     * (str w9, [x13, x14], x13 = guest eax = 0xFFFFFFFF,
     * x14 = guest base). The same iteration's preceding LOAD
     * `edx = MEM32(eax)` (recomp_0016.c:34148, ldr w8, [x8, x9])
     * faults at the same boundary and WAS emulated as 0 -- the
     * thread reached the store, which program order proves --
     * but the counter is only published on the next heartbeat
     * beat and the process died <2 s later, so the log shows
     * zero [NEG1] lines. The store half then faulted and the
     * old load-only gate declined it, so the game died one
     * instruction past the fix. The safety argument is the
     * same as for loads: only a poisoned -1-ish pointer can
     * make an access span the top of the 4 GB window, so the
     * destination does not exist and discarding the value is
     * safe. The rehash then writes the poisoned node into the
     * new bucket slot and takes eax = edx = 0, exiting the
     * chain walk; a later lookup on that bucket hits the same
     * -1 and is emulated as 0 (not found) by the load path.
     * FP/SIMD (V==1) stays declined, as before; anything the
     * decoder does not understand (atomics, PRFM, unprivileged
     * forms) still falls through to the crash report. */
    const uint32_t insn = *(const uint32_t*)(uintptr_t)uc->uc_mcontext.pc;
    const uint32_t op = (insn >> 27) & 7u;
    const uint32_t isV = (insn >> 26) & 1u;
    bool isAccess = false;
    bool isStore = false;
    if (op == 7u && !isV) {
        const uint32_t opc = (insn >> 22) & 3u;
        isAccess = true; /* opc 0 = store, 1/2/3 = loads */
        isStore = (opc == 0u);
    } else if (op == 5u && !isV) {
        const uint32_t mode = (insn >> 23) & 7u;
        const uint32_t isL = (insn >> 22) & 1u;
        isAccess = (mode >= 1u && mode <= 3u);
        isStore = (isL == 0u);
    }
    if (!isAccess)
        return false;
    if (!mmio_emulate_a64(uc, 0, nullptr, neg1_read_zero, neg1_write_never))
        return false;
    if (isStore)
        ++g_neg1_writes_skipped;
    else
        ++g_neg1_reads_emulated;
    return true;
}

#if defined(__aarch64__)
/* Round 52: emulate the luaT_typenames table load with an
 * out-of-range tag as a pointer to "unknown".
 *
 * WHY: the 14:27 log's previous session died with SIGSEGV
 * (SEGV_ACCERR, fault_guest_va=0x414B398) at pc
 * sub_002708D0+0x260 (device file offset 0xB5F4E4; local
 * 0xB5F4C4 after the measured +0x20 shift), i.e.
 * recomp_0016.c:41611 in luaG_typeerror:
 *   edi = MEM32(eax * 4 + 0x34B1A0);
 * The call chain is the outer luaG_typeerror formatting
 * "attempt to %s a %s value" -> luaO_pushfstring
 * (sub_002706B0) -> the constant loader (sub_0026DDE0) ->
 * sub_0026C660 -> sub_00270960 (concat-error wrapper, op
 * "concatenate") -> inner luaG_typeerror, whose operand
 * TValue carries tag 0xF8007E (from the fault VA:
 * (0x414B398 - 0x34B1A0) / 4 = 0xF8007E -- exactly the
 * crash report's guest eax, and exactly the recurring
 * garbage string-table node). Valid tags are 0..8; the
 * tag is heap garbage of the same 0xF8xxxx family as the
 * recurring 0xF8007E node, and the exact writer is still
 * unproven -- same as every other corruption in this hunt.
 * The fault is one step BEFORE the round-50 fix: the game
 * faults while building the error message, so luaD_throw
 * (and the round-50 fallback to the live pcall slot) is
 * never reached. Emulating this one load lets the inner
 * typeerror complete, throw, and fall through to the
 * round-50 fallback -- the pcall then returns LUA_ERRRUN
 * and chunk loading fails gracefully instead of dying.
 * This is NOT a round-50 regression: zero [LONGJMP] lines
 * in the log, the fallback was never exercised.
 *
 * SCOPE (deliberately narrow): only a fault whose guest VA
 * is exactly 0x34B1A0 + tag*4 with tag > 8, whose faulting
 * instruction is exactly the table load
 * (ldr w8, [x8, w9, uxtw] = 0xB8694908), and whose index
 * register w9 holds that same guest VA, is emulated -- and
 * only as a pointer to a static "unknown" string. Stores
 * are NEVER emulated (this gate only fires on a load; the
 * decoder is only asked to emulate a load). Anything else
 * falls through to xbox_PosixMmioFault / the crash report
 * exactly as before. The emulation reuses the runtime's own
 * A64 decoder (mmio_emulate_a64), the same one the NEG1
 * path uses, so the destination register and pc advance are
 * the decoder's, not hand-rolled. The "unknown" string is
 * seeded in low scratch at guest VA 0x1200 -- next to the
 * round-40 1D2AA0 scratch (0x1000..0x1100) but outside its
 * scan range, in the low page the game never legitimately
 * uses; the seed is a single aligned 8-byte store, safe in
 * a signal handler, and idempotent.
 *
 * The exact instruction encoding is tied to the current
 * codegen of luaG_typeerror's table load; if the function
 * is ever rebuilt with different register allocation the
 * gate silently stops firing (crash as before) and the
 * encoding must be re-measured from the new disassembly.
 *
 * RECOMP_TYPENAME_GUARD=0 disables it (the wild load
 * crashes as before, for A/B). */
static uint64_t typename_read_unknown(void*, uint32_t, int) { return 0x1200u; }

static bool moh_typename_read_emulated(void* rawContext, uintptr_t fault)
{
    if (!moh_typename_guard_enabled())
        return false;
    const uintptr_t base = (uintptr_t)xbox_GetMemoryOffset();
    if (base == 0 || fault < base)
        return false;
    const uint64_t rel = (uint64_t)fault - (uint64_t)base;
    if (rel > 0xFFFFFFFFull)
        return false;  /* not a 32-bit guest VA */
    const uint32_t guestVa = (uint32_t)rel;
    /* luaT_typenames at 0x34B1A0, 9 entries (tags 0..8), 4 bytes
     * each. Only a VA of the form 0x34B1A0 + tag*4 with tag > 8
     * can be this load with a garbage tag. */
    if (guestVa <= 0x34B1A0u + 8u * 4u)
        return false;
    const uint32_t idx = guestVa - 0x34B1A0u;
    if ((idx & 3u) != 0)
        return false;
    const uint32_t tag = idx >> 2;
    if (tag <= 8u)
        return false;
    ucontext_t* uc = static_cast<ucontext_t*>(rawContext);
    if (!uc)
        return false;
    /* The faulting instruction must be exactly the table load:
     *   ldr w8, [x8, w9, uxtw]  (0xB8694908)
     * and its index register w9 must hold the faulting guest VA
     * (cross-check that this load -- not some other instruction
     * faulting at a coincidental VA -- is the culprit). */
    const uint32_t insn = *(const uint32_t*)(uintptr_t)A64_CTX_PC(uc);
    if (insn != 0xB8694908u)
        return false;
    if ((uint32_t)A64_CTX_X(uc, 9) != guestVa)
        return false;
    /* Seed "unknown\0" in low scratch (VA 0x1200) and emulate
     * the load as a pointer to it. */
    *(volatile uint64_t*)(base + 0x1200u) = 0x006E776F6E6B6E75ull;
    g_typename_last_tag = (sig_atomic_t)tag;
    if (!mmio_emulate_a64(uc, 0, nullptr, typename_read_unknown, neg1_write_never))
        return false;
    ++g_typename_reads_emulated;
    return true;
}
#endif

static void mmioFaultHandler(int signalNumber, siginfo_t* info, void* rawContext) {
    if (info && signalNumber == SIGSEGV &&
        (info->si_code == SEGV_MAPERR || info->si_code == SEGV_ACCERR) &&
        moh_neg1_read_emulated(rawContext, (uintptr_t)info->si_addr))
        return;
    if (info && signalNumber == SIGSEGV &&
        (info->si_code == SEGV_MAPERR || info->si_code == SEGV_ACCERR) &&
        moh_typename_read_emulated(rawContext, (uintptr_t)info->si_addr))
        return;
    if (info && xbox_PosixMmioFault(rawContext, (uintptr_t)info->si_addr))
        return;
    fatalSignalHandler(signalNumber, info, rawContext);
}

void installMmioFaultHandler() {
    moh_neg1_read_zero_init();  /* Round 34: cache the switch before any fault can arrive */
    moh_typename_guard_init();  /* Round 52: same, for the typename-table load */
    struct sigaction action{};
    action.sa_sigaction = mmioFaultHandler;
    sigfillset(&action.sa_mask);
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
    appendRuntimeLog("Runtime: POSIX MMIO fault handler installed (APU/AC97/OHCI via xbox_PosixMmioFault)");
}
#endif


uint32_t readLe32(const std::vector<uint8_t>& bytes, size_t offset) {
    return static_cast<uint32_t>(bytes[offset]) |
        (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
        (static_cast<uint32_t>(bytes[offset + 2]) << 16) |
        (static_cast<uint32_t>(bytes[offset + 3]) << 24);
}

void inspectXbeLocked() {
    g_xbe_entry = 0;
    g_xbe_kernel_thunk = 0;
    g_xbe_validation = "default.xbe not found";
    std::ifstream input(g_game_dir + "/default.xbe", std::ios::binary | std::ios::ate);
    if (!input) return;
    const auto length = input.tellg();
    g_xbe_image.clear();
    if (length < 0x164) { g_xbe_validation = "XBE header truncated"; return; }
    // Load the complete XBE into host memory now, but do not map guest RAM or
    // invoke kernel startup from the JNI directory callback.
    if (static_cast<uint64_t>(length) > 512ull * 1024ull * 1024ull) {
        g_xbe_validation = "XBE exceeds 512 MiB safety limit"; return;
    }
    g_xbe_image.resize(static_cast<size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(g_xbe_image.data()), length)) {
        g_xbe_image.clear();
        g_xbe_validation = "Could not read complete XBE image"; return;
    }
    std::vector<uint8_t> header(g_xbe_image.begin(), g_xbe_image.begin() + 0x164);
    if (header[0] != 'X' || header[1] != 'B' || header[2] != 'E' || header[3] != 'H') {
        g_xbe_validation = "Invalid XBEH signature"; return;
    }
    // XBE stores these VAs XOR-encoded. Match the parser's retail/debug
    // selection against the image range before decoding the thunk address.
    const uint32_t base = readLe32(header, 0x104);
    const uint32_t imageSize = readLe32(header, 0x10C);
    const uint32_t entryRaw = readLe32(header, 0x128);
    const uint32_t thunkRaw = readLe32(header, 0x158);
    const uint32_t retailEntry = entryRaw ^ 0xA8FC57ABu;
    const uint32_t debugEntry = entryRaw ^ 0x94859D4Bu;
    const uint64_t imageEnd = static_cast<uint64_t>(base) + imageSize;
    const bool retail = retailEntry >= base && retailEntry < imageEnd;
    const bool debug = debugEntry >= base && debugEntry < imageEnd;
    if (!retail && !debug) {
        g_xbe_validation = "XBEH valid, but encoded entry is outside image";
        return;
    }
    const bool isDebug = !retail && debug;
    g_xbe_entry = isDebug ? debugEntry : retailEntry;
    g_xbe_kernel_thunk = thunkRaw ^ (isDebug ? 0xEFB1F152u : 0x5B6D40B6u);
    g_xbe_validation = (g_xbe_entry && g_xbe_kernel_thunk)
        ? "XBEH valid; decoded entry and kernel thunk"
        : "XBEH valid, but decoded entry point or kernel thunk is zero";
}

void shutdownXboxRuntimeLocked() {
    appendRuntimeLog("Runtime: shutdown requested");
    if (g_kernel_started) {
        appendRuntimeLog("Runtime: shutting down Xbox kernel");
        xbox_kernel_shutdown();
        g_kernel_started = false;
    }
    if (g_memory_started) {
        appendRuntimeLog("Runtime: shutting down Xbox guest memory");
        xbox_MemoryLayoutShutdown();
        g_memory_started = false;
    }
    char line[256];
    snprintf(line, sizeof(line), "Runtime: shutdown complete; retained runtime_stage=%d status=%s",
        g_runtime_stage.load(), g_runtime_status.c_str());
    appendRuntimeLog(line);
}

void logGuestAddressDiagnostics(void (*entry)(void)) {
    char line[512];
    void *base = xbox_GetMemoryBase();
    const ptrdiff_t offset = xbox_GetMemoryOffset();
    snprintf(line, sizeof(line),
        "Memory map: base=%p offset=%+td mapped=%zu bytes image=0x%08X..0x%08X stack=0x%08X..0x%08X esp=0x%08X",
        base, offset, xbox_GetMappedSize(), g_xbox_image_lo, g_xbox_image_hi,
        g_xbox_stack_base, g_xbox_stack_base + g_xbox_stack_size, g_esp);
    appendRuntimeLog(line);
    snprintf(line, sizeof(line),
        "Memory translation: guest 0x00F7FC04 -> host %p; direct guest VA=%p",
        reinterpret_cast<void*>(static_cast<uintptr_t>(0x00F7FC04u) + offset),
        reinterpret_cast<void*>(static_cast<uintptr_t>(0x00F7FC04u)));
    appendRuntimeLog(line);
    Dl_info info{};
    if (entry && dladdr(reinterpret_cast<void*>(entry), &info) && info.dli_fname) {
        snprintf(line, sizeof(line), "Dispatcher entry: ptr=%p module=%s symbol=%s symbol_addr=%p",
            reinterpret_cast<void*>(entry), info.dli_fname,
            info.dli_sname ? info.dli_sname : "(unknown)", info.dli_saddr);
        appendRuntimeLog(line);
    } else {
        snprintf(line, sizeof(line), "Dispatcher entry: ptr=%p module lookup unavailable",
            reinterpret_cast<void*>(entry));
        appendRuntimeLog(line);
    }
    /* Short summary only: the full /proc/self/maps dump used to drown the
     * runtime log (see appendMapsSummary). The crash report keeps the full
     * snapshot, where the Kotlin exporter filters it. */
    appendMapsSummary("CRASH MAP SUMMARY");
}

void initializeXboxRuntimeLocked() {
    uint32_t thunk_va = 0;
    uint32_t thunk_count = 0;

    if (g_memory_started || g_xbe_image.empty() || !g_xbe_entry ||
        !g_xbe_kernel_thunk) {
        char line[256];
        snprintf(line, sizeof(line),
            "Runtime: initialization rejected; memory_started=%d xbe_bytes=%zu entry=0x%08X thunk=0x%08X",
            g_memory_started ? 1 : 0, g_xbe_image.size(), g_xbe_entry, g_xbe_kernel_thunk);
        appendRuntimeLog(line);
        g_runtime_stage.store(-10);
        g_runtime_status = "initialization prerequisites missing; see runtime log";
        return;
    }

    logStep("BEGIN", "runtime switches (Windows parity)");
    appendRuntimeLog("Runtime: starting Xbox guest memory initialization");
#if defined(MOH_LOTE_A_XRECOMP_GEN)
    appendRuntimeLog("[LOTE-M] gatilho IDX3 por acumulo (Lote L barrou o logo mas nunca armou no Start: spin intermitente, janela fria zerava o episodio): mantem game_frames>=200 (RECOMP_APU_IDX3_MIN_FRAMES) e arma com >=2000 enters especificos em janela deslizante de 10 s cobrindo span >=3000 ms (RECOMP_APU_IDX3_ACCUM_ENTERS/WINDOW_MS/SPAN_MS); ACCUM_ENTERS=0 e MIN_FRAMES=0 reproduz Lote K; heartbeat idx3_spin_enters/idx3_hot_windows/idx3_accum; mecanismo IDX3/LIST_POST/IDLE_RETIRE intocado");
    appendRuntimeLog("[LOTE-L] gatilho IDX3 corrigido (Lote K armou no logo EA e congelou): so arma com spin sustentado >=4000 ms de janelas >1000 enters/s E game_frames>=200; rajada do logo barrada com log [IDX3-GATE] + heartbeat idx3_gate_blocked; mecanismo intocado");
    appendRuntimeLog("[LOTE-K] IDX3 sob demanda + LIST_POST + IDLE_RETIRE (mecanismo XRecomp v11-v14, MIT): slot indice 3 so ao detectar spin teardown cs=0x002F48D8 caller=0x002EBF98, slot3 nos membros das listas DSOUND, trap FEV idle limpa 0x8000; switches RECOMP_APU_IDX3_ONDEMAND/RECOMP_APU_IDX3_LIST_POST/RECOMP_APU_IDLE_RETIRE =0 restaura Lote J");
    appendRuntimeLog("[LOTE-J] diagnostic: per-slot notifier counters + [LOOPWATCH] loop voices/notifier bytes + heartbeat snd_obj/snd_voice/snd_state (MEM16(voice+0x12)); Lote I proved SSLA claimed but guest never leaves the DirectSound wait");
    appendRuntimeLog("[LOTE-I] loop-wrap notifier coalesced (valid-byte edge + 100ms cap, RECOMP_APU_LOOP_COALESCE); Lote H storm was ~6000 fires/s, EA logo frozen; ");
    appendRuntimeLog("[LOTE-A] generated code: XRecomp 0.19.6 tools (cleiltonBR/Xrecomp c34529a) WITH --back-edge-yield (Lote C) + Lote D guest-flip EGL present (RECOMP_ANDROID_PRESENT), 0 unresolved stubs expected; guards from rounds 58-69 still armed and should stay silent");
#else
    appendRuntimeLog("[LOTE-A] generated code: private recompilation.zip (pre-Lote-A gen); XRecomp archive NOT in this build");
#endif
    g_runtime_stage.store(1);
    g_runtime_status = "reserving the 4 GiB Xbox guest address window";
    /* Playbook ADR 0003: Android reserves the complete 32-bit guest VA range
     * as PROT_NONE and replaces owned slices with MAP_FIXED_NOREPLACE views.
     * The POSIX memory-layout backend enables that reservation through this
     * switch; do it before mapping XBE sections or kernel apertures. */
    if (setenv("RECOMP_EXT_VMA", "1", 1) != 0) {
        char line[160];
        snprintf(line, sizeof(line), "Runtime: setenv(RECOMP_EXT_VMA) failed errno=%d", errno);
        appendRuntimeLog(line);
        g_runtime_stage.store(-1);
        g_runtime_status = "could not enable the Android 4 GiB guest address window";
        return;
    }
    appendRuntimeLog("Runtime: RECOMP_EXT_VMA=1 configured");
    /* Mirror the runtime switches the Windows entry point forces in
     * source/mygame/src/main.c (WinMain), with the same reasons. The
     * Android bootstrap previously set none of these, so:
     * - RECOMP_PB_EXEC=1: D3D's fence waits need the pushbuffer executed
     *   (see the sub_002DE0C0_enter hook). Without it the executor never
     *   runs, the 17 game functions that write push-buffer commands via
     *   D3D_MakeRequestedSpace are never consumed, and fence waits can
     *   sleep forever. See android/docs/ADR-0001-renderer-route.md.
     * - RECOMP_VBLANK=paced: D3D's mode set waits on the vblank event.
     * - RECOMP_AC97_READY=1: without the codec, DirectSound divides by
     *   zero in its init.
     * - RECOMP_GUEST_LOCK=1: one guest CPU, as on the console; without it
     *   the loader threads race and boot crashes in a different place
     *   every run. The generated code is the same lift the Windows build
     *   uses (with --back-edge-yield), so the gate applies here too.
     * - RECOMP_TITLE_KEVENTS=1: this title builds KEVENTs itself; without
     *   host shadows its KeWaitForMultipleObjects fails at once and spins
     *   forever.
     * - RECOMP_DISPATCH_GATE=1: DirectSound guards its voice lists by
     *   raising to DISPATCH_LEVEL; only the one-CPU gate keeps its DPC and
     *   interrupt routine out of a list a thread is relinking (the routine
     *   crashed on a NULL node entering the campaign without it).
     * - RECOMP_FLUSH_AHEAD=262144: the bounded flush overlap (desktop
     *   default). The kick is answered at once while the executor is within
     *   256 KB of commands of the title, so the two overlap a little without
     *   the title ever getting frames ahead.
     * - RECOMP_APU_LAG=960 / RECOMP_APU_LAG_BA / RECOMP_APU_LAG_LOOP=2400:
     *   the music/speech stream is read 20 ms behind the position the title
     *   refills, so late refills do not whistle and crackle.
     * - RECOMP_CS_MODE: left UNSET here on purpose. The default (no
     *   env) is one shared recursive pthread mutex per guest CS —
     *   correct Win32 semantics, verified in win32_compat.c
     *   (PTHREAD_MUTEX_RECURSIVE, same mutex for every guest thread).
     *   The existing RECOMP_CS_MODE=single collapses EVERY guest lock
     *   into one global recursive mutex; it is deliberately not the
     *   default (kernel_rtl.c) and would hide lock cycles rather than
     *   answer them. RECOMP_CS_MODE=per-thread is the new bisect mode
     *   (one recursive mutex per (guest CS, thread); unsafe to ship —
     *   two threads could run the heap's linked-list surgery at once).
     *   Round 5 correction: the 2026-12-06 boot hang is a lock-cycle
     *   bug after all, but not a lock-MODE bug. The main thread's
     *   malloc at 0x001F2D1A waits on the heap lock 0x00F81610 while a
     *   worker holds it across an INFINITE wait (ord 234/158/99), and
     *   the round-4 per-thread table did NOT expose the holder: its
     *   cs= is only the last Enter arg, and the slot owner read 0
     *   because an unbalanced Leave cleared it while the pthread
     *   unlock failed (EPERM). Round 5 adds holds=/wait= per thread,
     *   the Leave guard, and the wait cap below instead of changing
     *   the lock mode.
     * - RECOMP_WAIT_CAP_MS=10000 (round 5): INFINITE waits (NULL
     *   timeout, Sleep(INFINITE) sentinel) return TIMEOUT after 10 s
     *   instead of parking forever. The guest's wait wrappers already
     *   handle TIMEOUT, so a worker holding the heap lock across a
     *   wait wakes and can release it. Finite waits are untouched.
     *   RECOMP_WAIT_CAP_MS=0 disables the cap.
     * - RECOMP_CS_GUARD=1 (round 5, default in kernel_rtl.c): a Leave
     *   from a thread that is not the recorded owner is skipped and
     *   logged ([CS] UNBALANCED LEAVE) instead of clearing the owner
     *   record and attempting a doomed unlock. RECOMP_CS_GUARD=0
     *   restores the old behaviour.
     * - RECOMP_FPS=61 (round 22): the frame limiter
     *   (game_patch_000137C0, game_patches.c) spins on the title's
     *   vblank counter 0x38DC8C, which only advances in
     *   game_vblank_callback -- reached only by indirect call from
     *   the D3D vblank DPC. On Android no vblank ever arrives: the
     *   paced schedule runs only on the kernel timer thread, which
     *   starts only on the title's first KeSetTimer, and a raise
     *   also needs PCRTC_INTR_EN_0 set and the NV2A ISR connected
     *   (kernel_bridge.c). The limiter therefore never returns and
     *   the game never presents past boot. RECOMP_FPS paces the
     *   limiter on the host clock instead (patch_tick via
     *   QueryPerformanceCounter, real on POSIX/CLOCK_MONOTONIC) --
     *   the PC port's own proven fallback for >60 Hz displays.
     *   61 is the smallest value the patch accepts (>60) and paces
     *   at ~60 fps, like the Windows default (RECOMP_60FPS=1).
     *   An explicit RECOMP_FPS (or RECOMP_60FPS=1) overrides this
     *   default; RECOMP_FPS=0 restores vblank pacing. The
     *   heartbeat logs vblank= (the runtime's raised count) and
     *   game_vb= (0x38DC8C) so a later round can repair real vblank
     *   delivery with evidence instead of guessing.
     * RECOMP_FB_WINDOW and RECOMP_GPU are desktop-only (the desktop
     * framebuffer window); Android renders into the EGL surface, so they
     * stay unset here.
     * Each is set only if not already present, so a tester can override
     * any of them from the environment. */
    static const char *const kMohRuntimeDefaults[][2] = {
        {"RECOMP_PB_EXEC", "1"},
        {"RECOMP_VBLANK", "paced"},
        {"RECOMP_FPS", "61"},
        {"RECOMP_AC97_READY", "1"},
        {"RECOMP_GUEST_LOCK", "1"},
        {"RECOMP_TITLE_KEVENTS", "1"},
        {"RECOMP_DISPATCH_GATE", "1"},
        {"RECOMP_FLUSH_AHEAD", "262144"},
        {"RECOMP_APU_LAG", "960"},
        {"RECOMP_APU_LAG_BA", "00001E70-00001E7C"},
        {"RECOMP_APU_LAG_LOOP", "2400"},
        {"RECOMP_WAIT_CAP_MS", "10000"},
        /* Lote D: present each guest flip on the EGL surface
         * (fb_present_android.c); =0 restores capture-only. */
        {"RECOMP_ANDROID_PRESENT", "1"},
    };
    for (const auto &kv : kMohRuntimeDefaults) {
        if (!getenv(kv[0]) && setenv(kv[0], kv[1], 1) != 0) {
            char line[160];
            snprintf(line, sizeof(line),
                     "Runtime: setenv(%s) failed errno=%d", kv[0], errno);
            appendRuntimeLog(line);
        }
    }
    appendRuntimeLog("Runtime: Windows-parity runtime switches configured");
    logStep("END", "runtime switches (Windows parity)");
    logStep("BEGIN", "MemoryLayoutInit");
    g_runtime_status = "mapping Xbox guest memory and loading XBE sections";
    if (!xbox_MemoryLayoutInit(g_xbe_image.data(), g_xbe_image.size())) {
        xbox_MemoryLayoutShutdown();
        g_runtime_stage.store(-1);
        const char* memoryError = xbox_MemoryLayoutLastError();
        g_runtime_status = (memoryError && memoryError[0])
            ? memoryError : "Xbox guest memory initialization failed (no host diagnostic)";
        appendRuntimeLog("Runtime: guest memory initialization FAILED");
        appendRuntimeLog(g_runtime_status.c_str());
        logStep("END", "MemoryLayoutInit FAILED");
        return;
    }
    g_memory_started = true;
    appendRuntimeLog("Runtime: Xbox guest memory initialized");
    logStep("END", "MemoryLayoutInit");
    /* Bring up the emulated APU, in desktop (main.c) order: right after
     * MemoryLayoutInit, before OHCI and the kernel, gated on the same
     * RECOMP_AC97_READY that unmaps its registers — the two halves are
     * useless apart. With the registers trapped and g_apu_state NULL, the
     * first register DirectSound touches declines the trap and the process
     * dies; backed as plain memory, the guest's writes go nowhere the APU
     * can see and DirectSound spins forever on the DSP handshake. This was
     * the known missing bootstrap: native_entry never called it.
     * RECOMP_APU_BOOTSTRAP=0 restores the old behaviour (no APU model) for
     * A/B runs; anything else (including unset) enables it. */
    logStep("BEGIN", "APU bootstrap");
    if (getenv("RECOMP_AC97_READY")) {
        const char* apuSwitch = getenv("RECOMP_APU_BOOTSTRAP");
        if (!apuSwitch || strcmp(apuSwitch, "0") != 0) {
            g_apu_state = mcpx_apu_init_standalone(
                (uint8_t*)xbox_GetMemoryBase());
            char apuLine[160];
            snprintf(apuLine, sizeof(apuLine),
                     "Runtime: emulated APU %s",
                     g_apu_state ? "up" : "FAILED to initialise");
            appendRuntimeLog(apuLine);
            if (!g_apu_state) {
                g_runtime_stage.store(-1);
                g_runtime_status = "emulated APU failed to initialise";
                logStep("END", "APU bootstrap FAILED");
                xbox_MemoryLayoutShutdown();
                g_memory_started = false;
                return;
            }
        } else {
            appendRuntimeLog("Runtime: APU bootstrap disabled by RECOMP_APU_BOOTSTRAP=0");
        }
    } else {
        appendRuntimeLog("Runtime: APU bootstrap skipped (RECOMP_AC97_READY unset)");
    }
    logStep("END", "APU bootstrap");
    /* Input: enable the emulated OHCI controller so the guest's own XPP/XID
     * stack enumerates a pad, and initialise the input layer. Must run
     * after guest memory is mapped. Touch / physical gamepad / autopilot
     * inject one port-0 pad state through moh_android_input.c; see
     * android/docs/AUTOPILOT.md. Unverified on device: whether the OHCI
     * trapped-MMIO registration works on this Android/POSIX-A64 build. */
    logStep("BEGIN", "OHCI+InputInit");
    setenv("RECOMP_USB", "1", 1);
    xbox_OhciInit();
    xbox_InputInit();
    g_runtime_stage.store(2);
    logStep("END", "OHCI+InputInit");
    appendRuntimeLog("Diagnostics: guest memory stage reached; capturing process mapping summary");
    appendMapsSummary("PRE-ENTRY MAP SUMMARY");

    logStep("BEGIN", "kernel_init");
    appendRuntimeLog("Runtime: initializing Xbox kernel");
    xbox_kernel_init();
    g_kernel_started = true;
    appendRuntimeLog("Runtime: Xbox kernel initialized");
    logStep("END", "kernel_init");
    g_runtime_stage.store(3);

    /* Desktop order (main.c Step 4): game/save paths after the kernel,
     * before the thunk bridge. */
    const std::string save_dir = g_game_dir + "/../saves";
    xbox_path_init(g_game_dir.c_str(), save_dir.c_str());
    appendRuntimeLog("Runtime: game/save paths set");

    xbox_kernel_get_thunk_address(&thunk_va, &thunk_count);
    {
        char line[192];
        snprintf(line, sizeof(line),
            "Runtime: thunk query base=%p thunk_va=0x%08X thunk_count=%u",
            xbox_GetMemoryBase(), thunk_va, thunk_count);
        appendRuntimeLog(line);
    }
    if (!xbox_GetMemoryBase() || !thunk_va || !thunk_count) {
        g_runtime_status = "guest memory loaded, but XBE kernel thunk table is unavailable";
        g_runtime_stage.store(-2);
        appendRuntimeLog("Runtime: kernel thunk table validation FAILED");
        xbox_kernel_shutdown();
        g_kernel_started = false;
        xbox_MemoryLayoutShutdown();
        g_memory_started = false;
        return;
    }

    logStep("BEGIN", "kernel bridge");
    appendRuntimeLog("Runtime: installing Xbox kernel thunk bridge");
    xbox_kernel_bridge_init();
    appendRuntimeLog("Runtime: Xbox kernel thunk bridge installed");
    logStep("END", "kernel bridge");
    g_runtime_stage.store(4);
#if defined(MOH_GENERATED_RECOMP_LINKED)
    logStep("BEGIN", "dispatcher lookup");
    if (!recomp_lookup(g_xbe_entry)) {
        g_runtime_stage.store(-3);
        g_runtime_status = "kernel ready, but generated dispatcher has no function for the XBE entry VA";
        appendRuntimeLog("Runtime: generated dispatcher lookup FAILED");
        logStep("END", "dispatcher lookup FAILED");
        return;
    }
    appendRuntimeLog("Runtime: generated dispatcher lookup succeeded");
    logStep("END", "dispatcher lookup");
    /* Match the desktop bootstrap: the generated entry is a void(void)
     * function and consumes the emulated x86 register file/stack. The lookup
     * above only proved that code exists; invoke it now on this same thread,
     * where the EGL context, guest memory and TLS register state are valid. */
    if (g_esp != XBOX_STACK_TOP) {
        char line[160];
        snprintf(line, sizeof(line),
            "Runtime: guest ESP validation FAILED actual=0x%08X expected=0x%08X",
            g_esp, XBOX_STACK_TOP);
        appendRuntimeLog(line);
        g_runtime_stage.store(-4);
        g_runtime_status = "dispatcher ready, but guest ESP was not initialized";
        return;
    }
    appendRuntimeLog("Runtime: guest ESP validation succeeded");
    void (*entry)(void) = recomp_lookup(g_xbe_entry);
    if (!entry) {
        g_runtime_stage.store(-3);
        g_runtime_status = "kernel ready, but generated dispatcher has no function for the XBE entry VA";
        return;
    }
    /* Desktop order (main.c Step 6/7): build the flat dispatch table before
     * the guest runs. Without it recomp_lookup falls back to a binary search
     * over the whole function table on every indirect call — for a 21,000+
     * function title that is what a hang reads as during static init.
     * Failure is non-fatal by design (the search still works). */
    logStep("BEGIN", "recomp_dispatch_init");
    if (!recomp_dispatch_init())
        appendRuntimeLog("Runtime: flat dispatch unavailable; indirect calls will use the binary search");
    else
        appendRuntimeLog("Runtime: flat dispatch table built");
    logStep("END", "recomp_dispatch_init");
    g_runtime_stage.store(5);
    g_runtime_status = "starting recompiled XBE entry point";
    appendRuntimeLog("Runtime: calling generated XBE entry point");
    appendGuestLayoutDiagnostics(entry);
    logGuestAddressDiagnostics(entry);
    fflush(stdout);
    /* Install the trapped-MMIO fault handler now: the APU/AC97/OHCI traps
     * were armed during MemoryLayoutInit/OhciInit, and from here on any
     * guest access to those registers must reach xbox_PosixMmioFault
     * instead of the fatal crash reporter (see installMmioFaultHandler). */
#if defined(__aarch64__)
    installMmioFaultHandler();
#endif
    /* Heartbeat + guest-TLS hand-over for it, then the entry call. The
     * heartbeat keeps logging every 2 s while entry() runs, so a stuck
     * boot is visible as a series of Heartbeat lines rather than silence. */
    g_entry_start_ms.store(bootElapsedMs());
    g_entry_running.store(true);
    g_heartbeat_stop.store(false);
    g_hb_esp = &g_esp;
    g_hb_eax = &g_eax;
    g_hb_ecx = &g_ecx;
    g_hb_edx = &g_edx;
    g_hb_ebp = &g_ebp;
    g_hb_ebx = &g_ebx;
    g_hb_esi = &g_esi;
    g_hb_edi = &g_edi;
    /* Round 7: install the PC sampler on this (render) thread before
     * entry() runs, so the heartbeat can ask the thread for its actual
     * host PC when it spins in pure guest code. SIGUSR1 is unused by
     * anything else here; RECOMP_PC_SAMPLE=0 disables it.
     * Round 8: the 16:57 log missed EVERY sample ("no signal
     * delivery"). The most likely cause is the signal mask: this
     * thread is created (via std::thread) from a JVM thread, and
     * ART/JVM threads may inherit SIGUSR1 blocked, in which case
     * pthread_kill only leaves the signal pending forever. Unblock it
     * explicitly here and log if it was blocked, so the next log says
     * which it was. The heartbeat also falls back to a ptrace GETREGS
     * sample (same-process, own thread) when the signal still does
     * not deliver, so the spin PC is named either way. */
    if (pc_sample_enabled()) {
        sigset_t oldMask{};
        if (pthread_sigmask(SIG_SETMASK, nullptr, &oldMask) == 0 &&
            sigismember(&oldMask, SIGUSR1))
            appendRuntimeLog("[SAMPLE] SIGUSR1 was BLOCKED on the render"
                             " thread; unblocking it for the PC sampler");
        sigset_t unblock{};
        sigemptyset(&unblock);
        sigaddset(&unblock, SIGUSR1);
        (void)pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
        struct sigaction sa{};
        sa.sa_sigaction = pcSampleHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO;
        (void)sigaction(SIGUSR1, &sa, nullptr);
        g_render_pthread = pthread_self();
        g_render_tid = (pid_t)syscall(SYS_gettid);
        g_render_pthread_valid = true;
    }
    std::thread(heartbeatThreadMain).detach();
    /* Round 16: install the sub_001C57D0 entry hook (PLT/GOT redirect)
     * before the first guest call can reach it -- see
     * moh_57d0_hook_install above. A failed install only logs; the
     * list walk + stack scan remain as fallbacks. */
    moh_57d0_hook_install();
    /* Round 18: install the sub_001D0EA0 entry hook (PLT/GOT
     * redirect) -- see moh_1d0ea0_hook_install below. A failed
     * install only logs; the game then crashes as before on the bad
     * pointer. */
    moh_1d0ea0_hook_install();
    /* Round 20: install the sub_002DDEB0 esp-restoring wrapper
     * (PLT/GOT redirect) -- see moh_2ddeb0_hook_install above. A
     * failed install only logs; the 1D0EA0 entry guard stays as the
     * only protection and the realloc-path crash may recur. */
    moh_2ddeb0_hook_install();
    /* Round 21: install the sub_002E4780 callee-saved-register
     * wrapper (PLT/GOT redirect) -- see moh_2e4780_hook_install
     * above. A failed install only logs; the BF900 in-flight
     * exit-write in the heartbeat remains as the fallback, and the
     * 2DDEB0 esp wrapper still corrects the esp leak. */
    moh_2e4780_hook_install();
    /* Round 19: install the sub_000BF900 entry hook (PLT/GOT
     * redirect) -- see moh_bf900_hook_install above. A failed
     * install only logs; the in-flight exit-write in the heartbeat
     * remains as the fallback for a call already grinding. */
    moh_bf900_hook_install();
    /* Round 42: install the sub_0026DDE0 recursion-guard wrapper
     * (PLT/GOT redirect) -- see moh_26dde0_hook_install above. A
     * failed install only logs; the loader recursion then crashes
     * as before with a host+guest stack overflow. */
    moh_26dde0_hook_install();
    /* Round 60: install the sub_0026C660 (luaV_concat) entry
     * guard (PLT/GOT redirect) -- see moh_26c660_hook_install
     * above. A failed install only logs; a garbage-length
     * concat then copies through guest memory as before. */
    moh_26c660_hook_install();
    /* Round 61: install the sub_001B9FC5 (game-heap free-list
     * insert) entry guard (PLT/GOT redirect) -- see
     * moh_1b9fc5_hook_install above. A failed install only
     * logs; a garbage block then spins in the insert walk as
     * before, with the heartbeat repair as fallback. */
    moh_1b9fc5_hook_install();
    /* Round 62: install the sub_0026E380 (luaS_newlstr) entry
     * guard (PLT/GOT redirect) -- see moh_26e380_hook_install
     * above. A failed install only logs; a corrupt bucket chain
     * then spins in the lookup walk as before, with the
     * heartbeat register cut as fallback. */
    moh_26e380_hook_install();
    /* Round 63: install the sub_0026E240 (luaS_resize) entry
     * guard (PLT/GOT redirect) -- see moh_26e240_hook_install
     * above. A failed install only logs; a corrupt old bucket
     * chain then spins in the rehash walk as before, with the
     * heartbeat rehash repair as fallback. */
    moh_26e240_hook_install();
    /* Round 64: install the sub_0026A530 (luaD_throw) and
     * sub_002BE46B (abort/exit) diagnostic entry hooks -- see
     * moh_26a530_hook_install above. A failed install only
     * logs; the frame repair in xbox_memory_layout.c is the
     * fix, these hooks only name the path if KeBugCheck(0)
     * recurs. */
    moh_26a530_hook_install();
    /* Round 66: install the sub_001F25F7 (CRT heap free) entry
     * guard (PLT/GOT redirect) -- see moh_1f25f7_hook_install
     * above. A failed install only logs; a corrupt bin list then
     * spins in the free insert walk as before, with the widened
     * heartbeat repair gate as fallback. */
    moh_1f25f7_hook_install();
    /* Lote B: install the sub_00149400 guest-CPU yield wrapper
     * (PLT/GOT redirect) -- see moh_149400_hook_install above. A
     * failed install only logs; the stream wait then starves the
     * XAPI worker of the guest CPU as in the Lote A log. */
    moh_149400_hook_install();
    logStep("BEGIN", "entry()");
    entry();
    logStep("END", "entry() returned");
    g_entry_running.store(false);
    g_heartbeat_stop.store(true);
    appendRuntimeLog("Runtime: generated XBE entry point returned");
    g_runtime_stage.store(6);
    g_runtime_status = "recompiled XBE entry point returned";
#else
    g_runtime_status = "Xbox guest memory and kernel thunk bridge ready; generated dispatcher not linked";
#endif
}


bool hasGameXbe() {
    if (g_game_dir.empty()) return false;
    const std::string path = g_game_dir + "/default.xbe";
    struct stat info{};
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

void renderLoop(ANativeWindow* window) {
    g_stage.store(1); g_error.store(0); g_frames.store(0);
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
        appendRuntimeLog("Renderer: eglInitialize failed");
        ANativeWindow_release(window);
        g_running.store(false);
        return;
    }
    const EGLint configAttrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE
    };
    EGLConfig config = nullptr;
    EGLint configCount = 0;
    if (!eglChooseConfig(display, configAttrs, &config, 1, &configCount) || configCount < 1) {
        appendRuntimeLog("Renderer: eglChooseConfig failed");
        eglTerminate(display); ANativeWindow_release(window); g_running.store(false); return;
    }
    const EGLint contextAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttrs);
    if (context == EGL_NO_CONTEXT) {
        appendRuntimeLog("Renderer: EGL context creation failed");
        eglTerminate(display); ANativeWindow_release(window); g_running.store(false); return;
    }
    /* The EGL window surface is detachable (see g_surface_mutex): the
     * loop below swaps it on UI-thread requests without stopping the
     * guest. attachSurface takes ownership of the window on success;
     * on failure the caller keeps it. */
    EGLSurface surface = EGL_NO_SURFACE;
    bool surface_attached = false;
    auto detachSurface = [&]() {
        if (surface != EGL_NO_SURFACE) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
        }
        d3d8_android_set_egl_surface(EGL_NO_DISPLAY, EGL_NO_SURFACE, 0, 0);
        xbox_FramebufferAndroidSetEgl(nullptr, nullptr, nullptr);
        if (window) { ANativeWindow_release(window); window = nullptr; }
        surface_attached = false;
    };
    auto attachSurface = [&](ANativeWindow* newWindow) -> bool {
        if (!newWindow) return false;
        EGLSurface newSurface = eglCreateWindowSurface(display, config, newWindow, nullptr);
        if (newSurface == EGL_NO_SURFACE) return false;
        if (!eglMakeCurrent(display, newSurface, newSurface, context)) {
            eglDestroySurface(display, newSurface);
            return false;
        }
        GLint w = 0, h = 0;
        eglQuerySurface(display, newSurface, EGL_WIDTH, &w);
        eglQuerySurface(display, newSurface, EGL_HEIGHT, &h);
        surface = newSurface;
        window = newWindow;
        surface_attached = true;
        d3d8_android_set_egl_surface(display, surface, (int)w, (int)h);
        xbox_FramebufferAndroidSetEgl(display, surface, context);
        return true;
    };
    if (!attachSurface(window)) {
        appendRuntimeLog("Renderer: EGL window surface creation failed");
        eglDestroyContext(display, context);
        eglTerminate(display); ANativeWindow_release(window); g_running.store(false); return;
    }
    GLint width = 0, height = 0;
    eglQuerySurface(display, surface, EGL_WIDTH, &width);
    eglQuerySurface(display, surface, EGL_HEIGHT, &height);

    /* Never auto-run imported guest code on process startup. The user must
     * explicitly request a start after import or after exporting crash logs. */
    appendRuntimeLog("Renderer: EGL context ready; waiting for explicit game start");
    g_stage.store(4);
    g_stage.store(5);
    IDirect3D8* d3d = xbox_Direct3DCreate8(0);
    IDirect3DDevice8* device = nullptr;
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = static_cast<UINT>(width);
    pp.BackBufferHeight = static_cast<UINT>(height);
    pp.BackBufferCount = 1;
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    HRESULT createResult = d3d ? d3d->lpVtbl->CreateDevice(
        d3d, 0, 1u, nullptr, 0, &pp, &device) : static_cast<HRESULT>(-1);
    if (createResult == 0 && device) {
        g_stage.store(6);
        while (g_running.load()) {
            /* Surface detach/reattach requests from the UI thread. A
             * detach always wins over a stale pending reattach (the
             * surface it names is dead too). */
            {
                std::lock_guard<std::mutex> lock(g_surface_mutex);
                if (g_detach_requested) {
                    g_detach_requested = false;
                    if (g_pending_window) {
                        ANativeWindow_release(g_pending_window);
                        g_pending_window = nullptr;
                    }
                    detachSurface();
                    appendRuntimeLog("Renderer: surface detached; guest keeps running in background");
                }
                if (g_pending_window) {
                    ANativeWindow* newWindow = g_pending_window;
                    g_pending_window = nullptr;
                    detachSurface();
                    if (attachSurface(newWindow)) {
                        appendRuntimeLog("Renderer: surface reattached; presenting resumed");
                    } else {
                        appendRuntimeLog("Renderer: surface reattach failed; guest keeps running without presenting");
                        ANativeWindow_release(newWindow);
                    }
                }
            }
            if (g_runtime_init_requested.exchange(false)) {
                appendRuntimeLog("UI: render thread accepted game start request");
                std::lock_guard<std::mutex> lock(g_game_dir_mutex);
                appendRuntimeLog("UI: game start request acquired game directory mutex");
                /* Lote D: entry() blocks this thread for the whole
                 * session, so the loop's Clear/Present never runs while
                 * the game does (render_frames frozen, blue clear on
                 * screen). Release the EGL context so the flip path
                 * (fb_present_android.c, on the guest thread that kicked
                 * the pushbuffer) can acquire it per present. */
                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                               EGL_NO_CONTEXT);
                shutdownXboxRuntimeLocked();
                initializeXboxRuntimeLocked();
                if (surface_attached) {
                    eglMakeCurrent(display, surface, surface, context);
                }
                {
                    char line[256];
                    snprintf(line, sizeof(line),
                        "UI: initialization attempt finished; runtime_stage=%d status=%s",
                        g_runtime_stage.load(), g_runtime_status.c_str());
                    appendRuntimeLog(line);
                }
            }
            /* No surface (backgrounded): the guest threads keep running;
             * only presenting pauses. render_frames stays put while
             * detached; game_frames and the heartbeat keep moving. */
            if (surface_attached) {
                HRESULT clearResult = device->lpVtbl->Clear(
                    device, 0, nullptr, D3DCLEAR_TARGET, 0xFF17365Du, 1.0f, 0);
                if (clearResult != 0) { g_error.store(clearResult); g_stage.store(-7); break; }
                HRESULT presentResult = device->lpVtbl->Present(
                    device, nullptr, nullptr, nullptr, nullptr);
                if (presentResult != 0) { g_error.store(presentResult); g_stage.store(-5); break; }
                g_frames.fetch_add(1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    } else {
        char createMessage[128];
        snprintf(createMessage, sizeof(createMessage), "Renderer: D3D8 CreateDevice failed HRESULT=0x%08X", (unsigned int)createResult);
        appendRuntimeLog(createMessage);
        g_error.store(createResult); g_stage.store(-6);
    }
    /* Tear down guest kernel/memory on the same thread that initialized them,
     * before releasing the EGL context used by the Android D3D8 backend. */
    {
        std::lock_guard<std::mutex> lock(g_game_dir_mutex);
        shutdownXboxRuntimeLocked();
        if (g_runtime_stage.load() >= 0) {
            g_runtime_status = "renderer stopped; guest runtime is not active";
        }
        appendRuntimeLog("Renderer: EGL teardown complete");
    }
    /* Drop any surface request queued after the loop exited; the thread
     * is going away, so there is no one left to serve it. */
    {
        std::lock_guard<std::mutex> lock(g_surface_mutex);
        if (g_pending_window) { ANativeWindow_release(g_pending_window); g_pending_window = nullptr; }
        g_detach_requested = false;
    }
    detachSurface();
    eglDestroyContext(display, context);
    eglTerminate(display);
    g_running.store(false);
}
} // namespace

/* Called by the translated game's frame-limiter hook once the real game loop is active. */
extern "C" void moh_android_note_frame(void) {
    g_moh_game_frames =
        (unsigned long)g_game_frames.fetch_add(1, std::memory_order_relaxed) + 1;
}

/* Runtime-log sink for other translation units (e.g. the D3D/NV2A hook in
 * recomp_android_game_hooks.c). The hook's diagnostics must land in
 * moh-runtime.log — the file Cleilton shares — logcat alone is not
 * shared. Defined here, outside the anonymous namespace (whose members
 * are still visible here), so it has external C linkage. */
extern "C" void moh_android_log(const char* message) {
    appendRuntimeLog(message);
}

extern "C" int moh_android_is_foreground(void) {
    return g_running.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeSetGameDirectory(
    JNIEnv* env, jobject, jstring path) {
    const char* chars = path ? env->GetStringUTFChars(path, nullptr) : nullptr;
    {
        std::lock_guard<std::mutex> lock(g_game_dir_mutex);
        g_game_dir = chars ? chars : "";
        inspectXbeLocked();
        char importMessage[256];
        snprintf(importMessage, sizeof(importMessage),
            "Import: XBE bytes=%zu entry=0x%08X thunk=0x%08X validation=%s",
            g_xbe_image.size(), g_xbe_entry, g_xbe_kernel_thunk, g_xbe_validation.c_str());
        appendRuntimeLog(importMessage);
        if (!g_xbe_image.empty() && g_xbe_entry && g_xbe_kernel_thunk) {
            g_runtime_stage.store(1);
            g_runtime_status = "waiting for EGL render thread";
        }
        /* Import-time snapshot for the lock-free nativeStatus(): updated
         * here, under the mutex, and stable afterwards. */
        g_xbe_entry_cached = g_xbe_entry;
        g_xbe_thunk_cached = g_xbe_kernel_thunk;
        g_xbe_bytes_cached = g_xbe_image.size();
        snprintf(g_xbe_validation_cached, sizeof(g_xbe_validation_cached),
                 "%s", g_xbe_validation.c_str());
    }
    if (chars) env->ReleaseStringUTFChars(path, chars);
    g_runtime_init_requested.store(false);
    appendRuntimeLog("Import: game directory selected and XBE inspected");
}

extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeConfigureLogging(
    JNIEnv* env, jobject, jstring directory) {
    const char* chars = directory ? env->GetStringUTFChars(directory, nullptr) : nullptr;
    if (chars) {
        snprintf(g_log_path, sizeof(g_log_path), "%s/moh-runtime.log", chars);
        snprintf(g_crash_marker_path, sizeof(g_crash_marker_path), "%s/moh-crash.marker", chars);
        snprintf(g_crash_report_path, sizeof(g_crash_report_path), "%s/moh-crash-report.log", chars);
        env->ReleaseStringUTFChars(directory, chars);
        installCrashDiagnostics();
        appendRuntimeLog("Diagnostics: native crash handlers installed");
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeSetPadState(
    JNIEnv*, jobject, jint buttons, jint a, jint b, jint x, jint y,
    jint black, jint white, jint lt, jint rt, jint lx, jint ly, jint rx, jint ry) {
    const uint8_t analog[8] = {
        (uint8_t)a, (uint8_t)b, (uint8_t)x, (uint8_t)y,
        (uint8_t)black, (uint8_t)white, (uint8_t)lt, (uint8_t)rt };
    moh_android_pad_set((uint16_t)buttons, analog,
                        (int16_t)lx, (int16_t)ly, (int16_t)rx, (int16_t)ry);
}

extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeRequestGameStart(JNIEnv*, jobject) {
    g_runtime_init_requested.store(true);
    char line[192];
    snprintf(line, sizeof(line),
        "UI: game start requested; renderer_running=%d xbe_bytes=%zu entry=0x%08X thunk=0x%08X",
        g_running.load() ? 1 : 0, g_xbe_image.size(), g_xbe_entry, g_xbe_kernel_thunk);
    appendRuntimeLog(line);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeStatus(JNIEnv* env, jobject) {
    /* Lock-free on purpose: the render thread holds g_game_dir_mutex for
     * the whole duration of entry(), and the old try_to_lock version
     * answered "runtime ocupado" exactly while the guest was running. The
     * XBE fields below are import-time snapshots (see
     * nativeSetGameDirectory); everything else is atomic. */
    char message[640];
    const bool xbeReady = hasGameXbe();
    /* Lote D: shown= na linha de status da UI (frames guest na tela). */
    unsigned long long pShown = 0, pFlips = 0;
    xbox_FramebufferPresentStats(&pFlips, nullptr, &pShown, nullptr,
                                 nullptr, nullptr, nullptr, nullptr,
                                 nullptr, nullptr);
    const long long entryMs = g_entry_start_ms.load();
    if (g_entry_running.load() && entryMs >= 0) {
        const long long elapsed = bootElapsedMs() - entryMs;
        snprintf(message, sizeof(message),
            "stage=%d render_frames=%llu game_frames=%llu flips=%llu shown=%llu error=0x%08X. XBE %s (%zu bytes); %s; entry=0x%08X thunk=0x%08X; runtime_stage=%d (%s). entry_running=1 elapsed=%llds.",
            g_stage.load(), g_frames.load(), g_game_frames.load(), pFlips, pShown, static_cast<unsigned int>(g_error.load()),
            xbeReady ? "imported" : "not imported", g_xbe_bytes_cached, g_xbe_validation_cached,
            g_xbe_entry_cached, g_xbe_thunk_cached, g_runtime_stage.load(), g_runtime_status.c_str(),
            elapsed / 1000);
    } else {
        snprintf(message, sizeof(message),
            "stage=%d render_frames=%llu game_frames=%llu flips=%llu shown=%llu error=0x%08X. XBE %s (%zu bytes); %s; entry=0x%08X thunk=0x%08X; runtime_stage=%d (%s).",
            g_stage.load(), g_frames.load(), g_game_frames.load(), pFlips, pShown, static_cast<unsigned int>(g_error.load()),
            xbeReady ? "imported" : "not imported", g_xbe_bytes_cached, g_xbe_validation_cached,
            g_xbe_entry_cached, g_xbe_thunk_cached, g_runtime_stage.load(), g_runtime_status.c_str());
    }
    return env->NewStringUTF(message);
}

extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeStart(
    JNIEnv* env, jobject, jobject javaSurface) {
    ANativeWindow* newWindow = ANativeWindow_fromSurface(env, javaSurface);
    if (!newWindow) {
        appendRuntimeLog("Renderer: nativeStart got no window; surface ignored");
        return;
    }
    if (g_running.exchange(true)) {
        /* Render thread already alive (rotation, or return from
         * background): queue a surface reattach. The render thread swaps
         * the EGL window surface; the guest keeps running. */
        std::lock_guard<std::mutex> lock(g_surface_mutex);
        if (g_pending_window) ANativeWindow_release(g_pending_window);
        g_pending_window = newWindow;
        appendRuntimeLog("Renderer: surface reattach queued");
        return;
    }
    if (g_thread.joinable()) g_thread.join();
    g_thread = std::thread(renderLoop, newWindow);
}


extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeSurfaceLost(JNIEnv*, jobject) {
    /* Surface gone (app backgrounded, rotation): only the EGL window
     * surface goes away. The render thread keeps looping and the guest
     * keeps running; presenting resumes on the next nativeStart. This is
     * deliberately not nativeStop: stopping here is what used to kill
     * the game whenever the app left the foreground. */
    std::lock_guard<std::mutex> lock(g_surface_mutex);
    g_detach_requested = true;
    appendRuntimeLog("Renderer: surface loss reported; detach queued");
}


extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeShutdown(JNIEnv*, jobject) {
    g_running.store(false);
    std::lock_guard<std::mutex> lock(g_game_dir_mutex);
    shutdownXboxRuntimeLocked();
    g_runtime_status = "runtime shut down";
}

extern "C" JNIEXPORT void JNICALL
Java_com_cleiltonbr_moheuropeanassault_MainActivity_nativeStop(JNIEnv*, jobject) {
    g_running.store(false);
    if (g_thread.joinable()) g_thread.join();
}
