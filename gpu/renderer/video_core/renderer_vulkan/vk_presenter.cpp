#include "../../../shim/diagnostics.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif
#include "frame_info.h"
#include "launch_ready.h"
#include "frametrace.h"
#include "common/debug.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_anti_lag.h"
#include "video_core/renderer_vulkan/vk_frame_generation.h"
#include "overlay.h"
#include "neural_settings.h"
#include "vr.h"
#include "settings.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_streamline_fg.h"
#include "video_core/renderer_vulkan/vk_pass_stats.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_reflex.h"
#include "video_core/texture_cache/image.h"

#include <algorithm>
#include <miniz.h>
#include <array>
#include <atomic>
#include <thread>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>
#ifdef MemoryBarrier
#undef MemoryBarrier // winnt.h macro (through fmt), clashes with vk::MemoryBarrier
#endif

extern "C" void runtime_file_miss_stats(uint64_t* slow, uint64_t* fast, uint64_t* slow_us);

namespace Vulkan {

namespace {
// When the last image (generated or the game's) went to the display.
std::chrono::steady_clock::time_point g_last_shown{};
} // namespace

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlitStretch(s32 frame_width, s32 frame_height,
                                                 s32 swapchain_width, s32 swapchain_height) {
    return MakeImageBlit(frame_width, frame_height, swapchain_width, swapchain_height, 0, 0);
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

// screenshot capture and ImGui overlays removed; the port presents directly.

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      draw_scheduler{instance, true}, present_scheduler{instance}, flip_scheduler{instance},
      swapchain{instance, window}, runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
    const u32 num_images = swapchain.GetImageCount();
    const vk::Device device = instance.GetDevice();

    // Create presentation frames.
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }

    fsr_settings.enable = EmulatorSettings.IsFsrEnabled();
    fsr_settings.use_rcas = EmulatorSettings.IsRcasEnabled();
    fsr_settings.rcas_attenuation =
        static_cast<float>(EmulatorSettings.GetRcasAttenuation() / 1000.f);

    fsr_pass.Create(device, instance.GetAllocator(), num_images);
    // frames are composed in RGBA8 (what frame generation reads and writes) and
    // blitted into the swapchain's format.
    pp_pass.Create(device, FrameGenerator::ColorFormat);
    // HDR output (DC_HDR=1, display in HDR mode): the swapchain in HDR10 from the start,
    // each frame converted by hdr_pass, and the overlay drawn into the SDR frame before that.
    if (EmulatorSettings.IsHdrAllowed()) {
        if (swapchain.HasHDR()) {
            swapchain.SetHDR(true);
            hdr_output = true;
            hdr_pass.Create(device, instance.GetAllocator(), vk::Format::eA2B10G10R10UnormPack32);
            DcSettings::Get().hdr_output = true;
            std::printf("HDR: HDR10 output, paper white %.0f nits, peak %.0f nits\n",
                        DcSettings::Get().hdr_paper.load(), DcSettings::Get().hdr_peak.load());
        } else {
            std::printf("HDR: the display offers no HDR10 output (Windows HDR off?): SDR\n");
        }
    }
    // the overlay draws over every presented image, generated ones included: its
    // vertex buffers must not be reused while one of them is still drawn.
    DcOverlay::Init(instance, hdr_output ? FrameGenerator::ColorFormat : swapchain.GetSurfaceFormat().format,
                    num_images * (FrameGenerator::MaxGenerated + 1));

    frame_generator = std::make_unique<FrameGenerator>(instance, draw_scheduler);
    neural = std::make_unique<NeuralRendering>(instance, draw_scheduler);
    swapchain_frame_gen = frame_generator->Wanted();
    rasterizer->GetUpscaler().SetFrameGenerator(frame_generator.get());
    const vk::Extent2D extent = swapchain.GetExtent();
    if (extent.width > 0 && extent.height > 0) {
        expected_ratio = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
    }
}

Presenter::~Presenter() {
    vk_shutting_down = true;
    rasterizer->GetUpscaler().SetFrameGenerator(nullptr);

    // Frame generation reads the frames and their generated images: drain it before them.
    frame_generator.reset();
    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    // The game has already exited: a driver that answers with an error here (AMD's Windows driver
    // returns ErrorUnknown after the last frame) must not turn a clean exit into an abort.
    const auto ignore_at_exit = [](vk::Result result, const char* what) {
        if (result != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "{} at shutdown: {}", what, vk::to_string(result));
        }
    };
    ignore_at_exit(instance.GetDevice().waitIdle(), "waitIdle");
    DcOverlay::Shutdown();
    ignore_at_exit(draw_scheduler.CommandBuffer().reset(), "draw command buffer reset");
    ignore_at_exit(present_scheduler.CommandBuffer().reset(), "present command buffer reset");
    ignore_at_exit(flip_scheduler.CommandBuffer().reset(), "flip command buffer reset");

    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        DestroyGenerated(&frame);
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        device.destroyImageView(frame.image_view);
        device.destroyFence(frame.present_done);
    }
    if (hudless_frame.image) {
        vmaDestroyImage(instance.GetAllocator(), hudless_frame.image, hudless_frame.allocation);
        device.destroyImageView(hudless_frame.image_view);
    }
}

void Presenter::DestroyGenerated(Frame* frame, u32 from) {
    const vk::Device device = instance.GetDevice();
    for (u32 i = from; i < frame->generated.size(); ++i) {
        auto& generated = frame->generated[i];
        if (generated.view) {
            device.destroyImageView(generated.view);
        }
        if (generated.image) {
            vmaDestroyImage(instance.GetAllocator(), generated.image, generated.allocation);
        }
        if (generated.hdr_view) {
            device.destroyImageView(generated.hdr_view);
        }
        if (generated.hdr_image) {
            vmaDestroyImage(instance.GetAllocator(), generated.hdr_image, generated.hdr_allocation);
        }
        generated = {};
    }
    frame->generated_count = std::min(frame->generated_count, from);
}

