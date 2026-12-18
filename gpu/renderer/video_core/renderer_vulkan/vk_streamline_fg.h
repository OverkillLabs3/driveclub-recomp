// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace sl {
struct FrameToken;
}

namespace Vulkan {
struct FrameGenCamera;

namespace StreamlineFg {

// The opt-in unlocker must load before Vulkan or NGX feature discovery. The
// Streamline interposer is used only when the separate SDK runtime is installed.
PFN_vkGetInstanceProcAddr Initialize(PFN_vkGetInstanceProcAddr native);
PFN_vkGetInstanceProcAddr StopInterposer();
void InitializeDevice(vk::PhysicalDevice physical);
void Shutdown();
u32 MaxGenerated();

struct Image {
    vk::Image image;
    vk::ImageView view;
    vk::Format format;
    vk::ImageUsageFlags usage;
    u32 width;
    u32 height;
};

const sl::FrameToken* TagFrame(vk::CommandBuffer command, const Image& depth, const Image& motion,
                               const Image& hudless, const FrameGenCamera& camera,
                               const std::array<float, 2>& jitter, bool inverted, bool reset);
void BeforePresent(const sl::FrameToken* frame, u32 generated, u32 width, u32 height);
u32 AfterPresent();

} // namespace StreamlineFg
} // namespace Vulkan
