# ADR-0001: Renderer route for the MOH: European Assault Android port

- Status: **Accepted**
- Decided: 2026-12-06, on branch `android-port-playable` (off `origin/android-port` 098e791)
- Context: Playbook Xbox Clássico (Belmante, v1.0), cap. 1, ADR 0007 — the golden rule: count inline push-buffer writers before choosing the renderer.
- Related: `~/workspace/proactivity/playbook-aplicado-moh-android.md`, `~/workspace/proactivity/android-port-checklist.md`

## Decision

**KEEP the D3D8 → GLES API route as the primary Android rendering path, and ENABLE the push-buffer executor on Android exactly as the Windows build already does.**

Do NOT pivot to a Vulkan / SDL GPU push-buffer executor now. The pivot is rejected for this milestone, for evidence-based reasons below — not because the executor is a bad idea in general, but because the count does not demand it and the working Windows build does not use it.

## Evidence

### 1. D3D8 / XDK version: 1.0.5849 — same family as the playbook's LTCG case

From `recompilation/xbe-analysis.json` (XBE header analysis of the MOH `DEFAULT.XBE`, build 2005-05-11):

- `xdk_version: 5849`; libraries `D3D8`, `XAPILIB`, `DSOUND`, `XGRAPHC`, `XBOXKRNL`, all version `1.0.5849`.
- The D3D8 library is statically linked as its own XBE section: `D3D` at VA `0x002D8280`, 80,568 bytes, 195 functions.
- Entry point `0x001EF095`, title id `0x4541005E`, retail, base `0x00010000`.

So MOH **is** a D3D8 1.0.5849 title with a statically linked D3D library — the same version family as Spider-Man / Ghost Recon 2 in the playbook. The version alone does not settle the route; the count does.

### 2. Inline push-buffer writer count: 17 functions (71 call sites)

Method: cross-reference of `recompilation/disasm/xrefs.json` (172,491 xrefs) against `recompilation/disasm/functions.json` (21,138 functions). Script: `android/tools/count_pushbuffer_writers.py` (runs against the extracted private recompilation package; the package itself is never committed).

- Distinct `.text` functions calling **any** function inside the D3D section (`0x002D8280`–`0x002DBD48`): **117** (448 call sites, 104 distinct targets) — 0.6% of the 20,870 `.text` functions.
- Distinct `.text` functions calling `D3D_MakeRequestedSpace` (`sub_002D9DC0`, confirmed by its body: it reads the push-buffer write pointer from `MEM32(0x2E9550)`, compares against the limit in `MEM32(0x2E9554)`, advances the pointer and writes the 2-dword method header from `ecx`/`edx`): **17 functions, 71 call sites**. Top callers span `0x001C1B80`–`0x001D1460` (mostly `0x001Cxxxx`). Those 17 functions also call 49 other D3D-section targets (175 sites) — they are render-state setters that write push-buffer commands inline after reserving space. (An 18th caller of `sub_002D9DC0` exists but is D3D-section internal — `sub_002D9DF0` — not a game function, so it is excluded from the count.)
- Distinct `.text` functions reading the global D3D device pointer (`0x002E9548`) directly: **0**. All 99 xrefs to that address come from D3D-section code itself.
- For comparison, Spider-Man (playbook): 93 total inline writers, 16 calling `D3D_MakeRequestedSpace` directly, 20 reading the global device pointer.

Interpretation: the LTCG inline-write pattern **is present** in MOH, but narrow — 17 functions, not 93 — and no game function touches the device pointer directly. The game's GPU work flows overwhelmingly through D3D-section functions (117 callers) and through the COM device vtable (see §3).

### 3. How the working Windows build actually renders

- The game calls D3D8 through COM vtables (`RECOMP_ICALL` indirect calls). The runtime provides the device (`xbox_Direct3DCreate8` in `d3d8_device.c`), whose vtable points to the runtime's D3D8 → D3D11 implementations (`source/xboxrecomp-0.16.0/src/d3d/d3d8_device.c` etc.). That is the path that renders the playable PC port (161 fps median on the author's RTX 4060).
- **But** the Windows entry point (`source/mygame/src/main.c`, `WinMain`) also forces `RECOMP_PB_EXEC=1` with the comment "D3D's fence waits need the pushbuffer executed (see the sub_002DE0C0_enter hook in recomp_manual.c)". The push-buffer executor (`nv2a_pb_exec.c`, compiled into `xbox_kernel` on all platforms) runs alongside the D3D11 layer: it consumes the push buffer — including the 17 inline writers' commands — for fence/semaphore synchronization (and, with no registered raster backend, falls back to software `raster_triangle()`).
- No backend is ever registered: `nv2a_backend_register()` and `pgraph_d3d11_init()` have zero callers in the tree. The executor's role on Windows is therefore synchronization + fence completion, not pixels; pixels come from the D3D11 API layer.
- The Android bootstrap (`android/app/src/main/cpp/native_entry.cpp`) previously set **only** `RECOMP_EXT_VMA=1`. It did not set `RECOMP_PB_EXEC`, `RECOMP_VBLANK`, `RECOMP_AC97_READY`, `RECOMP_GUEST_LOCK`, or `RECOMP_TITLE_KEVENTS` — all forced by Windows `main.c`, each with a documented failure mode (fence waits sleeping forever, mode-set vblank wait, DirectSound divide-by-zero, loader-thread races, KEVENT spin). Fixed on this branch: `native_entry.cpp` now mirrors those five switches (see commit history).

