// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_streamline_fg.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string_view>

#include "bbport_settings.h"

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef BB_STREAMLINE_FG
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include "video_core/renderer_vulkan/vk_frame_generation.h"
#endif

namespace Vulkan::StreamlineFg {
namespace {

#ifdef _WIN32
std::filesystem::path RuntimeDirectory() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!length || length >= path.size()) {
        return {};
    }
    path.resize(length);
    return std::filesystem::path{path}.parent_path();
}

HMODULE LoadRuntimeModule(const std::filesystem::path& path) {
    return LoadLibraryExW(path.c_str(), nullptr,
                          LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}
#endif

#ifdef BB_STREAMLINE_FG
struct Streamline {
    PFN_vkGetInstanceProcAddr native_loader{};
    PFun_slShutdown* shutdown{};
    PFun_slIsFeatureSupported* is_supported{};
    PFun_slGetFeatureFunction* get_function{};
    PFun_slSetConstants* set_constants{};
    PFun_slSetTagForFrame* set_tags{};
    PFun_slGetNewFrameToken* new_token{};
    PFun_slDLSSGSetOptions* set_options{};
    PFun_slDLSSGGetState* get_state{};
    PFun_slPCLSetMarker* set_marker{};
    u32 max_generated{};
    u32 minimum_size{};
    u32 current_count{};
    u32 rejected_count{std::numeric_limits<u32>::max()};
    const sl::FrameToken* presenting{};
    bool initialized{};
};
Streamline sl_fg;
const sl::ViewportHandle viewport{0};

template <typename Function>
bool LoadFeature(Function*& function, sl::Feature feature, const char* name) {
    void* proc{};
    if (sl_fg.get_function(feature, name, proc) != sl::Result::eOk || !proc) {
        std::printf("DLSS MFG: Streamline could not resolve %s\n", name);
        return false;
    }
    function = reinterpret_cast<Function*>(proc);
    return true;
}

PFN_vkGetInstanceProcAddr LoadStreamline(const std::filesystem::path& directory) {
    const auto interposer = directory / "sl.interposer.dll";
    if (!std::filesystem::is_regular_file(interposer)) {
        return nullptr;
    }
    HMODULE module = LoadRuntimeModule(interposer);
    if (!module) {
        std::printf("DLSS MFG: Streamline could not be loaded (Windows error %lu)\n", GetLastError());
        return nullptr;
    }
    const auto init = reinterpret_cast<PFun_slInit*>(GetProcAddress(module, "slInit"));
    const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(module, "vkGetInstanceProcAddr"));
    sl_fg.shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(module, "slShutdown"));
    sl_fg.get_function = reinterpret_cast<PFun_slGetFeatureFunction*>(
        GetProcAddress(module, "slGetFeatureFunction"));
    sl_fg.is_supported = reinterpret_cast<PFun_slIsFeatureSupported*>(
        GetProcAddress(module, "slIsFeatureSupported"));
    sl_fg.set_constants = reinterpret_cast<PFun_slSetConstants*>(
        GetProcAddress(module, "slSetConstants"));
    sl_fg.set_tags = reinterpret_cast<PFun_slSetTagForFrame*>(
        GetProcAddress(module, "slSetTagForFrame"));
    sl_fg.new_token = reinterpret_cast<PFun_slGetNewFrameToken*>(
        GetProcAddress(module, "slGetNewFrameToken"));
    if (!init || !gipa || !sl_fg.shutdown || !sl_fg.get_function || !sl_fg.is_supported ||
        !sl_fg.set_constants || !sl_fg.set_tags || !sl_fg.new_token) {
        std::printf("DLSS MFG: incompatible Streamline interposer\n");
        return nullptr;
    }

    const wchar_t* plugins[] = {directory.c_str()};
    constexpr sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    sl::Preferences preferences{};
    preferences.renderAPI = sl::RenderAPI::eVulkan;
    preferences.engine = sl::EngineType::eCustom;
    preferences.engineVersion = "DriveClub Recomp";
    preferences.projectId = "42359704-c9f3-4806-9fb5-d469000fdb8a";
    preferences.pathsToPlugins = plugins;
    preferences.numPathsToPlugins = 1;
    preferences.featuresToLoad = features;
    preferences.numFeaturesToLoad = std::size(features);
    preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                        sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    const auto result = init(preferences, sl::kSDKVersion);
    if (result != sl::Result::eOk) {
        std::printf("DLSS MFG: Streamline initialization returned %d\n", int(result));
        return nullptr;
    }
    sl_fg.initialized = true;
    return gipa;
}

