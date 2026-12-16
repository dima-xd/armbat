package dev.armbat

import android.content.Context
import android.graphics.BitmapFactory
import android.net.Uri
import androidx.annotation.DrawableRes
import androidx.annotation.StringRes
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.ReadOnlyComposable
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.material3.LocalTextStyle
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.sp
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * Every colour the launcher paints comes from a palette. Adding a theme means
 * adding one [ArmbatTheme] to [ArmbatThemes]; no screen knows a theme name.
 */
data class ArmbatPalette(
    val background: Color,
    val surface: Color,
    val divider: Color,
    val textPrimary: Color,
    val textSecondary: Color,
    val accent: Color,
    val buttonFill: Color,
    val buttonRule: Color,
    val warning: Color,
    val statusBar: Color,
    val navigationBar: Color,
)

/** Artwork a theme or wallpaper tile can show. No screen needs the source kind. */
sealed interface WallpaperVisual {
    data object ArmbatGlow : WallpaperVisual
    data class Drawable(@DrawableRes val res: Int) : WallpaperVisual
    data class File(val path: String) : WallpaperVisual
}

data class ArmbatWallpaper(
    val id: String,
    @StringRes val label: Int,
    val visual: WallpaperVisual,
)

data class ArmbatTheme(
    val id: String,
    @StringRes val name: Int,
    @StringRes val summary: Int,
    val palette: ArmbatPalette,
    val defaultWallpaperId: String,
)

/**
 * Built-in themes. The registry is the single list the picker and resolver read.
 * To add one: add a [ArmbatTheme] entry here (and a matching [ArmbatWallpaper]
 * below if it comes with its own wallpaper).
 */
object ArmbatThemes {
    val original = ArmbatTheme(
        id = "original",
        name = R.string.theme_original,
        summary = R.string.theme_original_summary,
        palette = ArmbatPalette(
            background = Color(0xFF05070A),
            surface = Color(0xFF0D1420),
            divider = Color(0xFF243041),
            textPrimary = Color(0xFFF4F7FB),
            textSecondary = Color(0xFF9BA8B8),
            accent = Color(0xFF7C83FF),
            buttonFill = Color(0xFF151E2D),
            buttonRule = Color(0xFF3A4B63),
            warning = Color(0xFFFF7A7A),
            statusBar = Color(0xFF05070A),
            navigationBar = Color(0xFF05070A),
        ),
        defaultWallpaperId = "armbat",
    )

    val kitkat = ArmbatTheme(
        id = "kitkat",
        name = R.string.theme_kitkat,
        summary = R.string.theme_kitkat_summary,
        palette = ArmbatPalette(
            background = Color(0xFF000000),
            surface = Color(0xFF111111),
            divider = Color(0xFF333333),
            textPrimary = Color(0xFFFFFFFF),
            textSecondary = Color(0xFFBEBEBE),
            accent = Color(0xFF33B5E5),
            buttonFill = Color(0xFF2B2B2B),
            buttonRule = Color(0xFF5A5A5A),
            warning = Color(0xFFD9694E),
            statusBar = Color(0xFF000000),
            navigationBar = Color(0xFF000000),
        ),
        defaultWallpaperId = "kitkat",
    )

    val all: List<ArmbatTheme> = listOf(original, kitkat)
    val default: ArmbatTheme = kitkat

    fun resolve(id: String?): ArmbatTheme =
        all.firstOrNull { it.id == id } ?: default
}

object ArmbatWallpapers {
    val builtIn: List<ArmbatWallpaper> = listOf(
        ArmbatWallpaper(
            id = "armbat",
            label = R.string.wallpaper_armbat,
            visual = WallpaperVisual.ArmbatGlow,
        ),
        ArmbatWallpaper(
            id = "kitkat",
            label = R.string.wallpaper_kitkat,
            visual = WallpaperVisual.Drawable(R.drawable.kitkat_wallpaper),
        ),
    )

    fun byId(id: String?): ArmbatWallpaper? = builtIn.firstOrNull { it.id == id }
}

