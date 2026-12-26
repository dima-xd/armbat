package dev.armbat

import android.content.Context
import android.content.res.AssetManager
import android.content.res.Configuration
import android.content.res.Resources
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Rect
import android.os.LocaleList
import android.util.DisplayMetrics
import java.io.File
import java.io.FileOutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipFile

/**
 * Resources of an APK that is not installed.
 *
 * The package manager only knows about installed packages, so an archive's
 * label, theme and layouts have to be read through an AssetManager with the APK
 * added as an asset path. Both the AssetManager constructor and addAssetPath are
 * hidden APIs; they work because the process is exempt from hidden API
 * enforcement (see ArmbatApp.installHiddenApiExemptions).
 */
object ApkResources {
    private const val ICON_PIXELS = 256

    // What an installed application's resource table is an overlay of. Without
    // it the archive's own resources are all there is: every android:* style,
    // attribute and drawable an application refers to -- and every platform
    // widget inflates itself with -- is missing, so even the default theme
    // resolves to nothing and the first View constructor throws.
    private const val FRAMEWORK_RESOURCES = "/system/framework/framework-res.apk"

    fun of(
        context: Context,
        path: String,
        screen: Screen? = null,
        localized: Boolean = true,
    ): Resources? = runCatching {
        // `localized = false` clears the language before the table is built.
        // Only an icon asks for that; see [icon].
        val constructor = AssetManager::class.java.getDeclaredConstructor()
        constructor.isAccessible = true
        val assets = constructor.newInstance() as AssetManager
        val addAssetPath = AssetManager::class.java
            .getDeclaredMethod("addAssetPath", String::class.java)
        addAssetPath.isAccessible = true
        // The framework goes in first: the archive's own resources are an
        // overlay on top of it, and a reference the archive does not define
        // has to fall through to the platform's copy.
        addAssetPath.invoke(assets, FRAMEWORK_RESOURCES)
        val cookie = addAssetPath.invoke(assets, path) as Int
        if (cookie == 0) {
            return@runCatching null
        }
        // The archive is told how big its screen is, and it answers from these
        // metrics: an engine there reads the display size to map a touch into
        // its own canvas and to lay its menus out in dp. The panel's metrics
        // answer for a screen the guest never draws on -- 2772x1272 at the
        // panel's density -- so a 1280x720 surface got touches scaled for a
        // canvas nearly twice as wide, and every touch landed short of its
        // target.
        val metrics = DisplayMetrics()
        val configuration = Configuration(context.resources.configuration)
        if (!localized) {
            configuration.setLocales(LocaleList.getEmptyLocaleList())
        }
        if (screen == null) {
            metrics.setTo(context.resources.displayMetrics)
        } else {
            val fontScale =
                context.resources.displayMetrics.scaledDensity /
                    context.resources.displayMetrics.density
            metrics.setTo(context.resources.displayMetrics)
            setScreenMetrics(metrics, screen.width, screen.height)
            metrics.densityDpi = screen.densityDpi
            metrics.density = screen.densityDpi / 160f
            metrics.scaledDensity = metrics.density * fontScale
            metrics.xdpi = screen.densityDpi.toFloat()
            metrics.ydpi = screen.densityDpi.toFloat()
            configuration.densityDpi = screen.densityDpi
            configuration.screenWidthDp = screen.width * 160 / screen.densityDpi
            configuration.screenHeightDp = screen.height * 160 / screen.densityDpi
            configuration.smallestScreenWidthDp = minOf(
                configuration.screenWidthDp,
                configuration.screenHeightDp,
            )
            configuration.orientation = if (screen.width > screen.height) {
                Configuration.ORIENTATION_LANDSCAPE
            } else {
                Configuration.ORIENTATION_PORTRAIT
            }
            val shortDp = minOf(configuration.screenWidthDp, configuration.screenHeightDp)
            val sizeClass = when {
                shortDp >= 720 -> Configuration.SCREENLAYOUT_SIZE_XLARGE
                shortDp >= 480 -> Configuration.SCREENLAYOUT_SIZE_LARGE
                shortDp >= 320 -> Configuration.SCREENLAYOUT_SIZE_NORMAL
                else -> Configuration.SCREENLAYOUT_SIZE_SMALL
            }
            configuration.screenLayout =
                (configuration.screenLayout and Configuration.SCREENLAYOUT_SIZE_MASK.inv()) or
                sizeClass
            setWindowBounds(configuration, screen.width, screen.height)
        }
        @Suppress("DEPRECATION")
        val resources = Resources(assets, metrics, configuration)
        if (screen != null) {
            // A compatible display reads its metrics from the Resources' own
            // DisplayAdjustments: the window bounds give the virtual pixel
            // size, and the compatibility info scales the panel density to the
            // guest's while the display id stays the real one.
            applyScreen(resources, configuration, screen, context.resources.displayMetrics)
        }
        resources
    }.getOrNull()