sl::Resource Resource(const Image& image) {
    sl::Resource resource{sl::ResourceType::eTex2d, VkImage(image.image), nullptr,
                          VkImageView(image.view), VK_IMAGE_LAYOUT_GENERAL};
    resource.width = image.width;
    resource.height = image.height;
    resource.nativeFormat = u32(image.format);
    resource.mipLevels = 1;
    resource.arrayLayers = 1;
    resource.flags = 0;
    resource.usage = u32(VkImageUsageFlags(image.usage));
    return resource;
}

void CopyMatrix(sl::float4x4& target, const std::array<float, 16>& source) {
    for (u32 i = 0; i < 4; ++i) {
        target[i] = {source[4 * i], source[4 * i + 1], source[4 * i + 2], source[4 * i + 3]};
    }
}
#endif
} // namespace

PFN_vkGetInstanceProcAddr Initialize(PFN_vkGetInstanceProcAddr native) {
#ifdef _WIN32
    const char* unlocker = std::getenv("BB_MFG_UNLOCKER");
    if (unlocker && std::string_view{unlocker} == "1" &&
        BbSettings::Get().frame_gen == BbSettings::FrameGenDlss) {
        const auto directory = RuntimeDirectory();
        if (directory.empty() || !LoadRuntimeModule(directory / "MFGUnlocker.dll")) {
            std::printf("DLSS MFG: MFGUnlocker.dll could not be loaded; using standard DLSS\n");
            return native;
        }
        std::printf("DLSS MFG: MFG Unlocker loaded\n");
#ifdef BB_STREAMLINE_FG
        if (const auto interposer = LoadStreamline(directory / "streamline")) {
            sl_fg.native_loader = native;
            return interposer;
        }
#endif
    }
#endif
    return native;
}

PFN_vkGetInstanceProcAddr StopInterposer() {
#ifdef BB_STREAMLINE_FG
    if (const auto native = sl_fg.native_loader) {
        Shutdown();
        return native;
    }
#endif
    return nullptr;
}

void InitializeDevice(vk::PhysicalDevice physical) {
#ifdef BB_STREAMLINE_FG
    if (!sl_fg.initialized) {
        return;
    }
    sl::AdapterInfo adapter{};
    adapter.vkPhysicalDevice = VkPhysicalDevice(physical);
    PFun_slReflexSetOptions* set_reflex{};
    const auto support = sl_fg.is_supported(sl::kFeatureDLSS_G, adapter);
    sl::DLSSGState state{};
    if (support != sl::Result::eOk ||
        !LoadFeature(sl_fg.set_options, sl::kFeatureDLSS_G, "slDLSSGSetOptions") ||
        !LoadFeature(sl_fg.get_state, sl::kFeatureDLSS_G, "slDLSSGGetState") ||
        !LoadFeature(set_reflex, sl::kFeatureReflex, "slReflexSetOptions") ||
        !LoadFeature(sl_fg.set_marker, sl::kFeaturePCL, "slPCLSetMarker") ||
        sl_fg.get_state(viewport, state, nullptr) != sl::Result::eOk ||
        !state.numFramesToGenerateMax) {
        std::printf("DLSS MFG: Streamline Frame Generation unavailable (support %d); using NGX\n",
                    int(support));
        return;
    }
    sl::ReflexOptions reflex{};
    reflex.mode = sl::ReflexMode::eLowLatency;
    if (set_reflex(reflex) != sl::Result::eOk) {
        std::printf("DLSS MFG: Streamline Reflex initialization failed; using NGX\n");
        return;
    }
    sl_fg.max_generated = std::min(state.numFramesToGenerateMax, FrameGenerator::MaxGenerated);
    sl_fg.minimum_size = state.minWidthOrHeight;
    std::printf("DLSS MFG: Streamline ready (up to %ux)\n", sl_fg.max_generated + 1);
#else
    (void)physical;
#endif
}

void Shutdown() {
#ifdef BB_STREAMLINE_FG
    if (sl_fg.initialized) {
        sl_fg.shutdown();
        sl_fg = {};
    }
#endif
}

u32 MaxGenerated() {
#ifdef BB_STREAMLINE_FG
    return sl_fg.max_generated;
#else
    return 0;
#endif
}

