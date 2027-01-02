// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstring>
#include <thread>
#if defined(__x86_64__)
#include <cpuid.h>
#endif
#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "bbport_settings.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/types.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "bbport_toggles.h"
#include "engine/vram_census.h"
#include "video_core/renderer_vulkan/vk_vram_owners.h"
#include "lantern_anti_lag.h"
#include "lantern_switches.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_breadcrumbs.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_streamline.h"
#include "video_core/renderer_vulkan/vk_fsr4vk.h"
#include "video_core/renderer_vulkan/vk_fsr_framegen.h"
#include "video_core/renderer_vulkan/vk_fsr_framegen_rules.h"
#include "video_core/renderer_vulkan/vk_fsr_sdk.h"
#include "video_core/renderer_vulkan/vk_occlusion.h"
#include "video_core/renderer_vulkan/vk_optiscaler.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_xess.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {

/// bbport: the CPU in the session log (crash reports came without it). XCR0 says which extended
/// state Windows saves below rsp on a fault: the Intel effect crash (notes/intel-sfx-crash.md).
void PrintCpu() {
#if defined(__x86_64__)
    unsigned a = 0, b = 0, c = 0, d = 0;
    char brand[49] = {};
    if (__get_cpuid(0x80000000, &a, &b, &c, &d) && a >= 0x80000004) {
        for (unsigned leaf = 0; leaf < 3; ++leaf) {
            unsigned r[4];
            __get_cpuid(0x80000002 + leaf, &r[0], &r[1], &r[2], &r[3]);
            std::memcpy(brand + leaf * 16, r, 16);
        }
    }
    const char* name = brand;
    while (*name == ' ') {
        ++name;
    }
    unsigned long long xcr0 = 0;
    if (__get_cpuid(1, &a, &b, &c, &d) && (c & (1u << 27))) { // OSXSAVE
        unsigned lo = 0, hi = 0;
        asm volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        xcr0 = (static_cast<unsigned long long>(hi) << 32) | lo;
    }
    std::printf("CPU: %s, %u hardware threads, XSAVE state 0x%llx\n", *name ? name : "(unknown)",
                std::thread::hardware_concurrency(), xcr0);
#endif
}

std::vector<vk::PhysicalDevice> EnumeratePhysicalDevices(vk::UniqueInstance& instance) {
    auto [devices_result, devices] = instance->enumeratePhysicalDevices();
    ASSERT_MSG(devices_result == vk::Result::eSuccess, "Failed to enumerate physical devices: {}",
               vk::to_string(devices_result));
    return std::move(devices);
}

std::vector<std::string> GetSupportedExtensions(vk::PhysicalDevice physical) {
    const auto [extensions_result, extensions] = physical.enumerateDeviceExtensionProperties();
    if (extensions_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not query supported extensions: {}",
                  vk::to_string(extensions_result));
        return {};
    }
    std::vector<std::string> supported_extensions;
    supported_extensions.reserve(extensions.size());
    for (const auto& extension : extensions) {
        supported_extensions.emplace_back(extension.extensionName.data());
    }
    return supported_extensions;
}

// bbport: BB_VK_HIDE=<names or families, comma-separated>: those extensions are treated as missing,
// so the paths of older GPUs run on this one (docs/COMPATIBILITY.md). The families are what
// players' logs show their drivers lack (0.9.37: "Extension ... unavailable").
static void HideExtensions(std::vector<std::string>& available) {
    const char* env = std::getenv("BB_VK_HIDE");
    if (!env || !*env) {
        return;
    }
    static constexpr std::string_view amd_only[] = {
        "VK_AMD_gcn_shader", "VK_AMD_mixed_attachment_samples",
        "VK_AMD_shader_explicit_vertex_parameter", "VK_AMD_shader_image_load_store_lod",
        "VK_AMD_shader_trinary_minmax", "VK_AMD_anti_lag"};
    static constexpr std::string_view nvidia_only[] = {
        "VK_NV_framebuffer_mixed_samples", "VK_NVX_binary_import", "VK_NVX_image_view_handle",
        "VK_NV_low_latency2"};
    const auto family = [](std::string_view name) -> std::vector<std::string_view> {
        std::vector<std::string_view> set;
        if (name == "nvidia" || name == "gtx10") { // RTX 20-50, GTX 16; GTX 10 and older below
            set = {"VK_EXT_shader_stencil_export", "VK_EXT_shader_atomic_float2"};
            set.insert(set.end(), std::begin(amd_only), std::end(amd_only));
            if (name == "gtx10") {
                set.insert(set.end(), {"VK_KHR_fragment_shader_barycentric",
                                       "VK_KHR_compute_shader_derivatives", "VK_KHR_maintenance8"});
            }
        } else if (name == "rdna" || name == "polaris") { // RX 5000-9000; RX 400/500, Vega, old APUs
            set = {"VK_EXT_attachment_feedback_loop_dynamic_state", "VK_EXT_shader_float8"};
            set.insert(set.end(), std::begin(nvidia_only), std::end(nvidia_only));
            if (name == "polaris") { // AMD's legacy driver (2.0.279)
                set.insert(set.end(),
                           {"VK_EXT_vertex_input_dynamic_state", "VK_EXT_image_2d_view_of_3d",
                            "VK_KHR_maintenance5", "VK_KHR_maintenance8",
                            "VK_KHR_compute_shader_derivatives", "VK_KHR_cooperative_matrix",
                            "VK_EXT_shader_atomic_float2", "VK_AMD_anti_lag"});
            }
        }
        return set;
    };
    std::vector<std::string> hidden;
    for (std::string_view rest{env}; !rest.empty();) {
        const auto comma = rest.find(',');
        const auto name = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        const auto set = family(name);
        if (set.empty()) {
            hidden.emplace_back(name);
        }
        for (const auto extension : set) {
            hidden.emplace_back(extension);
        }
    }
    const auto before = available.size();
    std::erase_if(available, [&](const std::string& name) {
        return std::ranges::find(hidden, name) != hidden.end();
    });
    std::printf("GPU: %zu Vulkan extensions hidden for testing (BB_VK_HIDE=%s)\n",
                before - available.size(), env);
}

vk::FormatProperties3 GetFormatProperties(vk::PhysicalDevice physical, vk::Format format) {
    vk::FormatProperties3 properties3{};
    vk::FormatProperties2 properties2 = {
        .pNext = &properties3,
    };
    physical.getFormatProperties2(format, &properties2);
    return properties3;
}