    /**
     * Writes the virtual pixel size to both the public metrics and their
     * hidden non-compat counterparts. ResourcesImpl applies compatibility to
     * the non-compat fields and would otherwise restore the panel's size.
     */
    fun setScreenMetrics(metrics: DisplayMetrics, width: Int, height: Int) {
        metrics.widthPixels = width
        metrics.heightPixels = height
        for ((name, value) in listOf(
            "noncompatWidthPixels" to width,
            "noncompatHeightPixels" to height,
        )) {
            runCatching {
                val field = DisplayMetrics::class.java.getDeclaredField(name)
                field.isAccessible = true
                field.setInt(metrics, value)
            }.onFailure { ArmbatLog.w(TAG, "guest metrics $name: $it") }
        }
    }

    /**
     * Puts the guest's virtual screen into the configuration's hidden
     * WindowConfiguration. DisplayInfo takes the app bounds as the pixel size
     * and Display.getRealSize() takes the max bounds; without them a compatible
     * Display reports the host panel's shape.
     */
    fun setWindowBounds(configuration: Configuration, width: Int, height: Int) {
        runCatching {
            val field = hiddenField(Configuration::class.java, "windowConfiguration")
            val windowConfiguration = field.get(configuration) ?: return
            val bounds = Rect(0, 0, width, height)
            val type = windowConfiguration.javaClass
            for (name in arrayOf("setBounds", "setAppBounds", "setMaxBounds")) {
                val method = type.getMethod(name, Rect::class.java)
                method.isAccessible = true
                method.invoke(windowConfiguration, bounds)
            }
        }.onFailure { ArmbatLog.w(TAG, "guest window bounds: $it") }
    }

    /**
     * Binds [configuration] to the Resources' DisplayAdjustments and, on the
     * first call, installs compatibility info that scales the host display's
     * density to [screen]. The platform uses the same path for a compatible
     * display of a legacy application.
     */
    fun applyScreen(
        resources: Resources,
        configuration: Configuration,
        screen: Screen,
        hostMetrics: DisplayMetrics? = null,
    ) {
        runCatching {
            val getAdjustments = Resources::class.java
                .getDeclaredMethod("getDisplayAdjustments")
            getAdjustments.isAccessible = true
            val adjustments = getAdjustments.invoke(resources) ?: return
            val setConfiguration = adjustments.javaClass
                .getDeclaredMethod("setConfiguration", Configuration::class.java)
            setConfiguration.isAccessible = true
            setConfiguration.invoke(adjustments, configuration)
        }.onFailure { ArmbatLog.w(TAG, "guest display adjustments: $it") }
        if (hostMetrics == null) return
        val compatibility = compatibilityInfo(screen.densityDpi, hostMetrics) ?: return
        runCatching {
            val type = Class.forName("android.content.res.CompatibilityInfo")
            val method = Resources::class.java.getDeclaredMethod("setCompatibilityInfo", type)
            method.isAccessible = true
            method.invoke(resources, compatibility)
        }.onFailure { ArmbatLog.w(TAG, "guest compatibility info: $it") }
    }