u32 Presenter::EnsureGenerated(Frame* frame, u32 count) {
    // Only as many as the setting asks for (FSR 3.1 and DLSS 2x: one): at 4K each is 33 MB,
    // and every presentation frame has its own. The rest are freed (the frame's fence was
    // waited for in GetRenderFrame, so the GPU is done with them).
    count = std::min<u32>(count, u32(frame->generated.size()));
    DestroyGenerated(frame, count);
    const vk::Device device = instance.GetDevice();
    for (u32 i = 0; i < count; ++i) {
        auto& generated = frame->generated[i];
        if (generated.image) {
            continue;
        }
        const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = FrameGenerator::ColorFormat,
            .extent = {frame->width, frame->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                     (hdr_output ? vk::ImageUsageFlagBits::eColorAttachment : vk::ImageUsageFlags{}),
        });
        const VmaAllocationCreateInfo alloc_info = {
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        VkImage image{};
        if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &image,
                           &generated.allocation, nullptr) != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Frame generation: no memory for the generated frames");
            DestroyGenerated(frame, i);
            return i;
        }
        generated.image = vk::Image{image};
        SetObjectName(device, generated.image, "Generated frame #{}.{}", frame->id, i);
        generated.view = Check<"create generated frame view">(device.createImageView({
            .image = generated.image,
            .viewType = vk::ImageViewType::e2D,
            .format = FrameGenerator::ColorFormat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        if (!hdr_output) {
            continue;
        }
        const VkImageCreateInfo hdr_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eA2B10G10R10UnormPack32,
            .extent = {frame->width, frame->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
        });
        VkImage hdr_image{};
        if (vmaCreateImage(instance.GetAllocator(), &hdr_info, &alloc_info, &hdr_image,
                           &generated.hdr_allocation, nullptr) != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "Frame generation: no memory for the generated HDR frames");
            DestroyGenerated(frame, i);
            return i;
        }
        generated.hdr_image = vk::Image{hdr_image};
        SetObjectName(device, generated.hdr_image, "Generated HDR frame #{}.{}", frame->id, i);
        generated.hdr_view = Check<"create generated hdr frame view">(device.createImageView({
            .image = generated.hdr_image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eA2B10G10R10UnormPack32,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    }
    return count;
}

void Presenter::ConvertGeneratedToHdr(vk::CommandBuffer cmdbuf, Frame* frame, u64 cpu_address) {
    const auto barrier = [&](vk::Image image, vk::ImageLayout from, vk::ImageLayout to,
                             vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                             vk::PipelineStageFlags2 dst, vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src,
            .srcAccessMask = src_access,
            .dstStageMask = dst,
            .dstAccessMask = dst_access,
            .oldLayout = from,
            .newLayout = to,
            .image = image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto memory = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
    const auto fragment = vk::PipelineStageFlagBits2::eFragmentShader;
    const auto sampled = vk::AccessFlagBits2::eShaderRead;
    const auto attachment = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
    const auto write = vk::AccessFlagBits2::eColorAttachmentWrite;
    const vk::ImageView hudless = rasterizer->HdrHudless(cpu_address);
    const auto& s = DcSettings::Get();
    const HostPasses::HdrPass::Params params{
        .paper_nits = s.hdr_paper.load(),
        .peak_nits = s.hdr_peak.load(),
        .has_hudless = hudless ? 1.0f : 0.0f,
    };
    barrier(frame->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, all,
            memory, fragment, sampled);
    u32 converted = 0;
    for (; converted < frame->generated_count; ++converted) {
        auto& generated = frame->generated[converted];
        if (!generated.hdr_image) {
            break;
        }
        barrier(generated.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                all, memory, fragment, sampled);
        barrier(generated.hdr_image, vk::ImageLayout::eUndefined,
                vk::ImageLayout::eColorAttachmentOptimal, all, vk::AccessFlagBits2::eNone, attachment,
                write);
        hdr_pass.Render(cmdbuf, generated.view, hudless, {}, generated.hdr_view,
                        {frame->width, frame->height}, params, frame->image_view);
        barrier(generated.hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eGeneral, attachment, write, all, vk::AccessFlagBits2::eMemoryRead);
        barrier(generated.image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                fragment, sampled, all, memory);
        generated.hdr_ready = true;
    }
    barrier(frame->image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
            fragment, sampled, all, memory);
    frame->generated_count = converted;
}

void Presenter::ReleaseFrameGen(Frame* frame) {
    DestroyGenerated(frame);
    if (frame_generator->Wanted()) {
        return; // HDR output only: the rest is kept for when it is off again
    }
    // Switched off: the other frames free theirs when they are next used.
    if (hudless_frame.image) {
        // The previous frames' commands may still read it.
        draw_scheduler.DeferOperation([allocator = instance.GetAllocator(),
                                       device = instance.GetDevice(),
                                       image = hudless_frame.image, view = hudless_frame.image_view,
                                       allocation = hudless_frame.allocation] {
            device.destroyImageView(view);
            vmaDestroyImage(allocator, image, allocation);
        });
        hudless_frame.image = vk::Image{};
        hudless_frame.image_view = vk::ImageView{};
        hudless_frame.allocation = {};
        hudless_frame.width = hudless_frame.height = 0;
    }
    frame_generator->Release();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }
    DestroyGenerated(frame); // made again at the new size when needed

    const vk::Format format = FrameGenerator::ColorFormat;
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &frame->allocation, nullptr);
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        // VRAM full (the texture cache fills the budget on 4-8 GB cards): past the
        // budget, in system memory if need be, as buffers and images do (buffer.cpp).
        LOG_WARNING(Render_Vulkan, "Presentation frame: out of video memory, using system memory");
        VmaAllocationCreateInfo over_budget = alloc_info;
        over_budget.flags &= ~VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
        result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &over_budget,
                                &unsafe_image, &frame->allocation, nullptr);
    }
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}",
                     vk::to_string(vk::Result{result}));
        UNREACHABLE();
    }
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "Frame image #{}", frame->id);

    const vk::ImageViewCreateInfo view_info = {
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    auto view = Check<"create frame image view">(device.createImageView(view_info));
    frame->image_view = view;
    frame->width = width;
    frame->height = height;

    frame->is_hdr = GameHdr();

    // HDR output: the HDR10 picture presented in place of the frame (same size).
    if (frame->hdr_view) {
        device.destroyImageView(frame->hdr_view);
        frame->hdr_view = vk::ImageView{};
    }
    if (frame->hdr_image) {
        vmaDestroyImage(instance.GetAllocator(), frame->hdr_image, frame->hdr_allocation);
        frame->hdr_image = vk::Image{};
    }
    frame->hdr_ready = false;
    if (hdr_output) {
        VkImageCreateInfo hdr_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eA2B10G10R10UnormPack32,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
        });
        VkImage hdr_image{};
        VmaAllocationCreateInfo over_budget = alloc_info;
        over_budget.flags &= ~VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
        if (vmaCreateImage(instance.GetAllocator(), &hdr_info, &over_budget, &hdr_image,
                           &frame->hdr_allocation, nullptr) == VK_SUCCESS) {
            frame->hdr_image = vk::Image{hdr_image};
            frame->hdr_view = Check<"create hdr frame view">(device.createImageView({
                .image = frame->hdr_image,
                .viewType = vk::ImageViewType::e2D,
                .format = vk::Format::eA2B10G10R10UnormPack32,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            }));
        }
    }
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;

    while (true) {
        vk::Result result = instance.GetDevice().waitForFences(frame->present_done, false,
                                                               std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            break;
        }
        if (result == vk::Result::eTimeout) {
            continue;
        }
        if (result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceLost();
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
    }

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    frame->source_scheduler = &scheduler;
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

// raw copy of an image for DC_FRAME_DUMP_TRIGGER, written once the GPU is done.
static void DumpRaw(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::ImageLayout layout, u32 w, u32 h, const char* name,
                    int index) {
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(w) * h * 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                        &info) != VK_SUCCESS) {
        return;
    }
    cmdbuf.copyImageToBuffer(image, layout, buffer,
                             vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                                 .imageExtent = {w, h, 1}});
    const char* dir = DC_DIAGNOSTIC_ENV("DC_DUMP_DIR");
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%s_%03d_%ux%u.raw", dir && *dir ? dir : "out/dump", name,
                  index, w, h);
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      size = buffer_ci.size, file = std::string{path}] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        if (FILE* f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(info.pMappedData, 1, size, f);
            std::fclose(f);
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
}

extern "C" void dcgpu_overlay_note(const char* text_utf8);

// Print Screen: the picture the game made for the display (RGBA8, the size it is presented at: with an upscaler the
// output size, with the overlays, before any HDR conversion) is saved as a PNG in the user folder's screenshots
// folder once the GPU is done with it. The PNG is made on a thread of its own, so a frame is never held for it.
static std::atomic<bool> g_screenshot_requested{false};
static void SaveScreenshot(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                           vk::Image image, vk::ImageLayout layout, u32 w, u32 h) {
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(w) * h * 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                        &info) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Screenshot: no memory for the copy");
        return;
    }
    cmdbuf.copyImageToBuffer(image, layout, buffer,
                             vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                                 .imageExtent = {w, h, 1}});
    const auto folder = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "screenshots";
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      w, h, folder] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        std::vector<u8> rgb(size_t(w) * h * 3);
        const u8* src = static_cast<const u8*>(info.pMappedData);
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            rgb[i * 3 + 0] = src[i * 4 + 0];
            rgb[i * 3 + 1] = src[i * 4 + 1];
            rgb[i * 3 + 2] = src[i * 4 + 2];
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
        std::thread([rgb = std::move(rgb), w, h, folder] {
            size_t png_size = 0;
            void* png = tdefl_write_image_to_png_file_in_memory_ex(rgb.data(), int(w), int(h), 3, &png_size, 6,
                                                                   0);
            if (!png) {
                LOG_ERROR(Render_Vulkan, "Screenshot: the PNG could not be made");
                return;
            }
            std::error_code ec;
            std::filesystem::create_directories(folder, ec);
            const std::time_t now = std::time(nullptr);
            std::tm local{};
#ifdef _WIN32
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            char name[64];
            std::strftime(name, sizeof(name), "DriveClub_%Y%m%d_%H%M%S.png", &local);
            const auto file = folder / name;
            bool ok = false;
            if (std::ofstream out{file, std::ios::binary}) {
                out.write(static_cast<const char*>(png), std::streamsize(png_size));
                ok = bool(out);
            }
            std::free(png);
            if (ok) {
                LOG_INFO(Render_Vulkan, "Screenshot saved: {}", file.string());
                const std::string note = std::string{"Screenshot saved: "} + name;
                dcgpu_overlay_note(note.c_str());
            } else {
                LOG_ERROR(Render_Vulkan, "Screenshot: {} could not be written", file.string());
            }
        }).detach();
    });
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address, u64 content_frame_id) {
    const s64 trace_start = DcTrace::enabled ? DcTrace::NowNs() : 0;
#ifdef _WIN32
    {
        // Neural rendering (off unless nr_enabled is set): F11 switches it off and on, Shift+F11 steps through the
        // styles. (F5 and F6 are the field of view, F7 the mouse look: no other key was free.)
        static bool f11_down = false, prtsc_down = false;
        {
            // Print Screen saves a screenshot (SaveScreenshot), while a window of this game is in front.
            const bool prtsc = (GetAsyncKeyState(VK_SNAPSHOT) & 0x8000) != 0;
            DWORD focus_pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &focus_pid);
            if (prtsc && !prtsc_down && focus_pid == GetCurrentProcessId()) {
                g_screenshot_requested = true;
            }
            prtsc_down = prtsc;
        }
        static const bool requested = DcNeural::Snapshot().enabled;
        if (requested) {
            const bool f11 = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            if (f11 && !f11_down) {
                if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
                    auto config = DcNeural::Snapshot();
                    config.passes[0].style = (config.passes[0].style + 1) % DcNeural::StyleCount;
                    DcNeural::Set(config);
                } else {
                    DcNeural::Toggle();
                }
            }
            f11_down = f11;
        }
    }
