package dev.armbat

import android.view.Display
import android.view.Surface
import android.view.WindowManager

/**
 * What a guest archive reads from its display: which display it is, and its
 * rotation.
 *
 * The guest is drawn on a virtual display, and a virtual display cannot be
 * rotated: the platform answers ROTATION_0 whatever the phone does, while a
 * phone held in landscape answers ROTATION_90 or ROTATION_270. Archives of the
 * Android 2/4 era read that answer to decide whether the accelerometer samples
 * they receive are already in screen axes -- the cocos2d-x accelerometer turns
 * them by 90 degrees when the answer is 0 -- so on a landscape guest they work
 * in a frame turned 90 degrees from the one the player tilts in, and the tilt
 * only registers after the phone is turned back towards upright.
 *
 * Nothing else about the archive is changed: [GuestDex] sends its
 * `Display.getRotation()` and `Display.getOrientation()` calls here, and the
 * answer is the panel's own rotation, which is what the same archive would read
 * on a device whose display is the phone's. Its `WindowManager.getDefaultDisplay()`
 * calls come here too, and answer the virtual display itself.
 */
object GuestDisplay {

    /** The host panel's rotation, [Surface.ROTATION_0] until published. */
    @Volatile
    private var rotation: Int = Surface.ROTATION_0

    /** The guest's virtual display while a guest runs, null otherwise. */
    @Volatile
    private var screen: Display? = null

    /** Publishes the panel rotation; the activity calls this whenever it changes. */
    fun update(value: Int) {
        rotation = value and 3
    }

    /** Publishes the guest's virtual display; null once it is released. */
    fun publishScreen(display: Display?) {
        screen = display
    }

    /** Stands in for `Display.getRotation()`. */
    @JvmStatic
    fun getRotation(display: Display?): Int = rotation

    /** Stands in for the deprecated `Display.getOrientation()`. */
    @JvmStatic
    fun getOrientation(display: Display?): Int = rotation

    /**
     * Stands in for `WindowManager.getDefaultDisplay()`: the guest's virtual
     * display, whichever manager it asks, so the size and density it reads are
     * the ones it is drawn at. With no guest display published, the manager
     * answers.
     */
    @JvmStatic
    fun getDefaultDisplay(manager: WindowManager): Display = screen ?: manager.defaultDisplay
}
