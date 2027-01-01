package dev.armbat

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.text.DateFormat
import java.util.Date
import java.util.Locale

/** The microG screen for the optional user-started download. */
@Composable
fun MicroGScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var installed by remember { mutableStateOf(MicroGComponents.installed(context)) }
    var downloading by remember { mutableStateOf(MicroGComponents.hasPending(context)) }
    var progress by remember { mutableStateOf(0) }
    var error by remember { mutableStateOf<String?>(null) }
    var showConsent by remember { mutableStateOf(false) }
    var showDelete by remember { mutableStateOf(false) }
    var deleting by remember { mutableStateOf(false) }
    var pollKey by remember { mutableStateOf(0) }

    BackHandler(enabled = showDelete) { showDelete = false }
    BackHandler(enabled = showConsent) { showConsent = false }

    LaunchedEffect(pollKey) {
        while (true) {
            when (val state = MicroGComponents.pollDownload(context)) {
                is MicroGComponents.DownloadState.Idle -> {
                    downloading = false
                    installed = MicroGComponents.installed(context)
                    break
                }
                is MicroGComponents.DownloadState.Running -> {
                    downloading = true
                    progress = state.percent
                    error = null
                }
                is MicroGComponents.DownloadState.Failed -> {
                    downloading = false
                    progress = 0
                    error = state.message
                    installed = MicroGComponents.installed(context)
                    break
                }
                is MicroGComponents.DownloadState.Ready -> {
                    downloading = false
                    progress = 0
                    error = null
                    installed = state.installed
                    break
                }
            }
            delay(300)
        }
    }

    val startDownload: () -> Unit = {
        if (!downloading) {
            downloading = true
            progress = 0
            error = null
            scope.launch {
                try {
                    MicroGComponents.startDownload(context)
                    pollKey++
                } catch (failure: Exception) {
                    downloading = false
                    progress = 0
                    error = failure.message ?: failure.javaClass.simpleName
                    installed = MicroGComponents.installed(context)
                }
            }
        }
    }

    Box(Modifier.fillMaxSize().background(HoloBlack)) {
        Column(Modifier.fillMaxSize()) {
            HoloHeader("microG", onBack)
            Column(
                Modifier
                    .weight(1f)
                    .verticalScroll(rememberScrollState())
                    .padding(16.dp),
            ) {
                Text(
                    stringResource(R.string.microg_title),
                    color = HoloText,
                    fontSize = UiTextSize,
                )
                Spacer(Modifier.height(8.dp))
                Text(
                    stringResource(R.string.microg_summary),
                    color = HoloDim,
                    fontSize = UiTextSize,
                    lineHeight = UiLineHeight,
                )
                Spacer(Modifier.height(18.dp))

                val current = installed
                if (downloading) {
                    Text(
                        stringResource(R.string.microg_downloading, progress),
                        color = HoloBlue,
                        fontSize = UiTextSize,
                    )
                    Spacer(Modifier.height(10.dp))
                    KitKatProgressBar(
                        progress = progress / 100f,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    Spacer(Modifier.height(16.dp))
                    MicroGActionButton(
                        label = stringResource(R.string.cancel),
                        enabled = true,
                        modifier = Modifier.fillMaxWidth(),
                        onClick = {
                            scope.launch {
                                try {
                                    MicroGComponents.cancelDownload(context)
                                } catch (failure: Exception) {
                                    error = failure.message ?: failure.javaClass.simpleName
                                } finally {
                                    downloading = false
                                    progress = 0
                                    installed = MicroGComponents.installed(context)
                                    pollKey++
                                }
                            }
                        },
                    )
                    Spacer(Modifier.height(18.dp))
                }

                if (current != null) {
                    MicroGSectionLabel(stringResource(R.string.microg_installation_label))
                    MicroGInfoRow(
                        stringResource(R.string.microg_version_label),
                        current.version,
                    )
                    MicroGInfoRow(
                        stringResource(R.string.microg_source_label),
                        sourceName(current.source),
                    )
                    MicroGInfoRow(
                        stringResource(R.string.microg_size_label),
                        formatBytes(current.bytes),
                    )
                    formatInstalledAt(current.installedAt)?.let { date ->
                        MicroGInfoRow(
                            stringResource(R.string.microg_installed_date_label),
                            date,
                        )
                    }
                    Spacer(Modifier.height(8.dp))
                    Text(
                        stringResource(
                            if (current.recommended) {
                                R.string.microg_recommended_ok
                            } else {
                                R.string.microg_recommended_diff
                            },
                            MicroGComponents.VERSION,
                        ),
                        color = if (current.recommended) HoloDim else HoloBlue,
                        fontSize = UiTextSize,
                        lineHeight = UiLineHeight,
                    )
                    if (!downloading) {
                        error?.let { failure ->
                            Spacer(Modifier.height(10.dp))
                            Text(
                                stringResource(R.string.microg_failed, failure),
                                color = HoloText,
                                fontSize = UiTextSize,
                                lineHeight = UiLineHeight,
                            )
                        }
                    }
                    Spacer(Modifier.height(18.dp))
                    MicroGSectionLabel(stringResource(R.string.microg_components_label))
                    MicroGComponentRow(
                        name = "GmsCore",
                        packageName = MicroGComponents.GMS.packageName,
                        role = stringResource(R.string.microg_gmscore_role),
                        state = stringResource(R.string.microg_component_present),
                        present = true,
                        version = current.gmsVersion,
                    )
                    val fakeStorePresent = current.vending != null
                    MicroGComponentRow(
                        name = "FakeStore",
                        packageName = MicroGComponents.VENDING.packageName,
                        role = stringResource(R.string.microg_fakestore_role),
                        state = stringResource(
                            if (fakeStorePresent) {
                                R.string.microg_component_present
                            } else {
                                R.string.microg_component_absent
                            },
                        ),
                        present = fakeStorePresent,
                        version = current.vendingVersion,
                    )
                    if (!downloading) {
                        Spacer(Modifier.height(16.dp))
                        when {
                            !current.recommended -> {
                                MicroGActionButton(
                                    label = stringResource(
                                        if (error == null) {
                                            R.string.microg_install_recommended
                                        } else {
                                            R.string.microg_retry
                                        },
                                    ),
                                    enabled = !deleting,
                                    modifier = Modifier.fillMaxWidth(),
                                    onClick = { showConsent = true },
                                )
                            }
                            current.source == MicroGComponents.Source.PRIVATE -> {
                                MicroGActionButton(
                                    label = stringResource(
                                        if (deleting) {
                                            R.string.microg_deleting
                                        } else {
                                            R.string.microg_delete
                                        },
                                    ),
                                    enabled = !deleting,
                                    modifier = Modifier.fillMaxWidth(),
                                    onClick = { showDelete = true },
                                )
                            }
                        }
                    }
                } else {
                    MicroGSectionLabel(stringResource(R.string.microg_components_label))
                    MicroGComponentRow(
                        name = "GmsCore",
                        packageName = MicroGComponents.GMS.packageName,
                        role = stringResource(R.string.microg_gmscore_role),
                        state = formatBytes(MicroGComponents.GMS.size),
                    )
                    MicroGComponentRow(
                        name = "FakeStore",
                        packageName = MicroGComponents.VENDING.packageName,
                        role = stringResource(R.string.microg_fakestore_role),
                        state = formatBytes(MicroGComponents.VENDING.size),
                    )
                    Spacer(Modifier.height(12.dp))
                    MicroGInfoRow(
                        stringResource(R.string.microg_version_label),
                        MicroGComponents.VERSION,
                    )
                    MicroGInfoRow(
                        stringResource(R.string.microg_size_label),
                        stringResource(
                            R.string.microg_size_value,
                            formatBytes(MicroGComponents.totalBytes),
                        ),
                    )
                    if (!downloading) {
                        error?.let { failure ->
                            Spacer(Modifier.height(12.dp))
                            Text(
                                stringResource(R.string.microg_failed, failure),
                                color = HoloText,
                                fontSize = UiTextSize,
                                lineHeight = UiLineHeight,
                            )
                        }
                        Spacer(Modifier.height(16.dp))
                        MicroGActionButton(
                            label = stringResource(
                                if (error == null) R.string.microg_download else R.string.microg_retry,
                            ),
                            enabled = !deleting,
                            modifier = Modifier.fillMaxWidth(),
                            onClick = { showConsent = true },
                        )
                    }
                }
                Spacer(Modifier.height(20.dp))
                Text(
                    stringResource(R.string.microg_warning),
                    color = HoloText,
                    fontSize = UiTextSize,
                    lineHeight = UiLineHeight,
                )
                Spacer(Modifier.height(10.dp))
                Text(
                    stringResource(R.string.microg_footer),
                    color = HoloDim,
                    fontSize = UiTextSize,
                    lineHeight = UiLineHeight,
                )
            }
        }

        if (showConsent) {
            MicroGConsentDialog(
                confirmLabel = stringResource(
                    if (installed?.recommended == false) {
                        R.string.microg_install
                    } else {
                        R.string.microg_download
                    },
                ),
                onCancel = { showConsent = false },
                onConfirm = {
                    showConsent = false
                    startDownload()
                },
            )
        }
    }

    if (showDelete) {
        ConfirmDialog(
            title = stringResource(R.string.microg_delete_title),
            text = stringResource(R.string.microg_delete_text),
            confirm = stringResource(R.string.delete),
            onConfirm = {
                showDelete = false
                if (!deleting) {
                    deleting = true
                    scope.launch {
                        try {
                            MicroGComponents.delete(context)
                            installed = MicroGComponents.installed(context)
                            downloading = false
                            progress = 0
                            error = null
                            pollKey++
                        } catch (failure: Exception) {
                            error = failure.message ?: failure.javaClass.simpleName
                        } finally {
                            deleting = false
                        }
                    }
                }
            },
            onDismiss = { showDelete = false },
        )
    }
}

