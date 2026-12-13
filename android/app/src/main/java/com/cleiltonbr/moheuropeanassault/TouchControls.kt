package com.cleiltonbr.moheuropeanassault

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.View
import kotlin.math.min
import kotlin.math.sqrt

/**
 * TouchControls — on-screen Xbox pad for the MOH Android port.
 *
 * Playbook model (idea, not copied code): touch becomes a USB controller
 * report. This view only draws controls and converts touch into a [PadState];
 * it knows nothing about the guest. MainActivity forwards the state through
 * nativeSetPadState into the native pad bridge (moh_android_input.c).
 *
 * Layout (portrait/landscape, fractions of view size; first guess, tune on
 * device — see APPLY.md mapping table):
 * - Left virtual stick (bottom-left): move. Drag from its base; the knob
 *   follows the finger, clamped to the base radius; release recentres it.
 * - Right side drag (anywhere right of centre, outside buttons): look.
 *   The right stick follows the drag offset from the touch-down point.
 * - FIRE button: hold = right trigger (fire) AND drag-from-button aims
 *   while firing — moving the FIRE pointer steers the right stick.
 * - Face buttons A/B/X/Y (diamond, bottom-right), D-pad (left, above the
 *   stick, for menus), START / BACK (top-centre), LT / RT shoulders
 *   (top edge), LB / RB (Black / White) beside them.
 *
 * All art is drawn programmatically (circles, rounded rects, text labels).
 * No icons, no copied art: icons need a licensed source before release.
 * Multi-touch: each pointer is tracked by id, so stick + look + fire can
 * be held at once. Hide this view when a physical gamepad is connected
 * (MainActivity does that); show it again on disconnect.
 */
