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

## Ranked block hypotheses (inside `D3D_BlockOnTime`)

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
- **H3 (demoted) — CRT timer-worker wait** (`sub_001EFF99`): infinite
  `KeWaitForSingleObject` after spawning a worker, but gated by
  `MEM32(0x5282E0) != 0` and xrefs show zero writes to `0x5282E0`
  (BSS → 0 at boot).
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
     — decisive for H1. **Absence + hang = the `_enter` hook bailed on
     the first BlockOnTime** (the log now also prints the exact bail
     reason: device unreadable / device 0 / semaphore unreadable /
     semaphore 0 / unaligned). Presence proves the semaphore target was
     registered, and the stall is downstream (executor/ack thread not
     running the release).
   - The last `[+…] BEGIN …` line with no matching `END` — **that is the
     blocking step** (memory init / APU / OHCI / kernel / bridge /
     dispatcher lookup / entry).
   - `Heartbeat:` lines every 2 s with `esp`/`last_icall`: guest ESP
     ranges pinpoint the spin — `0x002DE000–0x002DE208` ⇒ inside
     BlockOnTime (H1); `0x002E0B30–0x002E0D00` ⇒ DMA_GET poll (H2);
     `0x002D8750` range ⇒ reg-flag poll; `0x001EFxxx` ⇒ timer wait (H3);
     `0x001C2xxx` ⇒ D3D init before BlockOnTime; `0x001F0xxx` ⇒ CRT
     init. If `esp` and `last_icall` change between samples the guest is
     making progress (slow init); if they are frozen for minutes it is
     spinning on one spot — send those two values, they name the loop.
   - A `FATAL NATIVE SIGNAL` line means a fault the MMIO handler declined:
     send the `fault_addr`/`pc`/`guest_x86` block, it names the exact
     access.
3. If the game reaches the title screen, `game_frames` becomes non-zero
   and the heartbeat keeps showing `runtime_stage=6` after `entry()`
   returns (it should not return while the game runs).

## Still open (needs the device log to settle)

- The exact first blocking step inside the guest entry function
  (0x001EF095): entry-path disassembly analysis is in progress
  separately; the heartbeat + step logs above are what will confirm it.
- Whether the DSP handshake completes once the APU model is up (the
  previous session fixed the DSP-alive gate; the APU was never started,
  so that fix was never exercised on device).
- `nativeShutdown()` still takes `g_game_dir_mutex`, which the render
  thread holds while `entry()` runs — destroying the activity mid-boot
  will block the UI thread. Not changed in this fix; needs a shutdown
  redesign, not a boot fix.
