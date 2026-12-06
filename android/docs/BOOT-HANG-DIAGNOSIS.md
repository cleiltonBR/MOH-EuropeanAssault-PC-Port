# Boot hang diagnosis — Android, 2026-12-06

Device evidence: CI APK from draft PR #2, XBE imported (3,686,400 bytes,
XBEH valid, entry `0x001EF095`, thunk `0x002FE5C0`), D3D device created
(stage=6, 77 render frames, blue clear), touch controls rendering. After
pressing INICIAR JOGO the status line changed to
"runtime ocupado; diagnóstico local disponível" and the game never produced
a frame (`game_frames=0`) for 12+ minutes. No crash marker, no tombstone;
all historical exits are `[REMOVE TASK]`.

## What the evidence proves

1. **The guest entry point was called and is blocked inside it.**
   `nativeStatus()` answers "runtime ocupado" only when
   `try_to_lock(g_game_dir_mutex)` fails. The render thread holds that
   mutex for the whole duration of `initializeXboxRuntimeLocked()`, which
   includes the `entry()` call. So the render thread is inside the
   generated entry function, not crashed and not idle.
2. **The guest is blocked before its first trapped-device access.**
   With `RECOMP_AC97_READY=1`, `MemoryLayoutInit` makes the APU register
   window (first 0x30000 bytes of the MCPX aperture) `PROT_NONE`,
   `ac97_arm_write_trap()` makes the AC'97 bus-master page read-only, and
   `xbox_OhciInit()` makes both OHCI blocks `PROT_NONE`. The only
   SIGSEGV/SIGBUS handler installed was the fatal crash reporter, which
   logs and re-raises — so a first touch of any of those registers would
   have killed the process and left a crash marker. None exists. The guest
   is therefore stuck in plain-RAM spins, kernel waits, file I/O, D3D /
   vblank waits, or very slow static initialisation — all upstream of
   audio, USB and the D3D fence.
   (Correction: the `runtime_stage=1` in the first screenshot was the
   pre-start import stage, not the hang stage — the status line at hang
   time was unreadable because of the mutex. The heartbeat added below
   reports the real `runtime_stage` while the guest runs.)
3. **The old status line hid this.** `nativeStatus()` could not report
   `stage` / `runtime_stage` / `game_frames` while the guest ran, and
   `moh-runtime.log`'s last 48 KiB were almost entirely two full
   `/proc/self/maps` dumps, so the runtime lines naming the blocking step
   were omitted from the shared log.

## Entry path (disassembly, `recompilation/` metadata)

`xbe_entry_point` (0x001EF095, `gen/recomp_0014.c:6211`) →
`sub_001EF420` → `PsCreateSystemThreadEx` with routine `0x1EF388`
(run **inline** on the calling thread: Android never calls
`xbox_SetThreadMode(SPAWN)`, default is `INLINE`) → CRT trampoline
`sub_001EF388` → game's main thread `sub_001EF021` (CRT init,
`_initterm`, C++ static initialisers) → game main `sub_000120E0` →
`sub_00011F90` (D3D-init container) → `sub_00013840` → `sub_001C2480`
(D3D device/mode setup) → `sub_002D9CE0` / `sub_002D8750` /
`sub_002DBF80` → `D3D_BlockOnTime` (`sub_002DE0C0`).

**D3D runs before DirectSound** (proven): DirectSound creation
(`sub_00197022`) is reached only via `sub_00081B30`, called from game
main *after* D3D init. So the APU/DSP handshake cannot be the boot
blocker — the APU bootstrap and MMIO handler are still required (the
guest dies or spins there later), but they are not what is stuck now.
`game_frames=0` bounds the block to before the first frame hook
(`sub_000137C0`, first reached inside `sub_0007FCA0`/`sub_000806B0`).

## Ranked block hypotheses

**Update (Round 3, device log 14:00): H1 and H2 are ruled out** — the
freeze is in the CRT timer-queue startup (`sub_00011C00`), which runs
before D3D init (`sub_00013840`) in `sub_00011F90`. H3 below, as
promoted, is the leading mechanism. H1/H2 are kept here for the record;
they were never reached in the 14:00 run.

