/*
 * Vulkan loader shim for Amethyst.
 *
 * Minecraft 26.3 (RenderPearl) refuses to use its Vulkan backend unless the
 * device advertises VK_EXT_vertex_attribute_divisor. Starting with Vulkan 1.3
 * that functionality is part of the core spec, and plenty of mobile drivers
 * (Mali in particular) only expose the core feature and no longer report the
 * legacy extension name. Minecraft then gives up on Vulkan entirely.
 *
 * This shim sits between the game (LWJGL) and the real Vulkan loader:
 *  - It forwards every entry point to the real loader, except
 *  - it appends the legacy extension name to vkEnumerateDeviceExtensionProperties
 *    when the driver does not report it, and
 *  - it strips that name again when the game enables the extension at device
 *    creation (the feature itself is already available through the 1.3 core
 *    entry points, so the driver must not be asked to enable an unknown name).
 *
 * On drivers that natively report the extension the shim is a pure pass-through.
 */
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define TAG "VulkanShim"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define FAKE_EXTENSION_NAME "VK_EXT_vertex_attribute_divisor"

/* Real loader, resolved in the constructor. */
static void* g_real_loader = NULL;
static PFN_vkGetInstanceProcAddr g_real_gipa = NULL;
static PFN_vkGetDeviceProcAddr g_real_gdpa = NULL;
static PFN_vkEnumerateInstanceVersion g_real_enumerate_instance_version = NULL;
static PFN_vkEnumerateInstanceExtensionProperties g_real_enumerate_instance_ext_props = NULL;
static PFN_vkEnumerateInstanceLayerProperties g_real_enumerate_instance_layer_props = NULL;

/* Captured from the instance the application created (the game only makes one). */
static VkInstance g_instance = VK_NULL_HANDLE;
static PFN_vkEnumerateDeviceExtensionProperties g_real_edep = NULL;
static PFN_vkCreateDevice g_real_create_device = NULL;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_GetInstanceProcAddr(VkInstance instance, const char* pName);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_GetDeviceProcAddr(VkDevice device, const char* pName);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                          const VkAllocationCallbacks* pAllocator,
                                                          VkInstance* pInstance);
static VKAPI_ATTR VkResult VKAPI_CALL shim_EnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
                                                                              const char* pLayerName,
                                                                              uint32_t* pPropertyCount,
                                                                              VkExtensionProperties* pProperties);
static VKAPI_ATTR VkResult VKAPI_CALL shim_CreateDevice(VkPhysicalDevice physicalDevice,
                                                        const VkDeviceCreateInfo* pCreateInfo,
                                                        const VkAllocationCallbacks* pAllocator,
                                                        VkDevice* pDevice);

/* ---- real loader bootstrap ---------------------------------------------- */

__attribute__((constructor)) static void vulkan_shim_init(void) {
    const char* candidates[] = { "libvulkan.so", "/system/lib64/libvulkan.so", "/system/lib/libvulkan.so" };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]) && g_real_loader == NULL; i++) {
        g_real_loader = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (g_real_loader == NULL) {
        LOGE("failed to open the real Vulkan loader: %s", dlerror());
        return;
    }
    g_real_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_real_loader, "vkGetInstanceProcAddr");
    g_real_gdpa = (PFN_vkGetDeviceProcAddr)dlsym(g_real_loader, "vkGetDeviceProcAddr");
    g_real_enumerate_instance_version =
            (PFN_vkEnumerateInstanceVersion)dlsym(g_real_loader, "vkEnumerateInstanceVersion");
    g_real_enumerate_instance_ext_props =
            (PFN_vkEnumerateInstanceExtensionProperties)dlsym(g_real_loader, "vkEnumerateInstanceExtensionProperties");
    g_real_enumerate_instance_layer_props =
            (PFN_vkEnumerateInstanceLayerProperties)dlsym(g_real_loader, "vkEnumerateInstanceLayerProperties");
    if (g_real_gipa == NULL) {
        LOGE("real Vulkan loader has no vkGetInstanceProcAddr");
        dlclose(g_real_loader);
        g_real_loader = NULL;
        return;
    }
    LOGI("real Vulkan loader configured");
}

/** Used by the launcher to fall back to the real loader if the shim is unusable. */
__attribute__((visibility("default"))) int pojav_vulkan_shim_ready(void) {
    return g_real_loader != NULL ? 1 : 0;
}

