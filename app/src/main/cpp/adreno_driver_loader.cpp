#include "adreno_driver_loader.hpp"
#include "crash_reporter.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <cstring>
#include <mutex>
#include <vector>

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
std::string g_verify;          // "GPU name | driverName | API x.y.z | timeline YES/NO"
bool g_verified = false;       // true only when verification proved Turnip/Mesa is active
bool g_stockInitialized = false; // true once any Vulkan call ran with the STOCK driver in this process
} // namespace

#if defined(__aarch64__)
// Forward-declared in the patched lsfg-vk-android framegen
// (framegen/include/core/instance.hpp). Lets framegen's Instance() reuse
// the custom handler instead of calling stock volkInitialize().
#include <adrenotools/driver.h>
#include <sys/stat.h>

namespace {

// Verify the custom driver is REALLY active: create a temp instance through
// the freshly-registered custom handler, enumerate GPU, log + record what we
// got. Returns true only when the driver looks like Turnip/Mesa (API 1.3+ or
// Mesa/Turnip/Freedreno driver name). Stock Adreno 630 reports API 1.1.x +
// Qualcomm driver name + vendor 0x5143 — that means the AdrenoTools hook fell
// back to stock (typical when stock libvulkan was already loaded in this
// process before we hooked, or the driver failed to load in the hook
// namespace). Callers MUST NOT report OK on false. NOTE: runs while g_mu is
// held; use volk globals directly, never call ensure_volk_initialized() here.
// On return the loader globals are reset to the custom handler so the next
// real vkCreateInstance goes through the custom driver.
bool verify_custom_driver_active() {
    if (g_handler == nullptr) return false;
    // Handler sanity: every driver must resolve these three.
    if (g_handler(nullptr, "vkCreateInstance") == nullptr ||
        g_handler(nullptr, "vkEnumeratePhysicalDevices") == nullptr ||
        g_handler(nullptr, "vkGetPhysicalDeviceProperties") == nullptr) {
        g_error = "Custom driver handler cannot resolve vkCreateInstance/vkEnumeratePhysicalDevices/vkGetPhysicalDeviceProperties";
        LOGE("VERIFY FAILED: custom handler unresolved core functions for %s — driver did not load as a Vulkan driver.", g_name.c_str());
        return false;
    }
    if (vkCreateInstance == nullptr) {
        g_error = "volkInitializeCustom left vkCreateInstance null";
        return false;
    }
    const VkApplicationInfo appInfo{
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "lsfg-android-verify",
        .applicationVersion = VK_MAKE_VERSION(0, 1, 0),
        .pEngineName = "lsfg-vk",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instInfo{
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&instInfo, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        g_error = "Verification vkCreateInstance failed through custom driver handler";
        LOGE("VERIFY FAILED: vkCreateInstance through custom handler failed for %s", g_name.c_str());
        return false;
    }
    volkLoadInstance(inst);
    g_verify.clear();
    bool ok = false;
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices != nullptr) vkEnumeratePhysicalDevices(inst, &count, nullptr);
    if (count == 0 || vkEnumeratePhysicalDevices == nullptr) {
        LOGE("VERIFY FAILED: custom driver instance enumerated 0 physical devices (hook likely returned stock or no devices)");
        g_error = "Custom driver instance has 0 physical devices";
    } else {
        std::vector<VkPhysicalDevice> phys(count);
        vkEnumeratePhysicalDevices(inst, &count, phys.data());
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(phys[0], &props);
        // driverName/driverInfo live in Properties2 (VK_KHR_driver_properties).
        VkPhysicalDeviceDriverPropertiesKHR drvProps{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR,
        };
        VkPhysicalDeviceProperties2 props2{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &drvProps,
        };
        if (vkGetPhysicalDeviceProperties2 != nullptr) vkGetPhysicalDeviceProperties2(phys[0], &props2);
        // Timeline semaphore presence (Turnip on a6xx should have it).
        bool hasTimeline = false;
        uint32_t extCount = 0;
        if (vkEnumerateDeviceExtensionProperties != nullptr) {
            vkEnumerateDeviceExtensionProperties(phys[0], nullptr, &extCount, nullptr);
            std::vector<VkExtensionProperties> exts(extCount);
            vkEnumerateDeviceExtensionProperties(phys[0], nullptr, &extCount, exts.data());
            for (const auto &e : exts) {
                if (std::strcmp(e.extensionName, "VK_KHR_timeline_semaphore") == 0) { hasTimeline = true; break; }
            }
        }
        const uint32_t major = VK_VERSION_MAJOR(props.apiVersion);
        const uint32_t minor = VK_VERSION_MINOR(props.apiVersion);
        const uint32_t patch = VK_VERSION_PATCH(props.apiVersion);
        g_verify = std::string("GPU: ") + props.deviceName +
                   " | driver: " + (drvProps.driverName[0] ? drvProps.driverName : "(no driverName)") +
                   " | API " + std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch) +
                   " | timeline: " + (hasTimeline ? "YES" : "NO");
        LOGI("VERIFY: %s | vendor=0x%x device=0x%x driverInfo=%s",
             g_verify.c_str(), props.vendorID, props.deviceID, drvProps.driverInfo[0] ? drvProps.driverInfo : "(none)");
        const bool api13plus = (major > 1) || (major == 1 && minor >= 3);
        const bool mesaLike = (drvProps.driverName[0] != '\0') &&
            (std::strstr(drvProps.driverName, "Mesa") != nullptr ||
             std::strstr(drvProps.driverName, "Turnip") != nullptr ||
             std::strstr(drvProps.driverName, "Freedreno") != nullptr ||
             std::strstr(drvProps.driverName, "freedreno") != nullptr);
        ok = api13plus || mesaLike;
        if (!ok) {
            g_error = "AdrenoTools hook fell back to STOCK (GPU still reports " + g_verify + "). " +
                      "Force-close the app completely and reopen (stock libvulkan was already loaded in this process), " +
                      "then check logcat tag hook_impl for 'hook failed'. Driver file: " + g_name;
            LOGE("VERIFY FAILED: %s — this is the STOCK driver, NOT the custom file. Custom driver is NOT active.", g_verify.c_str());
        } else {
            LOGI("VERIFY PASSED: custom driver %s is really active (%s)", g_name.c_str(), g_verify.c_str());
        }
    }
    if (vkDestroyInstance != nullptr) vkDestroyInstance(inst, nullptr);
    // Reset loader globals to the custom handler (volkLoadInstance clobbered them).
    volkInitializeCustom(g_handler);
    return ok;
}

} // namespace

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
    // CRITICAL anti-false-OK guard: once ANY Vulkan instance was created with
    // the STOCK driver in this process (probeShaders runs at first launch),
    // libvulkan.so is already resident and AdrenoTools cannot substitute the
    // custom driver mid-process (see hook_impl.cpp TODO + adrenotools docs).
    // Refuse with a clear restart instruction instead of a fake OK.
    if (g_handle == nullptr && g_stockInitialized) {
        g_error = "Vulkan is already initialized with the STOCK driver in this process (probe/session ran before the driver was picked). "
                  "A custom driver cannot replace it mid-process. FORCE-CLOSE the app completely and reopen — the driver will load at startup before any Vulkan init. "
                  "File " + driverName + " is installed and ready.";
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    if (g_handle != nullptr && g_name == driverName) {
        volkInitializeCustom(g_handler);
        if (!g_verified) {
            errorOut = g_error.empty() ? "Custom driver was loaded but verification did not prove Turnip is active." : g_error;
            LOGE("Custom driver %s re-apply: STILL NOT VERIFIED (%s)", g_name.c_str(), errorOut.c_str());
            return false;
        }
        LOGI("Custom driver already loaded + verified: %s (%s)", g_name.c_str(), g_verify.c_str());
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
    g_handle = h; g_handler = handler; g_name = driverName; g_verified = false; g_verify.clear();
    ::LSFG::Core::setCustomVkGetInstanceProcAddr(handler);
    volkInitializeCustom(handler);
    LOGI("Custom Vulkan driver dlopen OK via AdrenoTools: %s dir=%s hookDir=%s — verifying which GPU/driver is really active...",
         g_name.c_str(), dir.c_str(), hookLibDir.c_str());
    if (!verify_custom_driver_active()) {
        if (g_error.empty()) g_error = "Verification did not prove the custom driver is active (see lsfg-adreno-driver log).";
        errorOut = g_error;
        // Keep g_handle set so we do not retry a hopeless dlopen every frame,
        // but report FAILURE so the UI/log never claim a false OK.
        return false;
    }
    g_verified = true; g_error.clear();
    LOGI("Custom Vulkan driver VERIFIED via AdrenoTools: %s (%s)",
         g_name.c_str(), g_verify.c_str());
    errorOut.clear();
    return true;
}

VkResult ensure_volk_initialized() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_handle != nullptr && g_handler != nullptr) {
        volkInitializeCustom(g_handler);
        if (vkCreateInstance == nullptr) {
            LOGE("ensure_volk_initialized: vkCreateInstance is null after volkInitializeCustom — custom handler unusable");
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return VK_SUCCESS;
    }
    g_stockInitialized = true;
    VkResult r = volkInitialize();
    if (r != VK_SUCCESS) return r;
    if (vkCreateInstance == nullptr) {
        LOGE("ensure_volk_initialized: stock volkInitialize left vkCreateInstance null");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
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

bool is_custom_driver_active() { std::lock_guard<std::mutex> l(g_mu); return g_handle != nullptr && g_verified; }
std::string active_custom_driver_name() { std::lock_guard<std::mutex> l(g_mu); return g_name; }
std::string custom_driver_last_error() { std::lock_guard<std::mutex> l(g_mu); return g_error; }
std::string custom_driver_verification() { std::lock_guard<std::mutex> l(g_mu); return g_verify; }

} // namespace lsfg_android