    /**
     * Sets the density of a bitmap that was not given one, which a canvas on it
     * takes over: an archive's sprite is scaled when that canvas has another.
     *
     * Both fields are the process's. The platform sets them from the phone's
     * density when it binds the application and before it reports a changed
     * configuration (ConfigurationController.updateDefaultDensity).
     */
    /**
     * Rebuilds the guest screen in place for a live resolution or widescreen
     * change and returns the configuration guest code should see.
     */
    fun reconfigure(
        resources: Resources,
        screen: Screen,
        hostMetrics: DisplayMetrics,
        base: Configuration,
    ): Configuration? {
        val metrics = DisplayMetrics()
        metrics.setTo(hostMetrics)
        setScreenMetrics(metrics, screen.width, screen.height)
        val fontScale = hostMetrics.scaledDensity /
            (hostMetrics.density.takeIf { it > 0f } ?: 1f)
        val density = screen.densityDpi / 160f
        metrics.densityDpi = screen.densityDpi
        metrics.density = density
        metrics.scaledDensity = density * fontScale
        metrics.xdpi = screen.densityDpi.toFloat()
        metrics.ydpi = screen.densityDpi.toFloat()
        val guest = Configuration(base)
        guest.densityDpi = screen.densityDpi
        guest.screenWidthDp = screen.width * 160 / screen.densityDpi
        guest.screenHeightDp = screen.height * 160 / screen.densityDpi
        guest.smallestScreenWidthDp = minOf(guest.screenWidthDp, guest.screenHeightDp)
        guest.orientation = if (screen.width > screen.height) {
            Configuration.ORIENTATION_LANDSCAPE
        } else {
            Configuration.ORIENTATION_PORTRAIT
        }
        val shortDp = guest.smallestScreenWidthDp
        val size = when {
            shortDp >= 720 -> Configuration.SCREENLAYOUT_SIZE_XLARGE
            shortDp >= 480 -> Configuration.SCREENLAYOUT_SIZE_LARGE
            shortDp >= 320 -> Configuration.SCREENLAYOUT_SIZE_NORMAL
            else -> Configuration.SCREENLAYOUT_SIZE_SMALL
        }
        guest.screenLayout = (guest.screenLayout and
            Configuration.SCREENLAYOUT_SIZE_MASK.inv()) or size
        setWindowBounds(guest, screen.width, screen.height)
        val scaled = Configuration(guest)
        scaled.densityDpi = hostMetrics.densityDpi
        val compatibility = compatibilityInfo(screen.densityDpi, hostMetrics)
        val updated = compatibility != null && runCatching {
            val type = Class.forName("android.content.res.CompatibilityInfo")
            val method = Resources::class.java.getDeclaredMethod(
                "updateConfiguration",
                Configuration::class.java,
                DisplayMetrics::class.java,
                type,
            )
            method.isAccessible = true
            method.invoke(resources, scaled, metrics, compatibility)
        }.onFailure { ArmbatLog.w(TAG, "guest configuration: $it") }.isSuccess
        if (!updated) {
            applyScreen(resources, guest, screen, hostMetrics)
            runCatching { resources.updateConfiguration(scaled, metrics) }
                .onFailure { ArmbatLog.w(TAG, "guest configuration: $it") }
        }
        applyScreen(resources, guest, screen)
        return guest
    }

    fun setDefaultDensity(densityDpi: Int) {
        runCatching {
            hiddenField(DisplayMetrics::class.java, "DENSITY_DEVICE").setInt(null, densityDpi)
            Bitmap::class.java.getDeclaredMethod("setDefaultDensity", Integer.TYPE)
                .invoke(null, densityDpi)
        }.onFailure { ArmbatLog.w(TAG, "guest bitmap density: $it") }
    }

    private fun hiddenField(type: Class<*>, name: String): java.lang.reflect.Field {
        val field = type.getDeclaredField(name)
        field.isAccessible = true
        return field
    }

    private fun compatibilityInfo(densityDpi: Int, hostMetrics: DisplayMetrics): Any? =
        runCatching {
            val type = Class.forName("android.content.res.CompatibilityInfo")
            val stable = DisplayMetrics.DENSITY_DEVICE_STABLE
            val displayDensity = hostMetrics.densityDpi.takeIf { it > 0 } ?: DENSITY_STANDARD
            // CompatibilityInfo computes applicationDensityInvertedScale as
            // dens / DENSITY_DEVICE_STABLE; choose dens so that multiplying
            // the real display density yields the guest density.
            val dens = if (stable > 0) {
                (densityDpi.toDouble() * stable / displayDensity + 0.5).toInt()
            } else {
                densityDpi
            }
            val constructor = type.getDeclaredConstructor(
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                Float::class.javaPrimitiveType,
                Float::class.javaPrimitiveType,
            )
            constructor.isAccessible = true
            // Private AOSP flags: SCALING_REQUIRED | NEVER_NEEDS_COMPAT.
            val flags = COMPAT_SCALING_REQUIRED or COMPAT_NEVER_NEEDS_COMPAT
            constructor.newInstance(flags, dens, 1f, 1f)
        }.onFailure { ArmbatLog.w(TAG, "guest compatibility info: $it") }.getOrNull()

