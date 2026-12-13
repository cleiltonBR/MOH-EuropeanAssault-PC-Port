package com.cleiltonbr.moheuropeanassault

import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import kotlin.math.abs

/**
 * Physical Android gamepad → the same [PadState] the touch overlay writes.
 * Standard Android APIs only (KeyEvent / MotionEvent, no new dependencies).
 *
 * Mapping is the identity map (Xbox layout → Xbox layout): Android's
 * BUTTON_A/B/X/Y are the same physical positions as the Xbox face buttons;
 * LB/RB are Black/White (as xinput_device.c maps shoulders on the PC);
 * triggers are analog 0..255; sticks use the 15% radial deadzone from
 * PadState.kt and invert Y (Android Y is down, Xbox Y is up).
 *
 * MainActivity calls [isGamepadEvent]/[handleKey]/[handleMotion] from its
 * onKeyDown/onKeyUp/onGenericMotionEvent, and [isGamepadConnected] from an
 * InputManager.InputDeviceListener to hide/show the TouchControls overlay.
 * When a physical pad is connected, touch input is hidden (and ignored by
 * MainActivity's merge: it stops forwarding touch state); when it
 * disconnects, the overlay comes back.
 */
object GamepadInput {

    fun isGamepadEvent(event: MotionEvent): Boolean =
        event.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK ||
            event.source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD

    fun isGamepadKey(event: KeyEvent): Boolean =
        event.source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD ||
            event.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK

    /** True if any connected input device reports itself as a gamepad/joystick. */
    fun isGamepadConnected(): Boolean =
        InputDevice.getDeviceIds().any { id ->
            InputDevice.getDevice(id)?.let { dev ->
                dev.sources and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD ||
                    dev.sources and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK
            } == true
        }

    /** Apply a gamepad key event to [state]. Returns true if it was a pad key. */
    fun handleKey(state: PadState, event: KeyEvent): Boolean {
        if (!isGamepadKey(event)) return false
        val down = event.action == KeyEvent.ACTION_DOWN
        val value = if (down) 255 else 0
        when (event.keyCode) {
            KeyEvent.KEYCODE_BUTTON_A -> state.analog[PadAnalog.A] = value
            KeyEvent.KEYCODE_BUTTON_B -> state.analog[PadAnalog.B] = value
            KeyEvent.KEYCODE_BUTTON_X -> state.analog[PadAnalog.X] = value
            KeyEvent.KEYCODE_BUTTON_Y -> state.analog[PadAnalog.Y] = value
            KeyEvent.KEYCODE_BUTTON_L1 -> state.analog[PadAnalog.WHITE] = value
            KeyEvent.KEYCODE_BUTTON_R1 -> state.analog[PadAnalog.BLACK] = value
            KeyEvent.KEYCODE_BUTTON_L2 -> state.analog[PadAnalog.LT] = value
            KeyEvent.KEYCODE_BUTTON_R2 -> state.analog[PadAnalog.RT] = value
            KeyEvent.KEYCODE_BUTTON_START -> setBit(state, PadButtons.START, down)
            KeyEvent.KEYCODE_BUTTON_SELECT -> setBit(state, PadButtons.BACK, down)
            KeyEvent.KEYCODE_BUTTON_THUMBL -> setBit(state, PadButtons.LEFT_THUMB, down)
            KeyEvent.KEYCODE_BUTTON_THUMBR -> setBit(state, PadButtons.RIGHT_THUMB, down)
            KeyEvent.KEYCODE_DPAD_UP -> setBit(state, PadButtons.DPAD_UP, down)
            KeyEvent.KEYCODE_DPAD_DOWN -> setBit(state, PadButtons.DPAD_DOWN, down)
            KeyEvent.KEYCODE_DPAD_LEFT -> setBit(state, PadButtons.DPAD_LEFT, down)
            KeyEvent.KEYCODE_DPAD_RIGHT -> setBit(state, PadButtons.DPAD_RIGHT, down)
            else -> return false
        }
        return true
    }

    /** Apply a gamepad motion event (sticks + analog triggers) to [state]. */
    fun handleMotion(state: PadState, event: MotionEvent): Boolean {
        if (!isGamepadEvent(event)) return false
        val (lx, ly) = applyStickDeadzone(
            event.getAxisValue(MotionEvent.AXIS_X),
            -event.getAxisValue(MotionEvent.AXIS_Y))
        val (rx, ry) = applyStickDeadzone(
            event.getAxisValue(MotionEvent.AXIS_Z),
            -event.getAxisValue(MotionEvent.AXIS_RZ))
        state.lx = axisToInt16(lx); state.ly = axisToInt16(ly)
        state.rx = axisToInt16(rx); state.ry = axisToInt16(ry)
        // Triggers: 0..1 axes; also accept the L2/R2 buttons above (digital).
        state.analog[PadAnalog.LT] = maxOf(
            state.analog[PadAnalog.LT],
            (event.getAxisValue(MotionEvent.AXIS_LTRIGGER).coerceIn(0f, 1f) * 255f).toInt())
        state.analog[PadAnalog.RT] = maxOf(
            state.analog[PadAnalog.RT],
            (event.getAxisValue(MotionEvent.AXIS_RTRIGGER).coerceIn(0f, 1f) * 255f).toInt())
        return true
    }

    private fun setBit(state: PadState, bit: Int, down: Boolean) {
        state.buttons = if (down) state.buttons or bit else state.buttons and bit.inv()
    }

    @Suppress("unused")
    private fun axisDeadband(v: Float): Float = if (abs(v) < 0.15f) 0f else v
}
