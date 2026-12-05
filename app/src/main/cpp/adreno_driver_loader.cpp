#include "adreno_driver_loader.hpp"
#include "crash_reporter.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <mutex>

#define LOG_TAG "lsfg-adreno-driver"
#define LOGE(...) ::lsfg_android::ring_logf(LOG_TAG, ANDROID_LOG_ERROR, __VA_ARGS__)
#define LOGI(...) ::lsfg_android::ring_logf(LOG_TAG, ANDROID_LOG_INFO,  __VA_ARGS__)
#define LOGW(...) ::lsfg_android::ring_logf(LOG_TAG, ANDROID_LOG_WARN,  __VA_ARGS__)

namespace LSFG::Core {
void setCustomVkGetInstanceProcAddr(PFN_vkGetInstanceProcAddr handler);
} // namespace LSFG::Core

namespace lsfg_android {
namespace {
std::mutex g_mu;
void *g_handle = nullptr;
PFN_vkGetInstanceProcAddr g_handler = nullptr;
std::string g_name;
std::string g_error;
} // namespace

#if defined(__aarch64__)
// Forward-declared in the patched lsfg-vk-android framegen
// (framegen/include/core/instance.hpp). Lets framegen's Instance() reuse
// the custom handler instead of calling stock volkInitialize().
#include <adrenotools/driver.h>
#include <sys/stat.h>

bool load_custom_vulkan_driver(const std::string &hookLibDir,
                               const std::string &driverDir,
                               const std::string &driverName,
                               std::string &errorOut) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (driverName.empty() || driverDir.empty()) {
        g_error = "No custom driver configured (empty driver name/dir)";
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    if (hookLibDir.empty()) {
        g_error = "nativeLibraryDir is empty — AdrenoTools hook libs not found (useLegacyPackaging must be true)";
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    // adrenotools_open_libvulkan stat()s customDriverDir+customDriverName, so
    // the dir MUST end in '/'.
    std::string dir = driverDir;
    if (dir.back() != '/') dir += '/';
    struct stat st{};
    if (stat((dir + driverName).c_str(), &st) != 0) {
        g_error = "Custom driver file not found: " + dir + driverName +
                  " (re-pick the driver zip in the app)";
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    if (g_handle != nullptr && g_name == driverName) {
        volkInitializeCustom(g_handler);
        LOGI("Custom driver already loaded: %s (re-applied volkInitializeCustom)", g_name.c_str());
        errorOut.clear(); return true;
    }
    // NOTE: if a *different* driver was already loaded in this process we
    // cannot unload it. We still try loading the new one; AdrenoTools will
    // create a new isolated namespace. In practice the UI asks for a restart.
    void *h = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL,
                                         ADRENOTOOLS_DRIVER_CUSTOM,
                                         nullptr,               // tmpLibDir: unused on API>=29 (memfd)
                                         hookLibDir.c_str(),    // MUST be nativeLibraryDir
                                         dir.c_str(),
                                         driverName.c_str(),
                                         nullptr, nullptr);
    if (h == nullptr) {
        const char *e = dlerror();
        g_error = std::string("adrenotools_open_libvulkan returned null") +
                  (e ? std::string(": ") + e : "") +
                  " — driver may be for the wrong GPU/Android, or hook libs missing. Falling back to stock.";
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    auto handler = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(h, "vkGetInstanceProcAddr"));
    if (handler == nullptr) {
        const char *e = dlerror();
        g_error = std::string("dlsym(vkGetInstanceProcAddr) failed") + (e ? std::string(": ") + e : "");
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    g_handle = h; g_handler = handler; g_name = driverName; g_error.clear();
    ::LSFG::Core::setCustomVkGetInstanceProcAddr(handler);
    volkInitializeCustom(handler);
    LOGI("Custom Vulkan driver loaded via AdrenoTools: %s dir=%s hookDir=%s",
         g_name.c_str(), dir.c_str(), hookLibDir.c_str());
    errorOut.clear();
    return true;
}

VkResult ensure_volk_initialized() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_handle != nullptr && g_handler != nullptr) {
        volkInitializeCustom(g_handler);
        return VK_SUCCESS;
    }
    return volkInitialize();
}
#else
// x86_64 (emulator): libadrenotools is arm64-only (its CMake FATAL_ERRORs
// otherwise). Stub keeps the build working and stock Vulkan is used.
bool load_custom_vulkan_driver(const std::string &, const std::string &,
                               const std::string &, std::string &errorOut) {
    g_error = "Custom Vulkan drivers are only supported on arm64-v8a (Adreno phones). This build is x86_64 — using stock driver.";
    errorOut = g_error; LOGW("%s", g_error.c_str()); return false;
}
VkResult ensure_volk_initialized() { return volkInitialize(); }
#endif

bool is_custom_driver_active() { std::lock_guard<std::mutex> l(g_mu); return g_handle != nullptr; }
std::string active_custom_driver_name() { std::lock_guard<std::mutex> l(g_mu); return g_name; }
std::string custom_driver_last_error() { std::lock_guard<std::mutex> l(g_mu); return g_error; }

} // namespace lsfg_android