#endif
    // Before any command buffer of this frame is taken: a settings change finishes the scheduler.
    neural->BeginFrame();
    // DC_FRAME_DUMP_TRIGGER=<file>: when the file exists it is removed and this frame's
    // guest display buffer and presented image are written to DC_DUMP_DIR (default out/dump)
    // as raw 32-bit pixels (menus and movies included; the upscaler dumps scene frames only).
    static const char* frame_dump_trigger = DC_DIAGNOSTIC_ENV("DC_FRAME_DUMP_TRIGGER");
    static int frame_dump_index = 0;
    const bool frame_dump = frame_dump_trigger && std::remove(frame_dump_trigger) == 0;
    const bool screenshot = g_screenshot_requested.exchange(false);
    // scaled upscaler presets: the output-size display buffer drawn by the port.
    TemporalUpscaler::Display display{};
    const bool upscaled = rasterizer->GetUpscaler().DisplayOverride(cpu_address, display);
    VideoCore::ImageId image_id{};
    if (!upscaled) {
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        image_id = texture_cache.FindImage(desc);
        texture_cache.UpdateImage(image_id);
    }

    const u32 src_w = upscaled ? display.width : attribute.attrib.width;
    const u32 src_h = upscaled ? display.height : attribute.attrib.height;
    if (src_w > 0 && src_h > 0) {
        // VR: the window shows DcVr::NoteFrame's picture (one eye at 16:9), not the display buffer's shape;
        // its ratio is known after the frame is taken, so the last frame's is used (else every frame was made at the
        // eye's nearly square shape and the 16:9 picture squeezed into it)
        const float new_ratio = DcVr::Active() && vr_window_ratio > 0.0f
                                    ? vr_window_ratio
                                    : static_cast<float>(src_w) / static_cast<float>(src_h);
        if (new_ratio != expected_ratio) {
            expected_ratio = new_ratio;
            const vk::Extent2D extent = swapchain.GetExtent();
            SetExpectedGameSize(s32(extent.width), s32(extent.height));
        }
    }

    Frame* frame = GetRenderFrame();
    // the accepted flip identity is authoritative (zero at startup is intentional);
    // the live counter is what a frame with no accepted flip falls back to.
    frame->content_frame_id = content_frame_id;
    frame->reflex_frame_id = content_frame_id;

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange{frame_subresources},
    };

    draw_scheduler.EndRendering();
    const auto cmdbuf = draw_scheduler.CommandBuffer();
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    VideoCore::ImageViewInfo view_info{};
    view_info.format = GetFrameViewFormat(attribute.attrib.pixel_format);
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = vk::ComponentSwizzle::eOne;

    vk::ImageView image_view{};
    vk::ImageView alpha_view{}; // VR: the display buffer with its alpha (the HUD's coverage)
    vk::Extent2D image_size{};
    if (upscaled) {
        const auto device = instance.GetDevice();
        image_view = Check(device.createImageView({
            .image = display.image,
            .viewType = vk::ImageViewType::e2D,
            .format = view_info.format,
            .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity,
                           vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eOne},
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        draw_scheduler.DeferOperation([device, image_view] { device.destroyImageView(image_view); });
        image_size = vk::Extent2D{display.width, display.height};
        const vk::ImageMemoryBarrier2 to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = display.image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    } else {
        auto& image = texture_cache.GetImage(image_id);
        if (frame_dump) {
            runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            DumpRaw(instance, draw_scheduler, cmdbuf, image.GetImage(),
                    vk::ImageLayout::eTransferSrcOptimal, image.info.size.width,
                    image.info.size.height, "display", frame_dump_index);
        }
        image_view = *image.FindView(view_info).image_view;
        if (DcVr::Active()) {
            VideoCore::ImageViewInfo alpha_info = view_info;
            alpha_info.mapping.a = vk::ComponentSwizzle::eIdentity;
            alpha_view = *image.FindView(alpha_info).image_view;
        }
        image_size = vk::Extent2D{image.info.size.width, image.info.size.height};
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }
    // VR: the headset takes the display buffer at its own size (the output resolution).
    // With the HUD drawn apart the window shows the scene and the HUD put together again.
    vk::Extent2D window_size = image_size; // VR: the window's picture may be another size (one eye at 16:9)
    const bool want_skip_mirror = DcVr::MirrorOff() && !frame->is_hdr && !hdr_output &&
                                  !DcOverlay::InteractiveVisible() && !frame_generator->Wanted();
    bool vr_captured = false;
    if (const VkImageView whole = DcVr::NoteFrame(cmdbuf, frame->image, frame->is_hdr ? vk::ImageView{} : image_view,
                                                  alpha_view, VkFormat(view_info.format), image_size.width,
                                                  image_size.height, &window_size.width, &window_size.height,
                                                  &vr_captured, want_skip_mirror)) {
        image_view = vk::ImageView(whole);
    }
    DcFrame::NoteOutput(image_size.width, image_size.height);
    image_size = window_size;
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);
    vr_window_ratio = DcVr::Active() ? expected_ratio : 0.0f;

    const bool skip_mirror = vr_captured && want_skip_mirror;
    frame->vr_mirror_skipped = skip_mirror;
    bool neural_changed_final_frame = false;
    frame->hdr_ready = false;
    if (!skip_mirror) {
        image_view = fsr_pass.Render(cmdbuf, image_view, image_size, {frame->width, frame->height},
                                     fsr_settings, frame->is_hdr);

        // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
        // the post process pass still sRGB encoded and has to be decoded there instead.
        pp_settings.srgb_input =
            attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;
        // TV gamma: the game was made for TVs that decode with 2.4, PC displays decode sRGB
        // (about 2.2) and showed it washed out. The encoded values to the power gamma / 2.2 look on a PC
        // display as the picture did on a display of that gamma (2.4 by default, 2.2 as encoded).
        // Then contrast around mid grey and brightness, all from picture.ini or F4 while playing.
        // SDR only (HDR maps the picture itself).
        const auto& picture = DcSettings::Get();
        pp_settings.power = hdr_output ? 1.0f : float(picture.picture_gamma.load()) / 220.0f;
        pp_settings.contrast = hdr_output ? 1.0f : float(picture.picture_contrast.load()) / 100.0f;
        pp_settings.brightness = hdr_output ? 0.0f : float(picture.picture_brightness.load()) / 400.0f;
        pp_pass.Render(cmdbuf, image_view, image_size, *frame, pp_settings);

        // Neural rendering on the finished, display-referred frame (the UI is in it), before the HDR conversion.
        neural_changed_final_frame =
            !frame->is_hdr &&
            neural->Record(cmdbuf, DcNeural::Present,
                           {frame->image, frame->image_view, FrameGenerator::ColorFormat, frame->width,
                            frame->height, false, false},
                           {}, false);

        // HDR output: the overlay over the SDR frame, then the frame and the game's picture
        // before its UI into the HDR10 image presented in its place.
        if (hdr_output && frame->hdr_image) {
            const auto frame_barrier = [&](vk::Image image, vk::ImageLayout from, vk::ImageLayout to,
                                           vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                                           vk::PipelineStageFlags2 dst, vk::AccessFlags2 dst_access) {
                const vk::ImageMemoryBarrier2 b{
                    .srcStageMask = src,
                    .srcAccessMask = src_access,
                    .dstStageMask = dst,
                    .dstAccessMask = dst_access,
                    .oldLayout = from,
                    .newLayout = to,
                    .image = image,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                };
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
            };
            const auto attachment = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
            const auto write = vk::AccessFlagBits2::eColorAttachmentWrite;
            const auto read_access = vk::AccessFlagBits2::eColorAttachmentRead | write;
            if (DcOverlay::Visible()) {
                frame_barrier(frame->image, vk::ImageLayout::eGeneral,
                              vk::ImageLayout::eColorAttachmentOptimal, attachment, write, attachment,
                              read_access);
                DcOverlay::Render(cmdbuf, frame->image_view, {frame->width, frame->height});
                frame_barrier(frame->image, vk::ImageLayout::eColorAttachmentOptimal,
                              vk::ImageLayout::eShaderReadOnlyOptimal, attachment, write,
                              vk::PipelineStageFlagBits2::eFragmentShader,
                              vk::AccessFlagBits2::eShaderRead);
            } else {
                frame_barrier(frame->image, vk::ImageLayout::eGeneral,
                              vk::ImageLayout::eShaderReadOnlyOptimal, attachment, write,
                              vk::PipelineStageFlagBits2::eFragmentShader,
                              vk::AccessFlagBits2::eShaderRead);
            }
            frame_barrier(frame->hdr_image, vk::ImageLayout::eUndefined,
                          vk::ImageLayout::eColorAttachmentOptimal, vk::PipelineStageFlagBits2::eAllCommands,
                          vk::AccessFlagBits2::eNone, attachment, write);
            const vk::ImageView hudless = rasterizer->HdrHudless(cpu_address);
            const vk::ImageView scene = rasterizer->HdrScene(cpu_address);
            const auto& s = DcSettings::Get();
            const HostPasses::HdrPass::Params params{
                .paper_nits = s.hdr_paper.load(),
                .peak_nits = s.hdr_peak.load(),
                .has_hudless = hudless ? 1.0f : 0.0f,
            };
            hdr_pass.Render(cmdbuf, frame->image_view, hudless, scene, frame->hdr_view,
                            {frame->width, frame->height}, params);
            frame_barrier(frame->hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                          vk::ImageLayout::eGeneral, attachment, write,
                          vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryRead);
            frame_barrier(frame->image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                          vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead,
                          vk::PipelineStageFlagBits2::eAllCommands,
                          vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
            frame->hdr_ready = true;
        }
    }

    // frame generation: the frames between the previous frame and this one.
    frame->generated_count = 0;
    for (auto& generated : frame->generated) {
        generated.hdr_ready = false;
    }
    frame_generator->SetOutputSize(frame->width, frame->height);
    constexpr auto fg_color_usage =
        vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
        vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled;
    std::array<FrameGenerator::Output, FrameGenerator::MaxGenerated> fg_outputs{};
    // also for the upscaled display (outputs other than 1080p): composed the same way.
    if (frame_generator->Wanted() && frame_generator->Paused()) {
        frame_generator->Skip(); // paused with F8: everything stays set up
    } else if (!frame_generator->Wanted() || frame->is_hdr || (hdr_output && !frame->hdr_ready)) {
        ReleaseFrameGen(frame);
        frame_generator->Skip(); // HDR: this frame's inputs are not used
    } else {
        // At most the frames the display can show between two of the game's (present thread):
        // more are dropped by Mailbox, and with FIFO they would slow the game to the display.
        const bool streamline = StreamlineFg::MaxGenerated() != 0;
        const u32 count = streamline
                              ? 0
                              : std::min(EnsureGenerated(frame, frame_generator->WantedCount()),
                                         frame_gen_limit.load(std::memory_order_relaxed));
        // The picture before the UI, composed like the frame (equal outside the UI).
        vk::Image hudless{};
        vk::ImageView hudless_view{};
        vk::Extent2D hudless_size{};
        // The UI mask compares the two images. Final-image NR changes scene pixels as well
        // as UI pixels, so use the full frame when the pre-UI copy did not go through NR.
        if (const auto source = neural_changed_final_frame
                                    ? vk::ImageView{}
                                    : frame_generator->Hudless(view_info.format, hudless_size,
                                                               cpu_address);
            (count || streamline) && source && hudless_size == image_size) {
            if (hudless_frame.width != frame->width || hudless_frame.height != frame->height ||
                !hudless_frame.image) {
                // A single image: the previous frames' commands may still read the old one.
                draw_scheduler.WaitSubmitted();
                RecreateFrame(&hudless_frame, frame->width, frame->height);
            }
            const vk::ImageMemoryBarrier2 to_target{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = hudless_frame.image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_target});
            if (auto* prof = FgProfiler::Get()) {
                prof->Mark(cmdbuf, FgProfileHudless, "fg hudless upscale+pp");
            }
            const auto scaled = fsr_pass.Render(cmdbuf, source, hudless_size,
                                                {frame->width, frame->height}, fsr_settings,
                                                frame->is_hdr);
            pp_pass.Render(cmdbuf, scaled, hudless_size, hudless_frame, pp_settings);
            if (auto* prof = FgProfiler::Get()) {
                prof->Mark(cmdbuf, FgProfileFrame, "rest of the game's frame (draw queue)");
            }
            hudless = hudless_frame.image;
            hudless_view = hudless_frame.image_view;
        }
        // Also with none: a frame without generation starts the sequence over.
        for (u32 i = 0; i < count; ++i) {
            fg_outputs[i] = {frame->generated[i].image, frame->generated[i].view};
        }
        if (streamline) {
            frame->streamline_frame = frame_generator->TagStreamline(
                cmdbuf, hudless, hudless_view, frame->width, frame->height, cpu_address);
        } else {
            frame->generated_count = frame_generator->Generate(
                cmdbuf, frame->image, frame->image_view, fg_color_usage, hudless, hudless_view,
                frame->width, frame->height,
                std::span<const FrameGenerator::Output>{fg_outputs.data(), count}, cpu_address);
            if (hdr_output && frame->generated_count) {
                ConvertGeneratedToHdr(cmdbuf, frame, cpu_address);
            }
        }
    }
    if (frame_dump) {
        // The presented image as the swapchain blit reads it (General after the pass), and
        // the generated frames shown before it.
        const vk::MemoryBarrier2 done{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                      .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                      .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                      .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
        for (u32 i = 0; i < frame->generated_count; ++i) {
            char name[16];
            std::snprintf(name, sizeof(name), "generated%u", i);
            DumpRaw(instance, draw_scheduler, cmdbuf, frame->generated[i].image,
                    vk::ImageLayout::eGeneral, frame->width, frame->height, name,
                    frame_dump_index);
        }
        DumpRaw(instance, draw_scheduler, cmdbuf, frame->image, vk::ImageLayout::eGeneral,
                frame->width, frame->height, "output", frame_dump_index);
    }
    if (screenshot) {
        const vk::MemoryBarrier2 done{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                      .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                      .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                      .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
        SaveScreenshot(instance, draw_scheduler, cmdbuf, frame->image, vk::ImageLayout::eGeneral, frame->width,
                       frame->height);
    }

    // Flush frame creation commands.
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    frame->source_scheduler = &draw_scheduler;
    SubmitInfo info{};
    draw_scheduler.Flush(info);

    if (frame_dump) {
        ++frame_dump_index;
    }

    // the GPU command thread runs at most DC_FRAMES_AHEAD (default 1) guest frames
    // ahead of the GPU: it waits here for the frame that many flips back. When the GPU is the
    // bottleneck it finishes frames at an even rate; without this bound the command thread ran
    // ahead and then blocked wherever a resource ran out, so flips (and the guest's frame
    // timing) came in bursts: 12.5/25 ms alternation at 80 FPS. 0 turns it off.
    static const u32 frames_ahead = [] {
        const char* env = std::getenv("DC_FRAMES_AHEAD");
        return env ? u32(std::max(0, std::atoi(env))) : 1u;
    }();
    s64 ahead_start = 0, ahead_end = 0;
    if (frames_ahead) {
        recent_frame_ticks.push_back(frame->ready_tick);
        while (recent_frame_ticks.size() > frames_ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            if (recent_frame_ticks.size() == frames_ahead) {
                ahead_start = DcTrace::enabled ? DcTrace::NowNs() : 0;
                draw_scheduler.Wait(tick, 3);
                ahead_end = DcTrace::enabled ? DcTrace::NowNs() : 0;
            }
        }
    }
    if (DcTrace::enabled) {
        DcTrace::prep_ns.store(u64(DcTrace::NowNs() - trace_start), std::memory_order_relaxed);
        DcTrace::ahead_wait_ns.store(u64(ahead_end - ahead_start), std::memory_order_relaxed);
    }
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread, u64 content_frame_id) {
    // Request a free presentation frame.
    Frame* frame = GetRenderFrame();
    frame->generated_count = 0;
    frame->hdr_ready = false; // black: the frame itself is presented
    // The present thread has no accepted flip and keeps the live identity; the flip path
    // carries the accepted identity explicitly, including zero at startup.
    frame->content_frame_id = content_frame_id;
    frame->reflex_frame_id = present_thread ? Reflex::CurrentSimFrameId() : content_frame_id;

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    frame->source_scheduler = &scheduler;
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    if (is_game_frame && !is_reusing_frame) PassStats::Frame();
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

    // a minimized window has no pixels on Windows (0x0); keep the swapchain and skip
    // presenting until the window is restored.
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        free_frame();
        return;
    }

    // Recreate the swapchain if the window was resized.
    // also when frame generation was switched in the menu: it presents several images
    // per game frame and the swapchain gets one more for them (Swapchain::SetSurfaceProperties).
    const bool frame_gen = frame_generator->Wanted();
    if (window.GetWidth() != swapchain.GetWidth() || window.GetHeight() != swapchain.GetHeight() ||
        frame_gen != swapchain_frame_gen) {
        swapchain_frame_gen = frame_gen;
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }

    // frame generation: the generated frames first, then the game's own, evenly
    // spaced over the interval between the game's frames (the generated ones belong to the
    // time before this frame). A frame shown again has none.
    u32 generated = is_reusing_frame ? 0 : frame->generated_count;
    const auto entered = std::chrono::steady_clock::now();
    auto start = entered;
    // the deliberate waiting in this frame, and the wait for the source on the GPU. Both
    // are the pacer working as designed, so neither may count as the presenter being busy.
    double slept_ms = 0.0;
    if (!is_reusing_frame && is_game_frame) {
        const double ms =
            std::chrono::duration<double, std::milli>(start - last_game_present).count();
        if (ms > 1.0 && ms < 100.0) {
            game_frame_ms = game_frame_ms + (ms - game_frame_ms) * 0.1;
        }
        last_game_present = start;
    }
    const auto step = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double, std::milli>(game_frame_ms / (generated + 1)));
    // The game must never wait for generated frames: when every frame is in use (the GPU
    // thread would block on the next one, and the game on its GPU work: Uncharted 3 asserts
    // in FrameBegin) they are dropped and the game's frame goes out at once.
    const auto behind = [this] {
        std::scoped_lock lock{free_mutex};
        return free_queue.empty();
    };
    if (generated && behind()) {
        generated = 0;
    }
    const auto wait_until = [&slept_ms](std::chrono::steady_clock::time_point at) {
        const auto began = std::chrono::steady_clock::now();
        Common::PreciseSleepUntil(at);
        slept_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - began)
                        .count();
    };
    // A game frame that arrives early must not bunch its frames up behind the last one shown:
    // the first of them waits one step after it.
    if (generated && !DcSettings::Get().fg_pacing_gpu.load(std::memory_order_relaxed) &&
        g_last_shown.time_since_epoch().count() != 0) {
        const auto earliest = g_last_shown + step;
        if (start < earliest && earliest - start < std::chrono::milliseconds(50)) {
            wait_until(earliest);
            start = earliest;
        }
    }
    // pace images the GPU has actually finished, not CPU submissions. Until the
    // source frame is complete on the GPU, an evenly spaced batch of copies is not an evenly
    // spaced sequence on the panel.
    // The source must be complete on the GPU before its images are spaced out.
    const auto source_began = std::chrono::steady_clock::now();
    // VR: with no generated images to space out, the CPU does not wait for the frame here. The headset copy
    // waits for it on the GPU (ready_semaphore); waiting on the CPU first put xrWaitFrame (DcVr::RecordFrame) after
    // the whole render, so a frame done just past the runtime's slot lost a whole slot: with OFXR at 40 of 80 Hz
    // p99 went 28 -> 49 ms. DC_VR_SOURCE_WAIT=1 brings the wait back.
    static const bool vr_no_source_wait = [] {
        const char* env = std::getenv("DC_VR_SOURCE_WAIT");
        return !(env && env[0] == '1');
    }();
    if (frame->source_scheduler && !(vr_no_source_wait && DcVr::Active() && generated == 0)) {
        frame->source_scheduler->Wait(frame->ready_tick);
    }
    const auto paced = std::chrono::steady_clock::now();
    const double source_wait_ms = std::chrono::duration<double, std::milli>(paced - source_began).count();
    // GPU timing (Ctrl+F8, DC_FG_PACING=gpu): the generated images are spread evenly from the last real image shown to
    // the moment the GPU finished this frame (or one interval after the last one, when that is later), not from when
    // the CPU reached this point, so the spacing follows the game's rendered cadence and not the presenter's jitter.
    static std::chrono::steady_clock::time_point last_completed{}, last_real_shown{};
    static double completion_ms = 16.7;
    if (!is_reusing_frame && is_game_frame) {
        if (last_completed.time_since_epoch().count() != 0) {
            const double ms = std::chrono::duration<double, std::milli>(paced - last_completed).count();
            if (ms > 1.0 && ms < 100.0) {
                completion_ms += (ms - completion_ms) * 0.1;
            }
        }
        last_completed = paced;
    }
    const bool gpu_pacing = DcSettings::Get().fg_pacing_gpu.load(std::memory_order_relaxed) && generated &&
                            !is_reusing_frame && is_game_frame;
    std::chrono::steady_clock::time_point anchor{}, real_target{};
    if (gpu_pacing) {
        const auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double, std::milli>(completion_ms));
        anchor = last_real_shown.time_since_epoch().count() != 0 && paced - last_real_shown < interval * 3
                     ? last_real_shown
                     : paced - interval;
        real_target = std::max(paced, anchor + interval);
    }
    const auto image_target = [&](u32 k) { return anchor + (real_target - anchor) * (k + 1) / (generated + 1); };
    // The input gate bounds unfinished source work, not the CPU sleeps that spread the
    // generated images over the display interval: let the guest start its next source as soon
    // as this one is rendered. Holding the slot until the last present starves the GPU.
    if (is_game_frame && !is_reusing_frame) {
        Reflex::OnSourceReady(frame->flip_ticket);
    }
    // One application-rendered frame owns the whole interpolation group: the ordinary present
    // markers wrap it and each physical present inside carries out-of-band markers, so the
    // driver attributes every image to this source instead of mapping one ID several times.
    reflex_grouped = generated > 0;
    if (reflex_grouped) {
        Reflex::OnPresentBegin(frame->reflex_frame_id, true);
    }
    Reflex::OnSourceCadence(reflex_grouped ? static_cast<int>(EmulatorSettings.GetFrameLimit())
                                            : 0,
                            static_cast<std::int64_t>(game_frame_ms.load() * 1e6),
                            reflex_grouped);
    u32 shown = 0;
    for (; shown < generated; ++shown) {
        if (gpu_pacing) {
            if (shown > 0 && behind()) {
                break;
            }
            wait_until(image_target(shown));
        } else if (shown > 0) {
            if (behind()) {
                break;
            }
            wait_until(start + step * shown);
        }
        if (!PresentImage(frame, frame->generated[shown].image, false)) {
            break;
        }
    }
    if (shown && !behind()) {
        wait_until(gpu_pacing ? real_target : start + step * shown);
    }
    const auto presented_generated = std::chrono::steady_clock::now();
    if (is_game_frame && !is_reusing_frame) {
        AntiLag::Present(EmulatorSettings.GetFrameLimit());   // AMD Anti-Lag 2: the real frame reaches the display
    }
    const bool streamline = StreamlineFg::MaxGenerated() != 0;
    if (streamline) {
        // Streamline generates at vkQueuePresentKHR. The in-engine pacer stays
        // idle and the real image is the only one we submit to the swapchain.
        const bool matching_extent = frame->width == swapchain.GetWidth() &&
                                     frame->height == swapchain.GetHeight();
        StreamlineFg::BeforePresent(
            is_game_frame && !is_reusing_frame && matching_extent ? frame->streamline_frame : nullptr,
            frame_generator->WantedCount(), swapchain.GetWidth(), swapchain.GetHeight());
    }
    const bool real_submitted =
        PresentImage(frame, frame->image, true, is_game_frame && !is_reusing_frame);
    const u32 streamline_generated = streamline ? StreamlineFg::AfterPresent() : 0;
    if (streamline) {
        auto& settings = DcSettings::Get();
        settings.frame_gen_now = int(streamline_generated);
        settings.game_fps = float(1000.0 / game_frame_ms.load(std::memory_order_relaxed));
    }
    if (!real_submitted) {
        if (reflex_grouped) {
            Reflex::OnPresentEnd(frame->reflex_frame_id, true);
            reflex_grouped = false;
        }
        if (shown) {
            // The frame's fence was not reset and so does not cover the generated frames'
            // blits: they must be done before the frame is drawn again.
            present_scheduler.Finish();
        }
        free_frame();
        return;
    }
    if (!is_reusing_frame && is_game_frame) {
        last_real_shown = std::chrono::steady_clock::now();   // the anchor of GPU timing pacing
    }
    if (!streamline && !is_reusing_frame && is_game_frame) {
        // The presenter's own cost: acquire, copy and vkQueuePresent for every image. The waits
        // above are the pacing, and the GPU wait is the game's render, so counting them made a
        // healthy frame look like a presenter that cannot keep up.
        const double total_ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - entered)
                                    .count();
        UpdateFrameGenLimit(frame_gen, shown,
                            std::max(0.0, total_ms - slept_ms - source_wait_ms));
    }
    if (reflex_grouped) {
        Reflex::OnPresentEnd(frame->reflex_frame_id, true);
        reflex_grouped = false;
    }
    // Every real source frame leaves the bounded backlog when this call returns, including a
    // minimized window or a skipped present, so a slot can never leak.
    if (!is_reusing_frame && is_game_frame) {
        Reflex::OnPresentRetired(frame->flip_ticket);
    }
    // The log shows whether frame generation really made frames: every 10 seconds.
    if (frame_gen && !is_reusing_frame && is_game_frame) {
        static auto window_start = std::chrono::steady_clock::now();
        static u32 game_frames = 0, with_generated = 0, presented_generated_count = 0;
        ++game_frames;
        with_generated += frame->generated_count || streamline_generated ? 1 : 0;
        presented_generated_count += shown + streamline_generated;
        const auto now_time = std::chrono::steady_clock::now();
        if (now_time - window_start >= std::chrono::seconds(10)) {
            std::printf("Frame generation: %u of %u game frames had interpolation; "
                        "%u generated images reported by the presenter in %.1f s\n",
                        with_generated, game_frames, presented_generated_count,
                        std::chrono::duration<double>(now_time - window_start).count());
            {
                // GPU memory by the allocator, to tell a leak from the game's own growth (compare across lines).
                VmaTotalStatistics totals{};
                vmaCalculateStatistics(instance.GetAllocator(), &totals);
                std::printf("Memory: GPU allocator %u allocations, %.0f MB in use; driver says %.0f MB used by this process; FSR 3.1 frames waiting %zu\n",
                            totals.total.statistics.allocationCount,
                            totals.total.statistics.allocationBytes / 1048576.0,
                            instance.CanReportMemoryUsage() ? instance.GetDeviceMemoryUsage() / 1048576.0 : 0.0,
                            frame_generator->PendingFsr3());
            }
            window_start = now_time;
            game_frames = with_generated = presented_generated_count = 0;
        }
    }
    // DC_FPS_LOG=1: frame generation's pacing every 5 seconds.
    static const bool fg_trace = [] {
        const char* env = DC_DIAGNOSTIC_ENV("DC_FPS_LOG");
        return env && env[0] == '1';
    }();
    if (fg_trace && is_game_frame && !is_reusing_frame) {
        static auto window = start;
        static u32 frames = 0, made = 0, shown_total = 0;
        static double busy_ms = 0.0, present_ms = 0.0;
        ++frames;
        made += frame->generated_count;
        shown_total += shown;
        const auto end = std::chrono::steady_clock::now();
        busy_ms += std::chrono::duration<double, std::milli>(end - start).count();
        present_ms += std::chrono::duration<double, std::milli>(end - presented_generated).count();
        const double elapsed = std::chrono::duration<double>(end - window).count();
        if (elapsed >= 5.0) {
            std::printf("Frame generation pacing: %.1f game frames/s, %u generated, %u shown, "
                        "Present %.2f ms/frame (last image %.2f ms), interval %.2f ms\n",
                        frames / elapsed, made, shown_total, busy_ms / frames, present_ms / frames,
                        game_frame_ms.load());
            window = end;
            frames = made = shown_total = 0;
            busy_ms = present_ms = 0.0;
        }
    }

    // A line every 30 s for support: how the game was running when something went wrong.
    if (is_game_frame && !is_reusing_frame) {
        static auto status_window = std::chrono::steady_clock::now();
        static u32 status_games = 0, status_images = 0, status_hitches = 0;
        static double status_worst_ms = 0.0;
        static auto status_prev = status_window;
        ++status_games;
        status_images += 1 + shown + streamline_generated;
        const auto status_now = std::chrono::steady_clock::now();
        {
            const double frame_ms = std::chrono::duration<double, std::milli>(status_now - status_prev).count();
            status_prev = status_now;
            status_worst_ms = std::max(status_worst_ms, frame_ms);
            status_hitches += frame_ms > 50.0 ? 1 : 0;
        }
        const double status_s = std::chrono::duration<double>(status_now - status_window).count();
        if (status_s >= 30.0) {
            const auto& cfg = DcSettings::Get();
            std::printf("Status: %.1f game fps, %.1f shown fps over %.0f s; frame generation %s, anti-aliasing %s",
                        status_games / status_s, status_images / status_s, status_s,
                        cfg.frame_gen == DcSettings::FrameGenOff ? "off"
                        : cfg.frame_gen_paused              ? "paused"
                                                            : DcSettings::FrameGenName(cfg.frame_gen),
                        DcSettings::AaName(cfg.aa_mode));
            std::printf("; worst frame %.0f ms, %u over 50 ms", status_worst_ms, status_hitches);
            {
                // Game files looked for and not found (runtime_file.c): on disk, and answered from memory.
                static u64 last_slow = 0, last_fast = 0, last_us = 0;
                u64 slow = 0, fast = 0, us = 0;
                runtime_file_miss_stats(&slow, &fast, &us);
                if (slow != last_slow || fast != last_fast) {
                    std::printf("; missing game files %llu on disk (%.0f ms), %llu from memory",
                                static_cast<unsigned long long>(slow - last_slow), (us - last_us) / 1000.0,
                                static_cast<unsigned long long>(fast - last_fast));
                }
                last_slow = slow, last_fast = fast, last_us = us;
            }
#ifdef _WIN32
            {
                PROCESS_MEMORY_COUNTERS counters{};
                if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
                    std::printf("; process memory %zu MB (peak %zu MB, commit %zu MB)",
                                size_t(counters.WorkingSetSize >> 20), size_t(counters.PeakWorkingSetSize >> 20),
                                size_t(counters.PagefileUsage >> 20));
                }
            }
#endif
            std::puts("");
            status_window = status_now;
            status_games = status_images = status_hitches = 0;
            status_worst_ms = 0.0;
        }
    }
    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

