package com.lsfg.android.session

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import com.lsfg.android.prefs.LsfgPreferences
import java.io.File
import java.io.FileOutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream

/**
 * Custom Vulkan driver (Turnip etc.) via libadrenotools.
 * Files MUST live in internal storage (filesDir/gpu_drivers/active) — dlopen
 * refuses .so files on shared storage. Zip is extracted here, never copied
 * from /sdcard directly to the loader.
 */
object GpuDriverManager {
    private const val TAG = "GpuDriver"
    private const val ROOT = "gpu_drivers"
    private const val ACTIVE = "active"

    // Pure helpers (unit-testable on JVM, no Android deps)
    internal val PREFERRED = listOf(
        // v0.1.9: the Android-10 compat wrapper MUST win over the raw
        // Turnip .so when both are in the zip. libdd_turnip_android10.so
        // DT_NEEDEDs libvulkan_freedreno.so, so dlopening the wrapper pulls
        // the driver in as a dependency and the driver's UND
        // call_once@LIBC_R (etc.) resolve against the wrapper's defined
        // LIBC_R symbols. Loading the raw freedreno .so directly fails on
        // API 29 with 'cannot locate symbol "call_once"'. Tested on the
        // exact LG G7 LM-G710 / Adreno 630 / Android 10 by huner-c
        // (droiddeck-android10-turnip-compat, Vulkan 1.3.363 loaded).
        // installFromUri already copies sibling .so files, so the raw
        // driver lands next to the wrapper for the DT_NEEDED lookup.
        "libdd_turnip_android10.so",
        "libvulkan_freedreno.so", "libvulkan_adreno.so"
    )

    internal fun isSafeEntryName(name: String): Boolean {
        if (name.isEmpty()) return false
        val n = name.replace('\\', '/')
        if (n.startsWith("/") || n.contains("..")) return false
        return true
    }

    internal fun rankDriverFile(name: String): Int {
        val n = name.lowercase()
        val i = PREFERRED.indexOf(n)
        if (i >= 0) return i
        if (n == "libvulkan.so") return 3
        if (n.startsWith("vulkan.") && n.endsWith(".so")) return 4
        if (n.contains("vulkan") && n.endsWith(".so")) return 5
        if (n.endsWith(".so")) return 6
        return Int.MAX_VALUE
    }

    internal fun findDriverLib(dir: File): File? {
        if (!dir.isDirectory) return null
        return dir.walkTopDown().filter { it.isFile }
            .mapNotNull { f -> val r = rankDriverFile(f.name); if (r != Int.MAX_VALUE) f to r else null }
            .sortedWith(compareBy({ it.second }, { it.first.name }))
            .firstOrNull()?.first
    }

    fun rootDir(ctx: Context): File = File(ctx.filesDir, ROOT)
    fun activeDir(ctx: Context): File = File(rootDir(ctx), ACTIVE)

    fun statusText(ctx: Context): String {
        val prefs = LsfgPreferences(ctx)
        val lib = prefs.load().customDriverLibName
        val file = findDriverLib(activeDir(ctx))
        return when {
            lib == null -> "Stock driver (system)"
            file != null -> "Custom: ${file.name} (${file.length() / 1024} KB) from ${prefs.load().customDriverZipName ?: "zip"}"
            else -> "Custom driver configured ($lib) but file missing — re-pick the zip, or reset to stock"
        }
    }

    /** Extract a driver zip (or bare .so) picked via SAF into internal storage. Returns lib file name. */
    fun installFromUri(ctx: Context, uri: Uri): Result<String> = runCatching {
        val resolver = ctx.contentResolver
        val displayName = resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use {
            if (it.moveToFirst()) it.getString(0) else null
        } ?: "driver.zip"
        val root = rootDir(ctx); root.mkdirs()
        val tmp = File(root, "tmp_extract"); tmp.deleteRecursively(); tmp.mkdirs()
        val lower = displayName.lowercase()
        if (lower.endsWith(".so")) {
            resolver.openInputStream(uri)!!.use { ins ->
                FileOutputStream(File(tmp, displayName)).use { out -> ins.copyTo(out) }
            }
        } else {
            resolver.openInputStream(uri)!!.use { ins ->
                ZipInputStream(ins).use { zip ->
                    var entry: ZipEntry? = zip.nextEntry
                    var count = 0
                    while (entry != null) {
                        if (++count > 200) error("Zip has too many entries")
                        val name = entry.name
                        if (!isSafeEntryName(name)) { LsfgLog.w(TAG, "Skipping unsafe zip entry: $name"); }
                        else if (!entry.isDirectory) {
                            val out = File(tmp, File(name).name) // flatten: driver zips nest lib/ dirs
                            if (!out.canonicalPath.startsWith(tmp.canonicalPath)) error("Zip entry escapes folder: $name")
                            out.parentFile?.mkdirs()
                            FileOutputStream(out).use { o -> zip.copyTo(o) }
                            LsfgLog.i(TAG, "Extracted $name -> ${out.name} (${out.length()} bytes)")
                        }
                        zip.closeEntry(); entry = zip.nextEntry
                    }
                }
            }
        }
        val lib = findDriverLib(tmp) ?: error("No Vulkan driver .so found in $displayName. Expected e.g. libdd_turnip_android10.so (Android 10 compat wrapper), libvulkan_freedreno.so (Turnip) or vulkan.ad*.so. Found: " + tmp.listFiles()?.joinToString(",") { it.name })
        val active = activeDir(ctx); active.deleteRecursively(); active.mkdirs()
        val dest = File(active, lib.name)
        lib.copyTo(dest, overwrite = true)
        // Also copy any sibling .so the driver may need (e.g. libvulkan_adreno etc.)
        tmp.listFiles()?.filter { it.isFile && it.name.endsWith(".so") && it.name != lib.name }?.forEach { it.copyTo(File(active, it.name), overwrite = true) }
        tmp.deleteRecursively()
        LsfgPreferences(ctx).setCustomDriver(dest.name, displayName)
        LsfgLog.i(TAG, "Installed custom driver ${dest.name} from $displayName")
        dest.name
    }

