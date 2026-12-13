/*
 * moh_android_input.h -- Android pad-state injection for the MOH port.
 *
 * One port-0 XBOX_GAMEPAD, written by JNI (touch overlay, physical gamepad,
 * autopilot) and merged into xbox_InputGetState() on the __ANDROID__ branch
 * (see the patch snippet in APPLY.md). The guest keeps reading a pad --
 * through the USB report (usb_gamepad_report) or the kernel XInput ordinals --
 * so no button is ever translated inside game code.
 *
 * Threading: the writer is the Android UI thread (via JNI); the reader is
 * the guest poll (render/guest thread). One mutex, one snapshot copy; a
 * press seen a poll late is indistinguishable from one made a poll later.
 */
#ifndef MOH_ANDROID_INPUT_H
#define MOH_ANDROID_INPUT_H

#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Replace the whole port-0 pad state. buttons is the XBOX_GAMEPAD wButtons
 * mask; analog[8] is A,B,X,Y,Black,White,LT,RT (0..255); sticks are
 * -32768..32767, Y positive up (Xbox convention). */
void moh_android_pad_set(uint16_t buttons, const uint8_t analog[8],
                         int16_t lx, int16_t ly, int16_t rx, int16_t ry);

/* Forget everything (overlay hidden, pad disconnected, script finished). */
void moh_android_pad_clear(void);

/* 1 once any writer has ever set state: the pad is present even at rest,
 * so xbox_InputGetState(0) can answer SUCCESS with an all-zero pad. */
int moh_android_pad_present(void);

/* Merge the injected state into *state, in place (input_map merge rules:
 * buttons OR, analog takes the larger value, a stick takes whichever whole
 * stick is deflected further). Bumps dwPacketNumber when anything was
 * contributed, so a title watching for edges sees the press. */
void moh_android_pad_merge(XBOX_INPUT_STATE *state);

/* Lote E: reads = guest polls of port 0 reaching the merge (any state),
 * delivered = polls that carried a button/analog/stick contribution. */
void moh_android_pad_stats(uint64_t *reads, uint64_t *delivered);

#ifdef __cplusplus
}
#endif

#endif /* MOH_ANDROID_INPUT_H */
