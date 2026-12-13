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

## Round 5 — the holder is a worker parked in an INFINITE wait; the owner record was destroyed by an unbalanced Leave (2026-12-06, 15:07 log)

### The evidence (APK from run #264, head `327f0bb2`, round-4 diagnostics)

The round-4 diagnostics work — the `Threads:` line, the `caller=` fields
and the `KeSetEvent` line all appear — but the boot is still frozen, and
the log contradicts two round-4 expectations:

- `KeSetEvent: startup event 0x00F7FBFC signalled caller=0x001EFE20`
  appears. The startup signal works; the timer worker spawns.
- Frozen t=+23.077 s to +83.083 s: `stage=5`, `render_frames=218`,
  `game_frames=0`, `esp=0x00F7F554`, `icall_count=3649`,
  `last_icall=0xFE000004`, `blocked_caller=0x001F2D1A`,
  `blocked_cs=0x00F81610`, `blocked_ord=277`, `blocked_slot=1`,
  `stack_ret=0x002BEDA2,0x00268AD5,0x00000000,0x00000000`, icall ring
  alternating `0xFE000004/0xFE000008` (Enter/Leave).
- `Threads:` line, frozen:
  `tid=1003 caller=0x001F2D1A ord=277 cs=0x00F81610 | tid=1008
  caller=0x001ED67C ord=234 cs=0x003827E0 | tid=1009 caller=0x001EFE55
  ord=158 cs=0x00382804 | tid=1010 caller=0x001ED67C ord=234
  cs=0x83912EF0 | tid=1011 caller=0x001ED6CE ord=99 cs=0x003827E0`.
- **But `holder_tid=0`, `waiter_tid=0`, `owner_site=0x00000000`,
  `depth=0` — identical to before round 4 — and `[DEADLOCK?]` still
  says "held by host thread 0". And NO thread in the `Threads:` line
  has `cs=0x00F81610` except tid 1003 itself (the waiter).**
  Round 4's expectation (5) — "the `Threads:` line names the holder
  thread, `holder_tid=` is a real runtime thread id, `owner_site=`
  names where it took the heap lock" — did NOT happen.

### What the worker threads are actually doing

Ordinals from `recompilation/xbe-analysis.json` (`kernel_imports`, 120
entries; thunk base `0x002FE5C0`, 4 bytes per slot):

| ordinal | slot | function | thread | what it waits on |
|---|---|---|---|---|
| 234 | 22 | `NtWaitForSingleObjectEx` | 1008, 1010 | a handle, via the retry wrapper `sub_001ED659` (retries only on `0x101` ALERTED, returns on signal / `0x102` TIMEOUT / error) |
| 158 | 67 | `KeWaitForMultipleObjects` | 1009 | the CRT timer worker's loop (`sub_001EFDB1`): timer-queue events — its normal parked state |
| 99 | 23 | `KeDelayExecutionThread` | 1011 | a sleep, via wrapper `sub_001ED69D` (retries only on `0x101` when alertable) |

All three waits are **INFINITE** in this boot: `icall_count` is frozen
for 60+ s, so no worker wakes and re-waits (a finite timeout would
advance the count on every retry). `sub_001ED659` converts the caller's
millisecond timeout with `sub_001F0906` (`-ms*10000` 100 ns units;
`0xFFFFFFFF` → NULL = infinite); `sub_001ED69D` builds the
`Sleep(INFINITE)` sentinel `0x8000000000000000` when its millisecond
argument is `0xFFFFFFFF`.

The workers are generic CRT callback workers (`sub_001BFE7E` trampoline:
copies a 16-byte context, calls the function pointer in it). Their
waits are legitimate parked waits — **except that one of them holds
the heap lock across its wait**, which is the circular wait: the main
thread needs the heap lock to run D3D init (which is what would
eventually signal those waits), and the worker needs the main thread's
progress to wake up.

CSs in the `Threads:` line (`cs=` is the sticky last-Enter arg, not
necessarily what the thread holds now):

- `0x003827E0` — a CRT lock referenced from `0x001EF13C`/`0x001EF304`
  (CRT init walker); tids 1008/1011 last entered it.
- `0x00382804` — the CRT timer-queue CS (referenced from inside
  `sub_001EFDB1`); tid 1009 (timer worker) last entered it.
- `0x83912EF0` — tid 1010's last Enter; a guest VA in the kernel
  range, also the lock tid 1010 waited on in the 14:32 log. Entered
  via the locked-accessor wrapper `sub_001C01C3` (return `0x001C01D1`).

None of them is the heap lock `0x00F81610`, because `cs=` only shows
the LAST Enter — a worker that took the heap lock and then entered
another CS before waiting shows the other CS.

### What the main thread was allocating (stack_ret)

- `0x002BEDA2` is in `sub_002BED7C` (`0x002BED7C–0x002BEDA3`, called by
  `sub_002BEDA3`); `0x00268AD5` is in `sub_00268A70`
  (`0x00268A70–0x00268AEB`, called only by `sub_000E6410`). The malloc
  chain is `sub_000E6410` → `sub_00268A70` → `sub_002BED7C` → …
  → `sub_001F093C` → `sub_001F0167` (malloc wrapper) → `sub_001F2CC5`
  (CRT heap allocator) → `RtlEnterCriticalSection` (heap lock).
  `sub_001F093C` is called by D3D-section helpers (`sub_002D9380`,
  `sub_002DC240`, …), so the main thread is in **D3D init** when it
  hits the heap lock. The allocator itself is balanced (one Enter, one
  Leave, flag-guarded at `[ebp-26]`); inside the locked region it calls
  `NtAllocateVirtualMemory`/`NtFreeVirtualMemory` (heap growth, via
  `sub_001F2470`) and `RtlRaiseException` — no wait. So no worker is
  stuck *inside* `sub_001F2CC5` while in a wait; the holder took the
  lock in an outer scope and then waited.

### Why holder_tid is still 0 — correction of round 4

Round 4 assumed the owner record would name the holder once
`OwningThread` was written. It does not, and the pushed snapshot was
verified to contain the round-4 code (`git diff
origin/android-port-playable 37990c6` is empty; `win32_compat.c` in
`327f0bb2` has the writes), so this is a runtime failure, not a
missing push. The mechanism, established from the code:

1. The holder takes the heap lock through `xbox_RtlEnterCriticalSection`
   (the only take path — `RtlTryEnterCriticalSection`, ordinal 306, is
   NOT imported by this XBE, and no host code Enters a guest shadow CS
   directly). `xbox_cs_note_owner` records `owner_tid`/`owner_site`/
   `depth`, and `win32_compat.c` writes `OwningThread`.
2. **A spurious/unbalanced Leave then runs** (a `RtlLeaveCriticalSection`
   from a thread that is not the recorded owner — the guest's CRT heap
   code is balanced, so the culprit is elsewhere in the title's code).
   The old `xbox_RtlLeaveCriticalSection` called `xbox_cs_clear_owner`
   (slot `owner_tid` → 0) and then `LeaveCriticalSection`, whose
   pthread unlock by a non-owner fails with EPERM — **the mutex stays
   locked by the real holder while every record of the holder is
   erased**. The win32 `LeaveCriticalSection` also clears `OwningThread`,
   so the heartbeat's fallback read is 0 too.
3. `owner_site=0x00000000` and `depth=0` are **stale zeros, not proof
   the owner was never recorded**: the contention path only writes
   `g_moh_blocked_owner_site`/`g_moh_blocked_depth` in its if-branch
   (slot owner present); in the else-branch (owner 0) it left them
   untouched, so they printed whatever was there from boot (0).
   Round 5 zeroes them explicitly in that branch.

The holder is therefore a live worker thread (one of 1008/1010, in
`NtWaitForSingleObjectEx`, or 1011, asleep) that took the heap lock,
was parked in an INFINITE wait, and whose owner record was destroyed
by the unbalanced Leave. `RECOMP_CS_MODE` is still unset; the mutex is
the shared recursive one, so this is not a self-deadlock.

### Round 5 changes (branch `android-port-playable`)

- `source/xboxrecomp-0.16.0/src/kernel/kernel_rtl.c`:
  - **Leave guard** (`RECOMP_CS_GUARD`, default 1, `0` disables): a
    Leave from a thread that is not the recorded owner, or on a lock
    nobody holds, is skipped and logged (`[CS] UNBALANCED LEAVE
    cs=… caller=… owner_tid=… depth=… -- skipped`, first 8, stderr +
    `moh-runtime.log`) instead of clearing the owner record and
    attempting a doomed unlock. The owner thread's own later Leave
    still releases the lock. This is the fix for the destroyed owner
    record; it does not by itself unlock the mutex.
  - Per-thread held-lock set: `xbox_cs_note_owner` /
    `xbox_cs_clear_owner` now also maintain it
    (`moh_thread_hold_note`, kernel_bridge.c), so the heartbeat's
    `Threads:` line prints `holds=0x…` per thread — the independent
    witness that names the holder even if the slot record is lost.
  - Contention path zeroes `g_moh_blocked_owner_site`/`depth` in the
    else-branch (no more stale values).
  - `xbox_cs_counts()` accessor for the heartbeat balance.
- `source/xboxrecomp-0.16.0/src/kernel/kernel_sync.c` /
  `kernel_thread.c`:
  - **INFINITE-wait cap** (`RECOMP_WAIT_CAP_MS`, default `10000`):
    `xbox_nt_timeout_to_ms` returns the cap instead of `INFINITE`
    for a NULL timeout, and `xbox_KeDelayExecutionThread` caps the
    `Sleep(INFINITE)` sentinel `0x8000000000000000` the same way
    (the generic path would turn it into a huge ms via signed
    overflow on `INT64_MIN`). Finite waits are untouched. A capped
    wait returns `STATUS_TIMEOUT` (`0x102`), which the guest's
    wrappers already handle, so a worker holding the heap lock
    across a wait wakes after 10 s and can proceed to release it.
    `RECOMP_WAIT_CAP_MS=0` disables the cap. First 8 caps logged
    (`[WAIT] capped …`, stderr) and once per ordinal in
    `moh-runtime.log` (`[WAIT] ord=… INFINITE wait on 0x… capped to
    10000 ms`).
- `source/xboxrecomp-0.16.0/src/kernel/kernel_bridge.c`:
  - Thread-call table gains `holds[]` (up to 8 CSs per thread),
    `wait_obj` / `wait_ms` / `wait_active`; `moh_thread_wait_note`
    is called from the six wait bridges (ord 159/233/234/235/158/99)
    before the wait, so the snapshot shows `wait=0x…/INF`,
    `wait=0x…/Nms` or `wait=sleep/INF`. A new kernel call clears
    `wait_active` (the wait returned).
  - Snapshot format now prints `holds=` and `wait=` per thread.
- `source/xboxrecomp-0.16.0/src/kernel/kernel.h`: declarations for
  `moh_thread_hold_note`, `moh_thread_wait_note`,
  `moh_thread_calls_snapshot`, `xbox_cs_counts`, `xbox_wait_cap_ms`.
- `android/app/src/main/cpp/native_entry.cpp`:
  - `RECOMP_WAIT_CAP_MS=10000` added to the Windows-parity defaults
    (with the `RECOMP_CS_GUARD` note); the `RECOMP_CS_MODE` comment
    is corrected — the round-4 claim that "the per-thread kernel-call
    table now exposes which worker" the holder is was wrong.
  - Heartbeat v4: `cs_enters=%d cs_leaves=%d` on every line;
    `[DEADLOCK?]` prints `held by unknown thread (owner record
    empty …)` instead of `held by host thread 0` when the holder id
    is 0.

### What the next device run should show

In order, after INICIAR JOGO:

1. `[WAIT] ord=234 INFINITE wait on 0x… capped to 10000 ms` (and/or
   ord 158/99) — the cap fired. If no `[WAIT]` line appears, the
   waits were finite after all and the freeze has another cause.
2. `[CS] UNBALANCED LEAVE cs=0x00F81610 caller=0x… owner_tid=…` — if
   it appears, it names the thread that destroyed the owner record
   and confirms the round-5 mechanism. (Its absence is also
   informative: it would mean the spurious Leave already happened
   before this build's guard, i.e. only once per boot.)
3. The `Threads:` line now carries `holds=` and `wait=`, e.g.
   `tid=1008 … holds=0x00F81610 wait=0x00F7FBFC/10000ms` — the thread
   whose `holds=` contains `0x00F81610` IS the heap-lock holder, and
   its `wait=` names the object it is parked on.
4. Either the boot proceeds — `icall_count` advances past 3649 within
   ~10 s of the freeze, `D3D/NV2A synchronization installed` appears
   and `game_frames` becomes non-zero (menu) — **or** the heartbeat
   freezes again with a NAMED holder (`holds=0x00F81610` on one
   thread, `holder_tid=` a real id, `cs_enters - cs_leaves` showing
   the outstanding locks). Send the whole log either way; if it still
   freezes with a named holder parked on a named object, the next
   round signals that object (or bounds that wait) instead of
   guessing.

## Round 6 — the wait cap fires but unblocks nothing; the main thread holds its own lock; first real crash (2026-12-06, 15:47 log)

APK from PR #2 run #265, head `17bfc11a` (round 5). Two sessions in
one log: a previous session that ended in the first real native crash,
and the current session (start tap at +1.07 s) that hangs.

### The evidence (current session, 15:47:40)

- The cap **does** fire: `[WAIT] ord=234 INFINITE wait on 0x48000001
  capped to 10000 ms`, `[WAIT] ord=159 … 0x00F7FBFC capped to 10000 ms`,
  `[WAIT] ord=158 … 0x01182D60 capped to 10000 ms`. KeSetEvent startup
  signalled (caller `0x001EFE20`). Workers spawn normally.
- But nothing progresses: heartbeat frozen from t=+3.176 s to +69.184 s,
  `icall_count=3640` frozen, `esp=0x00F7F554`,
  `blocked_caller=0x001F2D1A`, `blocked_cs=0x00F81610`,
  `blocked_ord=277`, `game_frames=0`, `render_frames=53` frozen.
- `Threads:` shows `wait=0x48000001/10000ms` (tid 1008),
  `wait=0x01182D60/10000ms` (tid 1009), `wait=0x48000002/10000ms`
  (tid 1010), `wait=sleep/100ms` (tid 1011) — all frozen, none visibly
  waking in 60+ s.
- **New key datum:** `tid=1003 caller=0x001F2D1A ord=277
  cs=0x00F81610 holds=0x00F81610` — the MAIN thread itself is listed as
  HOLDING the very CS it is blocked entering. `cs_enters=621`,
  `cs_leaves=620` (exactly one outstanding Enter).
  `holder_tid`/`owner_site`/`depth` are STILL 0 in the heartbeat (but
  see the previous session's `[CS]` line below, where `holder_tid` IS
  correct).
- `render_frames=53` vs 113/137/218 in earlier sessions: the render
  thread stopped producing frames much earlier. That is the start tap
  happening sooner (+1.07 s vs +17–20 s before), so fewer frames
  accumulated before the freeze — not a separate regression.

### (a) Why the wait cap does not unblock anything — correction of round 5

The cap **is applied**, in every wait path, verified in code (not
assumed from the log lines):

- `xbox_nt_timeout_to_ms` (`kernel_sync.c`): a NULL timeout returns
  `RECOMP_WAIT_CAP_MS` (10000) instead of `INFINITE`. It is used by
  `xbox_NtWaitForSingleObject[Ex]`, `xbox_NtWaitForMultipleObjectsEx`,
  `xbox_KeWaitForSingleObject` and `xbox_KeWaitForMultipleObjects` —
  i.e. ordinals 159/233/234/235/158.
- `xbox_KeDelayExecutionThread` (`kernel_thread.c`): the
  `Sleep(INFINITE)` sentinel `0x8000000000000000` is capped the same
  way (ordinal 99).
- The `[WAIT]` lines in this log are printed by `moh_thread_wait_note`
  from the cap value, and the wait functions receive the capped ms —
  the workers DO wake after 10 s (their waits return `STATUS_TIMEOUT`
  `0x102`, which the guest wrappers handle) and re-wait or return.

So the cap works; it was aimed at the wrong blocker. **No worker holds
the heap lock** — `holds=` names only the main thread — so waking
workers cannot release it. The frozen heartbeat is misleading in two
ways, and round 5's reading of it was wrong:

- `icall_count` is the MAIN thread's TLS counter. It stays frozen
  because the main thread is blocked; it says nothing about whether
  workers woke. The workers have their own TLS counters, which the
  heartbeat never prints.
- `wait=` is sticky: `wait_active` clears only on the thread's next
  kernel-call note. A worker that wakes after 10 s and re-waits within
  one 2 s heartbeat interval looks frozen. The `Threads:` line cannot
  prove a worker never woke.

Round 5's model ("a worker holds the heap lock parked in an INFINITE
wait") is therefore **contradicted by this log**, not confirmed by it:
the cap fired, the workers' waits are capped, and still nothing moves,
because the holder is the main thread itself.

### (b) Self-deadlock — correction of round 4

Round 4 claimed "the boot hang cannot be a self-deadlock" because
`InitializeCriticalSection` creates a `PTHREAD_MUTEX_RECURSIVE` mutex
and the same mutex is locked for every guest thread. That reasoning was
correct about the code as written, and **the log contradicts it
anyway**: the main thread holds `0x00F81610` (per `holds=`, updated
only after a successful Enter, in `xbox_cs_note_owner`) and is blocked
entering the same CS from the same malloc (`blocked_caller=0x001F2D1A`,
`sub_001F2CC5` via `sub_001F0167`). The counts agree with exactly one
outstanding Enter (`621 - 620 = 1`), and no worker lists the heap lock
in `holds=`.

What the code rules out and what the log shows cannot both be true, so
one of these must hold on device (the log cannot distinguish them, and
round 6 fixes the consequence rather than guessing which):

1. The underlying mutex refuses its owner on some creation path — a
   non-recursive mutex for this CS, or a second mutex object answering
   for the same guest CS (e.g. the lazy-init race in
   `win32_compat.c` `EnterCriticalSection`/`TryEnterCriticalSection`:
   `if (!cs->LockSemaphore) InitializeCriticalSection(cs)`, and
   `InitializeCriticalSection` does `memset(cs, 0, …)` before creating
   the mutex — two threads racing first use can leave two mutexes
   behind one slot). Ordinals 306 (`RtlTryEnterCriticalSection`) and
   278/295 (`…AndRegion`) are NOT imported by the XBE (verified in
   `recompilation/xbe-analysis.json`), so the separate try-table in
   `kernel_bridge.c` is not involved.
2. The main thread is NOT blocked in the CS Enter at all: it acquired
   the lock (which is why `holds=` and `enters - leaves = 1` are
   exactly right) and is blocked afterwards waiting for the guest CPU
   (`guest_cpu_acquire`), while a worker spins in guest code holding
   the CPU without a kernel call. `blocked_caller`/`blocked_cs` are set
   at thunk entry and stay stale either way, so this log cannot tell
   (1) from (2).

Either way the fix is the same at this layer, and the next log is built
to tell them apart (see below).

### (c) The first real crash (previous session, 15:47:34)

`FATAL NATIVE SIGNAL: B fault_addr=0x75A6F5445C si_code=2
pc=0x7648157430 sp=0x76410AE330 lr=0x764815741C`, guest
`esp=0xF7FAE4 icall_count=0xA4F`, icall ring
`0xFE000008/0xFE000004/0x1551E0/0x1B5602`, `eax=ebx=0x7665445C`,
`ecx=0xF7FAEC`, `edx=0x839EC6B0`. Android exit reason=2, status=11,
pid 20096. Line just before the crash: `[CS] thread 1010 waiting on
guest lock 0x83912EF0 (held by thread 1003) holder_tid=1003 holder took
it at guest 0x001C01D1 (depth 1) enters=365 leaves=363` — so the
round-4 `OwningThread` fix DOES work for that lock.

Identification (hard arithmetic, not a guess):

- `fault_addr - mem_offset = 0x75A6F5445C - 0x7530900000 = 0x7665445C`
  **exactly equals guest `eax`/`ebx`**. The faulting access was
  `MEM32(0x7665445C)` — a write through a pointer that is a HOST
  `.so` address (module base in that session `0x7644d63000`), not a
  guest VA. A host pointer leaked into guest code.
- `pc` offset `0x33F4430` into `libmoh_android.so` resolves (local NDK
  build, `llvm-addr2line`) to `sub_00151FD0` + `0xC70`
  (`recomp_0009.c:71542`, in the `MEM32(eax) = esi` tail at
  `loc_00152049/51`, where `eax` is loaded from the guest stack
  `[esp+0x14]` — a caller-passed out-pointer). Caveat: the device
  `.so` is the CI build of the same commit, so the function is likely
  but not certain; the `fault_addr = eax + mem_offset` identity is
  build-independent.
- `sub_00151FD0` is a small CRT table/lookup helper (calls
  `sub_001B87BA`, `sub_001B8880`, `sub_00155010`, `sub_001B8809`,
  `sub_001B884D`); the icall ring's other guest functions are
  `sub_001551E0` (range check over a 5-entry table at `0x4F7450`) and
  `sub_001B5602` (`return ([arg0]+4 == arg1)`). The thread was in CRT
  init/heap code doing Enter/Leave pairs, before any D3D code.
- `x0/x1/x2 = 0xB40000778A9406C8 / 0xB4000078CA9BE650` are MTE-tagged
  heap pointers (top-byte tag), consistent with heap-allocated
  structures; `x10 = 0x7530900000` is the guest window base.

Most plausible cause: **heap corruption from the heap-lock defect in
(b)** — the same defect, manifesting as a crash in one run and a hang
in the next depending on interleaving. A corrupted CRT structure
holding a host-looking pointer is written through, and the unmapped
host address faults with SIGBUS. It is not caused by the wait cap or
by the unbalanced-Leave guard (neither touches the heap's pointers);
it is a pre-existing fault the hang had previously masked, because
earlier runs never got far enough into CRT init for the corrupt pointer
to be dereferenced. The round-6 lock fix is therefore also the crash
fix; if a crash recurs after it, the `fault_guest_va` field (below)
will say at once whether a host pointer leaked again.

### Round 6 changes (branch `android-port-playable`)

- `source/xboxrecomp-0.16.0/src/kernel/kernel_rtl.c`:
  - **Re-entry fast path** (`RECOMP_CS_REENTRY`, default 1, `0`
    disables): when the shadow slot's recorded owner re-enters its
    own CS (`slot->depth > 0 && slot->owner_tid == me`), the take is
    granted. The pthread mutex is tried first — on a healthy
    recursive mutex nothing changes. If `TryEnter` fails while the
    slot says this thread owns the lock, the take proceeds on the
    slot record (logged, first 8, stderr + `moh-runtime.log` as
    `[CS] RE-ENTRY …`) instead of deadlocking. This is correct Win32
    semantics (CSs are recursive) and it fixes mechanism (b)(1)
    regardless of which creation path produced the defective mutex.
    The bypassed level is counted in the new slot field `bypassed`.
  - **Bypass accounting in Leave:** a level taken through the fast
    path never locked the mutex, so its Leave consumes one `bypassed`
    level instead of unlocking; unlocking there would free the mutex
    while an outer mutex-backed level still holds it. `bypassed` is
    reset when the lock is fully released (`depth` hits 0), so a
    stale count can never skip a future unlock. Windows untouched.
  - **Blocked stage:** `moh_thread_block_note(1)` before the
    blocking `EnterCriticalSection` in the contention path, `0` after
    it returns — so `Threads:` can print `blocked=cs` and the next
    log can tell mechanism (b)(1) (blocked in the Enter) from (b)(2)
    (past the Enter, waiting for the CPU).
  - **`xbox_cs_blocked_holder(cs_va, …)`:** live holder lookup — the
    heartbeat now reads the shadow slot every sample, the same source
    the `[CS]` line reads, instead of the first-contention snapshot
    in `g_moh_blocked_*` (which is why the 15:47 heartbeat still read
    `holder_tid=0` while the `[CS]` line named thread 1003).
- `source/xboxrecomp-0.16.0/src/kernel/kernel_bridge.c`:
  - Thread-call table gains `blocked_stage`; `moh_thread_block_note`
    sets it; the snapshot prints `blocked=cs` for a thread inside the
    CS Enter.
- `source/xboxrecomp-0.16.0/src/kernel/kernel.h`: declarations for
  `moh_thread_block_note` and `xbox_cs_blocked_holder`.
- `android/app/src/main/cpp/native_entry.cpp`:
  - Heartbeat v5: `holder_tid`/`owner_site`/`depth` now come from the
    live slot lookup (falling back to the globals when the CS has no
    slot); new fields `cpu_owner=<tid> cpu_waiting=<n>` from
    `xbox_GuestCpuOwner()`/`xbox_GuestCpuWaiting()`; `[DEADLOCK?]`
    uses the live holder too.
  - Crash report gains `fault_guest_va=0x…` (`fault_addr` minus the
    guest window base), so the next crash log states the leaked guest
    VA directly.
- `source/xboxrecomp-0.16.0/tests/cs_reentry/` (new host test):
  drives the REAL `kernel_rtl.c` + platform shim — nested
  Enter/Enter/Leave/Leave balances, cross-thread exclusion holds,
  unbalanced Leave from a non-owner is skipped — plus the fast-path
  decision pinned with a non-recursive mutex stand-in (the old
  sequence times out re-entering; the new decision proceeds and
  balances, with the mutex still held after the bypassed level is
  left and free after the matching Leave). 12/12 pass on host.
  Local NDK build exit 0; `libmoh_android.so` contains
  `moh_thread_block_note` and `xbox_cs_blocked_holder` (`T`); zero
  undefined `xbox_`/`recomp_`/`ohci`/`apu_` symbols.

### What the next device run should show

In order, after INICIAR JOGO:

1. `[CS] RE-ENTRY cs=0x00F81610 owner is this thread 1003 but TryEnter
   failed -- proceeding on the slot record` — the fast path fired, i.e.
   mechanism (b)(1) was real and the re-entry was granted. If this line
   never appears and the boot still freezes, the thread was never
   re-entering — see 3.
2. `icall_count` advancing past 3640 within a few seconds of the
   freeze point, `D3D/NV2A synchronization installed` appearing and
   `game_frames` becoming non-zero (menu). That is the boot proceeding
   past the heap-lock stall.
3. If it still freezes, the decisive pair is `blocked=cs` on tid 1003
   vs `cpu_owner=<other tid> cpu_waiting=<n>` with no `blocked=cs`:
   - `blocked=cs` on the main thread + a `[CS] RE-ENTRY` line absent
     means the thread is blocked entering a lock it does NOT own —
     read `holder_tid` (now live) and that thread's `holds=`/`wait=`.
   - No `blocked=cs` anywhere + `cpu_owner` stuck on one worker tid
     for 60+ s means mechanism (b)(2): a worker spins in guest code
     holding the CPU. The next round then targets the guest-CPU lock,
     not the CS table.
4. If it crashes again instead of hanging, the crash line now carries
   `fault_guest_va=0x…`: a value `>= 0x70000000` that is not a guest
   mapping means another host pointer leaked into guest code; a value
   inside the guest image/stack/heap means a genuine guest bug.
   Send the whole log either way.

---

## Round 7 — the main thread spins inside the CRT heap allocator (2026-12-06)

### What the 16:20 log (round-6 APK, run #266, head `7d703905`) shows

**Note on the evidence: the log as shared is TRUNCATED** —
"[Earlier log content omitted; showing last 48 KiB.]" — only heartbeats
from t=+91.220 s to t=+201.232 s are visible. The early lines (init,
`[WAIT]` caps, `[CS] RE-ENTRY` if it fired, worker spawns) are NOT in
the visible excerpt. **Nothing below claims the RE-ENTRY line never
fired — it may be in the omitted part.** What is visible, frozen
identical every 2 s for 110+ s: runtime_stage=5, render_frames=282,
game_frames=0, esp=0x00F7F554, icall_count=3649 (back to the round-4/5
value, not 3640 from the 15:47 session), last_icall=0xFE000004,
blocked_caller=0x001F2D1A, blocked_cs=0x00F81610, blocked_ord=277,
cs_enters=621, cs_leaves=620, stack_ret=0x002BEDA2,0x00268AD5. No crash
marker, no tombstone, no historical exits.

### The key datum: the CS layer is proven correct, and round 6's model is wrong

The round-6 live-holder reading WORKS: the heartbeat now says
**holder_tid=1003, owner_site=0x001F2D1A, depth=1**, and `[DEADLOCK?]`
says "held by thread 1003 (took it at guest 0x001F2D1A, depth 1)".
The holder is the MAIN thread itself, which took the heap lock at the
malloc Enter (0x001F2D1A) at depth 1 — a single take, not a re-entry.
**cpu_owner=1003, cpu_waiting=4** — the main thread OWNS the guest CPU
lock and all 4 workers wait for it. And the `Threads:` line shows NO
`blocked=` field for any thread.

Per round 6's own decision tree, `blocked=cs` would mean blocked inside
`EnterCriticalSection`; its absence plus cpu_owner=1003 means the main
thread is NOT blocked in Enter at all — it already holds the heap lock
at depth 1 AND owns the guest CPU, and is stuck somewhere else while
holding both. **Correction to round 6:** the thread was never blocked
re-entering the lock. The round-6 "self-deadlock" conclusion is wrong
for this instance, and the re-entry fast-path therefore did not fire
for this call (a first-level Enter, not a re-entry). Whether it ever
fired in this session is unknowable from the truncated log — see
"RE-ENTRY: what this log can and cannot tell" below.

### Where the main thread actually is: spinning in the allocator, after the Enter

The four candidates from the round-7 analysis, with the evidence:

- (a) **Inside the CRT heap allocator `sub_001F2CC5` AFTER acquiring
  the lock — spinning on a heap free-list / heap validation loop.
  CONFIRMED as the only consistent location.** The thread holds the
  heap CS at depth 1, owns the guest CPU, has made no kernel call
  since the Enter (icall_count frozen at 3649; `blocked_caller` is
  stale — it is the last kernel call's return address, not the
  current PC), and makes zero progress for 110+ s. The allocator
  body after the Enter contains exactly three unbounded constructs,
  all free-list walks that terminate only on well-formed heap
  metadata: `sub_001F2CC5` at 0x001F2EE5–0x001F2F12 and at
  0x001F303D–0x001F3056, and `sub_001F1E0F` at 0x001F1EBD–0x001F1EC7
  (called from the allocator at 0x001F327E), plus a zero-size-sensitive
  loop in `sub_001F1E0F` at 0x001F1E47 (subtracts block size `bx`
  from the remaining count; a zero-sized block header means no
  progress, forever). Heap-grow is excluded: growing the heap goes
  through `sub_001F2470` → `NtAllocateVirtualMemory` thunk
  0x002FE718, an icall — icall_count frozen proves it was never
  reached. `sub_001F342D` is the Leave helper (checks `[ebp-0x1a]`),
  `sub_002C090C`/`sub_002C0947` are SEH prolog/epilog (finite, no
  loops). A walk spins forever only if the free list is cyclic (or a
  block header's size word is 0) — **the heap free list is
  cyclic/corrupt**. This is consistent with the round-6 SIGBUS
  wild-write evidence (a guest write through a host pointer) — the
  guest itself corrupts its heap, most likely via a bad pointer
  computed in D3D-init code, and then the allocator spins on the
  corrupted list.
- (b) **A page-fault / MMIO trap loop. Ruled out.** A faulting access
  would either be handled (the MMIO handler declines non-MMIO faults
  to the crash reporter — no crash marker) or recur visibly; the
  allocator's post-Enter code touches only heap metadata in mapped
  guest RAM, and the 16 KB host-page rounding is in the commit path
  (heap-grow), which (a) excludes.
- (c) **Spinning on a guest spinlock / interlocked operation inside
  the allocator. Ruled out as the location.** The allocator's locked
  region makes no interlocked/spinlock calls — it walks the lists
  under the CS it already holds. A corrupted pointer in a lock-free
  list would be the same cyclic-list failure as (a), not a separate
  mechanism.
- (d) **CPU-lock inversion: the owner waiting for the CPU it holds.
  Ruled out.** `xbox_GuestCpuAcquire()` is a no-op if `t_held`
  (re-entrant safe); the owner never blocks acquiring a lock it
  holds. cpu_owner=1003 is the *consequence* of the spin (the
  spinning thread never reaches a kernel call, so it never hands the
  CPU over), not the cause.

Two structural facts make this failure mode possible at all, and both
are independent of which loop it is:

1. **Generated code contains ZERO back-edge yields.** `grep -c
   "preempt" recomp_*.c` is 0 in all 22 gen files. The lifter flag
   `--back-edge-yield` exists (`tools/recomp/__main__.py:280`, "Off
   by default") and emits `RECOMP_BACK_EDGE(va)` at loop back edges
   (`translator.py:459`), but the MOH generated code was lifted
   without it. So `xbox_GuestCpuPreempt` is dead code for this title
   — a pure-guest spin can NEVER hand the CPU over (the
   `kernel_guest_cpu.c` header comment explicitly warns this exact
   deadlock exists without back-edge yield). Regenerating with the
   flag needs the XBE + lifter run (private-repo/CI flow) and would
   NOT fix the cyclic list anyway (the main thread would spin
   forever, just yielding) — it only changes the failure mode.
   Open item, not this round's fix.
2. **`RtlRaiseException` (ordinal 302) logs and continues** ("no real
   SEH dispatch yet") — any SEH-raised heap-corruption exception is
   swallowed and the allocator keeps running on a corrupt heap. And
   it logged to stderr only, invisible in the shared
   `moh-runtime.log`. Fixed this round (see below).

Corruption-source checks done this round, all ruled out with code
evidence: the shadow table is exact (keyed by guest CS pointer,
linear probe with key comparison under the exclusive table lock — no
duplicate-slot hole); `InitializeCriticalSection` creates
`PTHREAD_MUTEX_RECURSIVE` on all creation paths and the shadow's
mutex is created serialized inside `xbox_cs_shadow`, so the lazy-init
`memset` race is unreachable for shadows; `NtAllocateVirtualMemory`/
`VirtualAlloc` look correct (`MAP_FIXED_NOREPLACE`, returns NULL if
the address is taken); `xbox_HeapAlloc` is a host-side bump allocator
over a SEPARATE host heap region (`XBOX_HEAP_BASE..XBOX_HEAP_TOP`,
own `g_heap_lock`) — host bridges never touch the guest CRT heap's
free lists; direct callers of `sub_001F2CC5` pass flags 0 or 8 (malloc
wrapper `sub_001F0167` passes `(size>>3)&8`; `sub_002BED7C` passes 0;
`sub_002C6C51` passes 8), so the `test cl,1` no-lock path is not
taken (no `RtlAllocateHeap`/`RtlFreeHeap`/`HEAP_NO_SERIALIZE`
bridges exist in the kernel C code — the game's heap calls go through
the CRT directly); the guest-CPU lock serializes guest code except
across kernel calls, and the allocator body makes kernel calls only
via heap-grow, where the waiter blocks on the CS correctly.
Remaining corruption vector: guest wild writes (proven to happen by
the round-6 SIGBUS: `sub_00151FD0` writing `MEM32(0x7665445C)`,
called from D3D-init `sub_00013840` among others).

### RE-ENTRY: what this log can and cannot tell

- **Cannot tell whether the `[CS] RE-ENTRY` line ever fired.** The
  visible excerpt starts at t=+91 s; any RE-ENTRY line would be in
  the omitted first 91 s. Do not read its absence as "did not fire".
- **What it does prove:** for the frozen call itself (the malloc Enter
  at 0x001F2D1A, depth 1, owner_site == blocked_caller), the fast
  path did NOT fire — that call is a first-level Enter, and the
  thread is stuck AFTER it, not re-entering it. The fast path is
  therefore irrelevant to this freeze, whichever way the omitted
  part went.
- **What the next log must carry instead:** the full log (or at least
  the early lines), so a RE-ENTRY line — if it fires on some other
  lock — is visible. The heartbeat throttle below makes the full log
  fit.

### Fixes in this round

1. **Hardened the round-6 re-entry fast-path** (`kernel_rtl.c`).
   The bypass trusted the slot record alone — TryEnter failing while
   the record says "me" does not prove this thread holds the mutex
   (a stale record + mutex held by another thread would grant entry
   without the mutex → two threads in the allocator body → heap
   corruption, i.e. the 16:20 failure mode). The bypass now requires
   the mutex itself to agree: `cs->OwningThread ==
   (void*)(uintptr_t)GetCurrentThreadId()` (win32_compat writes
   `OwningThread` on successful take, clears it at depth-0 Leave);
   otherwise fall through to the normal blocking Enter. Refused
   bypasses are logged (first 8, stderr + `moh-runtime.log`) as
   `[CS] RE-ENTRY refused …`. Honest scope: a soundness fix for a
   proven-unsound assumption, NOT a proven root cause of the 16:20
   instance (that call is a first-level Enter). Restorable with
   `RECOMP_CS_REENTRY=0`.
2. **PC sampler — the one diagnostic that would have settled this
   log** (`native_entry.cpp`). SIGUSR1 handler (async-signal-safe:
   stores only PC/SP from `ucontext_t` into atomics, no libc calls),
   `pthread_t` captured in `initializeXboxRuntimeLocked()` before
   `entry()`, heartbeat sends `pthread_kill` when frozen (≥3 frozen
   samples, at most once per 10 s), resolves the sampled PC via
   `dladdr()` in the heartbeat thread and prints a dedicated
   `[SAMPLE]` line (function + offset + `.so` base + file offset;
   the parent resolves with addr2line against the local `.so`).
   Gated by `RECOMP_PC_SAMPLE` (default 1, 0 disables). This names
   the exact guest function the main thread spins in — the EBP-chain
   `stack_ret` can only name the malloc call chain, never the loop.
3. **Read-only heap free-list auditor** (`native_entry.cpp`,
   heartbeat-triggered when frozen). Walks the guest CRT heap's 128
   small-bin free lists from the host with a step bound (Floyd cycle
   detection, range checks, blink consistency, zero-sized block
   headers). Heap base = `blocked_cs - 0x580` (CS at heap+0x580; bins
   at heap+0x180, 128×8 bytes; bitmap at heap+0x160). Runs at frozen
   10 s and 20 s; a cycle reported identically twice is logged as
   `[HEAP] cycle CONFIRMED`. Read-only and safe (the spinning thread
   only reads the lists; workers are in kernel waits). Directly tests
   the cyclic-list hypothesis.
4. **Heartbeat rate-limit while frozen** (`native_entry.cpp`). Full
   heartbeat every 10 s instead of every 2 s (print when
   `frozenSamples==0 || <=3 || %5==0`); `[DEADLOCK?]` unchanged.
   Sampler/audit lines are always printed (independent of the
   throttle). This is what makes the next shared log fit the early
   lines in 48 KiB — the truncation that hid the RE-ENTRY evidence
   this round.
5. **`RtlRaiseException` visibility** (`kernel_bridge.c`): also log
   raises to `moh-runtime.log` via `moh_android_log` (first 10, same
   cap) so swallowed SEH exceptions are visible in the shared log.
6. **Host test**: `tests/cs_reentry/test_main.c` Case 5 (replica with
   an `owning` field mirroring win32_compat's `OwningThread`):
   stale owner record + mutex held by another thread → the hardened
   decision must BLOCK (timed lock times out); bypass only when
   `OwningThread==me`. Suite now 20/20 PASS (12 existing + 8 new).

### What the next device run should show

In order, after INICIAR JOGO (send the FULL log this time — the
heartbeat throttle now keeps it small enough — or at least the lines
from t=0 to the first freeze):

1. `[SAMPLE] render thread host PC=0x… <guest function>+0x…` — the
   exact function the main thread spins in. If it names a free-list
   walk inside `sub_001F2CC5`/`sub_001F1E0F`, the cyclic-list
   diagnosis is confirmed at the instruction level.
2. `[HEAP] bin N CYCLIC free list … CONFIRMED (2 samples)` — the
   heap list is cyclic; or `[HEAP] free lists OK: 128 bins walked,
   …` — which rules the cyclic list OUT and forces a re-think of
   the spin location (the `[SAMPLE]` line then decides).
3. `[EXCEPTION] RtlRaiseException: …` — whether a heap-corruption
   exception was raised (and swallowed) before the freeze.
4. `[CS] RE-ENTRY refused …` — if it appears, the round-6 bypass
   would have granted a lock the thread did not hold; its absence
   is also informative.
5. `icall_count` advancing past 3649, `D3D/NV2A synchronization
   installed`, `game_frames > 0` — the boot proceeding past the
   allocator stall (not expected from this round's fixes alone:
   they diagnose and harden; the cyclic list itself is guest heap
   corruption whose writer is still to be found — the `[SAMPLE]` +
   `[HEAP]` pair is what the next round works from).

## Round 8 — bin 26 is corrupt, but the spin is not in a bin walk; the PC sampler never delivered (2026-12-06, 16:57 log)

Device log: session 16:57, APK from PR #2 run #267, head `fcb7d5f3`
(round 7). It arrived **complete** via the new ZIP share (20,071 bytes,
154 lines, no truncation) — the ZIP feature is proven on device. The
round-7 diagnostics fired, and the verdict is in: the heap IS corrupt,
but not in the way round 7 predicted, and the sampler that was supposed
to name the spin location never delivered a single sample.

### What bin 26 / node 0x0003118D is

- **Bin 26 holds 416-byte free blocks** (bin = size>>4; heads at
  heap+0x180, 8 bytes each: flink at node+0, blink at node+4, size-word
  header at node-8; heap lock at heap+0x580, heap base here
  0x00F81090 = blocked_cs 0x00F81610 − 0x580). The auditor reads the
  right structure — verified against the allocator disassembly
  (`sub_001F2CC5` in `recompilation/disasm/asm/text.asm`): bin heads,
  flink/blink offsets and the lock offset all match. The report is
  NOT a misread.
- **`0x0003118D` is a guest code address, not a heap pointer and not a
  size field.** It lies inside `sub_00031170` (0x31170..0x31227), at
  its `push edi` instruction — a mid-function address, not a function
  start and not a return address (the preceding instruction at
  0x3118B is `mov eax, [esi]`, 2 bytes). No instruction references
  0x3118D as an immediate. `sub_00031170` has no direct callers
  (called via vtable/function pointer; a C++ method calling virtual
  functions `[eax+0x64]`, `[eax+0xc]`, `[edx+0x40]`, `[edx+4]`).
- **The allocator can never write that value into a flink slot.**
  Free-list insertion writes head/node addresses; malloc unlink
  propagates neighbour pointers. Every value the allocator stores in
  a flink is a heap pointer. A code address in a flink is therefore
  **corruption written by a wild guest write** (or a misdirected
  unlink write) — the same failure family as round 6's SIGBUS
  (`MEM32(0x7665445C)`, a host address written through a guest
  pointer). It is not plausibly a truncated host pointer either:
  0x0003118D is far below any host mapping and sits exactly inside
  the guest image.
- **The round-7 message hid the key fact.** It printed the bad VALUE
  only ("flink out of range at node 0x0003118D") — the printed
  address IS the value, not the node. The node address itself (which
  heap block holds the corrupted flink, and what its blink/header
  say — a genuine free block with one overwritten word, or foreign
  data) was never in the log. That is what sent this round down the
  wrong path first.

### Correction to round 7: the spin is NOT in a bin walk

- All unbounded loops in `sub_001F2CC5` (malloc) walk **bin 0's
  list** (large blocks): 0x001F2EE5 (find large block), 0x001F303D /
  0x001F3115 / 0x001F324C (insert remainder, sorted), plus the free
  function `sub_001F1E0F` walk at 0x001F1EBD (reached from malloc at
  0x001F327B when the remainder > 0xFF00 units). The auditor
  validates bins 0–25 as well-formed (it returns at the first
  anomaly, bin 26, so bins 27–127 were never checked) — so the
  bin-26 corruption does NOT directly explain the spin. The
  `rep stosd` zero-fill at 0x001F32E5 happens AFTER the Leave
  (0x001F32BF), so the thread is not there (lock still held,
  leaves=620).
- **Strongest spin candidate: `sub_001F19DF`'s region-descriptor
  list walks.** Two NULL-terminated walks over the list headed at
  heap+0x38 (find loop at 0x001F1A02–0x001F1A1A; max-scan loop at
  0x001F1B4F–0x001F1B63), reached via malloc → heap-grow
  (`sub_001F2470`, called at 0x001F2F14 when no free block fits) →
  `sub_001F19DF` (called at 0x001F24B9, BEFORE any
  `NtAllocateVirtualMemory` icall). A cyclic region list spins
  forever with no icalls, holding the heap lock — matching every
  observed symptom (icall_count frozen at 3649, lock held at depth
  1, no kernel calls, pure guest code). The region list was NOT
  audited at all by round 7. `sub_001F19DF` is also called by
  `sub_001F1F25`.
- The guest CPU lock is not the cause (round 7 already established
  this, re-verified): `xbox_GuestCpuAcquire()` is a no-op if TLS
  `t_held`; `xbox_GuestCpuPreempt` (back-edge hand-off) is never
  called by this game's generated code (ZERO back-edge yields in
  the 22 generated files); `cpu_owner=1003, cpu_waiting=4` is a
  consequence of the spin, not the cause.

### Why the PC sampler missed every sample

- The handler IS installed on the render thread before `entry()`
  (`native_entry.cpp`: `sigaction(SIGUSR1)` in
  `initializeXboxRuntimeLocked()`, `g_render_pthread =
  pthread_self()` just before `entry()`; render chain verified:
  `nativeStart` (JNI) → `std::thread(renderLoop, window)` →
  `renderLoop` → `initializeXboxRuntimeLocked()` → `entry()`).
  Only SIGUSR1 uses in the codebase are the sampler install and the
  heartbeat's `pthread_kill`. No other `sigaction` touches SIGUSR1
  (crash handlers: SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE; MMIO
  handler: SIGSEGV/SIGBUS).
- **Most likely cause (unproven from the log): SIGUSR1 blocked in
  the render thread's inherited signal mask.** The thread is created
  (via `std::thread`) from a JVM thread, and ART/JVM threads may
  inherit SIGUSR1 blocked — in which case `pthread_kill` only leaves
  the signal pending forever and the handler never runs. The other
  candidate (thread stuck in an uninterruptible host futex wait) is
  inconsistent with the evidence: the thread spins in pure guest
  code (no kernel calls, icall_count frozen), not in a host wait.
- Either way the round-7 sampler had no fallback and no error
  reporting: a failed `pthread_kill` logged nothing, and a pending
  signal looked identical to a delivered one.

### Fixes applied (branch `android-port-playable`)

1. **PC sampler fixed** (`native_entry.cpp`):
   - SIGUSR1 is now **explicitly unblocked on the render thread**
     before installing the handler, and the install logs
     `[SAMPLE] SIGUSR1 was BLOCKED on the render thread; unblocking
     it` if it was blocked — so the next log says which it was.
   - The render thread's **Linux TID is captured**
     (`syscall(SYS_gettid)`, `g_render_tid`) alongside the
     `pthread_t`.
   - On a missed signal, the heartbeat now falls back to a
     **ptrace GETREGS sample**: `PTRACE_ATTACH` the render TID,
     `waitpid(__WALL)`, `PTRACE_GETREGSET` with `NT_PRSTATUS` into a
     `struct user_regs_struct`, `PTRACE_DETACH` — same process, own
     thread, no PC or ADB needed. (Note: `PTRACE_GETREGS` is not
     defined for aarch64 in Bionic's NDK headers; `GETREGSET` is the
     arm64 way.) Every failure mode logs its errno (`pthread_kill`
     rc, attach/waitpid/GETREGSET), and the `[SAMPLE]` line is tagged
     with the mechanism (`via SIGUSR1` / `via ptrace`), so the next
     log names the spin PC either way.
   - Gated by the existing `RECOMP_PC_SAMPLE` (default 1).
2. **Heap auditors extracted and hardened**
   (`android/app/src/main/cpp/heap_audit.{c,h}`, pure C, no platform
   deps; `native_entry.cpp` keeps only the `heapMem32` reader and a
   thin adapter; `CMakeLists.txt` links `heap_audit.c`):
   - **Bin auditor v2** (`moh_heap_audit_bins`): scans **all 128
     bins** instead of stopping at the first anomaly (the 16:57 log
     never checked bins 27–127); the message now names the **node
     address** holding the bad link AND the bad value AND the node's
     blink/header when readable, plus a count of further corrupt
     bins. Also fixed a real gap the host test exposed: round 7
     checked a node's header only after advancing, so the **first
     node's header in each bin was never validated** — the check now
     runs before advancing.
   - **Region-list auditor** (`moh_heap_audit_slist`): Floyd cycle
     detection + range/alignment checks on the NULL-terminated list
     headed at heap+0x38 — the list `sub_001F19DF` walks. A cycle
     reports `[REGION] CYCLIC list ... -- the guest spins here
     forever`.
   - **Both audits now run on EVERY heartbeat beat** (not only while
     frozen), with 2-sample change detection: a result is logged
     only when the same string repeats on two consecutive beats (a
     transient mid-unlink read never logs), and the logged line
     carries `(first seen t=+X.XXXs)` — bracketing the writer to the
     window between the last clean beat and that beat. This is what
     will name the corruption writer in the next log: the first-seen
     time plus the node address/blink/header say which allocation
     the wild write landed on.
3. **Host test**: new `source/xboxrecomp-0.16.0/tests/heap_audit/`
   (standalone CMakeLists, links the real `heap_audit.c`): 11 cases,
   **33/33 checks PASS** — clean heap, the bin-26 regression
   verbatim (bad flink 0x0003118D, node address + blink + header in
   the message), all-bins scanning (corrupt 26 AND 100), cyclic bin
   list, zero-size header, blink inconsistency, region list
   well-formed / cyclic / out-of-range, unreadable head slot, bin 0
   well-formed.
4. **No behaviour change to the allocator, the CS layer, or the
   guest.** The round-6 re-entry fast-path is untouched (it did not
   fire in the 16:57 log: no `[CS] RE-ENTRY` / `RE-ENTRY refused`
   lines — consistent with a first-level Enter at depth 1), the wait
   cap and CS guard are untouched, Windows untouched, no XBE/assets/
   generated code committed.

### What the next device run should show

In order, after INICIAR JOGO (send the log via the ZIP button — it
delivered the full 20 KB log last time):

1. `[SAMPLE] render thread host PC=0x… <guest function>+0x… via
   SIGUSR1` (or `via ptrace`) — the exact function the main thread
   spins in. If it names `sub_001F19DF` (region-list walk), the
   region-list diagnosis is confirmed at instruction level; if it
   names a bin-0 walk in `sub_001F2CC5`/`sub_001F1E0F`, the spin is
   in the bins after all. If the line says `SIGUSR1 was BLOCKED`,
   the mask hypothesis is confirmed as the sampler failure cause.
2. `[REGION] CYCLIC list … -- the guest spins here forever` (or
   `[REGION] list OK: N nodes, NULL-terminated`) — the decisive
   verdict on the prime suspect. A `[HEAP]` line with
   `(first seen t=+X.XXXs)` and a node address brackets the bin-26
   writer's time and target.
3. `[HEAP] bin 26 flink 0x0003118D out of range at node 0x… (node
   blink 0x… header 0x…)` — with the node address this time: if
   blink/header look like a genuine free block, the corruption is
   one overwritten word in a real block; if they look like foreign
   data, the "node" itself is not a free block and the auditor's
   walk entered foreign memory earlier.
4. `icall_count` advancing past 3649, `D3D/NV2A synchronization
   installed`, `game_frames > 0` — the boot proceeding past the
   allocator stall. **Not expected from this round alone**: it
   diagnoses the spin location and brackets the writer; the cyclic
   region list (if confirmed) is guest heap corruption whose writer
   still needs to be found — the `[SAMPLE]` + `[REGION]` + first-seen
   time is what the next round works from.

## Backport experiment — rePOP's "anywhere" first-fit: is the heap corruption placement-dependent? (2026-12-06)

### Why this experiment

After round 8, the user chose to revisit the Vulkan/rePOP pivot
rather than continue log-rounds. A second pivot study audited the
host writes into guest memory and rePOP's heap path and concluded
the writer is guest-side (~80%): the CRT heap is created and
written by guest code, the host never writes free-list links, and
the corrupt value `0x0003118D` is a guest `.text` address no host
writer can produce — so a full pivot would most likely reproduce
the same freeze with fewer diagnostics. But the study found one
real difference in rePOP's heap path that could matter: **where
the heap sits**.

Our 0.16.0 `guest_vmem_allocate` refuses a `base == 0` request
(`*base < s_mirror_lo` → not handled), so the bridge falls through
to the bump allocator in low RAM and the CRT heap lands at
`0x00F81090`. rePOP 0.13.1 treats `base == 0` + pure `MEM_RESERVE`
as "anywhere" and places it first-fit, 64 KiB aligned, in the
extended-VMA range above the RAM mirrors (`[s_lo, s_top)`, up to
`0x7FFE0000`). If the corruption depends on the heap's neighbours
(an overrun from an adjacent block, an aliasing mirror address),
moving the heap fixes it; if the writer is a guest wild pointer,
the corruption follows the heap. This backport tests exactly that
in one device test, for ~30 lines, instead of a 3–6 week pivot.

### What was backported (branch `android-port-playable`)

`source/xboxrecomp-0.16.0/src/kernel/guest_vmem.c` only:

- `guest_vmem_allocate` gains the `anywhere` branch, ported
  verbatim from rePOP 0.13.1 (`port/third_party/xboxrecomp/src/
  kernel/guest_vmem.c`, `guest_vmem_allocate`): round the size up
  to 4 KiB, scan 64 KiB-aligned candidates from `s_lo` upward for
  the first free run, allocate it with the existing
  `allocate_locked` (which refuses mirror addresses and hands
  `MEM_COMMIT` to `extvma_commit`).
- Switch `RECOMP_VMEM_ANYWHERE` (default **1** for this experiment
  build; `=0` restores the pre-experiment behaviour — bump heap in
  low RAM). Read with the usual cached-`getenv` pattern.
- Observability: a successful placement logs
  `[VMEM] anywhere-reserve: base=0x… size=0x… (RECOMP_VMEM_ANYWHERE)`.
  The `[HEAP]` auditor already prints the heap base
  (`blocked_cs - 0x580`), so the moved heap shows there too.
- One deliberate deviation from rePOP: if **no** free range fits
  above the mirrors, this returns "not handled" and the caller
  falls back to the bump heap (today's behaviour) instead of
  failing the reservation with `STATUS_NO_MEMORY` — a hard fail at
  heap creation would kill boot before the experiment starts.
  The fallback logs `[VMEM] anywhere-reserve: no free range …;
  falling back to the bump heap`, and a heap still at `0x00F81090`
  proves placement was impossible on this device.
- Untouched on purpose: the 16 KiB host-page commit widening in
  `extvma_commit()` (rePOP 0.13.1 lacks it — losing it would
  regress 16 KiB-page phones), the CS layer, the wait cap, the
  round-8 auditors and PC sampler, the renderer, Windows, no
  XBE/assets/generated code.

### The two outcomes, and what each proves

After INICIAR JOGO (send the log via the ZIP button):

1. `[VMEM] anywhere-reserve: base=0x74… size=0x…` — the heap
   moved above the mirrors. Then either:
   - **Freeze gone**: `icall_count` advances past 3649,
     `D3D/NV2A synchronization installed`, `game_frames > 0` —
     **placement was the cause**. Keep the backport (and the
     switch stays on); no pivot needed at all. Next milestone is
     the menu, then the Vulkan backend decision.
   - **Same freeze, `[HEAP] bin 26` with the same bad flink
     `0x0003118D` at the new heap base** — the corruption followed
     the heap. **Placement exonerated; the writer is guest code;
     the pivot is ruled out on evidence.** The next round works
     from round 8's `[SAMPLE]`/`[REGION]`/first-seen evidence to
     name and fix the writer at the guest level.
2. `[VMEM] anywhere-reserve: no free range … falling back` and the
   heap still at `0x00F81090` — placement was impossible on this
   device (the host did not reserve the full range above the
   mirrors). The experiment is inconclusive on placement; the
   fallback behaviour is exactly the pre-experiment one, so the
   log is still the round-8 log — work from `[SAMPLE]`/`[REGION]`.

## Round 9 — REGRESSION: SIGABRT on INICIAR JOGO instead of the hang (2026-12-06, 17:40 log)

### What happened

Cleilton installed the latest APK and tapped INICIAR JOGO twice. Both
times the app **crashed immediately** instead of hanging: two Android
exit records, both `reason=2 status=6` (SIGABRT), pids 18493 and 18200.
Deterministic, at the same early point. The ZIP log (session 17:40:56)
shows init passing, `entry()` at +9.791 s, the round-8
`[SAMPLE] SIGUSR1 was BLOCKED on the render thread; unblocking it`
line, then `PsCreateSystemThreadEx #1`, then immediately:

```
FATAL NATIVE SIGNAL: 6 fault_addr=0x2B240000483D fault_guest_va=0x2AAED29DE83D
si_code=-1 pc=0x798B4B420C sp=0x76DF575A10 lr=0x798B4B41E8
x0=0x0 x1=0x4862 x2=0x6 x3=0x76DF575A10 x4=x5=x6=0x6B6B60621F6A626E
x7=0x7F7F7F7F7F7F7F7F x8=0xF0 ... x19=0x483D x20=0x4862 ...
guest_x86{eax=0x0 ecx=0x0 edx=0x0 ebx=0x0 esi=0x0 edi=0x0 esp=0x0
icall_count=0x7D icall=0xFE000038 ...}
```

No `[VMEM]`, no `[WAIT]`, no heartbeat, no `[HEAP]`/`[REGION]`/`[SAMPLE]`
PC line, no `[CS] RE-ENTRY` — the crash happens ~125 icalls into
`entry()`, before any of those. Which APK this is is **not established
from the log**: the `[SAMPLE]` line proves round-8 code (head `8f5fd6cc`,
run #269) is in the build, and the backport build (head `31d97ee1`, run
#271) contains the same round-8 code; no `[VMEM]` line appeared before
the crash (and it goes to stderr, not `moh-runtime.log`), so the log
cannot distinguish #269 from #271. Do not assume either.

### The title called HalReturnToFirmware(2) — a reboot request

The icall ring (newest first) decodes to kernel calls, the newest being
`0xFE000038` = `HalReturnToFirmware` (ordinal 49, thunk slot 14). The
callers, from `recompilation/disasm/xrefs.json`:

- `sub_001F0593` (call at `0x001F06FB`, called by `sub_001ED307` and
  `sub_001F0714`) and `sub_001ED48E` (call at `0x001ED4C4`, called by
  `sub_001F0593`): both parse a drive-letter path (`D:\`, `T:\$U\`,
  `Y:\`), call the open wrapper `sub_001ED349`, and **on SUCCESS call
  `HalReturnToFirmware(2)`**; on failure they return
  `RtlNtStatusToDosError`. Routine 2 is the "quick reboot" — on real
  hardware this loads another image (a title update / new XBE).
- `sub_001F0EDE` (call at `0x001F0F3C`, called by `sub_001EF021` — the
  main-thread routine — and by `sub_001EF095` — the entry point itself)
  is the same pattern.

So the game, ~125 icalls into `entry()`, tried to open a file and the
open **succeeded**, so it asked for a reboot. Our bridge
(`bridge_HalReturnToFirmware`, `kernel_bridge.c`) treats routine 2 as
"title is exiting" and calls `ExitProcess(0)`. The ring also shows a
`RtlNtStatusToDosError` (a *different* open failed) and
`MmAllocateContiguousMemory` + `MmPersistContiguousMemory` just before
the reboot call — consistent with the game preparing launch data, then
rebooting.

**This is new behaviour.** In rounds 5–8 the same early code ran and
the game continued to D3D init (3649 icalls, then the malloc freeze).
Now the open succeeds and the game reboots instead. The only
guest-visible changes since run #267 are round 8 (sampler/auditor only
— no guest-visible behaviour change) and the backport
(`guest_vmem_allocate` anywhere branch — changes allocation
addresses). So **if** the APK is #271, the backport is the only change
that could have flipped that early file-open outcome; **if** the APK
is #269, the flip is unexplained by our changes (nondeterminism in
the file bridge, or game-dir state). Which file it opened, and why
the outcome flipped, is an open question for the next round — the
bridge should log the path on this path (see "What the next log must
show").

### The abort: a host thread, via a normal abort()

Decoding the crash report (not guesswork):

- Signal 6 = SIGABRT. `si_code=-1` = `SI_TKILL` (sent via a
  thread-directed kill). `x8=0xF0` (240) is `__NR_rt_tgsigqueueinfo`
  on aarch64; `x1=0x4862` (18530) is the target tid, `x2=6` the
  signal, `x3` a stack address (the `siginfo_t*` argument), `x0=0`
  is the syscall's return value (success) — the registers at the
  syscall, not at an arbitrary PC. `pc` is in libc (not
  `libmoh_android.so`); `lr` is 0x24 below it, inside the caller.
  This is a **normal `abort()` / `raise(SIGABRT)` call**, not a fault.
- `fault_addr=0x2B240000483D` is meaningless for SIGABRT (`si_addr`
  is garbage for kill-type signals; its low 32 bits are the pid
  0x483D = 18493).
- **The aborting thread never ran guest code**: `guest_x86` is all
  zero, and the handler reads `g_eax` etc. as `__thread` (RECOMP_TLS)
  of the *signalled* thread — a thread that ran guest code would show
  `esp=0x00F7Fxxx` at least. The round-6 SIGBUS proved the TLS read
  works (it printed coherent non-zero regs); a local test confirmed
  the handler reads the correct TLS value during a `~std::thread`
  abort on the render thread. So the observed abort is on a **host
  thread**, not the render thread.
- The heartbeat thread is excluded (first tick is +2 s after
  `entry()`; the crash is earlier — no heartbeat line exists). The
  APU doorbell thread is blocked on its wait (no DirectSound yet at
  icall 125). Remaining candidates: the AAudio callback thread, the
  NV2A ack thread, the UI thread — or any host thread tripping a
  scudo host-heap-corruption abort (the wild-write family of round 6
  / bin 26; the ring shows `NtDeviceIoControlFile` x2 just before the
  crash, and an IOCTL copying into a bad guest buffer is a concrete
  way a wild write lands in host memory). **Not proven from this
  log** — the report carried no tid and no host backtrace, so the
  thread stayed unidentified. Round 9 adds both (below).

### The proven latent abort in the exit path: exit() vs _exit()

`bridge_HalReturnToFirmware` → `ExitProcess(0)` →
`win32_compat.c:1418`: `VOID ExitProcess(UINT exitCode) {
exit((int)exitCode); }`. That is semantically wrong: on Windows
`ExitProcess()` does **not** run atexit handlers or C++ static
destructors; `exit()` does both. Our Android `.so` owns a joinable
global `std::thread g_thread` (the render thread,
`native_entry.cpp:97`), whose destructor calls `std::terminate()` →
`abort()` when the process exits from that very thread. **Proven
locally** with a minimal program (joinable global `std::thread` +
`exit(0)` from the thread): `terminate called without an active
exception` → `Aborted`, exit code 134 — exactly this crash's
signature (SIGABRT, status 6). A second test with a `__thread`
variable proved the handler reads TLS correctly during that abort,
so the all-zero TLS in the device log means the observed abort is a
*different* host thread that aborted first — but the `~g_thread`
abort would fire right after it, so the exit path as written could
never succeed. The watchdog already uses `_exit` for the same
reason; `ExitProcess` was the outlier.

### Fixes (round 9)

1. **POSIX `ExitProcess` now uses `_exit()`** (`win32_compat.c`),
   with `fflush(NULL)` first so the exit line is not lost. This
   matches Windows semantics and removes the proven `~g_thread`
   terminate-abort. POSIX-only file (`#if !defined(_WIN32)`);
   Windows untouched.
2. **Backport gated OFF by default** (`guest_vmem.c`:
   `vmem_anywhere_enabled()` now defaults to 0 when
   `RECOMP_VMEM_ANYWHERE` is unset; `=1` still runs the experiment).
   The abort itself is a host thread in the `HalReturnToFirmware`
   exit path, not a VMEM failure — but the same test showed the
   game newly rebooting instead of continuing to D3D init, and the
   backport is the only guest-visible change that could have
   flipped that early file-open outcome. Off by default until the
   crash is cleared, so the next test isolates the variable; the
   experiment is preserved, not deleted.
3. **Crash report now names the aborting thread**: the fatal-signal
   handler prints `abort_tid=0x…` (`syscall(SYS_gettid)`,
   async-signal-safe) and `host_bt=0x…,0x…` (up to 12 frames via
   `backtrace()`, best-effort — the handler already does file I/O).
   Addresses resolve offline against `libmoh_android.so` / libc
   using the dispatcher line's module base; subtract 1 from each
   return address before `addr2line`, as usual.
4. No CS/heap code touched; no renderer change; no XBE/assets/
   generated code; no force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-9 CI run, INICIAR JOGO, share via ZIP:

1. **The crash is gone**: either the game proceeds past 125 icalls
   (heartbeat lines, `icall_count` advancing, eventually the round-8
   freeze at 3649 icalls with `[HEAP]`/`[REGION]`/`[SAMPLE]` — i.e.
   back to the debuggable hanging state), **or** a clean exit with
   status 0 (the title asked for a reboot; the process exits 0
   instead of aborting — Android exit info `status=0`). If it still
   aborts, the report now carries `abort_tid=` and `host_bt=` — that
   pair names the thread and the aborting function, which is the
   whole next diagnosis.
2. **If the hang returns** (backport off by default): the heap is
   back at `0x00F81090` and the round-8 evidence applies unchanged.
   The backport experiment is then re-run cleanly with
   `RECOMP_VMEM_ANYWHERE=1` (a build-time default change, or the
   switch if exposed) — see the backport section for the two
   outcomes.
3. **If the reboot recurs** (game calls `HalReturnToFirmware(2)`
   again with the backport off): the file-open flip is independent
   of the backport and needs its own round — the bridge must log
   which file `sub_001ED349` opened successfully on this path.

## Round 10 — the crash is gone; the sampler works; the heap is 22+ bins of zeroed headers (2026-12-06, 18:19 log)

### What happened

Cleilton tested the round-9 APK (run #275, head `8094ae08`) after
re-importing the game directory (the first import in the session
reported `default.xbe not found`, XBE bytes=0; he re-imported, the
app copied the game directory to `files/game`, then INICIAR JOGO at
18:20:23). **No crash this run**: no crash marker, no exit records,
no `FATAL` line. `entry()` at +71.929 s, all 5 workers spawn, wait
caps fire, `KeSetEvent: startup event 0x00F7FBFC signalled`, and the
game reaches the **same freeze**: `icall_count=3649`,
`last_icall=0xFE000004`, `blocked_caller=0x001F2D1A`,
`blocked_cs=0x00F81610`, `holder_tid=1003 depth=1`,
`cs_enters=621/cs_leaves=620`, `esp=0x00F7F554`, `game_frames=0`,
`render_frames=3061`, heartbeat frozen from t=+73.929 s to +144.636 s.

Two consequences, stated plainly:

1. **The round-9 `_exit` fix is NOT proven.** The game did not take
   the `HalReturnToFirmware` path at 125 icalls this time, so the exit
   path was never exercised. The fix is plausible (the latent
   `~std::thread` abort was reproduced locally) but unexercised on
   device. It stays in place; proof waits for a run where the game
   reboots again.
2. **The reboot-path nondeterminism is still unexplained.** 17:40:
   reboot at 125 icalls. 18:19: full progress to 3649 icalls. The
   one deliberate difference is the game-directory state (fresh copy
   in 18:19 vs the previously-imported directory in 17:40). What
   flipped the early file-open outcome is still unknown — this round
   adds the logging that will name the file (below).

**Correction to round 9:** `sub_001ED349` is NOT the open wrapper.
Its two icalls are thunk slots 9/10 = `MmPersistContiguousMemory`
(ord 178) and `MmAllocateContiguousMemory` (ord 165), followed by
string work (`sub_001F0879` calls); it opens no file. The file open
on the reboot path is an `NtOpenFile` (thunk slot 5, `0x002FE5D4`)
somewhere in the CRT init code — and `NtOpenFile` successes print
nothing anywhere by default (not even stderr), which is exactly why
round 9 could not name the file. The mirror below covers all three
open entry points (`NtCreateFile` / `NtOpenFile` / `IoCreateFile`).

### The PC sampler WORKS now (SIGUSR1 delivered)

The round-8 fix is proven: samples arrive `via SIGUSR1` at every
frozen beat. But the PC alone does **not** name the spinning
function:

```
[SAMPLE] render thread host PC=0x798B4C6864 ... pthread_getspecific+0x30 (libc)
[SAMPLE] render thread host PC=0x764305C034 ... (no symbol; resolve with addr2line)
[SAMPLE] render thread host PC=0x764302AEBC ... __emutls_get_address+0x134
[SAMPLE] render thread host PC=0x764302AED0 ... __emutls_get_address+0x148
[SAMPLE] render thread host PC=0x764302AECC ... __emutls_get_address+0x144
[SAMPLE] render thread host PC=0x764302ADA4 ... __emutls_get_address+0x1C
```

Four of six samples land inside `__emutls_get_address` at four
different offsets (+0x1C, +0x134, +0x144, +0x148) — the thread is
actively executing through the TLS accessor on every iteration, not
stuck at one instruction. That is expected once understood: in the
recompiled code the x86 registers themselves are TLS variables, so
every guest instruction that touches a register calls
`__emutls_get_address` (340 call sites in `sub_001F2CC5` alone, and
the function has 10 backward-branch loops, all containing TLS
calls). The PC says "some guest code touching TLS" and nothing more.
The `0x764305C034` sample resolves locally to
`__cxxabiv1::scan_eh_tab` — treat with caution: it is ~0x100–0x300
bytes past the `__emutls_get_address` samples in the same
compiler-rt/libcxxabi region, and the local `.so` is not
byte-identical to the CI `.so`; it may be a mis-resolution of a
neighbouring helper, or genuine unwinding. The LR capture below
settles it.

### The spin mechanism is PROVEN from the generated code

`sub_001F2CC5`'s bin walk, from `recomp_0014.c` (`loc_001F2EE5`):

```c
loc_001F2EE5: ecx = MEM32(edx);              /* flink of node edx */
loc_001F2EE7: if (edx == ecx) goto loc_001F2F14;  /* back to head: done */
loc_001F2EEE: eax = ecx - 8;
              esi = ZX16(MEM16(eax));        /* header size of node ecx */
              if (esi < MEM32(ebp-40)) goto loc_001F2F10; /* too small */
loc_001F2EFC: /* unlink path: progress */
              goto loc_001F2F3A;
loc_001F2F10: ecx = MEM32(ecx);              /* flink of ecx */
              goto loc_001F2EE7;             /* WITHOUT advancing edx */
```

`MEM32(ebp-40)` is the requested size in 16-byte units (set at
function entry: `edi = (size+0x1F) & ~0xF`, `MEM32(ebp-40) =
edi >> 4`), so any real allocation has threshold >= 1. A **zero
header always takes the small-block path**, and the small-block path
advances only `ecx` (the flink), never `edx` (the start node). So a
flink cycle whose nodes all have zero headers spins forever at
`2EE5 -> 2EE7 -> 2EEE -> 2F10 -> 2EE7`: no icall, no progress, pure
guest code, `__emutls_get_address` on every iteration (register
accesses) — exactly the frozen heartbeat and exactly the sampler
evidence. The entry path is confirmed too: `PUSH32(esp,
MEM32(esi + 0x580))` at `loc_001F2D0E` is the heap-lock Enter whose
return address is `0x001F2D1A` (the frozen `blocked_caller`), and
`eax = esi + edi*8 + 0x180` confirms the bin heads are at
`heap+0x180` and the lock at `heap+0x580` — the auditor's layout was
verified against the disassembly, not assumed.

### [REGION] EXONERATES round 8's prime suspect

```
[REGION] list empty: OK (head slot 0x00F810C8) (first seen t=+73.929s)
```

The region-descriptor list headed at `heap+0x38` is **empty**, not
cyclic. `sub_001F19DF` did not spin; the round-8 "prime suspect" is
wrong and is corrected here. The spin is back in the allocator
itself, in the `loc_001F2EE5` loop above.

### The heap is far more corrupt than one bad flink

```
[HEAP] bin 26 zero-size block header at node 0x00F811C0 value 0x00000000
(node blink 0x00F811A0 header 0x00000000) (heap 0x00F81090)
(+21 more corrupt bins: 38,48,69,110) (first seen t=+73.929s)
```

22+ bins corrupt, all with **zero-size headers at their first
node** — not one wild write. Two facts sharpen it:

- The bin-26 node (`0x00F811C0` = `heap+0x130`, blink `heap+0x110`)
  sits **inside the heap header**, before the bin heads at
  `heap+0x180`. A genuine free block cannot overlap the header, so
  the bin-26 list is definitively corrupt — but the log is missing
  the one word that decides the spin shape: the node's **flink**
  (self-linked? a 2-cycle? pointing at another header address?).
  The round-8 auditor printed blink and header but not flink.
- The corruption was already present at the first heartbeat beat
  (first seen t=+73.929 s, 2 s after `entry()`), so it happened
  during init or the heap was never initialized — the audits only
  run once the block names the heap, so nothing brackets WHEN it
  appeared more tightly than "during entry".

**The zeroing writer is NOT proven from this log.** Three live
hypotheses, and what discriminates them:

1. **Heap never initialized**: `RtlCreateHeap` (guest CRT code)
   reserves the segment through `NtAllocateVirtualMemory` (bridged;
   the bump allocator hands out zeroed memory) and then initializes
   the heap struct. If init never ran or failed, the FreeLists would
   be zero — but the heads contain pointers, not zeros, so a
   never-initialized heap does not fit the observed values unless
   something else wrote the heads afterwards.
2. **Zeroed after init**: a later `MEM_DECOMMIT` zeroes committed
   pages (`free_locked` in `guest_vmem.c` memsets decomitted pages),
   or a later bump allocation overlaps the heap segment and zeroes
   it (the reuse path in `heap_alloc_locked` memsets reused freed
   blocks; the clamp path in the `NtAllocateVirtualMemory` bridge can
   hand back a smaller range than the title believes it owns, and
   the title then sub-allocates past the real end — the Half-Life 2
   comment in `kernel_bridge.c` documents exactly this failure).
   Either would leave valid heap fields with zeroed list nodes — but
   a memset would zero the pointers too, and the heads still point
   somewhere.
3. **Wrong heap base**: the auditor reads `blocked_cs - 0x580`. The
   disassembly proves the lock is at `heap+0x580` for the heap
   `malloc` uses, and the blocked CS is that lock — but if the heap
   struct itself were never written at `0x00F81090`, the "22 corrupt
   bins" would be an artifact of reading the wrong bytes.

This round ships the evidence that discriminates them (below)
instead of claiming a writer it cannot prove.

### What changed this round

1. **Caller-capturing sampler** (`native_entry.cpp`):
   `pcSampleHandler` now also stores x30 (LR) and x29 (FP) from the
   signal context (`uc_mcontext.regs[30]` / `regs[29]`); the ptrace
   fallback records `regs.regs[30]` / `regs.regs[29]` the same way.
   The `[SAMPLE]` line now carries `caller LR=0x... <symbol>+0x...
   (file offset 0x...)` plus the raw FP. A `BL` through the PLT does
   not touch LR, so it is the return address into the direct caller
   (`sub_001F2CC5` + offset), which maps through `llvm-addr2line`
   against `libmoh_android.so` to a `recomp_*.c` line and an x86
   `loc_` label — i.e. to the exact loop among the ten in
   `sub_001F2CC5`. If the LR ever resolves inside
   `__emutls_get_address` itself (nested call in the TLS slow path),
   the FP is there to walk the frame chain next round. Gated by the
   existing `RECOMP_PC_SAMPLE`.
2. **File-open mirror** (`kernel_bridge.c`):
   `bridge_create_file_impl` now mirrors its `[FILE]` lines into
   `moh-runtime.log` via `moh_bridge_logf` (new `moh_log_file_open`,
   capped at 64 lines per boot, `RECOMP_LOG_FILE_OPENS=0` disables).
   The stderr text is byte-identical; the mirror covers both the
   failure line and the success line for `NtCreateFile` /
   `NtOpenFile` / `IoCreateFile`. The reboot path fires at ~125
   icalls, well inside the cap. Next time the game reboots, the log
   names the file that opened successfully and the guest caller
   (`from 0x...`).
3. **Heap auditor v3** (`heap_audit.{c,h}` + heartbeat wiring):
   - `moh_heap_audit_flink_cycles`: walks every bin's flink chain
     **ignoring headers** (Floyd), reports the first genuine cycle
     (`[HEAP-CYCLE] bin N flink cycle at node 0x... (len M, head
     0x... not in cycle) -- the allocator spins here forever`).
     A chain returning to its head is well-formed; a chain leaving
     the window is left to the bin auditor.
   - The bin auditor's node dump now prints the node's **flink**
     alongside blink and header.
   - One-time dump on the first beat the heap is known:
     `[HEAP-HEAD]` (the 96 header words at `heap+0x0..0x180`) and
     `[HEAP-BINS]` (all 128 bin-head flinks). That pattern is what
     discriminates "never initialized" (zero words) from "zeroed
     after init" (valid signature, zeroed lists) from "wrong base"
     (garbage throughout).
   - Host tests: 46/46 checks pass (33 existing + 13 new: self-link
     cycle, 2-node cycle with zero headers — the 18:19 shape — clean
     heap, well-formed circular list, flink in the node dump).
4. No CS code touched; no renderer change; no XBE/assets/generated
   code; no force-push; no merge; workflow file untouched. The
   backport stays off by default (heap back at `0x00F81090` in this
   log, confirming the round-9 default took effect); the experiment
   is re-run cleanly later with `RECOMP_VMEM_ANYWHERE=1`.

### What the next log must show

Install the APK from the round-10 CI run, INICIAR JOGO, share via ZIP:

1. **`[SAMPLE] ... caller LR=0x... sub_001F2CC5+0x...`** — the exact
   spinning loop call site (resolve the file offset offline to the
   `recomp_*.c` line / x86 `loc_`). If the LR resolves to
   `__emutls_get_address` itself instead, the FP on the same line is
   the next step.
2. **`[HEAP-CYCLE] bin N flink cycle at node 0x... (len M, ...)`** —
   the cycle the allocator spins on, or `no flink cycle` (which
   would mean the spin is elsewhere despite the zero headers).
3. **`[HEAP-HEAD]` / `[HEAP-BINS]`** (once, first frozen beat) — the
   raw words that say whether the heap was ever initialized.
4. **If the game reboots again** (the 125-icall path): a `[FILE]`
   line naming the file that opened successfully, with its guest
   caller — that settles the round-9 nondeterminism question.
5. `icall_count` past 3649 / `game_frames > 0` — **not expected
   from this round alone**: it diagnoses and delimits (caller,
   cycle, header words); the zeroing writer still has to be named
   from that evidence.

## Round 11 (2026-12-06) — D: files unfound (case), spin named, auditor blind spot

Device log: session 22:23, APK from CI run #279 (round 10). No crash
(previous exit `[REMOVE TASK]` status 0). Freeze is the same family,
7 icalls further: icall_count=3656 (was 3649), cs_enters=625/leaves=624,
esp=0x00F7F554, blocked_caller=0x001F2D1A, blocked_cs=0x00F81610,
holder_tid=1003 depth=1, game_frames=0, render_frames=281. The extra
icalls are the `[FILE]` opens below.

### (a) D: — the game cannot find its own files, and it is a case bug

`[FILE]` (round-10 mirror) shows the title opening its save dirs fine
(`TDATA`, `UDATA\4541005e`, `TitleMeta.xbx`, `TitleImage.xbx`,
`SaveImage.xbx` — all 0x00000000), then failing, repeatedly:

- `t:\$u\contentmeta.xbx` → 0xC000003A PATH_NOT_FOUND (1x)
- `D:\eaglrm.o` → 0xC0000034 FILE_NOT_FOUND (1x)
- `D:\data\game.xml` → PATH_NOT_FOUND — 11x; `D:\data\version.xml` — 11x
- `D:\data\game.cfg` → PATH_NOT_FOUND — 21x
- `D:\DATA\LOADING\START.XSH` → FILE_NOT_FOUND (1x)

PATH_NOT_FOUND vs FILE_NOT_FOUND is the tell (proven in
`kernel_file.c`: `ENOENT` + missing parent → PATH_NOT_FOUND): the
`D:\data` DIRECTORY does not exist in our mapping, while
`D:\DATA\LOADING` DOES exist — in uppercase. D: is the Xbox DVD drive;
on real hardware these files live on the disc. The mapping itself is
right: `kernel_path.c` maps `D:\` → the game dir, and the rule table's
`match_prefix` is already case-insensitive. The failure is the POSIX
`open()` underneath, which is case-sensitive: the disc image carries
`DATA\`, `EAGLRM.O`, `DATA\LOADING\`, the title asks for `data\`,
`eaglrm.o`. The title retries 11–21x, gives up, and proceeds to D3D-init
malloc, where it freezes. This also explains the round-9 reboot
nondeterminism: in the 17:40 run a D:\ open SUCCEEDED (reboot-path
callers `sub_001F0593`/`sub_001ED48E` call `HalReturnToFirmware(2)` on
success); in this run every D:\ open fails. Which file the reboot path
opens, and why its outcome varies between runs, is still open — the
`[FILE]` mirror now covers it (see "next log" below).

Fix (`kernel_path.c`, POSIX only — Win32 is case-insensitive already):
`xbox_case_insensitive_resolve`, called at the end of the POSIX
`xbox_translate_path`, after the trailing-slash strip. Only runs when
the exact path does not exist (`stat` fails): each missing component
is looked up case-insensitively in its parent (`readdir` +
`strcasecmp`) and replaced by the on-disk casing when found. A
component with no case-variant match is left as-is (and the rest of
the path with it), so a genuinely missing file still fails exactly as
before. Switch: `RECOMP_FILE_CASE_INSENSITIVE`, default 1; `=0`
restores the old behaviour. Host test added (`tests/kernel_path`,
new `test_case_insensitive_d_drive`): `D:\data\game.xml` →
`<game>/DATA/game.xml`, `D:\eaglrm.o` → `<game>/EAGLRM.O`, a genuinely
missing leaf keeps its spelling (parent corrected); the binary is
runnable with the switch set to 0 to check the old behaviour.

### (b) The spin is named — and the cycle auditor was blind to it

The caller-capturing sampler worked once cleanly:
`[SAMPLE] ... caller LR=0x00000076469CC8B8 sub_001F2CC5+0x3358
(file offset 0x1F358B8)` — `sub_001F2CC5`, `recomp_0014.c:20639`,
inside `loc_001F311E`, the SECOND bin-0 walk in the CRT allocator
(`loc_001F3109–312C`): head = heap+0x180, walk while `eax != ecx`,
take the block when its 16-bit header is big enough, else follow the
flink. Two other samples have LR inside `__emutls_get_address+0x30`
(uninformative) and two have GARBAGE LRs (`0x003261F6469CC868`,
`0x00256176469CC8D0` — valid-looking low 32 bits, garbage high bits:
x30 held a guest value, not a return address, at signal time).

CORRECTION to round 10: `[HEAP-CYCLE]` said "no flink cycle in 128
bins" while the thread spins in a flink walk. The auditor's Floyd
(`cycle_step`) stops at the first out-of-range flink; the GUEST walk
follows `MEM32(eax)` unconditionally — it reads the flink into `.text`
(bin 26's node flink `0x0003118D`) and keeps walking code bytes as
pointers. The auditor never saw the walk's actual path.

Fix (`heap_audit.c`): when the in-heap Floyd ends at an out-of-range
flink, `trace_out_of_heap` runs a second Floyd over readable guest
memory (no range check, only read success + 8-alignment, 8192-step
bound) and reports either `[HEAP-CYCLE] bin N flink cycle OUTSIDE
the heap at node 0x... (len M) via out-of-range flink 0x... from
node 0x...` or `[HEAP-TRACE] bin N flink leaves the heap at node
0x... -> 0x... (N hops, ends ...)`. The first-flink case is traced
the same way. Host tests added (cases 16–17): a chain leaving the
heap into a readable 2-node cycle, and one ending unreadable.

Fix (`native_entry.cpp`, `logSample`): the LR is trusted only when
it resolves into the SAME module as the PC (`dli_fbase` equal);
otherwise it is reported `INVALID (outside libmoh_android.so -- x30
held a guest value, not a return address)` instead of the misleading
"(no symbol; resolve with addr2line)". An in-module LR without a
symbol still reports its file offset.

### (c) The bin-0 contradiction, and the heap-header verdict

`[HEAP-BINS]` (first beat) says bin 0 is EMPTY (flink = head itself,
0x00F81210), yet the thread is provably inside walk 3's loop body at
t=+27.451s, which requires a non-empty chain. The auditor's bin base
is proved exact by the self-pointer pattern (26 consecutive bins whose
flink equals their own slot address). So the heap mutated between the
dump (t=+7.248s) and the sample — or the sample straddles a mutation
the auditor cannot see. Ruled out as mutators: the main thread (the
walk is read-only w.r.t. the heap; one insert per call, only via the
walk itself) and workers entering the heap CS (cs_enters stays 625,
no `[CS]` contention line for the heap lock). Leading unproven
hypothesis: a worker waking from the 10 s wait cap writing to the
heap without the lock. Discriminator shipped: a compact per-beat
`[HEAP-STATE]` line (bin-0 flink + heap+0x580 lock slot), logged only
when it CHANGES, next to the audits in the heartbeat.

`[HEAP-HEAD]`: heap+0x000..0x0C0 is ALL ZERO (192 bytes); structure
only from +0xC0. Bins are populated and the heap has served
allocations/frees, while the region list is empty (never grew via
`sub_001F2470`/`sub_001F19DF`). Most consistent with the header fields
never having been written by the CRT init for THIS heap instance (or
a selective zeroing of exactly the first 0xC0 bytes); "wrong-base" is
ruled out by the self-pointer pattern. The allocator only reads
heap+0x18 (flags OR), +0x1C (max-size check at `loc_001F2EBB`), +0x30
(total-free counter), +0x160 (bin bitmap) — and since heap+0x1C = 0,
the large path is unreachable, so the thread reached walk 3 via the
SMALL-block path (no +0x1C check). Coherent mechanism: a small
request takes a bin node whose block header is zero → split
underflows (remainder huge, e.g. the frozen heartbeat's
`edx=0xFFFFFFFD` = -3) → remainder ≥ 0x80 units → insert into bin 0
via walk 3. The falsifier (a header snapshot at the first heap-CS
Enter, never-initialized vs zeroed-after-init) is still open.

### Verification

- Host tests: `heap_audit` 46 → 56 checks (cases 16–17: out-of-heap
  cycle + trace); `kernel_path` new D: case-insensitive cases (run
  twice: default and `RECOMP_FILE_CASE_INSENSITIVE=0`).
- NDK build (`cmake-build2`, `moh_android` +
  `moh_generated_recomp_arm64`): exit 0; `libmoh_android.so` contains
  the new symbols; zero undefined `xbox_`/`recomp_`/`ohci`/`apu_`.
- No CS/heap-lock code touched; Windows untouched; no XBE/assets/
  generated code; no force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-11 CI run, INICIAR JOGO, share via ZIP:

1. **`[FILE] D:\data\game.cfg ... 0x00000000`** (and game.xml /
   version.xml) — the case fix works and the title reads its config.
   Still failing means the files are genuinely absent from the
   imported folder (import, not mapping, is then the bug).
2. **`[HEAP-TRACE]` / `[HEAP-CYCLE] ... OUTSIDE the heap`** — the
   walk's actual path out of the heap, or a `[HEAP-STATE]` line
   showing bin 0's flink changing between beats.
3. **`[SAMPLE] ... caller LR=...`** with a validated LR (no more
   `INVALID` noise unless x30 really held a guest value).
4. **If the game reboots again** (125-icall path): a `[FILE]` line
   naming the file that opened successfully — that settles the
   round-9 reboot nondeterminism (which D:\ open flips the outcome).
5. `icall_count` past 3656 / `game_frames > 0` — **not expected
   from this round alone**: the D: fix unblocks the config load; the
   heap-corruption writer still has to be named from the new
   evidence.

## Round 12 (2026-12-07) — freeze moved past the allocator's Leave; sampler repaired

### The 08:32 log (round-11 APK, run #282) — what changed

- **D: case fix PROVEN for `eaglrm.o`**: `[FILE] D:\eaglrm.o ... ->
  0x00000000` (was FILE_NOT_FOUND). `D:\data\game.xml` / `version.xml` /
  `game.cfg` do NOT appear — the game froze before attempting them (8
  `[FILE]` lines total, cap is 64), so the `data\` fix is still unproven.
  `t:\$u\contentmeta.xbx` still fails PATH_NOT_FOUND (benign so far —
  the game continued past it before; do not chase it).
- **NEW freeze point**: icall_count=2785 (was 3649/3656),
  blocked_caller=0x001F32CB, blocked_ord=294 (**RtlLeaveCriticalSection**,
  slot 2), cs_enters=447/cs_leaves=447 (**BALANCED** — was 621/620),
  holder_tid=0, depth=0, owner_site=0x001F2D1A (stale), esp=0x00F7F9B0
  (was 0x00F7F554), stack_ret=0x001F0181, game_frames=0. Only 4 workers
  spawned — worker #5 (ctx2=0x00F7FAD0) never created; the main thread
  froze first. No crash, no exit records.
- **Heap picture changed**: bin 26 is now EMPTY (flink=self 0x00F812E0);
  0x0003118D is gone from heap+0x130; heap+0x100 is now paired
  self-pointers. Corruption moved to bins 110-114: `bin 110 zero-size
  block header at node 0x00F81610` — node 0x00F81610 IS the heap lock
  (heap+0x580). `[HEAP-TRACE] bin 113 flink leaves the heap at node
  0x00F81598 -> 0x000FD000 (0 hops, ends misaligned flink 0x868D118B)`.
  `[REGION]` list empty: OK.

### (a) The post-Leave spin — zero-fill REFUTED, caller loop proven by elimination

blocked_caller 0x001F32CB is the return of the Leave icall at
`loc_001F32BF` in `sub_001F2CC5` (`recomp_0014.c:20856`). The tail after
it is: `MEM8(ebp-26)=0`; `test MEM8(ebp+0xC),8` → if zero, exit
(`loc_001F33E7`: `sub_001F342D` no-op, FS-callback check,
`sub_002C0947` SEH epilog, ret); else `rep stosd/stosb` zero-fill with
size `ecx=MEM32(ebp+0x10)`, `edi=esi` (block+0x10).

- **The zero-fill did NOT run for this malloc** (the round-11 brief's
  candidate (a) is refuted, not confirmed). Both callers of the malloc
  wrapper `sub_001F093C` pass flags `0x24830000` (sub_001EE774:
  `malloc(0x110)`; sub_001F10C3: `malloc(ebx)`); the wrapper's normal
  path computes the allocator flags as `(flags>>0x18)&0x40 = 0`, and
  `sub_001F2CC5` ORs in `MEM32(heap+0x18)` — which is 0 (`[HEAP-HEAD]`
  heap+0x000..0x0C0 all zero). So `[ebp+0xC] = 0`, bit 8 is clear, the
  tail takes the exit branch. **And even if it ran, it could not spin
  forever**: `MEM32` is a direct volatile deref (`recomp_types.h`), so
  the fill is bounded by the 32-bit size — a full 4 GiB fill is seconds
  of `rep stosd`, not a 100+ s freeze.
- **The allocator's tail has no unbounded loop at all** (verified in
  the generated code: the exit path returns through `sub_001F342D` /
  `sub_002C0947`; the wrapper `sub_001F0167` is `esp+=12; ret`). So
  the thread has RETURNED from the allocator and spins in a CALLER
  loop in pure guest code — consistent with the log: icall_count frozen
  (no kernel calls in the loop), registers changing between beats
  (eax 0x83BD6381 → 0x8450088A → ... → 0x9C2C50F0, ~+5M/beat — live
  `g_eax`, TLS registers are real guest state), host SP varying. A
  concrete candidate loop exists nearby — `sub_001EE87E`'s
  enumerate-and-process loop (`loc_001EE89A`: `sub_001EE264` →
  `sub_001EFD60` → loop back while nonzero; ABI calls only, no icalls)
  — but it is a CANDIDATE, not the proven site: `stack_ret=0x001F0181`
  is STALE (the frameless caller chain never republishes `g_ebp`, so
  the EBP walk finds the allocator-era frame), and no `[SAMPLE]` named
  the loop this run.
- **Why no sample named it**: every 08:32 `[SAMPLE]` had an INVALID LR
  (x30 held a guest value when the signal landed mid-helper), and the
  one in-module LR (0x7647BFF938 → `std::__ndk1::num_put::do_put`,
  file offset 0x384E938, resolved against the local round-11
  `.so`) was a STALE value from an earlier call, not the current
  caller. Round 11's same-module LR validation also wrongly rejects a
  valid cross-module LR (PC in libc `pthread_getspecific`, LR in the
  `.so`).

### (b) Heap 110-114 — real corruption, not the spin mechanism

The high-bin corruption is real metadata corruption (a bin flink
pointing at the lock itself; a flink out of the heap at 0x000FD000),
but it is NOT the mechanism of this freeze: the allocator's tail does
not read any bin list, and the thread is past the allocator entirely.
It is a symptom of the same underlying heap-metadata problem that
moved with the new alloc path (eaglrm.o now opens, so the game takes
a different allocation path than in rounds 7-10). The open question
from the brief — same heap or a second heap — is now answerable from
the log: the heartbeat prints `alloc_heap` (guest ebx) whenever frozen
inside the allocator; 0x00F81090 = same heap, anything else = a
different heap. The `[HEAP-STATE] bin0 flink=0x00F81210 lock slot
(heap+0x580)=0x00000000` line is consistent with the lock being free
(the thread released it), not with a second heap.

### (c) The fix (this round — sampler repair + allocator evidence)

`android/app/src/main/cpp/native_entry.cpp` only; no behaviour change
to the game, no switch needed (diagnostics only):

1. **Frame-record LR** (`pcSampleHandler` + ptrace fallback): the
   handler now also reads `[FP+8]` — the AArch64 frame record's saved
   LR, the true return address into the caller of the frame the PC is
   in — guarded (FP non-zero, 16-byte aligned, inside the stack window
   above SP; otherwise left 0, never a faulting load). The ptrace path
   reads the same word with `PTRACE_PEEKDATA`. New globals
   `g_sample_frame_lr` / `g_sample_frame_fp`.
2. **`logSample` prefers the frame LR** and reports it as
   `caller frameLR=0x... <sym>+0x... (file offset 0x...)`; x30 is the
   fallback, now trusted when `dladdr` resolves it to a symbol in ANY
   loaded module (round 11's same-module rule dropped — it rejected
   the valid libc-PC/.so-LR case). Garbage guest values still resolve
   to nothing and report INVALID. The raw `frameLR=` value is printed
   on every `[SAMPLE]` line for offline `addr2line`.
3. **Heartbeat allocator evidence**: when frozen with
   `blocked_caller` inside `sub_001F2CC5` (0x001F2CC5-0x001F342D) and
   EBP inside the guest stack, the heartbeat appends
   `alloc_heap=0x... alloc_size=0x... alloc_flags=0x...` (guest ebx =
   heap pointer; `[ebp+0x10]` = requested size; `[ebp+0xC]` = flags,
   bit 8 = zero-fill). New `g_hb_ebx` capture (`&g_ebx`, next to the
   other TLS captures before `entry()`).

### (d) Verification

- NDK build (`cmake-build2`, `moh_android` +
  `moh_generated_recomp_arm64`): exit 0; `libmoh_android.so` contains
  `g_sample_frame_lr` / `g_sample_frame_fp` / `g_hb_ebx`; zero
  undefined `xbox_`/`recomp_`/`ohci`/`apu_` symbols. (Host suites not
  re-run: no CS/heap-audit/bridge code touched; the sampler change is
  Android-only diagnostics.)
- No CS/heap-lock code touched; Windows untouched; no XBE/assets/
  generated code; no force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-12 CI run, INICIAR JOGO, share via ZIP:

1. **`[SAMPLE] ... caller frameLR=0x... sub_XXXXXXXX+0x...`** — the
   spinning function NAMED (no more INVALID x30). Resolve the file
   offset with `llvm-addr2line` against the round-12 `.so`; that names
   the caller loop (candidate: `sub_001EE87E`'s enumerate loop, or
   another startup loop).
2. **`Heartbeat: ... alloc_heap=0x00F81090 alloc_size=0x... alloc_flags=0x...`**
   — same heap (0x00F81090) vs a second heap, and the size/flags of
   the malloc the thread just left. `alloc_flags` bit 8 clear confirms
   the zero-fill refutation on-device.
3. **`[FILE] D:\data\game.cfg ... 0x00000000`** (and game.xml /
   version.xml) — the `data\` case fix proven once the spin is past.
4. `icall_count` past 2785 / `game_frames > 0` — **not expected from
   this round alone**: round 12 repairs the sampler and adds the
   allocator evidence; the caller loop itself is named by the new
   `[SAMPLE]`, and its fix is the next round.

## Round 13 (2026-12-07) — spin named: sub_001C57D0 loop over a garbage container count; bound capped

### The 09:38 log (round-12 APK, run #283 attempt 4) — the sampler worked

Freeze at the same post-Leave point as the 08:32 log, slightly further:
`icall_count=2815` (was 2785), `cs_enters=455/cs_leaves=455` (balanced),
`blocked_caller=0x001F32CB`, `blocked_ord=294` (RtlLeaveCriticalSection),
`game_frames=0`, `render_frames=424`, no crash. `D:\eaglrm.o` opens again
(`0x00000000`); still no `D:\data\game.cfg`/`version.xml`/`game.xml` —
the game freezes before attempting them. `t:\$u\contentmeta.xbx` still
`PATH_NOT_FOUND` (benign). Only 4 workers; tid=1009 now at
`caller=0x001EFF94 ord=294` (Leave) with no wait.

**`[SAMPLE]` frameLR names the spin (7 samples, 5 identical + 2 identical):**

- `caller frameLR=0x0000007645DBB24C sub_001C58E0+0x4AFC (file offset
  0x230F24C)` — addr2line vs the round-12 `.so`:
  **recomp_0013.c:6089**, `loc_001C5D4D: MEM8(edi+0x2C)=1; POP32(esp,esi)`,
  the return address just after `sub_001C58E0`'s call to `sub_001C57D0`
  (line 6085). So at those samples the thread executes **inside
  sub_001C57D0**, called from sub_001C58E0.
- `caller frameLR=0x0000007645DB563C sub_001C57D0+0xC7C (file offset
  0x230963C)` — addr2line: **recomp_0013.c:5306**, `loc_001C5864`, the
  return address just after `sub_001C57D0`'s call to **sub_001C5360**
  (line 5303). So at those samples the thread executes **inside
  sub_001C5360**, called from sub_001C57D0.
- `+0x4AFC`/`+0xC7C` are **host offsets inside the compiled `.so`
  functions, NOT guest addresses** — do not treat them as guest
  `0x001CA3DC`/`0x001C644C`. One last sample had PC file offset
  `0x38A47EC` with no symbol (addr2line: `?? ??:0`); noted, not chased
  unless it recurs.

### (a) Which loop spins, and the exit condition that never fires

The thread oscillates between `sub_001C57D0` and `sub_001C5360` — i.e.
`sub_001C57D0` keeps calling `sub_001C5360` in a loop that never exits,
OR `sub_001C5360` itself loops forever. Reading the generated code
decides it: **`sub_001C5360` has no unbounded loop** (only a byte-scan
`loc_001C53C0` that stops at a NUL, and a `0x7F` adjust); the spin is
**`sub_001C57D0`'s loop 1**.

- `sub_001C57D0` (`recomp_0013.c:5192`): `esi=ecx` (container O);
  `eax=MEM32(esi)` (Q object, `O[0]`); `ebp=[esp+0x10]=MEM32(Q+0x10)`
  (line 5225); **loop 1** `loc_001C5800` (line 5274): `edi=0..ebp-1`,
  each iteration calls `sub_001C5360` (out at `esp+0x1C`), if the flag
  byte `[esp+0x24]!=0` calls `sub_001D2C90` (hash lookup), if it returns
  nonzero then `ebx++`; `edi++`, `cmp edi,ebp; jl loc_001C5800`
  (lines 5320-5329). Exit: `edi == ebp`.
- **Loop 2** `loc_001C5857` (line 5353) re-reads the same count
  (`ecx=[esp+0x10]`, same `Q+0x10`) and repeats the same per-iteration
  work, then stores `MEM32(esi+4)=edi` (line 5391).
- `sub_001C5360` (`recomp_0013.c:4269`): if `Q==0` returns a zeroed
  struct; else bounds-checks the index (`<0` or `>= MEM32(Q+0x10)` →
  zeroed return, line 4379); else reads the entry (index*16 into the
  table at `MEM32(Q+0x14)`), scans the name to its NUL (`loc_001C53C0`),
  reads the type byte. No loop that can hang — **unless the NUL scan
  runs off an unterminated string, which is a secondary candidate**.
- `sub_001C58E0` (`recomp_0013.c:5394`, category `game_camera`) calls
  `sub_001C57D0` once at its end (line 6085), after its own counted
  outer loop over 0x28-byte entries (`loc_001C5940–5D06`, bound
  `ZX16(MEM16(esi+0x30))`). It is called only from `sub_001C60A0`
  (line 6661) and `sub_001C60F0` (line 6716) — constructors that zero
  the object, set `[O+0x10]`/`[O+0x1C]`/`[O+0x14]`, call
  `sub_001C4C40`, then call `sub_001C58E0`.

**The exit condition that never fires is `edi == ebp` in loop 1 (and
`eax == ecx` in loop 2), because `ebp = MEM32(Q+0x10)` — the container's
entry count — is garbage-huge (millions).** The loop does terminate
(`edi++` toward the bound); it is a grind, not a deadlock — which is
why the registers change between beats while `icall_count` stays frozen
(only one icall per container, after the loops).

### (b) What supplies the bad count

`Q+0x10` is set in `sub_001C4C40` at `loc_001C4D9A`
(`recomp_0013.c:3210`) as `(MEM32(record-4)+15)>>4` — ceil(record_size/16)
from a size field of the resource record being parsed (the jump table
at `loc_001C4D50` dispatches on `MEM32(record-20)`, a record type, with
a string-match case). So a mis-parsed record hands the loop a garbage
count. Which record/file, and whether the size field is a garbage value
or a legitimately huge one, is **not yet proven statically** — the
round-13 walk logs the live bounds so the next log names them. Heap
corruption (bins 110-114, bin 113 flink → `0x000FD000`) remains a
candidate source for the bad size field, but the count's provenance is
a parse problem, not the allocator: the thread already left the
allocator (CS balanced 455/455) when it spins here.

**Round 12 correction:** the spin is in `sub_001C57D0`/`sub_001C5360`,
NOT in the allocator tail — the round-12 hypothesis about
`sub_001EE87E`'s enumerate loop is discarded. And `alloc_heap` in the
09:38 log (alternating `0x839EC6C0`/`0x00000000`) is **stale**: the
`blocked_caller` gate was wrong (it still named the allocator after
the thread left it), so the heartbeat published caller-loop garbage
as `alloc_heap`. `0x839EC6C0` is not a second heap.

### (c) The fix (this round)

All in `android/app/src/main/cpp/native_entry.cpp` (diagnostics +
bounded repair; Windows untouched; no generated code):

1. **Container walk + bound cap.** While frozen AND the sampler names
   `sub_001C57D0`/`sub_001C5360`, the heartbeat walks the container
   list (head global `0x5286A8`, nodes 0x430 bytes: `[0]=next`,
   `[4]=prev`, `[0xC]=done flag`, `[0x10]=entry count`, ≤64 nodes,
   range-checked reads) and logs `[57D0] containers: [node=... bound=...
   flag=...] (n=...)` once. Every listed bound above
   `RECOMP_57D0_MAX_COUNT` (default 65536, `=0` disables) is rewritten
   in place to the cap, logged as `[57D0] bound capped node=...
   0x... -> 0x...`. Safe by construction: a container is linked only
   at the END of `sub_001C4C40` (`loc_001C509D`), so its parse is
   complete and `+0x10` is never read as a pointer afterwards (only
   the loop bound and the per-call check); the allocations sized by
   the count (`Q+0x420 = count*4`, `Q+0x424 = count`, `loc_001C4FA9`)
   already happened before listing; the in-flight call's loops use
   register/stack copies of the bound (ebp for loop 1, [esp+0x10] for
   loop 2), so the patch does not disturb it — it
   takes effect on the NEXT container (read at entry) and makes
   out-of-range `sub_001C5360` calls early-return for the current one.
   A single aligned 32-bit store is atomic on AArch64; the list is
   stable while the render thread spins.
2. **Sampler function remembered.** `logSample` records the resolved
   caller name (`sampleFunc`); the heartbeat gates on it as ground
   truth for the thread's location.
3. **`alloc_*` gate fixed.** The heartbeat publishes
   `alloc_heap`/`alloc_size`/`alloc_flags` only while a sample actually
   names `sub_001F2CC5`; before the first sample (or with
   `RECOMP_PC_SAMPLE=0`) the suffix is omitted instead of publishing
   stale garbage.

### (d) Verification

- NDK build (`cmake-build2`, `moh_android` +
  `moh_generated_recomp_arm64`): exit 0; `libmoh_android.so` contains
  `moh_57d0_max_count` / `heapMem8` / `heapMem32Write` and the new
  `[57D0]` strings; zero undefined `xbox_`/`recomp_`/`ohci`/`apu_`
  symbols. (Host suites not re-run: no CS/heap-audit/bridge code
  touched; the change is Android-only heartbeat diagnostics + one
  bounded guest-memory write.)
- No CS/heap-lock code touched; Windows untouched; no XBE/assets/
  generated code; no force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-13 CI run, INICIAR JOGO, share via ZIP:

1. **`[57D0] containers: [node=0x... bound=0x... flag=...] (n=...)`** —
   the live bounds. A bound in the millions (e.g. `0x1000000`+)
   proves the garbage-count mechanism and names the offending
   container; a sane bound (< 1000) would refute it and point at the
   `sub_001C5360` NUL scan instead.
2. **`[57D0] bound capped node=0x... 0x... -> 0x00010000`** — the cap
   fired (unless the bound was already sane).
3. **`[SAMPLE]` frameLR moves** — the spin leaves `sub_001C57D0` (or
   the samples stop because the thread progresses), `icall_count`
   past 2815, `[FILE] D:\data\game.cfg ... 0x00000000` — the `data\`
   case fix proven once the spin is past.
4. `game_frames > 0` — **not guaranteed from this round alone**: the
   cap unblocks the NEXT container, but the CURRENT call's loops still
   grind on their register/stack copies of the bound. If the log still
   freezes in `sub_001C57D0` with the cap logged, the next round must
   bound the in-flight loops too (e.g. cap the stack copy via the
   sampled frame, or bound the loop at the `sub_001C5360` call site).

## Round 14 (2026-12-07) — list cap refuted for the in-flight call; in-flight loop-2 bound capped via the guest stack

### The 11:15 log (round-13 APK, run #284) — freeze unchanged, cap never fired

Freeze at the same post-Leave point: `icall_count=2807` (vs 2815/2785 —
run-to-run jitter in the same region), `cs_enters=453/cs_leaves=453`
(balanced), `blocked_caller=0x001F32CB`, `blocked_ord=294`
(RtlLeaveCriticalSection), `game_frames=0`, `render_frames=338`, no
crash. `D:\eaglrm.o` opens again; still no `D:\data\game.cfg`/
`version.xml`/`game.xml`. Heap picture identical again (bins 110-114,
bin 113 -> `0x000FD000`, `[REGION]` empty OK). Log is shorter (ends
t=+51s, 3 `[SAMPLE]`s) — shared early; fine.

**`[57D0] containers: (n=0)` — and NO `[57D0] bound capped` line.**
The round 13 walk ran once and found ZERO containers, so there was
nothing to cap.

### (a) Why n=0, and where the in-flight Q/record lives

**Round 13's bound model was wrong by one dereference (corrected
here and in `native_entry.cpp`).** Re-reading `sub_001C57D0`
(`recomp_0013.c:5192-5227`):

```
esi = ecx;                    ; esi = Q (the argument)
eax = MEM32(esi);             ; eax = Q->next ([0])
if (eax == 0) bound = 0;
else eax = MEM32(eax + 0x10); ; bound = Q->next->+0x10
ebp = bound;                  ; loop bound (line 5227)
```

The bound is **`MEM32(MEM32(Q)+0x10)` — the count of the NEXT
container after Q — NOT `MEM32(Q+0x10)`** as round 13 said. The
round 13 list cap is still useful (it caps every listed node's
`+0x10`, so whichever node is "next" its count is capped), but its
explanation was off by one dereference.

**n=0 is genuine, not a walk bug.** The walk's model matches both
the insertion code (`loc_001C509D`, lines 3677-3692: `MEM32(ebp)=old
head`, `MEM32(ebp+4)=0`, `MEM32(0x5286A8)=ebp`) and the game's own
walk in `sub_001C58E0` (`loc_001C59C8`, line 5518: `edi =
MEM32(0x5286A8)`, then `edi = MEM32(edi)`). The list is empty
because `sub_001C4C40` links a container only at its END
(`loc_001C509D`), and at freeze time **no container has completed
`sub_001C4C40` yet**. The in-flight Q does not come from the list:
`sub_001C58E0` (`game_camera`, line 5394) takes it from the camera
object — `ebx = MEM32(this)` (line 5411), then `Q =
MEM32(ebx+0x18)+0x14` (lines 5441-5442, via `[esp+0x24]`, passed in
`ecx` at line 6085). The Q being ground through `sub_001C57D0` is
therefore a first, unlisted container — the list cap cannot reach
it, and neither can any future-container fix.

**The freeze is in loop 2, not loop 1.** All frameLR samples name
`recomp_0013.c:5306` (return after the loop-2 call to `sub_001C5360`
at line 5303), never `loc_001C580D` (the loop-1 return); and the
11:15 log adds a **direct PC hit inside `sub_001C5360`** (`PC=...
sub_001C5360+0x314`, file offset `0x2302EF4` → addr2line vs the
round-13 `.so`: **recomp_0013.c:4302**, `POP32(esp, esi)` in the
epilogue of `sub_001C5360`'s `esi==0` early-return path,
`loc_001C536F`). Loop 1 already finished (it must, to reach loop
2); loop 2 is the grind.

**Loop 2's bound is a guest stack slot, re-read every iteration**
(line 5354: `ecx = MEM32(esp+0x10)`; counter `[esp+0x14]`,
line 5353/5360). Loop 1's bound, by contrast, is the C local `ebp`
— a host register, not patchable from guest memory (loop 1
terminates on its own). The stack slot is located from the guest
stack: `sub_001C57D0`'s frame pushes the `sub_001C5360` return
address (`0x001C5864` loop 2, `0x001C580D` loop 1) at `E_frame-12`,
so bound slot = retaddr+`0x1C`, counter slot = retaddr+`0x20`,
saved-esi slot (Q while inside `sub_001C5360`) = retaddr-`0x18` —
derived from the prologue (`esp-=0x18`, PUSH ebx/ebp/esi/edi) and
the 3-push call sequence, verified against `sub_001C5360`'s
`esp += 12; return` cleanup (line 4308) which restores esp to
`E_frame`.

**Root cause of the garbage size: NOT yet proven.** The bound is
`Q->next->+0x10`, and `Q+0x10` itself is set in `sub_001C4C40`
(`loc_001C4D9A`, line 3210) as `ceil(MEM32(record-4)/16)` — but
which record, and whether its size field is garbage or the record
is being parsed at the wrong offset, cannot be named from the
static code. `eaglrm.o` opening just before the freeze is
suggestive (the parse follows it) but is NOT evidence of a bad
read — the next log's `[57D0] in-flight` line (Q, next, bound,
counter) is the arbiter. No file-read-path change was made on a
hunch.

### (b) The fix — in-flight loop-2 bound cap (`native_entry.cpp` only)

On a frozen heartbeat, under the same double gate as the list walk
(frozen 6 s + sampler names `sub_001C57D0`/`sub_001C5360`), the
heartbeat scans the guest stack around the sampled `esp` (±256
below, +4096 above, 4-byte aligned, range-checked) for the
`sub_001C5360` return address (`0x001C5864` loop 2, `0x001C580D`
loop 1), taking the lowest (most recent) match. It reads bound,
counter and the saved-Q slot, logs once:

`[57D0] in-flight loop2 Q=0x... next=0x... Q+0x10=0x... next+0x10=0x... bound=0x... counter=0x... cross=match|MISMATCH`

(`cross` = whether `MEM32(MEM32(Q)+0x10) == bound`; it is logged
for diagnosis but does NOT gate the patch.) If bound >
`RECOMP_57D0_MAX_COUNT` (default 65536, `=0` disables the write)
and `0 <= counter <= bound`, the bound slot is rewritten to the
cap in place (`[57D0] in-flight bound capped 0x... -> 0x00010000`).
Loop 2 exits on its next bound check — immediately if the counter
already passed the cap. Safe: the slot belongs to this invocation's
private frame (no other code reads it), the container's `+0x10`
field is NOT touched, and a single aligned 32-bit store is atomic
on AArch64. If no frame is found, `[57D0] in-flight: no 57D0 frame
on guest stack (esp=0x...)` is logged once. If the frame is loop 1,
the same slot is capped (it is the bound loop 2 will read when
loop 1 finishes) and the line says `loop1`. The round 13 list walk
+ cap is kept unchanged.

### (c) Verification

- NDK build (`cmake-build2`, `moh_android` +
  `moh_generated_recomp_arm64`): exit 0; `libmoh_android.so`
  contains the new `[57D0] in-flight` strings; zero undefined
  `xbox_`/`recomp_`/`ohci`/`apu_` symbols. (Host suites not
  re-run: no CS/heap-audit/bridge code touched; the change is
  Android-only heartbeat diagnostics + one bounded guest-memory
  write.)
- No CS/heap-lock code touched; Windows untouched; no XBE/assets/
  generated code; no force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-14 CI run, INICIAR JOGO, share via ZIP:

1. **`[57D0] in-flight loop2 Q=0x... next=0x... bound=0x... counter=0x...`**
   — the live in-flight values. A bound in the millions proves the
   garbage-count mechanism and names the container/next pair; the
   counter shows how far the grind had already gone.
2. **`[57D0] in-flight bound capped 0x... -> 0x00010000`** — the cap
   fired (unless the bound was already sane, or the frame was not
   found — the `no 57D0 frame` line would say so).
3. **`[SAMPLE]` frameLR leaves `sub_001C57D0`/`sub_001C5360`**,
   `icall_count` past 2807, `[FILE] D:\data\game.cfg ...
   0x00000000` — the `data\` case fix proven once the spin is
   past. `game_frames > 0` if the boot advances.
4. If the freeze persists past the cap, the next log's `counter`
   (already beyond the cap vs still climbing) discriminates a
   failed patch from a second grind elsewhere.

## Round 15 (2026-12-07) — the round 14 in-flight scan matched a wrong slot; scan rewritten with validation

### (a) What the 11:49 log proves

- Freeze UNCHANGED: `icall_count=2807`, `cs_enters=453/cs_leaves=453`
  (balanced, IDENTICAL counts to the 11:15 log), `blocked_caller=
  0x001F32CB`, `blocked_ord=294` (Leave), `game_frames=0`,
  `render_frames=259`, no crash. `D:\eaglrm.o` opens; still NO
  `D:\data` opens. Heap identical (bins 110-114, bin 113 ->
  `0x000FD000`). `[57D0] containers: (n=0)` again.
- The new in-flight line is self-contradictory:
  `[57D0] in-flight loop2 Q=0x00000000 next=0x00000000 Q+0x10=0x00000000
  next+0x10=0x00000000 bound=0x00000000 counter=0x86A3A5D0
  cross=MISMATCH` — logged once, no `bound capped` line.
  `bound=0` cannot be the live loop-2 bound: loop 1 exits at
  `recomp_0013.c:5232` (`jle` to `loc_001C58CC`, return) when
  `bound <= 0`, so loop 2 is never reached; `Q=0` would have
  faulted at line 5210 (`eax = MEM32(esi)`). The scan matched a
  WRONG stack slot, and the cross-check (which correctly said
  MISMATCH) did not gate anything, so garbage was logged as data.
- The live loop-2 counter starts at 0 (line 5296) and cannot reach
  `0x86A3A5D0` in this session either: the first heartbeat
  (t=+20.166s, ~1.2 s after `entry()`) already shows
  `eax=0x83BD1FF0`, which would need ~2e9 loop iterations in ~1 s
  — physically impossible for a body that calls `sub_001C5360`
  plus hash lookups per iteration. CORRECTION to the round 14
  brief's assumption: **the heartbeat `eax` is NOT the loop-2
  counter**, despite rising steadily (~3M/s); its identity is
  unknown (possibly a `sub_001C5360` scan pointer or output value)
  and it must NOT be used as a counter sanity check.
- Samples again alternate `frameLR sub_001C58E0+0x4AFC` (3x,
  `recomp_0013.c:6089`) and `sub_001C57D0+0xC7C` (5x,
  `recomp_0013.c:5306`) — thread oscillates between `sub_001C57D0`
  and `sub_001C5360`, same as before.
- Minor, verified, not chased: the `[CS]` line flipped this run
  (`thread 1003 waiting on guest lock 0x83912EF0 (held by thread
  1010)`, `waiter_tid=1003`; previously 1010 waiting, held by
  1003). The samples prove the main thread is EXECUTING guest code
  (changing `eax`, PCs in guest code), and tid 1010 is itself parked
  in an ordinal-234 wait — so the `[CS]` line is a stale contention
  record from D3D init, not a block. No action.

### (b) The scan bugs, proven from the generated code

- **First-match-lowest in a wide window.** The round 14 scan took
  the first `0x001C5864`/`0x001C580D` in `[esp-256, esp+4096]`.
  Stale return addresses from EARLIER `sub_001C57D0` invocations
  linger below the current `esp`: `sub_001C58E0`/game_camera runs
  per camera object, and while `sub_001C57D0` has a single call
  site (line 6085), `58E0` is called from several constructors
  (`sub_001C60A0`/`sub_001C60F0`, `0x00151743`), so several stale
  frames can sit on the stack. The lowest match shadows the live
  slot. (The bound/counter offsets themselves were CORRECT for a
  live slot — verified against the prologue at lines 5202-5211 and
  both call sequences at 5238-5242 and 5299-5303: bound =
  `retaddr+0x1C`, counter = `retaddr+0x20`.)
- **Wrong Q slot.** Round 14 read Q from `retaddr-0x18`, which is
  `sub_001C5360`'s saved-esi slot (`esp-=0x10`, PUSH ebx, PUSH esi
  at lines 4280-4284) — deeper callees (hash calls `sub_001D2C90`/
  `sub_001D2CB0`, the icall) extend their frames below `E0-0x0C`
  and overwrite it. The correct Q is `sub_001C57D0`'s OWN saved
  esi at `[E0+0x04]` = `retaddr+0x10`, written once in the prologue
  (line 5208) and never touched afterwards (the body only reads
  through `esi`; the slot is restored at exit).
- **Validation logged but not enforced.** The cross-check said
  MISMATCH and the line was still printed as values.

### (c) The fix — validated, narrow-window scan (`native_entry.cpp` only)

- Window narrowed to `[esp-0x40, esp+0x80]`: the live slot is at
  `E_frame-12`; the sampled `esp` is within `[E_frame-0x2C,
  E_frame]` inside 5360 and within ~0x50 below `E_frame` inside
  57D0's callees, while two distinct 57D0 invocations are >= 0xB8
  apart (58E0's frame alone is 0xB8, line 6095) — so this window
  cannot contain two invocations' slots.
- ALL candidates in the window are collected and VALIDATED before
  anything is believed: `bound > 0` (signed — loop 1 exits
  otherwise), the loop's own still-running condition
  `(int32)(counter+1) < (int32)(bound)`, Q plausible (nonzero,
  aligned, readable) and the cross-check
  `MEM32(MEM32(Q)+0x10) == bound` MUST pass. Nearest candidate to
  the sampled `esp` wins. Nothing is logged as data until a
  candidate validates; with none, the log says honestly
  `[57D0] in-flight: no valid frame on guest stack (esp=0x...,
  N candidate(s) rejected)`.
- LIVENESS: a validated loop-2 candidate is capped only after its
  counter is observed ADVANCING on the next frozen beat (a stale
  slot's counter is frozen; a live one advances by millions per
  beat). If the counter is frozen, the slot is reported stale and
  the scan restarts. A validated loop-1 candidate is capped at
  once (its patch only affects the loop 2 that follows; patching
  a stale slot is harmless dead stack). After a cap the scan stops
  (the slot then reads the cap, so its cross-check against the
  untouched container would fail and the scan would wrongly report
  "no valid frame"). The list walk + cap from round 13 is kept.
- The container's `+0x10` field is NOT touched. Same double gate
  (frozen 6 s + sampler names 57D0/5360);
  `RECOMP_57D0_MAX_COUNT=0` disables the write (diagnostic-only).

### (d) Verification

- NDK build (`cmake-build2`, `moh_android` +
  `moh_generated_recomp_arm64`): exit 0; `libmoh_android.so`
  contains the new `[57D0] in-flight` / `no valid frame` / `stale`
  strings; zero undefined `xbox_`/`recomp_`/`ohci`/`apu_` symbols.
  (Host suites not re-run: no CS/heap-audit/bridge code touched;
  the change is Android-only heartbeat diagnostics + one bounded
  guest-memory write.)
- No CS/heap-lock code touched; Windows untouched; no XBE/assets/
  generated code; no force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-15 CI run, INICIAR JOGO, share via ZIP:

1. **`[57D0] in-flight loop2 Q=0x... next=0x... bound=0x... counter=0x... cross=match`**
   — VALIDATED live values. A bound in the millions proves the
   garbage-count mechanism and names the container/next pair; the
   counter shows how far the grind had gone. (Or `no valid frame`
   / `stale ... rescanning` — which would mean the frame still
   cannot be located, and the next step is a different anchor,
   not another window tweak.)
2. **`[57D0] in-flight bound capped 0x... -> 0x00010000`** — the cap
   fired on the live slot (one beat after validation).
3. **`[SAMPLE]` frameLR leaves `sub_001C57D0`/`sub_001C5360`**,
   `icall_count` past 2807, `[FILE] D:\data\game.cfg ...
   0x00000000` — the `data\` case fix proven once the spin is
   past. `game_frames > 0` if the boot advances.
4. The validated bound is the evidence for the root cause: it names
   the next container whose `+0x10` (set in `sub_001C4C40`,
   `loc_001C4D9A`, as `ceil(MEM32(record-4)/16)`) is garbage, and
   the next step is tracing which record/file supplied that size —
   no read-path change is made on a guess.

## Round 16 (2026-12-07) — the stack anchor is not workable as designed; the bound is capped at entry through the PLT/GOT

### (a) What the 12:10 log proved

- Freeze UNCHANGED: `icall_count=2810` (vs 2807 — same-region
  jitter), `cs_enters=454`/`cs_leaves=454` (balanced),
  `blocked_caller=0x001F32CB`, `blocked_ord=294`,
  `game_frames=0`, `render_frames=280`, no crash. `D:\eaglrm.o`
  opens; still NO `D:\data` opens. Heap identical (same
  `[HEAP-HEAD]` words as prior logs). `[57D0] containers: (n=0)`
  again.
- **`[57D0] in-flight: no valid frame on guest stack
  (esp=0x00F7F998, 1 candidate(s) rejected)`** — the round 15
  validation worked as designed (no garbage logged as data), but it
  found only 1 candidate and rejected it, so NO cap fired. Per the
  round 15 report's own instruction, the next step is ANOTHER
  ANCHOR, not another window tweak. The log also did not say WHICH
  check rejected the candidate — that diagnostic gap is fixed
  below.
- New direct PC hits pin the spin to loop 2's body: one sample has
  PC in `sub_001C5360+0x194` → `recomp_0013.c:4290`, the `esi =
  MEM32(ecx); cmp esi,0` entry check of `sub_001C5360` (entering it
  per iteration); another has PC in `sub_001C57D0+0xBC4` →
  `recomp_0013.c:5301`, inside loop 2's call sequence at
  `loc_001C5857`. All other samples have frameLR
  `sub_001C57D0+0xC7C` (`recomp_0013.c:5306`, return after the loop-2
  call); the last sample has frameLR `sub_001C58E0+0x4AFC`. One
  sample's PC (file offset `0x38D102C`) does not resolve in the
  local `.so` — single occurrence, same frameLR as the others;
  noted, not chased.
- `[CS]` waiter/holder flipped back: `thread 1010 waiting on guest
  lock 0x83912EF0 (held by thread 1003)`, heartbeat
  `waiter_tid=1010` again. It flips between runs while the main
  thread provably executes guest code — confirmed transient
  contention, not a block. Closed; no round spent on it.

### (b) Why the stack anchor failed (the check that rejected the candidate)

Round 15's cross-check was wrong in a way the code proves, not a
window problem:

- The round 15 cross-check read Q from `[E0+0x04]`, "the correct Q
  is sub_001C57D0's OWN saved esi". But the prologue pushes esi
  BEFORE `esi=ecx` (`recomp_0013.c:5206-5209`: `PUSH32(esp, ebx);
  PUSH32(esp, ebp); PUSH32(esp, esi); esi = ecx;`), so `[E0+0x04]`
  holds the CALLER's esi — `sub_001C58E0`'s esi, `MEM32(ebx+0x1C)`
  (line 5429) — not Q.
- Q travels in ecx and is never pushed: at the call site
  (`recomp_0013.c:6084-6085`) `ecx = edi`, where `edi` was loaded
  from `[esp+0x24]` (line 6043), the Q stored at line 5442
  (`ecx = MEM32(ebx+0x18)+0x14`). Q is a host-side C local of the
  generated function, not a guest-stack slot — so Q is not on the
  guest stack at all, and `MEM32(MEM32([E0+0x04])+0x10)` never
  equals the bound. Every candidate failed the cross-check; that
  is the 12:10 log's "1 candidate(s) rejected".
- The bound/counter slot offsets were correct for a live slot
  (`bound=[E0+0x10]`, `counter=[E0+0x14]`, retaddr slot at
  `E0-0xC`), and loop 2 really does re-read the bound from
  `[esp+0x10]` each iteration (`loc_001C58B0`, lines 5353-5361).
  The stack anchor is therefore not dead — its validation was
  broken. It stays as a fallback with the cross-check removed:
  validation is now `bound > 0` (signed) plus the loop's own
  still-running condition `(int32)(counter+1) < (int32)(bound)`,
  and the liveness gate (counter must advance) is the live/stale
  discriminator — a stale slot from a completed invocation has
  `counter == bound` and fails the second check anyway. The
  "no valid frame" line now names the first rejected candidate's
  values and the failing check (`bound<=0` / `counter>=bound` /
  `slots unreadable`).

### (c) The new anchor: cap the bound at entry through the PLT/GOT

- **Why not a `sub_001C57D0_enter` hook (the manual-hook layer)?**
  The recompiler emits the `_enter` call only for functions the
  manual file defines a hook for at GENERATION time
  (`tools/recomp/manual_scan.py: entry_hooks()` scans
  `recomp_manual.c` for `void sub_XXXXXXXX_enter(void)`); the
  generated code in the private repo has NO `sub_001C57D0_enter`
  call site (grep over `gen/` finds none), and regenerating needs
  the XBE, which is not on this VM. The dispatch table does not
  help either: direct calls go through `RECOMP_ABI_CALL`, a plain
  C call in this build (no `RECOMP_ABI_CHECK` /
  `RECOMP_CALL_PROFILE`), so there is no indirection to patch —
  except the PLT. The call from `sub_001C58E0` reaches
  `sub_001C57D0` through its PLT stub (local `.so`:
  `bl 0x38c1d40 <sub_001C57D0@plt>` at `58E0+0x4AF8` — the same
  `+0x4AFC` the sampler reports as 58E0's frameLR, i.e. the
  instruction after the BL; exactly one such BL exists in 58E0),
  and a `R_AARCH64_JUMP_SLOT` relocation for `sub_001C57D0` is in
  `.rela.plt` (GOT slot `0x393df50` in the round-15 build).
- **The fix (`native_entry.cpp` only):** just before `entry()`,
  `moh_57d0_hook_install()` finds the `JUMP_SLOT` relocation for
  `sub_001C57D0` by parsing the loaded `.so`'s `PT_DYNAMIC`
  (`DT_SYMTAB`/`DT_STRTAB`/`DT_JMPREL`/`DT_PLTRELSZ`/`DT_PLTREL`,
  no section headers needed, so it works on a stripped build too)
  and rewrites that GOT slot to `moh_57d0_entry_hook`. The wrapper
  runs on the render thread with `g_ecx == Q` (the call argument),
  reads `next = MEM32(Q)` and `bound = MEM32(next+0x10)`, and if
  `bound > RECOMP_57D0_MAX_COUNT` (default 65536, `=0` disables
  the write) rewrites the container field to the cap and logs once
  `[57D0] entry hook capped next=0x... bound 0x... -> 0x00010000
  (Q=0x...)`, then calls the real function through a `dlsym`'d
  pointer — never through the patched PLT, which would recurse.
  Because the cap lands BEFORE the prologue reads the bound
  (lines 5219-5224), it fixes the CURRENT call, not just the next
  container. The PLT stub does `br x17` (a tail jump, `x30`
  untouched), so the wrapper returns straight to `sub_001C58E0`
  and the guest return address on the guest stack (`0x001C5D4D`)
  is untouched. `RECOMP_57D0_HOOK=0` skips the install entirely.
- **Safety of the GOT write:** the slot is data (no icache flush
  needed). If its page is already writable (lazy binding) it is
  written directly; otherwise `mprotect` adds `PROT_WRITE` and
  restores the exact original protection read from
  `/proc/self/maps` — so a RELRO page goes back to read-only and
  later lazy resolutions of other slots are not disturbed. The
  mprotect can only race a lazy resolution if the page is
  writable, in which case no mprotect happens at all. A failed
  install (no `dlsym`, no `PT_DYNAMIC`, no `JUMP_SLOT`, mprotect
  failure, write-back mismatch) only logs
  `[57D0] entry hook NOT installed: <reason>` — the list walk +
  stack scan remain as fallbacks. Install runs once, before
  `entry()`, while no guest code runs.
- **Durable half (takes effect on the next regeneration):**
  `sub_001C57D0_enter` was added to `source/mygame/src/recomp_manual.c`
  (the file the recompiler scans — with `g_ecx` added to its
  register extern and an `xbox_GetMappedSize` extern for the range
  check) and to `android/app/src/main/cpp/recomp_android_game_hooks.c`
  (so the Android build defines the symbol when the regenerated
  code calls it; uses the existing range-checked
  `moh_guest_read32`/`moh_guest_dword_readable` helpers). Same cap
  and same switch. If both mechanisms are ever live, the `_enter`
  hook caps first and the wrapper sees an already-capped bound
  (no-op). On Windows the game boots, so the bound is sane there
  and the hook writes nothing.
- Kept: the round 13 list walk + cap, and the round 15 stack scan
  (cross-check removed, rejection diagnostic added, validated line
  now logs `slot=`/`bound=`/`counter=` — no Q, since Q is not on
  the stack).

### (d) Verification

- NDK build (`cmake-build2`, `moh_android` +
  `moh_generated_recomp_arm64`): exit 0; `libmoh_android.so`
  contains the new `[57D0] entry hook` / `JUMP_SLOT` /
  `no valid frame ... reason=` strings; zero undefined
  `xbox_`/`recomp_`/`ohci`/`apu_` symbols.
  (Host suites not re-run: no CS/heap-audit/bridge code touched;
  the change is Android-only heartbeat diagnostics + one bounded
  guest-memory write + one GOT-slot write before `entry()`.)
- No CS/heap-lock code touched; Windows untouched (the
  `recomp_manual.c` hook writes nothing on Windows because the
  bound is sane there); no XBE/assets/generated code; no
  force-push; no merge; workflow file untouched.

### What the next log must show

Install the APK from the round-16 CI run, INICIAR JOGO, share via ZIP:

1. **`[57D0] entry hook installed: GOT slot 0x... (was 0x...)
   -> wrapper 0x...`** — the hook installed before `entry()`.
   (Or `[57D0] entry hook NOT installed: <reason>` — then the
   fallbacks below are the only caps, and the reason names the fix.)
2. **`[57D0] entry hook capped next=0x... bound 0x... ->
   0x00010000 (Q=0x...)`** — the cap fired on the live call, with
   the validated container/next pair and the garbage bound. This
   is the evidence for the root cause: it names the next container
   whose `+0x10` (set in `sub_001C4C40`, `loc_001C4D9A`, as
   `ceil(MEM32(record-4)/16)`) is garbage, and the next step is
   tracing which record/file supplied that size — no read-path
   change is made on a guess.
3. **`[SAMPLE]` frameLR leaves `sub_001C57D0`/`sub_001C5360`**,
   `icall_count` past 2810, `[FILE] D:\data\game.cfg ...
   0x00000000` — the `data\` case fix proven once the spin is
   past. `game_frames > 0` if the boot advances.
4. If the freeze persists with the hook installed and the cap
   logged, the spin is NOT the loop-2 bound — the next log's
   `[SAMPLE]` frameLR names where it actually is, and the
   `[57D0] in-flight ... reason=` line (if the stack scan runs)
   says why no frame validated.

## Round 17 (2026-12-07) — the entry hook cannot fix the loop if the check reads shifted slots; the esp trace refutes the shift, and the loop is forced to exit in place

### What the 13:29 log proved

- Freeze unchanged: `icall_count=2801`, `cs_enters=451` /
  `cs_leaves=451` (balanced), `blocked_caller=0x001F32CB`,
  `game_frames=0`, `render_frames=188`, no crash.
  `D:\eaglrm.o` opens; still no `D:\data` opens.
  `[57D0] containers: (n=0)` again.
- `[57D0] entry hook installed: GOT slot 0x0393F3F8 (was
  0x0000007646853CA4) -> wrapper 0x00000076448B4E88` — and NO
  `[57D0] entry hook capped` line. The samples PROVE the call goes
  through the wrapper: 5 samples have `caller
  frameLR=... moh_57d0_entry_hook+0x128`. So the wrapper ran and did
  NOT cap — either it saw a sane bound (contradicting the spin) or
  its Q/next read is wrong. The hook logged only caps, never what it
  saw, so the log leaves this blind.
- In-flight scan still reads `bound=0`: `[57D0] in-flight: no
  valid frame on guest stack (esp=0x00F7F9B0, 1 candidate(s)
  rejected; e.g. slot=0x00F7F9AC ret=0x001C5864 bound=0x00000000
  counter=0x8BDF085C reason=bound<=0)`. The slot holds the LIVE
  loop-2 return address, yet the bound slot reads 0 and the counter
  reads `0x8BDF085C` — again in the heartbeat-eax range.
- New direct PC hit: `sub_001C57D0+0xCC0` =
  `recomp_0013.c:5308`, loop 2's body just after the `sub_001C5360`
  call returns. The spin is confirmed in loop 2, after the
  per-iteration call returns.

### The esp trace (refutes the shifted-slot hypothesis)

`esp` is the SHARED TLS global `g_esp`
(`recomp_types.h:168`), and `RECOMP_ABI_CALL` is a plain C call, so
a callee's esp changes DO reach the caller. Exact accounting
(`recomp_0013.c`, `sub_001C57D0` lines 5192-5385,
`sub_001C5360` lines 4269-4470):

- Prologue: entry esp = E_entry (retaddr `0x001C5D4D`); `esp -=
  0x18`, PUSH ebx/ebp/esi/edi -> E0 = E_entry-0x28. Bound slot
  `[E0+0x10]` (written lines 5219/5224), counter slot `[E0+0x14]`
  (zeroed line 5296).
- Loop-2 call (5299-5303): PUSH eax, PUSH `(esp+0x1C)`, PUSH
  `0x001C5864` -> callee entry esp = E0-0x0C. All three `sub_001C5360`
  epilogues end `esp += 12` (ret 8: retaddr + 8 args) -> esp = E0 on
  return.
- Loop-2 check (5353-5361, `loc_001C58B0`) reads
  `[esp+0x14]` (counter) and `[esp+0x10]` (bound). Path A (flag==0,
  `je` from 5309): esp = E0 at the check. Path B (flag!=0): the hash
  calls `sub_001D2C90`/`sub_001D2CB0` are BOTH ret 4 (lines 37924,
  37962), so each returns esp to E0; the icall (5336) is followed by
  the caller's explicit `esp += 0xC` (5345, cdecl cleanup of 3
  args), so its target must be plain-ret — a ret-12 target would
  double-clean, and the original game works on Windows.
- Hence esp = E0 at the check on BOTH paths and the check ALWAYS
  reads the prologue slots `[E0+0x10]`/`[E0+0x14]`. The
  shifted-slot hypothesis (check reads `[E0+0x1C]`/`[E0+0x20]`,
  i.e. esp = E0+0xC at the check) is REFUTED — it would need a
  ret-12 icall target. Caveat: the target is data-dependent
  (ebx = hash result), so this is proven for the standard case, not
  for every conceivable target; the fix below only touches the
  proven slots.

### The signed-comparison mechanism (confirmed)

The 13:29 log's live slot reads bound=0, counter=`0x8BDF085C`.
The check's `jl` is SIGNED: counter+1 = `0x8BDF085D` is NEGATIVE
as int32, so it is < bound=0 and the loop keeps going — ~1.96e9
more iterations toward 0. That is why bound=0 does NOT exit the
loop, and why the round 15/16 validation (`bound<=0` rejects) was
rejecting the live frame.

### Open contradiction (not resolved statically)

The prologue bound must have been > 0 (loop 1 ran — its bound is
ebp, read from `[E0+0x10]` at line 5227, and line 5232 returns at
once if <= 0), yet the live slot reads 0; and the counter
`0x8BDF085C` cannot be a live iteration count (2.35e9 iterations in
~15 s of spinning is physically impossible for a body that calls
`sub_001C5360` + hash lookups per iteration — the same rate
argument that killed the eax-as-counter idea in round 15). Leading
candidates: the slot is stale after all (an older invocation's
frame, whose prologue wrote 0 on the next==0 path and whose counter
was never zeroed), or a wild write through a corrupt pointer
overwrote the live slots. The hook's per-invocation log (below)
names the entry bound the prologue actually received and
discriminates these on the next log; the exit-write does not depend
on resolving it.

### The round 17 fix (`native_entry.cpp` only; Windows untouched)

1. **Per-invocation hook logging.** `moh_57d0_entry_hook` now
   reads Q/next/bound on EVERY call and logs the first 8 as
   `[57D0] entry hook call #N Q=0x... next=0x... bound=0x...
   (ok|over-cap|read-failed)`. The cap itself is unchanged.
2. **In-flight exit-write.** When frozen and the sampler names
   57D0/5360, the scan finds the loop-2 retaddr slot A (= E0-0x0C)
   and writes the exit pair to the check's proven slots:
   `[A+0x1C]` (bound `[E0+0x10]`) = 0 and `[A+0x20]` (counter
   `[E0+0x14]`) = `0xFFFFFFFF` (-1). The next check computes
   eax = 0, and `0 < 0` is false, so the loop falls through to
   `loc_001C58C1` and returns at once. No validation gate (it was
   rejecting the live frame); the write is logged once as
   `[57D0] in-flight exit written slot=0x... bound=0x... -> 0
   counter=0x... -> 0xFFFFFFFF (ok|WRITE FAILED)` and REPEATED on
   every frozen beat while the sampler names 57D0/5360, because the
   render thread writes the counter back after each check and can
   clobber a write that lands between the check's read and its
   write-back. Safe: the slots are per-iteration temporaries of
   the spinning frame (loop 1 already finished — its bound lives
   in ebp — and nothing reads them after the loop exits); a write
   to dead stack is a no-op. `RECOMP_57D0_MAX_COUNT=0` disables the
   write (diagnostic-only). The round 15 liveness-pending arm is
   removed; the loop-1 bound cap and the list walk are kept.

### What the next log should show

1. `[57D0] entry hook call #1 Q=0x... next=0x... bound=0x...
   (ok|over-cap|read-failed)` — the entry truth. A huge bound
   proves the container field is garbage (and the hook should have
   capped it — if it did not, the write path is broken); a sane
   bound proves the spin is the slot/counter mechanism, not the
   container.
2. `[57D0] in-flight exit written slot=0x... bound=0x... -> 0
   counter=0x... -> 0xFFFFFFFF (ok)` — the exit fired.
3. `[SAMPLE]` frameLR leaving `sub_001C57D0`/`sub_001C5360`,
   `icall_count` past 2801, `[FILE] D:\data\game.cfg ...
   0x00000000`, `game_frames > 0` if the boot advances.
4. If the freeze persists after the exit-write, the loop is NOT
   exiting on the check's slots — the next log's `[SAMPLE]` and the
   hook call lines say where it actually is.

## Round 18 (2026-12-07) — the exit-write UNBLOCKS the game; a new SIGSEGV at guest VA 0x100000000 in sub_001D0EA0

### What the 13:59 log proves (APK from PR #2 run #288, head `4ca5cbe7`)

The unblock is real. `[57D0] in-flight exit written slot=0x00F7F9AC
bound=0x00000000 -> 0 counter=0x868C4D53 -> 0xFFFFFFFF (ok)` fired
at t≈+29-31s. Immediately after: worker #5 spawned for the FIRST
time in any log (host_tid=1012), then `[FILE] D:\data\game.xml`,
`version.xml`, `game.cfg` (twice) and `D:\DATA\LOADING\START.XSH`
(twice) all opened `0x00000000` — the round-11 D: case-insensitive
fix is now PROVEN for the data files too, not just `eaglrm.o`.
`icall_count` went from 2826 to `0x3627` (13863) at the crash —
~11,000 more icalls past the freeze. `game_frames` stayed 0; no
`D3D/NV2A synchronization installed` line yet.

### The crash

`FATAL NATIVE SIGNAL: B fault_addr=0x762C5F0000
fault_guest_va=0x100000000 si_code=2`, Android exit reason 2
status 11 (SIGSEGV), `pc=0x7647679294`, guest `edx=0xFFFFFFFF`,
`ecx=0x743BCC`, `eax=0x743BD0`, `esi=0x1D0E70`, `esp=0xF7F5B8`,
`icall_count=0x3627`.

**Method warning (do not repeat):** the first resolution of the
crash PC was WRONG. Resolving offset `0x23C9294` against the local
`.so` gave `sub_001D0DB0`, `recomp_0013.c:33701` — but that
instruction is `stur w8, [x29, #-0xc]` (a host stack store), which
cannot fault at `0x762C5F0000`. The local `.so` is the background
build, NOT the round-17 CI build: recomp code shifted **+0x7E4**
between them (measured via `sub_001C57D0`: round-17 CI offset
`0x230ADA0` from the hook-install log line vs local `0x230B584`),
because the background commit grew `native_entry.cpp` and the link
order (`moh_android` from `native_entry.cpp` first, then the static
recomp archive) shifts all recomp offsets. **Always measure the
shift via a known symbol before trusting a PC resolution against a
local `.so` from a different build.**

Corrected PC: `0x23C9294 + 0x7E4 = 0x23C9A78` → **`sub_001D0EA0`,
`recomp_0013.c:33787`**, instruction **`ldr w8, [x8, x9]`** — a
guest load with a full 64-bit index register (no `uxtw`). The
corrected backtrace (same +0x7E4, return addresses −1) is
`sub_000BF900` (`recomp_0005.c:64539`) → `sub_00134350`
(`recomp_0008.c:82960`) → `sub_000112B0` (`recomp_0000.c:602`) →
`sub_00011070` (`recomp_0000.c:133`) → `sub_00013840`
(`recomp_0000.c:7021`) → `sub_001EF4B9` (`recomp_0014.c:7508`).

### What sub_001D0EA0 was doing, and how the pointer was computed

`sub_001D0EA0` (game_render, cdecl, 3 stack args, `ret 12`) appends
a vertex to a buffer: it copies 16 bytes from a source pointer,
then 4 bytes from a second pointer and 8 bytes from a third,
advancing the write cursor at `[esi+0xA0]` by 28 and the count at
`[esi+0xA8]` by 1. The three source pointers are its stack
arguments, read as `[esp+0xC]` (arg3, 16 bytes), `[esp+0x10]`
(arg2, 4 bytes), `[esp+0x14]` (arg1, 8 bytes) — the function is
frameless (prologue pushes esi/edi only), so at the copy
`[esp+0xC]` is the third pushed argument.

The faulting line is `33787: ecx = MEM32(edx)` where `33786: edx =
MEM32(esp + 0xC)`. The disassembly confirms the chain: `edx` is
loaded from `[esp+0xC]` (guest esp + 0xC), stored to the edx TLS
slot (`__emutls_v.g_edx`, GOT #0x920), reloaded, and used as the
64-bit index in `ldr w8, [x8, x9]` with `x9` = guest-memory base
(`g_xbox_mem_offset`, GOT #0xad8). Guest `edx` at the crash is
**`0xFFFFFFFF` (-1)**. The effective host address is
base+0xFFFFFFFF = `0x762C5EFFFF`; the 4-byte load spans
`0x762C5EFFFF..0x762C5F0002`, crossing into the unmapped page at
`0x762C5F0000`, which the kernel reports as the fault address —
so `fault_guest_va=0x100000000` is a **page-boundary artifact**;
the real poison is **-1**, not an exact 2^32 overflow.

The caller `sub_000BF900` (`recomp_0005.c:64529-64539`) pushes a
VALID stack pointer for arg3 (`esp+0x10` evaluated at push time,
~0x00F7F5E0 — a pointer to a caller-local float struct), and the
callee's esp accounting is verified balanced (sub_001D0A30 is
`ret 0`, the sub_002DDEB0 tail chain is `ret 4`, the function
itself is `ret 12`), so the slot is clobbered to -1 between the
push and the read. The writer is **not provable statically** — same
garbage-data family as the round-13 garbage container count and
the heap corruption. No host thunk supplied the value (the args
are caller-computed stack addresses, not thunk returns).

### Fix: entry hook validates the three pointers, skips the emit on a bad one

`moh_1d0ea0_entry_hook` (PLT/GOT redirect, same installer pattern
as round 16; JUMP_SLOT for `sub_001D0EA0` verified in the local
`.so`, GOT 0x3940220, so all ~50 call sites are covered). At entry
(guest esp = E) it reads arg3=`[E+4]`, arg2=`[E+8]`, arg1=`[E+0xC]`
and validates each against the mapped guest range (`heapMem32`
reads: arg3 16 bytes, arg2 4 bytes, arg1 8 bytes; a -1 or any
unmapped pointer fails). If all are readable it calls the real
function. If any is bad it logs `[1D0EA0] SKIP bad arg ... ret=...`
and returns WITHOUT calling the real function, after emulating
the callee's `ret 12` epilogue (`g_esp += 16` — pop the return
address + 3 arguments; without this the caller's esp drifts 16
bytes per skipped call and its `[esp+...]` locals misalign).
Skipping leaves the vertex buffer consistent (cursor and count
untouched) and drops one vertex — a missing triangle, not a
corrupt stream. `RECOMP_1D0EA0_GUARD=0` skips the install (crash
as before, for A/B). No `sub_001D0EA0_enter` is added to
`recomp_manual.c`: an `_enter` hook cannot skip the call, and the
GOT hook is generation-independent. The first 8 calls log their
args (`[1D0EA0] entry hook call #N a3=... a2=... a1=... ret=...`),
so the next log names the caller passing a bad pointer.

### Hook-Q mystery (timeboxed)

The 13:59 log's `[57D0] entry hook call #1 Q=0x83978900 next=0
bound=0 (read-failed)` contradicts the spin (next=0 should return
immediately at line 5232). The hook now also logs the guest return
address (`ret=0x...`) on every call: if call #1's ret is not
`0x001C5D4D` (from `sub_001C58E0`), it is a different caller making
a legitimate early call, and the mystery is closed; if it IS
`0x001C5D4D`, the hook's Q read itself is wrong and the next round
digs there. The exit-write fixed the symptom regardless.

### What the next log should show

1. `[1D0EA0] entry hook installed: GOT slot 0x... (was ...) ->
   wrapper ...` — the hook is in.
2. `[1D0EA0] entry hook call #1 a3=0x... a2=0x... a1=0x...
   ret=0x000BFACB (ok)` — the first calls have valid stack
   pointers from `sub_000BF900`; a `bad-ptr` line names the bad
   arg and its caller.
3. `[1D0EA0] SKIP bad arg #1 a3=0xFFFFFFFF ... ret=0x000BFACB
   (total skips N)` — the guard firing on the crash's pointer, if
   it recurs. If it fires once and the game proceeds, it was a
   one-off stale slot; if it fires on every call, the writer is
   systematic and the next round hunts it with the logged ret
   addresses.
4. `icall_count` past 13863, `D3D/NV2A synchronization installed`,
   `game_frames > 0` if the boot advances; or the next crash's
   faulting function if it crashes again.
5. `[57D0] entry hook call #N ... ret=0x...` — the ret address
   resolves the hook-Q mystery (see above).

## Round 19 — new freeze in sub_000BF900's vertex loop (14:44 log, 1013 s in background)

### What the log proves

- **Background mode works.** 1013 s run, surface loss at ~t=620 s
  ("Renderer: surface loss reported; detach queued") with reattaches
  queued, NO "Runtime: shutdown requested", NO crash, NO exit records.
  The game kept its state across backgrounding (icall_count preserved
  at 13802). First 1000 s+ run.
- **The round 17 exit-write fired again** (`[57D0] in-flight exit
  written ... counter=0x84C13E41 -> 0xFFFFFFFF`), worker #5 spawned,
  `D:\data\game.xml` / `version.xml` / `game.cfg` / `START.XSH`
  opened, then icall went 2785 -> 13800 -> 13802 and FROZE there
  from t≈+33 s to t=+1013 s (101 heartbeats at 13802).
  `render_frames` stayed 641 the whole run; `game_frames=0`.
- **57D0 hook-Q mystery — RESOLVED.** `[57D0] entry hook call #1
  Q=0x83978900 next=0x00000000 bound=0x00000000 ret=0x001C5D4D
  (read-failed)` — ret=0x001C5D4D IS the real call site in
  `sub_001C58E0`, so the hook saw the real Q; "read-failed" means
  `heapMem32` could not read `MEM32(Q)` at 0x83978900. That address
  is in the **contiguous window** (0x80000000-0x83FFFFFF,
  `MmAllocateContiguousMemory` blocks — same 0x839xxxxx family as
  the heap CS lock 0x83912EF0 and the old `alloc_heap` 0x839EC6C0),
  and `heapMem32`'s range check only allowed base RAM
  (`va < xbox_GetMappedSize()` = 64 MB). The window is mapped at
  the SAME host offset (`xbox_memory_layout.c`: `contig_native =
  XBOX_CONTIG_BASE + g_memory_offset`), so `va + offset` already
  reaches it — only the check was wrong. Fixed in round 19 (see
  below); the hook will now log the real next/bound.
- **The 1D0EA0 -1 poison did NOT recur.** 8 ok calls (valid stack
  args a3=0x00F7F660...0x00F7F530, ret=0x000BFACB), then exactly 8
  SKIP lines with a3=a2=a1=0x00000000 ret=0x00000000, then no more
  `[1D0EA0]` lines (both log caps reached at 8). The all-zero SKIPs
  are the guard firing on the render thread with a trashed guest
  esp (see below): with g_esp ≈ 0, the hook reads args from guest
  addresses 0/4/8/12, which are zero. The skip path's `g_esp += 16`
  is safe here: it only ever touches g_esp, and BF900's epilogue
  restores esp from ebp (`esp = ebp`, recomp_0005.c:64562), so any
  drift is discarded on return; the epilogue also self-heals the
  trashed esp itself.
- **Heartbeat esp is the live render-thread g_esp** (read through
  the captured `g_hb_esp` pointer, `native_entry.cpp`), not a stale
  value: esp=0x00000004 / 0x00000008 / 0xFFFFFFF8 during the freeze
  are push/pop steps around zero (PUSH32 = esp-4, POP32 = esp+4),
  i.e. the guest stack pointer really is trashed to ≈ 0 and the
  thread keeps pushing/popping at guest addresses 0-0x100 (mapped
  zero page). The writer of the trash is **not proven statically**
  (candidates examined: the 1D0EA0 skip path is balanced on a genuine
  call; the 57D0 exit-write wrote once to a dead stack slot before
  the unblock, while esp was healthy afterwards; the surface detach
  is only queued, never processed, while the guest never presents).
  The trash does not need its own fix: BF900's epilogue restores esp
  from ebp, so exiting the loop fixes it.
- **The heap auditor's "+127 corrupt bins" is a FALSE positive.**
  `blocked_cs` had moved to 0x00382804 (a
  `KeWaitForMultipleObjects` lock), so the derived heap base
  0x00382284 is not a heap. Gated in round 19 (see below).

### The spin: sub_000BF900's vertex loop over a garbage count

86 of 100 `[SAMPLE]` lines name `sub_00137950+0x2A1C` (file offset
0x19D8E34; .so shift measured via `sub_001C57D0` is +0x20, so
shift-corrected it is recomp_0008.c:90825, the return site just
after `PUSH32(esp, 0x00137EE8); RECOMP_ABI_CALL(0x000BF900,
sub_000BF900)` at lines 90827-90830). The rest name
`sub_000BF900` at host offsets 0x6E0-0x1C38, with direct PC hits
at the loop head (recomp_0005.c:64428) and the back-edge (64543).
The thread cycles BF900's loop (loc_000BF970-000BFACB,
recomp_0005.c:64424-64541):

- `ebx = MEM32(ebp+0xC)` (arg2, the vertex count), checked
  signed-<= 0 at entry (64404-64408, loc_000BF93B);
- body builds one vertex on the stack, calls `sub_002BEC1D`
  (conditionally, twice) and `sub_001D0EA0` (the vertex append);
- back-edge `esi += 0x18; ebx--; if (ebx != 0) goto loc_000BF970`
  (64541-64548).

`ebx` is the TLS global `g_ebx` (recomp_types.h:1365), loaded once
before the loop; the body never uses it except the decrement, and
neither callee clobbers it (`sub_001D0EA0` never touches ebx,
recomp_0013.c:33727-33845; `sub_002BEC1D` PUSHes/POPs it,
recomp_0017.c:144784/144933). So the loop runs exactly arg2 times
and a garbage arg2 in the billions grinds for thousands of seconds
— the same family as the round 13 garbage container count.
`icall_count` is frozen because the loop makes only direct calls
(`RECOMP_ABI_CALL`); the heartbeat's `blocked_caller=0x001EFE55` /
ord 158 is STALE (pre-freeze kernel call) — trust the sampler.

`last_icall=0x6C000000` is a stale garbage vtable target, not the
spin: `RECOMP_ICALL_SAFE_AT` records the target and increments
`icall_count` per attempt even when the target fails
`RECOMP_ICALL_IS_CODE` (then it restores esp and sets eax=0), and
the count went 13800 -> 13802 across the two failing attempts
(target 0, then 0x6C000000) and never moved again — so no icall has
been attempted since, and the thread is in pure guest code. The
two failures are consistent with `sub_00137950`'s tail icalls
(`_icall_target = MEM32(edx + 0x28)` / `MEM32(edx + 8)`,
recomp_0008.c:90837-90844) reading a garbage vtable; the exact slot
is not needed for the fix.

### Fix

- **Entry hook** `moh_bf900_entry_hook` (PLT/GOT redirect via the
  new shared installer `moh_install_got_hook`, factored from the
  round 16/18 installers which stay untouched; JUMP_SLOT for
  `sub_000BF900` verified in the local `.so`, GOT 0x3939768). At
  entry (guest esp = E) arg2 is `[E+8]` — the prologue reads it as
  `MEM32(ebp+0xC)` with ebp = E-4 — so the wrapper rewrites the
  stack slot before the prologue reads it, capping the CURRENT
  call's loop. Cap `RECOMP_BF900_MAX_COUNT` (default 65536, 0
  disables both the cap and the exit-write). First 8 calls log
  a1/a2/a3/ret. `RECOMP_BF900_GUARD=0` skips the install.
- **In-flight exit-write** in the heartbeat: when frozen and the
  sampler names `sub_000BF900` / `sub_00137950` /
  `sub_001D0EA0`, write 1 to the render thread's `g_ebx` through
  the captured `g_hb_ebx` pointer, so the loop exits at the next
  back-edge (1-- -> 0). Repeated every frozen beat (the render
  thread's `ebx--` can race the write; a beat inside
  `sub_002BEC1D` is undone by its POP and retried). If the thread
  is in `sub_00137950`'s tail when a beat fires, ebx is only a
  flag byte there (LO8(ebx) != 0 skips two vtable icalls) — setting
  it to 1 skips those two calls once, a bounded side effect
  against an infinite freeze. A `[BF900] frozen ebx=... arg2=...
  (1D0EA0 calls=N skips=M)` line (once per freeze) names the live
  counter, the original arg2 and the hook totals.
- **`sub_000BF900_enter`** added to `source/mygame/src/
  recomp_manual.c` and `android/app/src/main/cpp/
  recomp_android_game_hooks.c` (same cap) for the next
  regeneration.
- **Contig-aware `heapMem32`/`heapMem8`/`heapMem32Write`**: the
  range check now also accepts the contiguous window
  (0x80000000-0x83FFFFFF), same check as `fence_readable()` and
  `moh_guest_dword_readable()`. This repairs the 57D0 hook's Q
  read and the 1D0EA0 guard's validation for contig pointers.
  RAM mirrors (0x04000000-0x73FFFFFF) are still rejected: a
  mirror view that failed to map would fault the calling thread.
- **Heap-audit gate**: a derived heap base is audited only if its
  bin-0 head is self-consistent (empty bin points at itself, or a
  node inside the heap); the first accepted base is cached and
  only it is audited afterwards.

### What the next log should show

1. `[BF900] entry hook installed: GOT slot 0x... (was ...) ->
   wrapper ...` — the hook is in.
2. `[BF900] entry hook call #1 a1=0x... a2=0x... a3=0x...
   ret=0x... (ok|over-cap)` — the live vertex counts; an
   `over-cap` line names the garbage count.
3. `[BF900] frozen ebx=0x... arg2=0x... (1D0EA0 calls=N skips=M)`
   and `[BF900] in-flight exit written ebx=0x... -> 1` — the
   exit-write firing on the grinding call.
4. `[57D0] entry hook call #1 Q=0x83978900 next=0x... bound=0x...
   ret=0x001C5D4D (ok|over-cap)` — the Q read now succeeds through
   the contig window; no more `read-failed`.
5. `icall_count` past 13802, `D3D/NV2A synchronization installed`,
   `game_frames > 0` if the boot advances; or the next spinning
   function if it freezes again.
6. No `[HEAP] ... (+127 more corrupt bins)` line for a non-heap
   base.

## Round 20 (2026-12-07) — the round 17 crash is BACK, deterministically, through the round 18 guard

### What the 15:44 log proves

- The crash is a deterministic repeat of the round 17 crash:
  `icall_count=0x3627` (13863), eax=`0x743BD0` ecx=`0x743BCC`
  edx=`0xFFFFFFFF` ebx=`0x0` esi=`0x1D0E70` edi=`0x0`
  esp=`0xF7F5B8`, same icall ring. The game reaches exactly the same
  point and crashes the same way; the -1 poison is reproducible.
- The call went THROUGH the guard and the guard passed it:
  shift-corrected backtrace (+0x30) is `sub_001D0EA0`
  (`recomp_0013.c:33787`) <- `sub_000BF900`
  (`recomp_0005.c:64539`) <- `sub_00137950`
  (`recomp_0008.c:90825`) <- `moh_1d0ea0_entry_hook`
  (`native_entry.cpp:846`) <- `moh_bf900_entry_hook`
  (`native_entry.cpp:1298`). No `[1D0EA0]` SKIP line; only 3 ok calls
  (a3=`0x00F7F660`/`0x00F7F638`/`0x00F7F60C`, ret=`0x000BFACB`).
  The missing 4th call line is most plausibly lost to stdio
  buffering on crash (the hook logs the first 8 calls before
  validation; the FATAL line is written through a path that bypasses
  the stdio buffer).
- The BF900 hook saw a sane count: a2=`0x00000004`. The BF900 loop
  is fine; the crash is inside 1D0EA0's vertex copy.
- The 57D0 hook now reads real values (round 19 `heapMem32` fix
  proven): Q=`0x83978900` next=`0x838D4A00` bound=`0x00000230`
  (560, sane), list no longer empty (n=1). `render_frames` 1769.

### What `[esp+0xC]` at line 33786 really is

- Round 18 claimed the prologue is frameless and the args are
  `[esp+0xC]`/`[esp+0x10]`/`[esp+0x14]`. That is REFUTED: the
  prologue pushes `esi` (line 33736) then `edi` (line 33745), so at
  `loc_001D0F19` esp = E-8 (E = entry esp) and `[esp+0xC]` =
  `[E+4]` = the FIRST stack argument (cdecl arg1, the 16-byte source
  pointer = S+0x10 in BF900's frame). The hook's labels are swapped
  relative to cdecl (it calls `[E+4]` "a3"), but its per-slot
  validation is correct: it DOES validate the faulting slot's
  pointee (`heapMem32(a3)` and `heapMem32(a3+12)`). `#define esp
  g_esp` (`recomp_types.h:1364`), so the hook reads the true guest
  esp; "hook reads a different esp" is refuted.
- The crashing call is the 4th BF900-loop call, the FIRST to take
  the counter==0 (buffer realloc) path. PROVEN by the crash
  registers: eax=`0x743BD0` = new buffer `0x743BC4` + 0xC (cursor)
  and ecx=`0x743BCC` = buffer + 8 (`[esi+0xA4]`), both computed in
  the realloc path (`loc_001D0EC6`-`loc_001D0ED2`). In the
  counter!=0 path ecx would be the limit `MEM32(0x37EDC0)` or esi
  (`0x1D0E70`). Calls #1-3 (counter!=0 path, no realloc) succeeded.

### Why the guard passed the call

- Between the hook's entry validation and the faulting load, the
  function calls `sub_002DDEB0` (realloc, `recomp_0013.c:33760`),
  and that call does NOT restore guest esp. `sub_002DDEB0` pushes 0
  + retaddr and calls `sub_002E4780`, whose epilogues return esp
  4-20 bytes below entry (fall-through leaks 4; its three
  tail-call exits `0x002E4909`/`0x002E4908`/`0x002E4898` are
  UNRESOLVED STUBS in `recomp_stubs_unresolved.c` doing a bare
  `g_esp += 8` without restoring the frame), then tail-calls
  `sub_002DE380` (`ret 4`, pops only 8). `sub_001D0EA0` resumes at
  `loc_001D0ED2` with esp below E-8 -- and there is NO esp
  correction between the call and `loc_001D0F19`
  (`recomp_0013.c:33760-33787`) -- so the block reads SHIFTED slots,
  not the hook-validated `[E+4]`/`[E+8]`/`[E+12]`. The entry hook
  cannot see this: it runs before the realloc call. The exact leak
  is path-dependent through `sub_002E4780`, so the exact shifted
  slot holding -1 is not pinned statically; the mechanism (esp shift
  in the realloc path -> wrong slot -> -1) is the only one consistent
  with the hook passing a correct entry validation, the crash
  occurring only on the first realloc-path call, and the proven esp
  imbalance in the 2DDEB0 chain.
- The 8 all-zero `[1D0EA0]` SKIP calls in the 14:44 log are the same
  family: the guard firing with destroyed guest esp (~0).

### Fix: `sub_002DDEB0` esp-restoring wrapper (not a wider skip)

- New GOT wrapper `moh_2ddeb0_entry_hook` (via the shared
  `moh_install_got_hook`; JUMP_SLOT verified in the local `.so`).
  All four `sub_002DDEB0` call sites push 1 arg + retaddr and do no
  post-call cleanup, so a balanced callee returns esp = entry+8.
- Two halves, both only corrective:
  1. **esp**: after the real call, if `g_esp < entry+8`, force it
     back to `entry+8` (fix a leak; never reduce esp). This makes
     `loc_001D0F19` read the correct, hook-validated slots.
  2. **arg slots**: the callee chain's shifted esp can also
     OVERWRITE the caller's `[E+4]`/`[E+8]`/`[E+12]` (=
     `[entry+20]`/`[entry+24]`/`[entry+28]`). Save them at entry
     and restore any that changed -- they are the caller's own
     read-only inputs (already validated by the entry hook) and the
     callee has no business writing them.
- The first 8 calls log `[2DDEB0] call #N entry=... exit=...
  espFix=+N slotsRestored=M [slot+0x.. old->new]`, which proves in
  the next device log whether the leak/overwrite is real and how big
  it is. Gated on `RECOMP_1D0EA0_GUARD` (same switch as the 1D0EA0
  guard). No `sub_002DDEB0_enter` in `recomp_manual.c`: the wrapper
  does not depend on regeneration, and an `_enter` hook cannot fix
  esp after the call. Windows untouched; no XBE/assets/generated
  code.

### What the next log should show

1. `[2DDEB0] entry hook installed: GOT slot 0x... (was ...) ->
   wrapper ...` — the wrapper is in.
2. `[2DDEB0] call #N entry=0x... exit=0x... espFix=+N
   slotsRestored=M ...` — the leak/overwrite, measured live. An
   `espFix=+0` with `slotsRestored=0` on the crashing call would
   refute this mechanism and point at a pure overwrite outside the
   2DDEB0 call.
3. No `[1D0EA0] SKIP` needed for this poison (the wrapper prevents
   it); if a SKIP does appear, it names a different bad pointer.
4. `icall_count` past 13863, `D3D/NV2A synchronization installed`,
   `game_frames > 0` if the boot advances.

## Round 21 -- BF900 loop counter clobbered by sub_002E4780 stub exits

### What the 16:19 log proved (round 20's fix, measured live)

- `[2DDEB0] call #1 entry=0x00F7F630 exit=0x00F7F610 espFix=+40
  slotsRestored=0`, calls #2-8 `entry=0x00F7F630 exit=0x00F7F60C
  espFix=+44 slotsRestored=0`. The esp leak is real (40-44 bytes,
  larger than round 20's 4-20 estimate), the wrapper corrects it,
  slots were NOT overwritten (pure esp leak).
- The -1 crash did NOT recur: no FATAL, no crash marker, no exit
  records.
- New freeze: icall_count 2791 -> 13841, frozen from t~+41.8s to
  t~+102.4s. render_frames frozen at 1274, game_frames=0.
  Registers change between beats (executing guest code, not stuck at
  one PC). Samples oscillate between the three hooks
  (moh_1d0ea0_entry_hook+0x344, moh_2ddeb0_entry_hook+0x1B0,
  moh_bf900_entry_hook+0x284) -- inside the BF900 -> 1D0EA0 ->
  2DDEB0 chain. The 1D0EA0 sample PC resolves (shift +0x30) to
  recomp_0013.c:33805, inside loc_001D0F19, the copy block after the
  2DDEB0 call.
- The freeze's call was invisible: only BF900 call #1 logged
  (a2=4, sane) and the 8 logged 1D0EA0 calls all had identical args
  (a3=0x00F7F660 a2=0x00F7F65C a1=0x00F7F690, ret=0x000BFACB) --
  expected with a stable esp (the args are pointers into BF900's own
  stack frame), and now a confirmation of the round 20 fix rather
  than a stuck loop.

### Mechanism: sub_002E4780 destroys the loop counter (and 1D0EA0's esi)

- `sub_000BF900`'s vertex loop (`recomp_0005.c:64424-64541`) is
  counted by ebx (TLS global g_ebx), loaded once from arg2 (=4,
  sane) and decremented per iteration; it exits only when ebx hits
  0. Each iteration calls `sub_001D0EA0`, whose realloc path calls
  `sub_002DDEB0`, which calls `sub_002E4780`.
- `sub_002E4780` (`recomp_0021.c:5383`) PUSHes ebx/esi/edi/ebp,
  then overwrites ebx with the D3D state flags word
  MEM32(0x2E90A8) and uses esi/edi/ebp as scratch. Its normal
  epilogue (`loc_002E4888`, recomp_0021.c:5562) POPs them all back
  -- but ALL THREE early exits go through the unresolved stubs
  `sub_002E4909` / `sub_002E4908` / `sub_002E4898`
  (`recomp_stubs_unresolved.c:212-214`), which do only `g_esp += 8`
  and never POP anything. So on every early exit the caller sees
  ebx = the flags word (or 0, on the 2E4898 path) instead of its loop
  counter, and the BF900 loop can never reach 0: ebx is
  re-randomized on every iteration. The heartbeat's eax values
  cycling through 0x40000000 (bit 30, tested by 2E4780's
  `test ebx, 0x40000000`) are consistent with ebx holding the flags
  word.
- The same clobber destroys `sub_001D0EA0`'s esi (its buffer-object
  pointer, g_esi): the counter++ at [esi+0xA8] lands on a garbage
  object, which is why the counter reads 0 at every 1D0EA0 entry and
  every call takes the realloc path (8/8 logged 2DDEB0 calls).
- Round 19's claim that "neither callee clobbers ebx" is corrected:
  it checked `sub_001D0EA0`'s own code but did not follow the call
  chain into 2DDEB0/2E4780. Round 20 fixed only the esp half of the
  same stub bug; the register half is this round.

### Fix: sub_002E4780 callee-saved-register wrapper + dead-gate repair

- New GOT wrapper `moh_2e4780_entry_hook` (via the shared
  `moh_install_got_hook`; JUMP_SLOT verified in the local .so, GOT
  0x3949ba8). All 4 call sites reach it through the PLT. It saves
  the caller's ebx/esi/edi/ebp before the real call and restores
  them after -- exactly what the original x86 function does on its
  normal path, and what every caller already assumes (the callers
  PUSH/POP these registers around the call). eax/ecx/edx are
  caller-saved and deliberately NOT restored. esp is forced back to
  entry+8 if below it (ret 4, 1 arg -- same rule as the 2DDEB0
  wrapper; the +40/+44 leak is mostly this function's stub exits).
  No call is suppressed and no argument is rewritten; the wrapper
  only enforces the callee-saved ABI the recompiler's stubs break.
  First 8 calls log `[2E4780] call #N entry=... exit=...
  espFix=+N regsRestored=N ebx=<clobbered>-><restored>
  esi=<clobbered>-><restored>`, which measures the clobber live.
  Gated on `RECOMP_1D0EA0_GUARD`. No `sub_002E4780_enter` in
  `recomp_manual.c`: an `_enter` hook cannot restore registers
  after the call. Windows untouched; no XBE/assets/generated code.
- Second bug fixed in the same round: the round 19 BF900
  in-flight exit-write gate in the heartbeat never fired in the
  16:19 log -- it matches `sampleFunc` against
  `sub_000BF900`/`sub_00137950`/`sub_001D0EA0`, but the sampler's
  frameLR now names the GOT wrappers (`moh_bf900_entry_hook`,
  `moh_1d0ea0_entry_hook`, `moh_2ddeb0_entry_hook`), so the gate
  never matched and no `[BF900] frozen` / `[BF900] in-flight exit
  written` line appeared. The gate now accepts the three wrapper
  names too. `moh_2e4780_entry_hook` is deliberately NOT in the
  gate: 2E4780 has 4 call sites, 3 in other D3D functions, so its
  name alone does not prove the BF900 loop. The 57D0 gate got the
  same one-name fix (`moh_57d0_entry_hook`; 57D0 has a single call
  site, so the name proves the location).
- `bf900DiagLogged`/`bf900ExitLogged` are now reset when a freeze
  ends, so the `[BF900] frozen` line is per freeze episode, not
  per boot -- a new freeze after an unblock logs its own live
  ebx/arg2 again.

### What the next log should show

1. `[2E4780] entry hook installed: GOT slot 0x... (was ...) ->
   wrapper ...` -- the wrapper is in.
2. `[2E4780] call #N entry=0x... exit=0x... espFix=+N
   regsRestored=N ebx=0x...->0x... esi=0x...->0x...` -- the
   clobber, measured live. `regsRestored=0` with ebx/esi unchanged
   would mean the normal epilogue ran and this mechanism is not
   the freeze.
3. `[BF900] frozen ebx=0x... arg2=... (1D0EA0 calls=N skips=M)` --
   the freeze's own call, now visible (gate fixed). A small,
   counting-down ebx means the loop is terminating.
4. `icall_count` past 13841, `D3D/NV2A synchronization installed`,
   `game_frames > 0` if the boot advances; or the next spinning
   function if it freezes again.

## Round 22 -- frame limiter spins on vblanks that never arrive (17:02 log, 122 s)

- Round 21 proven live: `[2E4780] call #1 ... espFix=+20
  regsRestored=3 ebx=0x8000->0x4 esi=0x4000->0x83917D80`,
  calls #2-4 `ebx=0->3, 0->2, 0->1` -- the BF900 loop counted
  down 4,3,2,1 and COMPLETED. All 4 logged 1D0EA0 calls (ok). No
  crash, no `[BF900] frozen` (the loop finished, so the gate never
  needed to fire). `[2DDEB0] call #3/#4 espFix=+20` (smaller than
  round 20's +40/+44: the 2E4780 wrapper now fixes esp too).
- New spin: 5 samples name frameLR `sub_000137C0+0xC`; one direct
  PC hit resolves (shift +0x30) to `game_patch_000137C0+0x478` =
  `game_patches.c:302`, inside `loc_000137E0` -- the limiter's
  spin: `edx = MEM32(0x38DC8C) - MEM32(0x38DC6C); if (edx <
  MEM32(0x3727D4)) goto loc_000137E0`. It spins until 2 vblanks
  pass since the last frame. `0x38DC8C` advances ONLY in
  `game_vblank_callback` (sub_00013130, game_patches.c:184),
  reached only by indirect call from the D3D vblank DPC.
  `render_frames` frozen at 768, `game_frames=0`,
  `stack_ret=0x00137EE8`.
- Why no vblank ever arrives (kernel_bridge.c, all three links
  are needed and the first is already broken on Android):
  1. The paced 60 Hz schedule runs ONLY on the kernel timer
     thread (`kernel_timer_loop_ns` -> `kernel_vblank_tick_ns` ->
     `kernel_vblank_raise`), and the timer thread is created
     ONLY by the title's first `KeSetTimer/KeSetTimerEx`
     (`kernel_set_timer`, the sole `CreateThread` site). No
     timer set, no thread, no schedule, no DPC draining.
  2. A raise also needs the NV2A ISR connected
     (`xbox_GetConnectedInterrupt(NV2A_VECTOR=3)`) and
     `PCRTC_INTR_EN_0`'s vblank bit set ("D3D enables the vblank
     interrupt once it has connected its ISR. Until then the
     hardware raises nothing").
  3. On raise, the ISR queues the DPC, which runs on the timer
     thread (or the gate holder at a safe point); the game's DPC
     routine then calls the registered callback 0x13130, and
     only then does `0x38DC8C` advance. The vblank-ack thread
     itself starts on the first vblank (INIT_ONCE), so it never
     starts either.
  The `[NV2A]` stderr lines cannot confirm any of this on
  device: stderr is not captured in `moh-runtime.log`.
- The icall climb (~1640/s, 16978 -> 158906 over ~87 s) is NOT
  the render thread: `g_icall_count` and the icall ring are
  GLOBAL (shared trace), and the render thread is parked in the
  limiter (constant esp 0x00F7F6B0, eax=0, ecx=3, edx=0). The
  icalls come from the game's worker threads polling in kernel
  wait loops: `sub_001ED659` (recomp_0014.c:782) re-waits
  `NtWaitForSingleObjectEx` on STATUS_TIMEOUT (0x101), and
  `sub_001EFE34` (recomp_0014.c:9740) re-waits
  `KeWaitForMultipleObjects` on error -- each iteration costs
  ~4 icalls (EnterCS + wait + LeaveCS + ...), ~400 iterations/s
  matches the ~400/s `cs_enters` climb. Harmless polling, not
  the freeze.
- Also proven in this log: the game never called
  `D3D_BlockOnTime` -- `sub_002DE0C0_enter` HAS a call site in
  the generated code (recomp_0020.c:31399-31400) yet no
  install/bail line ever appeared, so the D3D/NV2A sync
  installer (gated on the first BlockOnTime) never ran. It is
  gated on a call the game makes only after the limiter
  returns, not on the vblank chain.
- Fix (this round, `native_entry.cpp` only): default
  `RECOMP_FPS=61` in the Windows-parity table (only when
  unset). The limiter's existing host-clock path
  (`patch_fps`/`patch_tick`, game_patches.c:197-224) paces on
  `QueryPerformanceCounter`, which is real on POSIX
  (`CLOCK_MONOTONIC`, win32_compat.c:1395) -- the PC port's own
  proven fallback for >60 Hz displays. 61 is the smallest
  value the patch accepts (`n <= 60` is off) and paces at
  ~60 fps, like the Windows default (`RECOMP_60FPS=1`).
  An explicit `RECOMP_FPS`/`RECOMP_60FPS` overrides it;
  `RECOMP_FPS=0` restores vblank pacing. Real vblank delivery
  is NOT repaired here -- the timer-thread gate is still
  open -- because no device evidence yet says which of the
  three links is broken, and the game must advance first.
- Diagnostics (same round, heartbeat only): the heartbeat now
  logs `vblank=%u` (`xbox_VblankCount()`, the runtime's raised
  count) and `game_vb=%u` (`MEM32(0x38DC8C)` via `heapMem32`).
  Next log: `vblank=0` + `game_vb` frozen means raises never
  happen; `vblank>0` + `game_vb` frozen means raises happen
  but the callback never fires; both advancing means real
  vblanks work once the game moves.

### What the next log should show

1. `[GAME] frame limiter on a 61 Hz host clock` is stderr-only
   (logcat), so do not expect it in the ZIP. Instead: the
   limiter returning -- `game_frames > 0`, `render_frames`
   advancing past 768, `icall_count` past 158906.
2. `vblank=%u game_vb=%u` on the heartbeat lines -- the vblank
   chain's live state (see above for how to read it).
3. `D3D/NV2A synchronization installed` once the game reaches
   its first `D3D_BlockOnTime`, or the next spinning function
   if it freezes again.

## Round 23 -- limiter returns (game_frames 0 -> 3), then the allocator spins on its bin-0 free list (17:40 log, 552 s)

- Round 22 PROVEN live: `game_frames` went 0 -> 3 at t=+27.6 s
  (4 heartbeats at 0, then 56 at 3) -- the limiter returned 3 times
  on the host clock, the first non-zero `game_frames` ever. The game
  ran 552+ s with no crash (session ended when the ZIP was taken).
- New freeze, t=+27.6 s to t=+552.9 s (525 s), completely frozen:
  `icall_count=13925`, `cs_enters=1019` / `cs_leaves=1018` (one
  unmatched enter -- the thread HOLDS the heap lock),
  `holder_tid=1003`, depth=1, `blocked_caller=0x001F2D1A` (return
  after the heap-lock Enter inside `sub_001F2CC5`),
  `blocked_ord=277` (`RtlEnterCriticalSection`),
  `blocked_cs=0x00F81610`, `stack_ret=0x002BEDA2, 0x00268AD5`.
  Registers frozen: `esp=0x00F7F1D4 eax=0x00000000
  ecx=0x00F81180 edx=0xFFFFFFFD`. Samples put the PC in
  `sub_001F2CC5+0x3400` (file offset 0x1F3D110) and `+0x3328`
  (0x1F3D038), frameLR `sub_002BED7C+0x2F4` (0xA4AC44) -- the
  allocator's bin search walk, same family as rounds 10-11. The
  call chain (`002BED7C <- 00268AD5 <- ...`) matches the original
  round 3-6 frozen malloc chain.
- Spin location, resolved against the local Round 22 `.so` after
  measuring the shift via a known symbol (sample line 161,
  `sub_001C57D0+0xC7C` file offset 0x230FCE4, so device
  `sub_001C57D0` = 0x230F068; local .so 96,011,976 bytes, shift
  +0x30): `recomp_0014.c:20633-20640`, the SECOND bin-0 search
  walk `loc_001F3117`-`loc_001F312C` in `sub_001F2CC5`. The walk:
  start at bin-0 head's flink; while node != head: if requested
  size (LO16(edx)) <= block header size (MEM16(node-8)) exit;
  else node = MEM32(node) (follow flink). No bound, no exit on a
  corrupt link. All three bin-search walks in the function start
  at `ebx+0x180` (bin-0 head): `loc_001F3031`, `loc_001F3109`
  (the spinning one), `loc_001F3240`. The second walk is entered
  from `loc_001F3095` when the remainder size LO16(edx) >= 0x80
  (request >= 2048 bytes), on the heap-grow path after
  `sub_001F2470` returned a region (`[ebp-56]` already holds the
  grown block, line 20412) -- so the walk's result only affects
  bookkeeping; the malloc returns the grown block once the walk
  exits.
- WRONG HEAP BASE -- the round-7..22 auditor derived
  `heap = blocked_cs - 0x580` (0x00F81090), but the allocator
  passes `MEM32(heap+0x580)` as the CS argument
  (`loc_001F2D0E`), so the true base B satisfies
  `MEM32(B+0x580) == blocked_cs`. In this log the only slot in
  the dumped region holding 0x00F81610 at a +0x580 offset is
  0x00F81580, so the true base is **0x00F81000**, 0x90 lower.
  Supporting evidence: frozen heartbeat `ecx=0x00F81180` =
  true heap +0x180 (the bin-0 head the walk loads at
  `loc_001F3109`). Consequence: the "bins 110-114 corruption"
  was an artifact of the wrong base (auditor bin N = true bin
  N+18; the auditor's bin-110 head IS the true heap's lock
  slot, its flink the CS address; the auditor's bin 110-114
  "corruption" is the lock/region area, not free lists). The
  true bin-0 head is 0x00F81180 with one node at 0x00F83418
  (from the `[HEAP-HEAD]` dump row at heap+0xF0: flink=blink=
  0x00F83418); true bins 1-17 and 18-127 are self-pointing
  (empty) as dumped. The `0x0003118D` flink value (stable since
  round 7) sits at 0x00F811C0, the true heap's bin-8 head. The
  `[HEAP-STATE]` line never changed during the freeze (bin0
  flink stayed 0x00F81210, lock slot stayed 0), refuting round
  11's "heap mutated between beats" hypothesis for this log.
  The true bin-0 node's flink and size header at freeze time
  are NOT in the log (the auditor dumped the wrong base) --
  the repair below traces them live instead.
- ALLOC GATE BUG: `sampleFunc` is set only from the frame LR
  (or x30 fallback), never from the PC -- so it reads
  `sub_002BED7C` (the allocator's caller) and the round-12 gate
  (`strcmp(sampleFunc, "sub_001F2CC5")`) never fires, which is
  why this log has no `alloc_heap`/`alloc_size`/`alloc_flags`
  fields even though every sample PC is inside `sub_001F2CC5`.
- Fix (this round, `native_entry.cpp` + `heap_audit.{c,h}` only;
  Windows untouched):
  1. `moh_heap_resolve_base`: find the true base by the
     lock-slot invariant -- scan outward from the naive
     candidate in 0x10 steps up to +-0x1000 for a base whose
     +0x580 slot holds blocked_cs; 0 when no slot does (then
     blocked_cs is not a heap lock and nothing is audited --
     this also kills the round-19 false-positive class more
     robustly than the bin-0 check alone). The auditor now
     uses the resolved base, keeps the bin-0 plausibility
     check as a second validation, and logs `[HEAP-BASE]` once
     when the resolved base differs from the naive candidate.
     The `[HEAP-STATE]` line and the one-time `[HEAP-HEAD]` /
     `[HEAP-BINS]` dump now read the TRUE heap, so the next
     log's dump shows the real header (0x00F81000..0x00F81180)
     and the true region list (head slot 0x00F81038, not
     0x00F810C8).
  2. Alloc gate: `logSample` now also records the PC's own
     function (`samplePcFunc`, from `dladdr(pc)`); the gate
     accepts either the frameLR or the PC function naming
     `sub_001F2CC5`.
  3. Bin-0 repair (`moh_heap_repair_bin0`, `heap_audit.c`):
     on a frozen beat (frozenSamples >= 3) with the sampler
     naming the allocator and the repair switch on
     (`RECOMP_HEAP_REPAIR`, default 1; `=0` disables), trace
     the TRUE bin-0 list from its head with a bounded visited
     set (512 nodes) and cut the first bad flink back to the
     head -- out-of-heap, misaligned, unreadable, pointing at
     the heap lock, closing a cycle not containing the head, or
     a list longer than 512 nodes (the walk bound as a
     backstop). One 4-byte write to a slot the trace validated
     as a list node; the heap lock (heap+0x580) is NEVER
     written -- a flink pointing at it is cut at the node that
     points at it. Once per freeze episode: the guest only
     reads flinks, so repeating the write is pointless, and a
     still-frozen next log then proves the spin was NOT a bin-0
     list defect instead of masking it. Logs `[HEAP-REPAIR]`
     with bin/node/old-value. A bailed malloc is not harmed:
     the walk exits to the head and the allocator proceeds to
     its normal return with the grown block already in
     `[ebp-56]`; the repair never returns a corrupt block, it
     only removes a link the allocator could not have followed
     to a valid block. Host tests: 78/78 (56 existing + 22 new:
     resolve-base naive/regression/no-lock, repair well-formed
     / self-cycle / out-of-range 0x0003118D / flink-to-lock
     with the lock untouched / empty bin).
- vblank side-observation (NOT the freeze): heartbeat `vblank=`
  climbs at ~60/s (120 -> 32123) but `game_vb=0` the whole run
  -- raises happen, the game's callback (0x38DC8C) never fires.
  The D3D ISR/DPC chain is still broken. Recorded for a later
  real-vblank repair; the immediate blocker is the allocator
  spin, and the limiter no longer needs vblanks.

### What the next log should show

1. `[HEAP-BASE] heap=0x00F81000 ...` on the first beat the heap
   is known, and `[HEAP-STATE]` naming the true bin-0 flink
   (expect 0x00F83418) and the true lock slot (expect
   0x00F81610).
2. `alloc_heap=0x00F81000 alloc_size=... alloc_flags=...` on
   frozen heartbeats while the sampler names the allocator.
3. `[HEAP-REPAIR] bin 0: ...` once, if the repair fires -- and
   then the freeze breaking: `game_frames` past 3,
   `render_frames` past 432, `icall_count` past 13925.
4. If it freezes again in the allocator with `[HEAP-REPAIR]
   bin 0 list well-formed`, the spin is NOT a bin-0 list
   defect -- the next spinning function/PC then decides the
   next round. `D3D/NV2A synchronization installed` once the
   game reaches its first `D3D_BlockOnTime`.

## Round 24 (2026-12-07) -- the round 23 repair fired but the freeze held; the walk's cursor had already fallen off the list

### The 19:02 log (294 s, no crash)

- Round 23's base correction is PROVEN live: `[HEAP-BASE]
  heap=0x00F81000 (blocked_cs=0x00F81610; naive base 0x00F81090
  was wrong: the lock slot is at heap+0x580, not at
  blocked_cs)`.
- The repair FIRED but the freeze persists: `[HEAP-REPAIR] bin 0:
  cut bad flink 0x00000000 at node 0x00F85E50 -> head 0x00F81180
  (heap 0x00F81000)` at ~t=+190 s. The thread is STILL in the
  allocator (sample PC `sub_001F2CC5+0x3408`, frameLR
  `sub_002BED7C+0x2F4`) at identical registers
  (`esp=0x00F7F1D4 eax=0 ecx=0x00F81180 edx=0xFFFFFFFD`,
  `stack_ret=0x002BEDA2,0x00268AD5`, `holder_tid=1003`,
  `depth=1`, `cs_enters=1014/leaves=1013`,
  `blocked_caller=0x001F2D1A`, `blocked_ord=277`) from t=+172 s
  through t=+294 s -- 100+ s AFTER the repair. `game_frames`
  stuck at 3, icall frozen at 13902. The frozen malloc is
  32 bytes: `alloc_heap=0x00F81000 alloc_size=0x00000020
  alloc_flags=0x00000000`.
- The repair itself revealed more corruption: immediately after
  the cut, `[HEAP] bin 0 blink out of range at node 0x00F85E50
  value 0x00000000 (node flink 0x00F81180 blink 0x00000000
  header 0x00F81260) (heap 0x00F81000) (+11 more corrupt bins:
  2,4,5,6)`. The same node the repair fixed still has blink=0,
  and bins 2, 4, 5, 6 (and more) are corrupt. The round 23
  repair cut ONE bad flink, once per freeze episode, then
  stopped.
- Sequence repeated identically to the round 22 log: 57D0 grind
  -> exit-write -> `D:\data\game.cfg` + `START.XSH` open ->
  BF900 call #1 (a2=4) -> 1D0EA0 calls #1-4 (ok) -> 2E4780
  calls #1-3 (ebx 4->3->2) -> limiter returns (`game_frames`
  0->3) -> allocator freeze at icall ~13902 (vs 13925 last
  run).
- `render_frames` is NOT a progress signal: it reads 6293 from
  the first heartbeat (t=+124 s) and never moves -- the render
  thread keeps presenting the frozen framebuffer while the game
  thread is frozen. Judge progress by `game_frames` and
  `icall_count` only. (The first heartbeat in this log is at
  t=+124 s, vs ~+19 s in earlier logs -- the heartbeat thread
  start may have moved; noted, not investigated.)
- vblank side-observation (NOT the freeze): heartbeat `vblank=`
  climbs at ~60/s (120 -> 10303) but `game_vb=0` throughout --
  raises happen, the game's callback never fires. Recorded for
  a later real-vblank repair.

### Why the cut did not free the walk

The walk, exactly (`sub_001F2CC5`, `recomp_0014.c:20633-20646`,
`loc_001F3109`-`loc_001F3130`):

- `ecx = heap + 0x180` (bin-0 head, never modified in the loop);
  `eax = MEM32(ecx)` (first node).
- Loop (`loc_001F3117`): if `ecx == eax` exit (back at head);
  `edi = eax - 8`; if requested size (`LO16(edx)`) <=
  `MEM16(edi)` (block size at node-8) exit (found);
  `eax = MEM32(eax)` (next flink); repeat. It NEVER reads blink.
- Exit (`loc_001F3130`): `edi = MEM32(eax + 4)` (node's blink);
  `goto loc_001F3067`, which unlinks the node (heap+8 sentinel
  dance) and returns the grown block in `[ebp-56]`
  (`esi = MEM32(ebp-56); esi += 0x10` at `loc_001F32B0`, then
  Leave CS and return).
- Sample PCs in the freeze resolve (shift +0x30, measured via
  `sub_001C57D0`: device `0x230FEE0` vs local `0x230FEB0`;
  `.so` base in this run `0x76446D3000`) to
  `recomp_0014.c:20635`, `20640`, `20645` -- all inside the walk
  loop; the round 22 log's `+0x3328` resolves to line 20463
  (heap-grow/remainder path, `MEM16(esi) = LO16(edx)` -- writing
  a remainder block header).

The root cause of this freeze (proven from the log + generated
code):

- The frozen malloc is 32 bytes -> rounded to 0x30, 3 units
  (`[ebp-40]`=3). The allocator found a block, split it at
  `loc_001F2F3F`: `edx = ZX16(MEM16(block header)) - [ebp-40]`.
  The block's size field was **0** (zero-size header -- the heap
  corruption), so the remainder underflowed to
  `edx = 0 - 3 = -3 = 0xFFFFFFFD` (matches frozen heartbeat
  `edx=0xFFFFFFFD`). The remainder block was created with size
  `0xFFFD` (`MEM16(esi) = LO16(edx)`), and since `0xFFFD >=
  0x80` the flow went to the bin-0 walk (`loc_001F3095` ->
  `loc_001F3109`) looking for a block with size >= `0xFFFD`
  units (~1 MB) -- which essentially never exists, so the ONLY
  exit is returning to the head.
- The walk started at `head->flink = 0x00F811C8` (a node inside
  the bin-head array -- the list was already garbage), followed
  corrupt flinks (bins 2, 4, 5, 6 corrupt; bin 2's head flink
  `0x00F80003` outside the heap), reached node `0x00F85E50`
  whose flink was 0, and fell to **`eax = 0`**. It now spins at
  `eax=0`: `edi = 0-8 = 0xFFFFFFF8`, `MEM16(0xFFFFFFF8)` returns
  < `0xFFFD`, `eax = MEM32(0)` returns 0, repeat forever.
  Direct evidence: frozen heartbeat `eax=0x00000000`,
  `ecx=0x00F81180` (the head) on every frozen beat in both the
  round 22 and round 23 logs.
- **Why the round 23 cut didn't help:** the repair fired at
  t=+190 s, ~60 s after the freeze started (t=+132 s). By then
  the guest's cursor was already 0 -- past the cut point.
  Repairing the list fixes FUTURE walks but cannot rescue a
  walk whose cursor already fell off the end. One cut, once per
  episode, was doubly insufficient: too late for this walk, and
  it left the blink fields and the other corrupt bins
  untouched.

### The fix (round 24)

`heap_audit.{c,h}` + `native_entry.cpp`; Windows untouched; no
XBE/assets/generated code.

1. **Complete the list repair** (`moh_heap_repair_bin0` v2):
   loops up to 4 cut rounds until the chain closes on the head
   (re-verify well-formed); treats the `loc_001F3067` sentinel
   (`heap+0x08`) as an invalid node like the lock slot (a flink
   pointing at it is cut at the node pointing at it -- a block
   header at heap+0 would overlap the descriptor, so it can
   never be a legitimate node); then fixes blink fields (each
   node's blink = predecessor; head's blink = last node, or
   head if empty -- the tail-unlink paths `loc_001F2EC4` /
   `loc_001F2D3C` take the last node from the head's blink).
   New `moh_heap_repair_all_bins` applies the same per-bin
   repair to bins 1-127 (bin 0 keeps its own detailed line);
   the 19:02 log proves bins 2, 4, 5, 6 are corrupt and the
   next malloc of a different size searches one of them (a
   16-byte request searches bin 2, a 48-byte one bin 3), so
   leaving them means the next round is the same freeze in
   another bin. Return convention: fix count >= 0 on success
   (0 = already well-formed), -1 when incomplete/unrepairable.
   Single-line `[HEAP-REPAIR]` outputs (no embedded newlines);
   per-cut detail format `cut 0x<bad> at 0x<node>`.
2. **Rescue the CURRENT walk** (cursor reset in the heartbeat,
   mirroring the proven BF900 `g_hb_ebx` exit-write pattern):
   when frozen >= 6 s (`frozenSamples >= 3`) AND the sampler
   names the allocator (`sampleFunc` or `samplePcFunc` ==
   `sub_001F2CC5`) AND the guest's `ecx` is the bin-0 head AND
   `eax != head`, write `*g_hb_eax = head` (via the existing
   `g_hb_eax` pointer to the render thread's TLS `g_eax`).
   The write repeats every frozen beat (only the
   `[HEAP-RESCUE]` log line is once per freeze episode). Gate
   helper `moh_heap_walk_rescue_needed(eax, ecx, head)` returns
   `ecx == head && eax != head`. Safety argument: forcing
   `eax=head` reproduces the walk's own "bin 0 exhausted" exit
   (`loc_001F3130` -> `loc_001F3067` -> return of the grown
   block in `[ebp-56]`) -- the path the original code takes
   whenever bin 0 is empty. The post-exit list (sentinel
   `heap+8` as sole node) still terminates future walks at the
   head, and the repair resets it on the next frozen beat if
   the auditor still reports corruption. Gated on the existing
   `RECOMP_HEAP_REPAIR` switch (default 1) via
   `moh_heap_repair_enabled()`.

### Verification

- Host heap-audit suite: **105/105** (78 after round 23 + 27
  new/updated: multi-fix repair, blink repair, sentinel flink,
  all-bins repair of bins 2 and 4, rescue-gate helper; case 22
  self-cycle now expects 2 writes -- 1 cut + the head-blink fix
  that follows).
- Local NDK build exit 0; `.so` 96,027,488 bytes contains
  `moh_heap_repair_all_bins` + `moh_heap_walk_rescue_needed`,
  zero undefined `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.

### What the next log should show

1. `[HEAP-RESCUE] walk cursor eax=0x00000000 -> head
   0x00F81180 (heap 0x00F81000)` on a frozen beat.
2. `[HEAP-REPAIR]` lines: bin 0 (multi-cut + blink fixes) and
   `bins 2,4,5,6...` for the other bins.
3. Then the freeze breaking: `game_frames` past 3,
   `icall_count` past 13902.
4. If it freezes again, the next spinning function/PC decides
   the next round. `D3D/NV2A synchronization installed` once
   the game reaches its first `D3D_BlockOnTime`.

## Round 25 (2026-12-07): string-table chain self-loop

### What the round 24 log proved

- The rescue + repair WORKED: `[HEAP-REPAIR] bin 0: cut
  0x00000000 at 0x00F85E50; 3 blink fixes; well-formed (2 nodes)`,
  `[HEAP-REPAIR] bins 2,4,5,6,7,8,10,11,+4 more: 27 fixes across
  12 bins`, `[HEAP-RESCUE] walk cursor eax=0x00000000 -> head
  0x00F81180` (all ~t=+68s). The malloc completed at t=+274.2s
  (icall 13985 -> 14048, blocked_caller 0x001F2D1A -> 0x001F32CB,
  depth 1 -> 0, CS balanced 1055/1055, esp 0x00F7F1D4 ->
  0x00F7F3DC). No crash in 1102+ s.
- New freeze, t=+274.2s to t=+1102.6s (828 s, 86 identical
  heartbeats): icall 14048, game_frames 3, registers constant
  esp=0x00F7F3DC eax=0x00F8007E ecx=0xB edx=0x3246B,
  stack_ret=0x002BEDA2. Samples name frameLR
  `sub_00270B60+0x42C` every time; direct PCs in
  `sub_0026E380+0x64C/+0x864/+0x8A4/+0x8B8` (shift +0x30,
  measured via `sub_001C57D0`: device 0x2310C9C vs local
  0x2310C6C -- the brief's 0x231129C anchor arithmetic was
  wrong; re-derive, don't copy).

### The spin

- `sub_002687B0` builds a string hash table (allocates the
  144-byte table, then `sub_00270B60` interns 21 names from the
  table at 0x34B660, one `sub_0026E380` call each).
  `sub_0026E380` hashes the string, takes bucket
  `(count-1) & hash`, then walks the bucket chain at
  `loc_0026E3D1 <-> loc_0026E3E5` (recomp_0016.c:34401-34426)
  following `MEM32(eax)` until null, when it inserts a fresh
  entry (`sub_0026E2E0`) -- the walk's own "not found" exit.
  Sample PCs resolve to line 34401 (length check), 34423
  (advance `eax = MEM32(eax)`), 34426 (loop-back test).
- A constant cursor across 86 beats means the chain's next
  pointer is a self-loop: `MEM32(eax) == eax`, so the walk
  never reaches null. The node (0x00F8007E) is below the CRT
  heap and only 2-aligned -- the pointer itself is corrupt,
  same garbage-data family as the round-13 counter, the
  round-18 -1 pointer and the heap free lists; the writer is
  not established. `ecx=0xB` is the bucket index (11),
  `edx=0x3246B` the hash -- both constant because the walk
  never modifies them.

### Why the allocator took 200 s after the rescue

- The rescue writes `*g_hb_eax = head` (live TLS, `g_hb_eax =
  &g_eax`), and the compiled walk reloads `g_eax` via
  `__emutls_get_address` every iteration (verified in the
  `.so` disassembly around 0x1f3ec10-0x1f3ec28) -- so the
  write is visible in principle. But the walk's own advance
  (`eax = MEM32(eax)`, the last step of the iteration)
  overwrites `g_eax` with the next flink, so a rescue write
  only takes effect if it lands in the few-instruction window
  between the advance's store and the next check's load; any
  other landing is overwritten before the check sees it.
  The gate throttles attempts further (the sampled PC is
  usually in `__emutls_get_address`, not in `sub_001F2CC5`'s
  body, so `samplePcFunc` names the allocator only ~1 in 6
  beats). And when a write does win, the fake "bin 0
  exhausted" exit runs the `loc_001F3067` unlink with the head
  as the found node, re-linking header-area slots (head's
  blink := `esi+8`, `[esi+8]` := head); the walk then follows
  the re-linked list, whose cursor oscillates between the
  header-area nodes 0x00F811C8/0x00F811E0, until a later
  rescue/repair round breaks it (allocator returned at
  t=+274s). Lesson, applied below: in a call-free loop,
  prefer a MEMORY write (the loop re-reads the node every
  iteration) over a register write.

### The fix

- `native_entry.cpp` only; Windows untouched; no XBE/assets/
  generated code. Heartbeat chain repair, next to the heap
  rescue: when frozen >= 6 s and the sampler names
  `sub_0026E380` (frameLR or PC) or its caller `sub_00270B60`
  (the frameLR names it in every sample of the freeze),
  verify the self-loop LIVE -- read the cursor's next pointer
  through `heapMem32` and require it to equal the cursor --
  and cut it by writing the chain terminator 0
  (`heapMem32Write`). The walk then takes its own "not found"
  exit and inserts a fresh entry, exactly as for a string
  genuinely absent from the table. The live check is the real
  gate, so a freeze elsewhere in the caller's tree cannot
  trigger a cut. Once per freeze episode; a still-frozen next
  log proves the spin was NOT a self-loop (the "not
  self-looped" / "unreadable" lines say which). Switch
  `RECOMP_26E380_REPAIR`, default 1 (`=0` disables), via
  `moh_26e380_repair_enabled()`. Never touches the heap lock;
  never returns a corrupt entry.

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  96,029,240 bytes contains `[26E380]` strings, zero
  undefined `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- No host-suite change: the repair is three lines over the
  already-tested `heapMem32`/`heapMem32Write` helpers, gated
  on heartbeat state; verification is the device log.

### What the next log should show

1. `[26E380] chain self-loop at node 0x00F8007E cut -> null
   (lookup will insert)` on a frozen beat.
2. Then the freeze breaking: `game_frames` past 3,
   `icall_count` past 14048.
3. If it freezes again with `[26E380] chain not self-looped`
   or `cursor ... unreadable`, the spin is NOT a 1-cycle --
   the next spinning function/PC (and the reported
   cursor/next values) decide the next round.
   `D3D/NV2A synchronization installed` once the game reaches
   its first `D3D_BlockOnTime`.

## Round 26 (2026-12-07): the round 25 cut fired once, the loop re-formed, and the repair never re-fired

### What the 22:07 log proves

- The cut fired exactly once (`[26E380] chain self-loop at node
  0x00F8007E cut -> null`, t=+387 s) and the game advanced 48 icalls
  (13976 -> 14024) in ~3 s: the first lookup exited and inserted.
- Then it froze AGAIN for 3160 s (316 heartbeats, t=+390.5 s to
  +3572.7 s) in the same function at the SAME cursor node
  (eax=0x00F8007E, bucket 11) with a DIFFERENT hash (edx 0x3246B ->
  0x162B): a second string's lookup, re-formed self-loop. No crash;
  allocator exit is now fast (~14 s vs 200 s in round 24).
- Both sample clusters resolve to the SAME walk loop (shift +0x20,
  measured from this log's 57D0 anchor: 0x648-0x6A0 ->
  recomp_0016.c:34398-34402, 0x864-0x8B4 -> :34420-34425), so it is
  not a different loop. The link IS at node+0 (loc_0026E3E5:
  `eax = MEM32(eax)`), so the cut wrote to the right slot.
- The grow/rehash (`sub_0026E240`) was traced and CANNOT re-form the
  loop with the cut in place: it visits each node once and reads the
  next pointer BEFORE overwriting it, so a cut node is stored once
  with next = the new bucket head, never itself. The insert's own
  link (`new->next = old head`) re-forms it only if malloc returned
  the old head's own address. Remaining candidates: the allocator's
  free-list maintenance (the heap free lists demonstrably contain
  0x00F800xx words) or the still-unknown garbage writer firing in
  the ~4 s window between the cut and the next lookup. Which one is
  NOT established -- this log has no post-cut read of the node.

### Why the repair never re-fired (the real defect)

- The freeze detector compared the last icall ADDRESS
  (`last_icall=0x00000000` before AND after the cut), not the icall
  COUNT. The 48-icall advance was invisible to it, so
  `frozenSamples` never reset to 0 and `chainRepairLogged` stayed
  latched after its first fire. The detector now includes
  `g_icall_count` in the freeze signature, so real progress ends the
  episode and every once-per-episode gate (chain repair, heap
  repair/rescue, BF900/57D0 diagnostics) re-arms for the next
  freeze.
- Also added a post-cut verification read: after a cut, the node is
  remembered, and when the thread re-freezes on it the heartbeat
  reads it once and logs `[26E380] verify node ... next ... after
  cut (re-formed|cut stuck|other)` before cutting again. Each
  re-formation is cut again, so the game advances one lookup per
  repair cycle instead of freezing.

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  96,030,816 bytes contains the new `[26E380] verify` strings,
  zero undefined `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- No host-suite change: the detector condition is one extra
  comparison on already-read state; the repair/verify are gated
  on heartbeat state and reuse the tested `heapMem32` /
  `heapMem32Write` helpers; verification is the device log.

### What the next log should show

1. `[26E380] verify node 0x00F8007E next 0x00F8007E after cut
   (re-formed)` -- or `next 0x00000000 (cut stuck)` / another value
   -- on the re-freeze, followed by a second `chain self-loop ...
   cut -> null`.
2. Then the freeze breaking per cut: `game_frames` past 3,
   `icall_count` past 14024 (one lookup per repair cycle if the
   loop re-forms on every insert into bucket 11).
3. If it freezes again with `[26E380] chain not self-looped`, the
   spin is NOT a 1-cycle -- the reported cursor/next values decide
   the next round.

## Round 27 (2026-12-08): the round 26 repair never fired -- its block was nested inside the heap-base gate, and blocked_cs changed

### The log (00:03, 743 s, no crash)

The sequence repeated identically up to the allocator (57D0 grind,
exit-write, `D:\data\game.cfg`, `version.xml`, `game.xml`,
`D:\DATA\LOADING\START.XSH` open, BF900, limiter returns,
`game_frames` 0 -> 3, allocator freeze, rescue ~t=+77 s; icall 2804
-> 13886 -> 13923 -> 13929). A second heap repair fired ~t=+184 s
(`bin 0: cut cycle at 0x00F811E0 (re-enters 0x00F811C8)`, 19 fixes
across 10 bins): the walk had followed the 2-cycle the round 25
rescue's fake exit re-linked (eax oscillating 0x00F811C8 <->
0x00F811E0 for ~100 s); the repair cut it and the thread left the
allocator ~4 s later (icall 13929 at t=+188 s). The heap gate
re-armed because icall advanced -- the round 26 detector fix working
as designed. Zero `[26E380]` lines in the whole log.

New freeze, t=+188.2 s to +743.8 s (59 heartbeats, ~555 s): icall
13929 frozen, `game_frames` stuck at 3, registers constant
(esp 0x00F7F3DC, eax 0x00F811B8, ecx 6, edx 0x104153C6),
`blocked_caller=0x001ED67C` (inside `sub_001ED659+0x23`, a
KeWaitForMultipleObjects wait helper), `blocked_cs=0x83912EF0`,
ord 234, holder_tid = waiter_tid = 1010,
`owner_site=0x001C01D1` (inside `sub_001C01C3+0xE`, a 15-byte
indirect-call stub for the CS import). Samples name `sub_0026E380`
(offsets 0x648-0x6A0 and 0x864-0x8B4) with a NEW caller
`sub_0026BD60+0x4E0` in all 55 samples; zero mentions of
`sub_00270B60` anywhere.

### Why the gate never opened (refutes the round 26 caller hypothesis)

The round 25/26 repair block sits INSIDE the
`if (heapBase && heapBasePlausible(heapBase))` block in
`heartbeatThreadMain` (brace depth 5 vs the `if` at depth 4,
`native_entry.cpp:2733`). `heapBase` comes from
`moh_heap_resolve_base(blocked_cs)`, and `blocked_cs` is
`g_moh_blocked_cs_va` -- whichever thread last blocked, not the
render thread. In this run, after the allocator exit, a WORKER
thread's wait overwrote it with a game CS (0x83912EF0), so the
resolve returned 0 (no word in the +-0x1000 window around
0x83912970 equals the CS address; a `CRITICAL_SECTION`'s fields
never self-reference) and the whole block -- heap audit, heap
repair, rescue AND the 26E380 repair -- never executed for the
entire freeze. The round 26 "gate requires the 00270B60 caller"
hypothesis is REFUTED: 8 samples (lines 333, 340, 372, 375, 386,
410, 449, 476) have the PC inside `sub_0026E380`'s body with
`frozenSamples` 3..270, so `samplePcFunc` was `"sub_0026E380"` (the
same `dladdr` result the `[SAMPLE]` line prints) and the PC
condition would have opened the gate -- the block simply never
ran. In rounds 25-26 `blocked_cs` stayed at the heap lock
(0x00F81610) through the 0026E380 freeze, so the block ran and the
gate opened. DEADLOCK lines confirm `frozenSamples` climbed to
~270 in the new freeze, and zero `[HEAP]`/`[HEAP-CYCLE]` lines
appear after t=+188 s.

### What the current spin is

The same walk loop (`loc_0026E3D1 <-> loc_0026E3E5`,
`recomp_0016.c:34401-34426`; shift +0x30 measured from this log's
`sub_001F2CC5` anchor, cross-checked on `sub_0026E380`,
`sub_0026BD60`, `sub_002BED7C`). The caller changed because
`sub_002687B0` calls the two interning batches back-to-back:
`sub_0026BD60` (15 names from 0x34B1C4, esi 0x54..0x90) first,
then `sub_00270B60` (21 names from 0x34B660). This run froze in
the FIRST batch and never reached the second (icall 13929 <
14024/14048); the corruption is nondeterministic, so different
runs freeze at different batches. Cursor eax=0x00F811B8 =
heap+0x1B8 = the CRT heap's bin-7 head; ecx=6 is bucket 6
(`(18-1) & 0x104153C6 = 6`); edx=0x104153C6 is the hash. The
bucket-6 chain wandered into the heap header, and an empty bin's
flink is a self-pointer by design (flink == head), so the walk
spins forever; the cursor is constant across 59 beats, so it is a
1-cycle. The heartbeat's "blocked in KeWaitForMultipleObjects"
is a stale record about worker thread 1010 (a normal 10 s-timeout
wait while holding game CS 0x83912EF0); the render thread (1003,
guest-CPU owner) is spinning in the walk -- samples are the live
truth, the blocked fields are not.

### The fix (`native_entry.cpp` only; Windows untouched)

1. The 26E380 repair (verify + gate) is hoisted out of the
   heap-base block into the heartbeat's main scope, so it fires
   whenever frozen in the lookup, whatever `blocked_cs` names.
   The gate also accepts the second interning caller
   `sub_0026BD60` (frameLR or PC).
2. The heap block falls back to a latched `lastKnownHeapBase`
   (set only when a base passes the lock-slot invariant +
   plausibility) when the fresh resolve returns 0, so the heap
   repair/rescue are protected from the same overwrite.
3. A node inside the heap header `[heapBase, heapBase+0x580)`
   is never memory-cut: writing 0 to the bin-7 head would break
   bin 7's free list (the allocator's search at
   `loc_001F303F`/`loc_001F3117` follows the flink; 0 leads it to
   read `MEM16(0xFFFFFFF8)`). It is cut in the REGISTER instead
   (`*g_hb_eax = 0`, repeated every frozen beat until progress --
   the round 24 rescue pattern); the heap is untouched, the
   corrupt link stays, so the next lookup in the same bucket
   re-freezes and the repair fires again (one lookup per cycle).
   A node outside the header is cut in memory as before.
   A failed memory write is now logged instead of silently
   latching the gate. `RECOMP_26E380_REPAIR=0` still disables it.

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  96,032,000 bytes contains the new `[26E380] heap-head ...`
  and `... cut FAILED` strings, zero undefined `xbox_`/`recomp_`/
  `ohci_`/`apu_` symbols.
- Host heap-audit suite 105/105 (unchanged `heap_audit.c`;
  case 20 covers exactly this root cause: resolve returns no
  base when `blocked_cs` is not a heap lock).
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26E380] heap-head self-loop at node 0x00F811B8 (bin 7 head,
   empty-bin marker) -- register cursor cut, heap untouched` on
   the freeze, then the freeze breaking: `game_frames` past 3,
   `icall_count` past 13929 (one lookup per repair cycle if the
   next lookup in bucket 6 re-freezes on the same node).
2. If it freezes again with `[26E380] chain not self-looped`,
   the spin is NOT a 1-cycle -- the reported cursor/next values
   decide the next round.
3. `sub_00270B60`'s 21-name batch (or the next spinning function)
   if the game gets past `sub_0026BD60`'s 15 names.

## Round 28 (2026-12-08): the round 27 repair works (3 cuts, game advances each time), but the chain is now a 2-cycle and the 1-cycle check refuses to cut it

### The log (07:55, 384 s, no crash)

The sequence repeated identically up to the allocator (57D0 grind,
exit-write, `D:\data\game.cfg` etc. open, BF900, limiter returns,
`game_frames` 0 -> 3, allocator freeze, rescue ~t=+87 s). The round 27
repair FIRED three times and the game advanced after every cut:
`[26E380] heap-head self-loop at node 0x00F811B8 (bin 7 head) --
register cursor cut` (icall 13917 -> 13951), same for node 0x00F811A0
(bin 4 head) (13951 -> 14038, via an allocator freeze at t=+150 s,
icall 14029, repaired), same for 0x00F811A0 again (14038 -> 14084, new
high, past 14048). The heap repair also fired 4 times this run (11
`[HEAP-REPAIR]` lines), including cutting a self-loop at 0x00F811C8
(line 299: well-formed, 1 node). The game got through the `0026BD60`
batch (15 names) and is now in the `00270B60` batch (21 names).

Current freeze, t=+253.4 s to +384.7 s (17 heartbeats, ~131 s):
`icall_count`=14084 frozen, `game_frames` stuck at 3, hash
edx=0x0000162B (the SAME hash as the round 25/26 freeze), bucket
ecx=0x0000000B (11), cursor eax alternating 0x00F811A0 <->
0x00F811B8 (bin 4 head <-> bin 7 head), `blocked_caller`=0x001F32CB,
depth=0, CS balanced 1060/1060, samples naming `sub_00270B60+0x42C`
(frameLR). Decisive line 371: `[26E380] chain not self-looped:
cursor 0x00F811A0 next 0x00F811B8 (no cut)` -- the chain is a
**2-cycle** (`MEM32(0x00F811A0)=0x00F811B8`, `MEM32(0x00F811B8)=
0x00F811A0`) and the live check demands a 1-cycle.

### The lookup, the hash, and the two questions

`sub_0026E380` (`recomp_0016.c:34330-34458`): arg1 = table handle,
arg2 = string pointer, arg3 = length. Hash loop
(`loc_0026E3A0`): edx starts at the length; for sampled bytes from
the end of the string (stride `(len>>5)+1`): `edx ^= (byte +
(edx<<5) + (edx>>2))`. Bucket head (`loc_0026E3BB`): table =
`MEM32(arg1+0x10)`, base = `MEM32(table)`, count = `MEM32(table+8)`,
bucket = `(count-1) & hash`, head = `MEM32(base + bucket*4)`. The
bucket count is 32, not 18 (round 27's arithmetic was wrong:
`(32-1) & 0x162B = 11` and `(32-1) & 0x104153C6 = 6`; `(18-1)` gives
1 and 2). Entry layout: `[+0]` next, `[+8]` hash, `[+0xC]` length,
`[+0x10]` string bytes inline. The walk (`loc_0026E3D1 <->
loc_0026E3E5`): compare `MEM32(eax+0xC)` with the length, then
`repe cmpsb` against `eax+0x10`; advance `eax = MEM32(eax)`; on 0,
insert via `sub_0026E2E0` (new entry: `new->next = old head`,
slot = new entry -- the insert only ever writes freshly malloc'd
entry addresses into a slot).

(a) Where does the chain's first node come from? Not determinable
from this log -- the heartbeat samples the cursor mid-cycle, never
the bucket head. Two candidates remain: the bucket-11 slot itself
holds a header address (stale bucket-array contents, or the garbage
writer), or the slot holds a valid entry and some entry's
next-pointer was corrupted to a header address. The 2-cycle itself
has a likely origin in OUR code: the heap repair's `repair_one_bin`
writes `MEM32(prev) = head` when it cuts a cycle, and `bin_link_bad`
admits bin heads as list nodes (it rejects only the lock slot, the
sentinel, and out-of-range/unaligned addresses) -- so a repair pass
can cross-link two bin heads (bin 4's repair writing
`MEM32(bin-7 head) = bin-4 head`, bin 7's writing `MEM32(bin-4
head) = bin-7 head`); bins 4 and 7 were both repaired in the same
round this run. The heap repair is untouched this round; guarding it
against header nodes is a later round's work. IF the next log's
bucket-head diagnostic shows the head is a header address, zeroing
the slot (a table write, not a header write) would be safer and
permanent: the bucket becomes empty and future lookups insert fresh
entries, and no valid entry can be lost because the chain from a
corrupt head contains only the cycle. If the head is a valid entry
with the cycle deeper, the back-edge cut is the better repair
(zeroing the slot would orphan the valid prefix entries, re-inserted
as duplicates later -- benign for an intern table, but wasteful).

(b) Which string is hash 0x162B? Not determinable from the code:
the names live in the XBE's `.rdata` and the batch functions hold
only POINTERS to them (0x34B1C4 for the 15-name `0026BD60` batch,
0x34B660 for the 21-name `00270B60` batch). The repair now logs the
string pointer + first bytes read from the walk's frame (arg2 =
`MEM32(esp+0x18)`, length = ebx), which identifies it in the next
log.

### The fix (round 28)

`native_entry.cpp` only; Windows untouched; no XBE/assets/generated
code. The repair generalizes from a 1-cycle to any cycle:

1. Trace the chain from the cursor with a visited set (bounded 64
   -- the table holds 36 names, so a legitimate chain cannot exceed
   64 nodes; the same pattern as the heap repair's `repair_one_bin`,
   512-node visited set) and cut at the BACK EDGE: the link that
   closes the cycle (the node visited just before the first repeat).
   The walk visits every entry (prefix + cycle), reads 0 at the back
   edge, and takes its own "not found" exit to insert a fresh entry
   -- instead of truncating at the cursor and orphaning the entries
   after it.
2. A back edge inside the heap header `[heapBase, heapBase+0x580)`
   is cut in the REGISTER (`*g_hb_eax = 0`, repeated every frozen
   beat until progress -- the round-27 rule; never write 0 into a
   bin head in memory). A back edge outside the header is cut in
   MEMORY (`MEM32(back edge) = 0`, permanent for that chain). The
   1-cycle case reduces to the old behavior (back edge = cursor).
3. The post-cut verification is now trace-based: when a frozen
   walk's traced chain contains the node cut last time, the log
   reports what the writer left there (`re-formed` / `cut stuck` /
   `other`). Round 26 required the cursor to equal the cut node,
   which no longer holds once the cut lands on a back edge.
4. Two read-only diagnostics, once per freeze episode: the bucket
   head (from the walk's frame: arg1 = `MEM32(esp+0x14)`, table =
   `MEM32(arg1+0x10)`; the count must be a power of two and
   `(count-1) & hash` must equal the heartbeat's bucket, so a wrong
   frame fails the check instead of logging a wrong head) and the
   string being looked up (pointer + first 32 bytes, length from
   ebx, sanity-checked 1..256). Neither can misdirect a cut: the
   trace and the cut use only the cursor and `heapMem32`, never the
   frame reads. `RECOMP_26E380_REPAIR=0` still disables the repair;
   heap repair/rescue untouched.

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  contains the new `[26E380] chain cycle` / `cycle back edge` /
  `bucket %u head` / `lookup str` strings, zero undefined `xbox_`/
  `recomp_`/`ohci_`/`apu_` symbols.
- Host heap-audit suite 105/105 (unchanged `heap_audit.c`).
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26E380] chain cycle: 2 nodes, repeat 0x00F811A0, back edge
   0x00F811B8 -> 0x00F811A0 [...]` plus `[26E380] bucket 11 head
   0x........` and `[26E380] lookup str 0x........ len .. "..."`,
   then the freeze breaking: `game_frames` past 3, `icall_count`
   past 14084 (the `00270B60` batch completing, or the next spinning
   function).
2. If the bucket head is a heap-header address, round 29's fix is
   zeroing that slot (permanent, table write, not a header write).
3. If it freezes again with `[26E380] chain exceeds 64 nodes` or
   `chain unreadable`, the reported values decide the next round.

## Round 29 (2026-12-08): the round 28 repair works (4 cuts, game advances each time), but the insert's grow/rehash freezes at icall 14099

### What the 08:38 log proved

- Round 28 repair fired 4 times; game advanced after every cut,
  icall 14084 -> 14099 (new high). Diagnostics named the strings:
  bucket 6 `"__mul"` (len 5, head 0x00F811B8, bin 7 head -- a
  heap-header address), bucket 14 `"__le"` (len 4, head 0x0078656C --
  a normal-looking guest address, cycle deeper in the chain), bucket
  24 `"for"` (len 3, head 0x00F80075 -- odd, below the heap, garbage),
  bucket 11 `"or"` (len 2, recurring hash 0x162B; 2-node cycle
  `[0x00F811A0 0x00F811B8]`, head 0x00F811A0, bin 4 head). Table
  0x00F85A10, bucket-array base 0x00F85F84, count 32.
- NEW freeze t=+596.6s to +1414.9s (85 heartbeats, ~818 s): icall
  frozen at 14099, `game_frames` stuck at 3, esp=0x00F7F39C,
  eax=0x00F811B8, ecx=0x00000020 (32), edx=0x00F811B8 (= eax),
  blocked_caller=0x001C01D1, blocked_cs=0x83912EF0, blocked_ord=277,
  depth=2, cs_enters=1069/leaves=1066, alloc_heap=0x00F85A10 (the
  string table), alloc_size=0x100 (256 bytes), stack_ret=0x002BEDA2.
  Samples: frameLR `sub_0026E2E0+0x1100` (INSERT), PCs in
  `sub_0026E240+0x8B0/0x820` (grow/rehash).
- PC resolution (shift +0x30 from this log's 57D0 anchor):
  `0026E240+0x8B0/0x820` -> `recomp_0016.c:34147-34153`, the rehash
  inner loop at `loc_0026E290`: `ecx = MEM32(eax+8); edx =
  MEM32(eax); ecx = ecx & edi; ebp = MEM32(esi+ecx*4); MEM32(eax) =
  ebp; MEM32(esi+ecx*4) = eax; eax = edx; if (edx != 0) goto
  loc_0026E290`. The loop walks old bucket chains into the new array;
  eax=edx=0x00F811B8 (bin 7 head, flink self-points by design) means
  edx is never 0 and the loop never exits. ecx=32 is the inner loop's
  masked hash (`MEM32(node+8) & (newCount-1)`), recomputed every
  iteration -- not the outer bucket index (which only reaches 32 when
  the loop is done, and the PCs prove we are inside the inner loop).
  The spinning rehash also writes through the fake node every
  iteration (`MEM32(eax)=ebp`, `MEM32(esi+ecx*4)=eax`) -- idempotent
  after the first iteration (same values), not growing damage.
- depth=2 / cs 1069/1066 is a stale contention snapshot, not the
  rehash blocking on a lock. `depth` is the recorded holder's
  recursion depth from the last CS contention (`kernel_rtl.c`:
  `slot->depth`); `cs_enters`/`cs_leaves` are global
  `RtlEnter`/`RtlLeaveCriticalSection` counts (3 locks held across
  all threads at the sample instant). The samples prove the thread is
  spinning in guest code, not waiting; `blocked_caller` /
  `blocked_cs` / `blocked_ord` are the last contention record (the
  heartbeat already distrusts them for WHERE the thread is).
- Why the rehash met the same corrupt values: the insert ran because
  the table hit count 32 (full), and grow rehashes all 32 old buckets
  -- including ones no lookup ever touched. The 256-byte alloc is the
  new bucket array (64 buckets x 4).

### The fix (round 29)

`native_entry.cpp` + `heap_audit.c` (+ tests); Windows untouched; no
XBE/assets/generated code.

1. Slot-zeroing (permanent, lookup path): in the diagnostics block,
   once per freeze episode, when the derived bucket head is a
   heap-header address (`[heapBase, heapBase+0x580)`) or garbage
   (odd, or below `heapBase`), the slot at `base + bucket*4` is
   re-read and zeroed (table write, never a header write). Buckets
   6/11 (header) and 24 (garbage) qualify; bucket 14 (0x0078656C,
   valid-looking) does not -- the register cut still frees that walk.
   Lookups precede the insert, so the slots are empty by the time
   grow runs, and the rehash skips them.
2. Heap-repair guard: `bin_link_bad` now rejects the whole header
   `[heapBase, heapBase+0x580]` (was: only the lock slot, the
   sentinel, out-of-range/unaligned). A bin head is the list anchor,
   never a free block -- real free blocks live after the descriptor
   (suite nodes all >= heap+0x1000; the round-23 "nodes" 0x00F811C8 /
   0x00F811E0 were bin 9/12 heads). `repair_one_bin` now cuts AT the
   node pointing at a head (`prev -> head`) instead of treating the
   head as a node and writing through it -- the cross-link that made
   the 2-cycle cannot re-form. The lock slot (heap+0x580) stays
   rejected; pass 2's legitimate head-blink maintenance is untouched.
3. Rehash repair (safety net for a corrupt bucket no lookup touched):
   gated on the PC being inside grow (`samplePcFunc ==
   sub_0026E240`); ebx is the table struct in grow (`MEM32(ebx)` =
   old base, `MEM32(ebx+8)` = old count; validated power-of-two,
   1..1024). Scans the old buckets and zeroes corrupt slots (same
   header/garbage rule; the old array is discarded after the rehash,
   so zeroing is always safe). The current inner loop is broken by a
   register cut (`*g_hb_eax = 0`) ONLY when `MEM32(8)==0`, which
   confines the eax=0 iteration to new bucket 0 (`ecx = MEM32(8) &
   (newCount-1) = 0`); otherwise the cut is declined and logged, and
   the slot-zeroing still stands for the next boot. Never writes to a
   bin head. All three behind `RECOMP_26E380_REPAIR` (shared switch).

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  contains the new `[26E380] bucket %u slot ... zeroed` / `rehash
  bucket %u slot ... zeroed` / `rehash cursor` strings, zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- Host heap-audit suite 113/113 (105 + 8 new: case 31, repair cuts a
  flink to another bin's head with the foreign head untouched; case
  32, audit flags a bin whose first flink is a bin head).
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26E380] bucket 6 slot 0x00F85F9C zeroed (was 0x00F811B8,
   heap-header address)` and bucket 11 (`0x00F85FAC`, was
   0x00F811A0), bucket 24 (`0x00F85FE4`, was 0x00F80075, garbage
   address) -- slot addresses are base 0x00F85F84 + bucket*4. Bucket
   14 is NOT zeroed (valid-looking head).
2. The rehash completing: `icall_count` past 14099, `game_frames`
   past 3, and either the menu / D3D sync line or the next spinning
   function (with its samples).
3. If it freezes in the rehash again: `[26E380] rehash bucket %u slot
   ... zeroed` lines and either a `rehash cursor ... register cut` or
   a `cut DECLINED` line, which decides the next round.

## Round 30 (2026-12-08) — rehash memory cut; slot re-population explained

### Log evidence (session 09:13, 816+ s, no crash)

- Same sequence to the allocator; rescue fired; game reached the
  SECOND interning batch (`00270B60` samples). icall 2796 -> 13890 ->
  13972 -> 14011 -> 14059 (55 beats frozen).
- Round 29's slot-zeroing FIRED in the lookup: bucket 11 zeroed twice
  (strings `"end"` at 0x00349778 -- new address range -- and `"or"`,
  hash 0x162B), head 0x00F8007E both times. Verify line: node
  0x00F8007E next 0x00F8007E after cut (re-formed).
- Rehash repair ran: 21 slots zeroed (0x00F8007E in 18 buckets,
  0x00F8006C in buckets 6 and 30, 0x00F811A0 in buckets 3 and 25).
- Then: `[26E380] rehash cursor 0x00F8007E cut DECLINED (MEM32(8) != 0
  -- new bucket unknown)`. Final freeze: icall 14059, game_frames 3,
  eax=edx=0x00F8007E, ecx=0x1B (27), esp=0x00F7F39C, cs balanced
  1058/1058, samples in `sub_0026E240+0x7B0..0x8E0`, frameLR
  `sub_0026E2E0+0x1100` -- same grow/rehash loop as round 28, lower
  icall is per-run rescue-timing variation, not a regression.

### Why the rehash loop spins (code, recomp_0016.c:34147-34153)

Each inner-loop iteration: `next=MEM32(eax)`, `newBucket=
MEM32(eax+8)&(newCount-1)`, `MEM32(eax)=newBucketHead`,
`MEM32(newBucket)=eax`, `eax=next`, loop while `next!=0`. Once the
garbage node is already the head of its new bucket (planted there by
an earlier old bucket holding the same node), every iteration reads
next=node, writes next=node, writes newBucket=node -- a fixed point,
never 0. (The first old bucket holding the node exits after 2
iterations; every later one spins forever.)

### Why the register cut was declined, and the safe cut

`MEM32(8)` is the rehash's hash read applied to a null node: forcing
eax=0 runs an iteration with node address 0 (hash from MEM32(8),
next from MEM32(0)), so the round 29 gate needs MEM32(8)==0 to
confine the write to new bucket 0. This run MEM32(8)!=0, hence the
decline. The MEMORY cut does not touch eax: it writes 0 to the
self-looping node's own next field, and the loop reads MEM32(eax) at
the top of every iteration, so the next iteration reads edx=0 and
exits. Gate: cursor self-looping (MEM32(cursor)==cursor, re-read
live) and garbage (below heap base or misaligned, never a header
address). A self-loop has nothing after it, so the write orphans no
valid entry, and the node was already linked into the new bucket by
the current iteration. The cut repeats every frozen beat: a single
write races the loop's own MEM32(eax)=newHead store, which re-plants
the self-loop, so one write has only ~even odds of landing between
that store and the loop's next MEM32(eax) read; retrying each beat
breaks the fixed point within a few beats. The exit iteration
re-plants the node as its new bucket's head (self-looping again) --
the loop still exits, because eax becomes 0. That new-bucket head is
left for the lookup repair (its index, MEM32(cursor+8) &
(2*oldCount-1), is logged). Non-self-looping cursors keep the round
29 register cut. `RECOMP_26E380_REPAIR=0` disables it.

### Why bucket 11's slot keeps coming back as 0x00F8007E

The writes land (proven: heapMem32Write is a direct volatile write
through the host mapping, it returned true, and the "end" walk exited
afterwards -- the walk can only exit by reading 0 there). The slot
is re-populated by GUEST code: the only writers of a bucket slot are
the insert (`slot = newNode`, recomp_0016.c insert tail) and the
heartbeat's zeroing (= 0); the rehash writes only NEW-array slots.
Between the two lookup events the only guest code running is the
render thread's insert/batch path, and no heap repair ran there. So
the "end" insert's HeapAlloc returned 0x00F8007E: the node
allocation is HeapAlloc(heap, len+0x11) via sub_00270A10 ->
sub_002BEDCF -> sub_002BEDA3, and the heap's free lists are proven
corrupt (auditor: bin 0 flink leaves the heap at 0x00F800A6 /
0x00F801B6), so the allocator hands out the same bogus block
repeatedly -- which also explains 0x00F8007E in 18 of 32 slots. The
node self-loop is re-formed the same way: a later insert into a
bucket whose old head is 0x00F8007E writes node->next = old head =
0x00F8007E while the node itself IS 0x00F8007E (the rehash inner
loop's 2nd iteration does the same thing by construction). Bottom
line: slot-zeroing frees each frozen walk but cannot be permanent
while HeapAlloc re-plants the node -- the root cause is the heap
free-list corruption, a later round's investigation, not the string
table. This round unblocks the rehash; it does not fix the allocator.

### Fix

`native_entry.cpp` only (+ doc); Windows untouched; no
XBE/assets/generated code.

1. Rehash memory cut (see above): self-looping garbage cursor ->
   MEM32(cursor)=0, retried every frozen beat, logged once per
   episode with the new bucket index. Register cut kept as fallback
   for non-self-looping cursors (MEM32(8)==0 gate unchanged).
2. Slot scan unchanged (once per episode, 21 slots in this log).

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  contains the new `[26E380] rehash cursor 0x%08X self-loop
  (garbage) -- memory cut` string, zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26E380] rehash cursor 0x00F8007E self-loop (garbage) -- memory
   cut, retrying each beat (new bucket 27)` (bucket = MEM32(cursor+8)
   & 63 = 0x1B).
2. The rehash completing: `icall_count` past 14059, `game_frames`
   past 3, and either the menu / D3D sync line or the next spinning
   function (with its samples).
3. If it freezes on a lookup afterwards with a head of 0x00F8007E in
   the NEW bucket 27, that is the expected leftover -- the lookup
   repair zeroes that slot then.
4. If it freezes in the rehash again with the same cursor and no
   memory-cut line, the write is not landing and the next round
   escalates (register cut with a computed new bucket, or a
   heap-allocator fix).

## Round 31 (2026-12-08) — rehash completed (icall 14407); new freeze in the game's free-list insert sub_001B9FC5

### What the 10:21 log proved (session ~467 s, no crash)

- The round 30 memory cut FIRED (line 326: `[26E380] rehash cursor
  0x00F8007E self-loop (garbage) -- memory cut, retrying each beat
  (new bucket 27)`) and the rehash COMPLETED: icall jumped 14050 ->
  **14407** (new high, +357 past the old 14099), first seen at
  t=+204.276s. The string-table interning and grow are DONE -- the
  game is past them.
- New freeze from t=+204.276s (~263 s, 30 beats): icall frozen at
  14407, game_frames stuck at 3, esp=0x00F7F324, eax=0xC1C488CA,
  ecx=0x83911200, edx=0xFFFFFFFF, blocked_caller=0x001C01D1,
  blocked_cs=0x81000050 (a NEW critical section -- not the heap lock
  0x00F81610, not the game CS 0x83912EF0), depth 1, cs_enters=1087 /
  leaves=1085. Samples: frameLR sub_001BA030+0x1978 (21x), PCs
  sub_001B9FC5+0x4B0-0x4EC (6x, a tight ~60-byte loop), PC
  sub_002BED7C+0x2F4 (10x, but all from the EARLIER allocator phase,
  t=+26s to ~+135s -- 002BED7C is the game's malloc wrapper, not this
  freeze). Thread 1003 spins in pure guest code while HOLDING CS
  0x81000050; worker 1010 waits on it; the deadlock detector fired
  (6s/20s).
- At the exact freeze start the auditor reported bin 0 first flink
  out of range at 0x00F81180 value 0x00F801B6 (+12 more corrupt bins
  2,4,5,6) and HEAP-TRACE: bin 0 flink leaves the heap at 0x00F81180
  -> 0x00F801B6 (0 hops, ends misaligned flink 0x00000004).

### What 001B9FC5 / 001BA030 do (recomp_0012.c)

- `sub_001BA030` (recomp_0012.c:55190, 378 bytes, thiscall) is the
  game's free(): it takes the pointer being freed, computes the
  block (ebx = ptr-16), looks up the bin head in the global 64-entry
  table at 0x5247F8 by (MEM8(block+2) & 0x3F), enters the heap lock
  (sub_001C01C3; blocked_caller 0x001C01D1 is the return inside it),
  unlinks neighbouring free blocks for coalescing (tests the 0x40
  "in free list" bit at +3, writes 'BO' 0x424F), then calls 001B9FC5
  to insert the block into the free list. The game was freeing a
  block at 0x83911200 (freed pointer 0x83911210). The frameLR
  0x001BB9A8 is approximate -- it lies inside sub_001BB993, a
  vtable-destructor-family function, and no generated call pushes it
  as a return address; the direct evidence is the PC in 001B9FC5
  plus the call from 001BA030 at loc_001BA150.
- `sub_001B9FC5` (recomp_0012.c:55111, 85 bytes) inserts block ecx
  into the ADDRESS-ORDERED doubly-linked free list: links at +0x10
  (successor, higher address) and +0x14 (predecessor, lower
  address); the bin head holds first at +0x20 and last at +0x24,
  with the sentinel at head+0x10 (its +0x10 is first, its +0x14 is
  last). It picks a direction from the midpoint of [first, last]:
  ecx <= midpoint walks +0x10 from first (loc_001B9FF4, lines
  55155-55159: esi = MEM32(esi+0x10); while (ecx > esi) repeat),
  ecx > midpoint walks +0x14 from last (loc_001B9FE8). The loop has
  NO null check -- it exits only when it loads a node whose address
  is on the far side of ecx (or the sentinel, which a healthy list
  keeps above every block).
- Freeze registers decode: ecx=0x83911200 <= mid=0xC1C488CA, so the
  thread is in the +0x10 walk; edx=-1 is the cdq of (last-first),
  i.e. the head's range is INVERTED (last < first), and the midpoint
  0xC1C488CA is nowhere near any block -- the head's first/last
  fields are corrupt (or the bin byte is wrong and this is the wrong
  bin's head).
- This is NOT the CRT heap's bin-0 flink the auditor reports at the
  same instant: the auditor walks the CRT heap (0x00F81000, 128 bins
  at +0x180, links at +0/+4) while 001B9FC5 walks the GAME heap's
  address-ordered list (64-bin global table at 0x5247F8, links at
  +0x10/+0x14, blocks at 0x839xxxxx). Two different heaps, same
  0x00F800xx garbage family -- the corruption writer sprays both.
  The `[1B9FC5]` trace (below) is the deciding diagnostic for the
  game heap's list; if it does not name the writer, that is stated,
  not guessed.

### Fix

`native_entry.cpp` only (+ doc); Windows untouched; no
XBE/assets/generated code.

1. New switch `RECOMP_1B9FC5_REPAIR` (default 1, helper
   `moh_1b9fc5_repair_enabled()` next to
   `moh_26e380_repair_enabled()`); `=0` disables the repair
   (diagnostic-only).
2. New `g_hb_esi` / `g_hb_edi` hand-over (same pattern as
   `g_hb_ebx`): the heartbeat reads/writes the insert's walk
   cursors through them for the register-cut fallback.
3. Heartbeat repair block (after the rehash repair, gated on
   `frozenSamples >= 3` and the sampler naming `sub_001B9FC5` or
   `sub_001BA030`):
   - Traces the walk's chain live from the head (bin from
     MEM8(block+2), head from the table at 0x5247F8, first/last
     from head+0x20/+0x24), bounded 64 with a visited set,
     mirroring the game's walk exactly (exit when a node reaches
     the far side of the block). Logs once per episode:
     `[1B9FC5] bin/head/first/last/sentinel/block/mid/dir/range --
     chain <cycle|terminates|garbage|too long>: N nodes [...]`.
   - Memory cut (cycle only -- a linear walk into garbage never
     revisits the cut point): re-points the back edge (the link
     closing the cycle) to a terminator the walk already handles
     -- last (if on the far side of the block), else the sentinel
     (if on the far side), else the block itself (self-cut: the
     walk exits at once with esi=block; the insert splices it in,
     leaving a self-loop the same repair fixes on the next
     freeze). Once per episode; the terminator must be 4-aligned,
     not in the traced chain, with a readable predecessor link.
     Never writes into the head struct, the sentinel, or the CRT
     heap header [heapBase, heapBase+0x580).
   - Register-cut fallback (retried every frozen beat, logged
     once): when the memory cut was declined, or the freeze
     persists a few beats after it, writes the walk cursor (esi
     for +0x10, edi for +0x14) to the terminator's predecessor,
     verified live that the next load from it is a far-side node
     whose far link is readable -- so the walk's next load exits.
     This is what unblocks the non-cyclic (linear-garbage) case,
     where the walk is already past the back edge. Skipped for a
     few beats after a memory cut to let that land; never used
     for the self-cut (it needs no cursor move).
   - If the trace terminates normally (a node satisfies the exit
     comparison) or no terminator exists, it logs and declines --
     no cut fires.

### Verification

- Local NDK build exit 0 (only pre-existing warnings); `.so`
  contains the new `[1B9FC5]` strings, zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[1B9FC5] bin ... head ... first ... last ... sentinel ...
   block ... mid ... dir +0x10 range inverted -- chain ...` -- the
   trace, which names the chain shape and the head's fields (the
   root-cause diagnostic for the game heap's free list).
2. `[1B9FC5] back edge ... -> ... (terminator ...) -- memory cut`
   or `[1B9FC5] register cut: esi -> pred ... -- retrying each
   beat`.
3. The insert completing: `icall_count` past 14407, `game_frames`
   past 3, and either the menu / D3D sync line or the next spinning
   function (with its samples).
4. If it freezes again in 001B9FC5 with the same block and no cut
   line, the trace says why (no terminator / trace terminates) and
   the next round escalates (heap-allocator fix, or a different
   insert-path repair).

## Round 32 (2026-12-08) — the 5-node cycle with no terminator; the self-cut + head repair

### The 10:35 log: the round 31 trace fired and is decisive

- Same sequence to the rehash (57D0 grind icall 2827 -> exit-write
  -> data files -> BF900 -> limiter -> allocator freeze, repair and
  rescue -> string-table lookups "end", "or" -> rehash, 21 slots
  zeroed, memory cut new bucket 27). icall 2827 -> 13955 -> 14037
  -> 14072 -> 14105 -> **14454** (new high, +47 past 14407 -- the
  game did a little more work before hitting the same deterministic
  freeze: same block 0x83911200, same registers).
- The trace (lines 341-342):
  `[1B9FC5] bin 0 head 0x81000010 first 0x00000310 last 0x83890E84
  sentinel 0x81000020 block 0x83911200 mid 0xC1C488CA edx 0xFFFFFFFF
  dir +0x10 range inverted -- chain cycle: 5 nodes [0x00000310
  0x81048BA0 0x83844ABC 0x83890E84 0x81000020] repeat 0x00000310`
  and `[1B9FC5] cut DECLINED (no terminator: last 0x83890E84
  sentinel 0x81000020 block 0x83911200)`.
- Final freeze (30 beats): icall 14454, game_frames 3, eax
  0xC1C488CA, ecx 0x83911200, edx 0xFFFFFFFF, CS 0x81000050 held at
  depth 1, cs 1099/1097. Samples name sub_001B9FC5+0x4C0/0x4D0
  (file offsets 0x2C8874C/0x2C8875C -> recomp_0012.c:55159, the
  loc_001B9FF4 loop) with frameLR sub_001BA030+0x1978.

### Why the block failed as terminator, and why the walk cannot exit

- The forward (+0x10) walk exits only when it loads a node >=
  block (loc_001B9FF4: `esi = MEM32(esi + 0x10); while (ecx > esi)
  repeat` -- recomp_0012.c:55157-55162). The exit test is
  `ecx <= esi`, NOT strictly-greater: loading the block itself DOES
  exit. So the block did not fail on the exit test.
- It failed on the insert that follows the exit. After the walk
  exits with esi, the insert does `edi = MEM32(esi + 0x14)` and
  then `MEM32(edi + 0x10) = ecx` (loc_001B9FFE,
  recomp_0012.c:55164-55171). With esi = block, edi is the block's
  own stale +0x14 link -- free() never writes the block's free-list
  links before the insert (confirmed in the sub_001BA030
  disassembly: it writes [ebx+8]/[ebx+0xc]/[ebx+2] for coalescing,
  never [ebx+0x10]/[ebx+0x14]) -- and round 31's validation found
  that stale value is not a known list node (not first/last/
  sentinel, not in the traced chain). Letting the insert write
  through it would be a wild write. That is the exact reason.
- The direction was chosen wrong, which is why the walk is in this
  shape at all: first (0x00000310) is garbage, so (last - first)
  is negative as a signed 32-bit value, cdq sets edx = -1, and the
  signed halving yields the garbage midpoint 0xC1C488CA, above every
  real block -- so the walk went forward when it should have gone
  backward (a backward walk from last exits at once: last < block).
- Ruled out explicitly: a null terminator (this walk has no null
  test -- loading MEM32(0 + 0x10) would fault); a node from another
  bin (the insert splices the block between the exit node's
  neighbours, so it would corrupt that bin's list); a register cut
  to an exit value (no exit value exists except the block itself,
  and the memory cut below already puts the block in the chain).
- What the trace's fields mean, corrected: [head+0x20] and
  [head+0x24] ARE the sentinel's links (sentinel = head + 0x10, so
  head+0x20 = sentinel+0x10 = first = lowest block, head+0x24 =
  sentinel+0x14 = last = highest block). There are no separate
  first/last fields. 0x81048BA0 in the chain is not a bin head (it
  does not fall on the head stride from 0x81000010); whether it is
  a free block or control data is decided live by the validation
  below. No evidence about other bins: the trace only covers bin 0
  (the frozen walk's bin).

### The fix: self-cut + head repair (RECOMP_1B9FC5_REPAIR, no new switch)

Three writes, once per episode, in this order, gated on the trace
proving the shape (ascending cycle, no round-31 terminator, all
traced nodes below the block):

1. Stage the insert's far-side link: `MEM32(block + 0x14) = pred`,
   the highest validated chain node below the block (0x83890E84
   here). The block's +0x14 is stale; the insert reads it as edi
   right after the exit and writes `MEM32(edi + 0x10) = block`, so
   it must be a known node in THIS bin first.
2. Repair the head's range: `MEM32(head + 0x20) = lowest` (lowest
   validated chain node, 0x83844ABC here) and `MEM32(head + 0x24)
   = block` (the new highest). These are the same fields the
   game's own insert writes on every end-insert, now set to their
   semantically correct values. Without this, the midpoint stays
   garbage-high and every future walk in this bin goes forward
   into the block's self-loop -- a freeze this repair could not
   then fix, because a block self-loop's back edge is the block
   itself. With it, the midpoint is (lowest + block) / 2, future
   walks take the correct direction, and the next insert that
   exits at the block rewrites the block's links, healing the
   self-loop.
3. Break the cycle: `MEM32(pred + 0x10) = block` -- the back edge
   (last's next, which pointed at the sentinel). The walk's next
   lap loads the block and exits (block <= block). A seq-cst fence
   sits between the preparatory writes and this cut: the walk can
   only reach the block through this cut, so (1) and (2) must be
   visible first.

Validated nodes only: a chain node counts as a free-list block
when `MEM16(node) == 0x4246` ('FB', written by the insert itself)
and `(MEM8(node + 2) & 0x3F) == bin`, 4-aligned, below the block,
and >= 0x80000000 (the game-heap range -- this also rejects the
garbage first 0x310 and the sentinel, whose "header" is the head
struct itself). Nothing is hardcoded to bin 0: bin, head and chain
all come from the frozen walk. Ascending walk only -- a descending
no-terminator cycle falls through to the existing DECLINED branch.

The insert leaves the block self-looped (`MEM32(block + 0x10) =
esi = block` and `MEM32(block + 0x14) = block` -- loc_001B9FFE
with esi = block); that is unavoidable, because no node above the
block exists in this bin, so the walk can only exit at the block
itself. Residual window, stated honestly: a later free in this
bin of a block with address in (midpoint, block) takes the
backward walk and spins on the block's self-looped +0x14; the same
trace will diagnose it and the next round can add a post-insert
fixup of the block's links. The head lock byte (+0x38), the table
pointer and the head address itself are never touched.

### Verification

- Local NDK build exit 0; `.so` (96,059,936 bytes) contains the
  new `[1B9FC5] self-cut ...` strings, zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols. (The build's terminal
  output was lost to a service restart mid-build; the fresh .so +
  .o timestamps and the strings in the .so are the verification.)
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[1B9FC5] self-cut: staged block+0x14=0x83890E84, head first
   0x83844ABC last 0x83911200, back edge 0x83890E84 -> block
   0x83911200 -- memory cut + head repair` (or a DECLINED variant
   naming which write failed or that no pred/lowest validated).
2. The free completing: `icall_count` past 14454, `game_frames`
   past 3, and either the menu / D3D sync line or the next spinning
   function (with its samples).
3. If it freezes again in 001B9FC5, the trace decides the next
   round: a 1-node cycle at the block means the residual
   (midpoint, block) window above; any other shape is a new
   diagnosis.

## Round 33 (2026-12-08) — the self-cut worked; the backward-walk cut fired twice; new freeze in sub_001D2AA0 (zero-stride chain walk)

### The 11:49 log: the round 32 self-cut worked, the predicted residual happened

- Same sequence to the rehash (57D0 grind icall 2823 -> exit-write
  -> data files -> BF900 -> limiter -> allocator freeze, repair and
  rescue -> string-table lookups "end", "or" -> rehash, 21 slots
  zeroed, memory cut new bucket 27). icall 2823 -> 13927 -> 13991
  -> 14040 -> 14063 -> 14408 -> 14432 -> 14475 -> **14537** (new high).
- The self-cut fired (lines 354-355) and the free completed. Note
  the head repair set first to **0x81048BA0**, not 0x83844ABC as round
  32 predicted -- the live validation chose 0x81048BA0 as the lowest
  validated node, so 0x81048BA0 IS a valid free block (FB-marked,
  correct bin).
- The predicted residual happened (lines 366-367, 378-379): the next
  free in bin 0, block 0x83910980 (just below 0x83911200), took the
  BACKWARD walk (dir +0x14, range ok) and hit the block's self-loop
  (1-node cycle [0x83911200]); the back-edge cut
  (`0x83911200 -> 0x81048BA0`) fired TWICE in the same frozen episode
  (t=+229s and t=+237s, icall frozen at 14475 throughout) and only the
  second unblocked the walk (game advanced to 14537 at t=+239.2s).

### Why the first backward-walk cut did not take (and why it re-fired)

- The RE-FIRE is proven. `b9fc5MemCutDone` resets when
  `frozenSamples == 0`, and `frozenSamples` resets whenever the
  GLOBAL `g_icall_count` changes -- worker threads advance it even
  while the render thread is frozen. The +43 worker burst at t=+231s
  (14432 -> 14475) reset the episode, re-armed the latch, and the
  repair fired again at t=+237s when frozenSamples reached 3. The
  once-per-episode latch is defeated by the global counter: any worker
  progress resets the episode while the render thread is still frozen.
- The FIRST CUT's failure to take effect is NOT provable from the
  log, and the report says so honestly. The trace at the second cut
  re-read `[0x83911200+0x14]` LIVE and still found the self-loop, so
  the first cut's value did not persist to t=+237s. But no writer can
  produce that: the walk is read-only (recomp_0012.c
  loc_001B9FE8/loc_001B9FF4 -- pure loads, exit test only), the
  insert's five writes + `MEM16(block)=0x4246` never touch
  `[0x83911200+0x14]` for this exit (edi=0x81048BA0, esi=0x83844ABC),
  a second free(0x83910980) would exit at once on the cut value (so
  no double-free re-freeze), and no heartbeat repair writes
  0x83911214 (self-cut gated on termNode==0; heap/26E380/allocator
  repairs touch other ranges). And the self-cut staging PROVES
  `heapMem32Write` to `[0x83911200+0x14]` IS guest-visible (the
  B-insert read the staged pred as its edi). So the log cannot
  distinguish "write did not land" from "write reverted by an
  unidentified writer".
- Reliability fix (this round): the ordinary back-edge cut now
  retries EVERY frozen beat (idempotent -- same address, same value),
  verifies itself by re-reading the slot after the store and logging
  the value (`STALE` if it is not the terminator), and the register
  cut joins from the NEXT beat instead of after eight
  (`frozenSamples <= b9fc5MemCutFrozen` instead of `< 8` -- the old
  suppression waited ~16 s before the second channel could join, and
  this log proved the first memory cut can fail to take effect). The
  round-32 self-cut (termNode==0) stays once per episode: it rewrites
  head first/last, which must not repeat after the free completes.
  The next log's verify values distinguish "write did not stick" from
  "write reverted later".

### The new freeze: sub_001D2AA0 under sub_001D2B50, icall 14537

- From t=+239.2s (~151 s, 19 beats): icall frozen at 14537,
  game_frames 3, esp=0x00F7F36C, eax=0x10010000, ecx=0x83978600,
  edx=0x83949B00, last_icall=0x002D7CA0 (a real guest address),
  stack_ret=0x001D2B60,0x002D7CB2,0x002BE3FC,0x00040290. The deadlock
  detector fired repeatedly but its CS owner record is EMPTY
  (unbalanced leave) -- stale/unreliable, as in earlier rounds.
- PC resolution (shift +0x20, confirmed by THREE anchors: 57D0+0xC7C
  file offset 0x23158D0, 1D2B50+0x19C file offset 0x23EB204,
  1D2AA0+0x7D4 file offset 0x23010C8; local .so function starts
  0x2314C34 / 0x23EB048 / 0x23008D4). addr2line on the local .so:
  001D2AA0+0x304 -> recomp_0013.c:37510 (loop head, loc_001D2AB2);
  +0x794/0x7AC/0x7D4 -> 37546 (advance, loc_001D2AEF); +0x804 ->
  37549 (loop-back); 001D2B50+0x19C -> 37633 (the call site).
- What the functions do (recomp_0013.c:37472-37557, 37611+;
  recomp_0020.c:22310+): sub_002D7CA0 releases the global object at
  0x523624 (`ecx = MEM32(0x523624)`, calls 001D2B50, then an indirect
  call through MEM32(0x37DB6C)). sub_001D2B50 is the
  Release/destructor: if MEM32(object+0x28)!=0 it calls 001D2AA0,
  then MEM32(object)-=4 and an indirect call. sub_001D2AA0 walks a
  child-pointer chain: esi=MEM32(arg); each node header MEM32(esi)
  splits into high word (compared to 0xB0000, the releasable-child
  marker) and low 16 bits edi (child index/stride); advance is
  eax=MEM32(esi+edi*4), esi+=edi*4, loop while eax!=0.
- The loop: the header is 0x10010000 (constant heartbeat eax), so
  edi = 0x10010000 & 0xFFFF = 0 -- a ZERO-STRIDE self-loop. The
  advance reads MEM32(esi+0), the header itself (non-zero), and
  esi+=0, forever. The high word 0x1001 never equals 0xB0000, so the
  release branch never fires (no sample PC ever lands in
  0x001D2AC8-0x001D2AE6). ecx=0x83978600 is the object being released
  (001D2B50's esi=ecx; 002D7CA0 loads it from 0x523624),
  edx=0x83949B00 another game-heap object pointer. Same corrupt-chain
  family as 26E380/1B9FC5 -- not a counter/bitmask wait and not a lock.
- Fix (new switch `RECOMP_1D2AA0_REPAIR`, default 1): heartbeat-gated
  (frozenSamples>=3, sampler naming 001D2AA0 or its caller 001D2B50),
  live-verified each beat (node non-zero, 4-aligned, header non-zero
  with low 16 bits zero), writes 0 to the walked node's header -- the
  walk's own exit value, so the advance reads 0 and 001D2AA0 returns
  and 001D2B50 continues with the game's own post-walk path. Retried
  every frozen beat until the walk advances; post-write verify read
  logged (STALE / WRITE FAILED if it does not stick). Declined when
  the node IS the object itself (001D2B50 later does MEM32(object)-4,
  so zeroing the object's first field would fault), when unaligned or
  unreadable, or inside the CRT heap header. Never writes a bin head,
  the string table, or the 1B9FC5 state. A register cut cannot work
  here (the stride is re-derived from the header every lap), so the
  memory cut is the only channel.

### Verification

- Local NDK build exit 0 (full build, all targets); `.so`
  (96,063,608 bytes) contains the new `[1D2AA0] zero-stride cut ...`
  and `RECOMP_1D2AA0_REPAIR` strings and the new `[1B9FC5] back edge
  ... -- memory cut (verify ...)` format, zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[1D2AA0] zero-stride cut: node 0x........ hdr 0x10010000 object
   0x83978600 -- wrote 0 (verify 0x00000000) #1` (or a DECLINED
   variant naming which guard failed), then `icall_count` past 14537,
   `game_frames` past 3, and either the menu / D3D sync line or the
   next spinning function (with its samples).
2. If it freezes again in 001D2AA0 with the same node/header, the
   verify value decides the next round: `verify 0x10010000 STALE`
   means the write does not stick (write-path problem); a verify of 0
   with the walk still frozen means the node is re-populated or the
   sampler's esi is stale.
3. If it freezes again in 001B9FC5, the back-edge lines now carry
   `(verify 0x........)` -- a STALE there proves the write-path
   problem for the game-heap list too, and a `[1B9FC5] register cut:`
   line shows the second channel joining.

## Round 34 (2026-12-08) — not a freeze: SIGSEGV right after the 26E380 cut; a LOAD from guest VA 0xFFFFFFFF

### The event

The 13:06 log's ZIP holds two sessions. The current session (8 lines)
only did onCreate + XBE import and never started the game ("waiting for
explicit game start"). The PREVIOUS session crashed: SIGSEGV, status 11,
reason 2, pid 3495, rss 347312 KB. It reached icall 13956 and froze ~6 s
in the 26E380 lookup of "end" (eax=0x00F8007E, bucket 11, hash 0x3246B),
then the [26E380] repair fired once (bucket 11 slot zeroed, "cycle back
edge -> null cut") and the FATAL line followed immediately:

    FATAL NATIVE SIGNAL: B fault_addr=0x762A938000 fault_guest_va=0x100000000
    si_code=2 pc=0x764491DD3C guest eax=0xFFFFFFFF ecx=0xB edx=0x3246B
    esi=0x349778 ("end") esp=0x00F7F3DC icall_count=0x3684=13956

### Which build crashed: indeterminate (rounds 29-33)

The log has no commit marker (app version is 0.2.0 for all builds).
The slot-zeroing ("bucket 11 slot ... zeroed") proves round 29 or later;
the 26E380 lookup repair is byte-identical in rounds 29-33 (round 30
changed only the rehash cut, 31 added 1B9FC5, 32 changed the 1B9FC5
self-cut, 33 added 1D2AA0 + the 1B9FC5 retry -- none touched the lookup
path), and the game never reached 1B9FC5/1D2AA0, so those lines cannot
discriminate. Timing (session started 13:04, 22 min after the round 33
CI green + install message) makes 32 or 33 most likely, but that is not
proof. The implication is limited: the crash can happen on any build
from round 29 on, so "install round 33" is NOT the answer -- a new fix
was needed regardless.

### PC resolution (shift +0x20, four anchors agree)

Device .so base 0x7643E16000. Crash pc 0x764491DD3C -> file offset
0xB07D3C -> local 0xB07D1C. Anchors (device file offset vs local
symbol): 57D0+0xC7C 0x2315ED0, BED7C+0x2F4 0xA50E30, F2CC5+0x3320
0x1F4321C, 70B60+0x42C 0xB2949C -- all local+0x20. The pc resolves to
sub_0026E380, recomp_0016.c:34423, `eax = MEM32(eax)` -- the walk
advance at loc_0026E3E5. Faulting instruction `ldr w8, [x8, x9]`
(0xB8696908): x8 is the guest eax (0xFFFFFFFF), x9 the guest base
(0x752A938000). Host backtrace: 0026E380 <- 00270B60 (42167) <-
002687B0 (16983) <- 0026A570 (23033) <- 00268A70 (17354) <- 000E6410
(99488) <- 000120E0 (2602, game main).

### What 0x100000000 is

A 4-byte load at guest VA 0xFFFFFFFF spans the top of the 4 GB guest
window: byte 0xFFFFFFFF is the last mapped byte, the fault is reported
at the first unmapped byte (base+0x100000000). fault_guest_va is a
page-boundary artifact; the real poison is -1. This is the exact
signature the round 18 comment documents for the 1D0EA0 crash
("base+0xFFFFFFFF = 0x762C5EFFFF, crossing into the unmapped page at
0x762C5F0000 ... the real poison is -1"), in a different function.
si_code=2 is SEGV_ACCERR: the page past the window is a PROT_NONE
reservation, not an unmapped hole.

### How the cursor became -1 (and what is NOT provable)

The link at 0x00F8007E was 0x00F8007E (self-loop) at trace time and
through 6 s of heartbeats (eax=0x00F8007E at t=+100.6/+102.6/+104.6/
+106.6 s); it became 0xFFFFFFFF in the window between the last
heartbeat and the crash, i.e. during/just after the repair's two
writes. The repair is exonerated as the writer: both writes are 0
(heapMem32Write(back, 0) and heapMem32Write(slot, 0), code-read), and
no heartbeat code writes 0xFFFFFFFF to eax or to 0x00F8007E (the only
*g_hb_eax writes are the bin-0 head rescue, gated on 001F2CC5 samples,
and 0 for register cuts). The walk is read-only; its only eax
assignment in the loop is the advance. So the -1 came from an
unidentified garbage writer (same family as round 18's -1 stack slot,
"writer not provable statically") -- same honest limit as round 33's
first-cut mystery. The crash is LATENT, not a repair regression:
round 33 did not touch this path, and the same cut fired without
crashing in rounds 29/30/32 -- the crash is timing-dependent (the
poison appeared in the final window). The repair unblocked the walk
and the walk then dereferenced the poisoned link.

Why a heartbeat repair cannot fix this reliably: the walk reads the
poisoned link and faults within ~2 iterations (microseconds); the
heartbeat beats every 2 s. A verify-and-re-cut (round 33's pattern)
cannot win that race either -- the process is dead before the next
beat. The fix therefore lives in the fault handler, which catches
the fault AFTER it happens.

### The fix (native_entry.cpp only; Windows untouched)

RECOMP_NEG1_READ_ZERO (default 1): mmioFaultHandler now checks, before
xbox_PosixMmioFault, whether the fault is a LOAD whose faulting byte
is exactly base+0x100000000 (rel == 0x100000000 -- the access spans
the top of the guest address space; no legitimate guest access can do
that, only a poisoned -1-ish pointer can). If so, and the faulting
instruction decodes as a load (single or pair, general registers only;
FP/SIMD declined), the runtime's own A64 decoder (mmio_emulate_a64,
the same one the trapped-MMIO path uses) emulates the load as 0 and
advances pc by 4 -- so the walk's advance sets eax=0 and takes its
own "not found" exit to the insert. Stores are NEVER emulated (a store
to -1 still dies with a crash report, as before). Anything the decoder
does not understand falls through to xbox_PosixMmioFault / the crash
report exactly as before. The switch is cached at handler install
(getenv is not async-signal-safe; the handler only reads the cache).
A counter (g_neg1_reads_emulated) is published to the heartbeat log
as `[NEG1] guest -1 read emulated as 0 (N total)` so the next log
proves the emulation fired. RECOMP_NEG1_READ_ZERO=0 disables it (the
-1 load crashes as before, for A/B).

### Verification

- Local NDK build exit 0 (full build, all targets); `.so`
  (96,074,144 bytes) contains the new `[NEG1] guest -1 read emulated
  as 0 ...` and `RECOMP_NEG1_READ_ZERO` strings and the new
  `moh_neg1_read_emulated` / `neg1_read_zero` symbols, zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- The faulting instruction word from the crash report (0xB8696908,
  `ldr w8, [x8, x9]`) was checked against the pre-decode gate and the
  decoder by hand and by script: op=7, V=0, opc=1 (load), size=2
  (4 bytes), form=0, bit21=1, sub=2 (register offset) -- the decoder
  proceeds and emulates it as a 4-byte load returning 0 into w8.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[NEG1] guest -1 read emulated as 0 (1 total)` (or a higher
   count), then the game past the "end" lookup: `icall_count` past
   13956 (and past 14537), `game_frames` past 3, and either the menu
   / D3D sync line or the next spinning function (with its samples).
   NOTE: the test must start with INICIAR JOGO -- this log's current
   session never started the game.
2. If it crashes again with fault_guest_va=0x100000000, the pc
   decides: a STORE (or an FP/pair load the gate declines) needs the
   gate widened or a different fix; a load at a different fault VA
   is a new poison, not this one.
3. If it freezes again in the "end" lookup with eax=0x00F8007E, the
   repair did not fire -- check the [26E380] lines and frozenSamples.

## Round 35 (2026-12-08) — two repair-reliability failures proven by the 13:23 log (round 33 build, no crash)

The 13:23 log passed the string-table phase cleanly (icall 2801 -> 14512),
the round 32 self-cut fired again and the free completed, and the game
reached a new freeze at icall 14512 (11 beats) in sub_001D2AA0, same object
0x83978600, same registers (eax=0x10010000, ecx=0x83978600,
edx=0x83949B00). Two repairs failed to do their job in this log.

### 1. The 001D2AA0 zero-stride cut DECLINED: node 0

Line 340: `[1D2AA0] zero-stride cut DECLINED (node 0x00000000 hdr
0x00000000 object 0x83978600 node bad)`. The round 33 repair reads its
node from `*g_hb_esi` (the render thread's TLS `g_esi` snapshot), and
that snapshot reads 0 while the walk is frozen with eax=0x10010000 (the
header). The DECLINED line fired only once in 11 beats because
`d2aa0DiagLogged` latches it; the cut path itself was evaluated every
beat and declined every beat -- the gate was fine, the node source was
wrong.

Why the snapshot is 0 is NOT proven: the register model says it should
be live (`#define esi g_esi`, plain TLS global, no `RC_REGS_PROLOGUE`
in this gen tree; the hand-over runs on the render thread just before
`entry()`; eax/ecx snapshots ARE live). The fix does not depend on the
explanation: the node now comes from the object. `sub_001D2B50` passes
the object as the stack argument (`PUSH32(esp, esi)` with esi=object,
recomp_0013.c:37644-37647) and `sub_001D2AA0` loads its cursor from it
at entry (`esi = MEM32(eax)`, `eax = MEM32(esp+4)` = object,
recomp_0013.c:37486-37489). With stride 0 the cursor never advances,
so the frozen cursor IS the chain head `MEM32(object)`. A frozen-header
cross-check (`hdr == frozen eax`) proves the node is the cursor the
walk is on, not just the head: eax is `MEM32(cursor)`, reloaded every
lap at the loop head (loc_001D2AB2). The TLS snapshot stays only as a
fallback, under the same validation. Both sources are logged
(`src obj` / `src esi` on the cut line; esi/objhead/eax on DECLINED),
so the next log decides whether the snapshot is stale. All round 33
refusals are kept (node == object would fault on the later
`MEM32(object)-4`; unaligned/unreadable node; CRT heap header); the
cut still writes 0 to the header, retried every beat, with a verify
read. Under the existing `RECOMP_1D2AA0_REPAIR` switch (default 1).

### 2. The 1B9FC5 back-edge cut fired twice for the same block despite a verified write

Lines 316-317 and 328-329, both for block 0x83910980, same 1-node
cycle [0x83911200], both `back edge 0x83911200 -> 0x81048BA0 (terminator
last) -- memory cut (verify 0x81048BA0)`. The verify PROVES the write
landed, yet the trace re-made the same cycle; only the second cut
unblocked the walk (game to 14512 at t=+111.4s). The render thread
stayed in the same free() throughout (sample before the 2nd cut:
frameLR 001BA030+0x1978); the icall advance 14431 -> 14464 between the
cuts was workers (thunk addresses FE000xxx), not the render thread.

Why the first verified write did not unblock the walk is still NOT
proven, and the code rules out the obvious candidates: MEM32 is
volatile (the walk reloads `[back+linkOff]` every lap at
loc_001B9FE8), the write and the walk share one mapping
(`heapMem32Write` and MEM32 both use `xbox_GetMemoryOffset()`), the
walk is read-only, and the insert's five writes never touch the back
edge for this exit (at the exit, esi is 0x83844ABC -- `[first+0x10]`
from the round 31 trace -- not the block, so `MEM32(esi+0x14)=ecx`
writes `[0x83844ABC+0x14]`, not `[B+0x14]`). No writer can revert the
slot and no cached load can miss it, yet the log shows the walk frozen
~8 s after a verified write. Remaining candidates: a cursor register
loaded before the cut (refuted as the sole mechanism by the volatile
reload) and the render thread not executing loop loads in that window
(samples in `pthread_getspecific`/emutls are consistent with time in
the TLS path, not proof).

What IS proven, and fixed: the register-cut fallback was starved by
the round 33 one-beat suppression. The memory cut fires at
frozenSamples==3 and set `b9fc5MemCutFrozen=3`, so the register cut
was suppressed at exactly the beat it could first run; the next beat
is either "walk done" or a frozenSamples reset (worker icalls advance
the global counter), and when frozenSamples reaches 3 again the memory
cut re-fires and re-suppresses it. The 13:23 log proved it: no
`[1B9FC5] register cut:` line in 11 beats across two episodes, while
the memory cut fired twice. The suppression is removed
(`b9fc5MemCutFrozen` deleted): both cuts now run every frozen beat
alongside each other. Both are idempotent and independent (one writes
the list, the other the cursor), and the memory cut's verify still
distinguishes the channels. The memory-cut retry every beat (round 33)
is what actually unblocked the walk on the second cut, so that
behaviour is unchanged. Under the existing `RECOMP_1B9FC5_REPAIR`
switch (default 1).

### Verification

- Local NDK build exit 0 (full build, all targets); `.so`
  (96,071,328 bytes) contains the new
  `[1D2AA0] zero-stride cut: node ... src obj` / `src esi` strings and
  the updated DECLINED format (`objhead hdr != frozen eax`), zero
  undefined `xbox_`/`recomp_`/`ohci_`/`apu_` symbols.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fixes themselves is the device log.

### What the next log should show

1. `[1D2AA0] zero-stride cut: node 0x........ hdr 0x10010000 object
   0x83978600 src obj (verify 0x00000000) #1` -- no more DECLINED
   node 0 -- then `icall_count` past 14512, `game_frames` past 3, and
   either the menu / D3D sync line or the next spinning function.
2. If it freezes again in 001D2AA0, the DECLINED line now names the
   reason (`objhead unreadable` / `objhead not zero-stride` /
   `objhead hdr != frozen eax` / `esi bad`) with esi, objhead and eax
   -- that decides the next round.
3. If it freezes again in 001B9FC5, there should be no double
   back-edge cut without a `[1B9FC5] register cut:` line joining it
   on the same beats -- the log will show which channel unblocks the
   walk. A `STALE` verify still means the write path itself is at
   fault.

## Round 36 (2026-12-08) — both 1B9FC5 cuts fired (register cut first ever) and the walk still did not unblock in 5 s; the repair goes silent after a landed cut

### The 14:29 log (round 35 build, 380 lines, ~249 s, no crash)

Single session, game started 14:25:29. No `[NEG1]` line (the -1
emulation never fired -- no -1 load this run). No `[1D2AA0]` line: the
game never reached 001D2AA0, so the round 35 fix (1) is STILL
untested. Max `icall_count` 14440 (< 14512 in the 13:23 log, <
14537 round 32 high), `game_frames=3`.

Sequence: 57D0 passed (icall 2826); heap repair fired at t=+26 s
(25 fixes, bins 2,4,5,6,7,8,9,10,+5); heap corrupt again at t=+165 s
(bin 0 flink 0x00F800A6, misaligned 0x00F80094 -- the same garbage
values as the 13:06 crash analysis); string-table phase stalled at
icall 14045 for ~40 s (t=+181 to +222) while the rehash repair zeroed
20 buckets (mostly 0x00F8007E garbage, plus heap-header 0x00F811A0 in
buckets 3 and 25, 0x00F8006C in 6 and 30) and cut the rehash cursor
0x00F8007E self-loop -- the game DID get through it (round 30 repair
working). At t=+228 s icall jumped to 14393: the free() insert froze
again, same shape as round 31 -- block 0x83911200, 5-node cycle
`[0x00000310 0x81048BA0 0x83844ABC 0x83890E84 0x81000020]`, self-cut
fired. Residual free of block 0x83910980 hit the 1-node self-loop
`[0x83911200]`: back-edge memory cut fired with verify 0x81048BA0
AND the register cut fired (`[1B9FC5] register cut: edi -> pred
0x83910980 (next 0x81048BA0) -- retrying each beat`) -- the FIRST
time the register cut has ever been observed, proving the round 35
un-starving works mechanically. Three heartbeats after the cuts
(t=+244/+246/+248) still show eax=0x824ACED0 (mid), ecx=0x83910980
(block), esp=0x00F7F324, the game-heap lock 0x81000050 still held by
tid 1003, icall stuck at 14440. The log ends 5 s after the cuts.

### What is proven about the walk itself (disassembly)

The sample PC at t=+242 s (file offset 0x2C8A03C) resolves to
recomp_0012.c:55147 -- `edi = MEM32(edi + 0x14)` in loc_001B9FE8,
the descending loop's load. The disassembly of the compiled loop
(sub_001B9FC5+0x3BC-0x430) proves it reloads edi from TLS
(`__emutls_get_address` for g_edi, then `ldr w8, [x0]`) and loads
MEM32(edi+0x14) from memory (`ldr w8, [x8, w9, uxtw]`, x8 =
g_xbox_mem_offset) EVERY lap; the load is volatile
(`#define MEM32(addr) (*(volatile uint32_t *)XBOX_PTR(addr))`).
`xbox_GetMemoryOffset()` returns `g_memory_offset`, and
`g_xbox_mem_offset = g_memory_offset` is set once at init -- the
heartbeat's write and the walk's read go to the same host address.
The post-insert code (`loc_001BA15C`) overwrites eax with
MEM32(0x5247F0) at once and then fires an icall and releases the
lock, so eax still 0x824ACED0 + lock still held + esp unchanged
proves the thread did NOT pass the insert: it is still in the walk.

So the paradox is airtight: the loop reloads the exact slot the
memory cut verifiably rewrote, the next lap MUST load 0x81048BA0 and
exit (0x83910980 < 0x81048BA0 is false), and the register cut
independently sets edi to the block, whose next load is also the
terminator -- yet 5 s of heartbeats show no exit. The remaining
candidates are (a) the thread did not execute a lap in that window
(scheduling/deschedule, mechanism unknown), or (b) the 5 s window is
just shorter than the latency seen before (the 13:23 log's walk took
~8 s after the first cut to unblock). The log does NOT prove the cuts
failed. Compiler caching is REFUTED by the disassembly (volatile
load + emutls calls every lap); a different mapping is REFUTED (same
base, verify, trace consistency); a writer reverting the slot has no
known candidate (walk read-only, no other repair writes the game
heap, workers are in kernel waits behind the lock the render thread
holds).

### The real gap: the repair goes silent after a landed cut

After the memory cut lands, the next beat's trace TERMINATES (the
chain now leads to the terminator), so termNode drops to 0 and
neither cut fires again -- the repair concludes "the walk should exit
on its own" and goes quiet, while the freeze persists. The log then
cannot say whether the cursor moved, the slot reverted, or the thread
stalled. The round 36 fix (same `RECOMP_1B9FC5_REPAIR` switch,
default 1) closes that gap:

- Both cuts latch their episode, keyed on (block, mid): back,
  linkOff, terminator, pred, direction, and per-cut counts.
  The latch is NOT cleared by the frozenSamples==0 reset -- worker
  icalls reset frozenSamples mid-episode (rounds 32/33), which would
  clear it exactly when the post-cut beats need it. A stale latch is
  harmless: the live block only runs when the current block/mid match
  it, and the next cut overwrites it.
- Every frozen beat while the current block/mid still match the
  latched episode, one short line logs the LIVE cursor (edi/esi via
  the hand-over) and the LIVE back-link slot (re-read), plus the cut
  counts: `[1B9FC5] live beat: edi 0x........ slot [0x........+0x14]
  =0x........ mem#N reg#N`.
- The register cut is re-applied from the latched pred on those
  beats, but only after re-validating live that [pred+linkOff] is
  still the terminator -- so a stale pred can never send the walk
  elsewhere. The write is idempotent (same pred every beat).

Read the next log this way: slot==term and cursor==back means the
thread is not executing laps; slot reverted to the self-loop means a
writer exists; cursor==pred/term means the walk exited and the freeze
moved on.

### Verification

- Local NDK build exit 0 (full build); `.so` (96,074,448 bytes)
  contains the new `[1B9FC5] live beat:` string; zero new warnings
  beyond the 6 pre-existing ones.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[1B9FC5] live beat:` lines after the cuts, with edi and the slot
   value on every frozen beat -- that decides the mechanism (see
   above) and the next round.
2. `icall_count` past 14440, then the `[1D2AA0] zero-stride cut ...
   src obj` line (round 35 fix (1) still awaits a run that reaches
   14512), `game_frames` past 3, and either the menu / D3D sync line
   or the next spinning function.
3. Let the test run at least 60 s AFTER the freeze before pulling the
   log: the 14:29 log ended only 5 s after the cuts fired, shorter
   than the ~8 s unblock latency seen in the 13:23 log.

## Round 37 (2026-12-08) — the allocator repair waited ~71 s because the sampler names the malloc wrapper, not the allocator; the 26E380 cycle re-forms after a landed cut

### What the 15:12 log proved (round 36 build, 291 lines, ~142 s, no crash)

- The game never reached 1B9FC5 (no `[1B9FC5]` / `[1D2AA0]` / `[NEG1]`
  lines): max icall 14044, game_frames=3. Round 36's post-cut liveness
  is STILL untested -- the run regressed to an earlier phase than the
  14:29 run (icall 14440). Round 36 only touches the 1B9FC5 path, which
  never fired, so this is run-to-run variance in the earlier phases,
  not a round-36 regression.
- Allocator freeze at icall 13890 lasted ~71 s (t=+35 s to ~t=+106 s):
  render thread spinning with eax=0, ecx=bin-0 head 0x00F81180,
  edx=0xFFFFFFFD (split remainder -3), heap bins 0,2,4,5,6 corrupt
  from t=+35 s. `[HEAP-REPAIR]` + `[HEAP-RESCUE]` fired only after a
  `[SAMPLE]` at ~t=+106 s finally named sub_001F2CC5+0x3348; the game
  advanced to 13971 within 10 s.
- Root cause of the delay (proven, code + log): the repair/rescue gates
  require sampleFunc/samplePcFunc == sub_001F2CC5, but 7 consecutive
  samples named the caller sub_002BED7C (frameLR inside the malloc
  wrapper sub_002BEDA3; dladdr reports the nearest symbol below it)
  with the PC in `__emutls_get_address` -- the recompiled code's TLS
  helper. The PC sits in the TLS helper on most beats, so the gate is
  a lottery. addr2line on the sample offsets confirms: frameLR
  0xA5207C = sub_002BEDA3 (recomp_0017.c:145159) -- 2BEDA3 is the
  retrying malloc wrapper (2BEDCF -> 2BEDA3 -> 2BED7C -> 1F0143 ->
  1F2CC5; on NULL it calls 2C430E and retries).
- 26E380 fired twice for the same 1-node cycle (node 0x00F8007E,
  bucket 11): lookup "end" (hash 0x3246B) then "or" (hash 0x162B). Each
  cut unblocked exactly one lookup (icall 13971 -> 14019 -> 14044).
  The verify line proves the re-formation: "verify node 0x00F8007E
  next 0x00F8007E after cut (re-formed)" and the bucket-11 slot held
  0x00F8007E again. The writer is NOT provable from the log: the
  insert's link (node.next = old head) can only produce next=self if
  malloc returned 0x00F8007E AND the slot held 0x00F8007E at the
  insert's read -- but the repair zeroed the slot in the same beat as
  the cut, and the count stayed 32 (no grow/rehash between the
  episodes). Code-level candidates (insert+malloc from corrupt free
  lists) contradict the slot evidence; no other writer is visible in
  the window.
- Final freeze (icall 14044) is only ~6-10 s old at log pull: the render
  thread is at the insert's grow call (sub_0026E2E0,
  recomp_0016.c:34312, calling sub_0026E240 rehash). Unjudged -- the
  rehash re-inserts ~33 entries through the corrupt heap and may just
  be slow. The next log (with the 60 s wait) decides it. The rehash
  repair gate was NOT widened: it needs ebx = the table pointer, which
  only holds inside the rehash itself; opening it on the insert's
  frame would latch the one-shot repair on a false trigger.

### Fix

1. Heap-repair + heap-rescue gates now also accept the allocator
   wrappers sub_002BED7C / sub_002BEDA3 (sampleFunc or samplePcFunc).
   Same `RECOMP_HEAP_REPAIR` switch, same frozenSamples>=3. The
   wrappers only run on the allocation path and the auditor
   independently proves the heap corrupt, so the repair fires ~65 s
   earlier at no extra risk; the rescue keeps its register check
   (ecx == bin-0 head), so a spin in 2BEDA3's retry helper can never
   trigger a bogus cursor write.
2. Diagnostic: the `[26E380] verify node ...` line now also logs the
   node's header (hash +8, len +0xC, string bytes +0x10). The next log
   decides the writer: header == (0x3246B, 3, "end") proves the
   insert's malloc returned 0x00F8007E; garbage words prove another
   writer.

### Verification

- Local NDK build exit 0 (full build); `.so` (96,075,696 bytes)
  contains the new verify string; zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols; only the 6 pre-existing
  warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. The allocator freeze unblocking in ~6 s instead of ~71 s (repair /
   rescue firing on the first frozen beats naming 2BED7C/2BEDA3).
2. `[26E380] verify node ... (re-formed) hash 0x... len ... "..."` --
   the header names the writer.
3. `[1B9FC5] live beat:` lines (round 36 still untested), icall past
   14440, `[1D2AA0] zero-stride cut ... src obj`, game_frames past 3.
4. Whether the 14044 rehash completed or froze (needs the 60 s wait
   after the freeze).

## Round 38 (2026-12-08) — the 001D2AA0 freeze is a NULL head: the walk spins on MEM32(0); the rehash starved ~220 s on the same sampler problem as round 37

### Log (2026-12-08 15:51:54, build 37, 500 lines, ~552 s, no crash)

- Session: game start 15:42:55, ZIP pulled 15:51:54 after the user let
  it run well past the freeze (the 60 s+ wait worked -- this log has
  200+ s on the final freeze).
- icall progression: 2807 (57D0, exit-write unblocks, worker #5) ->
  13943 (allocator) -> 14017 ("end" lookup) -> 14052 ("or" lookup)
  -> 14087 (insert/grow) -> 14433 -> 14442 -> 14473 (free) ->
  14522 (001D2AA0, frozen to the end). game_frames=3 throughout.

### What round 37 proved

1. Allocator gate: PROVEN. Freeze at icall 13943 (eax=0, ecx=bin-0
   head, edx=0xFFFFFFFD, stack_ret 0x002BEDA2) lasted ~8 s (t=+32.7
   to ~+40.8: repair + rescue fired right after the sample naming
   sub_002BED7C), down from ~71 s in the 15:12 log. The wrapper gate
   works.
2. 26E380 verify header: PROVEN, and it names the writer's node.
   The re-formed node 0x00F8007E reads hash 0x36AF1, len 3, string
   "not..." -- and the game's own hash function (recomp_0016.c,
   sub_0026E380: h=len; step=(len>>5)+1; h^=(c+(h<<5)+(h>>2))
   backwards) computes hash("not")==0x36AF1, hash("end")==0x3246B,
   hash("or")==0x162B exactly. The cycle node IS the interned Lua
   keyword "not" (correct bucket 17, not 11). It sits in ~16 of the
   32 old-bucket slots (rehash scan) with next=self. Best-supported
   mechanism (not directly proven -- no log line shows a malloc
   return): the CRT allocator's corrupt free lists hand out the
   same bogus below-heap address 0x00F8007E for many string-node
   allocations (bins point below the heap: 0x00F800A6, 0x00F801B6,
   0x00F80094 in the [HEAP] lines), and each insert links it into
   its own string's bucket; the last link into bucket 11 found the
   old head already 0x00F8007E, hence next=self. The "then" hash
   0x74625B also appears in the heartbeat (ecx) during the grow.
3. Round 36 live-beat: PROVEN. The free() freeze unblocked:
   self-cut for block 0x83911200, then back-edge cut + register cut
   (`edi -> pred 0x83910980`) with `[1B9FC5] live beat: edi
   0x83910980 slot [0x83911200+0x14]=0x81048BA0 mem#1 reg#1` and a
   second episode `mem#2 reg#3`; icall 14473 -> 14522 in ~8 s. The
   register cut re-applied from the latched pred is what unblocks
   the walk (in the 14:29 log, without it, both cuts fired and the
   game stayed frozen for the rest of the log).

### What the 001D2AA0 freeze proved (round 35 refuted)

- The game reached 001D2AA0 at t=+309.5 s (icall 14522, eax=
  0x10010000, ecx=object 0x83978600, edx=0x83949B00) and stayed
  there ~240 s (28 heartbeats, no icall change). The round-35 fix
  was finally tested -- and DECLINED:
  `[1D2AA0] zero-stride cut DECLINED (node 0x00000000 hdr
  0x00000000 object 0x83978600 esi 0x00000000 objhead 0x00000000
  eax 0x10010000 objhead unreadable)`.
- The snapshots are LIVE, so esi==0 and MEM32(object)==0 are real:
  the 1B9FC5 register cut writes *g_hb_esi and the walk answered
  (live-beat lines + icall advance), proving the slot is the live
  g_esi; *g_hb_eax is the mid the 1B9FC5 trace matched. The
  round-35 model ("the frozen cursor IS the chain head
  MEM32(object)") is wrong: the walk loaded esi=0 from a NULL head
  and spins on MEM32(0). The loop head (loc_001D2AB2,
  recomp_0013.c:37510) reloads eax=MEM32(esi) every lap, so the
  frozen eax 0x10010000 IS the null page's stale word at VA 0 (the
  64 MB window starts at VA 0; the walk reads it without
  faulting). 001D2B50 only calls the walk when
  MEM32(object+0x28)!=0, so a NULL head on an object that claims
  children is itself a corruption (head pointer zeroed by the same
  garbage-writer family).
- The walk's own exit is MEM32(esi)==0, i.e. MEM32(0)==0 -- but
  001D2B50 then does MEM32(object)-=4 and dereferences the result,
  so zeroing VA 0 alone would fault at MEM32(0xFFFFFFFC) (NEG1
  only covers base+0x100000000, deliberately narrow). The fix
  must seed the object first.

### The rehash starved ~220 s on sampler naming (same family as 37)

- The insert/grow phase (icall 14087) ran t=+59 s to t=+285 s with
  no icall progress; the [DEADLOCK?] counter reached 220 s. The
  rehash repair gate requires the PC to resolve to sub_0026E240,
  but the gen tree has no RC_REGS_PROLOGUE, so every register
  access goes through __emutls_get_address and the sampler's PC
  almost never lands in the rehash body (one sample in ~22 named
  sub_0026E240+0x820; the rest named the TLS helper with the
  caller frame in sub_0026E2E0+0x1100). The scan + memory cut
  fired once a sample landed, and the game advanced.
- Round 37's reason for NOT widening the gate (ebx only holds the
  table inside the rehash; a lookup-phase trigger would latch the
  one-shot scan) does not apply: a lookup freeze's frame is the
  interning batch (sub_00270B60), and the insert is only the
  caller frame while grow is on the stack -- exactly the intended
  condition. The table validation and garbage-only rule still
  bound the blast radius, and the latch resets whenever icall
  advances.

### Fix

1. 1D2AA0 null-head cut (same `RECOMP_1D2AA0_REPAIR` switch):
   when objHead==0, snapNode==0, frozenEax!=0 with low 16 bits
   zero, probe once per episode (`[1D2AA0] null-head probe: VA0
   ... o28 ... scratch ... stack savedEsi/ret/arg` -- the stack
   words at esp+12/+16/+20 independently confirm the object and
   the frame), then cut only when the live VA-0 word equals the
   frozen header and the scratch reads clean: zero VA 0x1000..
   0x1040, write MEM32(object)=0x1004, then write VA 0=0
   (heapMem32 rejects va<4, so VA 0 is read/written directly
   through the memory offset -- the walk reads it every lap
   without faulting, so it is mapped). The post-walk code then
   reads esi=0x1000, eax=MEM32(0x1000)=0 and calls the release
   callback with a zero-filled object. Order matters: the walk
   can exit the instant VA 0 is zeroed, so the object must
   already be seeded. A dirty scratch blocks the cut; the probe
   line names another address for the next round.
2. Rehash gates (scan + memory cut) now also accept the caller
   frame sampleFunc == sub_0026E2E0, same `RECOMP_26E380_REPAIR`
   switch. Expected: the grow phase completes in ~10-20 s
   instead of ~220 s.

### Verification

- Local NDK build exit 0 (full build); `.so` (96,078,120 bytes)
  contains the new `[1D2AA0] null-head probe:` / `null-head cut:`
  strings; zero undefined `xbox_`/`recomp_`/`ohci_`/`apu_`
  symbols; only the 6 pre-existing warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[1D2AA0] null-head probe: VA0 0x10010000 ...` -- confirms
   MEM32(0)==0x10010000 live; stack savedEsi/arg == 0x83978600
   and ret == 0x001D2B60 confirm the frame.
2. `[1D2AA0] null-head cut: VA0 0x10010000 -> 0, obj head ->
   0x1004 (verify ...)` -- and icall past 14522 (or a crash
   report naming the release callback, which would be the next
   fixable step -- the callback runs with a zero-filled object).
3. The grow/rehash phase completing in seconds, not ~220 s
   (icall 14087 -> 14433 quickly).
4. game_frames past 3.

## Round 39 (2026-12-08) — the 16:50 log is a SIGABRT in the APU voice path: Debug-build assert()s on guest-controlled data; the round-38 null-head cut is still untested

### Log (2026-12-08 16:50:23, build 38, crashed session 314 lines, ~107 s)

- Cleilton: "acho que crashou, pois o aplicativo fechou sozinho".
  Confirmed: `FATAL NATIVE SIGNAL: 6` (SIGABRT),
  fault_addr=0x2B4F00005A10 (garbage -- abort, not a fault address),
  abort_tid=0x5A5B (23131), Android exit info reason=2 status=6. The
  current session (8 lines) never started the game; the crash was in
  the previous session (`moh-runtime-previous.log`, 314 lines,
  `moh-crash-previous.marker` present).
- What the crashed session proved before the abort: 57D0 exit-write
  fired; worker #5 spawned; data files opened;
  BF900/1D0EA0/2DDEB0/2E4780 hooks fired; allocator freeze at icall
  13949 repaired in ~8 s (round 37 gate works -- sampler named
  sub_002BED7C); string-table cycle cut twice ("end" hash 0x3246B,
  then "or" hash 0x162B; verify node 0x00F8007E re-formed as "not"
  hash 0x36AF1); rehash fired (21 buckets zeroed, rehash cursor
  0x00F8007E self-loop memory cut, new bucket 27) and COMPLETED -- a
  sample landed in sub_0026E240+0x7B8 (rehash body) with caller
  sub_0026E2E0+0x1100, so round 38's rehash gate widening WORKED;
  icall advanced 14103 -> 14176 at t=+77 s. Then froze at icall
  14176 in sub_0026DDE0+0x292C (PC in `__emutls_get_address`),
  game_frames=3, and aborted at ~t=+107 s.
- The game NEVER reached 1B9FC5/1D2AA0 in this run (max icall 14176
  < 14473). Therefore round 38's null-head cut is STILL UNTESTED,
  and this crash is NOT a round-38 regression (the 38 code never
  ran -- no `[1D2AA0]` lines).

### Where it crashed (backtrace, resolved against the local .so)

- Host backtrace (module base 0x764475d000): innermost libc frames
  = backtrace internals -> fatalSignalHandler (native_entry.cpp,
  ~+0x437) -> signal trampoline -> libc tgkill -> libc abort() ->
  vp_ring_check (apu_vp.c:1400, dynamic-lead loop calling
  ring_hash_block) -> voice_get_samples (apu_vp.c:2424) ->
  fe_method (apu_vp.c:856 and :883) -> irq_regs_restore
  (kernel_hal.c:521) -> xbox_IrqlCurrent (kernel_hal.c:945) ->
  irql_publish (kernel_hal.c:67). Guest regs in the report
  (esp=0xF7F3A8, icall_count=0x3760=14176) match the render
  thread's frozen state, so the abort happened on the render
  thread, synchronously inside the APU voice-processing path
  (guest MMIO write -> fe_method -> voice processing -> abort).
- CI builds Debug (.github/workflows/android.yml line 362:
  `-DCMAKE_BUILD_TYPE=Debug`) -> NDEBUG is NOT defined -> assert()
  is LIVE on device. The APU voice path contains ~20 `__assert2`
  calls on guest-controlled values.
- Caveat: the backtrace frames do NOT land exactly on call+4 under
  any single delta for apu_vp.c (intersection analysis over all
  four APU frames came out empty), so the exact aborting assert is
  NOT proven -- the frames are approximate/best-effort. The leading
  hypothesis is a failed assert() in the APU voice path on corrupt
  guest data. No direct abort() call exists in xboxrecomp 0.16.0 or
  native_entry.cpp; no assert message appears in the log before the
  FATAL line (whether stderr is captured into moh-runtime.log is
  unverified -- `[APU-*]` fprintf(stderr) lines DO appear -- so the
  absence of a message does not rule out assert()).

### Real bugs found in apu_vp.c (same file, same path)

- `vp_ring_check` assigns `r->cur = b` unconditionally even when
  `b >= r->nblk`; `ring_close_block` then indexes `r->seen[b]` /
  `r->played[b]` unchecked (`b` can be huge because
  `first = cbo - sample_count` underflows). Out-of-bounds
  read/write, heap corruption.
- VOICE_ON: `selected_handle = argument & 0xFFFF` (up to 65535)
  indexes `d->vp.ssl[selected_handle]` with no bounds check; the
  ssl[256] array is followed in MCPXAPUVPState by
  hrtf_headroom/submix_headroom/sample_buf/voice_locked/voice_spin/
  hrtf (incl. `hrtf.current_entry`) -- a corrupt handle writes
  past the array into those fields.
- fe_method's FECV asserts (SET_VOICE_SSL_A/B) check
  `current_voice < 256` where current_voice is int from a uint32_t
  register: a value with the high bit set goes negative, passes the
  assert, and indexes ssl[] at a negative offset. Same pattern for
  the HRTF current_entry asserts (negative passes, indexes
  entries[] negative) and the HRTF-target case (negative
  current_voice passes `< 64` and indexes filters[] negative).

### Fix

1. apu_vp.c: every assert() on guest-controlled data becomes a
   graceful guard with an `[APU-GUARD]` log line (first 40 trips
   total, via `apu_guard_log`): voice_reset_filters, voice_off ssl
   notifier, voice_lock, is_voice_locked, set_hrir_coeff_tar,
   VOICE_ON antecedent (0xFFFF -> skip the pitch link),
   SET_VOICE_SSL_A/B (FECV, incl. negative), SET_CURRENT_SSL
   (argument alignment/bounds), HRIR / HRIR_X (current_entry,
   incl. negative), SSL_SEGMENT_OFFSET and SUBMIX_HEADROOM (method
   alignment), voice_get_samples entry (v), looping stream
   (log-and-continue: the SSL walk does not depend on !loop), SSL
   segment offset/length and seg_len (return -1), voice_process
   entry (v). The HRTF-target case also requires current_voice
   >= 0. Each guard's condition is exactly the assert's condition
   (plus the negative-value hole the asserts missed), so valid data
   behaves identically.
2. `ring_close_block`: return early when `b >= RING_MAX_BLKS`
   (1024).
3. VOICE_ON: only write `ssl[selected_handle]` when
   selected_handle < 256.
4. Deliberately NOT done: blanket-disable asserts via NDEBUG (that
   would turn aborts into silent out-of-bounds accesses). No
   switch: the guards only fire on values that would otherwise
   abort the process, so there is no safe old behaviour to restore.
5. Left alone: get_data_ptr's `assert(entry <= max_sge)` --
   provably unfireable (all callers pass max_sge=0xFFFFFFFF,
   entry <= 0xFFFFF).

### Verification

- Local NDK build exit 0; `.so` (96,078,600 bytes) contains the
  `[APU-GUARD]` format string and `apu_guard_log`; only the 3
  pre-existing InterlockedIncrement warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### Open observation (not a claim)

- The heap auditor at t=+77 s shows ALL 128 CRT heap bins corrupt
  with bin0 flink=0 and lock slot (heap+0x580)=0 -- the heap header
  reads as zeros (at t=+52 s bin0 flink was 0x00F801B6, lock slot
  0x00F81610). Cause unexplained; it is NOT from the repair code
  (no `[HEAP-REPAIR]` ran after t=+36 s). Noted, no cause claimed.

### What the next log should show

1. NO FATAL NATIVE SIGNAL / SIGABRT -- the run continues past
   t=+107 s (icall past 14176).
2. `[APU-GUARD]` lines naming the site and the bad values (e.g.
   `ssl_a voice a=0x10010000`, `get_samples seg ...`) -- the first
   40 trips. These identify which assert would have fired.
3. The game reaching 1B9FC5 / 1D2AA0 (icall 14473+) and the
   `[1D2AA0]` null-head probe/cut lines (round 38's cut is still
   untested).
4. game_frames past 3.

## Round 40 (2026-12-08) — the 18:04 log proves round 39 (no SIGABRT) but the round-38 null-head cut never fired: dirty scratch [0x1000]=0x00100100

### Log (2026-12-08 18:04:35, build 39, single session, 628 lines, ~915 s, no crash)

- No FATAL NATIVE SIGNAL, no crash marker, no exit record: the
  app ran the full session. **Round 39 proven for the crash:**
  no SIGABRT past t=+107 s (the 16:50 crash point).
- **Zero `[APU-GUARD]` lines.** The guards never tripped in this
  run -- the APU voice path never saw a bad guest value this time
  (run-to-run variation; the 16:50 session hit it at ~107 s).
  The guards are therefore still unproven as "would have fired",
  but the no-crash goal is met for this run.
- Timeline (icall): 2807 (t=+20 s, 57D0 phase) -> 13991 (t=+28 s,
  allocator freeze, unblocked in ~8 s -- round 37 proven again)
  -> 14154 (t=+52 s, string-table/rehash phase; 21 rehash buckets
  zeroed, sample in sub_0026E240+0x8B4 at t=+83 s; rehash
  completed in ~30-40 s, not ~220 s starved -- round 38's widened
  gates proven improved) -> 14503 (t=+93 s, free() freeze;
  1B9FC5 self-cut, back-edge cut, register cut, live beat mem#1/
  reg#1 then mem#2/reg#3 -- round 36 proven again) -> 14551 ->
  14611 (t=+117 s, in sub_001D2AA0). game_frames=3 throughout.
- The game then froze in sub_001D2AA0 at icall 14611 for ~798 s
  until the log was pulled. The render thread spins in the walk
  (samples in sub_001D2AA0+0x2xx..0x8xx and in
  `__emutls_get_address`/`pthread_getspecific` with caller frame
  sub_001D2B50+0x19C).

### Why the null-head cut never fired

- The probe fired once (t=+125 s):
  `[1D2AA0] null-head probe: VA0 0x10010000 obj 0x83978600 o28
  0x00000001 scratch[0x1000]=0x00100100 [0x1004]=0x00000000 stack
  savedEsi 0x83978600 ret 0x001D2B60 arg 0x83978600`.
- Round 38's cut gate required the live VA-0 word to equal the
  frozen header AND the scratch to read clean (s0==0 && s4==0).
  VA0 0x10010000 == frozen eax 0x10010000, [0x1004]==0 -- but
  **[0x1000]=0x00100100, not zero**. The cut was blocked by its
  own clean-scratch gate for the whole ~790 s freeze (the probe
  is latched once per episode and the episode never ends while
  icall is frozen, so no re-probe either).
- The walk itself (recomp_0013.c:37477, sub_001D2AA0) is now fully
  understood: `esi = MEM32(object)`; return at once if
  `MEM32(esi)==0`; else loop `header = MEM32(esi)`, stride =
  header & 0xFFFF, `next = MEM32(esi + stride*4)`, `esi +=
  stride*4`, loop while next != 0; release branch when
  (header & 0xFFFF0000)==0xB0000. With esi=0 and MEM32(0)=
  0x10010000 the stride is 0 and the next word is nonzero, so
  the loop never exits. Zeroing VA 0 unblocks the current spin
  (next lap reads eax=MEM32(0)=0 and falls through to return);
  seeding MEM32(object) matters for the next call and for
  001D2B50's post-walk `MEM32(object)-=4` (recomp_0013.c:37633):
  head becomes W-4, esi=W-4, eax=MEM32(W-4), then the indirect
  release call through MEM32(0x37DB6C) with (esi, eax).
- The `[DEADLOCK?]` line naming CS 0x00382804 "held by thread
  1009 (took it at guest 0x001EFE62, depth 1)" is the detector
  reporting the last thunk call's CS, not a second blocker: the
  render thread's last thunk was RtlLeaveCriticalSection
  (ordinal 294), which cannot block, and the samples prove it is
  spinning in pure guest code in 001D2AA0. Noted as a secondary
  observation: if the game unblocks past 1D2AA0 and then stalls
  on CS 0x00382804, that becomes the next diagnosis.

### Fix

1. 1D2AA0 null-head scratch scan (same `RECOMP_1D2AA0_REPAIR`
   switch): instead of the hardcoded 0x1004 seed, scan W in
   0x1004..0x1100 and take the first W with MEM32(W)==0 AND
   MEM32(W-4)==0. The walk only needs such a pair: the next call
   returns at once (MEM32(W)==0), and the post-walk lands on
   W-4, whose word is 0, so the release callback gets a
   zero-filled object -- the same shape round 38 designed for
   W=0x1004. Nothing in the scratch is ever written (round 38
   zeroed 0x1000..0x1040); the only writes are MEM32(object)=W
   and VA 0=0, so a dirty [0x1000] can no longer block the cut.
2. The probe now also dumps the 16 scratch words 0x1000..0x103C
   (`[1D2AA0] null-head scratch:`), once per episode, so the
   next log shows what actually lives in the scratch.
3. New decline line `[1D2AA0] null-head NO SCRATCH: ...` (once
   per episode) if no zero pair exists in 0x1004..0x1100.

### Verification

- Local NDK build exit 0 (cmake-build2); `.so` (96,079,824
  bytes) contains the new `[1D2AA0] null-head cut:` /
  `null-head scratch:` / `null-head NO SCRATCH:` strings; zero
  undefined `xbox_`/`recomp_`/`ohci_`/`apu_` symbols; only the
  6 pre-existing warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[1D2AA0] null-head cut: VA0 0x10010000 -> 0, obj head ->
   0x... (verify obj ... VA0 0x00000000 w 0x00000000 w-4
   0x00000000)` -- and icall past 14611 (or a crash report
   naming the release callback, which would be the next fixable
   step -- the callback runs with a zero-filled object).
2. `[1D2AA0] null-head scratch:` naming the 16 scratch words
   (0x1000 should still read 0x00100100; the chosen seed W is
   logged in the cut line).
3. game_frames past 3.

## Round 41 (2026-12-08) — the 18:46 log proves round 40 (null-head cut fires) but freezes in sub_0026E380 called from sub_0026DDE0, where the 26E380 repair gate is blind

### What the 18:46 log proved (build 40, 465 lines, ~334 s, no crash)

- **Round 40 PROVEN -- the null-head cut fired and worked:**
  `[1D2AA0] null-head probe: VA0 0x10010000 obj 0x83978600 o28
  0x00000001 scratch[0x1000]=0x00100100 [0x1004]=0x00000000`,
  `[1D2AA0] null-head scratch: 00100100 00000000 00000000
  6C617620 76206575 ...` (words at 0x100C.. hold the ASCII
  " value value value" -- string data, not zeros), then
  `[1D2AA0] null-head cut: VA0 0x10010000 -> 0, obj head ->
  0x00001008 (verify obj 0x00001008 VA0 0x00000000 w 0x00000000
  w-4 0x00000000) #1`. The game advanced past 001D2AA0:
  icall 14508 -> 14615.
- **Round 39 again:** no SIGABRT, zero `[APU-GUARD]` lines.
- **Round 37 again:** allocator unblocked in ~8 s (samples named
  the malloc wrapper sub_002BED7C, the round-37 gate).
- **Round 36 again:** free() unblocked twice (self-cut at 14421,
  then a 2-node cycle [0x83911200 0x83913630] at 14615 with
  back-edge + register cut + live beat).
- **New record: icall 15069** (previous max 14611).
  Progression: 2807 -> 13905 -> 13986 -> 14032 -> 14074 (rehash
  phase, ~110 s) -> 14421 -> 14432 -> 14457 -> 14508 -> 14615 ->
  15069. game_frames=3 throughout; menu still not proven.
- **Surface loss/reattach mid-run** ("surface loss reported;
  detach queued" at t~+219 s, "surface reattach queued" twice
  near the end): background mode handled it, no crash, game kept
  running. Not a blocker.

### The new freeze: sub_0026E380 via sub_0026DDE0 at icall 15069

- From t=+212 s to the end of the log (t=+334 s, ~122 s) icall
  is stuck at 15069. Every sample names the same caller:
  `caller frameLR=... sub_0026DDE0+0xB40 (file offset 0xB0B638)`,
  PC in `__emutls_get_address` / `pthread_getspecific`.
- The `+0xB40` is a HOST offset (the sampler prints
  `frameLr - dli_saddr`). `llvm-addr2line` on the local .so at
  file offset 0xB0B638 resolves to `sub_0026DDE0`,
  recomp_0016.c:33391 -- `MEM32(ebp + 4) = eax;` at
  loc_0026DE74, the instruction right after the
  `RECOMP_ABI_CALL(0x0026E380, sub_0026E380)` at
  recomp_0016.c:33388 (loc_0026DE60). The frameLR is the return
  address, so the thread is INSIDE sub_0026E380, called from
  sub_0026DDE0's per-constant loop (the Lua chunk constant
  loader: it interns one constant string per iteration via
  26E380, then dispatches on the constant-type tag).
- The frozen registers are live (recomp_types.h: eax/ecx/edx/esp
  and ebx/esi/edi are TLS globals, `g_eax` etc.): eax=0x00F8007E,
  ecx=edx=0x5183C1C2, esp=0x00F7F2B4, stable across the whole
  freeze.
- Why the spin is the bucket-chain walk (recomp_0016.c:34415+),
  not the hash loop: the hash loop (`eax -= step`, step =
  (len>>5)+1 >= 1, exit when eax < step unsigned) provably
  terminates -- eax strictly decreases every iteration, so a
  122 s freeze with a constant eax cannot be the hash loop. The
  chain walk (`eax = MEM32(eax)`, repeat while eax != 0) is the
  only non-terminating loop in 26E380. The frozen eax
  (0x00F8007E) is the same poisoned node as every previous
  26E380 freeze, and the 18:46 log itself shows it as a 1-node
  self-loop ("chain cycle: 1 node, repeat 0x00F8007E, back edge
  0x00F8007E -> 0x00F8007E", lines 238/254) -- a walk on that
  node never advances eax.
- Open question, stated honestly: ecx=edx=0x5183C1C2 does not fit
  the walk's usual values (earlier freezes showed ecx=bucket 11,
  edx=hash). It is not explained by the bucket computation
  ((count-1) & hash with count 32 gives a 0..31 index) nor by
  the cmpsb counter (which decrements and breaks at the first
  mismatching byte). It does not change the fix: the chain trace
  starts from curEax only, and the bucket/string diagnostics
  fail gracefully (the bucket check `(cnt-1) & hash == bucket`
  rejects 0x5183C1C2 and logs "unreadable" instead of writing).

### Why the 26E380 repair never fired: the gate is blind to 26DDE0

- The repair gate requires `sampleFunc`/`samplePcFunc` to be
  sub_0026E380, sub_00270B60 or sub_0026BD60. During the 15069
  freeze every sample named sub_0026DDE0 (frameLR = return into
  the caller) with the PC in the TLS helper -- neither matches
  -- so the gate stayed closed for ~122 s even though
  frozenSamples was far past 3 and the frozen eax is exactly
  the cycle the repair cuts.
- Contrast with the same log's earlier phase: the "end"/"or"
  lookups fired the repair (lines 238-258) because those samples
  named sub_00270B60, which IS in the gate list. The repair
  itself works; only the gate is blind to this caller.
- Same family as round 37 (allocator gates had to accept the
  malloc wrappers sub_002BED7C/sub_002BEDA3) and round 38
  (rehash gates had to accept the insert frame sub_0026E2E0):
  the sampler names the caller, the gate needs the callee's
  callers.

### Fix

1. 26E380 repair gate (same `RECOMP_26E380_REPAIR` switch, no
   new switch): accept `sampleFunc`/`samplePcFunc` ==
   "sub_0026DDE0" alongside 26E380/270B60/26BD60. The trace
   below the gate is self-validating -- it cuts only when it
   actually finds a cycle by tracing from curEax (bounded
   64-node visited set) -- and the slot-zeroing keeps its own
   bucket/hash validation, so widening the gate cannot write
   blind. No other gate needed a change: the rehash repair
   already fired in this log (20 buckets zeroed, lines 275-295).

### Verification

- Local NDK build exit 0 (cmake-build2); `.so` contains the
  unchanged `[26E380]` strings; zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols; only the 6
  pre-existing warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26E380] chain cycle: 1 node, repeat 0x00F8007E ...` and a
   cut line at icall 15069 (the gate now opens on the 26DDE0
   samples), then icall past 15069.
2. game_frames past 3.
3. If the bucket diagnostic logs "bucket ... unreadable", that
   is the expected graceful failure for the 0x5183C1C2
   ecx/edx -- the chain cut is the part that matters; the slot
   may need a follow-up once the next freeze names the bucket.

## Round 42 (2026-12-08) — the 19:37 log proves round 41 (game passes 15069) but crashes with SIGSEGV: runaway recursion in the Lua constant loader overflows both stacks

### What the 19:37 log proved (build 41, 444 lines, ~192 s, SIGSEGV)

- Round 41 PROVEN: the 26E380 repair fired three more times with
  caller 26DDE0 (lookups "attempt to ", "concatenate", " a ",
  each cut unblocking exactly one lookup) and icall advanced
  15069 -> 15102. New record at crash: icall 15106 (0x3B02).
- Round 40 PROVEN again: the null-head cut fired
  (`obj head -> 0x00001008`, verified). Round 36 PROVEN again:
  free() unblocked (self-cut + back-edge/register cuts, live
  beats mem#1/reg#1 and mem#2/reg#3). Round 37 PROVEN again:
  allocator unblocked in ~8 s. No SIGABRT, zero `[APU-GUARD]`.
- game_frames=3 throughout. Menu still not proven.

### The crash: SIGSEGV from host + guest stack overflow (not a freeze)

- `FATAL NATIVE SIGNAL: B` (SIGSEGV), si_code=2 (SEGV_ACCERR),
  fault_addr=0x763D62CF30, fault_guest_va=0x112309F30, pc
  resolved (shift measured via known symbol: sampler so base
  0x764435D000, validated by sub_0026DD90+0x3A0 at file offset
  0xB90604 and sub_0026E380+0x840 at 0xB098C0) to
  sub_0026DDE0, recomp_0016.c:33294. The backtrace (guest
  frames): sub_0026DDE0 -> sub_0026EC00 -> sub_0026F430 ->
  sub_002708D0 -> sub_002706B0 -> sub_0026DDE0, i.e. the loader
  re-enters 26DDE0; the 2706B0->26DDE0 and 2708D0->2706B0 edges
  are confirmed in recomp_0016.c.
- Guest esp collapsed 0x00F7F2A8 -> 0x00000028 between t=+180 s
  and t=+188 s (heartbeats), i.e. the 8 MB guest stack
  (0x00780000..0x00F80000) was fully consumed and esp ran down
  through low guest memory, WRAPPING to 0xFFFF2D20 at crash
  time (crash report guest esp; eax=0xFFFF2D40 = esp+0x20).
  Host sp descended ~1 MB (sampler 0x763D721180 -> crash
  0x763D62CC40) and the fault address sits in the render
  thread's stack guard page. The fault is on the HOST stack,
  not in guest memory (fault_guest_va 0x112309F30 is > 4 GB, so
  the NEG1 emulation in the fault handler correctly declined --
  round 34's fix is not implicated).
- A finite chunk cannot nest ~50k levels; only a cycle in the
  loaded prototype/constant data recurses forever. The exact
  cyclic structure is NOT proven from the log (the chunk being
  loaded is not identified). The strings interned just before
  the crash are fragments of a Lua error message ("attempt to ",
  "concatenate", " a "), i.e. constants of the chunk under load.
- Secondary observations (not the cause): the last two
  heartbeats name blocked_caller 0x002BE455 (inside
  sub_002BE39E, a loader helper in the 2BE820 family) with the
  render thread in thunk slot 118 (ordinal 95) -- the
  deadlock detector's view of a thread spinning in the
  recursion, not a second block. The heap auditor again read
  all 128 CRT bins as zero at the collapse beat (first seen
  t=+188.466s; same phenomenon as round 39's t=+77 s, still
  unexplained and not the crash cause -- no [HEAP-REPAIR] had
  fired for ~150 s).

### Why this is not a round-41 regression

- Round 41 only widened the 26E380 repair gate to accept caller
  26DDE0. The repair's write (nulling the back edge of node
  0x00F8007E) is unchanged and was already proven safe in rounds
  25-40. The crash happens AFTER the last cut, in prototype
  loading -- a different code path driven by corrupt chunk data.
  Round 41 did its job (15069 -> 15102) and revealed the next
  corruption.

### Fix

1. Recursion guard on sub_0026DDE0 (new switch
   `RECOMP_26DDE0_GUARD`, default 1; =0 skips the install):
   a GOT entry-hook wrapper (slot resolved by symbol name at
   install; local .so 0x394F9F8, device install log 0x394FA28 --
   layouts differ per build, no address hardcoded) with a
   thread-local depth counter, cap 128 re-entrant levels --
   legitimate Lua chunk nesting is at most a few dozen. When
   the cap trips, the wrapper SKIPS the load and returns g_eax=0
   with g_esp advanced by 16 (the balanced return for a 3-arg
   callee: 3 args + retaddr; verified by prologue/epilogue
   arithmetic, prologue -0x18, epilogue +0x28, net +0x10 --
   same rule as the 2DDEB0 wrapper's +8 for 1 arg). The return
   value is dead: all four callers ignore eax after the call
   (sub_00267C40/267C70/26E0B0 clean up without reading it;
   sub_002706B0 pushes it to sub_002705A0, which never reads
   that stack slot -- verified by grep). The skipped constant
   slot stays unloaded, so the cyclic nested function simply
   never loads and the recursion unwinds instead of overflowing
   both stacks. The normal path also saves/restores the
   callee-saved guest registers and forces esp back to entry+16
   if below it (same rule as the 2E4780 wrapper). First 4 trips
   and first 4 calls are logged (`[26DDE0] recursion guard:
   ...`, `[26DDE0] call #...`).

### Verification

- Local NDK build exit 0 (cmake-build2); `.so` contains the new
  `[26DDE0]` strings; zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols; only the 6
  pre-existing warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite from
  round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26DDE0] recursion guard: depth 128 ... skipping load`
   lines (first 4 trips), then icall past 15102 and NO SIGSEGV
   -- the loader unwinds instead of overflowing.
2. `[26DDE0] call #...` lines (first 4 calls) with
   `espFix=+0` and `regsRestored=0`, proving the balanced
   return accounting (+16) on the normal path.
3. game_frames past 3.
4. If the game instead freezes in the loader with icall stuck
   and no guard lines, the recursion does not pass through
   26DDE0 on that path and the guard needs a second hook point
   (sub_002706B0 / sub_002708D0 both have JUMP_SLOTs).

## Round 43 (2026-12-08 20:23 log, build 42, 938 s, NO crash)

### What the log proved

- NO SIGSEGV, no FATAL signal, no Android exit records; the
  session ran 20:08:00 -> 20:23:39 (~938 s). `game_frames` stayed
  3, `render_frames` frozen at 777, `vblank` climbed (~54916),
  `game_vb=0` throughout.
- The round-42 guard did NOT trip: zero `[26DDE0] recursion
  guard:` lines. Only one wrapper call logged: `[26DDE0] call
  #1 entry=0x00F7F3F0 exit=0x00F7F3F4 espFix=+12
  regsRestored=1 depth=0` at t~78 s -- a normal early return
  (the load whose constants triggered the rehash; the game then
  moved rehash -> free(), icall 14780 -> 15129).
- The render thread spins inside `sub_0026DDE0` the whole late
  session: all 112 `[SAMPLE]` lines name `caller
  frameLR=sub_0026DDE0+0x2398` (return just after the `bl
  sub_0026E380@plt` at 0xB0D55C), PC in `sub_0026E380`
  (+0x65C..0x8B4) or the TLS helpers.
- icall reached **25929** (t=+938 s), but it is worker-thread
  icalls, not render progress: `last_icall` stays `0xFE000008`
  (thunk slot 2 = `RtlLeaveCriticalSection`), `render_frames`
  frozen, `game_frames=3`. Do not read 25929 as "past the
  loader".
- Host sp fell 339,776 B over the session (first sample
  0x763D53A5E0 -> last 0x763D4E76A0, ~332 KB, ~360 B/s),
  NON-monotonic: per-sample deltas min -3648 (sp ROSE ~3.6 KB)
  and max +6496 -- partial unwinds happen.
- The `[26E380]` repair fired 103 times (~every 7.5 s, gaps of
  ~15 log lines). Every verify line shows the SAME re-formed
  node: `verify node 0x00F8007E next 0x00F8007E after cut
  (re-formed) hash 0x000400F8 len 0 "DGK!.tenate."` -- the cut
  lands (the write succeeds) but the cycle is back by the next
  beat with an IDENTICAL garbage header, so the lookup never
  completes. The late `[26E380] bucket 516 head unreadable` /
  `lookup str unreadable (len 6)` lines are stale-register
  artifacts (heartbeat ecx/edx freeze while the thread spins
  in pure guest code), not new failure modes.
- Earlier phases re-proved: 57D0 exit-write, heap repair,
  string-table cuts for "end"/"or" with rehash slots zeroed,
  free() self-cut + register cut + live beats, null-head cut
  (`obj head -> 0x00001008`).

### Root cause (why the guard never tripped)

- The recursion is THROTTLED, not free-running: it advances
  ~1 level per `[26E380]` repair firing (~7.5 s), because each
  level's loader spins on the re-forming 0x00F8007E cycle and
  only the repair's cut lets it advance one step. Depth at log
  end is ~103 by firing count -- just under the cap 128. The
  user stopped the run ~3 min before the guard would have
  tripped. (Per-level host cost from the 5 cycle-function
  prologues is ~1.9 KB, which would imply ~175 levels; the
  firing-count model (~103) is the one consistent with the
  guard not tripping, and the cycle includes intermediate
  frames -- 26F430 calls 267310/270390, 2706B0 calls 270630 --
  that raise the true per-level cost toward ~3.2 KB.)
- The guard is NOT bypassed. Proven by full disassembly census
  of the local .so: exactly 4 call sites to `sub_0026DDE0`,
  ALL PLT calls (267C40 @0xB0B110, 267C70 @0xB0E1A4, 2706B0
  @0xB5A414, 26E0B0 @0xB9126C), ZERO direct `bl` to its entry
  (0xB0B1C8) or +0x20. The CI workflow sets no LTO,
  -Bsymbolic, -fno-plt or visibility flags (Debug build, same
  NDK 27.2.12479018), so the device build binds the same way.
  The wrapper fired once (call #1), proving the GOT hook is
  installed and on the path. A second hook point (2706B0 /
  2708D0) is therefore NOT needed -- the 26DDE0 hook cannot be
  bypassed; its cap was simply too high for a recursion that
  advances one level per ~7.5 s repair firing.
- Correction to the round-42 record: the doc comment "GOT
  0x394f330" was wrong. Local JUMP_SLOT for 26DDE0 is
  0x394F9F8 (symbol at 0xB0B1C8); the device install log said
  0x394FA28 (in local layout that address is sub_00267D70's
  slot). Device function addresses are +0x20
  vs local, GOT slots +0x30 for the checked symbols. The
  local .so and the device .so have different link layouts:
  local disassembly/readelf proves code STRUCTURE (PLT vs
  direct), never device ADDRESSES. Always resolve device PCs
  via a measured shift from a known symbol in THAT log.

### Fix

1. Cap lowered 128 -> 64 via new env var
   `RECOMP_26DDE0_GUARD_DEPTH` (default 64; =0 disables the
   trip, hook still logs; set to 128 to restore round-42
   behavior). `RECOMP_26DDE0_GUARD=0` still skips the install
   entirely. Rationale: legitimate Lua chunk nesting is a few
   levels; 64 keeps a wide margin and trips ~8 min into the
   run (depth 64 at ~64 repair firings) instead of ~16 min,
   before the host stack falls ~400 KB. The trip action is
   unchanged (skip the load, eax=0, esp+16; return value dead).
2. Depth telemetry: the wrapper now logs `[26DDE0] depth N
   (entry, cap C)` the first time depth reaches 16, 32 and 48,
   so the next log PROVES the depth model instead of inferring
   it from host sp. The guard-trip line now also prints the cap.

### Verification

- Local NDK build exit 0 (cmake-build2); `.so` contains the
  new `[26DDE0] depth` strings; zero undefined
  `xbox_`/`recomp_`/`ohci_`/`apu_` symbols; only the 6
  pre-existing warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite
  from round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26DDE0] depth 16`, `depth 32`, `depth 48` lines, then
   `[26DDE0] recursion guard: depth 64 (cap 64) ... skipping
   load`, then icall past 15102 (render thread, not just
   workers) and NO SIGSEGV -- the loader unwinds.
2. `game_frames` past 3, and the next freeze/crash point if the
   chunk's missing constants break the game later (a NEW point
   is progress -- same as every previous round).
3. If the depth marks never appear and the thread still spins
   in 26DDE0 with no guard trip, the depth model is wrong and
   the next step is a second hook point (2706B0/2708D0) or a
   host-sp-based trip -- do not just lower the cap again
   without evidence.

## Round 44 (2026-12-08 21:45 log, build 43, 2594 lines, ~2056 s, NO crash)

### What the log proved about round 43

The round-43 prediction came TRUE. The depth marks appeared
(`[26DDE0] depth 16/32/48`) and the guard TRIPPED 4 times at
depth 64 (cap 64), lines 1297-1300, ~t=+770 s:

```
[26DDE0] recursion guard: depth 64 (cap 64) entry=0x6E6150B9 -- skipping load, eax=0 esp+16
[26DDE0] recursion guard: depth 64 (cap 64) entry=0x6E615049 -- skipping load, eax=0 esp+16
[26DDE0] recursion guard: depth 64 (cap 64) entry=0x6E614E79 -- skipping load, eax=0 esp+16
[26DDE0] recursion guard: depth 64 (cap 64) entry=0x6E614E09 -- skipping load, eax=0 esp+16
```

NO SIGSEGV in 2056 s -- the guard prevented the round-42 crash.
The depth model is confirmed. Round 43 is PROVEN as a guard.

### What the log proved about the game

The game did NOT advance past the loader. After the 4 trips it
fell into a NEW spin state that lasted to the end of the session
(t=+2056 s): `game_frames=3`, `render_frames` frozen at 9312,
`vblank` climbing, `game_vb=0`. The new state, precisely:

- `icall_count` explodes at ~800k/s: 21784 at t=+769.5 s,
  393049 at t=+771.6, 1171824 at t=+773.6, 1,053,054,435 at
  t=+2055.9. `last_icall` alternates `0x00F80090` /
  `0x00000000`; the icall ring is `0x00F80090,0,0x00F80090,0`.
  Per `RECOMP_ICALL_SAFE_AT`, an icall whose target fails
  `RECOMP_ICALL_IS_CODE` is rejected but still recorded and
  counted -- so the growth is ~800k/s REJECTED icall attempts
  to targets `0x00F80090` (the string-table node 0x00F8007E
  +0x12) and `0x00000000`.
- Guest `esp` stuck at `0x6D203DB1` (frozen); `eax` alternates
  `0x00F80090` / 0; `ecx` alternates `0x214B4744` /
  `0x2BE47400` / 0; `edx=1`.
- `cs_enters=259974` / `cs_leaves=150381` FROZEN from t=+773.6
  on; `blocked_caller=0x002C0184`, `blocked_cs=0x00535740`,
  `blocked_ord=312`, `blocked_slot=119`, `holder_tid=1003`,
  `depth=109593` (frozen). Ordinal 312 is `RtlUnwind`.
- 8x `[CS] RE-ENTRY cs=0x00535740 owner is this thread 1003
  but TryEnter failed -- proceeding on the slot record`
  immediately after the 4 guard trips (9 total in the log).
  Between t=+771.6 and t=+773.6, `cs_enters` jumped +120466
  and `cs_leaves` +69081, then both froze.
- No `[SAMPLE]` lines after the trips: the freeze detector
  needs a frozen icall count to sample, and icall_count
  advances, so the post-trip location has no sampler
  confirmation. Heartbeat `stack_ret` is all zeros after
  t=+773.6 (ebp is outside the guest stack, the EBP-chain
  walk breaks immediately).
- No `[NEG1]`-free run: `[NEG1]` fired 4 times in this log
  (lines 250, 647, 693, 905) -- the first ever observed firing
  of the round-34 -1 emulation. Zero `[APU-GUARD]` lines, no
  FATAL/SIGSEGV/SIGABRT. The session ran 21:13:49 -> 21:45:10;
  the user stopped it (it did not crash).

### The root cause: the guest esp was already corrupt before the guard tripped

Heartbeat esp timeline: normal `0x00F7F998`-`0x00F7F330`
through t=+257.2 (icall 14659), then a JUMP to `0x6E6173F9`
by t=+265.3 (icall 15151) -- a discontinuity, not a descent.
After that it descends steadily ~0x90 per ~8 s (one recursion
level per `[26E380]` repair firing) to `0x6E61510D` at t=+769.5.
The 4 trip `entry=` values (0x6E6150B9, 0x6E615049,
0x6E614E79, 0x6E614E09) are guest esp at entry, descending
~0x170/0x1D0 per trip.

What happened between t=+263.2 and t=+265.3: the `[1B9FC5]`
repair fired (2-node cycle `[0x83911200 0x83913630]`, back-edge
cut + register cut + live beat), free() unblocked, and the game
did a burst of ~492 icalls in ~2 s -- leaving free(), through
the allocator (`blocked_caller=0x001F343F`, ord 294), into the
Lua loader. The render thread already held CS `0x00535740`
(`Threads: holds=0x00535740,0x81000050`) before the jump.

The ONLY runtime path that loads esp from guest memory is
`recomp_guest_longjmp` (`xbox_memory_layout.c`: `g_esp =
*(buf_va+0x10) + 4`); every other `g_esp` writer sets a stack
top or adjusts by bytes. And the loader is exactly where Lua
throws: the generated code proves `sub_0026A530` is
`luaD_throw` (reads `L->errorJmp` at `L+0x50`, longjmps to
`errorJmp+4`) and `sub_0026A570` is `luaD_pcall` (installs the
error jmp at `ebp-72`, setjmps a buffer at `ebp-68`, then
indirect-calls the protected function through `[ebp+0xC]` via
`RECOMP_ICALL_SAFE_AT`). The jmp_buf lives in guest memory
(on the stack / in the lua_State), so the same heap corruption
that re-forms the `0x00F8007E` string-table cycle can overwrite
its saved esp -- and a longjmp then resumes the game on a
garbage stack. The buf's saved esp in this log would have been
`0x6E6173F5` (restored esp `0x6E6173F9`).

Consequence chain: corrupt esp -> the loader recurses with
frames pushed at a garbage esp (host sp descends ~227 KB over
the loader phase, ~3.5 KB/level, depth marks 16/32/48) ->
guard trips at 64 (correct, no SIGSEGV) -> the skipped loads
return eax=0, the error propagates, the game unwinds
(`RtlUnwind`, ord 312, via `sub_002C016C`'s helper calling the
`RtlUnwind` import stub `sub_002C9552`, recomp_0018.c:35001)
-> the unwinder cannot walk the corrupt stack, the SEH chain
is broken, and the thread falls into a tight loop repeatedly
invoking an indirect call through a corrupt pointer
(`luaD_pcall`'s `[ebp+0xC]` / `luaD_throw`'s panic-path
`[ecx+0x28]`), each attempt rejected by
`RECOMP_ICALL_SAFE_AT` (PUSH retaddr, reject, esp+4: net esp
change 0, hence esp frozen at `0x6D203DB1`), ~800k/s, no CS
activity, no progress. `bridge_RtlUnwind` itself walks the SEH
chain at fs:[0] (max 64 frames, bounded/checked) and calls each
handler via `recomp_lookup` -- direct host calls, not icalls,
so the spin is in guest code, not in the bridge.

The guard treated the symptom (recursion depth) but not the
disease (corrupt esp). With esp corrupt, no depth cap can
recover the loader. The round-43 prediction's fallback
condition (marks never appear + spin with no trip) did NOT
occur -- the marks appeared and the guard tripped -- so the
next step is this longjmp repair, not a second hook point or
a lower cap.

### The fix (this round)

`recomp_guest_longjmp` now validates the jmp_buf against a
clean copy and repairs a corrupt one
(`source/xboxrecomp-0.16.0/src/kernel/xbox_memory_layout.c`):

1. `recomp_jmp_slot` gains `ebx, edi, esi, ebp, esp`, recorded
   from the globals in `recomp_setjmp_slot` on both the re-arm
   and the new-slot paths. The slot copy lives in host TLS,
   where the game's heap corruption cannot reach it.
2. `recomp_guest_longjmp` compares the buf's five regs with
   the slot copy: the buf's esp must equal the slot's esp
   minus 4 (the two pushes between arming and the CRT setjmp
   writing the buffer); the other regs must be identical
   (PUSH/CALL touch none of them). Tolerance 0x100 covers any
   off-by-a-push in that arithmetic; the observed corruption
   differs by ~0x6E69xxxx. On mismatch it restores ALL FIVE
   regs from the slot (the true setjmp-time state) and logs
   `[LONGJMP] corrupt jmp_buf 0x...: buf esp=... ... slot
   esp=... -- restoring setjmp-time regs` (first 40).
   Intact buffers log `[LONGJMP] buf 0x... ok: ...` for the
   first 5, so the next log proves both the mechanism and the
   arithmetic. On an intact buffer the restore is
   byte-identical to the old code.
3. Gated on `RECOMP_LONGJMP_GUARD` (default 1); `=0` restores
   the old behavior exactly.

Why this should unblock the loader: the longjmp lands in
`luaD_pcall`'s setjmp caller with a CORRECT esp/ebp, so the
Lua error handling proceeds normally (the pcall returns an
error, the loader reports the failed chunk) instead of
recursing on a garbage stack. The 26DDE0 guard stays as a
backstop. Residual risk: if the chunk data itself is corrupt,
the loader may fail every chunk -- the next log will show
whether it fails cleanly (a `[LONGJMP] corrupt` line followed
by progress or a clean error) or a new failure mode.

Also proven again in this log: 57D0 exit-write, heap repair,
string-table cuts, free() self-cut + register cut + live beats
(`mem#1 reg#1`, `mem#2 reg#3`), null-head cut, allocator
unblocking in ~8 s, `[26E380]` repair firing repeatedly with
the same re-formed node (`0x00F8007E`, hash 0x400F8 len 0
`"DGK!.tenate."`).

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`); `.so`
  contains the new `[LONGJMP]` strings; only pre-existing
  warnings (format warnings in unrelated code, unused
  `watch_sym`).
- `heap_audit.c` unchanged this round, so the 113/113 suite
  from round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] corrupt jmp_buf 0x...: buf esp=0x6E6173F5 (or
   similar garbage) ... slot esp=0x00F7Fxxx -- restoring
   setjmp-time regs` around the time the game enters the
   loader (~t=+260 s), then the loader unwinds: icall past
   15151, `game_frames` past 3, NO `[26DDE0] depth 16/32/48`
   marks and NO guard trip (the recursion never starts).
2. If instead only `[LONGJMP] buf ... ok` lines appear and
   esp still jumps to ~0x6E61xxxx, the longjmp theory is
   REFUTED -- the esp corruption comes from another path,
   and the next step is to find which `g_esp` writer fired
   (the log will show the longjmp did not fire there).
3. If the `[LONGJMP] corrupt` line fires and the game still
   spins, the new spin's location and targets are the next
   diagnosis (the sampler is blind while icall_count
   advances; a periodic sampler may be needed then).

## Round 45 (2026-12-08 22:30 log, build 44, 1559 lines, ~856 s, NO crash)

### What the log proved about round 44: REFUTED as implemented

Zero `[LONGJMP]` lines in the whole log -- the round-44 guard
never fired and never logged "ok" either. Yet the game ended
in the same RtlUnwind spin as round 43:

- The esp jump recurred: `0x00F7F34C` at t=+103.2 s ->
  `0x6E6173FD` at t=+111.3 s (earlier than round 43's jump at
  t=+263 s, same value +-4 -- deterministic heap garbage),
  exactly as the game left free() (1B9FC5 cut: 2-node cycle
  `[0x83911200 0x83913630]`, back-edge cut + register cut
  `edi -> 0x8384F884` + live beat `mem#1 reg#1`) and entered
  the loader (icall 14658 -> 15199 in the same 2 s).
- Depth marks 16/32/48 appeared; the guard tripped 4x at cap
  64 ~t=+615 s with the SAME trip entries as round 43
  (`0x6E6150B9`, `0x6E615049`, `0x6E614E79`, `0x6E614E09`) --
  the whole trajectory is deterministic.
- Post-trip spin identical to round 43: esp frozen
  `0x6D203DB1`, `blocked_caller=0x002C0184`,
  `blocked_ord=312` (RtlUnwind), CS `0x00535740` depth 109593
  frozen, `cs_enters=259843` / `cs_leaves=150250` frozen,
  `icall_count` exploding to 190,027,644 by t=+855.6 s
  (rejected icalls to `0x00F80090` / `0x00000000`),
  `game_frames=3`, `render_frames=375` frozen. No `[SAMPLE]`
  after the trips. 8x `[CS] RE-ENTRY` lines.
- `[NEG1]` fired 5x (round 43: 4x). Zero `[APU-GUARD]` lines,
  no FATAL/SIGSEGV/SIGABRT. The session ran 22:16:40 ->
  22:30:58; the user stopped it (it did not crash).
- Rounds 36/37/40 re-proven: free() self-cut + live beats,
  allocator unblocking in ~8 s, null-head cut #1 (obj head ->
  `0x00001008`).

### The bypass (proven from generated code)

`recomp_guest_longjmp` returns 0 when no setjmp slot matches
`buf_va` -- SILENTLY. The generated code then calls the
game's own longjmp `sub_002C1494`, which restores esp from
`buf+0x10` directly in generated code (recomp_0017.c
loc_002C14EE: `esp = MEM32(edx + 0x10); esp = esp + 4;`,
then tail-jumps to the return address in `buf+0x14`) with NO
validation and NO log. The round-44 claim that
`recomp_guest_longjmp` is "the ONLY runtime path that loads
esp from guest memory" was wrong in the operative sense: the
guest longjmp is a second path, in generated code, and it is
the one that runs whenever the slot lookup misses. The
round-44 guard only covers the runtime path.

The end state proves the fallback ran: the thread is stuck in
RtlUnwind (ord 312) called from `sub_002C016C`
(`blocked_caller=0x002C0184` is its return address), and
`sub_002C1494` calls `sub_002C016C` (loc_002C14A6) to unwind
the SEH chain whenever `buf+0x18 != fs:[0]`, before
restoring the regs. `bridge_RtlUnwind` walks the SEH chain
(max 64 frames, bounded/checked) and calls each handler via
`recomp_lookup` -- the spin is the unwinder failing to walk
the corrupt stack/chain, not the bridge looping.

NOT proven from this log: WHY the slot missed (unarmed buf
vs. armed-but-different buf vs. this session running the
build-43 APK -- the session started 22:16:40, 5 min after CI
green, and the log carries no build-44-only marker other
than the `[LONGJMP]` lines themselves). The exact writer of
the corrupt esp is still not proven; the `[1B9FC5]`
register-cut value (`0x8384F884`) does NOT match the corrupt
esp (`0x6E6173FD`), so the cut did not write esp directly.

The 26DDE0 wrapper also propagates the corruption: its skip
path sets esp = e+16 (still corrupt when e is corrupt) and
its exit fix only repairs downward drift against e+16.

### The fix (this round)

1. Wrapper esp repair (`android/app/src/main/cpp/
   native_entry.cpp`, `moh_26dde0_entry_hook`): an entry esp
   outside the guest stack (`0x00780000..0x00F80000`, from
   the log's memory-map line; a legitimate entry esp is
   always inside it) means the caller's stack is corrupt.
   Instead of running the loader on it -- which only
   recurses, trips the guard, and spins in RtlUnwind --
   restore esp to the last known-good stack top (the
   post-call top of the most recent valid depth-0
   entry/exit: call #1 entered `0x00F7F3F0` and exited
   `0x00F7F3F4`, fixed to `0x00F7F400`) and SKIP the load
   (`eax=0`, the same balanced skip the guard trip uses; all
   four callers ignore eax). The caller chain then unwinds
   via C returns -- which never touch the guest stack --
   back to `luaD_pcall` with a sane esp. The exit fix is
   made corruption-aware too: for a corrupt entry the target
   is the last known-good top instead of e+16, so the unwind
   does not re-corrupt the stack; for a valid entry the rule
   is unchanged. Residual risk, stated plainly: the loader's
   args were pushed onto the corrupt stack and are lost, so
   the caller's esp-relative reads after the skip see stale
   (but mapped) data from the previous top-level frame, and
   one callee-saved register may come back stale from a POP
   in an unwinding epilogue. That is bounded damage against
   the proven alternative (an infinite RtlUnwind spin).
   Gated on `RECOMP_26DDE0_ESP_REPAIR` (default 1); `=0`
   disables just this repair (the guard and its trip stay).
2. No-slot log (`source/xboxrecomp-0.16.0/src/kernel/
   xbox_memory_layout.c`, `recomp_guest_longjmp`): the
   no-slot return path now logs `[LONGJMP] no slot for buf
   0x... value=... -- falling back to guest longjmp
   (unvalidated)` (first 5). No guest memory is read there
   on purpose: `buf_va` is unvalidated and may itself be
   garbage. Diagnostic only; behavior unchanged.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`);
  `.so` contains both new strings
  (`[26DDE0] corrupt entry esp ...`,
  `[LONGJMP] no slot for buf ...`); only the 6 pre-existing
  warnings (format warnings in unrelated code, unused
  `inflightCapped`, anonymous structs).
- `heap_audit.c` unchanged this round, so the 113/113 suite
  from round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26DDE0] corrupt entry esp 0x6E6173FD at depth 0 --
   restoring last good top 0x00F7F400, skipping load` around
   t=+110 s, then icall past 15199 and `game_frames` past 3,
   with NO depth marks and NO guard trip (the loader is
   skipped once, the chain unwinds to `luaD_pcall` with a
   sane esp).
2. If instead `[LONGJMP] no slot for buf 0x...` lines appear,
   the longjmp arrived with an unarmed buf -- the `buf_va`
   in the line identifies which setjmp/longjmp site it is
   (compare with the 4 longjmp sites: luaD_throw `0x26A550`,
   `0x23F599`, `0x245B7A`, `0x2467A8`) and the next step is
   to find why that buf was never armed.
3. If the repair fires and the game still spins, the new
   spin's location and targets are the next diagnosis.

## Round 46 (2026-12-09 05:30 log, build 45, 1769 lines, ~1384 s, NO crash)

### What the log proved about round 45: repair FIRED, game still stuck

- `[26DDE0] corrupt entry esp 0x6E617429 at depth 1 --
  restoring last good top 0x00F7F42C, skipping load` (line
  367, t=+150 s). After it, the heartbeat showed esp back in
  range (`0x00F7F370`, icall 15109) and the game continued.
- But the recursion re-formed: depth marks 16/32/48
  appeared and the guard tripped 4x at cap 64 (entries
  `0x00F7D03C`/`0x00F7CFCC`/`0x00F7CDFC`/`0x00F7CD8C`,
  t=+642 s). Skipping one load does not break the cyclic
  chunk -- the loader re-requests the cyclic constant.
- New final state, different from rounds 43/44: after the
  trips, icall exploded 21376 -> 300400 in ~2 s; CS enters
  2794 -> 105422, leaves 2792 -> 61789 (imbalance ~43,631);
  8x `[CS] RE-ENTRY` lines (capped at 8 in code, so 8 lines
  != 8 re-entries); a second corrupt-entry repair fired
  (esp `0x0077FE7C`, just below the stack bottom
  `0x00780000` -- the stack had walked down ~8 MB).
- Heartbeat t=+644.287: esp=`0xFFFFFFFC` (-4), icall frozen
  at 300400. t=+646.287: esp=`0xFFFFFD20` (-736), icall
  frozen at 300431, last_icall=`0xFE0001D8` (thunk slot 118
  = ord 95 = KeBugCheck), blocked_caller=`0x002BE455`,
  CS `0x00535740` depth 43636, holder_tid=1003 = waiter_tid
  (self). For the remaining ~738 s: icall frozen 300431,
  `game_frames=3`, `render_frames=1426` frozen, esp frozen
  `0xFFFFFD20`, render thread spinning in Lua table/index
  helpers `sub_0026FCE0`/`sub_0026FD60` (via `sub_0026BF20`,
  calling `sub_0026FB90` -- 0x18-stride table walks whose end
  pointer never matches) with `[NEG1]` firing ~80-90 per
  heartbeat (13,862 total), no more icalls.

### KeBugCheck proven (halt deferred)

Ordinal 95 is KeBugCheck (`kernel_bridge.c:2859`). The
disassembly (`text.asm`) shows at `0x002BE44E` `push esi`
(esi=0) and `0x002BE44F` `call dword ptr [0x2fe798]`
(xbox_KeBugCheck), return address `0x002BE455` -- exactly
the heartbeat's blocked_caller. The game called
KeBugCheck(0). `sub_002BE3A7` is the game's fatal-error /
cleanup handler (SEH prolog `sub_002C090C`, handler-table
walks, KeBugCheck(0), SEH epilogue `sub_002C0947`).
`bridge_KeBugCheck` only prints to stderr and returns 0
(`g_eax = 0`) instead of halting -- its own comment admits
returning 0 is wrong ("stop pretending the call
succeeded") but the code still returns. After the return
the game spins in the destroyed state. The halt (log to
the runtime log + stop the guest like `HalReturnToFirmware`
does) is DELIBERATELY deferred to a later round, to keep
this round to one variable so the next log cleanly tests
the esp fix.

### Correction: [LONGJMP] lines are invisible in the shared log

All three `[LONGJMP]` sites are `fprintf(stderr)` only,
and the codebase's own convention (`kernel_bridge.c:590-
593`, `native_entry.cpp:6451`) is explicit: stderr/logcat
is NOT shared by the user -- lines the next device log
must contain go through `moh_android_log` ( ->
`appendRuntimeLog` -> `moh-runtime.log`). Proof: the
`[KERNEL] *** KeBugCheck` stderr line is absent from the
file although KeBugCheck definitely ran (last_icall=ord
95). Therefore the round-44 "refutation" (zero `[LONGJMP]`
lines in the 22:30 log => the guard never fired) proves
nothing -- the longjmp guard may have fired and repaired
invisibly. The longjmp question is still open. The
round-45 doc section above still says "Zero `[LONGJMP]`
lines in the whole log -- the round-44 guard never fired";
that sentence is superseded by this correction.

### The bug (proven): the 26DDE0 wrapper's e+16 is wrong

All four call sites of `sub_0026DDE0` (in `sub_00267C40`
x2, `sub_0026E0B0`, `sub_002706B0`) push 3 args + retaddr
(16 bytes) and do `esp += 0xC` after the call; the real
`sub_0026DDE0` epilogue pops only the retaddr (`esp += 4;
return;` -- cdecl, caller cleans args). The hook's
guard-trip skip set `g_esp = e + 16` (popping retaddr AND
args) and then the caller ALSO popped the args (+12) -- so
every hooked return left esp 12 bytes too high and the
caller's POPs/ret read stale slots; every 26DDE0 call
through the hook corrupted the caller's callee-saved
registers (esi/edi/ebp restored from wrong slots). The
round-42 comment's claim that e+16 is "the balanced
return" (based on "prologue -0x18, epilogue +0x28, net
+0x10") is wrong. Device proof: call #1's own log line,
`entry=0x00F7F3F0 exit=0x00F7F3F4 espFix=+12` -- the real
fn returned esp=e+4; the hook "fixed" it to e+16. The +16
rule is correct ONLY for the stdcall wrappers (1D0EA0
`ret 12` -> +16, 2DDEB0 `ret 4` -> +8), whose callers pop
nothing -- 26DDE0 is cdecl. The depth counter needs no
fix (trips correctly leave depth unchanged; unwinds
decrement it normally). The exit bookkeeping must record
e+16 (the pre-call esp = stack position after a clean
top-level call), not g_esp (which is e+4 after the fix).

### The fix (this round)

1. Wrapper esp arithmetic (`android/app/src/main/cpp/
   native_entry.cpp`, `moh_26dde0_entry_hook`): skip e+16
   -> e+4 (and log text "esp+16" -> "esp+4"), exit-fix
   target e+16 -> e+4, exit bookkeeping `g_esp` -> `e+16`
   (with the in-stack check on e+16). The corrupt-entry
   restore target stays `last_good_top` unchanged -- no
   single exact value exists because the four callers have
   different epilogues, and the round-45 value proved
   workable at depth 1. No new switch: the existing
   `RECOMP_26DDE0_GUARD` / `RECOMP_26DDE0_ESP_REPAIR`
   switches cover it.
2. Diagnostics only (`source/xboxrecomp-0.16.0/src/kernel/
   xbox_memory_layout.c`, `recomp_guest_longjmp`): the three
   `[LONGJMP]` sites (ok/corrupt/no-slot) now mirror to
   `moh_android_log` via a new `moh_lj_logf` helper (extern
   under `#ifdef __ANDROID__`, following the
   `moh_bridge_logf` pattern in `kernel_bridge.c`), so the
   next log actually shows whether longjmps fire. No guest
   state is touched.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`);
  `.so` contains the new strings (`[26DDE0] ... esp+4`;
  each `[LONGJMP]` string twice -- stderr + runtime log);
  only the 6 pre-existing warnings.
- `heap_audit.c` unchanged this round, so the 113/113 suite
  from round 29 stands; no re-run needed.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26DDE0] call #1 ... espFix=+0` (healthy normal
   return), depth marks 16/32/48, guard trips with `esp+4`,
   icall passing 15199 and `game_frames` passing 3, NO
   `[26DDE0] depth` marks if the loader unwinds cleanly.
2. Any `[LONGJMP] ...` lines (now visible) showing whether
   a longjmp fired (ok / corrupt / no-slot, with buf_va).
3. If the game still spins after the trips, the new spin's
   location and targets are the next diagnosis (KeBugCheck
   halt is the queued follow-up).

## Round 47: the 26E380 gate never opened for lookups from sub_0026DD90

### What the 06:55 log (build 46, 418 lines, ~209 s, NO crash) proved

1. **Round 46 PROVEN:** `[26DDE0] call #1 entry=0x00F7F3F0 exit=0x00F7F3F4
   espFix=+0 regsRestored=1 depth=0` -- the e+4 fix zeroed the deviation
   (was +12 in the round-45 build). The corrupt-esp repair did NOT fire
   this run (no `[26DDE0] corrupt entry esp` line): esp stayed sane the
   whole session (0x00F7F2A8 at the freeze). No `[LONGJMP]` lines -- the
   game never reached a longjmp path this run, so this log says nothing
   about the round-46 `[LONGJMP]` mirroring either way. No `[NEG1]`, no
   `[APU-GUARD]`, no KeBugCheck call (last_icall never slot 118) -- the
   deferred KeBugCheck halt stays queued; it did not fire here.
2. **Old repairs re-proven on the way:** allocator unblocked in ~8 s
   (icall 13858 -> 13938); 26E380 cut "end" then "or"; rehash completed;
   1B9FC5 self-cut + register cut unblocked free() twice (icall 14374 ->
   14386 -> 14422); 1D2AA0 null-head cut fired (obj head -> 0x00001008,
   icall 14473 -> 14585).
3. **New furthest point, then a NEW freeze:** icall reached **15032**
   (still below the round-45 record 15109 -- run-to-run variation, not a
   regression: this session only ran ~209 s and the loader phase is the
   same). `game_frames` stuck at 3, `render_frames` frozen at 524. The
   render thread froze at icall 15032 from t=+127.9 s to the log end
   (+208.7 s, ~81 s), esp 0x00F7F2A8.

### The freeze is in sub_0026E380, called from sub_0026DD90 -- NOT in a strlen loop

The first reading (frameLR inside sub_0026DD90) suggested the freeze
was 26DD90's strlen loop (loc_0026DDA0, scanning for NUL). That reading
is WRONG, and the disassembly proves it:

- The sampler's frameLR is `[FP+8]` -- the return address into the
  caller of the frame the PC is in (native_entry.cpp, round-12 note).
  The PC is always in `__emutls_get_address` because every guest
  register access in this build is an emulated-TLS lookup, so the PC
  never names the spinning function; only the frameLR does.
- Device frameLR `sub_0026DD90+0x3A0` (file offset 0xB919FC). The
  device .so layout is shifted +0x30 vs the local .so (proven by the
  26DDE0 sample in the same log: device +0xB40 vs local +0xB70 at the
  same file offset). Local equivalent 0xB919CC resolves with
  llvm-addr2line to `sub_0026DD90`, recomp_0016.c:33243 -- the
  instruction immediately after the `call 0x0026E380` at loc_0026DDA7
  (return 0x0026DDB1). Same check on the earlier sample: device
  26DDE0+0xB40 -> local 0xB0CA40 -> recomp_0016.c:33388, the
  instruction after the 26E380 call at loc_0026DE60 (return 0x0026DE74).
- So all 9 frozen samples name the CALLER of the spinning function:
  the thread is inside **sub_0026E380** (string-table lookup), called
  from 26DD90. Corroboration from the heartbeat registers (synced at
  26E380 entry, not live): eax=0x00F8007E (the cycle node = 26E380's
  walk cursor), ecx=0x0000000A/0xB (bucket), edx=0xCB54FDD2 (the string
  hash). A strlen scan would show eax advancing and ecx as a byte;
  these are 26E380's working registers, frozen.
- What 26DD90 is: `lua_pushstring`-style helper (76 bytes): strlen
  from edx, then `sub_0026E380` to intern, then push the TString. Its
  only caller is 26DDE0 case DEC0 (string constant). The strlen DID
  complete -- the thread got past it into the 26E380 call.

### Why the repair never fired: the gate does not know sub_0026DD90

Timeline: at t~+126 s the `[26E380]` repair fired for the lookup
"attempt to " (len 11) -- that lookup came from 26DDE0, the gate was
open (round-41 widening), the back-edge cut landed, icall advanced
15025 -> 15032. The loader moved to the next constant, went through
26DD90, and 26DD90's 26E380 lookup hit the SAME re-formed 1-node
cycle (0x00F8007E -> 0x00F8007E). From t=+137.9 s on, every sample
names sampleFunc `sub_0026DD90` and samplePcFunc
`__emutls_get_address` -- neither is in the gate's list
(26E380/270B60/26BD60/26DDE0), so the gate never opened and no repair
fired for ~81 s. Same family as round 41 (gate widened to 26DDE0),
round 37 (malloc wrappers) and round 38 (rehash insert frame): the
sampler names the caller, the gate needs the callee's callers.

### The fix (this round)

Gate widening only (`android/app/src/main/cpp/native_entry.cpp`,
`RECOMP_26E380_REPAIR` switch, same pattern as round 41): the 26E380
repair gate also accepts `sampleFunc` / `samplePcFunc ==
"sub_0026DD90"`. The trace below is self-validating (it cuts only on
a cycle found from the live cursor eax) and the slot-zeroing keeps its
own bucket/hash validation, so the widening cannot write blind. Only
26DD90 is added -- it is the caller the log names. The other 26E380
callers (24 sites in recomp_0016.c: 26DDE0 x4, 26A4B0 x2, 267B80,
267BD0, 268410, 2687B0, 26A8A0, 26ADC0, 26BD60, 26BE90, 26C660, 26CA90,
26DD90, 270B60, 271200, 2714A0, 2719A0, 272320, 275070, 2753E0) are
next-round candidates if a freeze ever names one of them.

Not done this round: the KeBugCheck halt (deferred from round 46)
-- this log has no KeBugCheck call, so there is no evidence to act
on; one variable at a time. The `[26E380] bucket 1367589314 head
unreadable` line (the repair's slot-zeroing read the raw hash
0x5183C1C2 as a bucket index) is a cosmetic failure of an extra
cleanup -- the back-edge null cut is what unblocks the lookup and it
landed. The cycle re-forms because the allocator keeps handing out
0x00F8007E as the new string's storage (round-37 finding); each
lookup needs one repair firing, and the grind continues one lookup
per firing.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`); `.so`
  contains the new `sub_0026DD90` gate string; only the 6
  pre-existing warnings.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[26E380]` repair lines firing with the frozen caller 26DD90
   (a `[26E380] chain cycle` + `cycle back edge ... null cut` after
   t~+130 s), icall passing 15109 and `game_frames` passing 3.
2. If the freeze moves to a lookup from another 26E380 caller, the
   `[SAMPLE]` frameLR names it -- that caller is the next gate
   widening.

## Round 48: unvalidated guest longjmp with a garbage buf -> SIGSEGV (07:58 log, build 47, 438 lines, CRASH)

### What the 07:58 log proved about round 47: repair FIRED via 26DD90, game still stuck, then crashed

- Round 47 PROVEN: the 26E380 repair fired twice with caller
  `sub_0026DD90` -- "concatenate" (t~+144 s, sample frameLR
  `sub_0026DD90+0x3A0`) and an unreadable string (t~+160 s, same
  frameLR). It also fired twice via 26DDE0 ("attempt to " t~+136 s,
  " a " t~+152 s). The loader advanced one constant per firing:
  icall 15032 -> 15045 -> 15051 -> 15059 -> 15099. `game_frames`
  stayed 3, `render_frames` frozen at 1186.
- Old repairs re-proven on the way: 1D2AA0 null-head cut fired
  (icall 14487 -> 14595), 1B9FC5 free() unblocked (icall ->
  15032), allocator ~8 s.
- CRASH: `FATAL NATIVE SIGNAL: B` (SIGSEGV, status 11, pid 11355)
  in the previous session; the current session never started the
  game (`moh-crash-previous.marker` present). This is the first
  crash since the round-41/42 recursion SIGSEGV.

### KeBugCheck proven a second time (same caller, panic path)

- At t=+162.379 s the heartbeat shows `esp=0x00000028`,
  `last_icall=0xFE0001D8` (slot 118), `blocked_caller=0x002BE455`,
  `blocked_ord=95` -- the game called KeBugCheck(0) again, same
  caller as the 05:30 log. The heap auditor at the same heartbeat
  shows all 128 CRT bins corrupt (first seen t=+162.379 s).
- Proven from generated code: the call is in `sub_002BE3A7`
  (0x002BE3A7-0x002BE45B, recomp_0017.c:142667) -- an indirect call
  through the KeBugCheck thunk slot 118 (`MEM32(0x2FE798)`), with
  code = esi (0 here), reached when `MEM32(ebp+0xC) == esi` after
  running two finalizer tables (0x355F10, 0x355F1C). It is the tail
  of `luaD_throw`'s panic path (`sub_0026A530`, recomp_0016.c:22946):
  when `L->errorJmp == NULL` there is no pcall handler, so the
  throw falls through to an indirect call plus `sub_002BE46B` ->
  finalizers -> KeBugCheck(0). The game throws a fatal Lua error
  during chunk loading with no handler installed. The bridge
  (`bridge_KeBugCheck`, kernel_bridge.c:2866) only prints and
  returns 0, so the game thrashed on in a destroyed state. The
  KeBugCheck halt stays queued: in the 05:30 log the game survived
  KeBugCheck(0) and kept running ~1200 s, so halting is not
  obviously free -- one variable at a time.

### The crash: host stack overflow after an unvalidated guest longjmp

- Last two log lines before FATAL:
  `[LONGJMP] no slot for buf 0x206E6924 value=1` (before KeBugCheck)
  and `[LONGJMP] no slot for buf 0x00006004 value=1` (after the
  26DDE0 repair and calls #2/#3). Both bufs are garbage: 0x206E6924
  is ASCII "$in " and 0x00006004 is a tiny address, neither a stack
  address. With no setjmp slot, `recomp_guest_longjmp` returned 0
  and the generated code called the game's own longjmp
  (`sub_002C1494`), which restores esp/ebp/ebx/esi/edi from the buf
  with no validation.
- Proven from generated code (`sub_002C1494`, recomp_0017.c:154967):
  the game's longjmp reads the SEH record at buf+0x18, calls
  `RtlUnwind` (`sub_002C016C`) when it differs from fs:[0], checks
  the "VC20" magic at buf+0x20, and indirect-calls through
  `MEM32(buf+0x24)` (`RECOMP_ICALL_SAFE_AT`). With a garbage buf
  every one of those reads is garbage and the indirect call goes
  wild.
- Crash report: `FATAL NATIVE SIGNAL: B fault_addr=0x763EB65FD0
  fault_guest_va=0x11646FFD0 si_code=2` (SEGV_ACCERR),
  `pc=0x798B51085C sp=0x763EB65FB0`. The fault address is 0x20 above
  sp, and sp sits ~1 MB below the render thread's normal stack top
  (~0x763EC5Bxxx in the samples) -- the host stack hit its guard
  page: host stack overflow, same signature as rounds 41/42.
  `fault_guest_va` is meaningless here (a host stack address minus
  the guest base). Guest state at crash: `esp=0xFFFE37F0`,
  `icall_count=0x42D3` (17107; ~2000 icalls after the last longjmp
  line). `pc` is in libc (base 0x798B443000, offset 0xCD85C) -- the
  faulting instruction is a libc function entered when the stack was
  already exhausted (prologue push on the guard page), not guest
  code. `host_bt` (shift +0x20 measured via `sub_001D2AA0` /
  `sub_0026DDE0` / `sub_0026DD90` against the local .so):
  `fatalSignalHandler` <- `mmioFaultHandler` (SIGSEGV dispatch:
  NEG1 emulation declined -- the fault is not a -1 read -- then
  MMIO check declined, then fatal) <- libc faulting frames <-
  `recomp_icall_not_code_log` (an indirect call to a non-code
  target) <- `sub_001F2CC5` (allocator) <- `sub_0029CB00` (SEH
  setup). The exact recursion path after the garbage longjmp is not
  provable from this log (no guest call stack), but the wild
  indirect call plus the guard-page fault fit it.
- NOT a round-47 regression: round 47 only widened the 26E380
  repair gate, which fired correctly twice via 26DD90. The crash
  came from the KeBugCheck + unvalidated-longjmp path, which the
  47 change does not touch.

### The fix (this round)

Validate the no-slot longjmp fallback in `recomp_guest_longjmp`
(`source/xboxrecomp-0.16.0/src/kernel/xbox_memory_layout.c`, same
switch `RECOMP_LONGJMP_GUARD` as round 44, default 1; `=0`
restores the old behavior exactly). A legitimate buf for these
call sites is a `luaD_pcall` error-jmp buffer, which lives on the
guest stack, so the buf itself must be inside the main guest stack
`[XBOX_STACK_BASE, XBOX_STACK_BASE + XBOX_STACK_SIZE)` before it
is read at all (a buf outside mapped memory must never be
dereferenced here). The buf's saved esp (buf+0x10) must be in the
same stack range and its saved return address (buf+0x14) inside
the title image `[g_xbox_image_lo, g_xbox_image_hi)`. On failure
the longjmp is REFUSED: return 1 ("handled") so the generated
code skips `sub_002C1494` and `luaD_throw` falls through to its
panic path -- the game's own "no handler" route, which ends in
KeBugCheck instead of a wild jump. On success the old fallback
runs, now with a validated buf. A legitimate buf armed on a worker
thread would be refused and logged; Lua runs on the main thread,
and the refusal line (`[LONGJMP] refusing garbage buf 0x...`) names
the buf so the next log discriminates.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`); `.so`
  contains the new `[LONGJMP] refusing garbage buf` string; only the
  6 pre-existing warnings.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] refusing garbage buf 0x00006004 ... skipping guest
   longjmp` (or a similar buf) around t~+160 s, then NO SIGSEGV:
   icall passing 15109 and `game_frames` passing 3, or a clean
   freeze after KeBugCheck instead of a crash.
2. If the refusal fires for a legitimate buf (a worker-thread
   longjmp), the buf value in the line says so -- that is the next
   widening, not a reason to revert.

## Round 49: KeBugCheck returns 0, the game runs on, host stack overflows (09:21 log, build 48, 450 lines, CRASH)

### What the 09:21 log proved about round 48: refusal FIRED, game still crashed

- Round 48 PROVEN: `[LONGJMP] refusing garbage buf 0x206E6924
  value=1 (readable=0 esp=0x00000000 eip=0x00000000) -- skipping
  guest longjmp` fired once (line 435, t~+186 s). The wild jump to
  the garbage buf did NOT happen -- no second `[LONGJMP] no slot`
  line, no RtlUnwind wild execution. NOT a round-48 regression:
  the fix did exactly what it was designed to do; the crash moved
  one link downstream.
- Old repairs re-proven on the way: allocator ~8 s, 26E380 repair
  fired for "end" (t~+46 s, icall 13985 -> 14037) and "or"
  (icall 14037 -> 14072), rehash slots zeroed, `[26DDE0] call #1
  entry=0x00F7F3F0 exit=0x00F7F3F4 espFix=+0 regsRestored=1`
  (round 46), 1B9FC5 self-cut + register cut unblocked free()
  twice, 1D2AA0 null-head cut fired (#1), 26E380 repair fired for
  "attempt to " via 26DDE0 and "concatenate" via 26DD90 (round 47
  gate). `[NEG1]` fired 1x. `game_frames` stayed 3,
  `render_frames` frozen at 726.
- CRASH: `FATAL NATIVE SIGNAL: B` (SIGSEGV, status 11, pid 7659)
  in the previous session; the current session never started the
  game (`moh-crash-previous.marker` present).

### KeBugCheck proven a third time -- and this time it precedes the crash

- Heartbeats at t=+187.809 s and +189.810 s (icall frozen at
  15159) show `last_icall=0xFE0001D8`, `blocked_caller=0x002BE455`,
  `blocked_ord=95`, `blocked_slot=118`, `blocked_cs=0x00535804`,
  `owner_site=0x002C35FB` -- the game called KeBugCheck(0) a third
  time, same caller as the 05:30 and 07:58 logs. The bridge printed
  and returned 0.
- Proven from generated code (recomp_0016.c:22946): the panic path
  is `luaD_throw` (`sub_0026A530`): `L->errorJmp == NULL`, so the
  throw falls through to the panic-function icall plus
  `sub_002BE46B` -> `sub_002BE3A7` finalizers -> KeBugCheck(0).
  After KeBugCheck returns, `sub_002BE3A7` runs its epilogue
  (`sub_002C0947`, a `leave`-style restore) and returns, and
  `luaD_throw` falls through 16 `int3` padding bytes -- the game
  never expects to return from the panic function -- and returns
  normally to its caller. The game then runs on in a state it had
  declared unrecoverable.
- The crash follows immediately: icall 15159 -> 18795 (~3600
  icalls in <2 s after the last heartbeat), then SIGSEGV.
  `fault_addr=0x763D04EFD8`, `si_code=2` (SEGV_ACCERR),
  `pc=0x798B510768` in libc (base 0x798B443000, offset 0xCD768 --
  nearly the same offset as the round-47 crash, 0xCD85C, i.e. the
  same libc function entered with the stack already exhausted).
  Host `sp=0x763D04EE70`, ~1,005,120 bytes below the render
  thread's normal `sp` (~0x763D1442F0): the host stack fell ~1MB
  to the guard page. Guest `esp=0x00F66ABC`, ~105KB below the
  normal top (0x00F7FFF0). `host_bt` resolves (local .so, build
  48) to `fatalSignalHandler` <- `moh_neg1_read_emulated` <-
  libc frames <- `recomp_unimpl` <- `aa2_data_callback`; the
  backtrace is the signal handler's own and is not fully reliable
  after a stack overflow. The exact function behind the final
  ~3600 icalls is NOT provable from this log (no samples after
  +189.8 s, crash icall ring all zeros, and the burst never went
  through the 26DDE0 wrapper -- no depth marks, no guard trips,
  only call #1). What IS proven is the link that matters:
  KeBugCheck returned, the game executed ~3600 more icalls, and
  the stack overflowed. The bridge's own comment already admits
  it: returning 0 lets execution "carry on into whatever the bug
  check was there to prevent, so the real failure surfaced later
  somewhere unrelated."

### The fix (this round)

Halt on KeBugCheck (deferred since round 46, now with the log
proof that the return precedes the crash). In `bridge_KeBugCheck`
and `bridge_KeBugCheckEx`
(`source/xboxrecomp-0.16.0/src/kernel/kernel_bridge.c`), new
switch `RECOMP_KEBUGCHECK_HALT` (default 1; `=0` restores the old
print-and-return). When on (Android only): the line is mirrored
to moh-runtime.log via the existing `moh_bridge_logf` -- stderr
alone is not in the ZIP -- then the calling (render/guest-main)
thread is parked with `Sleep(INFINITE)`, which retries nanosleep
after EINTR, so the SIGUSR1 sampler cannot cut the park short.
The heartbeat watchdog (a separate thread) keeps printing the
frozen state, and the app stays alive to share the log. No lock
is held at the park: both log calls have returned. Windows
behavior is untouched (`xbox_KeBugCheck` there already exits the
process).

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`); `.so`
  contains the new `[KERNEL] KeBugCheck halt` string; only the
  pre-existing warnings.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[KERNEL] *** KeBugCheck: code=0x00000000 ***` followed by
   `[KERNEL] KeBugCheck halt: parking guest thread` around
   t~+190 s, then NO SIGSEGV: the game frozen (icall stuck,
   `game_frames` still 3) instead of a crash. That is the
   expected outcome for this round -- the halt is the proof, and
   the next step is whatever the game was throwing about, now
   visible without a crash on top.
2. If the halt line never appears and a SIGSEGV still happens,
   the crash came from a path that never reaches KeBugCheck --
   that refutes this round's theory, not the halt.

## Round 50: Lua panic is catchable after all -- fall back to the live pcall slot (09:49 log, build 49, 446 lines, NO crash)

### What the log shows

- Round 49 **proven**. `[KERNEL] *** KeBugCheck: code=0x00000000 ***`
  followed by `[KERNEL] KeBugCheck halt: parking guest thread`
  (lines 432-433, t~+135 s, about 55 s earlier than the +190 s
  estimate -- run variation, not a regression). **No SIGSEGV, no
  FATAL, no crash marker in either session.** The game stopped
  exactly where the round-49 fix said it should: the render
  thread is parked inside the KeBugCheck bridge.
  `game_frames=3`, `render_frames=255` throughout.
- The game thread's `icall_count` froze at **18315** at the halt
  (heartbeat t=+136.856 s). The `icall_count` that keeps rising
  after the halt (18315 -> 34320 over ~10 s, ~1600/s) is the
  **other threads'** icalls: `blocked_caller` stays frozen at
  `0x002BE455`, `stack_ret` at `0x002BE474`, and the frozen
  registers never change (eax 0x00F8007E, ecx 0x00000000,
  edx 0xE8EE8EF3, esp 0x00F7F170, last icall ord 95 =
  KeBugCheck). The halt works; the heartbeat counts all threads,
  not only the parked one. This resolves the open question from
  the start of this round -- it is not the halt failing to park
  the guest thread.
- Old repairs re-proven on the way: allocator unblocked in ~8 s,
  26E380 repairs fired repeatedly (`"end"`, `"or"`, rehash slots
  zeroed, `"attempt to "`, `"concatenate"`, `" a "`, then an
  unreadable string), 26DDE0 `espFix=+0`, `[NEG1]` 1x, 1B9FC5
  self-cut + back-edge + live beats, 1D2AA0 null-head cut #1.
  `[LONGJMP] refusing garbage buf 0x206E6924` fired once
  (line 431, immediately before the halt lines).

### Diagnosis: what the Lua panic was throwing

The four strings interned just before the halt are the fragments
of one Lua runtime error, built in order by
`sub_002708D0` = `luaG_typeerror` -> `sub_002706B0` =
`luaO_pushfstring` (verified in generated code,
`recomp_0016.c:33243` / `strings.json`):

1. `"attempt to "` (len 11, at `0x0034B5B0`, referenced from
   `0x00270911`) -- the literal head of Lua 5.0's
   `"attempt to %s a %s value"` format string. Not the
   `"attempt to index"` family (that format lives at
   `0x0034B4A8` and its first fragment would be
   `"attempt to index"`, which never appears).
2. `"concatenate"` (len 11) -- the operation name, `%s` #1.
3. `" a "` (len 3) -- the literal middle.
4. an **unreadable** string (len 0) -- the type name, `%s` #2,
   `edi = MEM32(tag * 4 + 0x34B1A0)` = `luaT_typenames[tag]`,
   which is `luaO_pushfstring`'s only 4th argument. The
   typename table lives in the title image (read-only), so the
   table cannot be corrupt; the TAG of the value being
   concatenated is out of range. The error is real and was
   raised correctly by the game; the string-table corruption
   (the 0x00F8007E cycle) only made the message's last word
   unreadable.

`luaD_throw` (`sub_0026A530`) then read `L->errorJmp =
0x206E6920` -- the same deterministic garbage value as the
07:58 and 09:21 logs (the buf handed to the bridge is
`0x206E6924` = errorJmp+4) -- and the round-48 refusal sent it
down the panic path to KeBugCheck, where the round-49 halt
parked it. The halt is the right outcome for an uncaught
panic, but on a real Xbox this error WOULD be caught: chunk
loading/execution runs inside `luaD_pcall` (`sub_0026A570`),
which arms a host setjmp slot for its lj buffer -- and that
slot is still live, because the throw happens inside the
pcall's protected call. Only `L->errorJmp` (a heap field) is
corrupt; the pcall frame and its slot are intact. The two
other `recomp_guest_longjmp` call sites (`recomp_0015.c`,
bufs `0x531D64` / `0x531DCC`) use fixed global jmp_bufs and
are never Lua errorJmps, so they must never be redirected.

### The fix (this round)

In `recomp_guest_longjmp`
(`source/xboxrecomp-0.16.0/src/kernel/xbox_memory_layout.c`),
new static helper `recomp_longjmp_fallback_to_live_slot`,
called at the start of the round-48 refusal branch (no-slot
buf that fails the garbage check). It jumps to the most
recent live setjmp slot instead of refusing, delivering the
error to the pcall that should have caught it. Before the
jump it writes the error code into the slot's `lj.status`
(`buf+0x40`): `luaD_throw` already wrote the code to the
CORRUPT errorJmp+0x44 (unmapped, dropped), so the real slot
still holds the status `luaD_pcall` initialised (0) -- without
the write, the pcall would return 0 and misreport the error
as success. The code is recovered from `g_edx`, which
`luaD_throw`'s codegen holds untouched between the status
write and this call (verified in `recomp_0016.c:22946`);
out-of-range values default to `LUA_ERRRUN` (2). Guest regs
are restored from the slot's setjmp-time copy (host TLS,
corruption-proof), never from the guest buf. The fallback
declines -- falling through to the round-48 refusal and the
round-49 halt, exactly as before -- when the buf is one of
the fixed global jmp_bufs, no slot is live, the newest slot's
buf is not a live ancestor frame (outside the stack range or
not above the current esp), or the slot's guest buf disagrees
with its setjmp-time copy (round-44 validation, 0x100
tolerance). Same switch `RECOMP_LONGJMP_GUARD` (default 1);
`=0` restores the round-48 behavior exactly. Both new log
lines are mirrored to moh-runtime.log via `moh_lj_logf`.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`); `.so`
  contains `falling back to live pcall slot` 2x and
  `fallback declined` 2x (stderr + runtime log); only the 10
  pre-existing warnings, none from the new code.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] garbage buf 0x206E6924 -- falling back to live
   pcall slot buf 0x... (status=2)` instead of the refusal +
   halt lines, and the game continuing past icall 18315 --
   either advancing (the pcall returns the error and the game
   handles it or skips the bad chunk) or reaching the next
   freeze/error, which the log will then name. Either way the
   halt no longer masks the loader's progress.
2. If the refusal + halt lines appear again instead, the
   fallback declined: the log will say why (`no live slot`
   is implicit; `fallback declined: ... disagrees with
   setjmp-time copy` is explicit), and that reason -- not the
   halt -- becomes the next round's target.

## Round 51: no test, no fix (10:39 log, build 50, 371 lines, NO crash)

The 10:39 log never reached the Lua path: zero `[LONGJMP]`,
zero KeBugCheck, the game never got to `luaD_throw`. Run
variation, not a regression -- the game stalled ~70 s in the
string-table grow/rehash (icall 14050), the rehash repair
fired and it advanced to icall 14605, but the log was pulled
only ~4 s into the last freeze. No file changed, no push.
Retest asked: same build 50, leave running 4-5 min before
pulling the log.

## Round 52: garbage Lua tag faults the typename lookup inside luaG_typeerror (14:27 log, build 50, 365 lines, CRASH)

### What the 14:27 log proved about round 50: NOT TESTED, NOT REFUTED

The game crashed (SIGSEGV, previous session; current session
never started the game) before ever reaching `luaD_throw`:
zero `[LONGJMP]` lines, zero KeBugCheck in the whole log.
The round-50 fallback was never exercised -- the game
faulted one step before it, while BUILDING the error
message. Not a round-50 regression.

Trajectory (start 14:25:01, ~124 s to crash): allocator
unblocked in ~8 s (icall 13933); 26E380 cut `"end"` then
`"or"` (13997 -> 14044 -> 14065); rehash freeze ~60-84 s,
20 slots zeroed + cursor cut, `[26DDE0] call #1 espFix=+0`
(14065 -> 14414); 1B9FC5 self-cut + back-edge + register
cut + live beats (14414 -> 14423 -> 14462); 1D2AA0
null-head cut (14462 -> 14511 -> 14606); 1B9FC5 2-node
cycle cut; then the crash at icall 15019 (0x3ACB).
`game_frames=3`, `render_frames=479` frozen (not a
progress signal). The game got FURTHER than the round-51
log (14605): it reached the Lua error path the round-50
fix was designed for, and died at its doorstep.

### The crash: SIGSEGV in luaG_typeerror's typename-table load

`FATAL NATIVE SIGNAL: B fault_addr=0x752CDD1398
fault_guest_va=0x414B398 si_code=2 (SEGV_ACCERR)
pc=0x763FFC04E4 sp=0x764A375E70`, abort_tid=0x2FA5
(the render thread; sp in the normal range -- NOT a host
stack overflow, unlike the round-47/48 crashes).
Guest regs: `eax=0xF8007E ecx=0x2C edx=0x34
ebx=0x69727473 ("stri") esi=0x34B270 edi=0x34
esp=0xF7F318 icall_count=0x3ACB`.

PC resolution (shift +0x20 measured on 8 symbols, uniform
across the file -- same as round 51; e.g. local
`xbe_entry_point` 0x1F2A5EC vs device file offset
0x1F2A60C): device file offset 0xB5F4E4 - 0x20 =
0xB5F4C4 -> `sub_002708D0`, `recomp_0016.c:41611`:
`edi = MEM32(eax * 4 + 0x34B1A0)` -- the `luaT_typenames`
table load in `luaG_typeerror`. The disassembly confirms
it: `ldr w8, [x8, w9, uxtw]` (0xB8694908), and the crash
report's host `x9=0x414B398` IS the load's index register
w9 -- the faulting guest VA, exactly.

The tag: `(0x414B398 - 0x34B1A0) / 4 = 0xF8007E` --
exactly the crash report's guest eax, and exactly the
recurring garbage string-table node (`0x00F8007E`, the
interned Lua keyword `"not"`). Valid Lua tags are 0..8.
So the operand TValue's tag word literally contains the
garbage node address: the string-table corruption and the
Lua TValue corruption are the same garbage. The exact
writer is still unproven -- same as every other
corruption in this hunt.

Call chain (host_bt, shift-corrected, oldest first):
outer `luaG_typeerror` (41641, formatting `"attempt to
%s a %s value"`, format at 0x34B5B0) -> `luaO_pushfstring`
(`sub_002706B0`, 41244) -> constant loader
(`sub_0026DDE0`, 33665) -> `sub_0026C660` (29745) ->
`sub_00270960` (41719, concat-error wrapper, op
`"concatenate"` at 0x34B5CC, tail-jumps to
`luaG_typeerror`) -> inner `luaG_typeerror` (41611,
fault). Note the outer typeerror's own table load
SUCCEEDED (its tag was valid) -- the corrupt operand is
the inner one, met while interning strings for the
message. The NEG1 handler is in the backtrace and
correctly declined (not a -1 read); the fault then went
to the fatal handler as before.

### The fix (this round)

In `android/app/src/main/cpp/native_entry.cpp`, new
fault-handler emulation `moh_typename_read_emulated`,
chained in `mmioFaultHandler` after the round-34 NEG1
check (disjoint conditions; a fault cannot match both --
a -1 load has rel 0x100000000, rejected here as not a
32-bit guest VA). When a LOAD faults with guest VA
exactly `0x34B1A0 + tag*4` with tag > 8, the faulting
instruction is exactly the table load (`ldr w8, [x8, w9,
uxtw]` = 0xB8694908), and w9 holds that same guest VA,
the load is emulated as a pointer to a static
`"unknown"` string: the handler seeds `"unknown\0"` in
low scratch at guest VA 0x1200 (next to the round-40
1D2AA0 scratch at 0x1000..0x1100 but outside its scan
range, in the low page the game never legitimately uses;
a single aligned 8-byte store, safe in a signal handler,
idempotent) and the runtime's own A64 decoder
(`mmio_emulate_a64`, same as the NEG1 path) writes
0x1200 into the destination register and advances pc.
The inner typeerror then completes, throws, and falls
through to the round-50 fallback -- the pcall returns
`LUA_ERRRUN` and chunk loading fails gracefully instead
of dying. Stores are never emulated; anything outside
the narrow gate falls through to the crash report
exactly as before. New switch `RECOMP_TYPENAME_GUARD`
(default 1; `=0` restores the crash), cached at handler
install like the NEG1 switch. Each emulation is counted
(`g_typename_reads_emulated`, last garbage tag in
`g_typename_last_tag`) and published by the heartbeat
as `[TYPENAME] garbage tag 0x... emulated as "unknown"
(N total)`, mirroring the `[NEG1]` line. The exact
instruction encoding is tied to the current codegen of
the table load; if the function is rebuilt with
different register allocation the gate silently stops
firing (crash as before) and the encoding must be
re-measured.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`);
  `.so` contains `RECOMP_TYPENAME_GUARD` and the
  `[TYPENAME]` line; only the 6 pre-existing warnings,
  none from the new code. The `"unknown"` seed constant
  verified: 0x006E776F6E6B6E75 == `"unknown\0"`.
- Gate logic verified off-device against the crash
  values (fault 0x752CDD1398, base 0x7528C86000, insn
  0xB8694908, x9 0x414B398): FIRES with tag 0xF8007E;
  rejects a -1 load (rel > 32 bits), a valid tag 4, a
  different instruction, and an x9 mismatch.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[TYPENAME] garbage tag 0xF8007E emulated as "unknown"
   (1 total)` (heartbeat line), followed by the round-50
   line `[LONGJMP] garbage buf 0x206E6924 -- falling back
   to live pcall slot buf 0x... (status=2)` instead of a
   crash, and the game continuing past icall 15019 --
   either advancing (the pcall returns the error and the
   game handles it or skips the bad chunk) or reaching
   the next freeze/error, which the log will then name.
2. If the crash reappears at the same PC with no
   `[TYPENAME]` line, the gate declined: check the fault
   VA / tag / instruction in the new crash report against
   the gate conditions -- a different tag shape or a
   rebuilt codegen is the prime suspect, not the
   emulation itself.

## Round 53: the round-50 fallback declines -- the most recent slot disagrees (15:01 log, build 52, 621 lines, NO crash)

### What the 15:01 log proved

- Build 52, 621 lines, ~354 s (game start 14:55:56, log pulled
  15:01:21). **NO crash**: no crash marker, no FATAL, no
  SIGSEGV/SIGABRT. The game halted via the round-49 KeBugCheck
  halt at t~+164 s and stayed parked (blocked_caller 0x002BE455,
  stack_ret 0x002BE474, frozen regs, icall_count climbing only
  from the other threads).
- **Round 52 NOT TESTED, NOT refuted**: zero `[TYPENAME]` lines
  in the whole log. The `[TYPENAME]` heartbeat line is published
  whenever the emulation counter changes, and dozens of heartbeats
  ran after the throw -- so the typename-table fault never
  happened in this session (the tag was valid this time, or the
  error path did not read the table). The emulation still guards
  the 14:27 fault shape.
- **Round 50 reached the longjmp path for the first time, and
  the fallback DECLINED**:
  `[LONGJMP] fallback declined: live slot buf 0x00F7F464
  disagrees with setjmp-time copy (bad buf 0x206E6924)`,
  then the round-48 refusal and the KeBugCheck halt. The
  errorJmp garbage is the same deterministic 0x206E6924 as the
  07:58 / 09:21 / 09:49 logs.
- Trajectory: allocator unblocked in ~8 s (icall 14016);
  26E380 cut `"end"`/`"or"`; rehash ~60-84 s (20 slots zeroed);
  `[26DDE0] call #1 espFix=+0`; 1B9FC5 self-cut + back-edge +
  register cut + live beats; 1D2AA0 null-head cut; the same
  error fragments interned as in round 49 (`"attempt to "`,
  `"concatenate"`, `" a "`, then an unreadable typename
  lookup) -- then the throw at icall 15120, game_frames=3,
  render_frames=992 frozen. No 26DDE0 guard trip, no esp
  repair fired in this session.

### Diagnosis: why the decline cannot be fully explained yet

- The decline line names only the bufs, not the five deltas,
  so this log cannot prove whether the slot's frame was really
  overwritten (garbage deltas) or the slot is stale
  (small/structured deltas).
- What IS proven from generated code + runtime code:
  there are exactly 3 setjmp sites in the whole game
  (`recomp_0015.c:75584, 93245` with the fixed global bufs
  0x531D64/0x531DCC, and `recomp_0016.c:23017` in
  `luaD_pcall`), so every stack-buf slot is a `luaD_pcall`
  lj buffer -- the declined slot 0x00F7F464 is a pcall slot,
  in the live ancestor region (stack 0x00780000..0x00F80000,
  above the freeze esp 0x00F7F2A8, 0x74 above the loader
  entry esp 0x00F7F3F0).
- The slot list itself can hold stale entries: it is never
  pruned when a pcall returns normally, and re-arming an
  existing buf refreshes its copy in place without
  reordering -- so the last list entry is the last DISTINCT
  buf armed, not necessarily the innermost live pcall. The
  round-50 fallback tried only that one entry.
- On a clean path the buf and the copy DO agree (verified
  from the generated code: the slot copy is captured at
  `recomp_setjmp_slot` with g_esp = E0-0x58; the game's
  setjmp `sub_002C1510` then writes buf esp = E0-0x5C, so
  d_esp = +4; ebp/ebx/edi/esi are stored unchanged between
  the two -- all within the 0x100 tolerance). A decline
  therefore means a large disagreement, not an off-by-a-few
  arithmetic error.

### The fix (this round)

- `recomp_longjmp_fallback_to_live_slot` now scans the slots
  newest-to-oldest and takes the first one that is a live
  ancestor frame AND agrees with its setjmp-time copy
  (same two gates, same 0x100 tolerance, same
  `RECOMP_LONGJMP_GUARD` switch, default 1). Global bufs
  and dead frames are skipped silently. If no candidate
  passes, it declines exactly as before (new line
  `[LONGJMP] fallback declined: no live slot agreed with
  setjmp-time copy (bad buf 0x...)`).
- Each skipped candidate now logs its five deltas:
  `[LONGJMP] fallback skip: slot buf 0x... disagrees with
  setjmp-time copy (d_esp=%+d d_ebp=%+d d_ebx=%+d d_edi=%+d
  d_esi=%+d) (bad buf 0x...)` -- so the next log
  discriminates a really overwritten frame (garbage deltas)
  from a stale slot (small/structured deltas). The success
  line is unchanged.
- Safety: scanning costs nothing -- a slot is only jumped
  to after passing the round-44 agreement gate, and jumping
  to an outer pcall still delivers the error to a pcall
  that should catch it (one level up) instead of the
  KeBugCheck halt. The status write, reg restore from the
  slot copy, and `s_jmp_used = i + 1` trim are unchanged.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`);
  `.so` contains `fallback skip: slot buf` (2x) and
  `no live slot agreed` (2x) plus the unchanged
  `falling back to live pcall slot` (2x); only the 10
  pre-existing warnings, none from the new code.
- Scan logic verified off-device against the 15:01 values
  (esp 0x00F7F2A8): the real log's single disagreeing slot
  still declines; a disagreeing most-recent slot plus an
  agreeing older slot picks the older one; the global bufs
  are skipped silently; all-disagreeing declines; a dead
  frame (buf <= esp) is skipped.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] garbage buf 0x206E6924 -- falling back to live
   pcall slot buf 0x... (status=2)` instead of the decline +
   refusal + halt, and the game passing icall 15120 -- either
   advancing (the pcall returns LUA_ERRRUN and the game
   handles it or skips the bad chunk) or reaching the next
   freeze/error, which the log will then name.
2. If the decline reappears, it will now read
   `[LONGJMP] fallback skip: slot buf 0x... disagrees ...
   (d_esp=... d_ebp=... ...)` for each skipped candidate and
   `[LONGJMP] fallback declined: no live slot agreed ...` --
   the deltas say whether the frames are really overwritten
   (garbage, e.g. 0x6E69xxxx) or the slots are stale (small
   values), which decides the next round.
3. The `[TYPENAME]` line is still expected on runs where the
   14:27 fault shape recurs (garbage tag in the typename
   load); its absence in a run where the tag is valid is
   not a refutation.

## Round 54: the live pcall's slot is missing -- the 32-slot list evicts it (15:47 log, build 53, 525 lines, NO crash)

### What the 15:47 log proved about round 53: DECLINED AGAIN, now with deltas

- Log `moh-android-log-20261209-154724_17_ixbn.zip`, generated
  2026-12-09 15:47:24 -03; session started 15:43:35 (game start
  tapped), build 53 by install sequence (CI #324 green 15:33 ->
  session 15:43:35). 525 lines, t to +241.68 s, SEM crash (no
  crash marker, no FATAL, no SIGSEGV/SIGABRT).
- The fallback DECLINED again, now with the round-53 deltas
  (lines 424-428):
  `[LONGJMP] fallback skip: slot buf 0x00F7F464 disagrees with
  setjmp-time copy (d_esp=-13719244 d_ebp=-13722941
  d_ebx=+16275872 d_edi=-3 d_esi=+0) (bad buf 0x206E6924)`
  `[LONGJMP] fallback declined: no live slot agreed with
  setjmp-time copy (bad buf 0x206E6924)`
  `[LONGJMP] refusing garbage buf 0x206E6924 value=1
  (readable=0 esp=0x00000000 eip=0x00000000) -- skipping guest
  longjmp`
  `[KERNEL] *** KeBugCheck: code=0x00000000 ***` +
  `[KERNEL] KeBugCheck halt: parking guest thread`
- Exactly ONE skip line: the scan found only one live
  candidate -- the same stale slot buf 0x00F7F464 as in round
  53. The throw was at icall ~15085, game_frames=3,
  render_frames=233 frozen; post-halt heartbeats show
  esp=0x00F7F170, blocked_caller 0x001ED67C,
  stack_ret 0x002BE474, icall climbing only from other
  threads. Zero `[TYPENAME]` lines -- round 52 still NOT
  tested, NOT refuted.
- Old repairs re-proven on the way: allocator ~8 s, 26E380
  cuts `"end"` / `"or"` (with one `[NEG1]` firing), rehash,
  `[26DDE0] call #1 espFix=+0`, 1B9FC5 self-cut + back-edge +
  register cut + live beats, 1D2AA0 null-head cut, the same
  error fragments interned (`"attempt to "`, `"concatenate"`,
  `" a "`, then unreadable typename).

### Diagnosis: the stale slot is proven stale; the live pcall's buf is absent from the list

- Delta decoding (from `recomp_longjmp_fallback_to_live_slot`):
  `b_esp = MEM32(buf+0x10) + 4`, `d_esp = b_esp -
  (copy.esp - 4)`; the other four are straight buf-minus-copy.
  Assuming a fresh copy (E0 = 0x00F7F464 + 0x48 = 0x00F7F4AC;
  copy.esp = 0x00F7F454, copy.ebp = 0x00F7F4A8): buf.esp =
  0x00269D80 and buf.ebp = 0x00268F6B. Verified against
  generated code: 0x00269D80 is exactly the entry of
  `sub_00269D80` (37-byte fpo_leaf, `recomp_0016.c:21154`) -- a
  function pointer, not a return address; 0x00268F6B is
  exactly a pushed return address inside `sub_00268EA0`
  (`PUSH32(esp, 0x00268F6Bu)` before the call to
  `sub_00267F60`). A buf whose +0x00 holds a return address
  and whose +0x10 holds a function pointer is NOT a jmp_buf
  -- it is reused stack data. The slot is PROVEN stale: the
  pcall that armed buf 0x00F7F464 has returned, and its stack
  memory was reused by a later call chain through
  `sub_00268EA0`. The small d_edi=-3 / d_esi=+0 do not prove
  intactness -- the reusing path uses the same registers
  (esi = L throughout the loader).
- The live pcall's buf is ABSENT from the slot list, by
  elimination: the scan gate uses the TRUE esp (`#define esp
  g_esp` in `recomp_types.h:1364`, so `cand <= g_esp` is
  judged against the real throw-time esp ~0x00F7F2A0); a live
  pcall's buf (ebp-68 of an ancestor frame, ~0x00F7F3xx-
  0x00F7F4xx) would pass the gate and produce a second skip
  line or a success line -- neither happened. No trim
  happened either: zero `[LONGJMP] ok/corrupt` lines, and
  those ARE mirrored to the runtime log since round 46, so
  no successful `recomp_guest_longjmp` ran and
  `s_jmp_used = i + 1` never executed.
- The ONLY remaining removal path in `recomp_setjmp_slot`
  is the overflow branch: when the 32-slot list is full it
  overwrote the deepest entry (`s_jmp_used = 31`). A nested
  pcall that arms and returns normally therefore evicts the
  still-live outer pcall's native jmp_buf. Supporting facts:
  only 3 setjmp sites exist in the whole game (two global
  bufs + `luaD_pcall`, `recomp_0016.c:23017`); the game
  setjmp `sub_002C1510` is called ONLY from those sites, so
  a live pcall frame's setjmp always registers its buf; and
  the 26DDE0 wrapper logs only its first 4 calls yet shows
  exactly `call #1` in this log -- the loader ran ONCE, no
  26DDE0 recursion, no guard trip, so the evicting pcall is
  elsewhere in the load path (the stale buf's E0 0x00F7F4AC
  sits 188 bytes above the 26DDE0 entry esp 0x00F7F3F0, in
  the caller region).
- REFUTED fix direction (checked before implementing): an
  ebp-chain walk to find the live pcall frame cannot resume
  it. Resuming a pcall needs the NATIVE jmp_buf, which only
  exists inside a slot (`longjmp(s_jmp[i].native, ...)`); a
  walk-found buf with no slot has no host resume point, and
  for a buf WITH a slot the round-53 scan already examines
  it. The fix must be RETENTION (never lose the live slot),
  not recovery. The walk's signatures were still verified
  in generated code and are recorded here for reference:
  game setjmp `sub_002C1510` (`recomp_0017.c:155085`)
  writes buf+0x00 ebp, +0x04 ebx, +0x08 edi, +0x0C esi,
  +0x10 esp, +0x14 return address (`MEM32(esp)` = 0x0026A598
  for luaD_pcall), +0x18 FS base, +0x20 `0x56433230`
  ("VC20"); clean-path relations are buf.ebp - buf = 0x44
  and buf - buf.esp = 0x14.

### The fix (this round)

- `RECOMP_JMPBUF_SLOTS` 32 -> 256 in
  `recomp_setjmp_slot` (`xbox_memory_layout.c`). A session
  arms far fewer than 256 distinct bufs; only the render
  thread arms guest setjmps.
- Overflow policy: when full, evict the OLDEST provably-dead
  slot instead of overwriting the deepest. Dead = buf inside
  the stack range and at or below the current esp at arm
  time (its frame has returned); the fixed global bufs
  (0x531D64 / 0x531DCC) are outside the stack range, so this
  test never evicts them. The tail is shifted down so the
  new buf still lands at the top -- the fallback scans
  newest-to-oldest and the last entry must stay the most
  recently armed one. If no slot is provably dead, the old
  overwrite-deepest behavior is kept as fallback. Both
  branches log (first 4, stderr + runtime log):
  `[LONGJMP] slot list full (256 slots): evicting dead slot
  buf 0x... for new buf 0x...` /
  `[LONGJMP] slot list full (256 slots): no dead slot,
  overwriting deepest buf 0x... for new buf 0x...` -- so the
  next log proves whether overflow happens at all.
- The decline line now carries counts:
  `[LONGJMP] fallback declined: no live slot agreed ...
  (bad buf 0x...) (slots=%d live=%d)` -- list size and live
  candidates examined, so the next log proves whether the
  live pcall's slot is even present.
- Switch: the fallback that consumes the slots is already
  gated on `RECOMP_LONGJMP_GUARD` (default 1); =0 restores
  the round-48 refusal exactly, so the retention fix is
  inert with the guard off. No new switch: slot capacity is
  infrastructure, and the policy only changes which slot is
  dropped when full, preferring a provably-dead one.

### Verification

- Local NDK build exit 0 (cmake-build2, `moh_android`);
  `.so` contains `slot list full` (4x: evict + overwrite,
  fprintf + runtime mirror each) and the decline line with
  `(slots=%d live=%d)`; only the 10 pre-existing warnings,
  none from the new code.
- Eviction logic verified off-device against a faithful
  replica (8-slot table): full list with a dead slot evicts
  the oldest dead one, keeps the global buf and live slots,
  new buf lands at top; full list with no dead slot falls
  back to overwrite-deepest; re-arm in place neither grows
  nor reorders the list. All pass.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] garbage buf 0x206E6924 -- falling back to live
   pcall slot buf 0x... (status=2)` instead of the decline +
   refusal + halt, and the game passing icall 15120 -- the
   pcall returns LUA_ERRRUN and the game handles it or skips
   the bad chunk, or it reaches the next freeze/error, which
   the log will then name.
2. If the decline reappears, it will now read
   `(slots=%d live=%d)`: slots near 256 means the list is
   still filling (overflow path engaged -- check for the
   `slot list full` lines); live=1 with the same stale
   0x00F7F464 means the live pcall's slot is STILL missing
   and the eviction theory is wrong, which decides the next
   round.
3. The `[TYPENAME]` line is still expected on runs where the
   14:27 fault shape recurs (garbage tag in the typename
   load); its absence in a run where the tag is valid is
   not a refutation.

## Round 55: the -1 poison reaches a STORE -- the rehash re-link faults one instruction past the NEG1 load fix (17:56 log, build 54, 289 lines, CRASH)

### What the 17:56 log proved: a NEW -1 manifestation, before any longjmp

- Log `moh-android-log-20261209-175639_23_6022.zip`, generated
  2026-12-09 17:56:39 -03. The crash is in the PREVIOUS session
  (`moh-crash-previous.marker` present; current session, 8
  lines, never started the game). Previous session started
  17:55:25, game start tapped 17:55:45, build 54 by install
  sequence (CI #325 green 16:32 -> session 17:55:25; the log
  carries no build marker, same caveat as rounds 53/54).
  289 lines, game ran ~62 s, then FATAL.
- Trajectory (all old repairs re-proven on the way):
  allocator freeze at icall 2804, unblocked in ~8 s to 13946
  (game_frames 0 -> 3); heap repair (25 fixes, 13 bins);
  26E380 cuts `"end"` (14020 -> 14074) and `"or"`
  (14074 -> 14109); rehash freeze at 14109, sampler naming
  `sub_0026E2E0+0x1100` (insert, right after the call to
  rehash `sub_0026E240`); rehash repair zeroed 20 bucket
  slots + cursor cut (`rehash cursor 0x00F8007E self-loop
  (garbage) -- memory cut, retrying each beat (new bucket
  27)`); then the crash, ~1 s after the repair lines.
- Crash: `FATAL NATIVE SIGNAL: B` (SIGSEGV),
  `fault_addr=0x7627505000 fault_guest_va=0x100000000
  si_code=2` (SEGV_ACCERR), `pc=0x7641E36470 sp=0x763A8D7830
  lr=0x7641E36438`, `guest_x86{eax=0xFFFFFFFF ecx=0x0 edx=0x0
  ebx=0xF85A10 esi=0xF800AE edi=0x3F esp=0xF7F39C
  icall_count=0x371D}` (14109). `render_frames=594`
  frozen, `game_frames=3`.
- Zero `[LONGJMP]`, zero `[TYPENAME]`, zero `KeBugCheck`,
  zero `[NEG1]` in the whole log. The game NEVER reached
  `luaD_throw`: it died at icall 14109 in rehash, before the
  Lua loader phase (~15000). Rounds 52/53/54 are NOT
  exercised and NOT refuted -- this is NOT a round-54
  regression. (The 15:47 session's `[NEG1]` firing shows the
  load path works; this session simply never reached a
  longjmp.)

### Diagnosis: pc resolves (with the measured +0x20 shift) to the rehash re-link STORE

- Device `.so` base 0x764130A000 (from the `[SAMPLE]` lines,
  which print it). Shift measured on THIS log, four ways,
  all +0x20, same value as rounds 51/52: frameLR
  `sub_00270B60+0x42C` (file offset 0xB2D6EC) vs local
  0xB2D2A0+0x42C; frameLR `sub_0026E2E0+0x1100` (0xB96D8C)
  vs local 0xB95C6C+0x1100; frameLR `sub_001C57D0+0xC7C`
  (0x231A120) vs local 0x2319484+0xC7C; GOT "was" value
  for `sub_0026DDE0` (0x7641E171C8 -> offset 0xB0D1C8) vs
  local 0xB0D1A8. (Lesson re-learned the hard way: hand
  subtraction of 0x7641E36470 - 0x764130A000 first gave
  0xB0C470 -- wrong; python gives 0xB2C470. Never do
  hex subtraction by hand for crash PCs again; the first
  wrong value pointed at `sub_00267BD0` and wasted a full
  round of reasoning before the correction.)
- Corrected resolution (device offset - 0x20, return
  addresses - 1, per the handler's own comment):
  pc 0x7641E36470 -> local 0xB2C450 ->
  `sub_0026E240` (rehash), `recomp_0016.c:34154`,
  `MEM32(eax) = ebp`. Host backtrace, innermost first:
  `sub_0026E240` (34154) <- `sub_0026E2E0` (34307, insert,
  right after the call to rehash) <- `sub_0026E380`
  (34434, lookup) <- `sub_00270B60` (42167) <-
  `sub_002687B0` (16983) <- `sub_0026A570` (23033,
  `luaD_pcall` -- the game IS inside the protected call)
  <- `sub_00268A70` (17354). The chain is coherent:
  lookup misses -> insert -> rehash.
- The faulting instruction is a STORE:
  `str w9, [x13, x14]` at local 0xB2C450
  (`recomp_0016.c:34154`, the re-link in the rehash inner
  loop `loc_0026E290`). Crash registers confirm it:
  x13 = 0xFFFFFFFF (guest eax, the node pointer) and
  x14 = 0x7527505000 (guest base), so the effective
  address is base + 0xFFFFFFFF = 0x7627504FFF; the 4-byte
  store spans 0x7627504FFF..0x7627505002 and faults at the
  first unmapped byte, 0x7627505000 -- exactly si_addr.
- The same iteration's preceding LOAD was already emulated:
  `loc_0026E290` runs `ecx = MEM32(eax + 8)` (34147, VA
  0x7 -- low page, no fault), then `edx = MEM32(eax)`
  (34148, `ldr w8, [x8, x9]`, VA 0xFFFFFFFF -- MUST fault),
  then `ebp = MEM32(esi + ecx * 4)` (34153), then the
  store (34154). eax is not written between the load and
  the store, so the load executed with eax == 0xFFFFFFFF
  and faulted -- and execution still reached the store.
  The only way past that load is the round-34 NEG1
  emulation (plain LDR, rel == 0x100000000 -> 0, pc+4).
  The counter increment is invisible in the log because
  the heartbeat only publishes it on the next 2 s beat
  and the process died <2 s later -- zero `[NEG1]` lines
  does NOT prove the handler never fired (same lesson as
  round 44's withdrawn refutation, now in the other
  direction).
- The -1 itself: the rehash chain-walk's `eax` is a node
  pointer taken from a bucket slot (`eax = MEM32(edx +
  ecx * 4)`, 34140-ish) or from the previous node's next
  field (`eax = edx`, 34156). One of those words holds
  0xFFFFFFFF -- a chain link poisoned by the same garbage
  writer as every other -1 in this hunt (exact writer
  still unproven). The heartbeat rehash repair zeroes
  bucket slots holding 0x00F8007E/0x00F811A0/0x00F8006C,
  but the poison here lives in a chain LINK (`next`
  field), not in a bucket slot, so the slot-zeroing never
  sees it.
- Why NEG1 declined: the round-34 gate only accepted
  LOADs ("never emulate a store"). The faulting
  instruction is a store, so `moh_neg1_read_emulated`
  returned false before reaching the decoder -- even
  though the decoder (`mmio_emulate_a64`) already handles
  stores (it calls `neg1_write_never` and advances pc).
  The game died one instruction past the fix.

### The fix (this round)

- `moh_neg1_read_emulated` (`native_entry.cpp`, same
  switch `RECOMP_NEG1_READ_ZERO`, default 1; `=0` now
  restores the crash for both loads and stores): the gate
  accepts integer loads AND stores at the -1 boundary
  (rel == 0x100000000 only). Single load/store class
  (op 7): opc 0 = store, 1/2/3 = loads; pair class
  (op 5): L==0 = store pair, L==1 = load pair, modes
  1..3. FP/SIMD (V==1) stays declined, as before;
  anything the decoder does not understand (atomics,
  PRFM, unprivileged forms) still falls through to
  `xbox_PosixMmioFault` / the crash report exactly as
  before. A store is emulated as a no-op skip: the
  decoder calls `neg1_write_never` and advances pc by 4.
- Safety argument (same as round 34's, extended): no
  legitimate guest access can span the top of the 4 GB
  window -- only a poisoned -1-ish pointer can -- so the
  destination address does not exist and discarding the
  value is safe. After the skip, the rehash writes the
  poisoned node into the new bucket slot
  (`MEM32(esi + ecx * 4) = eax`, 34155, a store to a
  VALID address) and takes `eax = edx` (= 0, from the
  emulated load), exiting the chain walk; a later lookup
  on that bucket reads the -1 head and the load path
  emulates it as 0 ("not found" -> insert). The game
  does not loop: the emulated edx == 0 ends the walk.
- Diagnostics: stores are counted separately as
  `g_neg1_writes_skipped` (loads keep
  `g_neg1_reads_emulated`), published by the heartbeat
  as `[NEG1] guest -1 write skipped as no-op (N total)`,
  mirroring the read line. The heartbeat comment now
  records that zero `[NEG1]` lines do not prove the
  handler never fired -- the counter is only published
  on the next beat.

### Verification

- Gate logic verified off-device in python against the
  observed encodings: the rehash store
  `str w9, [x13, x14]` = 0xB82E69A9 accepts as store;
  the rehash load `ldr w8, [x8, x9]` = 0xB8696908 and
  the round-34 load `ldr w8, [x8, w9, uxtw]` =
  0xB8694908 accept as loads; ADD and BL decline; LDP/STP
  pairs accept (load/store respectively).
- Local NDK build exit 0 (cmake-build2, `moh_android`);
  `.so` contains `guest -1 write skipped as no-op` (1x)
  and `guest -1 read emulated as 0` (1x) and `slot list
  full` (4x); only pre-existing warnings, none from the
  new code. `git diff origin/android-port-playable` for
  `native_entry.cpp` is exactly this round's change
  (98 insertions, 13 deletions).
- Verification of the fix itself is the device log.

### What the next log should show

1. `[NEG1] guest -1 write skipped as no-op (1 total)` --
   and possibly `[NEG1] guest -1 read emulated as 0`
   on the same beat -- with icall advancing past 14109
   through the rehash, instead of the SIGSEGV at
   `sub_0026E240+0x8D4`. The rehash completing is the
   fix working; the game then reaches 1B9FC5 / 1D2AA0 /
   the Lua loader as in earlier runs.
2. If the crash reappears at the same pc with a store
   instruction, the gate/decoder declined a store form
   (atomic, unprivileged, FP) -- the next log's pc and
   the instruction encoding will name it.
3. The `[LONGJMP]` fallback line is still expected only
   once the game reaches `luaD_throw` (~icall 15085+);
   this round's crash was before that, so its absence
   here proves nothing about rounds 50/53/54.
4. The `[TYPENAME]` line is still expected on runs where
   the 14:27 fault shape recurs; its absence in a run
   where the tag is valid is not a refutation.

## Round 56: the fallback declines a THIRD time -- and (slots=1 live=1) refutes round 54 (14:09 log, build 55, 528 lines, NO crash)

### What the 14:09 log proved: round 55 untested, the longjmp decline is the blocker again

- Log `moh-android-log-20261210-140934_0_r9ta.zip`, generated
  2026-12-10 14:09:34 -03. Current session (no crash marker,
  current or previous): started 14:05:19, game start tapped
  14:05:39, ran ~254 s (~4.2 min, as asked). 528 lines, NO
  crash, NO SIGSEGV/SIGABRT. Build 55 by install sequence
  (CI #326 green 2026-12-09 18:44 -> session 14:05:19; the
  log carries no build marker, same caveat as rounds 53-55).
- Trajectory (all old repairs re-proven on the way):
  allocator freeze at icall 2807, unblocked to 13965
  (game_frames 0 -> 3); 26E380 cuts `"end"` and `"or"`;
  rehash freeze at ~14051, repair zeroed 20 bucket slots
  (1, 2, 3, 6, 8, 9, 11, 14, 15, 17, 19, 20, 21, 22, 23,
  24, 25, 27, 29, 30) + cursor memory cut (`rehash cursor
  0x00F8007E self-loop (garbage) -- memory cut, retrying
  each beat (new bucket 27)`); 1B9FC5 self-cut +
  register cut (14423 -> 14624); 26DDE0 call #1
  entry=0x00F7F3F0 exit=0x00F7F3F4 espFix=+0 depth=0.
  Game icall: 13965 (t=+40 s) -> 14051 (t=+60 s) ->
  14423 (t=+101 s) -> 14624 (t=+121 s) -> 15078
  (t=+137 s) -> 15087 (t=+145 s) -> 15091 (t=+153 s,
  frozen). `game_frames=3`, `render_frames=601`.
- Zero `[NEG1]` lines (loads AND writes) in the whole
  log, across ~100 heartbeat beats. The heartbeat
  publishes both counters whenever they move, so both
  counters stayed 0 all session: no -1 load or store
  faulted. Round 55 is NOT exercised and NOT refuted --
  the game passed the rehash through the repair cuts,
  not through NEG1 emulation; the -1 store fault simply
  did not occur this run (heap corruption is
  run-dependent: build 54 crashed on it, build 55 did
  not meet it). The fix stays in place, untested.
- Zero `[TYPENAME]` lines: the typename-table load did
  not fault this run either (the CONCAT value's tag was
  valid this time). Round 52 likewise untested, not
  refuted.
- The game DID reach `luaD_throw` (icall ~15091): the
  [26E380] lines intern `"attempt to "`, `"concatenate"`,
  `" a "` (the Lua error fragments), then `"lookup str
  unreadable (len 0)"`, then at ~t=+160 s:
  `[LONGJMP] fallback skip: slot buf 0x00F7F464 disagrees
  with setjmp-time copy (d_esp=-13719244 d_ebp=-13722941
  d_ebx=+16275872 d_edi=-3 d_esi=+0) (bad buf 0x206E6924)`
  `[LONGJMP] fallback declined: no live slot agreed with
  setjmp-time copy (bad buf 0x206E6924) (slots=1 live=1)`
  `[LONGJMP] refusing garbage buf 0x206E6924 value=1
  (readable=0 esp=0x00000000 eip=0x00000000) -- skipping
  guest longjmp`
  `[KERNEL] *** KeBugCheck: code=0x00000000 ***`
  `[KERNEL] KeBugCheck halt: parking guest thread`.
  Same slot, same deltas, same bad buf as rounds 53/54.
  After the halt the game thread is parked (icall frozen
  at 15091 for the game; the heartbeat's icall_count
  keeps rising from other threads only: 18350 at t=+161 s
  -> 165611 at t=+253 s).
- **Round 54's premise is REFUTED by this log.** Round
  54 said the 32-slot list overflow evicted the live
  pcall's slot. With 256 slots the list holds exactly
  ONE entry at decline time (slots=1), and zero
  `[LONGJMP] slot list full` lines: no overflow ever
  happened. The live pcall's slot was never evicted --
  it was never lost. The question is why the ONE slot
  disagrees, not where the others went.

### Diagnosis: the one slot IS the live pcall's slot -- proven by elimination

- The throw is inside a luaD_pcall: the CONCAT error is
  raised by the VM (luaG_typeerror, sub_002708D0) while
  executing a chunk, and chunk execution runs under
  sub_00268B00's loop pcall (luaD_pcall, sub_0026A570).
- The setjmp site (recomp_0016.c:23017) unconditionally
  calls `recomp_setjmp_slot(MEM32(esp))` on every
  luaD_pcall entry. Every pcall in the session armed the
  same buf 0x00F7F464 (same call chain, same stack depth
  every iteration), refreshing the slot in place.
- No removal path ran: zero `[LONGJMP] buf ok` /
  `corrupt jmp_buf` lines means no successful longjmp
  ever matched a slot (the `s_jmp_used = i + 1` trim
  never ran); slots=1 < 256 means no overflow. The
  list only ever grew, and it has one entry -- so the
  live pcall's buf IS 0x00F7F464, and its slot copy is
  the live pcall's setjmp-time state, refreshed at its
  entry seconds before the throw.
- The guest buffer at 0x00F7F464 was therefore
  overwritten AFTER arming, by the same corruption that
  made L->errorJmp garbage (0x206E6920). The other
  branch is refuted by arithmetic (verified in python):
  in luaD_pcall esp = ebp-0x54 at arming and buf =
  ebp-68, so slot.esp = buf+0x10, slot.ebp = buf+68.
  If the buffer were a valid jmp_buf (esp/ebp ~
  0x00F7F454/0x00F7F4A8), the slot copy would have to be
  esp ~0x01C94B24 / ebp ~0x01C959E5 -- a gap of 0xEC1,
  not 0x54, and outside every guest stack, with esp and
  ebp 12 MB apart inside one frame. Impossible. So the
  slot copy is sane and the buffer now holds other stack
  data: assuming slot.ebx = 0, the buffer reads
  esp=0x00269DA4, ebp=0x00268F6B (code addresses in the
  0x268xxx Lua-API wrappers -- return addresses) and
  ebx=0x00F859A0 (heap, next to the string table).
- Consequence: the fallback's agreement gate is a false
  negative here. It demands a corruptible guest buffer
  agree with a corruption-proof host-TLS copy, while the
  round-44 match path already treats disagreement as
  "buffer corrupt, use slot copy" (it restores regs from
  the slot and jumps). The fallback should do the same
  for a slot that is provably the live pcall's slot.

### The fix (this round)

- `recomp_longjmp_fallback_to_live_slot`
  (`source/xboxrecomp-0.16.0/src/kernel/xbox_memory_layout.c`,
  same switch `RECOMP_LONGJMP_GUARD` for the fallback
  itself): pass 1 is UNCHANGED (newest-to-oldest scan,
  take the first live slot whose buffer agrees). Pass 2
  runs only when pass 1 declines: take a disagreeing
  live-ancestor slot when it is provably the live
  pcall's slot -- (i) structural: `cand ==
  slot.ebp - 68`, the luaD_pcall frame layout
  (recomp_0016.c:23017: buf = ebp-68; the two global
  bufs never reach here, they fail the live gate), which
  proves the copy is a real pcall arming and not garbage
  from a corrupt-esp moment; and (ii) liveness: new
  helper `recomp_lj_frame_live` walks the saved-ebp
  chain in guest memory from g_ebp upward (each framed
  function pushes its caller's ebp at [ebp]) and must
  reach slot.ebp, proving the pcall frame is a live
  ancestor. The walk is bounded (64 steps) and
  fail-safe: any out-of-range, non-increasing or cyclic
  link returns 0, and the fallback declines as before.
  A corrupt chain can only cause a decline, never a bad
  jump.
- The take-over itself is unchanged: status written to
  slot_buf+0x40 from g_edx (default LUA_ERRRUN 2),
  regs restored from the slot copy (never from the
  buffer), `s_jmp_used = i + 1` trim, native longjmp.
  Only the acceptance test changed.
- Diagnostics: the trust take logs `[LONGJMP] garbage
  buf 0x%08X -- live pcall slot buf 0x%08X buffer
  disagrees (d_esp=%+d ...) -- trusting slot copy
  (status=%u)` (stderr + runtime log, same mirroring as
  round 46); a pass-2 rejection logs `[LONGJMP] trust
  skip: slot buf 0x%08X disagrees ... (structural=%d
  chain=%d)` (first 5).
- Switch: `RECOMP_LONGJMP_TRUST_SLOT`, default 1;
  `=0` restores round-53 behavior exactly (pass 1 only).
- Note on the ebp-chain walk (round-54 refutation does
  NOT apply here): round 54 refuted walking the ebp
  chain to FIND a buf with no slot, because resuming
  needs the native jmp_buf only a slot holds. Here the
  walk only VALIDATES a slot we already have -- the
  native jmp_buf comes from the slot, as always.

### Verification

- Local NDK syntax-only compile of
  `xbox_memory_layout.c` (aarch64-linux-android26-clang,
  same include paths as the CI build) exits 0 with
  ZERO errors; the only warnings are pre-existing ones
  elsewhere in the file (format `%lu` vs DWORD at
  3664/3779/4296/4340/4446/4463, `/*` in a comment at
  kernel.h:501), none from the new code.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] garbage buf 0x206E6924 -- live pcall slot
   buf 0x00F7F464 buffer disagrees (d_esp=-13719244
   ...) -- trusting slot copy (status=2)` -- and then
   icall advancing past 15120 as luaD_pcall returns the
   error and the game continues (the sub_00268B00 loop
   retries or the game handles it). That is the fix
   working; the next freeze/error after it is a new
   round.
2. `[LONGJMP] trust skip: slot buf 0x00F7F464 ...
   (structural=1 chain=0)` -- the pcall frame is NOT
   on the ebp chain, i.e. the frame really is dead and
   the H1 proof has a hole (the chain walk itself may
   also be broken by a frameless/corrupt link -- the
   skip line alone cannot tell which; the next step is
   a diagnostic logging the chain itself).
3. `[LONGJMP] fallback declined ... (slots=1 live=1)`
   again with no trust line at all -- pass 2 never
   found a live candidate (structural=0, i.e. the slot
   copy is not a luaD_pcall arming after all).
4. A host crash (SIGSEGV) in the render thread right
   after a trust-take line -- the slot was stale after
   all and the longjmp resumed a dead frame. That
   refutes the H1 proof; report the crash pc, not the
   halt.

## Round 57: pass 2 declines on its first exercise -- structural=1 chain=0 (16:13 log, build 56, 615 lines, NO crash)

### What the 16:13 log proved: round 55 FINALLY exercised, the chain walk is the new blocker

- Log `moh-android-log-20261210-161329_0_pajg.zip`, generated
  2026-12-10 16:13:29 -03. Current session (no crash marker,
  current or previous): started 16:07:46, game start tapped
  16:08:18, ran ~341 s (~5.7 min, as asked). 615 lines, NO
  crash, NO SIGSEGV/SIGABRT. Build 56 PROVEN by the log
  itself: the `[LONGJMP] trust skip` line exists only in
  build 56 (pass 2 is new in 56), and the `[NEG1] write`
  line only in 55+ -- no build-identity doubt this time.
- Trajectory (old repairs re-proven on the way): rehash
  repair zeroed 20 bucket slots (1, 2, 3, 6, 8, 9, 11, 14,
  15, 17, 19, 20, 21, 22, 23, 24, 25, 27, 29, 30) +
  cursor memory cut (`rehash cursor 0x00F8007E self-loop
  (garbage) -- memory cut, retrying each beat (new bucket
  27)`); 26DDE0 call #1 entry=0x00F7F3F0 exit=0x00F7F3F4
  espFix=+0 depth=0. Game icall: 14054 (t=+76 s) -> 14398
  (t=+80 s) -> 15070 (t=+142.9 s) -> 15093 (t=+145-151 s,
  frozen). `game_frames=3`, `render_frames=1258`,
  `game_vb=0`. Stack in this session: 0x00780000..0x00F80000
  (8 MB), image 0x00011000..0x00541490.
- **Round 55 FINALLY EXERCISED and PROVEN:**
  `[NEG1] guest -1 read emulated as 0 (2 total)` and
  `[NEG1] guest -1 write skipped as no-op (1 total)` at
  ~t=+78-80 s, icall 14054 -> 14398 -- the rehash re-link
  store that crashed build 54 at icall 14109 is now a
  no-op and the game sails past it. The store emulation
  works. (Round 55 waited two sessions for a -1 store
  fault; heap corruption is run-dependent.)
- Zero `[TYPENAME]` lines: the typename-table load did
  not fault again (the CONCAT value's tag was valid).
  Round 52 still untested, not refuted.
- The game reached `luaD_throw` again at icall 15093
  (frozen t=+145-151 s): the [26E380] lines intern
  `"attempt to "`, `"concatenate"`, `" a "` (the Lua error
  fragments), then `"lookup str unreadable (len 0)"`, then
  at ~t=+152 s:
  `[LONGJMP] fallback skip: slot buf 0x00F7F464 disagrees
  with setjmp-time copy (d_esp=-13719244 d_ebp=-13722941
  d_ebx=+16275872 d_edi=-3 d_esi=+0) (bad buf 0x206E6924)`
  `[LONGJMP] trust skip: slot buf 0x00F7F464 disagrees
  with setjmp-time copy (structural=1 chain=0) (bad buf
  0x206E6924)`
  `[LONGJMP] fallback declined: no live slot agreed with
  setjmp-time copy (bad buf 0x206E6924) (slots=1 live=1)`
  `[LONGJMP] refusing garbage buf 0x206E6924 value=1
  (readable=0 esp=0x00000000 eip=0x00000000) -- skipping
  guest longjmp`
  `[KERNEL] *** KeBugCheck: code=0x00000000 ***`
  `[KERNEL] KeBugCheck halt: parking guest thread`.
  Same slot, same deltas, same bad buf as rounds 53/54/56
  -- the FOURTH decline. After the halt the game thread
  is parked (icall frozen at 15093 for the game; the
  heartbeat's icall_count keeps rising from other threads
  only: 18343 at t=+153 s -> 312881 at t=+341 s).

### Diagnosis: the chain walk failed, but the chain is not independent evidence

- structural=1 means cand+68 == slot.ebp: buf 0x00F7F464,
  slot.ebp 0x00F7F4A8 -- the slot copy IS a luaD_pcall
  arming (buf = ebp-68, recomp_0016.c:23017).
- The chain walk (`recomp_lj_frame_live`) starts at g_ebp
  and follows MEM32(ebp) links, requiring strictly
  increasing links inside [0x00780000, 0x00F80000). It
  returned 0. The walk reads the saved-ebp links between
  the throwing frame and the pcall frame -- the same stack
  region the corruption already overwrote.
- Decoded from the deltas (verified in python): buf
  MEM32(+0x00) = 0x00268F6B, MEM32(+0x10) = 0x00269D80
  (code addresses), and the ebx word decodes to heap ptr
  0x00F859A0. The buf now holds a slice of stack data
  (return addresses + pointers): a stack slice was copied
  over the jmp_buf, and the same copy plausibly broke a
  chain link. A codegen contribution is also possible:
  luaD_throw (sub_0026A530) is `fpo_leaf` -- it never
  publishes g_ebp -- so the walk starts at the nearest
  framed ancestor's ebp, and any frameless/clobbering
  frame on the path breaks the strictly-increasing
  assumption (only 31 of 1000 functions in recomp_0016.c
  are standard_frame; luaG_typeerror and luaO_pushfstring
  are both fpo_leaf).
- A broken chain therefore cannot overturn the round-56
  elimination proof (slots=1: the slot IS the live
  pcall's). The chain was belt-and-braces; it failed
  spuriously on first exercise because it walks the
  corrupt region. This is exactly the outcome the
  round-56 doc anticipated ("the chain walk itself may
  also be broken ... the skip line alone cannot tell
  which; the next step is a diagnostic logging the chain
  itself").
- THE FIX (this round): pass 2 now trusts on structural
  AND (chain OR frame-return-address). The return-address
  proof reads ONE cell, [slot.ebp+4] -- the return
  address the caller pushed -- and checks it against the
  five known luaD_pcall return sites (0x00268AD5,
  0x00268B46, 0x0026AFB2, 0x0026B096, 0x0026B121; every
  direct RECOMP_ABI_CALL site in the game, zero icall
  sites, enumerated from the generated code). It is the
  load-bearing check for the take-over: once longjmp
  lands, the setjmp-return path pops ebp and rets to
  [ebp+4], while the other frame cells ([ebp+8] L,
  [ebp-72] saved errorJmp, [ebp-4] status) can only
  misdirect the error handling, never wild-jump. The walk
  is kept as a logged diagnostic (its trace rides on the
  trust-skip line: walk_n, walk_stop, first 4 links) so
  the next log still shows exactly where the chain
  breaks. Same switch, `RECOMP_LONGJMP_TRUST_SLOT`
  (default 1); `=0` restores round-53 behavior exactly.
- The take-over itself is unchanged: status written to
  slot_buf+0x40 from g_edx (default LUA_ERRRUN 2),
  regs restored from the slot copy (never from the
  buffer), `s_jmp_used = i + 1` trim, native longjmp.

### Verification

- Local NDK syntax-only compile of
  `xbox_memory_layout.c` (aarch64-linux-android26-clang,
  same include paths as the CI build) exits 0 with
  ZERO errors; 9 warnings, all pre-existing (format `%lu`
  vs DWORD, `/*` in a comment at kernel.h:501), none from
  the new code.
- Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] garbage buf 0x206E6924 -- live pcall slot
   buf 0x00F7F464 buffer disagrees (d_esp=-13719244
   ...) -- trusting slot copy (status=2 chain=0 retok=1)`
   -- the return-address proof fired; then icall
   advancing past 15120 as luaD_pcall returns the error
   and the game continues. That is the fix working; the
   next freeze/error after it is a new round.
2. `... trusting slot copy (status=2 chain=1 retok=...)`
   -- the chain worked this time; same outcome,
   different proof.
3. `[LONGJMP] trust skip: slot buf 0x00F7F464 ...
   (structural=1 chain=0 retok=0 retaddr=0x........
   walk_n=N walk_stop=S walk=0x........,...)` -- BOTH
   proofs failed. Read retaddr: if it is not one of the
   five sites, [ebp+4] is corrupt too and the frame's
   stack area is wider-corrupt than the buf. Read the
   walk trace: walk_stop=1 means g_ebp/target out of
   range (walk never started), =2 a non-increasing link
   at step walk_n, =3 a link out of range, =4 the
   64-step limit. That trace is the next round's
   evidence.
4. `[LONGJMP] fallback declined ... (slots=1 live=1)`
   again with no trust line at all -- pass 2 never found
   a live candidate (structural=0, i.e. the slot copy is
   not a luaD_pcall arming after all).
5. A host crash (SIGSEGV) in the render thread right
   after a trust-take line -- the slot was stale after
   all and the longjmp resumed a dead frame. That
   refutes the round-56 elimination proof; report the
   crash pc, not the halt.

## Round 58: both guest-memory proofs fail -- trust the sole slot on the elimination proof (22:12 log, build 57, 2724 lines, NO crash)

### What the 22:12 log proved: build 57 exercised, 5th refusal

- Log `moh-android-log-20261211-221235_4_u115.zip`, generated
  2026-12-11 22:12:35 -03. Session started 21:31:40, game
  start tapped 21:32:11; the log runs to heartbeat
  t=+2452 s (~41 min, mostly post-halt other-thread spin).
  2724 lines, NO crash marker, NO SIGSEGV/SIGABRT. Build 57
  PROVEN by the log itself: the `retok=`/`retaddr=` fields
  on the trust-skip line exist only in build 57.
- Trajectory: icall 2821 -> 14039 -> 14125 -> 14510 ->
  14676 -> 15140 -> **15148 frozen** (game thread, before
  the throw); `game_frames=3`, `render_frames=1198`,
  `game_vb=0`. Rehash repair zeroed 20 bucket slots +
  cursor memory cut on 0x00F8007E; 26DDE0 call #1
  espFix=+0. `[NEG1] guest -1 read emulated as 0` fired
  twice (2 total); no -1 write fault this session. Zero
  `[TYPENAME]` lines: round 52 still untested.
- The game reached `luaD_throw` again ("attempt to ",
  "concatenate", " a ", "lookup str unreadable (len 0)"),
  then:
  `[LONGJMP] fallback skip: slot buf 0x00F7F464 disagrees
  with setjmp-time copy (d_esp=-13719244 d_ebp=-13722941
  d_ebx=+16275872 d_edi=-3 d_esi=+0) (bad buf 0x206E6924)`
  `[LONGJMP] trust skip: slot buf 0x00F7F464 disagrees
  with setjmp-time copy (structural=1 chain=0 retok=0
  retaddr=0x00F859A0 walk_n=1 walk_stop=2
  walk=0x00F7F19C,0x00000000,...) (bad buf 0x206E6924)`
  `[LONGJMP] fallback declined: ... (slots=1 live=1)`,
  refusal, KeBugCheck code 0 + halt. Same slot, same
  deltas, same bad buf as rounds 53/54/56/57 -- the FIFTH
  refusal. After the halt icall climbs only from other
  threads (18401 at t=+158 s -> 3690473 at t=+2452 s).

### Diagnosis: no guest-memory check can prove this frame

- Both pass-2 proofs read guest stack cells in the region
  the corruption overwrote: the saved-ebp chain (broken at
  step 1, walk_stop=2 non-increasing link) and [ebp+4]
  (now 0x00F859A0, the same heap pointer decoded from the
  buf deltas in rounds 56/57). A stack slice was copied
  over buf AND frame; any check reading that region fails
  by construction.
- Correction to round 57: [ebp+4] is NOT load-bearing in
  the recompiled code. sub_0026A570's generated epilogue is
  `esp = ebp; POP32(esp, ebp); esp += 4; return` -- a
  native C return to the real caller; [ebp+4] is never
  read as a code address. The cells the epilogue does read
  are [ebp+8] (L), [ebp-72] (saved errorJmp), [ebp-4]
  (status, written by the take-over), the esi pop cell
  [ebp-0x4C] and [ebp] (saved caller ebp).
- What remains is the round-56 elimination proof, which
  reads no guest memory: throw inside a luaD_pcall, slot
  armed unconditionally on every luaD_pcall entry, no
  removal path ran, list holds exactly ONE entry -- that
  entry IS the live pcall's slot.

### The fix (this round)

- Pass 2 trusts on structural AND (chain OR retok OR
  sole-slot `s_jmp_used == 1`). With more than one slot,
  chain/retaddr are still required, so a stale entry among
  many is never trusted on elimination alone. `sole=` is
  logged on both trust lines. Same switch
  `RECOMP_LONGJMP_TRUST_SLOT` (default 1); `=0` restores
  round-53 behavior exactly.
- Take-over repairs: g_esp restored to the slot's
  setjmp-time esp (not esp-4 -- the generated setjmp site
  captures the slot before pushing the return address, so
  esp-4 left the epilogue's `esp += 8; POP32(esp, esi)`
  reading the pushed 0 argument instead of the saved esi),
  and the esi pop cell [ebp-0x4C] is rewritten from the
  slot copy before the longjmp.
- The trusting line now logs the frame cells the epilogue
  consumes: `frame=[ebp-72]=... [ebp]=... [ebp+4]=...
  [ebp+8]=...`, so the next log shows exactly what it
  read (notably whether [ebp+8] L and [ebp] survived).

### Verification

- Local NDK syntax-only compile of xbox_memory_layout.c
  (aarch64-linux-android26-clang): exit 0, ZERO errors,
  9 warnings all pre-existing, none from the new code.
  Verification of the fix itself is the device log.

### What the next log should show

1. `[LONGJMP] garbage buf 0x206E6924 -- live pcall slot
   buf 0x00F7F464 buffer disagrees (...) -- trusting slot
   copy (status=2 chain=0 retok=0 sole=1 frame=...)` and
   then the game thread advancing past the throw (icall
   beyond 15148 with game progress, not other-thread
   spin). That is the fix working; the next freeze/error
   is a new round.
2. Trusting line followed immediately by a host crash or
   wild icall -- read the frame= cells: [ebp+8] garbage
   means the epilogue wrote the saved errorJmp through a
   corrupt L; [ebp] garbage means the caller resumed with
   a corrupt ebp. Either names the next repair.
3. Trust skip again -- only possible if slots>1 or
   structural=0; the line now carries sole= to say which.

## Round 59: first 0.19.0 device log -- same corruption family, rehash cut declined on the new heap layout (12:28 log, clean install, 482 lines, NO crash)

Regenerated game code (xboxrecomp 0.19.0) + merged 0.19
runtime, CI run 48988727867. Start tapped 12:17:44 after
a clean install (game directory re-copied 12:13:16); log
generated 12:28:25. No crash marker, no SIGSEGV/SIGABRT,
no [NEG1]/[LONGJMP]/[TYPENAME]/KeBugCheck -- the game
never got that far.

Trajectory: icall 2799 -> 13868 (game_frames 0 -> 3) ->
13879 -> 13933 -> 13973 -> 14008, frozen from t=+330 s
(~46 s after start) to the last heartbeat t=+916 s
(~586 s frozen). game_frames=3, game_vb=0, no D3D/NV2A
sync line. Files opened as before (eaglrm.o, game.xml,
version.xml, game.cfg, START.XSH x2).

The corruption family is unchanged: heap repair fired
(22 fixes across 11 bins), 26E380 chain-cycle cuts fired
("__gc", "end", "or"), rehash bucket slots 1-6 zeroed
(was 0x00F9007E / 0x00F90011 / 0x00100100 / 0x00F90308 /
0x00F9006C). So the codegen hypothesis is NOT confirmed
by this log: whatever writes the bogus below/at-heap
nodes is still writing them under 0.19.0 codegen. (One
log, and the freeze below stopped the session earlier
than the 0.16 builds reached, so this does not refute a
partial codegen contribution either.)

Why it stopped earlier than build 57 (icall 14008 vs
15148): the heap moved. Under the 0.19 runtime layout
the CRT heap base is 0x00F90000 (blocked_cs 0x00F90610),
so the recurring bogus node 0x..007E now sits at
heap+0x7E -- inside the header region -- instead of
below the heap (0x00F8007E vs base 0x00F81000). The
round-30 rehash memory cut required (!hdr && garb); hdr
is now true, so it declined, the register-cut fallback
declined on MEM32(8) != 0 and latched, and the rehash
self-loop (sampled caller sub_0026E2E0) spun forever:
`[26E380] rehash cursor 0x00F9007E cut DECLINED`.

Fix: a misaligned self-looping rehash cursor gets the
memory cut even inside the header region -- it cannot be
a real string node, and the guest loop itself stomps
MEM32(cursor) every iteration -- provided the 4-byte
write cannot reach the bin heads / lock slot at
[heap+0x180, heap+0x584). If it would, retry the
register cut every frozen beat instead of declining
once. Same switch RECOMP_26E380_REPAIR (default 1).

Next log should show `[26E380] rehash cursor 0x00F9007E
self-loop (garbage, heap-header) -- memory cut` and the
game advancing past icall 14008; whether it then reaches
the luaD_throw point (15148) and what the round-58
sole-slot trust does there is the real codegen verdict.

## Round 60: round-59 cut proven, new freeze in luaV_concat copying a garbage-length string (14:34 log, 417 lines, NO crash)

Build 59 (head c6e3347, CI run 48994878998). Log
generated 14:34:01; session to heartbeat t=+336 s,
game_frames=3, render_frames=436, no D3D/NV2A sync line,
no [LONGJMP]/KeBugCheck.

The round-59 fix worked: `[26E380] rehash cursor
0x00F9007E self-loop (garbage, heap-header) -- memory cut,
retrying each beat (new bucket 27)` fired, and icall
passed the old freeze: 2817 -> 13944 (game_frames 0 -> 3)
-> 14011 -> 14065 -> 14117, frozen at 14117 from t=+103 s
to t=+336 s. The luaD_throw point (~15148) was not
reached; the round-58 sole-slot trust remains unexercised.

New freeze: the sampler puts the render thread in
luaV_concat (sub_0026C660) string-copy loop
(recomp_0016.c:32216-32218) called from luaO_pushvfstring
(sub_0026DDE0+0x2BCC), edx (dest) walking 0x00F94854 ->
0x0195CDF4, eax holding copied data. One operand's TString
length is garbage-huge; the copy sweeps unmapped guest
space dword by dword, proven by the fault recoveries:
[NEG1] writes skipped x5, reads emulated x2, typename
emulation x102,400 (its gate also matches a plain dword
load through 0x34B1A0+tag*4). Heap auditor: all 128 bins
corrupt, lock slot cycling garbage while icall frozen --
the copy trashes guest memory. No 26DDE0 depth marks: one
concat call grinding, not recursion. Heap repair (22
fixes/11 bins) and 26E380 cuts ("__gc", "end", "or") fired
as before; rehash buckets 1-6 zeroed.

Fix: GOT entry guard on sub_0026C660
(RECOMP_26C660_GUARD, default 1). Validates total
[2,256], last [0,1024], operand tags <= 8, string lengths
<= 1 MiB each / 4 MiB summed, before the copy starts. On
violation it skips the concat and leaves an empty-string
TValue (tag 4 -> zeroed TString at scratch 0x1300) in the
result slot, so the error path reaches luaD_throw with an
empty message instead of copying garbage forever.

Next log should show `[26C660] concat guard: ... skipping
concat, empty string result`, icall past 14117, and --
if the throw is reached -- the round-58 sole-slot trust
line. That is the next verdict point.

## Round 61 -- garbage block in the game-heap free-list insert

Build 60 log (15:19:45, 388 lines, no crash): the round-60
concat guard did not need to trip -- its one entry logged
`total=6 last=8 sumLen=36 (ok)` -- and icall passed the old
freeze (14117 -> 14456 -> 14630). The 1D2AA0 null-head cut
fired on object 0x83978600. Then the game froze at icall
14630 from t=+132 s to the last heartbeat t=+365 s,
game_frames=3, no [LONGJMP]/KeBugCheck/D3D sync; luaD_throw
still not reached, round-58 sole-slot trust still untested.

New freeze: sampler inside sub_001B9FC5's address-ordered
insert walk, caller sub_001BA030+0x19B8 (game free()),
registers frozen eax=0xC1C89B24 ecx=0x756C6188
edx=0xFFFFFFFF. The round-31 heartbeat repair declined:
`[1B9FC5] bin 0 head unreadable (block 0x756C6188, mid
0xC1C89B24) -- no trace`. The block being inserted is
itself garbage (0x756C6188 = ASCII "halu"); 1B9FC5 has no
null test, so the walk follows +0x10/+0x14 links through
mapped garbage forever, and the repair -- which keys off
the block -- cannot even name the bin.

Fix: GOT entry guard on sub_001B9FC5 (RECOMP_1B9FC5_GUARD,
default 1). At entry eax=head, ecx=block. Validates: head
is one of the 64 bin heads in the table at 0x5247F8; block
lies in the game-heap arena [0x80000000, 0x84000000) (the
64 MiB physical alias where every observed block lives);
sentinel first/last (head+0x20/head+0x24) are each the
sentinel (head+0x10) or an arena address. On violation it
skips the insert and returns esp+4 -- the block leaks, and
free() still runs its callback check and unlock, so no
lock leaks. Cycles in a sane list stay with the proven
round-31/32/36 heartbeat repair (RECOMP_1B9FC5_REPAIR).

Next log should show `[1B9FC5] insert guard: ... skipping
insert, block leaked`, icall past 14630, and -- if the
throw is reached -- the round-58 sole-slot trust line.

## Round 62 -- entry guard for the string-table lookup (sub_0026E380)

Build 61 log (16:21:41-16:27:23, 420 lines, no crash): the
round-61 insert guard fired 5x (garbage blocks 0x18461127,
0x00000018, 0x756C6188 skipped), the round-60 concat guard
fired 2x (last=-227298346/-227298343), and the round-58
sole-slot trust fired for the first time (`trusting slot copy
(status=5 chain=0 retok=0 sole=1 ...)`): the game resumed
after luaD_throw, icall reached 14941, game_frames=3,
render_frames=449, no D3D/NV2A sync, no KeBugCheck. Then it
froze inside sub_0026E380 (caller sub_0026DDE0+0xC20) looking
up "attempt to " (len 11), eax=0x00F9007E ecx=2 (bucket)
edx=0x5183C1C2 (hash), t=+82 s to the last heartbeat
t=+334 s. The heartbeat chain repair fired once (~t=+88 s):
1-node self-loop at 0x00F9007E, bucket-2 slot 0x00F94D08
zeroed (table 0x00F94770 base 0x00F94D00 count 64), register
cursor cut -- and never freed the walk.

Why the cut lost: by code the gate stays open every frozen
beat (sampleFunc stays sub_0026DDE0, frozenSamples only
grows -- the [DEADLOCK?] count climbs 6..240 s) and
`*g_hb_eax = 0` repeats every beat, so this is not a latch
or gate failure. The cut is a race: the generated walk
(recomp_0016.c loc_0026E3E5) is `eax = MEM32(eax); cmp
eax,0; jne` with eax = g_eax (TLS), so the heartbeat's 0
only wins if it lands between the advance store and the
compare's reload; any other write is overwritten by the
next advance store (MEM32(0x00F9007E) == 0x00F9007E). It won
within one beat in the three earlier episodes of the same
log ("__gc", "end", "or") and lost ~125 beats in a row
here -- the window is a few instructions of an iteration
dominated by __emutls_get_address calls (most samples land
there). The register cut cannot be the mechanism of record
for a header/garbage back edge.

Fix: GOT entry guard on sub_0026E380 (RECOMP_26E380_GUARD,
default 1), validating the target bucket's chain before the
walk loads the head -- deterministic, no race, every caller
covered. Args at entry (esp = E): L=[E+4], str=[E+8],
len=[E+0xC]; table=MEM32(L+0x10), base=MEM32(table),
count=MEM32(table+8), head=MEM32(base + ((count-1) &
hash)*4). The hash is replicated exactly from the generated
code (step=(len>>5)+1; for i=len; i>=step; i-=step: hash ^=
str[i-1] + (hash<<5) + (hash>>2), seeded with len) --
verified against the log's edx values: "end"=0x3246B,
"or"=0x162B, "__gc"=0x71CC66, "attempt to "=0x5183C1C2.
The chain is traced with a 128-node visited set; a cycle, a
misaligned node (a TString from the allocator is at least
4-aligned; 0x00F9007E is not), an unreadable link, or a
chain over 128 nodes zeroes the slot (re-read first, never
blind) and the real lookup inserts a fresh entry. Orphaned
entries stay valid memory; nothing in the heap header is
written. Frame validation failure (unreadable args/table,
non-power-of-two count, len > 64 KiB) passes through
untouched. The heartbeat repair stays as backstop.

Next log should show `[26E380] entry hook call #1 ...` and,
at the first corrupt bucket, `[26E380] entry guard: bucket
N slot ... -- chain cycle/misaligned node, slot zeroed
(lookup will insert)`, with icall past 14941 and no freeze
in the lookup.

## Round 63 -- entry guard for the string-table grow/rehash (sub_0026E240)

16:48 log (build 62, 405 lines, NO crash): the round-62 lookup
entry guard fired 8x -- bucket 6 chain cycle (head 0x00F90308),
then the misaligned 0x00F9007E head in buckets 23/20/11/24/17
-- so the guard is proven. But this session stalled EARLIER
than the last one, inside the rehash itself: icall frozen at
14016 from t~+35 s to the last heartbeat at +408 s,
game_frames=3, render_frames=412, no [LONGJMP]/[NEG1]/
[TYPENAME]/KeBugCheck and no D3D/NV2A sync -- luaD_throw was
not reached this time. The sampler sits in sub_0026E240
(caller sub_0026E2E0, the insert) with eax alternating
0x00F9006C <-> 0x00F90308: a 2-cycle between two heap-HEADER
addresses (bucket 6's head was 0x00F9006C, bucket 23's was
0x00F90308). The heartbeat rehash repair zeroed 8 old bucket
slots (1,2,3,4,6,7,11,23) but its cursor cut DECLINED and
latched (`rehash cursor 0x00F9006C cut DECLINED (MEM32(8) !=
0)`): both cursor values are 4-aligned and >= the heap base,
so `garb` is false and neither memory-cut branch applies
(round 59 only widened it to misaligned self-loops), and the
register-cut fallback still requires MEM32(8)==0. The inner
loop (loc_0026E290: next=MEM32(eax); MEM32(eax)=newHead;
MEM32(newBucket)=eax; eax=next) walks the 2-cycle forever --
next is never 0.

Fix: GOT entry guard on sub_0026E240 (luaS_resize,
RECOMP_26E240_GUARD, default 1), the same deterministic
pattern as rounds 60-62 -- validate every old bucket chain
at grow entry, before the rehash walks it. Args at entry
(esp = E): L=[E+4], newCount=[E+8]; table=MEM32(L+0x10),
oldBase=MEM32(table), oldCount=MEM32(table+8). Each chain is
traced with a 128-node visited set; a cycle, a misaligned
node, a heap-header node (when the heap base resolves from
the blocked CS), an unreadable link, or a chain over 128
nodes zeroes the slot (re-read first, never blind) and the
rehash skips that bucket -- the old array is discarded after
the grow, so zeroing an old slot orphans only entries a later
lookup re-interns. Frame validation failure (unreadable
args/table, non-power-of-two counts) passes through
untouched. The heartbeat rehash repair stays as backstop.
JUMP_SLOT for sub_0026E240 confirmed in the local .so (3 PLT
call sites). Syntax-only NDK check passes (2 pre-existing
warnings).

Next log should show `[26E240] entry hook call #1 ...` and,
at the first corrupt old bucket, `[26E240] entry guard:
bucket N slot ... -- chain cycle/heap-header node, slot
zeroed (rehash will skip)`, with the rehash completing and
icall past 14016 (and past 14941 if the session repeats the
round-61 trajectory through luaD_throw).

## Round 64 -- pcall frame repair after the sole-slot trust + luaD_throw/abort diagnostic hooks

17:19 log (build 63, 684 lines, NO crash): the round-63 rehash
guard completed the grow (8 slots zeroed, oldCount=32
newCount=64), the lookup guard fired 8x, the insert guard 5x,
the concat guard 2x, the 1D2AA0 cut 1x, icall passed the
14941 record, and the round-58 sole-slot trust resumed the
pcall after luaD_throw (slot buf 0x00F7F3DC, bad buf
0x206E6924, status=5 sole=1). One more error message then
formatted cleanly ([26C660] call #4 ok total=6 sumLen=36,
[26DDE0] call #4) -- and the main thread parked in
KeBugCheck(0) (tid=1003, caller guest 0x002BE455, ord 95,
stack_ret 0x002BE474, game_frames=3, render_frames=2257
frozen; the icall growth after the halt is worker storm, not
progress).

The fatal chain is proven from generated code.
sub_0026A530 (luaD_throw) with L->errorJmp == NULL -- or a
refused longjmp -- falls to loc_0026A550 (the panic callback
through global_State+0x28) and calls sub_002BE46B, which
calls sub_002BE3A7 (doexit) with (0,0); doexit with
[ebp+0xC] == 0 indirect-calls MEM32(0x2FE798) with esi=0,
return address 0x002BE455 -- kernel ordinal 95, KeBugCheck(0),
exactly the heartbeat caller, and stack_ret 0x002BE474 is the
return into sub_002BE46B. No second [LONGJMP] line precedes
the halt, so a second throw never reached
recomp_guest_longjmp: on that path errorJmp was NULL (panic
branch), or sub_002BE46B was reached from one of its three
non-Lua callers (0x00013B46, 0x0023F5F0, 0x002450E8).

What the trust line proves about the resumed frame:
frame=[ebp-72]=0x00F94700 [ebp]=0x00F94700
[ebp+4]=0x00F94700 [ebp+8]=0xFFFFD8EF. The luaD_pcall
epilogue (loc_0026A5BB) reads [ebp+8] as L, so the
L->errorJmp restore wrote the saved errorJmp to
0xFFFFD8EF+0x50 (unmapped, dropped), and POP ebp loaded
0x00F94700. The round-58 take-over repaired the registers
and the esi pop cell, but not the frame cells the epilogue
consumes.

Fix, two parts. (1) Frame repair in xbox_memory_layout.c
(RECOMP_LONGJMP_FRAME_REPAIR, default 1): recomp_setjmp_slot
snapshots the pcall frame cells ([ebp-72] saved errorJmp,
[ebp], [ebp+4], [ebp+8] L, [ebp+0xC], [ebp+0x10]) into the
host-TLS slot at arming time, only when the buf is
structurally a luaD_pcall buf (buf + 68 == g_ebp); the
fallback take-over rewrites any differing cell from that
snapshot before jumping and logs `[LONGJMP] frame repair:
N pcall frame cell(s) restored from arming snapshot (L
0x...->0x... savedErrorJmp 0x...->0x... ret 0x...->0x...)`.
(2) Diagnostic GOT entry hooks in native_entry.cpp
(RECOMP_26A530_HOOK, default 1): every sub_0026A530
(luaD_throw) entry logs L, L->errorJmp, status and the guest
return address (flagging the NULL-errorJmp panic path), and
every sub_002BE46B entry logs its guest return address
(0x0026A561 = luaD_throw panic; anything else names the
abort caller). Diagnostic only, guest state untouched.
JUMP_SLOTs for sub_0026A530 and sub_002BE46B confirmed in
the local build19 .so. Syntax-only NDK checks pass for both
files (only pre-existing warnings).

Next log should show `[26A530] entry hook installed` /
`[2BE46B] entry hook installed`, a `[26A530] luaD_throw
call #N ...` line at the throw, `[LONGJMP] frame repair:
...` at the take-over, and then either progress past the
KeBugCheck halt (icall/game_frames advancing, no
`[KERNEL] *** KeBugCheck` line) or, if it still halts, the
last [26A530]/[2BE46B] lines naming the exact path
(errorJmp=0 panic vs a non-Lua abort caller).

## Round 65: errorJmp already NULL at the first throw

Log 17:38 (build 64, 674 lines, no crash). The round-64
diagnostic hooks named the path exactly. Guards 60-63 all
fired again (lookup 8x, rehash 8 slots zeroed, insert 5x,
concat 2x) and the frame repair fired as designed
(`[LONGJMP] frame repair: 6 pcall frame cell(s) restored
... L 0xFFFFD8EF->0x00F94700 savedErrorJmp
0x00F94700->0x00000000 ret 0x00F94700->0x00268AD5`). But
the main thread still parked in KeBugCheck(0), because
L->errorJmp was already NULL at the FIRST throw:

- `[26A530] luaD_throw call #1 L=0x00F94700
  errorJmp=0x00000000 status=1 ret=0x002706A7 (PANIC PATH)`
  then `[2BE46B] abort/exit call #1 ret=0x0026A561 arg=1`.
  The panic path runs doexit; its atexit chain (1D2AA0
  release, free-list inserts) throws again:
- `[26A530] call #2 L=0x0034B270 errorJmp=0x206E6920
  status=5` -- the round-58 sole-slot trust longjmps out of
  the exit path back into the pcall (frame repair above),
  one error message formats cleanly (concat #4 ok), then:
- `[26A530] call #3 L=0x00F94700 errorJmp=0x00000000
  status=1 (PANIC PATH)`, abort #2, KeBugCheck(0) halt.
  game_frames=3 throughout; the icall storm after the halt
  is workers in CS/wait, not progress.

The savedErrorJmp snapshot is genuinely 0 (no outer pcall),
so the epilogue restore was correct; the defect is earlier:
something in the protected execution zeroes L+0x50 before
the first throw, while the sole pcall slot (buf
0x00F7F3DC) is still armed. Generated sub_0026A570 sets
L->errorJmp = ebp-72 and arms buf = ebp-68, so the live
errorJmp is buf-4.

Fix: the luaD_throw entry hook now repairs a NULL
errorJmp when a live pcall frame for that exact L is still
on the stack. New helper
recomp_longjmp_live_pcall_errorjmp(lua_state, cur_esp) in
xbox_memory_layout.c returns buf_va-4 for the newest slot
that is structurally a luaD_pcall frame (frame_ok,
snapshot L matches) with cur_esp below the pcall ebp --
after a normal pcall return the caller esp is above it, so
a genuinely unprotected throw still panics. The hook
writes L+0x50 before the real luaD_throw runs and logs
`(errorJmp repaired from live pcall slot)`. Gated on
RECOMP_26A530_REPAIR (default 1); =0 restores the
diagnostic-only hook. Windows build untouched (helper is
__ANDROID__-only, hook is Android-only).

Next log should show `[26A530] luaD_throw call #1 ...
(errorJmp repaired from live pcall slot)`, no [2BE46B]
panic line, no KeBugCheck, and the pcall caller handling
status=1 -- icall/game_frames advancing past this point,
or the next stall named by the sampler/guards.

## Round 66: errorJmp repair proven; free-path bin walk spin

Device log 2026-12-12 18:21:48 (464 lines, no crash), build
65. The round-65 repair fired exactly as designed:
`[26A530] luaD_throw call #1 L=0x00F94700 errorJmp=0x00F7F3D8
status=1 ret=0x002706A7 (errorJmp repaired from live pcall
slot)`, the longjmp restored setjmp-time regs, and there is
NO panic/abort line and NO KeBugCheck -- the throw path is
through. Guards 62/63 fired again (lookup 8x, rehash 8 slots
zeroed, grow 32->64 completed).

The main thread then parked in the CRT heap free path:
icall frozen at 14058 from t~+36 s to the last heartbeat
t=+632 s, game_frames=3, render_frames=246, no D3D/NV2A
sync, sampler frameLR in sub_001F25F7 (59 samples, PC in
sub_001F1E0F / TLS helper), heartbeat ecx=0x00F90180 (the
bin-0 head), thread holding the heap CS 0x00F90610. The
auditor names the cause at t=+36.216 s: bin-0 head flink
0x00F900A6 (misaligned; blink 0x00F94CDC, header 0) and +12
more corrupt bins. sub_001F25F7 is the CRT heap free /
free-block insert (args heap=[esp+4], lock slot heap+0x580;
single call site 0x001F3557, JUMP_SLOT confirmed in the
local .so); its address-ordered bin-0 insert walk
(loc_001F285E: esi=MEM32(esi) until esi==ecx=head or the
size fits) follows the corrupt links forever.

The heartbeat heap repair never fired in this freeze: its
gate only accepts the sampler naming the allocator
sub_001F2CC5 or the malloc wrappers sub_002BED7C/2BEDA3,
and this spin is in the free path. The repair that did run
(t~+24 s, 22 fixes across 11 bins) predates this corruption.

Fix: entry guard GOT on sub_001F25F7 (RECOMP_1F25F7_GUARD,
default 1), the rounds 60-63 pattern. At free entry it scans
the 128 bin-head flinks (heap+0x180+8*i, heap from [esp+4],
validated by the lock slot at heap+0x580); a head whose
flink is neither itself nor an aligned readable node above
the heap header triggers the proven bin repairs
(moh_heap_repair_bin0 + moh_heap_repair_all_bins, rounds
23/24) BEFORE the real free walks anything. Clean heads
cost 128 guest reads and no writes. Backstop: the heartbeat
heap-repair gate also accepts the free-path sampler names
sub_001F25F7/sub_001F1E0F (the eax=head rescue keeps its
allocator-only gate -- the free walk's cursor is esi, not
eax). Windows build untouched.

Next log should show `[1F25F7] entry guard: N bad bin
head(s) ... repaired before free walk`, icall past 14058
and game_frames advancing -- or the next stall named by the
sampler/guards.

## Round 67 — garbage luaS_resize frame skipped, not passed

Log build 66 (18:42, 407 lines, no crash): the round-66 free
guard fired and repaired 11 bad bin heads before the free walk
(bin 0 cut 0x00F900A6, 23 fixes across 12 bins) -- proven. But
execution then reached luaS_resize (sub_0026E240) with a garbage
frame: call #3 oldCount=0 newCount=0 and call #4
oldCount=196857 newCount=393714, both logged "frame unreadable,
pass" by the round-63 guard, and the real rehash spun forever on
garbage chains (icall frozen 14053, game_frames=3, sampler in
sub_0026E240, eax cycling ASCII values, heartbeat rehash repair
declined: table unreadable).

The round-63 pass-through on frame-validation failure was the
hole: an implausible frame (unreadable args/table,
non-power-of-two or absurd counts, oldCount without an old
array) cannot be a real grow. Fix: the 26E240 entry guard now
SKIPS such a resize (eax=0, esp+4, the rounds 60/61 skip
pattern) and logs `[26E240] resize guard: implausible frame ...
-- skipping resize`. A plausible grow above the scan caps
(oldCount>4096 or newCount>8192, still power-of-two) passes
through unscanned, heartbeat repair as backstop. Same switch
RECOMP_26E240_GUARD. Windows build untouched.

Next log should show the resize-guard skip line, icall past
14053 and game_frames advancing -- or the next stall named by
the sampler/guards.

## Round 68 — garbage-L luaD_throw repaired from live pcall

Log build 67 (22:30, 563 lines, no crash): the round-67 resize
guard fired as designed -- implausible luaS_resize frames
(L=0x00F94820 table=0x4, then oldCount=2294318329) skipped, no
rehash spin. Guards 62/63 fired again (lookup 8x, rehash 8 slots
zeroed, grow 32->64) and the round-65 errorJmp repair resumed
the pcall at throw #1 (L=0x00F94700). But the error path kept
running on a corrupted frame: luaD_throw call #2 arrived with
garbage L=0x00F94820 and errorJmp NULL, panicked into doexit,
whose atexit chain threw call #3 with L=0x0034B2A8 (a .data
address), panicked again and parked the main thread in
KeBugCheck(0) (game_frames=3, render_frames=548 frozen; the
icall climb to 464651 is worker storm, not progress).

The round-65 repair only matches a live pcall for the exact L,
so a garbage L cannot be repaired. Fix: when errorJmp is NULL
and the exact-L repair finds nothing, the throw hook asks
recomp_longjmp_any_live_pcall (xbox_memory_layout.c) for the
newest live pcall slot regardless of L (same liveness test:
frame_ok, cur_esp below the pcall ebp), rewrites the L argument
on the guest stack to the slot's snapshot L and restores
L->errorJmp = buf-4, logging `(L+errorJmp repaired from live
pcall slot)`. A genuinely unprotected throw (no live pcall)
still panics. Same switch RECOMP_26A530_REPAIR. Windows build
untouched.

Next log should show the L+errorJmp repair line, no panic/abort,
no KeBugCheck, icall/game_frames advancing -- or the next stall
named by the sampler/guards.

## Round 69 — direct-slot longjmp gets the pcall frame repair

Log build 68 (22:54, 263 lines, crash): the round-68 repair
worked -- throw #1 resumed the pcall (errorJmp repaired) and
throw #2 arrived with garbage L=0x00F94820 and was repaired
from the live pcall slot (`L+errorJmp repaired`), no panic, no
KeBugCheck. But the longjmp matched the slot directly, and the
direct path in recomp_guest_longjmp never got the round-64
frame repair or the round-58 esi pop-cell rewrite (both lived
only in the garbage-buf fallback), and its use_slot restore set
g_esp = slot.esp - 4. Generated code proves that is 4 too low:
the setjmp site captures slot.esp = ebp-0x54 (args pushed), the
guest setjmp stores buf+0x10 = slot.esp - 4 (after the pushed
return address), and the intact path resumes at buf+0x10 + 4 =
slot.esp. At slot.esp - 4 the pcall epilogue's `esp += 8; POP
esi` reads [ebp-0x50] instead of the saved-esi cell [ebp-0x4C].
That off-by-4 after throw #1 is what handed the caller
esi = 0x00F94820 -- the garbage L of throw #2 -- and after
throw #2 the same pop plus the corrupt [ebp] cell sent the
caller to a wild host PC (PC/LR = 0xF7FF4000000000, guest
esp = ebp+8 = 0x00F7F428, esi = 0x00F94820, game_frames=3).

Fix (xbox_memory_layout.c, direct slot path): restore
g_esp = slot.esp and rewrite the esi pop cell plus the six
pcall frame cells from the arming snapshot, mirroring the
fallback, logging `[LONGJMP] direct frame repair: N cell(s)`.
Same switch RECOMP_LONGJMP_FRAME_REPAIR (default 1); =0
restores round-68 behavior exactly. Windows build untouched
(same switch-gated pattern as rounds 44/58/64 in this file).

Next log should show the direct frame repair line, the caller
resuming with esi = L = 0x00F94700, no wild PC, and either
game_frames advancing past 3 or the next stall named.
