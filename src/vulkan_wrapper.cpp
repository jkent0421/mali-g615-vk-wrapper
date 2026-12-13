#include <vulkan/vulkan.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

#include "mali_g615_wrapper/config.h"
#include "mali_g615_wrapper/logging.h"
#include "mali_g615_wrapper/spirv_optimizer.h"

#define VK_WRAPPER_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

using PFN_vk_icdNegotiateLoaderICDInterfaceVersion = VkResult(VKAPI_PTR*)(uint32_t*);
using PFN_vk_icdGetInstanceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);

// Minimal Android HAL definitions (hardware/hwvulkan.h) so we can open
// vendor Mali Vulkan drivers that export `HMI` instead of `vk_icdGetInstanceProcAddr`.
struct hw_module_t_min;
struct hw_device_t_min;

struct hw_module_methods_t_min {
    int (*open)(const hw_module_t_min* module, const char* id, hw_device_t_min** device);
};

struct hw_module_t_min {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char* id;
    const char* name;
    const char* author;
    hw_module_methods_t_min* methods;
    void* dso;
    uint32_t reserved[25];
};

struct hw_device_t_min {
    uint32_t tag;
    uint32_t version;
    hw_module_t_min* module;
    uint32_t reserved[12];
    int (*close)(hw_device_t_min* device);
};

struct hwvulkan_device_t_min {
    hw_device_t_min common;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
};

constexpr const char* kHwVulkanDevice0 = "vk0";

struct WrapperState {
    std::once_flag init_once;
    void* driver_lib = nullptr;
    hwvulkan_device_t_min* hal_device = nullptr;

    PFN_vkGetInstanceProcAddr real_get_instance_proc_addr = nullptr;
    PFN_vkGetDeviceProcAddr real_get_device_proc_addr = nullptr;
    PFN_vkCreateInstance real_create_instance = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties real_enum_inst_ext = nullptr;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion real_icd_negotiate = nullptr;

    mali_g615::WrapperConfig config;
    std::unique_ptr<mali_g615::SpirvOptimizer> optimizer;

    std::mutex mutex;
    struct InstanceDispatch {
        PFN_vkCreateDevice create_device = nullptr;
        PFN_vkDestroyInstance destroy_instance = nullptr;
        PFN_vkGetPhysicalDeviceProperties get_pd_props = nullptr;
        PFN_vkGetPhysicalDeviceFeatures get_pd_feats = nullptr;
    };
    std::unordered_map<VkInstance, InstanceDispatch> instances;

    struct DeviceDispatch {
        PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
        PFN_vkDestroyDevice destroy_device = nullptr;
        PFN_vkCreateShaderModule create_shader_module = nullptr;
        PFN_vkCreateRenderPass create_render_pass = nullptr;
        PFN_vkCreateGraphicsPipelines create_graphics_pipelines = nullptr;
        PFN_vkCreateComputePipelines create_compute_pipelines = nullptr;
    };
    std::unordered_map<VkDevice, DeviceDispatch> devices;
    std::unordered_map<VkPhysicalDevice, VkInstance> pd_to_instance;
    bool logged_gpu_info = false;
};

WrapperState& state() {
    static WrapperState s;
    return s;
}

std::string get_android_prop(const char* name) {
#if defined(__ANDROID__)
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, value) > 0) {
        return std::string(value);
    }
#else
    (void)name;
#endif
    return {};
}