void Presenter::UpdateFrameGenLimit(bool wanted, u32 shown, double work_ms) {
    auto& settings = DcSettings::Get();
    settings.game_fps = float(1000.0 / game_frame_ms.load(std::memory_order_relaxed));
    if (!wanted) {
        frame_gen_limit = 0;
        settings.frame_gen_now = 0;
        settings.frame_gen_flip_limit = 0;
        present_busy = 0.0;
        return;
    }
    const double interval = game_frame_ms.load(std::memory_order_relaxed);
    const u32 hz = DcDisplayRefreshHz();
    const auto now = std::chrono::steady_clock::now();
    const u32 before = frame_gen_limit.load(std::memory_order_relaxed);
    u32 limit = before;
    // The images the display shows per game frame: 60 FPS on 144 Hz has room for one generated
    // frame, on 240 Hz for three. Decided once a second from that second's game frame rate
    // (single slow frames while an area loads do not count): down at once when 10% short, up
    // after two seconds with 5% to spare.
    ++limit_frames;
    const double window_s = std::chrono::duration<double>(now - limit_window).count();
    if (window_s >= 1.0) {
        const double ratio = hz * window_s / limit_frames;
        limit_window = now;
        limit_frames = 0;
        if (window_s < 2.0) { // not the first, nor after a pause of the game
            if (limit > 0 && ratio < (limit + 1) * 0.9) {
                while (limit > 0 && ratio < (limit + 1) * 0.9) {
                    --limit;
                }
                limit_up_seconds = 0;
            } else if (limit < FrameGenerator::MaxGenerated && ratio >= (limit + 2) * 0.95) {
                if (++limit_up_seconds >= 2) {
                    ++limit;
                    limit_up_seconds = 0;
                }
            } else {
                limit_up_seconds = 0;
            }
        }
    }
    const bool fifo = swapchain.WaitsForDisplay();
    if (!settings.frame_gen_fit_display || fifo) {
        // The multiplier as chosen, past the display's refresh rate with an uncapped game (the
        // display shows the newest image at each refresh); with FIFO the game is capped below
        // instead. The pause below still applies.
        limit = FrameGenerator::MaxGenerated;
    }
    if (fifo && settings.frame_gen_auto) {
        // Automatic multiplier: with V-Sync the game is paced to refresh / (generated + 1), so a fixed 4x on a
        // 240 Hz display holds the game at 60 FPS even when it could run 120. Here the count follows the game: down
        // a step when the game sits at its pacing limit for 3 s (it may be faster, and the lower count lifts the
        // limit), up a step when it runs well below the limit for 5 s and the display has room. After a step no
        // opposite step for 15 to 30 s, so a game that sits right on a boundary does not flip back and forth.
        static u32 auto_count = 0;
        static auto auto_window = now;
        static int auto_frames = 0, auto_up_s = 0, auto_capped_s = 0, auto_hold_s = 0;
        const u32 chosen = std::max(1u, frame_generator->WantedCount());   // the multiplier chosen, within what the card can do
        if (!auto_count || auto_count > chosen) {
            auto_count = chosen;
        }
        ++auto_frames;
        const double secs = std::chrono::duration<double>(now - auto_window).count();
        if (secs >= 1.0) {
            const double fps = auto_frames / secs;
            auto_window = now;
            auto_frames = 0;
            if (secs < 2.0) { // not the first window, nor after a pause of the game
                const double cap = double(hz) / (auto_count + 1);
                if (auto_hold_s > 0) {
                    --auto_hold_s;
                }
                if (fps < cap * 0.92) {
                    auto_capped_s = 0;
                    const u32 fit = u32(std::clamp(int(hz / fps) - 1, 1, int(chosen)));
                    if (fit > auto_count && auto_hold_s <= 0) {
                        if (++auto_up_s >= 5) {
                            ++auto_count;
                            auto_up_s = 0;
                            auto_hold_s = 30;
                            std::printf("Frame generation: automatic multiplier up to %ux (game %.0f FPS, display %u Hz)\n",
                                        auto_count + 1, fps, hz);
                        }
                    } else {
                        auto_up_s = 0;
                    }
                } else {
                    auto_up_s = 0;
                    if (auto_count > 1 && auto_hold_s <= 0 && ++auto_capped_s >= 8) {
                        --auto_count;
                        auto_capped_s = 0;
                        auto_hold_s = 15;   // a step changes the pacing: let the game settle before the next one
                        std::printf("Frame generation: automatic multiplier down to %ux (game held at %.0f FPS, display %u Hz)\n",
                                    auto_count + 1, fps, hz);
                    }
                }
            }
        }
        limit = auto_count;
    }
    // The share of the game's frame interval spent on presentation work: acquire, copy and
    // vkQueuePresent for every image. Near one the presentation holds the game back (FIFO on a
    // display slower than measured, a GPU too slow for generation): off for a while, longer each
    // time. The pacing sleeps and the GPU wait are excluded; they are the pacer and the game, not
    // this thread failing.
    // Startup, menus and camera cuts can present only a real frame. They cannot
    // tell us whether presenting the interpolated images is too expensive.
    const double busy = shown ? work_ms / interval : 0.0;
    present_busy += (busy - present_busy) * 0.1;
    if (shown && before && present_busy > 0.97) {
        frame_gen_hold_seconds =
            now - frame_gen_hold_until > std::chrono::seconds(60)
                ? 5
                : std::min(frame_gen_hold_seconds * 2, 120);
        frame_gen_hold_until = now + std::chrono::seconds(frame_gen_hold_seconds);
        std::printf("Frame generation: paused for %d s, presenting does not keep up (%.1f ms of "
                    "presenter work in a %.1f ms game frame; is the display slower than measured?)\n",
                    frame_gen_hold_seconds, work_ms, interval);
        present_busy = 0.0;
    }
    if (now < frame_gen_hold_until) {
        limit = 0;
    }
    if (limit != before && settings.frame_gen_fit_display) {
        std::printf("Frame generation: %u generated per game frame (display %u Hz, game %.0f "
                    "FPS)\n",
                    limit, hz, 1000.0 / interval);
    }
    // FIFO (V-Sync; AMD's Windows driver has no Mailbox) shows at most `hz` images a second
    // and makes each one more wait for the display: the game is capped so that its frames and
    // the generated ones fit, e.g. 72 FPS for 2x on 144 Hz (VideoOut applies it).
    int flip_limit = 0;
    if (fifo && limit) {
        const u32 count = std::min(frame_generator->WantedCount(), limit);
        flip_limit = count ? int(hz / (count + 1)) : 0;
    }
    if (flip_limit != settings.frame_gen_flip_limit.exchange(flip_limit) && flip_limit) {
        std::printf("Frame generation: V-Sync (FIFO) at %u Hz: the game is capped at %d FPS so "
                    "its frames and the generated ones fit\n",
                    hz, flip_limit);
    }
    frame_gen_limit = limit;
    settings.frame_gen_now = int(limit);
    settings.frame_gen_display_hz = int(hz);
}

