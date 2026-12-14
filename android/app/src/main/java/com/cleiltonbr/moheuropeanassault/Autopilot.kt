package com.cleiltonbr.moheuropeanassault

import android.os.Handler
import android.os.Looper
import android.os.SystemClock

/**
 * Autopilot — pad-script reader (Playbook Fase 8 / cap. 8).
 *
 * Format (one action per line; see AUTOPILOT.md for the full spec):
 *     start_s duration_s BUTTON[+BUTTON] [stick ...]
 * e.g.  `2.0 0.3 START`, `5.0 0.2 A`, `8.0 1.5 LUP`, `8.0 1.5 A+LUP`.
 * Buttons: A B X Y BLACK WHITE LT RT START BACK UP DOWN LEFT RIGHT
 * LTHUMB RTHUMB; sticks: LUP LDOWN LLEFT LRIGHT RUP RDOWN RLEFT RRIGHT
 * (full deflection while the step runs). Lines starting with `#` and blank
 * lines are ignored.
 *
 * This is the Kotlin-side reader. It feeds the SAME report path as touch:
 * each tick it builds a PadState and hands it to [onState], which
 * MainActivity forwards through nativeSetPadState. Timing is seconds from
 * script start (t=0 when [start] is called), NOT from USB enumeration —
 * that is the deliberate difference from the native RECOMP_PAD_SCRIPT
 * (ms from first report, documented in AUTOPILOT.md), whose timeline
 * cannot be restarted or read back from Kotlin.
 *
 * Use: prove boot → title → START → menu without a human playing, and run
 * a repeatable route for fps measurement. A slow title (<<1 fps) needs
 * long holds: a tap that is shorter than one guest frame is lost.
 */
class Autopilot(
    private val onLog: (String) -> Unit = {},
    private val onState: (PadState) -> Unit
) {

    data class Step(val startS: Double, val durationS: Double, val state: PadState)

    private val handler = Handler(Looper.getMainLooper())
    private var steps: List<Step> = emptyList()
    private var t0Ms: Long = 0L
    private var running = false
    private var lastSig = ""
    private val tick = object : Runnable {
        override fun run() {
            if (!running) return
            val t = (SystemClock.uptimeMillis() - t0Ms) / 1000.0
            val merged = PadState()
            var active = false
            for (s in steps) {
                if (t >= s.startS && t < s.startS + s.durationS) {
                    merged.mergeFrom(s.state); active = true
                }
            }
            // Lote D: log each step edge so the shared log proves the script ran.
            val sig = merged.buttons.toString() + "/" + merged.analog.joinToString(",")
            if (sig != lastSig) {
                lastSig = sig
                onLog("Autopilot: t=" + String.format("%.1f", t) +
                    "s buttons=0x" + merged.buttons.toString(16) +
                    " A=" + merged.analog[PadAnalog.A])
            }
            onState(merged)
            if (active || steps.any { it.startS + it.durationS > t }) {
                handler.postDelayed(this, 50)
            } else {
                running = false
                onState(PadState()) // release everything at the end
            }
        }
    }

    /** Parse script text. Returns the number of steps, or -1 + [errors] filled. */
    fun load(text: String, errors: MutableList<String> = mutableListOf()): Int {
        val parsed = mutableListOf<Step>()
        for ((lineNo, raw) in text.lines().withIndex()) {
            val line = raw.substringBefore("#").trim()
            if (line.isEmpty()) continue
            val parts = line.split(Regex("\\s+"))
            if (parts.size < 3) {
                errors.add("line ${lineNo + 1}: need `start_s duration_s BUTTONS`, got `$raw`")
                continue
            }
            val start = parts[0].toDoubleOrNull()
            val dur = parts[1].toDoubleOrNull()
            if (start == null || dur == null || start < 0 || dur <= 0) {
                errors.add("line ${lineNo + 1}: bad times in `$raw`")
                continue
            }
            val st = PadState()
            var ok = true
            for (token in parts.drop(2)) {
                for (name in token.split("+")) {
                    if (!applyToken(st, name)) {
                        errors.add("line ${lineNo + 1}: unknown button/stick `$name`")
                        ok = false
                    }
                }
            }
            if (ok) parsed.add(Step(start, dur, st))
        }
        steps = parsed.sortedBy { it.startS }
        return parsed.size
    }

    fun start() {
        if (steps.isEmpty() || running) return
        running = true
        t0Ms = SystemClock.uptimeMillis()
        handler.post(tick)
    }

    fun stop() {
        running = false
        handler.removeCallbacks(tick)
        onState(PadState())
    }

    fun isRunning(): Boolean = running

    companion object {
        /** One BUTTON/STICK token → PadState. Full deflection / 255 while held. */
        fun applyToken(st: PadState, name: String): Boolean {
            when (name.uppercase()) {
                "A" -> st.analog[PadAnalog.A] = 255
                "B" -> st.analog[PadAnalog.B] = 255
                "X" -> st.analog[PadAnalog.X] = 255
                "Y" -> st.analog[PadAnalog.Y] = 255
                "BLACK" -> st.analog[PadAnalog.BLACK] = 255
                "WHITE" -> st.analog[PadAnalog.WHITE] = 255
                "LT" -> st.analog[PadAnalog.LT] = 255
                "RT" -> st.analog[PadAnalog.RT] = 255
                "START" -> st.buttons = st.buttons or PadButtons.START
                "BACK" -> st.buttons = st.buttons or PadButtons.BACK
                "UP" -> st.buttons = st.buttons or PadButtons.DPAD_UP
                "DOWN" -> st.buttons = st.buttons or PadButtons.DPAD_DOWN
                "LEFT" -> st.buttons = st.buttons or PadButtons.DPAD_LEFT
                "RIGHT" -> st.buttons = st.buttons or PadButtons.DPAD_RIGHT
                "LTHUMB" -> st.buttons = st.buttons or PadButtons.LEFT_THUMB
                "RTHUMB" -> st.buttons = st.buttons or PadButtons.RIGHT_THUMB
                "LUP" -> st.ly = 32767
                "LDOWN" -> st.ly = -32767
                "LLEFT" -> st.lx = -32767
                "LRIGHT" -> st.lx = 32767
                "RUP" -> st.ry = 32767
                "RDOWN" -> st.ry = -32767
                "RLEFT" -> st.rx = -32767
                "RRIGHT" -> st.rx = 32767
                else -> return false
            }
            return true
        }
    }
}
