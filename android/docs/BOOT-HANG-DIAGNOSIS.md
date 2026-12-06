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
3. **The old status line hid this.** `nativeStatus()` could not report
   `stage` / `runtime_stage` / `game_frames` while the guest ran, and
   `moh-runtime.log`'s last 48 KiB were almost entirely two full
   `/proc/self/maps` dumps, so the runtime lines naming the blocking step
   were omitted from the shared log.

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
   - The last `[+…] BEGIN …` line with no matching `END` — **that is the
     blocking step** (memory init / APU / OHCI / kernel / bridge /
     dispatcher lookup / entry).
   - `Heartbeat:` lines every 2 s with `esp`/`last_icall`: if `esp` and
     `last_icall` change between samples the guest is making progress
     (slow init); if they are frozen for minutes it is spinning on one
     spot — send those two values, they name the loop.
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
