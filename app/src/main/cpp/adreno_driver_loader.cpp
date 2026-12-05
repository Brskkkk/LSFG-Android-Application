#include "adreno_driver_loader.hpp"
#include "crash_reporter.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <cstdio>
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
// ---------------------------------------------------------------------------
// Shim for framegen's Instance() when a direct Mesa/Turnip ICD driver handle
// is in play. When AdrenoTools hands back a handle that is the custom driver
// itself (not the system loader dispatching to it), the driver may only
// export vk_icdGetInstanceProcAddr / vk_icdNegotiateLoaderICDInterfaceVersion
// per the Mesa ICD spec, not vkGetInstanceProcAddr. Our wrapper tries,
// in order: ICD proc-addr -> direct vkGetInstanceProcAddr -> dlsym fallback.
// When the handle is the system loader (normal AdrenoTools hook path),
// direct vkGetInstanceProcAddr is the path that resolves it; the ICD tries
// simply miss and fall through. Declared here, defined below, used only
// after resolve_custom_handler() succeeds.
// ---------------------------------------------------------------------------
PFN_vkGetInstanceProcAddr g_custom_handler_store = nullptr; // wrapper or direct
PFN_vkGetInstanceProcAddr g_icd_get_proc = nullptr;
PFN_vkGetInstanceProcAddr g_direct_get_proc = nullptr;
void *g_icd_lib_handle = nullptr;

PFN_vkVoidFunction vk_icd_wrapper_get_instance_proc(VkInstance instance, const char *pName);
} // namespace

namespace {
std::mutex g_mu;
void *g_handle = nullptr;    // adrenotools handle (loader or direct driver)
PFN_vkGetInstanceProcAddr g_handler = nullptr; // resolved custom handler to give volk
std::string g_name;
std::string g_error;
std::string g_verify;          // "GPU name | driverName | API x.y.z | timeline YES/NO"
bool g_verified = false;       // true only when verification proved Turnip/Mesa is active
bool g_customFailed = false;   // a custom attempt failed in this process — never poison stock
bool g_stockInitialized = false; // true once any Vulkan call ran with the STOCK driver in this process
std::string g_preloadNote;        // case (a) note: stock libvulkan mapped before hook install

// Case (a) detection: scan /proc/self/maps for an already-mapped stock
// Vulkan library. If libvulkan.so (or a stock driver lib) is mapped before
// adrenotools_open_libvulkan runs, the AdrenoTools hook can never
// intercept the loader's driver dlopen (hook_impl.cpp TODO) and verify
// will enumerate the Qualcomm driver.
bool stock_vulkan_already_mapped() {
    FILE *f = std::fopen("/proc/self/maps", "r");
    if (f == nullptr) return false;
    char line[512];
    bool found = false;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::strstr(line, "libvulkan.so") != nullptr ||
            std::strstr(line, "libvulkan_adreno") != nullptr ||
            std::strstr(line, "libvulkan_freedreno") != nullptr) {
            found = true;
            break;
        }
    }
    std::fclose(f);
    return found;
}

void reset_volk_to_stock_locked() {
    // Caller holds g_mu. Never leave a broken custom handler registered.
    ::LSFG::Core::setCustomVkGetInstanceProcAddr(nullptr);
    g_custom_handler_store = nullptr;
    g_icd_get_proc = nullptr;
    g_direct_get_proc = nullptr;
    volkInitialize();
    if (vkCreateInstance == nullptr) {
        LOGW("reset_volk_to_stock: stock volkInitialize left vkCreateInstance null (driver not verified)");
    } else {
        LOGI("reset_volk_to_stock: volk reset to STOCK driver (extraction/probe will use system Vulkan 1.1)");
    }
}
} // namespace

#if defined(__aarch64__)
// Forward-declared in the patched lsfg-vk-android framegen
// (framegen/include/core/instance.hpp). Lets framegen's Instance() reuse
// the custom handler instead of calling stock volkInitialize().
#include <adrenotools/driver.h>
#include <sys/stat.h>

