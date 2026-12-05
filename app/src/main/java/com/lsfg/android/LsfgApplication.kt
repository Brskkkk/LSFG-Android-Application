package com.lsfg.android

import android.app.Application
import com.lsfg.android.session.CrashReporter
import com.lsfg.android.session.GpuDriverManager
import com.lsfg.android.session.LsfgLog

class LsfgApplication : Application() {
    override fun onCreate() {
        super.onCreate()
        // LsfgLog first: pure Kotlin file-path setup, no native load.
        LsfgLog.init(this)
        // Load the custom Vulkan driver as the FIRST native-touching step —
        // before the crash reporter loads liblsfg-android.so and long before
        // any probe/session vkCreateInstance. Once stock libvulkan is mapped
        // in this process the AdrenoTools hook can never substitute a custom
        // driver (hook_impl.cpp TODO), so the hook must be installed here,
        // the earliest point an Application can run. DriverScreen restarts
        // the process after a driver pick so this always runs before any
        // Vulkan init on a fresh start.
        runCatching { GpuDriverManager.ensureLoaded(this) }
        // Crash reporter next, so native logs from the driver load above
        // (lsfg.log) and any later crash get captured.
        CrashReporter.install(this)
    }
}