- **H1 (leading) — fence stall.** Three unbounded plain-RAM spins in
  the BlockOnTime neighbourhood: (A) semaphore tail,
  `while (fence < *semaphore)` (`gen/recomp_0020.c:31587`) — the
  semaphore word is written only by the push-buffer executor on
  `BACK_END_WRITE_SEMAPHORE_RELEASE`, and only if `s_sem_va` was set
  via `nv2a_pb_set_semaphore_target`; (B) PFB flush bit,
  `while (MEM32(reg+0x100410) & 0x10000)` (`sub_002DDDF0`), cleared
  only by the `nv2a_flush_ack_thread` when lag ≤ `s_flush_ahead`
  (262144); (C) register-block flag poll via `sub_002E1A30` (clearer
  undetermined). **The failure mode:** `sub_002DE0C0_enter`
  (Android hook) installs the semaphore target + sw-method handler, but
  **bails silently, with no log**, if the device pointer is unreadable,
  the device is 0, the semaphore pointer/word is unreadable, or the
  semaphore is 0/unaligned. If it bails on the *first* BlockOnTime,
  `s_sem_va` stays 0 and the tail spin can never exit — and there is no
  retry, because the first BlockOnTime never returns. The hook now logs
  every bail reason to `moh-runtime.log` (see below).
- **H2 (close second) — DMA_GET poll** (`sub_002E0B30`,
  `gen/recomp_0021.c:2236`): `while ((MEM32(dev+0x24) ^
  MEM32([dev+0x1C20]+0x44)) & 0xFFFFFFF)` — waits for DMA_GET to catch
  the submitted counter; nothing in the loop advances it, it depends
  entirely on the host ack thread's scan setting GET=PUT. Reached via
  `sub_002D9CE0`, the 2nd D3D call in `sub_001C2480`, before
  `sub_002D8750`'s BlockOnTime.
- **H3 (promoted by Round 3 — leading) — CRT timer-worker deadlock**
  (`sub_001EFF99` → worker `0x1EFDB1`): the creator holds CS `0x382804`
  across an infinite `KeWaitForSingleObject` on the worker startup
  KEVENT, while the worker enters that same CS in its loop
  (`sub_001EFE34`) — and its trampoline re-runs the initializer-list
  walker `sub_001EF139` under CS `0x3827E0` before the routine. The
  earlier "gated by `MEM32(0x5282E0) != 0`, zero xrefs" reading was
  wrong: `sub_001EFF99` is called by `sub_001BFD11` ← `sub_001BFDC3` ←
  `sub_00011C00` ← `sub_00011F90`, i.e. during game-main init, after
  `_initterm` finished — the timer queue is created unconditionally
  there. See Round 3 for the full mechanism and the bogus-handle
  defect found in the same path.
- **Ruled out:** `NtWriteFile` + infinite wait (`sub_001EF5A6`) is only
  reachable at the very end of game main, after all frame-hook calls;
  vblank (no vblank wait site in the traced prefix; `AvSetDisplayMode`
  is never called from generated code); the fence-ring scan in
  `sub_002DDBF0` is bounded (64 entries).

## Root causes found by comparing `native_entry.cpp` with desktop `main.c`