@Composable
private fun MicroGSectionLabel(text: String) {
    Text(
        text,
        color = HoloBlue,
        fontSize = UiTextSize,
        fontWeight = FontWeight.Normal,
        modifier = Modifier.padding(bottom = 6.dp),
    )
}

@Composable
private fun MicroGInfoRow(label: String, value: String) {
    Row(Modifier.fillMaxWidth().padding(vertical = 5.dp)) {
        Text(label, color = HoloDim, fontSize = UiTextSize, modifier = Modifier.width(116.dp))
        Text(value, color = HoloText, fontSize = UiTextSize, fontWeight = FontWeight.Normal)
    }
}

@Composable
private fun MicroGComponentRow(
    name: String,
    packageName: String,
    role: String,
    state: String,
    present: Boolean? = null,
    version: String? = null,
) {
    Column(Modifier.fillMaxWidth().padding(vertical = 7.dp)) {
        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            Text(name, color = HoloText, fontSize = UiTextSize, modifier = Modifier.weight(1f))
            Text(
                state,
                color = if (present == true) HoloBlue else HoloDim,
                fontSize = UiTextSize,
            )
        }
        Spacer(Modifier.height(3.dp))
        Text(
            if (version != null) "$packageName · $version" else packageName,
            color = HoloDim,
            fontSize = UiTextSize,
        )
        Text(role, color = HoloDim, fontSize = UiTextSize, lineHeight = UiLineHeight)
    }
}

