// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/types.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_anti_lag.h"
#include "video_core/renderer_vulkan/vk_neural_rendering.h"
#include "vr.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_reflex.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vr/vr_multiview.h" // VR multiview
#include "video_core/renderer_vulkan/vr/vr_foveation.h" // VR foveated rendering
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_streamline_fg.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {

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
        // Every card the driver offers, the chosen one first: a laptop may have a second, slower one.
        if (properties2.size() > 1) {
            std::string others;
            for (size_t i = 1; i < properties2.size(); ++i) {
                const auto& other = std::get<1>(properties2[i]).properties;
                others += std::string(others.empty() ? "" : ", ") + other.deviceName.data() + " (" +
                          vk::to_string(other.deviceType) + ")";
            }
            std::printf("GPU: other graphics devices: %s\n", others.c_str());
        }
    } else {
        ASSERT_MSG(physical_device_index < num_physical_devices,
                   "Invalid physical device index {} provided when only {} devices exist",
                   physical_device_index, num_physical_devices);

        physical_device = physical_devices[physical_device_index];
    }

    available_extensions = GetSupportedExtensions(physical_device);
    format_properties = GetFormatProperties(physical_device);
    properties = physical_device.getProperties();
    memory_properties = physical_device.getMemoryProperties();
    VideoCore::SetStreamPlacementDefault(properties.vendorID);
    {
        const auto chain = physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceDriverProperties>();
        const auto& driver_properties = chain.get<vk::PhysicalDeviceDriverProperties>();
        std::printf("GPU: %s driver '%s' %s, %s\n", properties.deviceName.data(), driver_properties.driverName.data(),
                    driver_properties.driverInfo.data(), vk::to_string(properties.deviceType).c_str());
    }
    {
        // For support: which card, which driver (NVIDIA packs its driver version differently).
        const u32 driver = properties.driverVersion;
        if (properties.vendorID == 0x10DE) {
            std::printf("GPU: %s (vendor %04x, device %04x), NVIDIA driver %u.%u.%u.%u, Vulkan %u.%u.%u\n",
                        properties.deviceName.data(), properties.vendorID, properties.deviceID,
                        (driver >> 22) & 0x3ff, (driver >> 14) & 0xff, (driver >> 6) & 0xff, driver & 0x3f,
                        VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion),
                        VK_VERSION_PATCH(properties.apiVersion));
        } else {
            std::printf("GPU: %s (vendor %04x, device %04x), driver %u.%u.%u (0x%08x), Vulkan %u.%u.%u\n",
                        properties.deviceName.data(), properties.vendorID, properties.deviceID,
                        VK_VERSION_MAJOR(driver), VK_VERSION_MINOR(driver), VK_VERSION_PATCH(driver), driver,
                        VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion),
                        VK_VERSION_PATCH(properties.apiVersion));
        }
    }
    CollectDeviceParameters();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by device!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));

    CreateDevice();
    CollectPhysicalMemoryInfo();
    CollectImageFormatInfo();
    CollectToolingInfo();
}