const sl::FrameToken* TagFrame(vk::CommandBuffer command, const Image& depth, const Image& motion,
                               const Image& hudless, const FrameGenCamera& camera,
                               const std::array<float, 2>& jitter, bool inverted, bool reset) {
#ifdef BB_STREAMLINE_FG
    sl::FrameToken* frame{};
    if (sl_fg.new_token(frame, nullptr) != sl::Result::eOk || !frame) {
        return nullptr;
    }

    sl::Constants constants{};
    CopyMatrix(constants.cameraViewToClip, camera.view_to_clip);
    sl::matrixFullInvert(constants.clipToCameraView, constants.cameraViewToClip);
    CopyMatrix(constants.clipToPrevClip, camera.clip_to_prev_clip);
    CopyMatrix(constants.prevClipToClip, camera.prev_clip_to_clip);
    constants.jitterOffset = {jitter[0], jitter[1]};
    constants.mvecScale = {1.0f, 1.0f};
    constants.cameraPos = {0.0f, 0.0f, 0.0f};
    constants.cameraRight = {1.0f, 0.0f, 0.0f};
    constants.cameraUp = {0.0f, 1.0f, 0.0f};
    constants.cameraFwd = {0.0f, 0.0f, 1.0f};
    constants.cameraNear = camera.near_plane;
    constants.cameraFar = camera.far_plane;
    constants.cameraFOV = camera.vertical_fov;
    constants.cameraAspectRatio = float(hudless.width) / float(hudless.height);
    constants.depthInverted = inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    constants.cameraMotionIncluded = sl::Boolean::eTrue;
    constants.motionVectors3D = sl::Boolean::eFalse;
    constants.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    if (sl_fg.set_constants(constants, *frame, viewport) != sl::Result::eOk) {
        return nullptr;
    }

    auto depth_resource = Resource(depth);
    auto motion_resource = Resource(motion);
    auto hudless_resource = Resource(hudless);
    // The draw queue can refill these images before the present thread consumes
    // this frame. Tag them on the draw command buffer so SL can copy them there.
    const sl::ResourceTag tags[] = {
        {&depth_resource, sl::kBufferTypeDepth, sl::eOnlyValidNow},
        {&motion_resource, sl::kBufferTypeMotionVectors, sl::eOnlyValidNow},
        {hudless.image ? &hudless_resource : nullptr, sl::kBufferTypeHUDLessColor, sl::eOnlyValidNow},
    };
    if (sl_fg.set_tags(*frame, viewport, tags, std::size(tags), VkCommandBuffer(command)) ==
        sl::Result::eOk) {
        return frame;
    }
#else
    (void)command;
    (void)depth;
    (void)motion;
    (void)hudless;
    (void)camera;
    (void)jitter;
    (void)inverted;
    (void)reset;
#endif
    return nullptr;
}

void BeforePresent(const sl::FrameToken* frame, u32 generated, u32 width, u32 height) {
#ifdef BB_STREAMLINE_FG
    if (!sl_fg.max_generated) {
        return;
    }
    if (!frame || std::min(width, height) < sl_fg.minimum_size) {
        generated = 0;
    }
    generated = std::min(generated, sl_fg.max_generated);
    if (generated == sl_fg.rejected_count) {
        return;
    }
    if (sl_fg.current_count != generated) {
        sl::DLSSGOptions options{};
        options.mode = generated ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        options.numFramesToGenerate = std::max(1u, generated);
        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        if (sl_fg.set_options(viewport, options) != sl::Result::eOk) {
            std::printf("DLSS MFG: Streamline rejected the %ux mode\n", generated + 1);
            sl_fg.rejected_count = generated;
            sl_fg.set_options(viewport, sl::DLSSGOptions{});
            sl_fg.current_count = 0;
            return;
        }
        sl_fg.current_count = generated;
    }
    sl_fg.presenting = generated ? frame : nullptr;
    if (sl_fg.presenting) {
        sl_fg.set_marker(sl::PCLMarker::ePresentStart, *sl_fg.presenting);
    }
#else
    (void)frame;
    (void)generated;
    (void)width;
    (void)height;
#endif
}

u32 AfterPresent() {
#ifdef BB_STREAMLINE_FG
    if (!sl_fg.presenting) {
        return 0;
    }
    sl_fg.set_marker(sl::PCLMarker::ePresentEnd, *sl_fg.presenting);
    sl_fg.presenting = nullptr;
    sl::DLSSGState state{};
    if (sl_fg.get_state(viewport, state, nullptr) == sl::Result::eOk) {
        if (state.status != sl::DLSSGStatus::eOk) {
            static auto last_status = sl::DLSSGStatus::eOk;
            if (last_status != state.status) {
                last_status = state.status;
                std::printf("DLSS MFG: Streamline status 0x%x\n", u32(state.status));
            }
            return 0;
        }
        return state.numFramesActuallyPresented > 1 ? state.numFramesActuallyPresented - 1 : 0;
    }
#endif
    return 0;
}

} // namespace Vulkan::StreamlineFg