std::unordered_map<vk::Format, vk::FormatProperties3> GetFormatProperties(
    vk::PhysicalDevice physical) {
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    for (const auto& format_info : LiverpoolToVK::SurfaceFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    for (const auto& format_info : LiverpoolToVK::DepthFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    // Other miscellaneous formats, e.g. for color buffers, swizzles, or compatibility
    static constexpr std::array misc_formats = {
        vk::Format::eA2R10G10B10UnormPack32,
        vk::Format::eB8G8R8A8Unorm,
        vk::Format::eB8G8R8A8Srgb,
        vk::Format::eD24UnormS8Uint,
    };
    for (const auto& format : misc_formats) {
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    return format_properties;
}

std::string GetReadableVersion(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

} // Anonymous namespace

Instance::Instance(bool enable_validation, bool enable_crash_diagnostic)
    : instance{CreateInstance(Frontend::WindowSystemType::Headless, enable_validation,
                              enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {}

Instance::Instance(Frontend::WindowSDL& window, s32 physical_device_index,
                   bool enable_validation /*= false*/, bool enable_crash_diagnostic /*= false*/)
    : Instance(window.GetWindowInfo(), physical_device_index, enable_validation, enable_crash_diagnostic) {}

Instance::Instance(s32 index, bool validation)
    : Instance(Frontend::WindowSystemInfo{}, index, validation, false) {}

Instance::Instance(const Frontend::WindowSystemInfo& window_info, s32 physical_device_index,
                   bool enable_validation, bool enable_crash_diagnostic)
    : instance{CreateInstance(window_info.type, enable_validation, enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {
    if (enable_validation) {
        debug_callback = CreateDebugCallback(*instance);
    }
    const std::size_t num_physical_devices = static_cast<u16>(physical_devices.size());
    ASSERT_MSG(num_physical_devices > 0, "No physical devices found");
    LOG_INFO(Render_Vulkan, "Found {} physical devices", num_physical_devices);

    if (physical_device_index < 0) {
        std::vector<
            std::tuple<size_t, vk::PhysicalDeviceProperties2, vk::PhysicalDeviceMemoryProperties>>
            properties2{};
        for (auto const& physical : physical_devices) {
            properties2.emplace_back(properties2.size(), physical.getProperties2(),
                                     physical.getMemoryProperties());
        }
        std::sort(properties2.begin(), properties2.end(), [](const auto& left, const auto& right) {
            const vk::PhysicalDeviceProperties& left_prop = std::get<1>(left).properties;
            const vk::PhysicalDeviceProperties& right_prop = std::get<1>(right).properties;
            const bool left_supports_api = left_prop.apiVersion >= TargetVulkanApiVersion;
            const bool right_supports_api = right_prop.apiVersion >= TargetVulkanApiVersion;
            if (left_supports_api != right_supports_api) {
                return left_supports_api;
            }

            const bool left_is_discrete =
                left_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            const bool right_is_discrete =
                right_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            if (left_is_discrete != right_is_discrete) {
                return left_is_discrete;
            }

            // Software renderers advertise system memory as device local, so they
            // would win the memory comparison below against real hardware.
            const bool left_is_cpu = left_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            const bool right_is_cpu = right_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            if (left_is_cpu != right_is_cpu) {
                return right_is_cpu;
            }

            constexpr auto get_mem = [](const vk::PhysicalDeviceMemoryProperties& mem) -> size_t {
                size_t max = 0;
                for (u32 i = 0; i < mem.memoryHeapCount; i++) {
                    const vk::MemoryHeap& heap = mem.memoryHeaps[i];
                    if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal && heap.size > max) {
                        max = heap.size;
                    }
                }
                return max;
            };
            size_t left_mem_size = get_mem(std::get<2>(left));
            size_t right_mem_size = get_mem(std::get<2>(right));
            return left_mem_size > right_mem_size;
        });
        physical_device = physical_devices[std::get<0>(properties2[0])];
    } else {
        ASSERT_MSG(physical_device_index < num_physical_devices,
                   "Invalid physical device index {} provided when only {} devices exist",
                   physical_device_index, num_physical_devices);

        physical_device = physical_devices[physical_device_index];
    }

    available_extensions = GetSupportedExtensions(physical_device);
    HideExtensions(available_extensions);
    format_properties = GetFormatProperties(physical_device);
    properties = physical_device.getProperties();
    memory_properties = physical_device.getMemoryProperties();
    CollectDeviceParameters();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by device!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));

    CreateDevice();
    if (address_binding_report) {
        address_report = Breadcrumbs::CreateAddressReport(*instance);
    }
    CollectPhysicalMemoryInfo();
    CollectImageFormatInfo();
    CollectToolingInfo();
}

Instance::~Instance() {
    // bbport: Streamline goes before the device (the presenter's swapchain went already).
    LanternAntiLag::Shutdown();
    Streamline::Shutdown();
    ImGui::Core::Shutdown(GetDevice());
    vmaDestroyAllocator(allocator);
}

std::string Instance::GetDriverVersionName() {
    // Extracted from
    // https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/5dddea46ea1120b0df14eef8f15ff8e318e35462/functions.php#L308-L314
    const u32 version = properties.driverVersion;
    if (driver_id == vk::DriverId::eNvidiaProprietary) {
        const u32 major = (version >> 22) & 0x3ff;
        const u32 minor = (version >> 14) & 0x0ff;
        const u32 secondary = (version >> 6) & 0x0ff;
        const u32 tertiary = version & 0x003f;
        return fmt::format("{}.{}.{}.{}", major, minor, secondary, tertiary);
    }
    if (driver_id == vk::DriverId::eIntelProprietaryWindows) {
        const u32 major = version >> 14;
        const u32 minor = version & 0x3fff;
        return fmt::format("{}.{}", major, minor);
    }
    return GetReadableVersion(version);
}

bool Instance::CreateDevice() {
    const vk::StructureChain feature_chain = physical_device.getFeatures2<
        vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
        vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features,
        vk::PhysicalDeviceRobustness2FeaturesEXT,
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT,
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT, vk::PhysicalDeviceShaderClockFeaturesKHR,
        vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR,
        vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE,
        vk::PhysicalDeviceCooperativeMatrixFeaturesKHR, vk::PhysicalDeviceShaderFloat8FeaturesEXT,
        vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT,
        vk::PhysicalDeviceAccelerationStructureFeaturesKHR,
        vk::PhysicalDeviceRayQueryFeaturesKHR,
        vk::PhysicalDeviceDescriptorBufferFeaturesEXT, vk::PhysicalDeviceFaultFeaturesEXT,
        vk::PhysicalDeviceAddressBindingReportFeaturesEXT,
        vk::PhysicalDeviceAntiLagFeaturesAMD>();
    features = feature_chain.get().features;

    const vk::StructureChain properties_chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    vk11_props = properties_chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = properties_chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = properties_chain.get<vk::PhysicalDeviceVulkan13Properties>();
    push_descriptor_props = properties_chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    LOG_INFO(Render_Vulkan, "Physical device subgroup size {}", vk11_props.subgroupSize);

    if (available_extensions.empty()) {
        LOG_CRITICAL(Render_Vulkan, "No extensions supported by device.");
        return false;
    }

    boost::container::static_vector<const char*, 64> enabled_extensions;
    const auto add_extension = [&](std::string_view extension) -> bool {
        const auto result =
            std::find_if(available_extensions.begin(), available_extensions.end(),
                         [&](const std::string& name) { return name == extension; });

        if (result != available_extensions.end()) {
            LOG_INFO(Render_Vulkan, "Enabling extension: {}", extension);
            enabled_extensions.push_back(extension.data());
            return true;
        }

        LOG_WARNING(Render_Vulkan, "Extension {} unavailable.", extension);
        return false;
    };

    // Required
    ASSERT_MSG(add_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}",
               VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);

    const auto robustness2_features = feature_chain.get<vk::PhysicalDeviceRobustness2FeaturesEXT>();
    ASSERT_MSG(robustness2_features.robustBufferAccess2,
               "Required Vulkan feature unavailable: robustBufferAccess2");
    ASSERT_MSG(robustness2_features.robustImageAccess2,
               "Required Vulkan feature unavailable: robustImageAccess2");
    ASSERT_MSG(robustness2_features.nullDescriptor,
               "Required Vulkan feature unavailable: nullDescriptor");

    // Optional
    maintenance_5 = add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    maintenance_8 = add_extension(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
    // bbport: GPU breadcrumbs (vk_breadcrumbs.h).
    buffer_marker = add_extension(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    device_fault = feature_chain.get<vk::PhysicalDeviceFaultFeaturesEXT>().deviceFault &&
                   add_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    const bool fault_vendor_binary =
        device_fault && feature_chain.get<vk::PhysicalDeviceFaultFeaturesEXT>().deviceFaultVendorBinary;
    address_binding_report =
        device_fault &&
        feature_chain.get<vk::PhysicalDeviceAddressBindingReportFeaturesEXT>().reportAddressBinding &&
        !(std::getenv("BB_ADDRESS_REPORT") && std::getenv("BB_ADDRESS_REPORT")[0] == '0') &&
        add_extension(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
    attachment_feedback_loop = add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    if (attachment_feedback_loop) {
        attachment_feedback_loop =
            add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
        if (!attachment_feedback_loop) {
            // We want both extensions so remove the first if the second isn't available
            enabled_extensions.pop_back();
        }
    }
    depth_range_unrestricted = add_extension(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    dynamic_state_3 = add_extension(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    if (dynamic_state_3) {
        dynamic_state_3_features =
            feature_chain.get<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- extendedDynamicState3ColorWriteMask: {}",
                 dynamic_state_3_features.extendedDynamicState3ColorWriteMask);
    }
    const auto has_extension = [&](std::string_view name) {
        return std::ranges::find(available_extensions, name) != available_extensions.end();
    };
    if (Lantern::Switches::Get().gpl_fast_link && has_extension(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
        has_extension(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        const auto gpl_features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                               vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>();
        const auto gpl_properties = physical_device.getProperties2<
            vk::PhysicalDeviceProperties2, vk::PhysicalDeviceGraphicsPipelineLibraryPropertiesEXT>();
        gpl_fast_link =
            gpl_features.get<vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>().graphicsPipelineLibrary &&
            gpl_properties.get<vk::PhysicalDeviceGraphicsPipelineLibraryPropertiesEXT>().graphicsPipelineLibraryFastLinking &&
            add_extension(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            add_extension(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    }
    custom_border_color = add_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    depth_clip_control = add_extension(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    depth_clip_enable = add_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    vertex_input_dynamic_state = add_extension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    list_restart = add_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    if (list_restart) {
        list_restart_features =
            feature_chain.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- primitiveTopologyListRestart: {}",
                 list_restart_features.primitiveTopologyListRestart);
        LOG_INFO(Render_Vulkan, "- primitiveTopologyPatchListRestart: {}",
                 list_restart_features.primitiveTopologyPatchListRestart);
    }
    const char* amd_env = std::getenv("BB_AMD_SHADER_EXT");
    const bool amd_shader_ext = !amd_env || amd_env[0] != '0';
    if (!amd_shader_ext) {
        std::printf("GPU: AMD shader extensions off (BB_AMD_SHADER_EXT=0)\n");
    }
    amd_shader_explicit_vertex_parameter =
        amd_shader_ext && add_extension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    if (!amd_shader_explicit_vertex_parameter) {
        fragment_shader_barycentric =
            add_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
    provoking_vertex = add_extension(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    shader_stencil_export = add_extension(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    image_load_store_lod =
        amd_shader_ext && add_extension(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    amd_gcn_shader = amd_shader_ext && add_extension(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    amd_shader_trinary_minmax =
        amd_shader_ext && add_extension(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    const char* mixed_env = std::getenv("BB_MIXED_SAMPLES");
    const bool mixed_samples = !mixed_env || mixed_env[0] != '0';
    if (!mixed_samples) {
        std::printf("GPU: mixed sample counts off: color targets take the depth's (BB_MIXED_SAMPLES=0)\n");
    }
    nv_framebuffer_mixed_samples =
        mixed_samples && add_extension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    amd_mixed_attachment_samples =
        mixed_samples && add_extension(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    shader_atomic_float = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
    shader_atomic_float2 = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME);
    if (shader_atomic_float2) {
        shader_atomic_float2_features =
            feature_chain.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- shaderBufferFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax);
        LOG_INFO(Render_Vulkan, "- shaderImageFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderImageFloat32AtomicMinMax);
    }
    workgroup_memory_explicit_layout =
        add_extension(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    if (workgroup_memory_explicit_layout) {
        workgroup_memory_explicit_layout_features =
            feature_chain.get<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayout: {}",
                 workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout);
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayoutScalarBlockLayout: {}",
                 workgroup_memory_explicit_layout_features
                     .workgroupMemoryExplicitLayoutScalarBlockLayout);
        LOG_INFO(
            Render_Vulkan, "- workgroupMemoryExplicitLayout16BitAccess: {}",
            workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess);
    }
    image_2d_view_of_3d = add_extension(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    if (image_2d_view_of_3d) {
        image_2d_view_of_3d_features =
            feature_chain.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- image2DViewOf3D: {}",
                 image_2d_view_of_3d_features.image2DViewOf3D);
        LOG_INFO(Render_Vulkan, "- sampler2DViewOf3D: {}",
                 image_2d_view_of_3d_features.sampler2DViewOf3D);
    }
    image_view_min_lod = add_extension(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
    supports_memory_budget = add_extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    // bbport: guest direct memory allocated here and mapped by the runtime (BbGuestMemory).
    guest_memory_export = add_extension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                          add_extension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    // bbport: on Windows the GPU imports the game's memory itself (BbGuestMemory, the PC memory
    // model); only asked for with it, so the default path keeps the device as it was.
    if (const char* env = std::getenv("BB_GUEST_IN_PLACE"); env && env[0] == '1') {
        guest_memory_import = add_extension(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    }
    // bbport: FSR 4 v07 INT8 (vk_temporal_upscaler): quad derivatives in compute shaders.
    compute_shader_derivatives = add_extension(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    // bbport: FSR 4.1.1 passes (dot2 of halves accumulated in float, as vkd3d-proton translates them).
    mixed_float_dot_product =
        feature_chain.get<vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE>()
            .shaderMixedFloatDotProductFloat16AccFloat32 &&
        add_extension(VK_VALVE_SHADER_MIXED_FLOAT_DOT_PRODUCT_EXTENSION_NAME);
    // bbport: FSR 4.1.1's FP8 variant (RDNA4): FP8 cooperative matrices. Cooperative matrices
    // alone (FP16) run it emulated, for testing (BB_FSR411_VARIANT=fp8emu).
    cooperative_matrix =
        feature_chain.get<vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>().cooperativeMatrix &&
        add_extension(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    shader_float8 =
        cooperative_matrix &&
        feature_chain.get<vk::PhysicalDeviceShaderFloat8FeaturesEXT>().shaderFloat8CooperativeMatrix &&
        add_extension(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    if (compute_shader_derivatives) {
        compute_shader_derivatives_features =
            feature_chain.get<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    }
    // bbport: NVIDIA NGX (DLSS) needs these besides push descriptors and buffer device address
    // (NVSDK_NGX_VULKAN_RequiredExtensions); only NVIDIA drivers expose them.
    const bool nvx_binary_import = add_extension(VK_NVX_BINARY_IMPORT_EXTENSION_NAME);
    dlss_extensions =
        add_extension(VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME) && nvx_binary_import;
    shader_clock = add_extension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    if (shader_clock) {
        shader_clock_features = feature_chain.get<vk::PhysicalDeviceShaderClockFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- shaderSubgroupClock: {}",
                 shader_clock_features.shaderSubgroupClock);
    }
    const bool calibrated_timestamps =
        TRACY_GPU_ENABLED ? add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) : false;
    // bbport: HDR output (vk_swapchain.cpp): the display's luminance for the HDR swapchain.
    hdr_metadata = add_extension(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    // bbport (0.9.37 beta 6): NVIDIA's low latency extension for its boost hint alone (Swapchain:
    // GPU clocks held up while the engine leaves the GPU idle between its waits; an RTX 3070 ran
    // 45-59 FPS without it and 106 with Reflex Boost through Streamline). Streamline adds and
    // drives the extension itself when it is loaded, and OptiScaler hooks the device's creation
    // (it may add Reflex's extensions too). BB_NV_BOOST=0: not used.
    if (!Streamline::Loaded() && !OptiScaler::Detect().loaded &&
        !(std::getenv("BB_NV_BOOST") && std::getenv("BB_NV_BOOST")[0] == '0') &&
        std::ranges::find(available_extensions, std::string{VK_NV_LOW_LATENCY_2_EXTENSION_NAME}) !=
            available_extensions.end()) {
        low_latency_boost = add_extension(VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
                            add_extension(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
    }
    if (LanternAntiLag::Allowed() && !Streamline::Loaded() && !OptiScaler::Detect().loaded &&
        feature_chain.get<vk::PhysicalDeviceAntiLagFeaturesAMD>().antiLag &&
        std::ranges::find(available_extensions, std::string{VK_AMD_ANTI_LAG_EXTENSION_NAME}) !=
            available_extensions.end()) {
        anti_lag = add_extension(VK_AMD_ANTI_LAG_EXTENSION_NAME);
    }
    // bbport (Windows): BB_EXCLUSIVE_FULLSCREEN=0 keeps the swapchain from ever becoming
    // exclusive fullscreen (vk_swapchain.cpp), so a driver cannot switch Windows HDR off for an
    // SDR image. Off by default: the driver's exclusive mode has the lowest latency and keeps
    // G-SYNC "fullscreen only" working, HDR output keeps HDR on by itself, and the launcher turns
    // Windows HDR back on after the game.
    const char* exclusive = std::getenv("BB_EXCLUSIVE_FULLSCREEN");
    if (const char* fse = FullScreenExclusiveExtensionName();
        fse && exclusive && exclusive[0] == '0' &&
        IsInstanceExtensionEnabled(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
        full_screen_exclusive = add_extension(fse);
    }

    const auto family_properties = physical_device.getQueueFamilyProperties();
    if (family_properties.empty()) {
        LOG_CRITICAL(Render_Vulkan, "Physical device reported no queues.");
        return false;
    }

    bool graphics_queue_found = false;
    for (std::size_t i = 0; i < family_properties.size(); i++) {
        const u32 index = static_cast<u32>(i);
        if (family_properties[i].queueFlags & vk::QueueFlagBits::eGraphics) {
            queue_family_index = index;
            graphics_queue_found = true;
        }
    }

    if (!graphics_queue_found) {
        LOG_CRITICAL(Render_Vulkan, "Unable to find graphics and/or present queues.");
        return false;
    }

    static constexpr std::array queue_priorities = {1.0f};
    const vk::DeviceQueueCreateInfo queue_info = {
        .queueFamilyIndex = queue_family_index,
        .queueCount = static_cast<u32>(queue_priorities.size()),
        .pQueuePriorities = queue_priorities.data(),
    };
    // bbport: a queue of a compute and transfer family without graphics, for reading back GPU
    // data the GPU finished writing long ago without waiting behind the queued frame
    // (BufferCache::DownloadMemory). BB_READBACK_QUEUE=0 turns it off.
    std::array<vk::DeviceQueueCreateInfo, 2> queue_infos{queue_info};
    u32 queue_info_count = 1;
    if (const char* env = std::getenv("BB_READBACK_QUEUE"); !env || env[0] != '0') {
        for (std::size_t i = 0; i < family_properties.size(); i++) {
            const auto flags = family_properties[i].queueFlags;
            if (!(flags & vk::QueueFlagBits::eGraphics) && (flags & vk::QueueFlagBits::eCompute) &&
                family_properties[i].queueCount > 0) {
                readback_family_index = static_cast<u32>(i);
                queue_infos[1] = vk::DeviceQueueCreateInfo{
                    .queueFamilyIndex = readback_family_index,
                    .queueCount = 1,
                    .pQueuePriorities = queue_priorities.data(),
                };
                queue_info_count = 2;
                break;
            }
        }
    }
    static const std::array<float, 32> fsr_fg_priorities = [] {
        std::array<float, 32> priorities{};
        priorities.fill(1.0f);
        return priorities;
    }();
    std::vector<vk::DeviceQueueCreateInfo> fsr_fg_infos;
    FsrFgRules::QueuePlan fsr_fg_plan;
    if (FsrFrameGen::SelectedAtStart()) {
        const char* why = nullptr;
        if (!FsrFrameGen::FilesPresent()) {
            why = "amd_fidelityfx_framegeneration_vk.dll or the FSR SDK loader is missing from fsr_sdk";
        } else if (!OptiScaler::Detect().frame_generation.empty()) {
            why = "OptiScaler's own frame generation is on";
        } else {
            std::vector<FsrFgRules::Family> families;
            for (u32 i = 0; i < family_properties.size(); ++i) {
                families.push_back({u32(family_properties[i].queueFlags),
                                    std::min<u32>(family_properties[i].queueCount, u32(fsr_fg_priorities.size())),
                                    QueueFamilyCanPresent(*instance, physical_device, i)});
            }
            fsr_fg_plan = FsrFgRules::PlanQueues(families, queue_family_index, readback_family_index, true);
            if (fsr_fg_plan.Extra()) {
                const auto add = [&](u32 family) {
                    if (family < fsr_fg_plan.counts.size() && fsr_fg_plan.counts[family]) {
                        fsr_fg_infos.push_back({.queueFamilyIndex = family,
                                                .queueCount = fsr_fg_plan.counts[family],
                                                .pQueuePriorities = fsr_fg_priorities.data()});
                        fsr_fg_plan.counts[family] = 0;
                    }
                };
                const auto counts = fsr_fg_plan.counts;
                add(queue_family_index);
                add(readback_family_index);
                for (u32 i = 0; i < counts.size(); ++i) {
                    add(i);
                }
                fsr_fg_plan.counts = counts;
                std::printf("AMD FSR Frame Generation: queues present %u.%u, image acquire %u.%u, "
                            "async compute %s (the game's is %u.0)\n",
                            fsr_fg_plan.present.family, fsr_fg_plan.present.index,
                            fsr_fg_plan.acquire.family, fsr_fg_plan.acquire.index,
                            fsr_fg_plan.async.Valid()
                                ? fmt::format("{}.{}", fsr_fg_plan.async.family, fsr_fg_plan.async.index).c_str()
                                : "none",
                            queue_family_index);
            } else {
                why = fsr_fg_plan.problem;
            }
        }
        if (why) {
            FsrFrameGen::Fallback(why);
        }
    }

    const auto vk11_features = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = feature_chain.get<vk::PhysicalDeviceVulkan13Features>();
    // bbport: FSR 4.1.1 through the fsr4vk provider DLL (vk_fsr4vk.cpp). Its device requirements
    // (provider/INTEGRATION-CONTRACT.md) are standard features and two extensions; they are
    // requested only when the DLL is installed and the device has all of them, so nothing changes
    // for other paths.
    const auto extension_available = [&](std::string_view extension) {
        return std::find(available_extensions.begin(), available_extensions.end(), extension) !=
               available_extensions.end();
    };
    ray_query_possible =
        vk12_features.bufferDeviceAddress && vk13_features.synchronization2 &&
        feature_chain.get<vk::PhysicalDeviceAccelerationStructureFeaturesKHR>().accelerationStructure &&
        feature_chain.get<vk::PhysicalDeviceRayQueryFeaturesKHR>().rayQuery &&
        extension_available(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
        extension_available(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) &&
        extension_available(VK_KHR_RAY_QUERY_EXTENSION_NAME);
    if (ray_query_possible && (Lantern::Switches::Get().rt_extensions ||
                               BbSettings::RayScene(BbSettings::Get().startup_effects))) {
        ray_query = add_extension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) &&
                    add_extension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                    add_extension(VK_KHR_RAY_QUERY_EXTENSION_NAME);
    }
    fsr4vk = Fsr4Vk::FilesPresent() && features.shaderInt16 &&
             features.shaderStorageImageReadWithoutFormat &&
             features.shaderStorageImageWriteWithoutFormat && vk12_features.shaderFloat16 &&
             vk12_features.shaderInt8 && vk12_features.storageBuffer8BitAccess &&
             vk12_features.runtimeDescriptorArray &&
             vk12_features.descriptorBindingVariableDescriptorCount &&
             vk12_features.bufferDeviceAddress && vk13_features.synchronization2 &&
             vk13_features.shaderIntegerDotProduct && compute_shader_derivatives &&
             compute_shader_derivatives_features.computeDerivativeGroupLinear &&
             feature_chain.get<vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT>()
                 .mutableDescriptorType &&
             feature_chain.get<vk::PhysicalDeviceDescriptorBufferFeaturesEXT>().descriptorBuffer &&
             extension_available(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME) &&
             extension_available(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
    if (fsr4vk) {
        add_extension(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME);
        add_extension(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
        LOG_INFO(Render_Vulkan, "fsr4vk: {} found, its device features are enabled",
                 Fsr4Vk::LibraryPathUtf8());
        std::printf("Upscaler: fsr4vk found (%s): FSR 4.1.1 available\n", Fsr4Vk::LibraryPathUtf8().c_str());
    } else if (Fsr4Vk::FilesPresent()) {
        std::printf("Upscaler: fsr4vk found, but this GPU lacks a Vulkan feature it needs: no FSR 4.1.1\n");
    }
    fsr_sdk = FsrSdk::FilesPresent() && features.shaderStorageImageWriteWithoutFormat &&
              vk13_features.synchronization2;
    // bbport: Intel's driver for integrated graphics (UHD on driver 101.5522, a 0.9.40 report)
    // crashes inside igvk64.dll while the SDK prepares its upscaler, right after the first load.
    // There FSR 3.1 of the engine itself is used. BB_FSR_SDK_INTEL=1: the SDK anyway.
    if (fsr_sdk && properties.vendorID == 0x8086 && IsIntegrated()) {
        const char* force = std::getenv("BB_FSR_SDK_INTEL");
        if (!(force && force[0] == '1')) {
            fsr_sdk = false;
            std::printf("Upscaler: AMD FSR SDK left out on Intel integrated graphics (its driver crashes "
                        "while the SDK prepares; FSR 3.1 is used; BB_FSR_SDK_INTEL=1 uses the SDK)\n");
        }
    }
    if (fsr_sdk) {
        std::printf("Upscaler: AMD FSR SDK 2.4 found (%s)\n", FsrSdk::DirectoryUtf8().c_str());
    } else if (FsrSdk::FilesPresent()) {
        std::printf("Upscaler: AMD FSR SDK found, but this GPU lacks a Vulkan feature it needs\n");
    }
    // bbport: Intel XeSS-SR (vk_xess.cpp): the device extensions libxess.dll asks for and the
    // features its guide names (shaderStorageImageWriteWithoutFormat, mutableDescriptorType; shaderInt8
    // and shaderIntegerDotProduct are on already where the GPU has them), requested only when the
    // library is installed, so nothing changes for other paths.
    if (Xess::FilesPresent() && features.shaderStorageImageWriteWithoutFormat &&
        feature_chain.get<vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT>().mutableDescriptorType &&
        extension_available(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME)) {
        std::vector<const char*> xess_extensions{VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
        std::vector<const char*> required;
        xess = Xess::RequiredDeviceExtensions(*instance, physical_device, required);
        xess_extensions.insert(xess_extensions.end(), required.begin(), required.end());
        for (const char* extension : xess ? xess_extensions : std::vector<const char*>{}) {
            const bool enabled = std::ranges::any_of(enabled_extensions, [&](const char* name) {
                return std::strcmp(name, extension) == 0;
            });
            xess = (enabled || add_extension(extension)) && xess;
        }
        std::printf(xess ? "Upscaler: Intel XeSS found (%s): XeSS-SR available\n"
                         : "Upscaler: Intel XeSS found (%s), but this GPU or driver lacks what it needs\n",
                    Xess::DirectoryUtf8().c_str());
    } else if (Xess::FilesPresent()) {
        std::printf("Upscaler: Intel XeSS found, but this GPU lacks a Vulkan feature it needs\n");
    }
    const bool fsr_shared = fsr4vk || fsr_sdk;
    vk::StructureChain device_chain = {
        vk::DeviceCreateInfo{
            .queueCreateInfoCount = fsr_fg_infos.empty() ? queue_info_count : u32(fsr_fg_infos.size()),
            .pQueueCreateInfos = fsr_fg_infos.empty() ? queue_infos.data() : fsr_fg_infos.data(),
            .enabledExtensionCount = static_cast<u32>(enabled_extensions.size()),
            .ppEnabledExtensionNames = enabled_extensions.data(),
        },
        vk::PhysicalDeviceFeatures2{
            .features{
                .robustBufferAccess = features.robustBufferAccess,
                .imageCubeArray = features.imageCubeArray,
                .independentBlend = features.independentBlend,
                .geometryShader = features.geometryShader,
                .tessellationShader = features.tessellationShader,
                .sampleRateShading = features.sampleRateShading,
                .dualSrcBlend = features.dualSrcBlend,
                .logicOp = features.logicOp,
                .multiDrawIndirect = features.multiDrawIndirect,
                .depthClamp = features.depthClamp,
                .depthBiasClamp = features.depthBiasClamp,
                .fillModeNonSolid = features.fillModeNonSolid,
                .depthBounds = features.depthBounds,
                .wideLines = features.wideLines,
                .multiViewport = features.multiViewport,
                .samplerAnisotropy = features.samplerAnisotropy,
                // bbport: the game asks for exact counts (PERFECT_ZPASS_COUNTS), vk_occlusion.
                .occlusionQueryPrecise = features.occlusionQueryPrecise && Occlusion::Wanted(),
                .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
                .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
                .shaderImageGatherExtended = features.shaderImageGatherExtended,
                .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
                .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
                // bbport: fsr4vk (vk_fsr4vk.cpp) and the AMD FSR SDK (vk_fsr_sdk.cpp).
                .shaderStorageImageReadWithoutFormat =
                    fsr4vk || (fsr_sdk && features.shaderStorageImageReadWithoutFormat),
                // bbport: required by the FSR 3 accumulate shaders (vk_temporal_upscaler).
                .shaderStorageImageWriteWithoutFormat =
                    features.shaderStorageImageWriteWithoutFormat,
                .shaderClipDistance = features.shaderClipDistance,
                .shaderFloat64 = features.shaderFloat64,
                .shaderInt64 = features.shaderInt64,
                .shaderInt16 = features.shaderInt16,
                .sparseBinding = features.sparseBinding,
                .sparseResidencyBuffer = features.sparseResidencyBuffer,
            },
        },
        vk::PhysicalDeviceVulkan11Features{
            .storageBuffer16BitAccess = vk11_features.storageBuffer16BitAccess,
            .shaderDrawParameters = vk11_features.shaderDrawParameters,
        },
        vk::PhysicalDeviceVulkan12Features{
            .samplerMirrorClampToEdge = vk12_features.samplerMirrorClampToEdge,
            .drawIndirectCount = vk12_features.drawIndirectCount,
            .storageBuffer8BitAccess = vk12_features.storageBuffer8BitAccess,
            .shaderBufferInt64Atomics = vk12_features.shaderBufferInt64Atomics,
            .shaderSharedInt64Atomics = vk12_features.shaderSharedInt64Atomics,
            .shaderFloat16 = vk12_features.shaderFloat16,
            .shaderInt8 = vk12_features.shaderInt8,
            // bbport: fsr4vk (vk_fsr4vk.cpp) and the AMD FSR SDK (vk_fsr_sdk.cpp).
            .descriptorBindingVariableDescriptorCount =
                fsr4vk || (fsr_shared && vk12_features.descriptorBindingVariableDescriptorCount),
            .runtimeDescriptorArray = fsr4vk || (fsr_shared && vk12_features.runtimeDescriptorArray),
            .scalarBlockLayout = vk12_features.scalarBlockLayout,
            .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
            .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
            .hostQueryReset = vk12_features.hostQueryReset,
            .timelineSemaphore = vk12_features.timelineSemaphore,
            .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
            .vulkanMemoryModel = vk12_features.vulkanMemoryModel,
            .vulkanMemoryModelDeviceScope = vk12_features.vulkanMemoryModelDeviceScope,
            .shaderOutputLayer = vk12_features.shaderOutputLayer,
        },
        vk::PhysicalDeviceVulkan13Features{
            .robustImageAccess = vk13_features.robustImageAccess,
            .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
            .subgroupSizeControl = vk13_features.subgroupSizeControl,
            .computeFullSubgroups = vk13_features.computeFullSubgroups,
            .synchronization2 = vk13_features.synchronization2,
            .dynamicRendering = vk13_features.dynamicRendering,
            .shaderIntegerDotProduct = vk13_features.shaderIntegerDotProduct,
            .maintenance4 = vk13_features.maintenance4,
        },
        // Extensions
        vk::PhysicalDeviceCustomBorderColorFeaturesEXT{
            .customBorderColors = true,
            .customBorderColorWithoutFormat = true,
        },
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT{
            .extendedDynamicState3ColorWriteMask =
                dynamic_state_3_features.extendedDynamicState3ColorWriteMask,
        },
        vk::PhysicalDeviceDepthClipControlFeaturesEXT{
            .depthClipControl = true,
        },
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
            .depthClipEnable = true,
        },
        vk::PhysicalDeviceRobustness2FeaturesEXT{
            .robustBufferAccess2 = true,
            .robustImageAccess2 = true,
            .nullDescriptor = true,
        },
        vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT{
            .vertexInputDynamicState = true,
        },
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT{
            .primitiveTopologyListRestart = list_restart_features.primitiveTopologyListRestart,
            .primitiveTopologyPatchListRestart =
                list_restart_features.primitiveTopologyPatchListRestart,
        },
        vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR{
            .fragmentShaderBarycentric = true,
        },
        vk::PhysicalDeviceProvokingVertexFeaturesEXT{
            .provokingVertexLast = true,
        },
        vk::PhysicalDeviceVertexAttributeDivisorFeatures{
            .vertexAttributeInstanceRateDivisor = true,
        },
        vk::PhysicalDeviceMaintenance5FeaturesKHR{
            .maintenance5 = true,
        },
        vk::PhysicalDeviceMaintenance8FeaturesKHR{
            .maintenance8 = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT{
            .attachmentFeedbackLoopLayout = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT{
            .attachmentFeedbackLoopDynamicState = true,
        },
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT{
            .shaderBufferFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax,
            .shaderImageFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderImageFloat32AtomicMinMax,
        },
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR{
            .workgroupMemoryExplicitLayout =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout,
            .workgroupMemoryExplicitLayoutScalarBlockLayout =
                workgroup_memory_explicit_layout_features
                    .workgroupMemoryExplicitLayoutScalarBlockLayout,
            .workgroupMemoryExplicitLayout16BitAccess =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess,
        },
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT{
            .image2DViewOf3D = image_2d_view_of_3d_features.image2DViewOf3D,
            .sampler2DViewOf3D = image_2d_view_of_3d_features.sampler2DViewOf3D,
        },
        vk::PhysicalDeviceImageViewMinLodFeaturesEXT{
            .minLod = true,
        },
        vk::PhysicalDeviceShaderClockFeaturesKHR{
            .shaderSubgroupClock = shader_clock_features.shaderSubgroupClock,
        },
        vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR{
            .computeDerivativeGroupQuads =
                compute_shader_derivatives_features.computeDerivativeGroupQuads,
            .computeDerivativeGroupLinear =
                compute_shader_derivatives_features.computeDerivativeGroupLinear,
        },
        vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE{
            .shaderMixedFloatDotProductFloat16AccFloat32 = true,
        },
        vk::PhysicalDeviceCooperativeMatrixFeaturesKHR{
            .cooperativeMatrix = true,
        },
        vk::PhysicalDeviceShaderFloat8FeaturesEXT{
            .shaderFloat8 = true,
            .shaderFloat8CooperativeMatrix = true,
        },
        vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT{
            .mutableDescriptorType = true,
        },
        vk::PhysicalDeviceDescriptorBufferFeaturesEXT{
            .descriptorBuffer = true,
        },
        vk::PhysicalDeviceFaultFeaturesEXT{
            .deviceFault = true,
            .deviceFaultVendorBinary = fault_vendor_binary,
        },
        vk::PhysicalDeviceAddressBindingReportFeaturesEXT{
            .reportAddressBinding = true,
        },
        vk::PhysicalDeviceAntiLagFeaturesAMD{
            .antiLag = true,
        },
        vk::PhysicalDeviceAccelerationStructureFeaturesKHR{
            .accelerationStructure = true,
        },
        vk::PhysicalDeviceRayQueryFeaturesKHR{
            .rayQuery = true,
        },
        vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT{
            .graphicsPipelineLibrary = true,
        },
    };

    if (!gpl_fast_link) {
        device_chain.unlink<vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>();
    }

    if (!ray_query) {
        device_chain.unlink<vk::PhysicalDeviceAccelerationStructureFeaturesKHR>();
        device_chain.unlink<vk::PhysicalDeviceRayQueryFeaturesKHR>();
    }

    if (!anti_lag) {
        device_chain.unlink<vk::PhysicalDeviceAntiLagFeaturesAMD>();
    }
    if (!custom_border_color) {
        device_chain.unlink<vk::PhysicalDeviceCustomBorderColorFeaturesEXT>();
    }
    if (!dynamic_state_3) {
        device_chain.unlink<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
    }
    if (!depth_clip_control) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipControlFeaturesEXT>();
    }
    if (!depth_clip_enable) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
    }
    if (!vertex_input_dynamic_state) {
        device_chain.unlink<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>();
    }
    if (!list_restart) {
        device_chain.unlink<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
    }
    if (!fragment_shader_barycentric) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR>();
    }
    if (!provoking_vertex) {
        device_chain.unlink<vk::PhysicalDeviceProvokingVertexFeaturesEXT>();
    }
    if (!maintenance_5) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance5FeaturesKHR>();
    }
    if (!maintenance_8) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance8FeaturesKHR>();
    }
    if (!device_fault) {
        device_chain.unlink<vk::PhysicalDeviceFaultFeaturesEXT>();
    }
    if (!address_binding_report) {
        device_chain.unlink<vk::PhysicalDeviceAddressBindingReportFeaturesEXT>();
    }
    if (!attachment_feedback_loop) {
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>();
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>();
    }
    if (!shader_atomic_float2) {
        device_chain.unlink<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
    }
    if (!workgroup_memory_explicit_layout) {
        device_chain.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
    }
    if (!image_2d_view_of_3d) {
        device_chain.unlink<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
    }
    if (!image_view_min_lod) {
        device_chain.unlink<vk::PhysicalDeviceImageViewMinLodFeaturesEXT>();
    }
    if (!shader_clock) {
        device_chain.unlink<vk::PhysicalDeviceShaderClockFeaturesKHR>();
    }
    if (!compute_shader_derivatives) {
        device_chain.unlink<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    }
    if (!mixed_float_dot_product) {
        device_chain.unlink<vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE>();
    }
    if (!cooperative_matrix) {
        device_chain.unlink<vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>();
    }
    if (!shader_float8) {
        device_chain.unlink<vk::PhysicalDeviceShaderFloat8FeaturesEXT>();
    }
    if (!fsr4vk && !xess) {
        device_chain.unlink<vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT>();
    }
    if (!fsr4vk) {
        device_chain.unlink<vk::PhysicalDeviceDescriptorBufferFeaturesEXT>();
    }

    // bbport: with OptiScaler loaded, on a thread of its own (OptiScaler::OnCleanThread).
    auto [device_result, dev] = OptiScaler::OnCleanThread([&] {
        auto created = physical_device.createDeviceUnique(device_chain.get());
        if (created.result == vk::Result::eSuccess) {
            VULKAN_HPP_DEFAULT_DISPATCHER.init(*created.value);
        }
        return created;
    });
    if (device_result != vk::Result::eSuccess && !fsr_fg_infos.empty()) {
        std::printf("AMD FSR Frame Generation: the device with its queues failed (%s); made again without\n",
                    vk::to_string(device_result).c_str());
        FsrFrameGen::Fallback("the device could not be made with AMD's queues");
        fsr_fg_infos.clear();
        fsr_fg_plan = {};
        device_chain.get<vk::DeviceCreateInfo>().queueCreateInfoCount = queue_info_count;
        device_chain.get<vk::DeviceCreateInfo>().pQueueCreateInfos = queue_infos.data();
        auto retried = OptiScaler::OnCleanThread([&] {
            auto created = physical_device.createDeviceUnique(device_chain.get());
            if (created.result == vk::Result::eSuccess) {
                VULKAN_HPP_DEFAULT_DISPATCHER.init(*created.value);
            }
            return created;
        });
        device_result = retried.result;
        dev = std::move(retried.value);
    }
    if (device_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create device: {}", vk::to_string(device_result));
        return false;
    }
    device = std::move(dev);
    if (anti_lag) {
        LanternAntiLag::Start(*device, VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
    }
    // bbport: created through Streamline's proxy when it is loaded: DLSS Frame Generation's
    // support on this GPU (vk_streamline.h).
    Streamline::OnDeviceCreated(physical_device);

    graphics_queue = device->getQueue(queue_family_index, 0);
    present_queue = device->getQueue(queue_family_index, 0);
    if (fsr_fg_plan.Extra()) {
        fsr_fg_queues.present = device->getQueue(fsr_fg_plan.present.family, fsr_fg_plan.present.index);
        fsr_fg_queues.present_family = fsr_fg_plan.present.family;
        fsr_fg_queues.acquire = device->getQueue(fsr_fg_plan.acquire.family, fsr_fg_plan.acquire.index);
        fsr_fg_queues.acquire_family = fsr_fg_plan.acquire.family;
        if (fsr_fg_plan.async.Valid()) {
            fsr_fg_queues.async = device->getQueue(fsr_fg_plan.async.family, fsr_fg_plan.async.index);
            fsr_fg_queues.async_family = fsr_fg_plan.async.family;
        }
    }
    if (readback_family_index != NoFamily) {
        readback_queue = device->getQueue(readback_family_index, 0);
        LOG_INFO(Render_Vulkan, "Readback queue: family {}", readback_family_index);
    }

    if (calibrated_timestamps) {
        const auto [time_domains_result, time_domains] =
            physical_device.getCalibrateableTimeDomainsEXT();
        if (time_domains_result == vk::Result::eSuccess) {
#if _WIN64
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eQueryPerformanceCounter) != time_domains.cend();
#elif __linux__
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eClockMonotonicRaw) != time_domains.cend();
#else
            // Tracy limitation means only Windows and Linux can use host time domain.
            // https://github.com/shadps4-emu/tracy/blob/c6d779d78508514102fbe1b8eb28bda10d95bb2a/public/tracy/TracyVulkan.hpp#L384-L389
            const bool has_host_time_domain = false;
#endif
            if (has_host_time_domain) {
                static constexpr std::string_view context_name{"vk_rasterizer"};
                profiler_context = TracyVkContextHostCalibrated(
                    *instance, physical_device, *device,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
                TracyVkContextName(profiler_context, context_name.data(), context_name.size());
            }
        } else {
            LOG_WARNING(Render_Vulkan, "Could not query calibrated time domains for profiling: {}",
                        vk::to_string(time_domains_result));
        }
    }

    CreateAllocator();
    return true;
}

namespace {
const Instance* stats_instance = nullptr;
}

void VmaDeviceUsage(u64& block_bytes, u64& allocation_bytes) {
    block_bytes = allocation_bytes = 0;
    if (!stats_instance) {
        return;
    }
    const auto props = stats_instance->GetPhysicalDevice().getMemoryProperties();
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
    vmaGetHeapBudgets(stats_instance->GetAllocator(), budgets.data());
    for (u32 heap = 0; heap < props.memoryHeapCount; ++heap) {
        if (props.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
            block_bytes += budgets[heap].statistics.blockBytes;
            allocation_bytes += budgets[heap].statistics.allocationBytes;
        }
    }
}

bool VideoMemoryGlance(u64& vram, u64& cache, u64& shared) {
    vram = cache = shared = 0;
    if (!stats_instance) {
        return false;
    }
    const vk::PhysicalDevice physical = stats_instance->GetPhysicalDevice();
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT driver{};
    vk::PhysicalDeviceMemoryProperties2 props{};
    const bool counted = stats_instance->CanReportMemoryUsage();
    if (counted) {
        props.pNext = &driver;
    }
    physical.getMemoryProperties2(&props);
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> ours{};
    if (!counted) {
        vmaGetHeapBudgets(stats_instance->GetAllocator(), ours.data());
    }
    const auto& heaps = props.memoryProperties;
    for (u32 heap = 0; heap < heaps.memoryHeapCount; ++heap) {
        const u64 used = counted ? driver.heapUsage[heap] : ours[heap].usage;
        if (heaps.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
            vram += used;
        } else {
            shared += used;
        }
    }
    cache = std::min(BbStats::live_image_bytes.load(std::memory_order_relaxed), vram);
    return true;
}

void LogVideoMemoryCensus() {
    BbEngine::VramCensus::Parts parts;
    u64 cache = 0, shared = 0;
    if (!VideoMemoryGlance(parts.used, cache, shared)) {
        return;
    }
    if (stats_instance->CanReportMemoryUsage()) {
        parts.budget = stats_instance->GetDeviceMemoryBudgetNow();
    }
    parts.images = BbStats::vk_image_bytes.load(std::memory_order_relaxed);
    parts.cache_images = BbStats::live_image_bytes.load(std::memory_order_relaxed);
    parts.ui_images = BbStats::ui_image_bytes.load(std::memory_order_relaxed);
    parts.game_data = BbStats::residency_alloc_bytes.load(std::memory_order_relaxed);
    parts.game_data_unused = BbStats::residency_unused_bytes.load(std::memory_order_relaxed);
    parts.staging = BbStats::staging_vram_bytes.load(std::memory_order_relaxed);
    parts.engine_buffers = BbStats::engine_buffer_bytes.load(std::memory_order_relaxed);
    parts.cache_vulkan = BbStats::cache_vk_bytes.load(std::memory_order_relaxed);
    parts.cache_extra_copies = BbStats::cache_extra_copy_bytes.load(std::memory_order_relaxed);
    parts.freeing = BbStats::freeing_image_bytes.load(std::memory_order_relaxed);
    {
        using BbEngine::VramOwners::Owner;
        const auto owners = VramOwners::ledger.Snapshot();
        const auto at = [&](Owner owner) { return owners[std::size_t(owner)]; };
        parts.rt_scratch = at(Owner::RtScratch);
        parts.rt_positions = at(Owner::RtPositions);
        parts.rt_structures = at(Owner::RtStructures);
        parts.rt_images = at(Owner::RtImages);
        parts.rt = parts.rt_scratch + parts.rt_positions + parts.rt_structures + parts.rt_images;
        parts.rt_pool_held = VramOwners::rt_pool_held_bytes.load(std::memory_order_relaxed);
        parts.rt_pool_used = VramOwners::rt_pool_used_bytes.load(std::memory_order_relaxed);
        parts.upscaler = at(Owner::Upscaler);
        parts.presenter = at(Owner::Presenter);
        parts.engine_owned = at(Owner::EngineBuffers) + at(Owner::StreamBuffers) + at(Owner::PageTable);
        parts.unnamed = at(Owner::Unnamed);
        for (std::size_t i = 0; i < owners.size(); ++i) {
            if (Owner(i) != Owner::GameData) {
                parts.vma_noted += owners[i];
            }
        }
        stats_instance->GetVmaHeapBytes(parts.vma_blocks, parts.vma_allocations);
        parts.swapchain = VramOwners::swapchain_bytes.load(std::memory_order_relaxed);
    }
    char line[1280];
    BbEngine::VramCensus::Format(line, sizeof line, parts);
    std::printf("%s\n", line);
}

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions = {
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };
    // bbport: new device memory per frame (BB_FRAME_LOG alloc_mb).
    static const VmaDeviceMemoryCallbacks memory_callbacks = {
        .pfnAllocate = [](VmaAllocator, uint32_t, VkDeviceMemory, VkDeviceSize size, void*) {
            BbStats::device_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
        },
        .pfnFree = [](VmaAllocator, uint32_t, VkDeviceMemory, VkDeviceSize size, void*) {
            BbStats::device_free_bytes.fetch_add(size, std::memory_order_relaxed);
        },
    };

    // bbport: 64 MiB blocks (VMA default 256 MiB). A block goes back to the driver only once
    // empty: images freed here and there (the texture collector) left 256 MiB blocks mostly
    // empty and held. BB_VMA_BLOCK_MB=N.
    static const VkDeviceSize block_size = [] {
        const char* env = std::getenv("BB_VMA_BLOCK_MB");
        return VkDeviceSize(env ? std::max(1ul, std::strtoul(env, nullptr, 10)) : 64ul) << 20;
    }();
    const VmaAllocatorCreateInfo allocator_info = {
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT,
        .preferredLargeHeapBlockSize = block_size,
        .physicalDevice = physical_device,
        .device = *device,
        .preferredLargeHeapBlockSize = block_size,
        .pDeviceMemoryCallbacks = &memory_callbacks,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };

    const VkResult result = vmaCreateAllocator(&allocator_info, &allocator);
    stats_instance = this;
    if (result != VK_SUCCESS) {
        UNREACHABLE_MSG("Failed to initialize VMA with error {}",
                        vk::to_string(vk::Result{result}));
    }
}

void Instance::CollectDeviceParameters() {
    const vk::StructureChain property_chain =
        physical_device
            .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceDriverProperties>();
    const vk::PhysicalDeviceDriverProperties driver =
        property_chain.get<vk::PhysicalDeviceDriverProperties>();

    driver_id = driver.driverID;
    vendor_name = driver.driverName.data();

    const std::string model_name{GetModelName()};
    const std::string driver_version = GetDriverVersionName();
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);
    const std::string api_version = GetReadableVersion(properties.apiVersion);
    const std::string extensions = fmt::format("{}", fmt::join(available_extensions, ", "));

    PrintCpu();
    std::printf("GPU: %s%s, driver %s (%s), Vulkan %s\n", model_name.c_str(),
                IsIntegrated() ? " (integrated)" : "", driver_version.c_str(), vendor_name.c_str(),
                api_version.c_str());
    std::fflush(stdout);
    LOG_INFO(Render_Vulkan, "GPU_Vendor: {}", vendor_name);
    LOG_INFO(Render_Vulkan, "GPU_Model: {}", model_name);
    LOG_INFO(Render_Vulkan, "GPU_Integrated: {}", IsIntegrated() ? "Yes" : "No");
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Driver: {}", driver_name);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Version: {}", api_version);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Extensions: {}", extensions);
}

void Instance::CollectPhysicalMemoryInfo() {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = supports_memory_budget ? &budget : nullptr,
    };
    physical_device.getMemoryProperties2(&props);
    const auto& memory_props = props.memoryProperties;
    const size_t num_props = memory_props.memoryHeapCount;
    total_memory_budget = 0;
    u64 device_initial_usage = 0;
    u64 local_memory = 0;
    for (size_t i = 0; i < num_props; ++i) {
        const bool is_device_local =
            (memory_props.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) !=
            vk::MemoryHeapFlags{};
        if (!IsIntegrated() && !is_device_local) {
            // Ignore non-device local memory on discrete GPUs.
            continue;
        }
        valid_heaps.push_back(i);
        if (is_device_local) {
            local_memory += memory_props.memoryHeaps[i].size;
        }
        if (supports_memory_budget) {
            device_initial_usage += budget.heapUsage[i];
            total_memory_budget += budget.heapBudget[i];
            continue;
        }
        // If memory budget is not supported, use the size of the heap as the budget.
        total_memory_budget += memory_props.memoryHeaps[i].size;
    }
    u32 largest_heap = 0;
    u64 largest_heap_size = 0;
    for (u32 i = 0; i < num_props; ++i) {
        if ((memory_props.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) &&
            memory_props.memoryHeaps[i].size > largest_heap_size) {
            largest_heap = i;
            largest_heap_size = memory_props.memoryHeaps[i].size;
        }
    }
    largest_device_local_heap = largest_heap_size;
    constexpr u64 kSmallVramBytes = 3_GB;
    if (!IsIntegrated() && largest_heap_size != 0 && largest_heap_size < kSmallVramBytes) {
        std::printf("GPU: warning, %llu MiB of VRAM is under the 3 GB the game needs; it starts, but "
                    "busy scenes can stop it with out of video memory (exit 23). Keep Display > "
                    "Output resolution at 1280x720 with a lower upscaler preset, \"Use more "
                    "VRAM for textures\" off, and resolution or heap patches and texture mods off\n",
                    (unsigned long long)(largest_heap_size >> 20));
    }
    const char* low_vram_env = std::getenv("BB_AMD_LOW_VRAM");
    low_vram_amd = low_vram_env && low_vram_env[0] == '1';
    if (!low_vram_env && properties.vendorID == 0x1002 && !IsIntegrated() &&
        largest_heap_size != 0 && largest_heap_size <= 8_GB + 512_MB) {
        low_vram_amd = true;
    }
    if (low_vram_amd) {
        const char* images_env = std::getenv("BB_LOW_VRAM_IMAGES");
        u32 image_types = 0;
        if (!(images_env && images_env[0] == '0')) {
            for (u32 i = 0; i < memory_props.memoryTypeCount; ++i) {
                const auto& type = memory_props.memoryTypes[i];
                if (type.heapIndex == largest_heap &&
                    (type.propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal) &&
                    !(type.propertyFlags & vk::MemoryPropertyFlagBits::eHostVisible)) {
                    image_types |= 1u << i;
                }
            }
        }
        VideoCore::low_vram_image_types.store(image_types, std::memory_order_relaxed);
        VideoCore::low_vram_buffers.store(true, std::memory_order_relaxed);
        std::printf("GPU: low-VRAM rules on, largest VRAM heap %llu MiB (BB_AMD_LOW_VRAM=0: off; "
                    "BB_LOW_VRAM_GC=0, BB_LOW_VRAM_STAGING=0, BB_LOW_VRAM_IMAGES=0)\n",
                    (unsigned long long)(largest_heap_size >> 20));
    }
    if (!IsIntegrated()) {
        // We reserve some memory for the system.
        const u64 system_memory = std::min<u64>(total_memory_budget / 8, 1_GB);
        total_memory_budget -= system_memory;
        return;
    }
    // Leave at least 8 GB for the system on integrated GPUs.
    const s64 available_memory = static_cast<s64>(total_memory_budget - device_initial_usage);
    total_memory_budget =
        static_cast<u64>(std::max<s64>(available_memory - 8_GB, static_cast<s64>(local_memory)));
}

void Instance::CollectImageFormatInfo() {
    // Check for block texel view support using basic image format info.
    const vk::PhysicalDeviceImageFormatInfo2 block_texel_view_info{
        .format = vk::Format::eBc1RgbaUnormBlock,
        .type = vk::ImageType::e2D,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled,
        .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
    };
    const auto block_texel_view_props =
        physical_device.getImageFormatProperties2(block_texel_view_info);
    supports_block_texel_view = block_texel_view_props.result == vk::Result::eSuccess;
    LOG_INFO(Render_Vulkan, "Block Texel View support: {}",
             supports_block_texel_view ? "Yes" : "No");

    // Check and log format support details.
    for (const auto& format : LiverpoolToVK::SurfaceFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Surface format data_format={}, number_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.data_format),
                        static_cast<u32>(format.number_format), vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
    for (const auto& format : LiverpoolToVK::DepthFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Depth format z_format={}, stencil_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.z_format), static_cast<u32>(format.stencil_format),
                        vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
}

void Instance::CollectToolingInfo() const {
    if (driver_id == vk::DriverId::eAmdProprietary ||
        driver_id == vk::DriverId::eIntelProprietaryWindows) {
        // AMD: Causes issues with Reshade.
        // Intel: Causes crash on start.
        return;
    }
    const auto [tools_result, tools] = physical_device.getToolProperties();
    if (tools_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not get Vulkan tool properties: {}",
                  vk::to_string(tools_result));
        return;
    }
    for (const vk::PhysicalDeviceToolProperties& tool : tools) {
        const std::string_view name = tool.name;
        LOG_INFO(Render_Vulkan, "Attached debugging tool: {}", name);
    }
}

u64 Instance::GetDeviceMemoryUsage() const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = &memory_budget_props,
    };
    physical_device.getMemoryProperties2(&props);

    u64 total_usage = 0;
    for (const size_t heap : valid_heaps) {
        total_usage += memory_budget_props.heapUsage[heap];
    }
    return total_usage;
}

void Instance::GetVmaHeapBytes(u64& blocks, u64& allocations) const {
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(allocator, budgets);
    blocks = 0;
    allocations = 0;
    for (const size_t heap : valid_heaps) {
        blocks += budgets[heap].statistics.blockBytes;
        allocations += budgets[heap].statistics.allocationBytes;
    }
}

u64 Instance::GetVmaFreeInBlocks() const {
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(allocator, budgets);
    u64 free_bytes = 0;
    for (const size_t heap : valid_heaps) {
        free_bytes += budgets[heap].statistics.blockBytes - budgets[heap].statistics.allocationBytes;
    }
    return free_bytes;
}

u64 Instance::GetDeviceMemoryBudgetNow() const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = &memory_budget_props,
    };
    physical_device.getMemoryProperties2(&props);

    u64 total_budget = 0;
    for (const size_t heap : valid_heaps) {
        total_budget += memory_budget_props.heapBudget[heap];
    }
    return total_budget;
}

vk::FormatFeatureFlags2 Instance::GetFormatFeatureFlags(vk::Format format) const {
    const auto it = format_properties.find(format);
    if (it == format_properties.end()) {
        UNIMPLEMENTED_MSG("Properties of format {} have not been queried.", vk::to_string(format));
    }

    return it->second.optimalTilingFeatures | it->second.bufferFeatures;
}

bool Instance::IsFormatSupported(const vk::Format format,
                                 const vk::FormatFeatureFlags2 flags) const {
    if (format == vk::Format::eUndefined) [[unlikely]] {
        return true;
    }
    return (GetFormatFeatureFlags(format) & flags) == flags;
}

vk::Format Instance::GetSupportedFormat(const vk::Format format,
                                        const vk::FormatFeatureFlags2 flags) const {
    if (!IsFormatSupported(format, flags)) [[unlikely]] {
        switch (format) {
        case vk::Format::eD16UnormS8Uint:
            if (IsFormatSupported(vk::Format::eD24UnormS8Uint, flags)) {
                return vk::Format::eD24UnormS8Uint;
            }
            if (IsFormatSupported(vk::Format::eD32SfloatS8Uint, flags)) {
                return vk::Format::eD32SfloatS8Uint;
            }
            break;
        case vk::Format::eR8Srgb:
            if (IsFormatSupported(vk::Format::eR8Unorm, flags)) {
                return vk::Format::eR8Unorm;
            }
            break;
        case vk::Format::eR8G8Srgb:
            if (IsFormatSupported(vk::Format::eR8G8Unorm, flags)) {
                return vk::Format::eR8G8Unorm;
            }
            break;
        default:
            break;
        }
    }
    return format;
}

} // namespace Vulkan
