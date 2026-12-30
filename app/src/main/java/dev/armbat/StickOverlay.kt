package dev.armbat

import android.app.Activity
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.view.Gravity
import android.view.View
import android.view.WindowManager
import android.widget.PopupWindow

/**
 * A floating movement stick drawn over the game: invisible until a finger on
 * the left side starts dragging, then a ring where the finger landed and a knob
 * that follows it. Drawn in its own non-touchable window so it sits above the
 * game's surface and never takes a touch away from the game.
 *
 * With the game's own pictures in the package (`assets/bundle/stick_ring.png`, `stick_knob.png`) it looks like the
 * original stick and rests at its old place while nobody touches it; `files/rio_stick` = 1 is the plain white one.
 */
object StickOverlay {
    private class StickView(context: Context) : View(context) {
        var visible = false
        var resting = false
        private val ringArt = picture(context, "stick_ring.png")
        private val knobArt = picture(context, "stick_knob.png")
        private var plain = false
        private val shape = runCatching { java.io.File(context.filesDir, "rio_aspect").readText().trim().toFloat() }.getOrDefault(0f)
        private val art = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
        private val box = RectF()
        fun original() = ringArt != null && knobArt != null && !plain
        fun choose() { plain = runCatching { java.io.File(context.filesDir, "rio_stick").readText().trim() == "1" }.getOrDefault(false); invalidate() }
        private fun picture(context: Context, name: String): Bitmap? = runCatching { context.assets.open("bundle/$name").use { BitmapFactory.decodeStream(it) } }.getOrNull()
        private fun put(canvas: Canvas, bitmap: Bitmap, x: Float, y: Float, r: Float) { box.set(x - r, y - r, x + r, y + r); canvas.drawBitmap(bitmap, null, box, art) }
        init { choose() }
        var baseX = 0f
        var baseY = 0f
        var knobX = 0f
        var knobY = 0f
        private val density = context.resources.displayMetrics.density
        // Scales with the screen: 9% of the short side, never smaller than 44 dp
        // 64 dp, so it is thumb-sized on a phone and properly big on a tablet.
        private val ringRadius = run {
            val m = context.resources.displayMetrics
            maxOf(44f * density, minOf(m.widthPixels, m.heightPixels) * STICK_RING_FRACTION)
        }
        private val ring = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = maxOf(3f * density, ringRadius * 0.05f)
            color = Color.argb(150, 255, 255, 255)
        }
        private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.argb(45, 255, 255, 255)
        }
        private val knob = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.argb(170, 255, 255, 255)
        }

        override fun onDraw(canvas: Canvas) {
            val radius = ringRadius
            if (!visible) {
                if (!resting || !original()) return
                art.alpha = 165                                                  // at rest
                // A little nearer to the corner (his wish, 30 Dec): the room between ring and edge is 30 % smaller than the game's own, on every shape of screen
                // `shape`: the picture of another screen in the middle of this one (files/rio_aspect, only for looking at it here)
                val w = if (shape > 0f) minOf(width.toFloat(), height * shape) else width.toFloat(); val h = if (shape > 0f) minOf(height.toFloat(), width / shape) else height.toFloat()
                val radius = ringRadius * h / height
                val gap = CORNER * h                                                // the same room to the left and below on every shape (he drew it on a 20:9 picture, 30 Dec)
                val x = (width - w) / 2 + gap + radius; val y = (height + h) / 2 - BELOW * h - radius
                put(canvas, ringArt!!, x, y, radius * 1.02f); put(canvas, knobArt!!, x, y, radius * 0.58f)
                return
            }
            if (original()) { art.alpha = 215; put(canvas, ringArt!!, baseX, baseY, radius * 1.02f) }
            else { canvas.drawCircle(baseX, baseY, radius, fill); canvas.drawCircle(baseX, baseY, radius, ring) }
            // Keep the knob inside the ring however far the finger travels.
            var dx = knobX - baseX
            var dy = knobY - baseY
            val distance = kotlin.math.sqrt(dx * dx + dy * dy)
            if (distance > radius) {
                dx = dx / distance * radius
                dy = dy / distance * radius
            }
            if (original()) put(canvas, knobArt!!, baseX + dx, baseY + dy, radius * 0.58f)
            else canvas.drawCircle(baseX + dx, baseY + dy, radius * 0.43f, knob)
        }
    }

    /** Room between the resting stick and the edges, a share of the height. The game's own was 0.11, and up to 0.2 to the left on long phones. */
    private const val CORNER = 0.05f
    /** Below it a little less: measured equal (63 and 65 pixels of his film) the lower gap still looked larger to him, the bright shine sits at the top of the knob (30 Dec, 22:49). */
    private const val BELOW = 0.042f
    private var popup: PopupWindow? = null
    private var view: StickView? = null

    fun attach(activity: Activity) {
        if (popup != null) return
        runCatching {
            val stick = StickView(activity)
            val window = PopupWindow(
                stick,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                false,
            )
            window.isTouchable = false
            window.isClippingEnabled = false
            window.showAtLocation(activity.window.decorView, Gravity.TOP or Gravity.START, 0, 0)
            popup = window
            view = stick
        }.onFailure { ArmbatLog.w("StickOverlay", "attach: $it") }
    }

    fun detach() {
        runCatching { popup?.dismiss() }
        popup = null
        view = null
    }

    /** On foot with the game's buttons on the screen: the original stick rests at its place. */
    fun rest(wanted: Boolean) {
        val stick = view ?: return
        val on = wanted && !pad
        if (stick.resting == on) return
        stick.post { stick.resting = on; stick.invalidate() }
    }

    /** A controller is in use: no stick for the thumb. */
    @Volatile var pad = false

    /** The choice in the mod menu has changed. */
    fun choose() { view?.choose() }

    /** Shows the stick with its base and knob in screen pixels. */
    fun update(baseX: Float, baseY: Float, x: Float, y: Float) {
        val stick = view ?: return
        // The popup is placed at the window's origin; screen and window agree
        // for the full-screen game window.
        stick.visible = true
        stick.baseX = baseX
        stick.baseY = baseY
        stick.knobX = x
        stick.knobY = y
        stick.invalidate()
    }

    fun hide() {
        val stick = view ?: return
        if (!stick.visible) return
        stick.visible = false
        stick.invalidate()
    }
}
