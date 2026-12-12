# Background mode

The game keeps running while the app is in the background, so a long
boot/test (for example the ~12-minute `sub_001C57D0` grind) can finish
without keeping the phone screen on. The service runs only while the
game is running.

## What used to happen

Leaving the app killed the game on purpose, not by crash:
`surfaceDestroyed()` called `nativeStop()`, which set `g_running=false`
and joined the render thread, and the render thread tore down the whole
guest runtime on exit. Rotation did the same (`surfaceChanged()` called
`nativeStop()` + `nativeStart()`).

## What happens now

### Surface detach (native, `native_entry.cpp`)

- `surfaceDestroyed()` calls `nativeSurfaceLost()`, which only queues a
  detach under `g_surface_mutex`. The render thread destroys the EGL
  window surface, unbinds the context and releases the window — but
  keeps looping, and the guest threads keep running.
- While detached the loop skips `Clear`/`Present` (the D3D backend's
  `Present` is already a no-op with no surface). `render_frames` stays
  put while detached; `game_frames`, the heartbeat and the `[57D0]`
  diagnostics keep moving.
- `surfaceCreated()` / `surfaceChanged()` call `nativeStart()`. When the
  render thread is already alive, `nativeStart()` queues a reattach
  instead of spawning a thread: the render thread destroys the old EGL
  surface and creates a new window surface from the new window. This
  also fixes rotation killing the game.
- All EGL calls stay on the render thread; the UI thread only queues
  requests. A detach always wins over a stale pending reattach.
- `nativeStop()` / `nativeShutdown()` (real exit: back button, app
  swiped away, "Parar jogo") still shut the whole runtime down, as
  before. Pending surface requests are dropped in the render-thread
  teardown.

### Foreground service + wake lock (`GameService.kt`)

- Started from the INICIAR JOGO button (`startBackgroundService()`),
  stopped in `onDestroy()` and from the notification action.
- Type `specialUse` with the `PROPERTY_SPECIAL_USE_FGS_SUBTYPE`
  property and the `FOREGROUND_SERVICE_SPECIAL_USE` permission: no
  predefined foreground-service type covers a user-started game that
  must keep running in the background. This is a sideloaded debug
  build (no Play Store submission).
- No `POST_NOTIFICATIONS` permission is needed to launch a foreground
  service; its notification is exempt. If the user denied
  notifications, the notice shows in Task Manager instead of the
  drawer; the service still runs.
- A partial wake lock (`MOH:BackgroundGame`) keeps the CPU on with the
  screen off. It is held only while the service runs and released in
  `onDestroy()`.
- If the service cannot start, it stops itself and logs
  `Background: service failed to start ...` — the game keeps working
  in the foreground only, never a crash.
- The notification ("Jogo rodando em segundo plano") has a "Parar
  jogo" action that stops the game via `MainActivity` (singleTop, so
  the running activity gets the intent in `onNewIntent`, or a fresh
  instance handles it in `onCreate`).
- `START_NOT_STICKY`: if the system kills the service, it is not
  restarted on its own.

## How to test (the 12-minute grind test)

1. Install the APK, import the game folder, tap INICIAR JOGO.
2. Wait for the freeze (heartbeat shows `icall_count` stuck around
   2801, `game_frames=0`).
3. Press Home and use other apps (or turn the screen off). A
   notification "Medal of Honor: European Assault — Jogo rodando em
   segundo plano" must be visible.
4. After ~12–15 minutes, return to the app and share the log (ZIP).

The log should show:

- `Background: service started; game keeps running in background`
- `Renderer: surface detached; guest keeps running in background`
  (once, when the app was backgrounded)
- No `Runtime: shutdown requested` while backgrounded.
- `Renderer: surface reattached; presenting resumed` on return.
- Heartbeats continuing through the background period, and — if the
  grind exits on its own — `icall_count` advancing past 2801,
  `[FILE] D:\data\game.cfg ... 0x00000000`, `game_frames > 0`.

To stop early: tap "Parar jogo" in the notification, or return to
the app and press Back.

## Limitations

- The service runs from game start until the app exits; there is no
  "game finished" signal yet, so it stays up for the whole session.
- On rotation the D3D device keeps its original backbuffer size; the
  new surface size is recorded, but the picture may be stretched
  until the game is restarted. Background reattach (same size) is
  unaffected.
- A native crash kills the process, service included; the log from
  the crashed session is preserved as before.