    fun clear(ctx: Context) {
        activeDir(ctx).deleteRecursively()
        LsfgPreferences(ctx).clearCustomDriver()
        LsfgLog.i(TAG, "Custom driver cleared — stock driver will be used on next start")
    }

    /** Latest hook_impl log section (filesDir/hook_impl.log), for in-app diagnosis. Empty if the hook never ran. */
    fun hookLogText(ctx: Context): String {
        val f = File(ctx.filesDir, "hook_impl.log")
        if (!f.exists() || f.length() == 0L) return ""
        val text = runCatching { f.readText() }.getOrDefault("")
        val lastAttempt = text.lastIndexOf("=== attempt")
        val latest = if (lastAttempt >= 0) text.substring(lastAttempt) else text
        return (if (latest.length > 2000) latest.takeLast(2000) else latest).trim()
    }

    /** Classifies the hook outcome from hook_impl.log: (a) stock pre-loaded / no namespace, (b) driver dlopen failed, (c) driver loaded but GPU still reports Qualcomm. */
    fun hookCase(ctx: Context): String {
        val log = hookLogText(ctx)
        if (log.isBlank()) return "No hook log yet — the app restarts itself after a driver pick; the hook log appears after the fresh start."
        val t = log.lowercase()
        return when {
            "failed to load custom driver" in t -> "Case (b): the hook tried to dlopen the driver .so and the load failed — this driver build is incompatible with this phone, or corrupt. The exact dlerror is in the hook_impl.log excerpt below."
            "namespace not supplied" in t -> "Case (a): the Vulkan loader did not supply a linker namespace, so the hook fell back to stock. Restarting the app should let the hook install before any Vulkan init."
            "loading custom driver" in t -> "Case (c): the hook loaded the driver .so, yet the GPU still reports the Qualcomm stock driver (see lsfg.log VERIFY line) — the driver loaded but did not take over the loader."
            "hook_android_dlopen_ext" in t -> "The hook ran but fell back to stock — see the hook_impl.log excerpt below and the lsfg.log VERIFY line."
            else -> "Hook log present but no Vulkan load seen — the loader never reached the hook (no vkCreateInstance yet in this process)."
        }
    }

    /** Call at app start + before initContext. Returns native status string. */
    fun ensureLoaded(ctx: Context): String {
        val prefs = LsfgPreferences(ctx)
        val libName = prefs.load().customDriverLibName ?: return runCatching { NativeBridge.getDriverStatus() }.getOrDefault("STOCK")
        val dir = activeDir(ctx)
        val lib = findDriverLib(dir)
        if (lib == null) {
            val msg = "Custom driver file missing in ${dir.absolutePath} — falling back to stock"
            LsfgLog.e(TAG, msg); return "ERROR: $msg. Falling back to stock driver."
        }
        val hookDir = ctx.applicationInfo.nativeLibraryDir ?: ""
        // Point the hook's log relay at filesDir/hook_impl.log and mark the
        // attempt, so 'hook failed' reasons land where the app can show them
        // (logcat is unreadable on-device).
        runCatching {
            val hookLog = File(ctx.filesDir, "hook_impl.log")
            val stamp = java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.US).format(java.util.Date())
            hookLog.appendText("\n=== attempt $stamp driver=${lib.name} ===\n")
            NativeBridge.setHookLogPath(hookLog.absolutePath)
        }
        val result = runCatching { NativeBridge.loadCustomDriver(hookDir, dir.absolutePath, lib.name) }
            .getOrDefault("ERROR: NativeBridge.loadCustomDriver threw")
        LsfgLog.i(TAG, "loadCustomDriver -> $result")
        return result
    }
}
