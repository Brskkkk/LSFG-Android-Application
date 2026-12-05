#pragma once
// Custom Vulkan driver loading via libadrenotools (bylaws/libadrenotools).
//
// Sequence (Vulkan-only app, matches AdrenoToolsTest + NocturneRecomp):
//   1. adrenotools_open_libvulkan(RTLD_NOW|RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM,
//        tmp=nullptr, hookLibDir=nativeLibraryDir, customDriverDir, customDriverName,
//        nullptr, nullptr)  -- BEFORE any vkCreateInstance / volkInitialize
//   2. dlsym(handle, "vkGetInstanceProcAddr")
//   3. volkInitializeCustom(that handler)  -- makes volk skip the system loader,
//      so every later volkLoadInstance/volkLoadDevice resolves through the
//      custom driver. Framegen's Instance() calls volkInitialize() again, so
//      it is patched (lsfg-vk-android) to call volkInitializeCustom() with the
//      handler we register via LSFG::Core::setCustomVkGetInstanceProcAddr().
//   4. Only then vkCreateInstance().
//
// If step 1/2 fails we log the real dlerror + a plain-English reason and fall
// back to the stock driver (volkInitialize), so LSFG still runs. A custom
// driver once loaded in a process cannot be unloaded: reset-to-stock means
// "clear prefs/files, next process start uses stock" (UI says so).
#include <string>
#include <volk.h>

namespace lsfg_android {

// Set the file the AdrenoTools hook_impl mirrors its log to
// (filesDir/hook_impl.log). Must be set before load_custom_vulkan_driver so
// the hook records its 'hook failed' reasons (case a/b/c diagnosis) where
// the app can show them.
void set_hook_log_path(const std::string &path);
// Non-empty when stock libvulkan was already mapped in this process before
// the hook was installed (case a) — included in the driver status text.
std::string custom_driver_preload_note();

// Load a custom driver previously extracted to driverDir/driverName.
// hookLibDir MUST be ApplicationInfo.nativeLibraryDir (contains
// libmain_hook.so / libhook_impl.so) and useLegacyPackaging must be true.
// Returns true on success. On failure errorOut gets the reason and the
// caller must fall back to stock. Idempotent: a second call for the same
// driver just re-applies volkInitializeCustom().
bool load_custom_vulkan_driver(const std::string &hookLibDir,
                               const std::string &driverDir,
                               const std::string &driverName,
                               std::string &errorOut);

bool is_custom_driver_active();
// Human-readable verification (GPU name, driverName, API, timeline) — empty until
// load_custom_vulkan_driver has verified Turnip/Mesa is really the active driver.
std::string custom_driver_verification();
std::string active_custom_driver_name();
std::string custom_driver_last_error();

// Use instead of volkInitialize() everywhere in the app. v0.1.5 contract:
// STOCK FALLBACK is primary — extraction/probe/session MUST work on the
// system Vulkan 1.1 driver whenever no custom driver is VERIFIED. A failed
// custom attempt never poisons this path (volk is reset to stock on failure).
// The loud "custom claimed but not active" error is reported via
// load_custom_vulkan_driver()/getDriverStatus(), never by failing the probe.
VkResult ensure_volk_initialized();

} // namespace lsfg_android