| # | Gap on Android | Evidence | Effect |
|---|---|---|---|
| 1 | **No POSIX MMIO fault handler.** `xbox_PosixMmioFault` had no production caller (only a unit test). Desktop routes faults through its VEH. | `grep` over `source/` + `android/`; `native_entry.cpp` installed only `fatalSignalHandler` | The APU/AC97/OHCI traps are lethal from the moment they are armed: the first device-register access dies instead of being emulated. |
| 2 | **APU bootstrap missing.** `native_entry.cpp` never called `mcpx_apu_init_standalone()`; desktop `main.c:1157` does, gated on `RECOMP_AC97_READY`. | `grep mcpx_apu_init_standalone` in `android/` — no call site | With registers trapped and `g_apu_state == NULL`, the trap declines every access; with registers as plain RAM, DirectSound spins forever on the DSP handshake (see `main.c` comment at the AC97 block). |
| 3 | **`recomp_dispatch_init()` never called.** Desktop `main.c:1227` builds the flat dispatch table before the entry point. | `grep recomp_dispatch_init` in `android/` — no call site | Every indirect call falls back to a binary search over the whole function table; for 21,000+ functions that reads as a hang during static init. Symbol exists in `libmoh_generated_recomp_arm64.a` (`T recomp_dispatch_init`). |
| 4 | **Desktop switches missing.** `RECOMP_DISPATCH_GATE`, `RECOMP_FLUSH_AHEAD=262144`, `RECOMP_APU_LAG*` were never set on Android. | `main.c:1071-1115` vs `native_entry.cpp` defaults | DirectSound DPC/list race (documented crash entering the campaign without the gate); no bounded flush overlap; audio stream read without the 20 ms lag the desktop needs. |
| 5 | **Path init order.** Android did `xbox_path_init` before `xbox_kernel_init`; desktop does kernel → paths → bridge. | `main.c` Steps 3–5 vs old `native_entry.cpp` | Unproven as a blocker, but now matches the desktop order. |
| 6 | **No hang diagnostics.** No watchdog, no heartbeat, no step timestamps. | — | A stuck boot was indistinguishable from a slow one. |

## Fixes applied (branch `android-port-playable`)

In `android/app/src/main/cpp/native_entry.cpp` only; Windows build
untouched.

- **POSIX MMIO fault handler** (`installMmioFaultHandler`, AArch64 only):
  installed just before `entry()`. SIGSEGV/SIGBUS first go to
  `xbox_PosixMmioFault` (APU → `apu_hook_handle_mmio_posix`, AC'97 →
  `xbox_Ac97PosixFault`, OHCI → `xbox_OhciHandleMmio`); a fault it
  declines falls through to the existing fatal crash reporter, so real
  crashes still produce the marker, register dump and tombstone.
- **APU bootstrap in desktop order** (after `MemoryLayoutInit`, before
  OHCI/kernel), gated on `RECOMP_AC97_READY`. Restorable switch:
  `RECOMP_APU_BOOTSTRAP=0` restores the old behaviour (no APU model).
  A failed init now shuts guest memory down instead of leaving it mapped.
- **`recomp_dispatch_init()`** before `entry()`; failure is non-fatal
  (binary search fallback), as on desktop.
- **Desktop switch parity** (only-if-unset, so testers can override):
  `RECOMP_DISPATCH_GATE=1`, `RECOMP_FLUSH_AHEAD=262144` (bounded form),
  `RECOMP_APU_LAG=960`, `RECOMP_APU_LAG_BA=00001E70-00001E7C`,
  `RECOMP_APU_LAG_LOOP=2400`. `RECOMP_FB_WINDOW`/`RECOMP_GPU` stay unset
  (desktop framebuffer window; Android uses the EGL surface).