bool try_load_driver(WrapperState& s, const std::string& path) {
    // Clear previous dlerror
    dlerror();
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* err = dlerror();
        MALI_LOGW("dlopen(%s) failed: %s", path.c_str(), err ? err : "unknown");
        return false;
    }

    // Method 1: Standard Vulkan ICD export
    auto get_ipa = reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(
        dlsym(handle, "vk_icdGetInstanceProcAddr"));
    if (get_ipa) {
        s.driver_lib = handle;
        s.real_get_instance_proc_addr = get_ipa;
        s.real_get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            dlsym(handle, "vkGetDeviceProcAddr"));
        s.real_create_instance = reinterpret_cast<PFN_vkCreateInstance>(
            get_ipa(VK_NULL_HANDLE, "vkCreateInstance"));
        s.real_enum_inst_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            get_ipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        s.real_icd_negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
            dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion"));
        MALI_LOGI("Loaded ICD backend: %s", path.c_str());
        return true;
    }

    // Method 2: Android Vulkan HAL module (HMI -> hwvulkan_device_t)
    auto* hmi = reinterpret_cast<hw_module_t_min*>(dlsym(handle, "HMI"));
    if (hmi && hmi->methods && hmi->methods->open) {
        hw_device_t_min* dev = nullptr;
        int rc = hmi->methods->open(hmi, kHwVulkanDevice0, &dev);
        if (rc == 0 && dev) {
            auto* vk_dev = reinterpret_cast<hwvulkan_device_t_min*>(dev);
            if (vk_dev->GetInstanceProcAddr) {
                s.driver_lib = handle;
                s.hal_device = vk_dev;
                s.real_get_instance_proc_addr = vk_dev->GetInstanceProcAddr;
                s.real_create_instance = vk_dev->CreateInstance;
                s.real_enum_inst_ext = vk_dev->EnumerateInstanceExtensionProperties;
                if (!s.real_create_instance) {
                    s.real_create_instance = reinterpret_cast<PFN_vkCreateInstance>(
                        vk_dev->GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
                }
                MALI_LOGI("Loaded Android HAL backend (HMI): %s", path.c_str());
                return true;
            }
            if (dev->close) dev->close(dev);
        } else {
            MALI_LOGW("HMI->open(%s) failed: rc=%d", path.c_str(), rc);
        }
    }

    // Method 3: Direct vkGetInstanceProcAddr symbol (avoiding self/loader loops)
    auto direct_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(handle, "vkGetInstanceProcAddr"));
    if (direct_gipa) {
        s.driver_lib = handle;
        s.real_get_instance_proc_addr = direct_gipa;
        s.real_get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            dlsym(handle, "vkGetDeviceProcAddr"));
        s.real_create_instance = reinterpret_cast<PFN_vkCreateInstance>(
            direct_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        s.real_enum_inst_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            direct_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        MALI_LOGI("Loaded direct vkGetInstanceProcAddr backend: %s", path.c_str());
        return true;
    }

    MALI_LOGW("No Vulkan entry points found in %s", path.c_str());
    dlclose(handle);
    return false;
}

void init_backend() {
    WrapperState& s = state();
    std::call_once(s.init_once, [&s]() {
        s.config = mali_g615::load_config();
        s.optimizer = std::make_unique<mali_g615::SpirvOptimizer>(s.config);

        std::vector<std::string> candidates;
        if (!s.config.system_vulkan_path.empty()) {
            candidates.push_back(s.config.system_vulkan_path);
        }

        // Respect Android's actual ro.hardware.vulkan property first
        const std::string hw_vk = get_android_prop("ro.hardware.vulkan");
        if (!hw_vk.empty()) {
            candidates.push_back("/vendor/lib64/hw/vulkan." + hw_vk + ".so");
            candidates.push_back("/vendor/lib64/hw/vulkan." + hw_vk + ".mali.so");
            MALI_LOGI("ro.hardware.vulkan=%s", hw_vk.c_str());
        }

        // Poco X6 Pro 5G / MediaTek Dimensity 8300-Ultra known vendor paths
        candidates.push_back("/vendor/lib64/hw/vulkan.mt6897.so");
        candidates.push_back("/vendor/lib64/hw/vulkan.mali.so");
        candidates.push_back("/vendor/lib64/egl/libGLES_mali.so");
        candidates.push_back("vulkan.mt6897.so");
        candidates.push_back("vulkan.mali.so");
        candidates.push_back("libGLES_mali.so");

        // Deliberately do NOT fall back to /system/lib64/libvulkan.so because
        // calling the Android loader from inside an ICD loaded by adrenotools
        // can cause infinite recursion and an instant crash.
        for (const auto& path : candidates) {
            if (try_load_driver(s, path)) {
                MALI_LOGI("Config: spirvOpt=%d stripDbg=%d relaxFP16=%d optStore=%d",
                          s.config.enable_spirv_opt ? 1 : 0,
                          s.config.strip_debug_info ? 1 : 0,
                          s.config.relax_fragment_precision ? 1 : 0,
                          s.config.optimize_transient_store_op ? 1 : 0);
                return;
            }
        }

        MALI_LOGE("FATAL: Failed to load any vendor Mali Vulkan backend!");
    });
}