/* ---- global entry points ------------------------------------------------ */

__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceVersion(uint32_t* pApiVersion) {
    if (g_real_enumerate_instance_version != NULL) {
        return g_real_enumerate_instance_version(pApiVersion);
    }
    /* Vulkan 1.0 loader: no version query, report 1.0. */
    if (pApiVersion != NULL) *pApiVersion = VK_API_VERSION_1_0;
    return VK_SUCCESS;
}

__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceExtensionProperties(const char* pLayerName, uint32_t* pPropertyCount,
                                       VkExtensionProperties* pProperties) {
    if (g_real_enumerate_instance_ext_props == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    return g_real_enumerate_instance_ext_props(pLayerName, pPropertyCount, pProperties);
}

__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties) {
    if (g_real_enumerate_instance_layer_props == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    return g_real_enumerate_instance_layer_props(pPropertyCount, pProperties);
}

__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
                 VkInstance* pInstance) {
    return shim_CreateInstance(pCreateInfo, pAllocator, pInstance);
}

__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    return shim_GetInstanceProcAddr(instance, pName);
}

__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    return shim_GetDeviceProcAddr(device, pName);
}

/* ---- instance dispatch -------------------------------------------------- */

static VKAPI_ATTR VkResult VKAPI_CALL
shim_CreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
                    VkInstance* pInstance) {
    if (g_real_gipa == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkCreateInstance real_create =
            (PFN_vkCreateInstance)g_real_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (real_create == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult result = real_create(pCreateInfo, pAllocator, pInstance);
    if (result != VK_SUCCESS) return result;

    pthread_mutex_lock(&g_lock);
    g_instance = *pInstance;
    g_real_edep = (PFN_vkEnumerateDeviceExtensionProperties)
            g_real_gipa(*pInstance, "vkEnumerateDeviceExtensionProperties");
    g_real_create_device = (PFN_vkCreateDevice)
            g_real_gipa(*pInstance, "vkCreateDevice");
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
shim_GetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (pName == NULL) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)&shim_GetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)&shim_GetDeviceProcAddr;
    if (strcmp(pName, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)&shim_CreateInstance;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        if (instance == VK_NULL_HANDLE) return (PFN_vkVoidFunction)&shim_EnumerateDeviceExtensionProperties;
        return (PFN_vkVoidFunction)&shim_EnumerateDeviceExtensionProperties;
    }
    if (strcmp(pName, "vkCreateDevice") == 0) return (PFN_vkVoidFunction)&shim_CreateDevice;
    if (strcmp(pName, "vkEnumerateInstanceVersion") == 0) return (PFN_vkVoidFunction)&vkEnumerateInstanceVersion;
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) return (PFN_vkVoidFunction)&vkEnumerateInstanceExtensionProperties;
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) return (PFN_vkVoidFunction)&vkEnumerateInstanceLayerProperties;
    if (g_real_gipa != NULL) return g_real_gipa(instance, pName);
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
shim_GetDeviceProcAddr(VkDevice device, const char* pName) {
    if (pName == NULL) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)&shim_GetDeviceProcAddr;
    if (g_real_gdpa != NULL) return g_real_gdpa(device, pName);
    return NULL;
}

/* ---- extension injection ------------------------------------------------ */

static int driver_reports_fake_extension(VkPhysicalDevice physicalDevice,
                                         PFN_vkEnumerateDeviceExtensionProperties real_edep) {
    uint32_t count = 0;
    if (real_edep == NULL) return 0;
    if (real_edep(physicalDevice, NULL, &count, NULL) != VK_SUCCESS || count == 0) return 0;

    VkExtensionProperties* props = (VkExtensionProperties*)calloc(count, sizeof(VkExtensionProperties));
    if (props == NULL) return 0;
    VkResult result = real_edep(physicalDevice, NULL, &count, props);
    int found = 0;
    if (result == VK_SUCCESS || result == VK_INCOMPLETE) {
        for (uint32_t i = 0; i < count; i++) {
            if (strcmp(props[i].extensionName, FAKE_EXTENSION_NAME) == 0) {
                found = 1;
                break;
            }
        }
    }
    free(props);
    return found;
}