// DC_SHOT_DIR: when <dir>/shot.request exists, the next game frame is saved as <dir>/<its contents>.png
// (the request is removed). For comparing renders; the copy waits for the GPU once.
namespace {
std::string TakeShotRequest() {
    static const char* dir = std::getenv("DC_SHOT_DIR");
    if (!dir || !*dir) {
        return {};
    }
    const std::string request = std::string(dir) + "/shot.request";
    FILE* file = std::fopen(request.c_str(), "rb");
    if (!file) {
        return {};
    }
    char name[128] = {};
    const size_t got = std::fread(name, 1, sizeof(name) - 1, file);
    std::fclose(file);
    std::remove(request.c_str());
    std::string base(name, got);
    while (!base.empty() && std::isspace(static_cast<unsigned char>(base.back()))) {
        base.pop_back();
    }
    return std::string(dir) + "/" + (base.empty() ? std::string("shot") : base) + ".png";
}
} // namespace

bool Presenter::PresentImage(Frame* frame, vk::Image image, bool last, bool notify_launcher) {
    const bool skip_mirror = last && frame->vr_mirror_skipped;
    if (skip_mirror) {
        const u32 win_w = window.GetWidth();
        const u32 win_h = window.GetHeight();
        const bool resized = win_w != 0 && win_h != 0 &&
                             (win_w != vr_mirror_cleared_w || win_h != vr_mirror_cleared_h);
        const bool need_clear = (!vr_mirror_cleared || resized) && win_w != 0 && win_h != 0;
        bool clear_acquired = false;
        if (need_clear) {
            clear_acquired = swapchain.AcquireNextImage();
            if (!clear_acquired) {
                swapchain.Recreate(win_w, win_h);
                clear_acquired = swapchain.AcquireNextImage();
            }
        }
        const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
        ASSERT_MSG(reset_result == vk::Result::eSuccess,
                   "Unexpected error resetting present done fence: {}",
                   vk::to_string(reset_result));
        auto& scheduler = present_scheduler;
        Reflex::SetRecordingFrameId(frame->reflex_frame_id);
        scheduler.SetFrameId(frame->reflex_frame_id);
        const auto cmdbuf = scheduler.CommandBuffer();
        if (clear_acquired) {
            const vk::Extent2D extent = swapchain.GetExtent();
            DcFrame::NoteDisplay(extent.width, extent.height);
            SetExpectedGameSize(s32(extent.width), s32(extent.height));
            const vk::Image swapchain_image = swapchain.Image();
            const vk::ImageSubresourceRange color_range{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            };
            const vk::ImageMemoryBarrier to_clear{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                                   vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_clear);
            const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
            cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black,
                                   color_range);
            const vk::ImageMemoryBarrier to_present{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                   vk::PipelineStageFlagBits::eBottomOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
        }
        DcVr::g_queue_mutex = &Scheduler::submit_mutex;
        DcVr::RecordFrame(cmdbuf, image, frame->width, frame->height);
        DcOverlay::NotePresent();
        SubmitInfo info{};
        if (clear_acquired) {
            info.AddWait(swapchain.GetImageAcquiredSemaphore());
            info.AddSignal(swapchain.GetPresentReadySemaphore());
        }
        info.AddWait(frame->ready_semaphore, frame->ready_tick);
        info.AddSignal(frame->present_done);
        scheduler.Flush(info);
        Reflex::TraceCpuPresent(frame->content_frame_id);
        {
            std::scoped_lock submit_lock{Scheduler::submit_mutex};
            DcVr::AfterSubmit();
            if (clear_acquired) {
                if (swapchain.Present()) {
                    vr_mirror_cleared = true;
                    vr_mirror_cleared_w = win_w;
                    vr_mirror_cleared_h = win_h;
                } else if (window.GetWidth() != 0 && window.GetHeight() != 0) {
                    swapchain.Recreate(window.GetWidth(), window.GetHeight());
                }
            }
            if (notify_launcher) {
                DcLauncherReady::GameFramePresented(true, false);
            }
        }
        return true;
    }
    vr_mirror_cleared = false;

    if (!swapchain.AcquireNextImage()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
        if (!swapchain.AcquireNextImage()) {
            // User resizes the window too fast and GPU can't keep up. Skip this frame.
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            return false;
        }
    }

    // Reset fence for queue submission. Do it here instead of GetRenderFrame() because we may
    // skip frame because of slow swapchain recreation. If a frame skip occurs, we skip signal
    // the frame's present fence and future GetRenderFrame() call will hang waiting for this frame.
    if (last) {
        const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
        ASSERT_MSG(reset_result == vk::Result::eSuccess,
                   "Unexpected error resetting present done fence: {}",
                   vk::to_string(reset_result));
    }

    // the frame is blitted (letterboxed) straight into the swapchain image; with HDR
    // output its HDR10 picture, which already has the overlay.
    bool hdr_frame = hdr_output && frame->hdr_ready && image == frame->image;
    if (hdr_output && !hdr_frame) {
        for (const auto& generated : frame->generated) {
            if (generated.hdr_ready && image == generated.image) {
                image = generated.hdr_image;
                hdr_frame = true;
                break;
            }
        }
    }
    if (hdr_frame && image == frame->image) {
        image = frame->hdr_image;
    }
    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    // Attribute the copy submission to the source it belongs to. Only a real, ungrouped
    // present owns the driver's ordinary PRESENT markers.
    Reflex::SetRecordingFrameId(frame->reflex_frame_id);
    scheduler.SetFrameId(frame->reflex_frame_id);
    const bool reflex_ordinary = last && !reflex_grouped;
    const auto cmdbuf = scheduler.CommandBuffer();

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        const vk::Extent2D extent = swapchain.GetExtent();
    DcFrame::NoteDisplay(extent.width, extent.height);
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        const vk::ImageSubresourceRange color_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask =
                    vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                               {}, {}, pre_barriers);
        const vk::ImageBlit blit =
            MakeImageBlitFit(frame->width, frame->height, extent.width, extent.height);
        // the clear only fills the bars around a frame of another aspect ratio; a blit covering the
        // whole swapchain image skips it (a 4K clear and a barrier per frame). DC_PRESENT_CLEAR=1: always clear.
        static const bool always_clear = [] {
            const char* env = std::getenv("DC_PRESENT_CLEAR");
            return env && env[0] == '1';
        }();
        const bool covers = blit.dstOffsets[0].x == 0 && blit.dstOffsets[0].y == 0 &&
                            blit.dstOffsets[1].x == s32(extent.width) &&
                            blit.dstOffsets[1].y == s32(extent.height);
        if (always_clear || !covers) {
            const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
            cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black,
                                   color_range);
            const vk::MemoryBarrier clear_done{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                   vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
        }
        cmdbuf.blitImage(image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                         vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eLinear);
        if (last && notify_launcher) {
            shot_path = TakeShotRequest();
            if (!shot_path.empty()) {
                const vk::BufferCreateInfo buffer_info{
                    .size = vk::DeviceSize(frame->width) * frame->height * 4,
                    .usage = vk::BufferUsageFlagBits::eTransferDst,
                };
                const VmaAllocationCreateInfo shot_alloc{
                    .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                    .usage = VMA_MEMORY_USAGE_AUTO,
                };
                VkBuffer buffer{};
                VmaAllocationInfo shot_info{};
                if (vmaCreateBuffer(instance.GetAllocator(), &static_cast<const VkBufferCreateInfo&>(buffer_info),
                                    &shot_alloc, &buffer, &shot_allocation, &shot_info) == VK_SUCCESS) {
                    shot_buffer = buffer;
                    shot_mapped = shot_info.pMappedData;
                    shot_width = frame->width;
                    shot_height = frame->height;
                    const vk::BufferImageCopy region{
                        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                        .imageExtent = {frame->width, frame->height, 1},
                    };
                    cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, shot_buffer, region);
                } else {
                    shot_path.clear();
                }
            }
        }
        // VR: the headset gets this frame too.
        if (last) {
            DcVr::g_queue_mutex = &Scheduler::submit_mutex;
            DcVr::RecordFrame(cmdbuf, image, frame->width, frame->height);
        }
        // the settings menu / FPS counter over the frame, at display resolution.
        DcOverlay::NotePresent();
        const bool overlay = DcOverlay::Visible() && !hdr_output;
        const std::array post_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead |
                                               vk::AccessFlagBits::eColorAttachmentWrite
                                         : vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal
                                     : vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eAllCommands,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        if (overlay) {
            DcOverlay::Render(cmdbuf, swapchain.ImageView(), extent);
            const vk::ImageMemoryBarrier to_present{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eBottomOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
        }
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    // Flush vulkan commands.

    SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    if (last) {
        // Also covers the generated frames' submissions before it on this queue.
        info.AddSignal(frame->present_done);
    }
    scheduler.Flush(info);
    if (!shot_path.empty()) {
        scheduler.Finish();
        vmaInvalidateAllocation(instance.GetAllocator(), shot_allocation, 0, VK_WHOLE_SIZE);
        size_t size = 0;
        void* png = tdefl_write_image_to_png_file_in_memory(shot_mapped, int(shot_width), int(shot_height), 4,
                                                            &size);
        if (FILE* out = png ? std::fopen(shot_path.c_str(), "wb") : nullptr) {
            std::fwrite(png, 1, size, out);
            std::fclose(out);
            std::printf("Screenshot: %s (%ux%u)\n", shot_path.c_str(), shot_width, shot_height);
        }
        mz_free(png);
        vmaDestroyBuffer(instance.GetAllocator(), shot_buffer, shot_allocation);
        shot_buffer = VK_NULL_HANDLE;
        shot_path.clear();
    }

    if (last) {
        Reflex::TraceCpuPresent(frame->content_frame_id);
    }
    Reflex::OnPresentBegin(frame->reflex_frame_id, reflex_ordinary);
    // Present to swapchain.
    {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        if (last) {
            DcVr::AfterSubmit();
        }
        const bool presented = swapchain.Present();
        if (presented && notify_launcher) {
            DcLauncherReady::GameFramePresented(true, false);
        }
        if (!presented && window.GetWidth() != 0 && window.GetHeight() != 0) {
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
    }
    Reflex::OnPresentEnd(frame->reflex_frame_id, reflex_ordinary);
    static const bool latency_log = [] {
        if (std::getenv("DC_REFLEX_TIMING")) {
            return true;
        }
        return false;
    }();
    if (last && latency_log) {
        // Driver report queries disturb presentation under GPU load: sample at 1 Hz, or on every
        // frame when a detailed run asks for it.
        static auto last_report = std::chrono::steady_clock::time_point{};
        static auto window_start = std::chrono::steady_clock::now();
        static u64 last_present_id{};
        static double sum_input_to_present{}, sum_input_to_gpu{}, sum_sim{}, sum_submit_wait{};
        static int samples{};
        const bool raw = std::getenv("DC_REFLEX_TIMING") != nullptr;
        const bool every = [] {
            const char* v = std::getenv("DC_REFLEX_DRIVER_TIMING_FULL");
            return v && v[0] == '1';
        }();
        const auto now = std::chrono::steady_clock::now();
        if (every || now - last_report >= std::chrono::seconds(1)) {
            last_report = now;
            Reflex::LatencyReport r{};
            if (Reflex::QueryLatencyTimings(&r) && r.present_id > last_present_id) {
                last_present_id = r.present_id;
                if (raw) {
                    std::printf("reflex timing: id=%llu input=%llu sim=%llu..%llu render=%llu..%llu "
                                "present=%llu..%llu gpu=%llu..%llu\n",
                                (unsigned long long)r.present_id, (unsigned long long)r.input_sample_us,
                                (unsigned long long)r.sim_start_us, (unsigned long long)r.sim_end_us,
                                (unsigned long long)r.render_submit_start_us,
                                (unsigned long long)r.render_submit_end_us,
                                (unsigned long long)r.present_start_us,
                                (unsigned long long)r.present_end_us,
                                (unsigned long long)r.gpu_render_start_us,
                                (unsigned long long)r.gpu_render_end_us);
                }
                if (r.input_sample_us && r.present_end_us > r.input_sample_us && r.gpu_render_end_us > r.input_sample_us) {
                    sum_input_to_present += double(r.present_end_us - r.input_sample_us) / 1000.0;
                    sum_input_to_gpu += double(r.gpu_render_end_us - r.input_sample_us) / 1000.0;
                    sum_sim += double(r.sim_end_us - r.sim_start_us) / 1000.0;
                    sum_submit_wait += double(r.render_submit_start_us - r.sim_end_us) / 1000.0;
                    ++samples;
                }
            }
        }
        if (now - window_start >= std::chrono::seconds(10)) {
            window_start = now;
            if (samples) {
                std::printf("Latency (Reflex, %d samples in 10 s, frame generation %u): input to the end of the game's GPU work %.1f ms, "
                            "input to the picture handed to the display %.1f ms (game simulation %.1f ms, wait before render submit %.1f ms)\n",
                            samples, frame_gen_limit.load(), sum_input_to_gpu / samples, sum_input_to_present / samples,
                            sum_sim / samples, sum_submit_wait / samples);
            }
            sum_input_to_present = sum_input_to_gpu = sum_sim = sum_submit_wait = 0;
            samples = 0;
        }
    }
    g_last_shown = std::chrono::steady_clock::now();
    return true;
}

Frame* Presenter::GetRenderFrame() {
    // Wait for free presentation frames
    Frame* frame;
    {
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }
    frame->streamline_frame = nullptr;

    const vk::Device device = instance.GetDevice();
    vk::Result result{};

    const auto wait = [&]() {
        result = device.waitForFences(frame->present_done, false, std::numeric_limits<u64>::max());
        return result;
    };

    // Wait for the presentation to be finished so all frame resources are free
    while (wait() != vk::Result::eSuccess) {
        if (result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceLost();
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
        // Retry if the waiting times out
        if (result == vk::Result::eTimeout) {
            continue;
        }
    }

    if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
        frame->is_hdr != GameHdr() || (hdr_output && !frame->hdr_image)) {
        RecreateFrame(frame, expected_frame_width, expected_frame_height);
    }

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // no surface (minimized window): keep the last frame size
    }
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
