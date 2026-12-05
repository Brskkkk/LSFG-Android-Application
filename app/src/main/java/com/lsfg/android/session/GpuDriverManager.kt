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
        if (n == "libvulkan.so") return 2
        if (n.startsWith("vulkan.") && n.endsWith(".so")) return 3
        if (n.contains("vulkan") && n.endsWith(".so")) return 4
        if (n.endsWith(".so")) return 5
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
        val lib = findDriverLib(tmp) ?: error("No Vulkan driver .so found in $displayName. Expected e.g. libvulkan_freedreno.so (Turnip) or vulkan.ad*.so. Found: " + tmp.listFiles()?.joinToString(",") { it.name })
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
        val result = runCatching { NativeBridge.loadCustomDriver(hookDir, dir.absolutePath, lib.name) }
            .getOrDefault("ERROR: NativeBridge.loadCustomDriver threw")
        LsfgLog.i(TAG, "loadCustomDriver -> $result")
        return result
    }
}
