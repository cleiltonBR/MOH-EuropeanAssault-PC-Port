# Autopilot — pad-script format (Playbook Fase 8)

Two script layers exist. They feed the **same** USB report path
(`usb_gamepad_report` ← `xbox_InputGetState(0)`), but they have different
clocks and formats. Do not mix them up.

## 1. Kotlin autopilot (this patch set — primary, recommended)

File: `Autopilot.kt`, example: `title_to_menu.padscript`.
One action per line:

```
start_s duration_s BUTTON[+BUTTON] [STICK ...]
```

- `start_s`, `duration_s`: seconds (decimals allowed), measured from the
  moment the script is started in the app — not from boot, not from USB
  enumeration. This makes the timeline restartable and readable from Kotlin.
- Buttons: `A B X Y BLACK WHITE LT RT START BACK UP DOWN LEFT RIGHT
  LTHUMB RTHUMB` (face/shoulder buttons are reported at full pressure 255;
  `UP/DOWN/LEFT/RIGHT` are the D-pad).
- Sticks: `LUP LDOWN LLEFT LRIGHT RUP RDOWN RLEFT RRIGHT` (full deflection
  while the step runs). Combine with buttons: `A+LUP`.
- `#` starts a comment; blank lines are ignored.
- Steps overlap freely: overlapping steps merge (buttons OR, analog max,
  larger stick wins).

Example — title → START → menu (see `title_to_menu.padscript`):

```
2.0 0.5 START
4.0 0.3 A
```

Timing rule from the Playbook: a tap shorter than one guest frame is lost.
On a slow title (<<1 fps) holds must be seconds long, not 150 ms. Start
generous, then shorten once the frame time is known. The example uses
0.3–0.5 s holds and 2 s gaps for that reason; adjust after the first run.

## 2. Native pad script (already in xboxrecomp — fallback)

Implemented in `source/xboxrecomp-0.16.0/src/usb/usb_gamepad.c`
(`pad_script_parse/load/apply`). Enabled by env var, read on the first
report the title asks for:

```
RECOMP_PAD_SCRIPT=2000:start,4000:a,6000:down,7000:a:400
RECOMP_PAD_SCRIPT=@/path/to/script.txt   # one entry per line, or comma-separated
RECOMP_PAD_LIVE=/path/to/live.txt        # lines appended while running are
                                          # pressed as soon as they are read
```

- Format is **milliseconds from the first report** (enumeration), default
  hold 150 ms, `:hold_ms` suffix overrides it: `<ms>:<button>[+<button>][:<hold>]`.
- Same button/stick names, lowercase, plus `p2-`…`p4-` pad prefix.
- On Android this needs `setenv("RECOMP_PAD_SCRIPT", …)` before boot
  (native_entry.cpp) and a writable path for `@file`/`RECOMP_PAD_LIVE`
  (e.g. under the app's files dir). It cannot be restarted without rebooting
  the guest, and its clock starts at enumeration — which is why the Kotlin
  reader is the primary autopilot and this one is the fallback / cross-check.
- `RECOMP_PAD_PRESS=0x10` (Start pulsed 250 ms every 2 s) also exists in
  the same file as a bring-up probe; it is not a script and cannot get past
  a menu (A is an analog button).

## 3. What a script run must prove (in order)

1. Script passes the title screen (START edge is seen — log the report).
2. Script reaches the main menu (menu navigation by A / D-pad / stick).
3. Script starts gameplay (single-player / mission select — MOH menu layout
   is still unverified; the example script stops at the menu on purpose).
4. Same route twice gives the same screens (repeatability → fps route).
