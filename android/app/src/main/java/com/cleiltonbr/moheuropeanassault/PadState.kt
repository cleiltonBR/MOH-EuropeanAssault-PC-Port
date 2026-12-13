package com.cleiltonbr.moheuropeanassault

import kotlin.math.sqrt

/**
 * Shared port-0 pad state. Touch, physical gamepad and autopilot all write
 * into one of these; MainActivity merges them (buttons OR, analog max,
 * stick = whichever whole stick is deflected further — the same merge rules
 * as xbox_input_map) and sends the result through the single JNI call
 * nativeSetPadState. The guest therefore sees one USB/XInput pad no matter
 * which source drove it.
 *
 * Button bits are the Xbox wButtons mask (xinput_xbox.h); analog indices
 * are A=0 B=1 X=2 Y=3 BLACK=4 WHITE=5 LT=6 RT=7; sticks are -32768..32767
 * with Y positive up (Xbox convention; Android MotionEvent Y is down, so
 * callers invert it here).
 */
object PadButtons {
    const val DPAD_UP = 0x0001
    const val DPAD_DOWN = 0x0002
    const val DPAD_LEFT = 0x0004
    const val DPAD_RIGHT = 0x0008
    const val START = 0x0010
    const val BACK = 0x0020
    const val LEFT_THUMB = 0x0040
    const val RIGHT_THUMB = 0x0080
}

object PadAnalog {
    const val A = 0
    const val B = 1
    const val X = 2
    const val Y = 3
    const val BLACK = 4
    const val WHITE = 5
    const val LT = 6
    const val RT = 7
}

data class PadState(
    var buttons: Int = 0,
    var analog: IntArray = IntArray(8),
    var lx: Int = 0, var ly: Int = 0,
    var rx: Int = 0, var ry: Int = 0
) {
    fun clear() {
        buttons = 0
        analog.fill(0)
        lx = 0; ly = 0; rx = 0; ry = 0
    }

    fun isAtRest(): Boolean =
        buttons == 0 && analog.all { it == 0 } && lx == 0 && ly == 0 && rx == 0 && ry == 0

    /** Merge [other] into this state, in place, with the input_map rules. */
    fun mergeFrom(other: PadState) {
        buttons = buttons or other.buttons
        for (i in analog.indices) analog[i] = maxOf(analog[i], other.analog[i])
        if (stickMagSq(other.lx, other.ly) > stickMagSq(lx, ly)) { lx = other.lx; ly = other.ly }
        if (stickMagSq(other.rx, other.ry) > stickMagSq(rx, ry)) { rx = other.rx; ry = other.ry }
    }

    private fun stickMagSq(x: Int, y: Int): Long = x.toLong() * x + y.toLong() * y
}

/** Radial deadzone matching the input_map default (15%): inside it the stick
 * is centred, beyond it the range is stretched so full deflection stays full. */
fun applyStickDeadzone(x: Float, y: Float, deadzone: Float = 0.15f): Pair<Float, Float> {
    val mag = sqrt(x * x + y * y)
    if (mag <= deadzone) return 0f to 0f
    val scale = ((mag - deadzone) / (1f - deadzone)).coerceAtMost(1f) / mag
    return (x * scale) to (y * scale)
}

/** Clamp a -1..1 float axis to the Xbox int16 range. */
fun axisToInt16(v: Float): Int = (v.coerceIn(-1f, 1f) * 32767f).toInt()