/** What the user chose on top of the active theme's default. */
sealed interface WallpaperChoice {
    data object Default : WallpaperChoice
    data class BuiltIn(val id: String) : WallpaperChoice
    data object Custom : WallpaperChoice
}

/** Resolves the choice against the theme, falling back safely at every step. */
fun resolvedWallpaper(theme: ArmbatTheme, choice: WallpaperChoice, context: Context): ArmbatWallpaper {
    val fallback = ArmbatWallpapers.byId(theme.defaultWallpaperId)
        ?: ArmbatWallpapers.builtIn.first()
    return when (choice) {
        WallpaperChoice.Default -> fallback
        is WallpaperChoice.BuiltIn -> ArmbatWallpapers.byId(choice.id) ?: fallback
        WallpaperChoice.Custom -> {
            val file = UiCustomization.customWallpaper(context)
            if (file.isFile) {
                ArmbatWallpaper(
                    id = "custom",
                    label = R.string.wallpaper_custom,
                    visual = WallpaperVisual.File(file.absolutePath),
                )
            } else {
                fallback
            }
        }
    }
}

/** Small persistent store for the two user choices. */
object UiCustomization {
    private const val PREFS = "armbat_ui"
    private const val KEY_THEME = "theme"
    private const val KEY_WALLPAPER = "wallpaper"

    private fun prefs(context: Context) =
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun themeId(context: Context): String =
        prefs(context).getString(KEY_THEME, null) ?: ArmbatThemes.default.id

    fun setThemeId(context: Context, id: String) {
        prefs(context).edit().putString(KEY_THEME, id).apply()
    }

    fun wallpaper(context: Context): WallpaperChoice {
        val raw = prefs(context).getString(KEY_WALLPAPER, null) ?: return WallpaperChoice.Default
        return when {
            raw == "default" -> WallpaperChoice.Default
            raw == "custom" -> WallpaperChoice.Custom
            raw.startsWith("builtin:") -> WallpaperChoice.BuiltIn(raw.removePrefix("builtin:"))
            else -> WallpaperChoice.Default
        }
    }

    fun setWallpaper(context: Context, choice: WallpaperChoice) {
        val raw = when (choice) {
            WallpaperChoice.Default -> "default"
            WallpaperChoice.Custom -> "custom"
            is WallpaperChoice.BuiltIn -> "builtin:${choice.id}"
        }
        prefs(context).edit().putString(KEY_WALLPAPER, raw).apply()
    }

    private fun uiDir(context: Context): File =
        File(context.filesDir, "ui").apply { mkdirs() }

    fun customWallpaper(context: Context): File = File(uiDir(context), "wallpaper")

    fun stagedWallpaper(context: Context): File = File(uiDir(context), "wallpaper_preview")

    /** Copies a picked image into the staging slot; returns false on any error. */
    suspend fun stageWallpaper(context: Context, uri: Uri): Boolean = withContext(Dispatchers.IO) {
        runCatching {
            val staged = stagedWallpaper(context)
            if (staged.exists()) staged.delete()
            context.contentResolver.openInputStream(uri)?.use { input ->
                staged.outputStream().use { output -> input.copyTo(output) }
            } ?: return@runCatching false
            staged.length() > 0L
        }.getOrDefault(false)
    }

    fun discardStagedWallpaper(context: Context) {
        runCatching { stagedWallpaper(context).delete() }
        Unit
    }

    /** Makes the staged image the live one; returns false if there was nothing to keep. */
    fun commitStagedWallpaper(context: Context): Boolean = runCatching {
        val staged = stagedWallpaper(context)
        if (!staged.isFile) return false
        val target = customWallpaper(context)
        target.parentFile?.mkdirs()
        if (target.exists()) target.delete()
        if (!staged.renameTo(target)) {
            staged.copyTo(target, overwrite = true)
            staged.delete()
        }
        target.isFile && target.length() > 0L
    }.getOrDefault(false)
}

