#include <vulkan/vulkan.h>

#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "mali_g615_wrapper/config.h"
#include "mali_g615_wrapper/logging.h"
#include "mali_g615_wrapper/spirv_optimizer.h"

#define VK_WRAPPER_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

using PFN_vk_icdNegotiateLoaderICDInterfaceVersion = VkResult(VKAPI_PTR*)(uint32_t*);
using PFN_vk_icdGetInstanceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);

struct WrapperState {
    std::once_flag init_once;
    void* driver_lib = nullptr;
    PFN_vkGetInstanceProcAddr real_get_instance_proc_addr = nullptr;
    PFN_vkGetDeviceProcAddr real_get_device_proc_addr = nullptr;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion real_icd_negotiate = nullptr;

    mali_g615::WrapperConfig config;
    std::unique_ptr<mali_g615::SpirvOptimizer> optimizer;

    std::mutex mutex;
    std::unordered_map<VkInstance, PFN_vkCreateDevice> real_create_device;
    std::unordered_map<VkInstance, PFN_vkGetPhysicalDeviceProperties> real_get_pd_props;
    std::unordered_map<VkInstance, PFN_vkGetPhysicalDeviceFeatures> real_get_pd_feats;

    struct DeviceDispatch {
        PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
        PFN_vkCreateShaderModule create_shader_module = nullptr;
        PFN_vkCreateRenderPass create_render_pass = nullptr;
        PFN_vkCreateGraphicsPipelines create_graphics_pipelines = nullptr;
        PFN_vkCreateComputePipelines create_compute_pipelines = nullptr;
    };
    std::unordered_map<VkDevice, DeviceDispatch> devices;
    bool logged_gpu_info = false;
};

WrapperState& state() {
    static WrapperState s;
    return s;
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
        // Poco X6 Pro 5G (MediaTek Dimensity 8300-Ultra, Mali-G615 MC6)
        candidates.push_back("/vendor/lib64/hw/vulkan.mt6897.so");
        // Generic Mali vendor ICD names on MediaTek/Android devices
        candidates.push_back("/vendor/lib64/hw/vulkan.mali.so");
        candidates.push_back("/vendor/lib64/egl/libGLES_mali.so");
        candidates.push_back("/system/lib64/libvulkan.so");

        for (const auto& path : candidates) {
            void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!handle) {
                continue;
            }
            auto get_ipa = reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(
                dlsym(handle, "vk_icdGetInstanceProcAddr"));
            if (!get_ipa) {
                get_ipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                    dlsym(handle, "vkGetInstanceProcAddr"));
            }
            if (!get_ipa) {
                dlclose(handle);
                continue;
            }

            s.driver_lib = handle;
            s.real_get_instance_proc_addr = get_ipa;
            s.real_get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                dlsym(handle, "vkGetDeviceProcAddr"));
            s.real_icd_negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
                dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion"));

            if (s.config.enable_logging) {
                MALI_LOGI("Loaded backend Mali Vulkan driver: %s (spirvOpt=%d stripDbg=%d relaxFP16=%d)",
                          path.c_str(),
                          s.config.enable_spirv_opt ? 1 : 0,
                          s.config.strip_debug_info ? 1 : 0,
                          s.config.relax_fragment_precision ? 1 : 0);
            }
            return;
        }

        MALI_LOGE("Failed to load any backend Mali Vulkan driver library!");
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

    if (pCreateInfo && pCreateInfo->pCode && pCreateInfo->codeSize >= 20 &&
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

    // TBDR check: flag LOAD_OP_LOAD + STORE_OP_STORE on depth/stencil attachments,
    // which causes expensive tile-memory <-> DDR traffic on Mali-G615.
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
            MALI_LOGW("TBDR warning: Depth/Stencil attachment[%u] fmt=%d uses LOAD+STORE (DDR bandwidth hit on Mali-G615)",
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

// --- Wrapped Instance Commands ---

VKAPI_ATTR void VKAPI_CALL wrapped_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties* pProperties) {
    WrapperState& s = state();
    PFN_vkGetPhysicalDeviceProperties next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.real_get_pd_props.empty()) {
            next = s.real_get_pd_props.begin()->second;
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
    PFN_vkCreateDevice next = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.real_create_device.empty()) {
            next = s.real_create_device.begin()->second;
        }
    }
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;

    VkDeviceCreateInfo mod_info = *pCreateInfo;
    VkPhysicalDeviceFeatures mod_features{};
    if (s.config.force_disable_robust_buffer_access && pCreateInfo && pCreateInfo->pEnabledFeatures) {
        mod_features = *pCreateInfo->pEnabledFeatures;
        mod_features.robustBufferAccess = VK_FALSE;
        mod_info.pEnabledFeatures = &mod_features;
        if (s.config.enable_logging) {
            MALI_LOGI("Disabled robustBufferAccess per config (Mali-G615 perf test mode)");
        }
    }

    const VkResult res = next(physicalDevice, &mod_info, pAllocator, pDevice);
    if (res == VK_SUCCESS && pDevice && *pDevice) {
        WrapperState::DeviceDispatch dd;
        PFN_vkGetDeviceProcAddr gdpa = s.real_get_device_proc_addr;
        if (!gdpa && s.real_get_instance_proc_addr) {
            gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                s.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
        }
        dd.get_device_proc_addr = gdpa;
        if (gdpa) {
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
    auto real_create = reinterpret_cast<PFN_vkCreateInstance>(
        s.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!real_create) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const VkResult res = real_create(pCreateInfo, pAllocator, pInstance);
    if (res == VK_SUCCESS && pInstance && *pInstance) {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.real_create_device[*pInstance] = reinterpret_cast<PFN_vkCreateDevice>(
            s.real_get_instance_proc_addr(*pInstance, "vkCreateDevice"));
        s.real_get_pd_props[*pInstance] = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            s.real_get_instance_proc_addr(*pInstance, "vkGetPhysicalDeviceProperties"));
        s.real_get_pd_feats[*pInstance] = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
            s.real_get_instance_proc_addr(*pInstance, "vkGetPhysicalDeviceFeatures"));
    }
    return res;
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