Instance::~Instance() {
    // NGX owns device-dependent state. Its process-exit callback must become
    // an idempotent no-op before the unique Vulkan device below is destroyed.
    if (Dlss* dlss = Dlss::Get()) dlss->Shutdown();
    Reflex::Shutdown();
    StreamlineFg::Shutdown();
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
        vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE>();
    features = feature_chain.get().features;

    const vk::StructureChain properties_chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR,
        vk::PhysicalDeviceSampleLocationsPropertiesEXT>();
    vk11_props = properties_chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = properties_chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = properties_chain.get<vk::PhysicalDeviceVulkan13Properties>();
    push_descriptor_props = properties_chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    sample_locations_props = properties_chain.get<vk::PhysicalDeviceSampleLocationsPropertiesEXT>();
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
    ASSERT_MSG(robustness2_features.robustImageAccess2,
               "Required Vulkan feature unavailable: robustImageAccess2");
    // Optional: MoltenVK has neither. Without nullDescriptor the rasterizer binds placeholder
    // resources where a descriptor would be null (vk_null_resources.h); without
    // robustBufferAccess2, out-of-bounds buffer reads fall back to robustBufferAccess.
    robust_buffer_access2 = robustness2_features.robustBufferAccess2;
    null_descriptor = robustness2_features.nullDescriptor;
    if (!robust_buffer_access2) {
        LOG_WARNING(Render_Vulkan, "Vulkan feature robustBufferAccess2 unavailable");
    }
    if (!null_descriptor) {
        LOG_WARNING(Render_Vulkan,
                    "Vulkan feature nullDescriptor unavailable: binding placeholder resources");
    }

    // Optional
    // no sparse buffers (MoltenVK): the buffer arenas import a host shadow of guest memory.
    {
        const auto base_features = physical_device.getFeatures();
        if (!base_features.sparseBinding || !base_features.sparseResidencyBuffer) {
            ASSERT_MSG(add_extension(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME),
                       "No sparse buffers and no {}: the buffer cache cannot place its arenas",
                       VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
            VideoCore::host_shadow_arenas = true;
        }
    }
    maintenance_5 = add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    maintenance_8 = add_extension(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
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
    custom_border_color = add_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    depth_clip_control = add_extension(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    depth_clip_enable = add_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    // after a lost device the driver can say which address faulted and give its own
    // crash data; LogDeviceLost() writes it to the log. Optional, nothing depends on it.
    device_fault = add_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    if (device_fault) {
        vk::PhysicalDeviceFaultFeaturesEXT fault_query{};
        vk::PhysicalDeviceFeatures2 query{.pNext = &fault_query};
        physical_device.getFeatures2(&query);
        device_fault = fault_query.deviceFault;
        device_fault_vendor_binary = fault_query.deviceFaultVendorBinary;
    }
    // AMD cards can write a number into a buffer as the command processor reaches it, which names the
    // draw that was running when the device is lost. DC_BREADCRUMBS=0 leaves it out.
    const char* breadcrumbs = std::getenv("DC_BREADCRUMBS");
    buffer_marker = !(breadcrumbs && breadcrumbs[0] == '0') && add_extension("VK_AMD_buffer_marker");
    std::printf("GPU: driver fault report after a lost device: %s%s\n", device_fault ? "available" : "not available",
                device_fault_vendor_binary ? " (with driver crash data)" : "");
    // Intel's drivers draw characters as black silhouettes with this extension (seen in
    // Arc and HD 630 drivers); the game then builds its vertex input statically.
    // DC_VERTEX_INPUT_DYNAMIC_STATE=0/1 forces it either way.
    {
        const char* env = std::getenv("DC_VERTEX_INPUT_DYNAMIC_STATE");
        const bool want = env ? env[0] != '0' : properties.vendorID != 0x8086;
        vertex_input_dynamic_state = want && add_extension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
        if (!want) {
            std::printf("GPU: vertex input dynamic state off (%s)\n",
                        env ? "DC_VERTEX_INPUT_DYNAMIC_STATE=0" : "Intel driver");
        }
    }
    list_restart = add_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    if (list_restart) {
        list_restart_features =
            feature_chain.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- primitiveTopologyListRestart: {}",
                 list_restart_features.primitiveTopologyListRestart);
        LOG_INFO(Render_Vulkan, "- primitiveTopologyPatchListRestart: {}",
                 list_restart_features.primitiveTopologyPatchListRestart);
    }
    amd_shader_explicit_vertex_parameter =
        add_extension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    if (!amd_shader_explicit_vertex_parameter) {
        fragment_shader_barycentric =
            add_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
    memory_priority = add_extension(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
    provoking_vertex = add_extension(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    shader_stencil_export = add_extension(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    image_load_store_lod = add_extension(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    amd_gcn_shader = add_extension(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    amd_shader_trinary_minmax = add_extension(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    nv_framebuffer_mixed_samples = add_extension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    amd_mixed_attachment_samples = add_extension(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    {
        const char* sl_env = std::getenv("DC_SAMPLE_LOCATIONS");
        const bool want_sl = !(sl_env && sl_env[0] == '0');
        sample_locations = want_sl && add_extension(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
        if (sample_locations) {
            std::printf("GPU: VK_EXT_sample_locations enabled (sampleCounts=%#x, maxGrid=%ux%u)\n",
                        unsigned(VkSampleCountFlags(sample_locations_props.sampleLocationSampleCounts)),
                        sample_locations_props.maxSampleLocationGridSize.width,
                        sample_locations_props.maxSampleLocationGridSize.height);
        }
    }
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
    // FSR 4 v07 INT8 (vk_temporal_upscaler): quad derivatives in compute shaders.
    compute_shader_derivatives = add_extension(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    // FSR 4.1.1 passes (dot2 of halves accumulated in float, as vkd3d-proton translates them).
    mixed_float_dot_product =
        feature_chain.get<vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE>()
            .shaderMixedFloatDotProductFloat16AccFloat32 &&
        add_extension(VK_VALVE_SHADER_MIXED_FLOAT_DOT_PRODUCT_EXTENSION_NAME);
    {
        // Ray tracing (ray queries on an acceleration structure): only reported for now, nothing is enabled.
        const auto has = [&](const char* name) {
            return std::any_of(available_extensions.begin(), available_extensions.end(),
                               [&](const std::string& e) {
                                   return e == name;
                               });
        };
        const bool extensions = has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                                has(VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                                has(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        bool as_feature = false, rq_feature = false;
        if (extensions) {
            vk::StructureChain<vk::PhysicalDeviceFeatures2,
                               vk::PhysicalDeviceAccelerationStructureFeaturesKHR,
                               vk::PhysicalDeviceRayQueryFeaturesKHR>
                probe;
            physical_device.getFeatures2(&probe.get<vk::PhysicalDeviceFeatures2>());
            as_feature = probe.get<vk::PhysicalDeviceAccelerationStructureFeaturesKHR>().accelerationStructure;
            rq_feature = probe.get<vk::PhysicalDeviceRayQueryFeaturesKHR>().rayQuery;
        }
        std::printf("GPU: ray tracing: %s (extensions %s, acceleration structure %s, ray query %s)\n",
                    as_feature && rq_feature ? "available" : "not available", extensions ? "yes" : "no",
                    as_feature ? "yes" : "no", rq_feature ? "yes" : "no");
    }
    {
        // AMD Anti-Lag 2: Radeon cards that offer the extension; DC_ANTI_LAG=0 leaves it off.
        const char* anti_lag_env = std::getenv("DC_ANTI_LAG");
        bool feature = false;
        if (!(anti_lag_env && anti_lag_env[0] == '0') && physical_device.getProperties().vendorID == 0x1002 &&
            std::any_of(available_extensions.begin(), available_extensions.end(),
                        [](const std::string& e) { return e == VK_AMD_ANTI_LAG_EXTENSION_NAME; })) {
            vk::StructureChain<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceAntiLagFeaturesAMD> probe;
            physical_device.getFeatures2(&probe.get<vk::PhysicalDeviceFeatures2>());
            feature = probe.get<vk::PhysicalDeviceAntiLagFeaturesAMD>().antiLag;
        }
        anti_lag = feature && add_extension(VK_AMD_ANTI_LAG_EXTENSION_NAME);
    }
    // VR foveated rendering (vr.ini ffr = 1, true stereo or AFR): a shading rate attachment per pass.
    bool shading_rate = false;
    vk::Extent2D shading_texel{16, 16};
    if (Vr::Foveation::Wanted() &&
        std::ranges::any_of(available_extensions,
                            [](const std::string& e) { return e == VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME; })) {
        vk::StructureChain<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceFragmentShadingRateFeaturesKHR> probe;
        physical_device.getFeatures2(&probe.get<vk::PhysicalDeviceFeatures2>());
        const auto& rate = probe.get<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>();
        if (rate.attachmentFragmentShadingRate && rate.pipelineFragmentShadingRate) {
            vk::StructureChain<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceFragmentShadingRatePropertiesKHR> props;
            physical_device.getProperties2(&props.get<vk::PhysicalDeviceProperties2>());
            const auto& p = props.get<vk::PhysicalDeviceFragmentShadingRatePropertiesKHR>();
            shading_texel = {std::clamp(16u, p.minFragmentShadingRateAttachmentTexelSize.width,
                                        p.maxFragmentShadingRateAttachmentTexelSize.width),
                             std::clamp(16u, p.minFragmentShadingRateAttachmentTexelSize.height,
                                        p.maxFragmentShadingRateAttachmentTexelSize.height)};
            std::printf("GPU: shading rate attachment, texels %ux%u to %ux%u, layered %d, with depth writes %d, "
                        "sample mask %d\n",
                        p.minFragmentShadingRateAttachmentTexelSize.width,
                        p.minFragmentShadingRateAttachmentTexelSize.height,
                        p.maxFragmentShadingRateAttachmentTexelSize.width,
                        p.maxFragmentShadingRateAttachmentTexelSize.height, int(p.layeredShadingRateAttachments),
                        int(p.fragmentShadingRateWithShaderDepthStencilWrites),
                        int(p.fragmentShadingRateWithSampleMask));
            shading_rate = add_extension(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
        }
    }
    if (compute_shader_derivatives) {
        compute_shader_derivatives_features =
            feature_chain.get<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    }
    shader_clock = add_extension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    if (shader_clock) {
        shader_clock_features = feature_chain.get<vk::PhysicalDeviceShaderClockFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- shaderSubgroupClock: {}",
                 shader_clock_features.shaderSubgroupClock);
    }
    const bool calibrated_timestamps =
        TRACY_GPU_ENABLED ? add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) : false;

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

    const auto vk11_features = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = feature_chain.get<vk::PhysicalDeviceVulkan13Features>();
    std::printf("GPU: subgroup sizes %u to %u (default %u), size can be required in stages %#x; recompiler targets %u wide%s\n",
                vk13_props.minSubgroupSize, vk13_props.maxSubgroupSize, vk11_props.subgroupSize,
                unsigned(VkShaderStageFlags(vk13_props.requiredSubgroupSizeStages)), SubgroupSize(),
                IsSubgroupSize64Supported() ? ", compute pinned to 64 (graphics where the driver allows)"
                : IsComputeSubgroupSize32Required() ? ", compute pinned to 32"
                                                    : "");
    // NVIDIA Reflex (VK_NV_low_latency2 rev3 + VK_KHR_present_id). The module checks the
    // driver, the revision and the timeline semaphores, and adds only what it needs.
    std::vector<const char*> reflex_extensions;
    vk::PhysicalDevicePresentIdFeaturesKHR reflex_present_id{};
    reflex_supported = Reflex::ConfigureDevice(physical_device, reflex_extensions, vk12_features,
                                               reflex_present_id);
    if (reflex_supported) {
        for (const char* name : reflex_extensions) {
            if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                             [&](const char* e) { return std::string_view{e} == name; }) &&
                enabled_extensions.size() < enabled_extensions.capacity()) {
                enabled_extensions.push_back(name);
            }
        }
    }
    std::printf("GPU: NVIDIA Reflex %s\n", reflex_supported ? "on" : "off");
    // DLSS (optional bridge DLL) needs its own device extensions on NVIDIA GPUs.
    // Optional neural rendering (off by default) asks for its own device extensions.
    std::vector<const char*> neural_extensions;
    if (NeuralRendering::AppendDeviceExtensions(physical_device, neural_extensions)) {
        for (const char* name : neural_extensions) {
            if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                             [&](const char* e) { return std::string_view{e} == name; }) &&
                enabled_extensions.size() < enabled_extensions.capacity()) {
                enabled_extensions.push_back(name);
            }
        }
    }
    std::vector<const char*> dlss_extensions;
    if (Dlss* dlss = Dlss::Get()) {
        dlss->AppendDeviceExtensions(*instance, physical_device, dlss_extensions);
        for (const char* name : dlss_extensions) {
            if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                             [&](const char* e) { return std::string_view{e} == name; }) &&
                enabled_extensions.size() < enabled_extensions.capacity()) {
                enabled_extensions.push_back(name);
            }
        }
    }
    // VR (off unless asked for): the OpenXR runtime's device extensions.
    std::vector<const char*> vr_extensions;
    DcVr::AppendDeviceExtensions(*instance, physical_device, vr_extensions);
    for (const char* name : vr_extensions) {
        if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                         [&](const char* e) { return std::string_view{e} == name; })) {
            if (enabled_extensions.size() < enabled_extensions.capacity()) {
                enabled_extensions.push_back(name);
            } else {
                std::printf("VR: device extension %s left out: the list is full\n", name);
            }
        }
    }
    // DC_SPARSE_ALIASED=0 leaves aliased sparse binding off.
    // Default on for AMD only, where the driver drops the old mapping of memory that a second sparse
    // buffer binds; NVIDIA and Intel keep what they had. DC_SPARSE_ALIASED=1 / 0 forces it on / off.
    const bool sparse_aliased = features.sparseResidencyAliased && [&] {
        const char* env = std::getenv("DC_SPARSE_ALIASED");
        return env ? env[0] != '0' : properties.vendorID == 0x1002;
    }();
    VideoCore::sparse_aliased_enabled = sparse_aliased;
    std::printf("GPU: sparse aliased binding %s\n", sparse_aliased ? "on" : "off");
    vk::StructureChain device_chain = {
        vk::DeviceCreateInfo{
            .queueCreateInfoCount = 1u,
            .pQueueCreateInfos = &queue_info,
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
                .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
                .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
                .shaderImageGatherExtended = features.shaderImageGatherExtended,
                .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
                .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
                // required by the FSR 3 accumulate shaders (vk_temporal_upscaler).
                .shaderStorageImageWriteWithoutFormat =
                    features.shaderStorageImageWriteWithoutFormat,
                .shaderClipDistance = features.shaderClipDistance,
                .shaderFloat64 = features.shaderFloat64,
                .shaderInt64 = features.shaderInt64,
                .shaderInt16 = features.shaderInt16,
                .sparseBinding = features.sparseBinding,
                .sparseResidencyBuffer = features.sparseResidencyBuffer,
                .sparseResidencyAliased = sparse_aliased,
            },
        },
        vk::PhysicalDeviceVulkan11Features{
            .storageBuffer16BitAccess = vk11_features.storageBuffer16BitAccess,
            // VR multiview (DC_VR_STEREO=mv only)
            .multiview = Vr::Multiview::Requested() && vk11_features.multiview,
            .multiviewGeometryShader = Vr::Multiview::Requested() && vk11_features.multiviewGeometryShader,
            .multiviewTessellationShader = Vr::Multiview::Requested() && vk11_features.multiviewTessellationShader,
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
            .scalarBlockLayout = vk12_features.scalarBlockLayout,
            .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
            .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
            .hostQueryReset = vk12_features.hostQueryReset,
            .timelineSemaphore = vk12_features.timelineSemaphore,
            .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
            .shaderOutputLayer = vk12_features.shaderOutputLayer,
        },
        vk::PhysicalDeviceVulkan13Features{
            .robustImageAccess = vk13_features.robustImageAccess,
            .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
            .subgroupSizeControl = vk13_features.subgroupSizeControl,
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
            .robustBufferAccess2 = robust_buffer_access2,
            .robustImageAccess2 = true,
            .nullDescriptor = null_descriptor,
        },
        vk::PhysicalDeviceFaultFeaturesEXT{
            .deviceFault = device_fault,
            .deviceFaultVendorBinary = device_fault_vendor_binary,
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
        vk::PhysicalDeviceMemoryPriorityFeaturesEXT{
            .memoryPriority = true,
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
        vk::PhysicalDevicePresentIdFeaturesKHR{
            .presentId = reflex_supported,
        },
        vk::PhysicalDeviceAntiLagFeaturesAMD{
            .antiLag = true,
        },
        vk::PhysicalDeviceFragmentShadingRateFeaturesKHR{
            .pipelineFragmentShadingRate = true,
            .attachmentFragmentShadingRate = true,
        },
    };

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
    if (!device_fault) {
        device_chain.unlink<vk::PhysicalDeviceFaultFeaturesEXT>();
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
    if (!memory_priority) {
        device_chain.unlink<vk::PhysicalDeviceMemoryPriorityFeaturesEXT>();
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
    if (!reflex_supported) {
        device_chain.unlink<vk::PhysicalDevicePresentIdFeaturesKHR>();
    }
    if (!anti_lag) {
        device_chain.unlink<vk::PhysicalDeviceAntiLagFeaturesAMD>();
    }
    if (!shading_rate) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>();
    }

    auto [device_result, dev] = physical_device.createDeviceUnique(device_chain.get());
    if (device_result != vk::Result::eSuccess && RestoreNativeVulkanLoader(*instance)) {
        auto fallback = physical_device.createDeviceUnique(device_chain.get());
        device_result = fallback.result;
        dev = std::move(fallback.value);
    }
    if (device_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create device: {}", vk::to_string(device_result));
        NeuralRendering::DisableDevice();
        return false;
    }
    device = std::move(dev);

    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
    StreamlineFg::InitializeDevice(physical_device);
    if (Dlss* dlss = Dlss::Get()) {
        dlss->Initialize(*instance, physical_device, *device);
    }
    Reflex::Initialize(*instance, physical_device, *device, reflex_supported);
    AntiLag::Initialize(*device, anti_lag);
    DcVr::OnDevice(*instance, physical_device, *device, queue_family_index, 0);
    Vr::Multiview::OnDevice(VkDevice(*device), vk11_features.multiview == VK_TRUE); // VR multiview
    // true stereo: its multiview twins take the map; AFR: every pipeline does (GraphicsPipeline)
    Vr::Foveation::OnDevice(shading_rate && (Vr::Multiview::Enabled() || !Vr::Multiview::Requested()),
                            shading_texel.width,
                            shading_texel.height); // VR foveated rendering

    graphics_queue = device->getQueue(queue_family_index, 0);
    present_queue = device->getQueue(queue_family_index, 0);
    Reflex::OnGraphicsQueueCreated(graphics_queue, false);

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

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions = {
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };

    // Cards with 4 GB or less of memory get smaller allocator blocks, so the default large blocks
    // do not strand memory the textures need.
    vk::DeviceSize largest_device_heap = 0;
    const auto memory_properties = physical_device.getMemoryProperties();
    for (u32 i = 0; i < memory_properties.memoryHeapCount; ++i) {
        const auto& heap = memory_properties.memoryHeaps[i];
        if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
            largest_device_heap = std::max(largest_device_heap, heap.size);
        }
    }
    constexpr vk::DeviceSize SmallHeapThreshold = 4ULL << 30;
    constexpr vk::DeviceSize SmallHeapBlockSize = 32ULL << 20;

    const VmaAllocatorCreateInfo allocator_info = {
        .flags = VmaAllocatorCreateFlags(VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT |
                 (memory_priority ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT : 0u)),
        .physicalDevice = physical_device,
        .device = *device,
        .preferredLargeHeapBlockSize =
            largest_device_heap <= SmallHeapThreshold ? SmallHeapBlockSize : 0,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };

    const VkResult result = vmaCreateAllocator(&allocator_info, &allocator);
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
    {
        const char* over = std::getenv("DC_OVER_BUDGET");
        g_no_over_budget_alloc.store(driver_id == vk::DriverId::eAmdProprietary &&
                                         !(over && over[0] == '1'),
                                     std::memory_order_relaxed);
    }
    {
        const bool amd = driver_id == vk::DriverId::eAmdProprietary ||
                         driver_id == vk::DriverId::eAmdOpenSource ||
                         driver_id == vk::DriverId::eMesaRadv;
        const char* fast = std::getenv("DC_GCN_FAST_PATHS");
        const bool gcn = amd && vk13_props.minSubgroupSize == 64;
        g_gcn_conservative_paths.store(fast && fast[0] ? fast[0] == '0' : gcn, std::memory_order_relaxed);
    }
    vendor_name = driver.driverName.data();

    const std::string model_name{GetModelName()};
    const std::string driver_version = GetDriverVersionName();
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);
    const std::string api_version = GetReadableVersion(properties.apiVersion);
    const std::string extensions = fmt::format("{}", fmt::join(available_extensions, ", "));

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

extern "C" void dcgpu_print_recent_passes(void);
extern "C" void dcgpu_note_device_lost(void);
extern "C" const char* dcgpu_sibling_path(const char* name);

// everything the driver and the process can say about a lost device, written once.
void Instance::LogDeviceLost() const {
    const auto line = [](const std::string& text) {
        std::fputs(text.c_str(), stdout);
        std::fputc(10, stdout);
    };
    dcgpu_print_recent_passes();
    dcgpu_note_device_lost();
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props = {.pNext = supports_memory_budget ? &budget : nullptr};
    physical_device.getMemoryProperties2(&props);
    for (u32 i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
        const auto& heap = props.memoryProperties.memoryHeaps[i];
        line(fmt::format("GPU: device lost, heap {}: {} {} MiB, in use {} MiB of {} MiB budget", i,
                         (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal) ? "device local" : "host",
                         heap.size >> 20, supports_memory_budget ? budget.heapUsage[i] >> 20 : 0,
                         supports_memory_budget ? budget.heapBudget[i] >> 20 : 0));
    }
    if (!device_fault) {
        line("GPU: device lost, the driver gives no fault report (VK_EXT_device_fault missing)");
        std::fflush(stdout);
        return;
    }
    vk::DeviceFaultCountsEXT counts{};
    if (device->getFaultInfoEXT(&counts, nullptr) != vk::Result::eSuccess) {
        line("GPU: device lost, the fault report could not be read");
        std::fflush(stdout);
        return;
    }
    std::vector<vk::DeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<vk::DeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    std::vector<u8> binary(device_fault_vendor_binary ? counts.vendorBinarySize : 0);
    vk::DeviceFaultInfoEXT info{};
    info.pAddressInfos = addresses.data();
    info.pVendorInfos = vendors.data();
    info.pVendorBinaryData = binary.empty() ? nullptr : binary.data();
    counts.vendorBinarySize = binary.size();
    if (device->getFaultInfoEXT(&counts, &info) != vk::Result::eSuccess) {
        line("GPU: device lost, the fault report could not be read");
        std::fflush(stdout);
        return;
    }
    line(fmt::format("GPU: device fault: {}", info.description.data()));
    for (const auto& a : addresses) {
        line(fmt::format("GPU: device fault address: {} 0x{:x} precision 0x{:x}",
                         vk::to_string(a.addressType), u64(a.reportedAddress), u64(a.addressPrecision)));
        if (g_dc_describe_fault) {
            line(g_dc_describe_fault(u64(a.reportedAddress)));
        }
    }
    for (const auto& v : vendors) {
        line(fmt::format("GPU: device fault vendor: {} code 0x{:x} data 0x{:x}", v.description.data(),
                         u64(v.vendorFaultCode), u64(v.vendorFaultData)));
    }
    if (!binary.empty()) {
        const char* path = dcgpu_sibling_path("gpu_fault_vendor.bin");
        if (path && *path) {
            if (FILE* f = std::fopen(path, "wb")) {
                std::fwrite(binary.data(), 1, binary.size(), f);
                std::fclose(f);
                line(fmt::format("GPU: device fault: {} bytes of driver crash data saved to {}",
                                 binary.size(), path));
            }
        }
    }
    std::fflush(stdout);
}

} // namespace Vulkan
