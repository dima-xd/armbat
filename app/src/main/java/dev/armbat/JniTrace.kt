package dev.armbat

import android.content.Context

/** Persistent opt-in for JNI call tracing: debug only, may affect performance. */
object JniTrace {
    private const val PREFS = "armbat.jni_trace"
    private const val KEY_ENABLED = "enabled"

    fun enabled(context: Context): Boolean = prefs(context).getBoolean(KEY_ENABLED, false)

    fun setEnabled(context: Context, on: Boolean) {
        prefs(context).edit().putBoolean(KEY_ENABLED, on).commit()
    }

    private fun prefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
}