- **`xbox_path_init` moved after `xbox_kernel_init`** (desktop order).
- **Diagnostics:**
  - `nativeStatus()` is lock-free (atomics + import-time XBE snapshot):
    it now reports `stage`, `render_frames`, `game_frames`,
    `runtime_stage` and `entry_running=1 elapsed=Ns` while the guest
    runs. "runtime ocupado" can no longer appear.
  - `/proc/self/maps` dumps replaced by `appendMapsSummary()` (guest-window
    mappings only + totals) in both the pre-entry and crash paths.
  - Every init step logs `[+SS.mmm] BEGIN/END <step>`; the last BEGIN line
    in the next log names the blocking step.
  - A detached heartbeat thread logs every 2 s while `entry()` runs:
    `Heartbeat: t=+Ns runtime_stage=N render_frames=N game_frames=N
    esp=0x… eax=0x… icall_count=N last_icall=0x…` (guest ESP/regs sampled
    through the render thread's TLS, as the kernel watchdog does).

## What the next device run should show

1. Press INICIAR JOGO, wait 60 s, read the status line: it must now show
   live numbers, e.g.
   `stage=6 render_frames=N game_frames=N … runtime_stage=5 (starting
   recompiled XBE entry point). entry_running=1 elapsed=42s.`
   If `game_frames` stays 0 but `elapsed` grows, the guest is still stuck
   — go to the log.
2. COMPARTILHAR LOGS, then look for, in order:
   - `Runtime: emulated APU up` — APU bootstrap worked.
   - `Runtime: POSIX MMIO fault handler installed …` — the handler is in
     place before the entry call.
   - `Runtime: flat dispatch table built` — dispatch init worked.
   - **`D3D/NV2A synchronization installed: device=0x… semaphore=0x…`**
     — decisive for H1. **Absence + hang = either the `_enter` hook
     bailed on the first BlockOnTime** (the log now also prints the exact
     bail reason: device unreadable / device 0 / semaphore unreadable /
     semaphore 0 / unaligned) **or BlockOnTime was never reached at all**
     — see Round 3 below: the 14:00 log proved the second case.
     Presence proves the semaphore target was registered, and the stall
     is downstream (executor/ack thread not running the release).
   - The last `[+…] BEGIN …` line with no matching `END` — **that is the
     blocking step** (memory init / APU / OHCI / kernel / bridge /
     dispatcher lookup / entry).
   - `Heartbeat:` lines every 2 s. **Correction (Round 3): the heartbeat
     `esp` is the guest STACK pointer (0x00F7F554 in the 14:00 log, stack
     0x00780000..0x00F80000), not the code PC — the ESP-range mapping in
     the previous version of this section is wrong and must not be used
     to locate the spin. The locator is `last_icall` (the frozen
     indirect-call target) plus, from Round 3, `blocked_caller`,
     `blocked_cs`, `stack_ret` and `icall_ring`. If `last_icall` changes
     between samples the guest is making progress (slow init); if it is
     frozen for minutes the guest is blocked in one kernel call — send
     those values, they name the call.
   - A `FATAL NATIVE SIGNAL` line means a fault the MMIO handler declined:
     send the `fault_addr`/`pc`/`guest_x86` block, it names the exact
     access.
3. If the game reaches the title screen, `game_frames` becomes non-zero
   and the heartbeat keeps showing `runtime_stage=6` after `entry()`
   returns (it should not return while the game runs).

## Still open (needs the device log to settle)

- Whether the DSP handshake completes once the APU model is up (the
  previous session fixed the DSP-alive gate; the APU was never started,
  so that fix was never exercised on device).
- `nativeShutdown()` still takes `g_game_dir_mutex`, which the render
  thread holds while `entry()` runs — destroying the activity mid-boot
  will block the UI thread. Not changed in this fix; needs a shutdown
  redesign, not a boot fix.

## Round 3 — device log 2026-12-06 14:00 (APK from PR #2 run #262, head `9e147e6`)

### What the log proved

- All init steps succeed in ~2.2 s (MemoryLayoutInit, APU bootstrap,
  OHCI+InputInit, kernel_init, thunk bridge, dispatcher lookup,
  `recomp_dispatch_init`, MMIO handler installed). `entry()` called at
  +2.205 s. Status line works: `stage=6 render_frames=113 game_frames=0
  runtime_stage=5 entry_running=1 elapsed=97s`.
- Heartbeat FROZEN from t=+4.205 s to t=+108.217 s, identical every 2 s:
  `esp=0x00F7F554 eax=0x00000000 ecx=0x00F81180 edx=0xFFFFFFFD
  icall_count=3656 last_icall=0xFE000004`. No crash marker, no tombstone.
- **No `D3D/NV2A synchronization installed` line anywhere.**

### What `0xFE000004` is

A synthetic kernel thunk: slot 1 → `0xFE000000 + 1*4`. From
`recompilation/xbe-analysis.json` `kernel_imports` (120 entries): slot 1
= ordinal 277, **`RtlEnterCriticalSection`** (thunk `0x002FE5C4`).
The guest is blocked inside the host `EnterCriticalSection` on a guest
CS, held by another host thread (the POSIX CS is a recursive pthread
mutex, so same-thread re-entry cannot block). `ecx=0x00F81180` is a guest
heap pointer (heap base `0x00F80000`, so 0x1180 in — timer-worker/thread
heap objects; worker stacks are heap-allocated 512 KB slices).
`edx=0xFFFFFFFD` (-3) is a leftover high dword from 64-bit timer
arithmetic in the CRT timer code (`KeQueryInterruptTime` − due time
with borrow), not a wait status.

### H1 and H2 are ruled out

`sub_00011F90` calls `sub_00011C00` (CRT timer-queue creation) **before**
`sub_00013840` (D3D init). The freeze is in the timer-queue startup,
before any D3D code runs — which is also why the sync-install line is
absent: `sub_002DE0C0` was never reached, so its hook never fired. The
hook's log sink is not broken; there was nothing to log yet.

### Leading mechanism — CRT timer-queue startup deadlock

- Main thread: `sub_001EFF99` holds CS `0x382804` across an infinite
  `KeWaitForSingleObject` on the worker startup KEVENT (stack-built
  NotificationEvent, guest `0x00F7FC44`).
- Worker thread (`0x1EFDB1` via trampoline `0x1EF388`, which re-runs the
  initializer-list walker `sub_001EF139` under CS `0x3827E0`): signals
  startup, then loops in `sub_001EFE34` and enters CS `0x382804`.
- The two threads contend on `0x382804`/`0x3827E0` and neither
  progresses. The 14:00 log cannot say which CS or which thread — the
  heartbeat read only the render thread's TLS, `g_icall_trace` is
  global, and the `[CS]` contention report (holder thread, `owner_site`,
  backtrace) went to stderr/logcat only. The Round 3 logging below
  closes exactly that gap.

### Code defect found in the same path — bogus-handle fallback

`bridge_KeSetEvent`, `bridge_KeWaitForSingleObject`,
`bridge_KeWaitForMultipleObjects` and `xbox_KeSetEventGuest` fell back
to `XBOX_TO_NATIVE(guest_va)` — the guest address itself as a HANDLE —
when no shadow or handle-table entry resolved. On POSIX, `SetEvent` on
such a handle fails silently (kind check), but a wait on it does not:
`wait_single()` reads the "object" kind from guest memory and its
default case reports an unrecognized kind as signalled, so the wait
"succeeds" at once. A worker whose wait spuriously succeeds then walks
into a critical section its creator still holds, while the creator's
own wait never returns because the worker's signal went to a handle
nobody waits on. That is exactly the frozen shape above.

Fix (this round, `source/xboxrecomp-0.16.0/src/kernel/kernel_bridge.c`):
no unresolvable event address is passed as a HANDLE any more.
`KeSetEvent` on an unresolvable address is a no-op (as its silent
failure was); an unresolvable single wait returns
`STATUS_UNSUCCESSFUL` (the pre-shadow behaviour — every guest wait site
that matters retries on it); a multiple wait drops unresolvable
objects and waits on the resolved subset, returning
`STATUS_UNSUCCESSFUL` if none resolve (WaitAny result indices are
mapped back to the caller's array). Restorable switch:
`RECOMP_BOGUS_HANDLE=1` restores the old fallback. Windows build
untouched.

### Round 3 logging (makes the next run decisive)

- `kernel_bridge.c`: shared blocked-call state (`g_moh_blocked_caller`,
  `g_moh_blocked_ordinal`, `g_moh_blocked_slot`, `g_moh_blocked_cs_va`)
  set at every kernel-thunk dispatch entry and before every blocking
  `RtlEnterCriticalSection`; `PsCreateSystemThreadEx` spawn lines,
  worker-started lines, startup-event signal lines and KEVENT-shadow
  lines now also go to `moh-runtime.log` (Android only).
- `kernel_rtl.c`: the `[CS]` contention report (lock VA, holder thread,
  `owner_site`, depth, enters/leaves) now also goes to
  `moh-runtime.log`; holder globals (`g_moh_blocked_holder_tid`,
  `g_moh_blocked_owner_site`, `g_moh_blocked_depth`) for the heartbeat.
- `native_entry.cpp` heartbeat v2: `blocked_caller`, `blocked_cs`,
  `blocked_ord`, `blocked_slot`, `holder_tid`, `owner_site`, `depth`,
  `stack_ret` (top 4 return addresses on the main thread's guest
  stack), `icall_ring` (last 4 indirect-call targets), and a
  `[DEADLOCK?]` line after 6 s with no guest progress (repeated every
  20 s while frozen).

### What the next device run should show

In order, after INICIAR JOGO:

1. `PsCreateSystemThreadEx #2: routine=0x001EF388 ctx1=0x001EFDB1
   ctx2=0x00F7FC44` — the timer worker is being created (routine =
   trampoline, ctx1 = worker routine, ctx2 = startup KEVENT).
2. `PsCreateSystemThreadEx: spawned worker 0x001EF388 ...` (not "running
   worker inline" and not "out of thread stacks").
3. `Worker thread started: ctx1=0x001EFDB1 ctx2=0x00F7FC44 ...` — the
   worker actually runs on its own host thread.
4. `KEVENT shadow created: guest 0x00F7FC44 (notification) ...` and a
   second shadow line for the queue event — both KEVENTs resolved to
   host events.
5. `KeSetEvent: startup event 0x00F7FC44 signalled caller=0x001EFE1E` —
   the worker signalled startup.
6. Either the boot proceeds past the timer creation into D3D init
   (`D3D/NV2A synchronization installed: device=… semaphore=…` appears
   and `game_frames` eventually becomes non-zero), **or** a `[CS]`
   line and a `[DEADLOCK?]` line name the blocked caller, the CS VA,
   the holder thread and where it took the lock, and `stack_ret` names
   the stuck call chain. Send the whole log either way.

## Round 4 — device log 2026-12-06 14:32 (APK from PR #2 run #263, head `861254d`)

### Correction to Round 3's model

Round 3 said the deadlock was on CS `0x382804` (timer-queue startup,
creator vs worker). The 14:32 log proves otherwise: the blocked CS is
a **heap object `0x00F81610`**, the blocked caller is **`0x001F2D1A`**
(inside the CRT heap allocator `sub_001F2CC5`, i.e. the main thread is
blocked in **malloc**), and the holder took it via the wrapper at
**`0x001C01D1`**. The timer worker spawned fine (host tid 1009) and
the startup event was created — the timer-queue startup is no longer
the blocker; the boot now stalls one step later, in the heap.

### What the 14:32 log proved

- Init passes in ~0.1 s; `entry()` at +17.462 s. Workers spawn on real
  host threads (timer worker `ctx1=0x001EFDB1 ctx2=0x00F7FBFC`, host
  tid 1009; KEVENT shadow created for guest `0x00F7FBFC`
  notification, plus a second shadow for `0x01182D60`
  synchronization). No "running worker inline" lines — the Round 3
  spawn fix worked.
- Heartbeat v2 frozen from t=+19.462 s to +85.467 s, identical every
  2 s: `stage=5 render_frames=137 game_frames=0 esp=0x00F7F554 eax=0
  ecx=0x00F81180 edx=0xFFFFFFFD icall_count=3649 last_icall=0xFE000004
  blocked_caller=0x001F2D1A blocked_cs=0x00F81610 blocked_ord=277
  blocked_slot=1 holder_tid=0 owner_site=0x001C01D1 depth=1
  stack_ret=0xAE39F78F,0x00000000,0x0000001B,0x00000000
  icall_ring=0xFE000004,0xFE000008,0xFE000004,0xFE000008`.
  `[DEADLOCK?]` lines at 6 s, 20 s, 40 s, 60 s with the same values.
- `0x001C01D1` is the return address inside tiny wrapper
  `sub_001C01C3` (`mov eax,[esp+4]; add eax,4; push eax; call
  [0x2fe5c4]` = EnterCriticalSection(arg+4); `ret` at `0x001C01D1`),
  called from 94 tiny locked-accessor functions (e.g.
  `sub_001298F0`: Enter(obj+`0x16d4`); read byte at obj+`0x19`;
  Leave(obj+`0x16d4`)). Its sibling `sub_001C01D2` is the matching
  Leave wrapper.
- `0x001F2D1A` is the return address after the Enter icall at
  `0x001F2D14` inside `sub_001F2CC5` (CRT heap allocator, 1887 bytes,
  `0x001F2CC5`–`0x001F3424`; pushes `[esi+0x580]` as the CS, where esi
  = heap struct from `[ebp+8]`), i.e. the main thread is blocked in
  malloc. `sub_001F2CC5` is called via `sub_001F0167` (29-byte malloc
  wrapper pushing heap handle `[0x5361c4]`) from `sub_001F093C`.
- Blocked CS `0x00F81610` is a heap object (heap base `0x00F80000`).
  `ecx=0x00F81180` is a heap pointer; `edx=0xFFFFFFFD` (-3) is leftover
  high dword from 64-bit timer arithmetic, not a wait status.
- `0xFE000004` is `RtlEnterCriticalSection`, thunk slot 1, ordinal
  277; `0xFE000008` is `RtlLeaveCriticalSection`, ordinal 294.
  The icall ring alternates Enter/Leave, but `icall_count` is frozen,
  so the ring is history, not live progress.

### The deadlock, precisely

- **Waiter:** the main (render) thread, blocked in
  `RtlEnterCriticalSection` (ordinal 277) on the heap CS `0x00F81610`,
  called from malloc (`sub_001F2CC5`, return `0x001F2D1A`).
- **Holder:** some worker thread (not the main thread — see below)
  that took the same heap CS via the Enter wrapper `sub_001C01C3`
  (return `0x001C01D1`, depth 1). The holder's identity was NOT in
  the 14:32 log: the `[CS]` line said "held by thread 0" and
  `holder_tid=0`.
- **What the holder waits on:** unknown from the 14:32 log — that is
  exactly what Round 4 fixes the diagnostics to answer. Candidates:
  the holder is itself blocked in a kernel wait (KEVENT/IO) that only
  another thread can satisfy, or it is mid-malloc on a slow path
  (heap grow / `_heap_alloc` walking free lists) while the guest CPU
  lock starves it. The next log's `Threads:` line names every
  thread's last kernel call, so the holder's wait becomes visible.

### Why it is NOT a self-deadlock

The host CS is a **recursive pthread mutex, one per guest CS, shared
by every guest thread** — verified in `win32_compat.c`
(`InitializeCriticalSection` creates it with
`PTHREAD_MUTEX_RECURSIVE`; the same mutex is locked for every guest
thread). Same-thread re-entry therefore succeeds, and only a
different thread can block. The main thread cannot be waiting on a
lock it already holds. The holder is a worker.

### Diagnostic bugs the 14:32 log exposed (all fixed in Round 4)

1. **`holder_tid=0` / "held by thread 0":** `cs->OwningThread` is
   NEVER written anywhere in the codebase (only read in
   `kernel_rtl.c`; `InitializeCriticalSection` in `win32_compat.c`
   memsets the struct to 0). Fixed: `EnterCriticalSection` /
   `TryEnterCriticalSection` now set `OwningThread` from
   `GetCurrentThreadId()`, and `LeaveCriticalSection` clears it at
   depth 0. The `[CS]` line also now prints the slot's `owner_tid`
   (set by `xbox_cs_note_owner`), which was the only truthful source.
2. **`enters=506806141293 leaves=-5476376635781414549`:** `LONG` is
   `int32_t` in this codebase (`xbox_winnt.h:126`), but
   `g_cs_enters`/`g_cs_leaves` (32-bit) were printed with `%ld`
   (64-bit). The true counts are the low 32 bits: enters 365
   (`0x16d`), leaves 363 (`0x16b`) — 2 outstanding. Fixed to `%d`.
3. **`stack_ret=0xAE39F78F`:** the heartbeat read raw dwords at
   `[ESP]` (locals), not return addresses. Fixed: walk the EBP chain
   (`[EBP]` = saved frame pointer, `[EBP+4]` = return address),
   accepting only return addresses inside the guest code range
   (`0x00011000..0x0053D700`), with a code-range stack scan as
   fallback — the same rule the kernel watchdog's backtrace uses.
4. **Missing KeSetEvent startup line:** the log gate hardcoded guest
   address `0x00F7FC44` (`kernel_bridge.c`, the 14:00 run's stack
   address). The 14:32 run's startup KEVENT lives at `0x00F7FBFC`,
   so the line could never fire — its absence proved nothing about
   whether the worker signalled. Fixed: the startup event VA is
   recorded when the timer worker spawns (`ctx1 == 0x001EFDB1`,
   event = `ctx2`) and the gate compares against the recorded VA.
   The spawn log line now also carries `caller=`.
5. **Shared blocked-call state hides the holder:** `g_moh_blocked_*`
   names only the most recent caller across ALL threads, so the
   holder thread's own call was invisible. Fixed: a per-thread
   last-kernel-call table (`moh_thread_calls_snapshot`), printed by
   the heartbeat as a `Threads:` line (`tid=… caller=… ord=… cs=…`
   per guest thread). The `[CS]` contention report now also updates
   the holder globals unconditionally (not only inside the 16-report
   cap) and records the waiter's runtime thread id
   (`g_moh_blocked_waiter_tid`, printed as `waiter_tid=`).
   Note: runtime thread ids (`GetCurrentThreadId()`, starting at
   1001) are NOT Linux tids — the `[CS]` "thread 1010" and a worker
   `host_tid=1010` are different numbering schemes that happen to
   overlap.

### Round 4 changes (branch `android-port-playable`)

- `source/xboxrecomp-0.16.0/src/platform/win32_compat.c`:
  `OwningThread` maintained on Enter/TryEnter/Leave (POSIX only).
- `source/xboxrecomp-0.16.0/src/kernel/kernel_rtl.c`: `%d` counts;
  holder globals updated unconditionally from the slot;
  `g_moh_blocked_waiter_tid`; `[CS]` log line in `moh-runtime.log`
  now carries `holder_tid=` and the `[CRT lock]` tag;
  `RECOMP_CS_MODE=per-thread` bisect mode (one recursive mutex per
  (guest CS, thread); never ship — two threads could run the heap's
  linked-list surgery at once). The default stays one shared
  recursive mutex per guest CS; the pre-existing
  `RECOMP_CS_MODE=single` (one global lock for every guest CS) is
  deliberately NOT the default and is not set by the app.
- `source/xboxrecomp-0.16.0/src/kernel/kernel_bridge.c`: per-thread
  last-kernel-call table + `moh_thread_calls_snapshot`; dynamic
  startup-event VA recorded at timer-worker spawn; KeSetEvent gate
  compares against it; spawn log carries `caller=`.
- `android/app/src/main/cpp/native_entry.cpp`: heartbeat v3 —
  EBP-chain `stack_ret`, `waiter_tid=`, and the `Threads:` line;
  `g_hb_ebp` captured before `entry()`. `RECOMP_CS_MODE` is left
  unset on purpose (see the comment in the switches table).

### What the next device run should show

In order, after INICIAR JOGO:

1. `PsCreateSystemThreadEx: spawned worker 0x001EF388 ctx1=0x001EFDB1
   ctx2=0x00F7FBFC stack_top=… caller=0x…` (ctx2 varies per run —
   it is a stack address; the `caller=` is new).
2. `Worker thread started: ctx1=0x001EFDB1 ctx2=0x00F7FBFC …`.
3. `KEVENT shadow created: guest 0x00F7FBFC (notification) …` and the
   second shadow for `0x01182D60`.
4. `KeSetEvent: startup event 0x00F7FBFC signalled
   caller=0x001EFE1E` — the line Round 3 expected, now with the
   run's real event address. (If it still does not appear, the worker
   never reached `sub_001EFE1A` — that would be new evidence, not a
   logging bug.)
5. Either the boot proceeds — `D3D/NV2A synchronization installed`
   appears and `game_frames` becomes non-zero (menu) — **or** the
   heartbeat freezes again, and then the `Threads:` line names the
   holder thread (its `tid`, its last kernel call and its `cs=`),
   `holder_tid=` is a real runtime thread id (not 0), `owner_site=`
   names where it took the heap lock, and `stack_ret=` holds real
   guest return addresses inside `0x00011000..0x0053D700`. Send the
   whole log either way.