    /** The virtual screen a guest draws into, in its own pixels and density. */
    data class Screen(val width: Int, val height: Int, val densityDpi: Int)

    private const val TAG = "Armbat"
    private const val COMPAT_SCALING_REQUIRED = 1
    private const val COMPAT_NEVER_NEEDS_COMPAT = 4
    private const val DENSITY_STANDARD = 160

    /**
     * Draws an archive's launcher icon into a cached PNG and returns the file.
     *
     * The icon is a resource id, and no installed package exists to resolve it,
     * so it is decoded through the archive's own Resources and flattened onto a
     * bitmap: adaptive icons (foreground + background layers, v26+) draw the same
     * way the launcher draws them. The result is cached by package and version,
     * because a library refresh reads every archive and only the icon read is
     * expensive. Missing or undecodable icons return null and the caller falls
     * back to a letter.
     */
    fun icon(context: Context, apkPath: String, iconRes: Int, key: String): File? {
        val cacheDir = File(context.filesDir, "icons")
        val cached = File(cacheDir, key)
        if (cached.isFile && cached.length() > 0) return cached

        val bitmap = rendered(context, apkPath, iconRes) ?: archived(apkPath) ?: return null

        return runCatching {
            cacheDir.mkdirs()
            val staging = File(cacheDir, "$key.tmp")
            FileOutputStream(staging).use { out ->
                bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
            }
            bitmap.recycle()
            if (!staging.renameTo(cached)) {
                staging.copyTo(cached, overwrite = true)
                staging.delete()
            }
            cached
        }.getOrNull()
    }

    /** The icon as the archive's own resource table draws it. */
    private fun rendered(context: Context, apkPath: String, iconRes: Int): Bitmap? {
        if (iconRes == 0) return null
        return runCatching {
            val drawable = of(context, apkPath, localized = false)?.getDrawable(iconRes, null)
                ?: return null
            val bitmap = Bitmap.createBitmap(ICON_PIXELS, ICON_PIXELS, Bitmap.Config.ARGB_8888)
            drawable.setBounds(0, 0, ICON_PIXELS, ICON_PIXELS)
            drawable.draw(Canvas(bitmap))
            bitmap
        }.getOrNull()
    }

    /**
     * The launcher bitmap taken straight out of the archive.
     *
     * Some archives carry an icon the resource table does not hand out to an
     * uninstalled package -- an adaptive icon whose layers resolve to nothing,
     * or a table that answers the id with a drawable that paints no pixels.
     * The mipmap files themselves are still in the zip, so the densest one is
     * what the launcher would have shown. A transparent or odd result is
     * preferable to a letter: the tile then looks like the application.
     */
    private fun archived(apkPath: String): Bitmap? = runCatching {
        ZipFile(apkPath).use { zip ->
            val best = zip.entries().asSequence()
                .filter { ICON_ENTRY.matches(it.name) }
                .maxWithOrNull(compareBy<ZipEntry> { densityOf(it.name) }.thenBy { it.size })
                ?: return@use null
            val source = zip.getInputStream(best).use { BitmapFactory.decodeStream(it) }
                ?: return@use null
            if (source.width <= ICON_PIXELS && source.height <= ICON_PIXELS) {
                return@use source
            }
            Bitmap.createScaledBitmap(source, ICON_PIXELS, ICON_PIXELS, true)
                .also { source.recycle() }
        }
    }.getOrNull()

    /** How dense the mipmap folder an entry lives in is. */
    private fun densityOf(name: String): Int = when {
        name.contains("xxxhdpi") -> 640
        name.contains("xxhdpi") -> 480
        name.contains("xhdpi") -> 320
        name.contains("hdpi") -> 240
        name.contains("mdpi") -> 160
        else -> 120
    }

    private val ICON_ENTRY = Regex(
        "res/mipmap-(ldpi|mdpi|hdpi|xhdpi|xxhdpi|xxxhdpi)[^/]*/" +
            ".*(ic_launcher|icon|launcher).*\\.(png|webp)$",
        RegexOption.IGNORE_CASE,
    )
}