// --- Wrapped Device Commands ---

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateShaderModule(
    VkDevice device,
    const VkShaderModuleCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkShaderModule* pShaderModule) {
    WrapperState& s = state();
    PFN_vkCreateShaderModule next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.devices.find(device);
        if (it != s.devices.end()) next = it->second.create_shader_module;
    }
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;

    if (s.optimizer && pCreateInfo && pCreateInfo->pCode && pCreateInfo->codeSize >= 20 &&
        (s.config.enable_spirv_opt || s.config.log_shader_stats)) {
        auto opt_res = s.optimizer->optimize(pCreateInfo->pCode, pCreateInfo->codeSize);
        if (opt_res.stats.valid) {
            if (s.config.enable_logging && s.config.log_shader_stats) {
                MALI_LOGI("Shader %s", opt_res.stats.summary().c_str());
            }
            if (opt_res.stats.modified && !opt_res.words.empty()) {
                VkShaderModuleCreateInfo modified_info = *pCreateInfo;
                modified_info.pCode = opt_res.words.data();
                modified_info.codeSize = opt_res.words.size() * sizeof(uint32_t);
                return next(device, &modified_info, pAllocator, pShaderModule);
            }
        }
    }

    return next(device, pCreateInfo, pAllocator, pShaderModule);
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateRenderPass(
    VkDevice device,
    const VkRenderPassCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkRenderPass* pRenderPass) {
    WrapperState& s = state();
    PFN_vkCreateRenderPass next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.devices.find(device);
        if (it != s.devices.end()) next = it->second.create_render_pass;
    }
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;

    if (!pCreateInfo || pCreateInfo->attachmentCount == 0 || !pCreateInfo->pAttachments) {
        return next(device, pCreateInfo, pAllocator, pRenderPass);
    }

    std::vector<VkAttachmentDescription> patched_attachments;
    bool patched = false;

    for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
        const auto& att = pCreateInfo->pAttachments[i];
        const bool is_depth_stencil =
            (att.format == VK_FORMAT_D16_UNORM ||
             att.format == VK_FORMAT_D32_SFLOAT ||
             att.format == VK_FORMAT_D24_UNORM_S8_UINT ||
             att.format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
             att.format == VK_FORMAT_S8_UINT);

        if (is_depth_stencil &&
            att.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
            att.storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
            s.config.enable_logging && s.config.log_tbdr_warnings) {
            MALI_LOGW("TBDR warning: Depth/Stencil attachment[%u] fmt=%d uses LOAD+STORE",
                      i, static_cast<int>(att.format));
        }

        if (s.config.optimize_transient_store_op && is_depth_stencil &&
            att.finalLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
            att.storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
            pCreateInfo->subpassCount == 1) {
            if (!patched) {
                patched_attachments.assign(
                    pCreateInfo->pAttachments,
                    pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
                patched = true;
            }
            patched_attachments[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            patched_attachments[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
    }

    if (patched) {
        VkRenderPassCreateInfo modified_info = *pCreateInfo;
        modified_info.pAttachments = patched_attachments.data();
        return next(device, &modified_info, pAllocator, pRenderPass);
    }

    return next(device, pCreateInfo, pAllocator, pRenderPass);
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateGraphicsPipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* pAllocator,
    VkPipeline* pPipelines) {
    WrapperState& s = state();
    PFN_vkCreateGraphicsPipelines next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.devices.find(device);
        if (it != s.devices.end()) next = it->second.create_graphics_pipelines;
    }
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;

    const auto t0 = std::chrono::steady_clock::now();
    const VkResult res = next(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    const auto t1 = std::chrono::steady_clock::now();

    if (s.config.enable_logging && s.config.log_slow_pipelines) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        if (ms >= static_cast<long long>(s.config.slow_pipeline_threshold_ms)) {
            MALI_LOGW("Slow GraphicsPipeline compile: %u pipeline(s) took %lld ms",
                      createInfoCount, static_cast<long long>(ms));
        }
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateComputePipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkComputePipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* pAllocator,
    VkPipeline* pPipelines) {
    WrapperState& s = state();
    PFN_vkCreateComputePipelines next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.devices.find(device);
        if (it != s.devices.end()) next = it->second.create_compute_pipelines;
    }
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;

    const auto t0 = std::chrono::steady_clock::now();
    const VkResult res = next(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    const auto t1 = std::chrono::steady_clock::now();

    if (s.config.enable_logging && s.config.log_slow_pipelines) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        if (ms >= static_cast<long long>(s.config.slow_pipeline_threshold_ms)) {
            MALI_LOGW("Slow ComputePipeline compile: %u pipeline(s) took %lld ms",
                      createInfoCount, static_cast<long long>(ms));
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL wrapped_vkDestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks* pAllocator) {
    WrapperState& s = state();
    PFN_vkDestroyDevice next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.devices.find(device);
        if (it != s.devices.end()) {
            next = it->second.destroy_device;
            s.devices.erase(it);
        }
    }
    if (next) next(device, pAllocator);
}

// --- Wrapped Instance Commands ---

VKAPI_ATTR void VKAPI_CALL wrapped_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties* pProperties) {
    WrapperState& s = state();
    PFN_vkGetPhysicalDeviceProperties next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto pit = s.pd_to_instance.find(physicalDevice);
        if (pit != s.pd_to_instance.end()) {
            auto iit = s.instances.find(pit->second);
            if (iit != s.instances.end()) next = iit->second.get_pd_props;
        }
        if (!next && !s.instances.empty()) {
            next = s.instances.begin()->second.get_pd_props;
        }
    }
    if (!next && s.real_get_instance_proc_addr) {
        next = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            s.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkGetPhysicalDeviceProperties"));
    }
    if (next) {
        next(physicalDevice, pProperties);
        if (pProperties && s.config.enable_logging && !s.logged_gpu_info) {
            s.logged_gpu_info = true;
            MALI_LOGI("GPU detected: %s (vendor=0x%X device=0x%X api=%u.%u.%u driverVer=0x%X)",
                      pProperties->deviceName,
                      pProperties->vendorID,
                      pProperties->deviceID,
                      VK_VERSION_MAJOR(pProperties->apiVersion),
                      VK_VERSION_MINOR(pProperties->apiVersion),
                      VK_VERSION_PATCH(pProperties->apiVersion),
                      pProperties->driverVersion);
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkDevice* pDevice) {
    WrapperState& s = state();
    VkInstance owner_instance = VK_NULL_HANDLE;
    PFN_vkCreateDevice next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto pit = s.pd_to_instance.find(physicalDevice);
        if (pit != s.pd_to_instance.end()) {
            owner_instance = pit->second;
            auto iit = s.instances.find(owner_instance);
            if (iit != s.instances.end()) next = iit->second.create_device;
        }
        if (!next && !s.instances.empty()) {
            owner_instance = s.instances.begin()->first;
            next = s.instances.begin()->second.create_device;
        }
    }
    if (!next || !pCreateInfo) return VK_ERROR_INITIALIZATION_FAILED;

    VkDeviceCreateInfo mod_info = *pCreateInfo;
    VkPhysicalDeviceFeatures mod_features{};
    if (s.config.force_disable_robust_buffer_access && pCreateInfo->pEnabledFeatures) {
        mod_features = *pCreateInfo->pEnabledFeatures;
        mod_features.robustBufferAccess = VK_FALSE;
        mod_info.pEnabledFeatures = &mod_features;
    }

    const VkResult res = next(physicalDevice, &mod_info, pAllocator, pDevice);
    if (res == VK_SUCCESS && pDevice && *pDevice) {
        WrapperState::DeviceDispatch dd;
        PFN_vkGetDeviceProcAddr gdpa = s.real_get_device_proc_addr;
        if (!gdpa && s.real_get_instance_proc_addr) {
            gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                s.real_get_instance_proc_addr(owner_instance, "vkGetDeviceProcAddr"));
        }
        dd.get_device_proc_addr = gdpa;
        if (gdpa) {
            dd.destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(
                gdpa(*pDevice, "vkDestroyDevice"));
            dd.create_shader_module = reinterpret_cast<PFN_vkCreateShaderModule>(
                gdpa(*pDevice, "vkCreateShaderModule"));
            dd.create_render_pass = reinterpret_cast<PFN_vkCreateRenderPass>(
                gdpa(*pDevice, "vkCreateRenderPass"));
            dd.create_graphics_pipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(
                gdpa(*pDevice, "vkCreateGraphicsPipelines"));
            dd.create_compute_pipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(
                gdpa(*pDevice, "vkCreateComputePipelines"));
        }
        std::lock_guard<std::mutex> lock(s.mutex);
        s.devices[*pDevice] = dd;
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance) {
    init_backend();
    WrapperState& s = state();
    if (!s.real_get_instance_proc_addr) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    PFN_vkCreateInstance real_create = s.real_create_instance;
    if (!real_create) {
        real_create = reinterpret_cast<PFN_vkCreateInstance>(
            s.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkCreateInstance"));
    }
    if (!real_create) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const VkResult res = real_create(pCreateInfo, pAllocator, pInstance);
    if (res == VK_SUCCESS && pInstance && *pInstance) {
        WrapperState::InstanceDispatch id;
        id.create_device = reinterpret_cast<PFN_vkCreateDevice>(
            s.real_get_instance_proc_addr(*pInstance, "vkCreateDevice"));
        id.destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(
            s.real_get_instance_proc_addr(*pInstance, "vkDestroyInstance"));
        id.get_pd_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            s.real_get_instance_proc_addr(*pInstance, "vkGetPhysicalDeviceProperties"));
        id.get_pd_feats = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
            s.real_get_instance_proc_addr(*pInstance, "vkGetPhysicalDeviceFeatures"));
        std::lock_guard<std::mutex> lock(s.mutex);
        s.instances[*pInstance] = id;
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL wrapped_vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks* pAllocator) {
    WrapperState& s = state();
    PFN_vkDestroyInstance next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.instances.find(instance);
        if (it != s.instances.end()) {
            next = it->second.destroy_instance;
            s.instances.erase(it);
        }
        for (auto pit = s.pd_to_instance.begin(); pit != s.pd_to_instance.end();) {
            if (pit->second == instance) pit = s.pd_to_instance.erase(pit);
            else ++pit;
        }
    }
    if (next) next(instance, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkEnumerateInstanceExtensionProperties(
    const char* pLayerName,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    init_backend();
    WrapperState& s = state();
    if (s.real_enum_inst_ext) {
        return s.real_enum_inst_ext(pLayerName, pPropertyCount, pProperties);
    }
    if (s.real_get_instance_proc_addr) {
        auto fn = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            s.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        if (fn) return fn(pLayerName, pPropertyCount, pProperties);
    }
    return VK_ERROR_INCOMPATIBLE_DRIVER;
}

PFN_vkVoidFunction lookup_device_hook(const char* pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkCreateShaderModule") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateShaderModule);
    }
    if (std::strcmp(pName, "vkCreateRenderPass") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateRenderPass);
    }
    if (std::strcmp(pName, "vkCreateGraphicsPipelines") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateGraphicsPipelines);
    }
    if (std::strcmp(pName, "vkCreateComputePipelines") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateComputePipelines);
    }
    if (std::strcmp(pName, "vkDestroyDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkDestroyDevice);
    }
    return nullptr;
}

} // namespace