@Composable
private fun MicroGActionButton(
    label: String,
    enabled: Boolean,
    modifier: Modifier = Modifier,
    onClick: () -> Unit,
) {
    Box(
        modifier
            .height(48.dp)
            .background(HoloRow)
            .border(1.dp, HoloRule)
            .kitKatClickable(enabled = enabled, onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            label.uppercase(Locale.getDefault()),
            color = if (enabled) HoloBlue else HoloDim,
            fontSize = UiTextSize,
            fontWeight = FontWeight.Bold,
        )
    }
}

@Composable
private fun MicroGConsentDialog(
    confirmLabel: String,
    onCancel: () -> Unit,
    onConfirm: () -> Unit,
) {
    Box(
        Modifier
            .fillMaxSize()
            .background(Color.Black.copy(alpha = 0.65f))
            .scrim(),
        contentAlignment = Alignment.Center,
    ) {
        Column(
            Modifier
                .width(328.dp)
                .kitKatDialog(),
        ) {
            Text(
                stringResource(R.string.microg_consent_title),
                color = HoloBlue,
                fontSize = UiTextSize,
                fontWeight = FontWeight.Normal,
                modifier = Modifier.padding(start = 20.dp, end = 20.dp, top = 18.dp, bottom = 10.dp),
            )
            Text(
                stringResource(
                    R.string.microg_consent_text,
                    formatBytes(MicroGComponents.totalBytes),
                    MicroGComponents.VERSION,
                ),
                color = HoloDim,
                fontSize = UiTextSize,
                lineHeight = UiLineHeight,
                modifier = Modifier.padding(start = 20.dp, end = 20.dp, bottom = 16.dp),
            )
            HoloDivider()
            Row(
                Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 10.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MicroGActionButton(
                    label = stringResource(R.string.cancel),
                    enabled = true,
                    modifier = Modifier.weight(1f),
                    onClick = onCancel,
                )
                MicroGActionButton(
                    label = confirmLabel,
                    enabled = true,
                    modifier = Modifier.weight(1f),
                    onClick = onConfirm,
                )
            }
        }
    }
}

@Composable
private fun sourceName(source: MicroGComponents.Source): String = stringResource(
    when (source) {
        MicroGComponents.Source.PRIVATE -> R.string.microg_source_private
        MicroGComponents.Source.DEVICE -> R.string.microg_source_device
    },
)

private fun formatInstalledAt(millis: Long): String? {
    if (millis <= 0L) return null
    return DateFormat.getDateInstance(DateFormat.MEDIUM).format(Date(millis))
}

private fun formatBytes(bytes: Long): String =
    String.format(Locale.US, "%.1f MB", bytes / 1_000_000.0)