// Mesa ICD negotiation types (Vulkan spec: 'Loader-ICD Interface' /
// 'Proposed ICD Loader Interface'). Kept minimal — we only need the
// GetInstanceProcAddr slot for the wrapper.
typedef VkResult (*PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(void *);
typedef PFN_vkVoidFunction (*PFN_vk_icdGetInstanceProcAddr)(VkInstance, const char *);

namespace {

// Wrapper used as the stable handler handed to volkInitializeCustom() and
// LSFG::Core::setCustomVkGetInstanceProcAddr(). Tries ICD first
// (Mesa Turnip style), then direct vkGetInstanceProcAddr (Mr Purple / loader
// style), then a final dlsym fallback so a driver that only exports raw
// function names still resolves.
// NOTE: reads g_custom_handler_store et al. without g_mu (volk calls it from
// any thread); those globals are only assigned under g_mu before the handler
// is published to volk/framegen, so publication is ordered.
PFN_vkVoidFunction vk_icd_wrapper_get_instance_proc(VkInstance instance, const char *pName) {
    if (pName == nullptr) return nullptr;
    if (g_icd_get_proc != nullptr) {
        auto fp = g_icd_get_proc(instance, pName);
        if (fp != nullptr) return fp;
    }
    if (g_direct_get_proc != nullptr) {
        auto fp = g_direct_get_proc(instance, pName);
        if (fp != nullptr) return fp;
    }
    // Last resort: dlsym the raw function name off the driver handle.
    if (g_icd_lib_handle != nullptr) {
        void *p = dlsym(g_icd_lib_handle, pName);
        if (p != nullptr) return reinterpret_cast<PFN_vkVoidFunction>(p);
    }
    return nullptr;
}

// Build the custom handler for an adrenotools handle. Fills g_handler
// (wrapper when ICD style, direct otherwise) and the wrapper globals.
// Returns true only when the handler resolves vkCreateInstance +
// vkEnumeratePhysicalDevices + vkGetPhysicalDeviceProperties. On false,
// g_error explains exactly what was found (HMI-only vs loader vs ICD).
bool resolve_custom_handler(void *h) {
    // Clear any stale dlerror before dlsym chain.
    dlerror();
    g_icd_lib_handle = h;
    g_direct_get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(h, "vkGetInstanceProcAddr"));
    const char *e1 = dlerror();
    g_icd_get_proc = reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(dlsym(h, "vk_icdGetInstanceProcAddr"));
    const char *e2 = dlerror();
    auto negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
        dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    const char *e3 = dlerror();
    void *hmi = dlsym(h, "HMI");
    void *directCreate = dlsym(h, "vkCreateInstance");

    LOGI("resolve: vkGetInstanceProcAddr=%p (%s) vk_icdGetInstanceProcAddr=%p (%s) negotiate=%p (%s) HMI=%p vkCreateInstance-sym=%p",
         (void *)g_direct_get_proc, e1 ? e1 : "(none)",
         (void *)g_icd_get_proc, e2 ? e2 : "(none)",
         (void *)negotiate, e3 ? e3 : "(none)",
         hmi, directCreate);

    // Mesa ICD negotiation: if the driver speaks vk_icdNegotiate..., run it
    // so the interface version is agreed before we start resolving. We keep
    // the negotiated GetInstanceProcAddr if it provides one, otherwise the
    // plain vk_icdGetInstanceProcAddr above is used via the wrapper.
    if (negotiate != nullptr && g_icd_get_proc == nullptr) {
        // Minimal interface block: sType + GetInstanceProcAddr slot. The ICD
        // fills pfnGetInstanceProcAddr; we try to harvest it.
        struct MinimalICDInterface {
            uint32_t sType;
            void *pfnGetInstanceProcAddr;
            void *pfnGetPhysicalDeviceProcAddr;
            void *pfnNegotiateLoaderICDInterfaceVersion;
        };
        MinimalICDInterface iface{0, nullptr, nullptr, (void *)negotiate};
        VkResult nr = negotiate(&iface);
        LOGI("resolve: vk_icdNegotiateLoaderICDInterfaceVersion -> %d pfnGetInstanceProcAddr=%p", (int)nr, iface.pfnGetInstanceProcAddr);
        if (nr == VK_SUCCESS && iface.pfnGetInstanceProcAddr != nullptr) {
            g_icd_get_proc = reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(iface.pfnGetInstanceProcAddr);
            LOGI("resolve: using negotiated ICD GetInstanceProcAddr %p", (void *)g_icd_get_proc);
        }
    }

    if (g_icd_get_proc == nullptr && g_direct_get_proc == nullptr) {
        if (hmi != nullptr) {
            g_error = "Custom driver only exports HMI (freedreno HAL module, 0 Vulkan proc-addr symbols) — "
                      "no vkGetInstanceProcAddr / vk_icdGetInstanceProcAddr to dispatch through. "
                      "This happens when AdrenoTools returned the freedreno .so directly instead of the system loader handle. "
                      "Use a loader-style driver (vulkan.purple.so exports vkGetInstanceProcAddr) or rebuild freedreno with "
                      "VK_ANDROID_external_memory_android_hardware_buffer ICD exports. File: " + g_name;
        } else {
            g_error = "Custom driver handle exposes no vkGetInstanceProcAddr / vk_icdGetInstanceProcAddr "
                      "(dlsym both failed; negotiate=" + std::string(negotiate ? "present" : "absent") +
                      ") — cannot resolve vkCreateInstance/vkEnumeratePhysicalDevices/vkGetPhysicalDeviceProperties. File: " + g_name;
        }
        LOGE("resolve FAILED: %s", g_error.c_str());
        g_icd_lib_handle = nullptr;
        g_icd_get_proc = nullptr;
        g_direct_get_proc = nullptr;
        return false;
    }

    // Stable wrapper handed to volk/framegen. When only the direct loader
    // proc exists we could hand it through bare, but the wrapper keeps one
    // stable contract and still falls back to dlsym for odd drivers.
    g_handler = &vk_icd_wrapper_get_instance_proc;
    g_custom_handler_store = g_handler;

    if (g_handler(nullptr, "vkCreateInstance") == nullptr ||
        g_handler(nullptr, "vkEnumeratePhysicalDevices") == nullptr ||
        g_handler(nullptr, "vkGetPhysicalDeviceProperties") == nullptr) {
        g_error = "Custom driver handler cannot resolve vkCreateInstance/vkEnumeratePhysicalDevices/vkGetPhysicalDeviceProperties "
                  "(present: vk_icdGetInstanceProcAddr=" + std::string(g_icd_get_proc ? "yes" : "no") +
                  " vkGetInstanceProcAddr=" + std::string(g_direct_get_proc ? "yes" : "no") + "). File: " + g_name;
        LOGE("resolve FAILED handler sanity: %s", g_error.c_str());
        return false;
    }
    LOGI("resolve OK: custom handler resolves core functions (icd=%s direct=%s)",
         g_icd_get_proc ? "yes" : "no", g_direct_get_proc ? "yes" : "no");
    return true;
}

// Verify the custom driver is REALLY active: create a temp instance through
// the freshly-registered custom handler, enumerate GPU, log + record what we
// got. Returns true only when the driver looks like Turnip/Mesa (API 1.3+ or
// Mesa/Turnip/Freedreno driver name). Stock Adreno 630 reports API 1.1.x +
// Qualcomm driver name + vendor 0x5143 — that means the AdrenoTools hook fell
// back to stock (typical when stock libvulkan was already loaded in this
// process before we hooked, or the driver failed to load in the hook
// namespace). Callers MUST NOT report OK on false. NOTE: runs while g_mu is
// held; use volk globals directly, never call ensure_volk_initialized() here.
// On success the loader globals are left aimed at the custom handler; on
// failure caller is responsible for reset_volk_to_stock_locked().
bool verify_custom_driver_active() {
    if (g_handler == nullptr) return false;
    // Handler sanity already performed in resolve_custom_handler(); re-check
    // cheaply so a stale wrapper can never produce a fake OK.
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
    // Refuse with a clear restart instruction instead of a fake OK. Do NOT
    // poison: we leave volc on stock so extraction still works.
    if (g_handle == nullptr && g_stockInitialized) {
        g_error = "Vulkan is already initialized with the STOCK driver in this process (probe/session ran before the driver was picked). "
                  "A custom driver cannot replace it mid-process. FORCE-CLOSE the app completely and reopen — the driver will load at startup before any Vulkan init. "
                  "File " + driverName + " is installed and ready.";
        errorOut = g_error; LOGE("%s", g_error.c_str()); return false;
    }
    if (g_handle != nullptr && g_name == driverName) {
        if (g_verified) {
            volkInitializeCustom(g_handler);
            LOGI("Custom driver already loaded + verified: %s (%s)", g_name.c_str(), g_verify.c_str());
            errorOut.clear(); return true;
        }
        // Previously failed: never re-apply a broken handler. Ensure stock.
        if (g_customFailed) {
            errorOut = g_error.empty() ? "Custom driver previously failed verification in this process — restart the app." : g_error;
            LOGE("Custom driver %s re-apply: previously FAILED, keeping STOCK (%s)", g_name.c_str(), errorOut.c_str());
            reset_volk_to_stock_locked();
            return false;
        }
        // Defensive: unverified + not explicitly failed — treat as failed.
        errorOut = g_error.empty() ? "Custom driver was loaded but verification did not prove Turnip is active." : g_error;
        LOGE("Custom driver %s re-apply: STILL NOT VERIFIED (%s)", g_name.c_str(), errorOut.c_str());
        reset_volk_to_stock_locked();
        return false;
    }
    // Case (a) check: stock libvulkan mapped BEFORE we install the hook?
    // Record it so a later verify failure names the real cause instead of
    // a bare "fell back to STOCK".
    if (stock_vulkan_already_mapped()) {
        g_preloadNote = "stock libvulkan was already mapped before hook install (case a — the hook cannot intercept a loader that is already resident; force-close and reopen)";
        LOGW("%s", g_preloadNote.c_str());
    }
    // LSFG-Android v0.1.8: preload the C11 threads shim into the app
    // namespace (RTLD_GLOBAL) before AdrenoTools opens the driver. Modern
    // Turnip needs call_once@LIBC_R (etc.) which Android 10's libc cannot
    // provide (see c11_threads_shim.c). hook_impl.cpp additionally preloads
    // the same shim into the driver namespace itself; this app-namespace
    // preload covers parent-namespace fallback lookup. Non-fatal on failure.
    {
        const std::string shimPath = hookLibDir + "/libc11_shim.so";
        dlerror();
        void *shim = dlopen(shimPath.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (shim != nullptr) {
            LOGI("C11 threads shim preloaded (app namespace): %s", shimPath.c_str());
        } else {
            const char *e = dlerror();
            LOGW("C11 threads shim preload failed: %s — drivers built for API 29 are unaffected", e ? e : "(unknown)");
        }
    }
    // NOTE: if a *different* driver was already loaded in this process we
    // cannot unload it. We still try loading the new one; AdrenoTools will
    // create a new isolated namespace. In practice the UI restarts the process.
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
        g_customFailed = true;
        errorOut = g_error; LOGE("%s", g_error.c_str());
        reset_volk_to_stock_locked();
        return false;
    }
    // Resolve via ICD-first wrapper (handles purple loader-style + freedreno
    // ICD-style + system-loader dispatch). Never dlsym vkGetInstanceProcAddr alone.
    g_handle = h; g_name = driverName; g_verified = false; g_verify.clear(); g_customFailed = false;
    if (!resolve_custom_handler(h)) {
        // Keep the handle for diagnostics but never register a broken handler:
        // reset to stock so extraction/probe keep working (v0.1.4 regression fix).
        g_customFailed = true;
        errorOut = g_error;
        LOGE("Custom driver %s: handler resolution failed — resetting to STOCK (extraction still works on stock 1.1)", g_name.c_str());
        reset_volk_to_stock_locked();
        return false;
    }
    ::LSFG::Core::setCustomVkGetInstanceProcAddr(g_handler);
    volkInitializeCustom(g_handler);
    LOGI("Custom Vulkan driver dlopen OK via AdrenoTools: %s dir=%s hookDir=%s — verifying which GPU/driver is really active...",
         g_name.c_str(), dir.c_str(), hookLibDir.c_str());
    if (!verify_custom_driver_active()) {
        if (g_error.empty()) g_error = "Verification did not prove the custom driver is active (see lsfg-adreno-driver log).";
        errorOut = g_error;
        g_customFailed = true;
        LOGE("Custom driver %s: verification FAILED (%s) — resetting to STOCK (extraction still works on stock 1.1)", g_name.c_str(), errorOut.c_str());
        reset_volk_to_stock_locked();
        return false;
    }
    g_verified = true; g_error.clear(); g_customFailed = false;
    LOGI("Custom Vulkan driver VERIFIED via AdrenoTools: %s (%s)",
         g_name.c_str(), g_verify.c_str());
    errorOut.clear();
    return true;
}

VkResult ensure_volk_initialized() {
    std::lock_guard<std::mutex> lock(g_mu);
    // STOCK FALLBACK (v0.1.5 regression fix): extraction/probe MUST work on
    // the system Vulkan 1.1 driver whenever no custom driver is VERIFIED.
    // A failed custom attempt must never poison the probe — the v0.1.4 bug
    // was gating stock on custom verification and leaving a broken handler
    // registered. Loud error for "custom claimed but not active" lives in
    // load_custom_vulkan_driver/getDriverStatus, NOT here.
    if (g_verified && g_handle != nullptr && g_handler != nullptr) {
        volkInitializeCustom(g_handler);
        if (vkCreateInstance == nullptr) {
            LOGW("ensure_volk_initialized: custom verified but vkCreateInstance null — falling back to STOCK (no fake OK)");
            reset_volk_to_stock_locked();
        } else {
            return VK_SUCCESS;
        }
        // Fall through to stock below.
    } else if (g_handle != nullptr && !g_verified) {
        LOGW("ensure_volk_initialized: custom driver %s not verified (failed=%d) — using STOCK for extraction/probe/session (allowed; framegen warns if 1.1 lacks timeline)",
             g_name.c_str(), g_customFailed ? 1 : 0);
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
void set_hook_log_path(const std::string &) {}
std::string custom_driver_preload_note() { return ""; }
bool load_custom_vulkan_driver(const std::string &, const std::string &,
                               const std::string &, std::string &errorOut) {
    g_error = "Custom Vulkan drivers are only supported on arm64-v8a (Adreno phones). This build is x86_64 — using stock driver.";
    errorOut = g_error; LOGW("%s", g_error.c_str()); return false;
}
VkResult ensure_volk_initialized() { return volkInitialize(); }
#endif

#if defined(__aarch64__)
void set_hook_log_path(const std::string &path) {
    adrenotools_set_hook_log_path(path.c_str());
    std::lock_guard<std::mutex> l(g_mu);
    LOGI("hook log relay -> %s", path.c_str());
}

std::string custom_driver_preload_note() { std::lock_guard<std::mutex> l(g_mu); return g_preloadNote; }
#endif

bool is_custom_driver_active() { std::lock_guard<std::mutex> l(g_mu); return g_handle != nullptr && g_verified; }
std::string active_custom_driver_name() { std::lock_guard<std::mutex> l(g_mu); return g_name; }
std::string custom_driver_last_error() { std::lock_guard<std::mutex> l(g_mu); return g_error; }
std::string custom_driver_verification() { std::lock_guard<std::mutex> l(g_mu); return g_verify; }

} // namespace lsfg_android