## Consequences

1. **Primary rendering stays D3D8 → GLES** (`d3d8_gl.c`). The work is completing it, not replacing it. Known gaps from a full read of `d3d8_gl.c` (renderer-agent audit, 2026-12-06): texture modes 15/16 (`DEPENDENT_AR`/`DEPENDENT_GB`) have 0 coverage — `SetTextureStageState` only caches `tss[][]`, the fragment shader is a single-`sampler2D` modulate; self-sample has no handling (`SetRenderTarget`/`GetRenderTarget`/`GetBackBuffer` are no-ops, no FBO, no copy-to-scratch); DXT is not decoded by block — `CreateTexture` assumes 32 bpp (`pitch = w*4`) and `UnlockRect` always does per-texel BGRA→RGBA + `glTexImage2D(GL_RGBA8…)` with no `glCompressedTexImage2D` branch, so DXT1/3/5 would upload as if 32 bpp RGBA; `SetVertexShaderConstant`/`SetPixelShaderConstant` are no-ops; filtering/wrap are hardcoded `GL_LINEAR`/`GL_REPEAT`; stage 0 only.
2. **Enable the executor on Android** (`RECOMP_PB_EXEC=1`, done on this branch) so the 17 inline writers' commands are consumed and D3D fence waits complete — exactly as on Windows. Keep the `sub_002DE0C0_enter` hook (semaphore target + software-method-5 busy-event signal) as the fence path; it is what unblocks the fence wait when the executor runs.
3. **Do not build a Vulkan/SDL-GPU executor backend now.** It would require: a registered GLES (or Vulkan) backend behind `nv2a_backend.h` (today: none registered on any platform), combiner/texture-stage 1–3 plumbing (the backend currently sees stage 0 + diffuse only), vertex-program handling beyond the CPU interpreter (`nv2a_vsh_interp.c`), and a new present/scanout path. That is a multi-month component for an unproven benefit while the count is 18, not 93.
4. **Revisit trigger:** if GLES rendering on device shows missing draws/effects attributable to the 17 inline writers (e.g. specific render-state writes never visible), or if `d3d8_gl.c` cannot express a needed D3D8 feature, re-open this ADR and evaluate the executor-as-renderer pivot with device evidence.

## What remains to validate (regardless of route)

- [ ] CI green on this branch (the `g_xbox_mem_offset` undeclared-identifier fix in `recomp_android_game_hooks.c` is the first step; see commit history).
- [ ] Boot → menu on a physical ARM64 device, with GPU-surface capture (playbook bug B-0017: dump from the GPU surface, not CPU memory).
- [ ] The 18 `D3D_MakeRequestedSpace` callers' commands visibly executed on Android (executor on) — compare with executor off.
- [ ] `d3d8_gl.c` gaps above (§ Consequences 1), in priority order: DXT-by-block decode, texture modes 15/16, self-sample, vertex-shader constants.
- [ ] Audio heard on device; DSP-alive marker check (`0xCCCCCC` at `0xFE85A018`).
- [ ] Touch/gamepad input (currently zero) and Android launcher/settings UI.

## References

- Playbook Xbox Clássico (Belmante, v1.0), cap. 1 (ADR 0007, 93 writers), cap. 11 (renderer, flush PFB).
- `source/xboxrecomp-0.16.0/docs/technical/d3d-translation.md` (COM vtable interception).
- `source/xboxrecomp-0.16.0/docs/technical/d3d8ltcg-device-context.md` (device context: `pb_put` +0x00, write sequence +0x2C, GPU-read pointer +0x30, `D3D_BlockOnTime` fence wait; "replace the fence wait rather than wrapping it").
- `source/xboxrecomp-0.16.0/docs/technical/pushbuffer-executor.md` (`RECOMP_PB_EXEC`, `RECOMP_PB_SCAN`, `RECOMP_PB_WALK=dma`).
- `source/mygame/src/main.c` (`WinMain` forced env vars, incl. `RECOMP_PB_EXEC=1`).