static VKAPI_ATTR VkResult VKAPI_CALL
shim_EnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice, const char* pLayerName,
                                        uint32_t* pPropertyCount, VkExtensionProperties* pProperties) {
    if (pPropertyCount == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkEnumerateDeviceExtensionProperties real_edep;
    pthread_mutex_lock(&g_lock);
    real_edep = g_real_edep;
    pthread_mutex_unlock(&g_lock);
    if (real_edep == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    /* Layer-specific query: forward untouched. */
    if (pLayerName != NULL) {
        return real_edep(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }

    uint32_t driver_count = 0;
    VkResult result = real_edep(physicalDevice, NULL, &driver_count, NULL);
    if (result != VK_SUCCESS) return result;

    VkExtensionProperties* driver_props = NULL;
    if (driver_count > 0) {
        driver_props = (VkExtensionProperties*)calloc(driver_count, sizeof(VkExtensionProperties));
        if (driver_props == NULL) return VK_ERROR_OUT_OF_HOST_MEMORY;
        result = real_edep(physicalDevice, NULL, &driver_count, driver_props);
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
            free(driver_props);
            return result;
        }
    }

    int already_present = 0;
    for (uint32_t i = 0; i < driver_count; i++) {
        if (strcmp(driver_props[i].extensionName, FAKE_EXTENSION_NAME) == 0) {
            already_present = 1;
            break;
        }
    }
    uint32_t total = driver_count + (already_present ? 0 : 1);

    if (pProperties == NULL) {
        free(driver_props);
        *pPropertyCount = total;
        return VK_SUCCESS;
    }

    if (*pPropertyCount < total) {
        free(driver_props);
        *pPropertyCount = total;
        return VK_INCOMPLETE;
    }

    for (uint32_t i = 0; i < driver_count; i++) pProperties[i] = driver_props[i];
    if (!already_present) {
        memset(&pProperties[driver_count], 0, sizeof(VkExtensionProperties));
        strncpy(pProperties[driver_count].extensionName, FAKE_EXTENSION_NAME,
                sizeof(pProperties[driver_count].extensionName) - 1);
        pProperties[driver_count].specVersion = 1;
    }
    free(driver_props);
    *pPropertyCount = total;
    return VK_SUCCESS;
}

/* ---- device creation ---------------------------------------------------- */

static VKAPI_ATTR VkResult VKAPI_CALL
shim_CreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                  const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    if (pCreateInfo == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkCreateDevice real_create_device;
    PFN_vkEnumerateDeviceExtensionProperties real_edep;
    pthread_mutex_lock(&g_lock);
    real_create_device = g_real_create_device;
    real_edep = g_real_edep;
    pthread_mutex_unlock(&g_lock);
    if (real_create_device == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    VkDeviceCreateInfo modified = *pCreateInfo;

    /* Only strip the fake name when the driver did not report it itself: drivers
       that do support it expect it to be listed in the enabled extensions. */
    if (!driver_reports_fake_extension(physicalDevice, real_edep) &&
        modified.enabledExtensionCount > 0 && modified.ppEnabledExtensionNames != NULL) {
        uint32_t keep_count = 0;
        for (uint32_t i = 0; i < modified.enabledExtensionCount; i++) {
            if (strcmp(modified.ppEnabledExtensionNames[i], FAKE_EXTENSION_NAME) != 0) keep_count++;
        }
        if (keep_count != modified.enabledExtensionCount) {
            const char** filtered = NULL;
            if (keep_count > 0) {
                filtered = (const char**)calloc(keep_count, sizeof(const char*));
                if (filtered == NULL) return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            uint32_t out = 0;
            for (uint32_t i = 0; i < modified.enabledExtensionCount; i++) {
                const char* name = modified.ppEnabledExtensionNames[i];
                if (strcmp(name, FAKE_EXTENSION_NAME) != 0 && filtered != NULL) {
                    filtered[out++] = name;
                }
            }
            modified.enabledExtensionCount = keep_count;
            modified.ppEnabledExtensionNames = filtered;
            VkResult result = real_create_device(physicalDevice, &modified, pAllocator, pDevice);
            free(filtered);
            return result;
        }
    }

    return real_create_device(physicalDevice, &modified, pAllocator, pDevice);
}