val LocalArmbatTheme = staticCompositionLocalOf { ArmbatThemes.default }
val LocalWallpaperChoice = compositionLocalOf<WallpaperChoice> { WallpaperChoice.Default }

@Composable
fun ArmbatThemeProvider(
    theme: ArmbatTheme,
    wallpaper: WallpaperChoice,
    content: @Composable () -> Unit,
) {
    val baseTextStyle = LocalTextStyle.current
    CompositionLocalProvider(
        LocalArmbatTheme provides theme,
        LocalWallpaperChoice provides wallpaper,
        LocalTextStyle provides baseTextStyle.copy(
            fontFamily = KitKatFont,
            color = theme.palette.textPrimary,
        ),
        content = content,
    )
}

/**
 * Legacy token names kept as composable getters so existing screens read the
 * active palette instead of their old compile-time Holo constants.
 */
internal val HoloBlack: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.background

internal val HoloText: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.textPrimary

internal val HoloDim: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.textSecondary

internal val HoloBlue: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.accent

internal val HoloRow: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.surface

internal val HoloRule: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.divider

internal val HoloButtonFill: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.buttonFill

internal val HoloButtonRule: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.buttonRule

internal val HoloRust: Color
    @Composable @ReadOnlyComposable get() = LocalArmbatTheme.current.palette.warning

/** Draws whatever wallpaper the active theme/choice resolves to. */
@Composable
fun WallpaperArtwork(visual: WallpaperVisual, modifier: Modifier = Modifier) {
    Box(modifier.clipToBounds()) {
        when (visual) {
            WallpaperVisual.ArmbatGlow -> Canvas(Modifier.fillMaxSize()) { drawArmbatGlow() }
            is WallpaperVisual.Drawable -> Image(
                painter = painterResource(visual.res),
                contentDescription = null,
                modifier = Modifier.fillMaxSize(),
                contentScale = ContentScale.Crop,
            )
            is WallpaperVisual.File -> {
                val bitmap by produceState<ImageBitmap?>(null, visual.path) {
                    value = withContext(Dispatchers.IO) {
                        runCatching {
                            BitmapFactory.decodeFile(visual.path)?.asImageBitmap()
                        }.getOrNull()
                    }
                }
                bitmap?.let {
                    Image(
                        bitmap = it,
                        contentDescription = null,
                        modifier = Modifier.fillMaxSize(),
                        contentScale = ContentScale.Crop,
                    )
                }
            }
        }
    }
}

private fun androidx.compose.ui.graphics.drawscope.DrawScope.drawArmbatGlow() {
    val w = size.width
    val h = size.height
    drawRect(Color(0xFF05070A))
    fun glow(cx: Float, cy: Float, radiusFactor: Float, color: Long, alpha: Float) {
        val center = Offset(w * cx, h * cy)
        val radius = w * radiusFactor
        val c = Color(color)
        drawCircle(
            brush = Brush.radialGradient(
                colors = listOf(c.copy(alpha = alpha), c.copy(alpha = 0f)),
                center = center,
                radius = radius,
            ),
            radius = radius,
            center = center,
        )
    }
    glow(0.52f, 0.06f, 1.05f, 0xFF6C8398, 0.55f)
    glow(0.30f, 0.42f, 0.85f, 0xFF2F4A5C, 0.35f)
    glow(0.06f, 0.78f, 0.70f, 0xFF1E6E6A, 0.55f)
    glow(0.95f, 0.90f, 0.85f, 0xFF8C3546, 0.50f)
    glow(0.72f, 0.62f, 0.60f, 0xFF4A3A55, 0.30f)
    drawRect(
        brush = Brush.verticalGradient(
            0f to Color.Black.copy(alpha = 0.75f),
            0.18f to Color.Transparent,
            0.80f to Color.Transparent,
            1f to Color.Black.copy(alpha = 0.65f),
        ),
    )
}

/** Kept so the wallpaper composable and callers share one font reference. */
internal fun fontFamilyOf(): FontFamily = KitKatFont
