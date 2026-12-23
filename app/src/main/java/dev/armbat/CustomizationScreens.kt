package dev.armbat

import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.launch

/**
 * Picker for the built-in themes.
 *
 * Every theme is a palette plus a default wallpaper; adding one to
 * [ArmbatThemes.all] makes it appear here without touching this screen.
 */
@Composable
fun ThemePickerScreen(
    currentThemeId: String,
    onPick: (String) -> Unit,
    onBack: () -> Unit,
) {
    val palette = LocalArmbatTheme.current.palette
    Column(Modifier.fillMaxSize().background(palette.background)) {
        HoloHeader(stringResource(R.string.theme), onBack)
        Column(Modifier.weight(1f).verticalScroll(rememberScrollState())) {
            for (theme in ArmbatThemes.all) {
                ThemeOption(
                    theme = theme,
                    selected = theme.id == currentThemeId,
                    onClick = { onPick(theme.id) },
                )
                Box(Modifier.fillMaxWidth().height(1.dp).background(palette.divider))
            }
        }
    }
}

@Composable
private fun ThemeOption(
    theme: ArmbatTheme,
    selected: Boolean,
    onClick: () -> Unit,
) {
    val palette = LocalArmbatTheme.current.palette
    Row(
        Modifier
            .fillMaxWidth()
            .kitKatClickable(onClick = onClick)
            .padding(16.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        ThemePreview(theme)
        Spacer(Modifier.width(16.dp))
        Column(Modifier.weight(1f)) {
            Text(
                stringResource(theme.name),
                color = palette.textPrimary,
                fontSize = 18.sp,
            )
            Spacer(Modifier.height(2.dp))
            Text(
                stringResource(theme.summary),
                color = palette.textSecondary,
                fontSize = 13.sp,
            )
        }
        Spacer(Modifier.width(12.dp))
        Image(
            painter = painterResource(
                if (selected) R.drawable.btn_radio_on_holo_dark
                else R.drawable.btn_radio_off_holo_dark,
            ),
            contentDescription = null,
            modifier = Modifier.size(32.dp),
        )
    }
}

/** A miniature Holo window drawn in the theme's own colors. */
@Composable
private fun ThemePreview(theme: ArmbatTheme) {
    val palette = theme.palette
    val wallpaper = ArmbatWallpapers.byId(theme.defaultWallpaperId)?.visual
        ?: ArmbatWallpapers.builtIn.first().visual
    Box(
        Modifier
            .size(96.dp, 72.dp)
            .background(palette.background)
            .border(1.dp, palette.divider),
    ) {
        WallpaperArtwork(wallpaper, Modifier.fillMaxSize())
        Column(Modifier.fillMaxSize()) {
            Box(Modifier.fillMaxWidth().height(6.dp).background(palette.statusBar))
            Box(
                Modifier
                    .fillMaxWidth()
                    .height(16.dp)
                    .background(palette.surface),
            ) {
                Box(
                    Modifier
                        .align(Alignment.BottomStart)
                        .fillMaxWidth()
                        .height(2.dp)
                        .background(palette.accent),
                )
            }
            Box(Modifier.weight(1f).fillMaxWidth()) {
                Box(
                    Modifier
                        .align(Alignment.BottomEnd)
                        .padding(6.dp)
                        .size(30.dp, 12.dp)
                        .background(palette.buttonFill)
                        .border(1.dp, palette.buttonRule),
                )
            }
            Box(Modifier.fillMaxWidth().height(12.dp).background(palette.navigationBar))
        }
    }
}

/**
 * The Android 4.4 wallpaper picker: preview filling the screen, a translucent
 * action bar with "Set wallpaper" on top, and a strip of wallpaper tiles with
 * the two KitKat shadow rules along the bottom.
 *
 * The custom pick is staged in the app's private files while it is being
 * previewed, so Back never changes the applied wallpaper.
 */
@Composable
fun WallpaperPickerScreen(
    choice: WallpaperChoice,
    onApply: (WallpaperChoice) -> Unit,
    onBack: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val theme = LocalArmbatTheme.current
    val existingCustom = remember(context) {
        UiCustomization.customWallpaper(context).takeIf { it.isFile }?.absolutePath
    }
    val initial = remember(choice, theme.id) {
        resolvedWallpaper(theme, choice, context)
    }
    var selectedBuiltIn by remember {
        mutableStateOf(if (initial.id == "custom") null else initial.id)
    }
    var useCustom by remember {
        mutableStateOf(initial.id == "custom" && existingCustom != null)
    }
    var stagedPath by remember { mutableStateOf<String?>(null) }

    val pickLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.GetContent(),
    ) { uri ->
        if (uri != null) {
            scope.launch {
                if (UiCustomization.stageWallpaper(context, uri)) {
                    stagedPath = UiCustomization.stagedWallpaper(context).absolutePath
                    useCustom = true
                    selectedBuiltIn = null
                }
            }
        }
    }

    fun discardAndClose() {
        UiCustomization.discardStagedWallpaper(context)
        onBack()
    }

    fun apply() {
        if (useCustom) {
            if (stagedPath != null) {
                if (UiCustomization.commitStagedWallpaper(context)) {
                    onApply(WallpaperChoice.Custom)
                }
            } else if (existingCustom != null) {
                UiCustomization.discardStagedWallpaper(context)
                onApply(WallpaperChoice.Custom)
            }
        } else {
            val id = selectedBuiltIn ?: theme.defaultWallpaperId
            UiCustomization.discardStagedWallpaper(context)
            onApply(WallpaperChoice.BuiltIn(id))
        }
    }

    BackHandler { discardAndClose() }
    // The shell's own navigation bar can leave this screen without Back;
    // dropping the staged preview here keeps that path from leaving a file.
    DisposableEffect(Unit) {
        onDispose { UiCustomization.discardStagedWallpaper(context) }
    }

    val themeDefault = resolvedWallpaper(theme, WallpaperChoice.Default, context)
    val customPath = stagedPath ?: existingCustom
    val previewVisual = if (useCustom && customPath != null) {
        WallpaperVisual.File(customPath)
    } else {
        selectedBuiltIn?.let { ArmbatWallpapers.byId(it)?.visual } ?: themeDefault.visual
    }
    val shadowTop = rememberNinePatch(R.drawable.tile_shadow_top)
    val shadowBottom = rememberNinePatch(R.drawable.tile_shadow_bottom)

    Box(Modifier.fillMaxSize()) {
        WallpaperArtwork(previewVisual, Modifier.fillMaxSize())

        Column(Modifier.fillMaxSize()) {
            Row(
                Modifier
                    .fillMaxWidth()
                    .height(48.dp)
                    .background(Color(0x88000000))
                    .kitKatClickable(onClick = { apply() })
                    .padding(start = 16.dp, end = 20.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Image(
                    painter = painterResource(R.drawable.ic_actionbar_accept),
                    contentDescription = null,
                    modifier = Modifier.size(24.dp),
                )
                Spacer(Modifier.width(8.dp))
                Text(
                    stringResource(R.string.wallpaper_set),
                    color = Color.White,
                    fontSize = 14.sp,
                )
            }

            Spacer(Modifier.weight(1f))

            Box(
                Modifier
                    .fillMaxWidth()
                    .height(2.dp)
                    .ninePatchBackground(shadowTop),
            )
            Row(
                Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.Start,
            ) {
                for (tile in ArmbatWallpapers.builtIn) {
                    WallpaperTile(
                        selected = !useCustom && selectedBuiltIn == tile.id,
                        onClick = {
                            selectedBuiltIn = tile.id
                            useCustom = false
                        },
                    ) {
                        WallpaperArtwork(tile.visual, Modifier.fillMaxSize())
                    }
                }
                if (customPath != null) {
                    WallpaperTile(
                        selected = useCustom,
                        onClick = {
                            useCustom = true
                            selectedBuiltIn = null
                        },
                    ) {
                        WallpaperArtwork(
                            WallpaperVisual.File(customPath),
                            Modifier.fillMaxSize(),
                        )
                    }
                }
                WallpaperPickImageTile(
                    onClick = { pickLauncher.launch("image/*") },
                )
            }
            Box(
                Modifier
                    .fillMaxWidth()
                    .height(2.dp)
                    .ninePatchBackground(shadowBottom),
            )
        }
    }
}

@Composable
private fun WallpaperTile(
    selected: Boolean,
    onClick: () -> Unit,
    content: @Composable () -> Unit,
) {
    val interaction = remember { MutableInteractionSource() }
    val pressed by interaction.collectIsPressedAsState()
    val selectedPatch = rememberNinePatch(R.drawable.tile_picker_selected)
    val pressedPatch = rememberNinePatch(R.drawable.tile_picker_pressed)
    Box(
        Modifier
            .size(106.5.dp, 94.5.dp)
            .background(Color(0x66000000))
            .clickable(
                interactionSource = interaction,
                indication = null,
                onClick = withTouchSound(onClick),
            ),
    ) {
        content()
        if (selected) {
            Box(Modifier.fillMaxSize().ninePatchBackground(selectedPatch))
        } else if (pressed) {
            Box(Modifier.fillMaxSize().ninePatchBackground(pressedPatch))
        }
    }
}

@Composable
private fun WallpaperPickImageTile(onClick: () -> Unit) {
    Box(
        Modifier
            .size(106.5.dp, 94.5.dp)
            .background(Color(0x66000000))
            .kitKatClickable(onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Column(
            Modifier.padding(horizontal = 4.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Image(
                painter = painterResource(R.drawable.ic_images),
                contentDescription = null,
                modifier = Modifier.size(32.dp),
            )
            Spacer(Modifier.height(4.dp))
            Text(
                stringResource(R.string.wallpaper_pick_image),
                color = Color.White,
                fontSize = 12.sp,
                textAlign = TextAlign.Center,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}