class TouchControls @JvmOverloads constructor(
    context: Context, attrs: AttributeSet? = null
) : View(context, attrs) {

    interface Listener { fun onPadState(state: PadState) }
    var listener: Listener? = null

    private val state = PadState()

    // Paints (programmatic art only).
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(110, 30, 30, 30); style = Paint.Style.FILL
    }
    private val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(180, 255, 255, 255); style = Paint.Style.STROKE; strokeWidth = 3f
    }
    private val knobPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(160, 220, 220, 220); style = Paint.Style.FILL
    }
    private val activePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(170, 255, 210, 60); style = Paint.Style.FILL
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE; textSize = 42f; textAlign = Paint.Align.CENTER
    }
    private val smallTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE; textSize = 30f; textAlign = Paint.Align.CENTER
    }

    // Geometry, recomputed in onSizeChanged.
    private var stickBaseX = 0f; private var stickBaseY = 0f; private var stickR = 0f
    private var knobX = 0f; private var knobY = 0f
    // Lote D: analógico direito visível (base + botão), além do arrastar p/ mirar.
    private var rStickBaseX = 0f; private var rStickBaseY = 0f
    private var rKnobX = 0f; private var rKnobY = 0f
    private var rStickPointer = -1
    private val buttonRects = mutableMapOf<String, RectF>()
    private val buttonLabels = mapOf(
        "A" to "A", "B" to "B", "X" to "X", "Y" to "Y",
        "START" to "START", "BACK" to "VOLTAR",
        "LT" to "LT", "RT" to "RT", "LB" to "BRANCO", "RB" to "PRETO",
        "FIRE" to "ATIRAR", "L3" to "L3", "R3" to "R3",
        "UP" to "▲", "DOWN" to "▼", "LEFT" to "◀", "RIGHT" to "▶"
    )

    // Pointer tracking (id -> role).
    private var stickPointer = -1
    private var lookPointer = -1
    private var lookStartX = 0f; private var lookStartY = 0f
    private var firePointer = -1
    private var fireStartX = 0f; private var fireStartY = 0f
    private val heldButtons = mutableSetOf<String>()

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        val f = min(w, h).toFloat()
        stickR = f * 0.16f
        stickBaseX = w * 0.16f
        stickBaseY = h * 0.74f
        knobX = stickBaseX; knobY = stickBaseY
        rStickBaseX = w * 0.66f; rStickBaseY = h * 0.74f
        rKnobX = rStickBaseX; rKnobY = rStickBaseY
        val br = f * 0.075f // face-button radius
        val cx = w * 0.86f; val cy = h * 0.72f
        fun circle(name: String, x: Float, y: Float, r: Float) {
            buttonRects[name] = RectF(x - r, y - r, x + r, y + r)
        }
        circle("Y", cx, cy - br * 1.9f, br)
        circle("X", cx - br * 1.9f, cy, br)
        circle("B", cx + br * 1.9f, cy, br)
        circle("A", cx, cy + br * 1.9f, br)
        // FIRE: large button right of the face cluster.
        circle("FIRE", w * 0.90f, h * 0.40f, br * 1.25f)
        // Cliques dos analógicos (L3/R3), pequenos, acima de cada base.
        circle("L3", w * 0.16f, h * 0.54f, br * 0.62f)
        circle("R3", w * 0.66f, h * 0.54f, br * 0.62f)
        // D-pad, left side above the stick.
        val dr = f * 0.055f; val dx = w * 0.16f; val dy = h * 0.38f
        circle("UP", dx, dy - dr * 1.7f, dr)
        circle("DOWN", dx, dy + dr * 1.7f, dr)
        circle("LEFT", dx - dr * 1.7f, dy, dr)
        circle("RIGHT", dx + dr * 1.7f, dy, dr)
        // Shoulders + Start/Back along the top.
        buttonRects["LT"] = RectF(w * 0.08f, h * 0.10f, w * 0.20f, h * 0.16f)
        buttonRects["LB"] = RectF(w * 0.22f, h * 0.10f, w * 0.34f, h * 0.16f)
        buttonRects["START"] = RectF(w * 0.42f, h * 0.10f, w * 0.58f, h * 0.16f)
        buttonRects["BACK"] = RectF(w * 0.60f, h * 0.10f, w * 0.70f, h * 0.16f)
        buttonRects["RB"] = RectF(w * 0.72f, h * 0.10f, w * 0.84f, h * 0.16f)
        buttonRects["RT"] = RectF(w * 0.86f, h * 0.10f, w * 0.98f, h * 0.16f)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        // Move stick base + knob.
        canvas.drawCircle(stickBaseX, stickBaseY, stickR, fillPaint)
        canvas.drawCircle(stickBaseX, stickBaseY, stickR, ringPaint)
        canvas.drawCircle(knobX, knobY, stickR * 0.45f, knobPaint)
        canvas.drawCircle(rStickBaseX, rStickBaseY, stickR, fillPaint)
        canvas.drawCircle(rStickBaseX, rStickBaseY, stickR, ringPaint)
        canvas.drawCircle(rKnobX, rKnobY, stickR * 0.45f, knobPaint)
        for ((name, rect) in buttonRects) {
            val active = name in heldButtons
            canvas.drawRoundRect(rect, 18f, 18f, if (active) activePaint else fillPaint)
            canvas.drawRoundRect(rect, 18f, 18f, ringPaint)
            val label = buttonLabels[name] ?: name
            val paint = if (label.length > 2) smallTextPaint else textPaint
            canvas.drawText(label, rect.centerX(), rect.centerY() + paint.textSize * 0.35f, paint)
        }
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        val action = event.actionMasked
        val index = event.actionIndex
        val id = event.getPointerId(index)
        val x = event.getX(index); val y = event.getY(index)
        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                lastDownX = x; lastDownY = y
                val hit = hitButton(x, y)
                when {
                    hit != null -> pressButton(hit, id)
                    stickPointer == -1 && dist(x, y, stickBaseX, stickBaseY) <= stickR * 1.6f -> {
                        stickPointer = id; updateStick(x, y)
                    }
                    rStickPointer == -1 && dist(x, y, rStickBaseX, rStickBaseY) <= stickR * 1.6f -> {
                        rStickPointer = id; updateRightStick(x, y)
                    }
                    hit == null && x > width * 0.45f -> {
                        // Right-side drag = look (only if not on a button).
                        lookPointer = id; lookStartX = x; lookStartY = y
                    }
                }
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until event.pointerCount) {
                    val pid = event.getPointerId(i)
                    val px = event.getX(i); val py = event.getY(i)
                    when (pid) {
                        stickPointer -> updateStick(px, py)
                        rStickPointer -> updateRightStick(px, py)
                        lookPointer -> updateLook(px, py)
                        firePointer -> updateFireAim(px, py)
                    }
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                when (id) {
                    stickPointer -> { stickPointer = -1; knobX = stickBaseX; knobY = stickBaseY
                        state.lx = 0; state.ly = 0 }
                    rStickPointer -> { rStickPointer = -1; rKnobX = rStickBaseX; rKnobY = rStickBaseY
                        state.rx = 0; state.ry = 0 }
                    lookPointer -> { lookPointer = -1; state.rx = 0; state.ry = 0 }
                    firePointer -> { firePointer = -1; state.analog[PadAnalog.RT] = 0
                        state.rx = 0; state.ry = 0 }
                }
                // Release any button this pointer was holding.
                heldButtons.filter { buttonPointer(it) == id }.toList()
                    .forEach { releaseButton(it) }
                emit()
                invalidate()
                return true
            }
        }
        emit()
        invalidate()
        return true
    }

    // Pointer that is holding a named button (FIRE tracks its own pointer for aim).
    private val buttonPointers = mutableMapOf<String, Int>()
    private fun buttonPointer(name: String) = buttonPointers[name] ?: -1

    private fun hitButton(x: Float, y: Float): String? =
        buttonRects.entries.firstOrNull { (_, r) -> r.contains(x, y) }?.key

    private fun pressButton(name: String, pointerId: Int) {
        buttonPointers[name] = pointerId
        heldButtons.add(name)
        when (name) {
            "A" -> state.analog[PadAnalog.A] = 255
            "B" -> state.analog[PadAnalog.B] = 255
            "X" -> state.analog[PadAnalog.X] = 255
            "Y" -> state.analog[PadAnalog.Y] = 255
            "LB" -> state.analog[PadAnalog.WHITE] = 255
            "RB" -> state.analog[PadAnalog.BLACK] = 255
            "LT" -> state.analog[PadAnalog.LT] = 255
            "RT" -> state.analog[PadAnalog.RT] = 255
            "L3" -> state.buttons = state.buttons or PadButtons.LEFT_THUMB
            "R3" -> state.buttons = state.buttons or PadButtons.RIGHT_THUMB
            "START" -> state.buttons = state.buttons or PadButtons.START
            "BACK" -> state.buttons = state.buttons or PadButtons.BACK
            "UP" -> state.buttons = state.buttons or PadButtons.DPAD_UP
            "DOWN" -> state.buttons = state.buttons or PadButtons.DPAD_DOWN
            "LEFT" -> state.buttons = state.buttons or PadButtons.DPAD_LEFT
            "RIGHT" -> state.buttons = state.buttons or PadButtons.DPAD_RIGHT
            "FIRE" -> {
                // Hold = fire; the same pointer dragging aims while firing.
                firePointer = pointerId
                state.analog[PadAnalog.RT] = 255
                fireAnchorX = lastDownX; fireAnchorY = lastDownY
            }
        }
    }

    private var fireAnchorX = 0f; private var fireAnchorY = 0f
    private var lastDownX = 0f; private var lastDownY = 0f

    private fun releaseButton(name: String) {
        buttonPointers.remove(name)
        heldButtons.remove(name)
        when (name) {
            "A" -> state.analog[PadAnalog.A] = 0
            "B" -> state.analog[PadAnalog.B] = 0
            "X" -> state.analog[PadAnalog.X] = 0
            "Y" -> state.analog[PadAnalog.Y] = 0
            "LB" -> state.analog[PadAnalog.WHITE] = 0
            "RB" -> state.analog[PadAnalog.BLACK] = 0
            "LT" -> state.analog[PadAnalog.LT] = 0
            "RT" -> state.analog[PadAnalog.RT] = 0
            "L3" -> state.buttons = state.buttons and PadButtons.LEFT_THUMB.inv()
            "R3" -> state.buttons = state.buttons and PadButtons.RIGHT_THUMB.inv()
            "START" -> state.buttons = state.buttons and PadButtons.START.inv()
            "BACK" -> state.buttons = state.buttons and PadButtons.BACK.inv()
            "UP" -> state.buttons = state.buttons and PadButtons.DPAD_UP.inv()
            "DOWN" -> state.buttons = state.buttons and PadButtons.DPAD_DOWN.inv()
            "LEFT" -> state.buttons = state.buttons and PadButtons.DPAD_LEFT.inv()
            "RIGHT" -> state.buttons = state.buttons and PadButtons.DPAD_RIGHT.inv()
            "FIRE" -> { /* handled in the pointer-up branch */ }
        }
    }

    private fun updateStick(x: Float, y: Float) {
        val dx = (x - stickBaseX) / stickR
        val dy = (y - stickBaseY) / stickR
        val mag = sqrt(dx * dx + dy * dy)
        val (cx, cy) = if (mag > 1f) (dx / mag) to (dy / mag) else dx to dy
        knobX = stickBaseX + cx * stickR
        knobY = stickBaseY + cy * stickR
        // Touch Y is down; Xbox LY is up.
        val (ox, oy) = applyStickDeadzone(cx, -cy)
        state.lx = axisToInt16(ox)
        state.ly = axisToInt16(oy)
    }

    private fun updateRightStick(x: Float, y: Float) {
        val dx = (x - rStickBaseX) / stickR
        val dy = (y - rStickBaseY) / stickR
        val mag = sqrt(dx * dx + dy * dy)
        val (cx, cy) = if (mag > 1f) (dx / mag) to (dy / mag) else dx to dy
        rKnobX = rStickBaseX + cx * stickR
        rKnobY = rStickBaseY + cy * stickR
        val (ox, oy) = applyStickDeadzone(cx, -cy)
        state.rx = axisToInt16(ox)
        state.ry = axisToInt16(oy)
    }

    private fun updateLook(x: Float, y: Float) {
        // Right stick follows the drag offset from the touch-down point,
        // capped at ~1/4 of the screen width for a full throw.
        val range = width * 0.25f
        val dx = ((x - lookStartX) / range).coerceIn(-1f, 1f)
        val dy = ((y - lookStartY) / range).coerceIn(-1f, 1f)
        val (ox, oy) = applyStickDeadzone(dx, -dy)
        state.rx = axisToInt16(ox)
        state.ry = axisToInt16(oy)
    }

    private fun updateFireAim(x: Float, y: Float) {
        // Drag-from-FIRE: same as look, anchored at the FIRE touch-down.
        val range = width * 0.25f
        val dx = ((x - fireAnchorX) / range).coerceIn(-1f, 1f)
        val dy = ((y - fireAnchorY) / range).coerceIn(-1f, 1f)
        val (ox, oy) = applyStickDeadzone(dx, -dy)
        state.rx = axisToInt16(ox)
        state.ry = axisToInt16(oy)
    }

    private fun dist(x1: Float, y1: Float, x2: Float, y2: Float): Float {
        val dx = x1 - x2; val dy = y1 - y2
        return sqrt(dx * dx + dy * dy)
    }

    private fun emit() {
        // Copy: the listener must not be able to mutate our live state.
        listener?.onPadState(state.copy(analog = state.analog.copyOf()))
    }

    /** Called by MainActivity when the overlay is hidden (physical pad). */
    fun releaseAll() {
        heldButtons.toList().forEach { releaseButton(it) }
        stickPointer = -1; lookPointer = -1; firePointer = -1; rStickPointer = -1
        knobX = stickBaseX; knobY = stickBaseY
        rKnobX = rStickBaseX; rKnobY = rStickBaseY
        rStickBaseX = w * 0.66f; rStickBaseY = h * 0.74f
        rKnobX = rStickBaseX; rKnobY = rStickBaseY
        state.clear()
        emit()
        invalidate()
    }
}