// --- Exported Vulkan ICD / Wrapper Symbols ---

VK_WRAPPER_EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* pSupportedVersion) {
    init_backend();
    WrapperState& s = state();
    if (s.real_icd_negotiate) {
        return s.real_icd_negotiate(pSupportedVersion);
    }
    if (pSupportedVersion && *pSupportedVersion > 5) {
        *pSupportedVersion = 5;
    }
    return VK_SUCCESS;
}

VK_WRAPPER_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    init_backend();
    if (auto hook = lookup_device_hook(pName)) {
        return hook;
    }
    WrapperState& s = state();
    PFN_vkGetDeviceProcAddr next = s.real_get_device_proc_addr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.devices.find(device);
        if (it != s.devices.end() && it->second.get_device_proc_addr) {
            next = it->second.get_device_proc_addr;
        }
    }
    return next ? next(device, pName) : nullptr;
}

VK_WRAPPER_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    init_backend();
    if (!pName) return nullptr;

    if (std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateInstance);
    }
    if (std::strcmp(pName, "vkDestroyInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkDestroyInstance);
    }
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkEnumerateInstanceExtensionProperties);
    }
    if (std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateDevice);
    }
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
    }
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkGetPhysicalDeviceProperties);
    }
    if (auto dev_hook = lookup_device_hook(pName)) {
        return dev_hook;
    }

    WrapperState& s = state();
    return s.real_get_instance_proc_addr ? s.real_get_instance_proc_addr(instance, pName) : nullptr;
}

VK_WRAPPER_EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* pName) {
    return vkGetInstanceProcAddr(instance, pName);
}
