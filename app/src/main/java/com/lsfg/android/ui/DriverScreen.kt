package com.lsfg.android.ui

import android.net.Uri
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Error
import androidx.compose.material.icons.filled.FileOpen
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.Button
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.navigation.NavHostController
import com.lsfg.android.prefs.LsfgPreferences
import com.lsfg.android.session.GpuDriverManager
import com.lsfg.android.session.LsfgLog
import com.lsfg.android.session.NativeBridge
import androidx.compose.material3.Icon
import com.lsfg.android.ui.components.IconBadge
import com.lsfg.android.ui.components.LsfgCard
import com.lsfg.android.ui.components.LsfgSecondaryButton
import com.lsfg.android.ui.components.LsfgTopBar
import com.lsfg.android.ui.theme.LsfgPrimary
import com.lsfg.android.ui.theme.LsfgStatusGood
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

@Composable
fun DriverScreen(nav: NavHostController) {
    val ctx = LocalContext.current
    val prefs = remember { LsfgPreferences(ctx) }
    val state by produceConfigState(prefs).collectAsState()
    val scope = rememberCoroutineScope()
    var busy by remember { mutableStateOf(false) }
    var message by remember { mutableStateOf<String?>(null) }
    var isError by remember { mutableStateOf(false) }
    var nativeStatus by remember { mutableStateOf(runCatching { NativeBridge.getDriverStatus() }.getOrDefault("STOCK")) }

    fun refreshNative() { nativeStatus = runCatching { NativeBridge.getDriverStatus() }.getOrDefault("STOCK") }

    val picker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        runCatching { ctx.contentResolver.takePersistableUriPermission(uri, android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION) }
        busy = true; message = null; isError = false
        scope.launch {
            val result = withContext(Dispatchers.IO) { GpuDriverManager.installFromUri(ctx, uri) }
            result.onSuccess { lib ->
                refreshConfigState(prefs)
                // Do NOT call ensureLoaded() mid-process: if probe/session already ran, stock Vulkan is resident
                // and AdrenoTools cannot substitute. Tell the user to restart; the next launch loads at startup.
                message = "Installed $lib. Now FORCE-CLOSE the app completely and reopen — the custom driver loads at startup before any Vulkan init. (If you stay in this process, the stock driver stays active.)"
                isError = false
            }.onFailure { e ->
                message = "Failed: ${e.message}\nStock driver will still be used."
                isError = true
            }
            busy = false
        }
    }

    Column(
        modifier = Modifier.fillMaxSize().verticalScroll(rememberScrollState()).statusBarsPadding().padding(horizontal = 20.dp).padding(bottom = 32.dp),
        verticalArrangement = Arrangement.spacedBy(16.dp),
    ) {
        LsfgTopBar(title = "Load Vulkan Driver (AdrenoTools)", onBack = { nav.popBackStack() })

        LsfgCard(accent = state.customDriverLibName != null) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                IconBadge(icon = if (state.customDriverLibName != null) Icons.Filled.CheckCircle else Icons.Filled.Memory,
                    tint = if (state.customDriverLibName != null) LsfgStatusGood else MaterialTheme.colorScheme.onSurfaceVariant, size = 48.dp)
                Spacer(Modifier.size(14.dp))
                Column(modifier = Modifier.weight(1f)) {
                    Text(text = GpuDriverManager.statusText(ctx), style = MaterialTheme.typography.titleMedium, color = MaterialTheme.colorScheme.onSurface)
                    Spacer(Modifier.height(2.dp))
                    Text(text = "Native now: $nativeStatus", style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
                }
            }
            Spacer(Modifier.height(12.dp))
            Text(
                text = "For old Adreno phones (e.g. Adreno 630) pick a Turnip/Mesa driver zip built for your GPU + Android version. The zip is extracted to private storage and loaded with AdrenoTools before Vulkan starts. If it fails, LSFG falls back to the stock driver and shows the error above — check logcat tag lsfg-adreno-driver.",
                style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            if (busy) {
                Spacer(Modifier.height(12.dp))
                Text("Extracting driver…", style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
                Spacer(Modifier.height(8.dp))
                LinearProgressIndicator(color = LsfgPrimary, trackColor = MaterialTheme.colorScheme.surfaceContainerHighest, modifier = Modifier.fillMaxWidth())
            }
            if (message != null) {
                Spacer(Modifier.height(12.dp))
                Row(verticalAlignment = Alignment.Top) {
                    if (isError) IconBadge(icon = Icons.Filled.Error, tint = MaterialTheme.colorScheme.error, size = 20.dp)
                    Spacer(Modifier.size(8.dp))
                    Text(text = message!!, color = if (isError) MaterialTheme.colorScheme.error else LsfgStatusGood, style = MaterialTheme.typography.bodySmall)
                }
            }
        }

        Button(onClick = { picker.launch(arrayOf("application/zip", "application/octet-stream", "*/*")) }, enabled = !busy, modifier = Modifier.fillMaxWidth()) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(imageVector = Icons.Filled.FileOpen, contentDescription = null, tint = MaterialTheme.colorScheme.onPrimary)
                Spacer(Modifier.size(8.dp)); Text("Pick driver zip (.zip) or .so")
            }
        }
        LsfgSecondaryButton(
            text = "Remove custom driver (use stock)",
            onClick = {
                GpuDriverManager.clear(ctx); refreshConfigState(prefs); refreshNative()
                message = "Removed. Stock driver will be used — restart the app if you already loaded a custom driver in this process (a loaded driver cannot be unloaded)."
                isError = false
            },
            leadingIcon = Icons.Filled.Refresh, modifier = Modifier.fillMaxWidth(),
        )
        LsfgSecondaryButton(
            text = "Re-check native driver status",
            onClick = { refreshNative(); message = "Native now: $nativeStatus"; isError = nativeStatus.contains("failed", true) },
            leadingIcon = Icons.Filled.Refresh, modifier = Modifier.fillMaxWidth(),
        )
        Text(
            text = "Tip for Adreno 630 (LM-G710, Android 10), in order: 1) your Mr Purple T30 zip (vulkan.purple.so) — FauxVkDB shows the Mr Purple line gives Vulkan 1.4 + timeline semaphore on 630, so retry it first after this fix; 2) a standard Turnip libvulkan_freedreno.so zip (Banners-Turnip, whitebelyash/AdrenoToolsDrivers, or faux123 v1.2.10 — note faux123 v1.2.10 needs Android 11+ (minSdk 30), so on Android 10 prefer T30 or Banners-Turnip); 3) WinNative WN-Turnip. The loader accepts vulkan.purple.so and libvulkan_freedreno.so. Success looks like: logcat lsfg-adreno-driver VERIFY PASSED + Using GPU with API 1.3+ and timeline YES — never just loadCustomDriver OK.",
            style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}
