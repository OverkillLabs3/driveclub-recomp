#include <algorithm>
#include <map>
#include <tuple>
#include <vector>
#include "../../../shim/diagnostics.h"
#include "cmask_metadata.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdio>
#include <unordered_map>
#include <xxhash.h>

#include "toggles.h"
#include "frametrace.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "prompts.h"
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {
namespace {
// Leaf-only, independent of TextureCache::mutex.
std::mutex metadata_mutex;
}

static constexpr u64 PageShift = 12;
static constexpr u64 NumFramesBeforeRemoval = 32;

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()},
      membership_gen_enabled{[] {
          const char* env = std::getenv("DC_MEMO_MEMBERSHIP");
          return !(env && env[0] == '0');
      }()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    pressure_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      DEFAULT_PRESSURE_GC_MEMORY));
    critical_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      DEFAULT_CRITICAL_GC_MEMORY));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

bool TextureCache::SyncBadgeTexture(VAddr address) {
    const auto id = FindImageFromRange(address, 0);
    if (!id) {
        return false;
    }
    auto& image = slot_images[id];
    const auto& info = image.info;
    // This guest call reads a single 32-bit 2D surface. Preserve its tiled layout
    // for the game's CPU conversion, using the same tiler as GPU buffer aliases.
    if (info.props.is_depth || info.props.is_block || info.num_bits != 32 ||
        info.num_samples != 1 || info.resources.layers != 1 || info.resources.levels != 1 ||
        info.size.depth != 1 || info.size.width != info.size.height ||
        (info.size.width != 64 && info.size.width != 256) ||
        !Core::Memory::Instance()->IsValidMapping(address, info.guest_size)) {
        return false;
    }
    const auto& mip = info.mips_layout[0];
    vk::BufferImageCopy region{
        .bufferOffset = mip.offset,
        .bufferRowLength = mip.pitch,
        .bufferImageHeight = mip.height,
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .imageExtent = {info.size.width, info.size.height, 1},
    };
    const auto staging = runtime.GetStagingPool().Request(
        info.guest_size, MemoryType::HostCached, instance.StorageMinAlignment());
    tile_manager.TileImage(image, std::span{&region, 1}, staging.buffer, staging.offset);
    scheduler.RequestHostReadBarrier();
    scheduler.Finish(6);
    staging.Invalidate();
    const bool written = Core::Memory::Instance()->TryWriteBacking(
        std::bit_cast<u8*>(address), staging.mapped, info.guest_size);
    if (const char* trace = std::getenv("DC_BADGE_PIXELS"); trace && trace[0] == '1') {
        const size_t nonzero = std::count_if(staging.mapped, staging.mapped + info.guest_size,
                                             [](u8 value) { return value != 0; });
        std::fprintf(stderr, "BADGE_SURFACE source=%#llx %ux%u tiled=%d nonzeroBytes=%zu written=%d\n",
                     static_cast<unsigned long long>(address), info.size.width, info.size.height,
                     int(info.IsTiled()), nonzero, int(written));
    }
    return written;
}

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    // A fence does not wait for the GPU: each linear image is copied into its own staging buffer and
    // written to guest memory once the GPU is done, so the game sees the pixels up to a frame late.
    // That suits what the game reads every frame (exposure, lighting). DC_LINEAR_ASYNC=0 waits as before.
    static const bool async = [] {
        const char* env = std::getenv("DC_LINEAR_ASYNC");
        return !(env && env[0] == '0');
    }();
    if (!async) {
        for (const ImageId image_id : download_images) {
            DownloadImageMemory(image_id, true);
        }
        download_images.clear();
        return;
    }
    bool recorded = false;
    for (const ImageId image_id : download_images) {
        Image& image = slot_images[image_id];
        if (image.info.num_samples > 1) {
            DownloadImageMemory(image_id, true);  // a copy into a buffer needs a single-sample image
            continue;
        }
        if (True(image.flags & ImageFlagBits::GpuModified)) {
            DownloadImageMemory(image_id, false);
            recorded = true;
        }
    }
    download_images.clear();
    if (recorded) {
        // Makes the copies visible to the host reads of the deferred write-back.
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        // Recorded in order with the other commands: taking the command buffer here made the GPU
        // thread wait for the recording thread to drain at every fence.
        scheduler.Record([barrier](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1,
                .pMemoryBarriers = &barrier,
            });
        });
    }
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    // A tiled image read back row by row lands its texels at the wrong guest addresses (a CPU
    // read of a tiled exposure texture got wrong values). Re-tile it into guest layout first,
    // as upstream does. Linear images keep the direct copy below.
    if (image.info.props.is_tiled && image.info.resources.layers == 1) {
        u32 download_size = 0;
        boost::container::small_vector<vk::BufferImageCopy, 8> copies;
        for (u32 mip = 0; mip < image.info.resources.levels; ++mip) {
            const u32 width = std::max(image.info.size.width >> mip, 1u);
            const u32 height = std::max(image.info.size.height >> mip, 1u);
            const u32 depth =
                image.info.props.is_volume ? std::max(image.info.size.depth >> mip, 1u) : 1u;
            const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[mip];
            copies.push_back(vk::BufferImageCopy{
                .bufferOffset = mip_offset,
                .bufferRowLength = mip_pitch,
                .bufferImageHeight = mip_height,
                .imageSubresource = {image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil, mip, 0,
                                     1},
                .imageOffset = {0, 0, 0},
                .imageExtent = {mip_pitch ? std::min(mip_pitch, width) : width,
                                mip_height ? std::min(mip_height, height) : height, depth},
            });
            download_size += mip_size;
        }
        ASSERT(download_size <= image.info.guest_size);
        const auto download = runtime.GetStagingPool().Request(
            u32(image.info.guest_size), MemoryType::HostCached,
            u32(instance.StorageMinAlignment()), !sync);
        tile_manager.TileImage(image, copies, download.buffer, download.offset);
        if (sync) {
            scheduler.RequestHostReadBarrier();
            scheduler.Finish(6);
            download.Invalidate();
            Core::Memory::Instance()->TryWriteBacking(
                std::bit_cast<u8*>(image.info.guest_address), download.mapped, download_size);
        } else {
            scheduler.DeferPriorityOperation(
                [this, device_addr = image.info.guest_address, download, download_size] {
                    download.Invalidate();
                    Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                              download.mapped, download_size);
                    runtime.GetStagingPool().FreeDeferred(download);
                });
        }
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish(6);
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

namespace {
// the hash of guest memory read through the backing view: a page the GPU wrote is protected, and
// hashing it through the guest view faulted (a download, or a deadlock when the caller holds this cache's lock
// in a guest-thread fault handler).
extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
u64 HashGuestMemory(VAddr addr, u64 size) {
    static thread_local XXH3_state_t* state = XXH3_createState(); // opaque in this xxhash build
    XXH3_64bits_reset(state);
    alignas(64) static thread_local u8 chunk[64 * 1024];
    for (u64 done = 0; done < size;) {
        const u64 n = std::min<u64>(sizeof(chunk), size - done);
        if (!runtime_memory_read_backing(addr + done, chunk, n)) {
            return XXH3_64bits(std::bit_cast<const u8*>(addr), size);
        }
        XXH3_64bits_update(state, chunk, n);
        done += n;
    }
    return XXH3_64bits_digest(state);
}
} // namespace

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        image.hash = HashGuestMemory(image.info.guest_address, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    std::scoped_lock lock{mutex};
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);
    ForEachImageInRegion(pages_start, pages_end - pages_start, [&](ImageId image_id, Image& image) {
        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    });
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    std::scoped_lock lock{mutex};
    ForEachImageInRegion(address, max_size, [&](ImageId image_id, Image& image) {
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address) {
            return;
        }
        // Ensure image is reuploaded when accessed again.
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    std::scoped_lock lk{mutex};

    ImageIds deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

namespace {
// DC_FRAME_STATS - images recreated because one address is used as a depth and as a color
// image, by address, binding and shape; printed every 5 s with the time they took.
struct DepthRecreate {
    u64 count = 0, ns = 0;
    u32 binding = 0, width = 0, height = 0, bits = 0;
    bool from_depth = false;
    vk::Format format{};
};
std::unordered_map<VAddr, DepthRecreate> depth_recreates;
u64 depth_recreate_ns = 0, depth_recreate_count = 0;
std::chrono::steady_clock::time_point depth_recreate_window = std::chrono::steady_clock::now();

void PrintDepthRecreates() {
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - depth_recreate_window).count();
    if (seconds < 5.0) {
        return;
    }
    std::vector<std::pair<VAddr, DepthRecreate>> top(depth_recreates.begin(), depth_recreates.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
    static constexpr const char* bindings[] = {"texture", "storage", "color target", "depth target",
                                               "video out"};
    std::printf("Depth overlap recreates: %.0f/s, %.1f ms/s, %zu addresses\n",
                depth_recreate_count / seconds, depth_recreate_ns / 1e6 / seconds, top.size());
    for (size_t i = 0; i < top.size() && i < 8; ++i) {
        const auto& [address, r] = top[i];
        std::printf("  %#llx: %.1f/s, %.0f us each, %s to %s for %s, %ux%u %u bits %s\n",
                    static_cast<unsigned long long>(address), r.count / seconds,
                    r.count ? r.ns / 1e3 / r.count : 0.0, r.from_depth ? "depth" : "color",
                    r.from_depth ? "color" : "depth", bindings[std::min<u32>(r.binding, 4)],
                    r.width, r.height, r.bits, vk::to_string(r.format).c_str());
    }
    depth_recreates.clear();
    depth_recreate_ns = depth_recreate_count = 0;
    depth_recreate_window = now;
}
} // namespace

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        const auto stats_start = DcStats::enabled ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        const bool from_depth = cache_image.info.props.is_depth;
        const VAddr stats_address = cache_image.info.guest_address;
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        if constexpr (DC_DIAGNOSTICS) DcStats::image_creates[0].fetch_add(1, std::memory_order_relaxed);
        if (new_info.size.width == 768 && new_info.size.height == 512) {
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_created[0].fetch_add(1, std::memory_order_relaxed);
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_created_stale.fetch_add(DcStats::MirrorStale(new_info.guest_address), std::memory_order_relaxed);
        }
        ImageId new_image_id;
        // DriveClub switches a few images between the two forms twice per frame (a depth
        // target that a pass renders as color or uses as storage). Creating and freeing an image
        // each time, with its registration and page tracking, was ~8% of the GPU thread. The same
        // memory keeps its registered image; the Vulkan image of the other form is kept aside.
        if (!DcToggle::Disabled(DcToggle::DepthFormSwap) && !cache_image.scene_proxy &&
            new_info.guest_address == cache_image.info.guest_address &&
            new_info.guest_size == cache_image.info.guest_size) {
            SwapDepthForm(cache_image_id, new_info);
            new_image_id = cache_image_id;
        } else {
            new_image_id = slot_images.insert(instance, runtime, slot_image_views, new_info);
            RegisterImage(new_image_id);

            // Inherit image usage (the insert may have moved the storage: take both images again)
            auto& new_image = slot_images[new_image_id];
            auto& old_image = slot_images[cache_image_id];
            new_image.usage = old_image.usage;
            if (runtime.CopyColorAndDepth(&old_image, &new_image)) {
                // When creating a depth buffer through overlap resolution don't clear it on first use.
                new_image.flags &= ~ImageFlagBits::Dirty;
                new_image.info.meta_info.htile_clear_mask = 0;
            }

            // Free the cache image.
            FreeImage(cache_image_id);
        }
        if (DcStats::enabled) {
            const u64 ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - stats_start)
                               .count();
            auto& r = depth_recreates[stats_address];
            r.count++;
            r.ns += ns;
            r.binding = static_cast<u32>(binding);
            r.from_depth = from_depth;
            r.width = new_info.size.width;
            r.height = new_info.size.height;
            r.bits = new_info.num_bits;
            r.format = new_info.pixel_format;
            depth_recreate_ns += ns;
            ++depth_recreate_count;
            PrintDepthRecreates();
        }
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

namespace {
/// The twin can stand in for an image made from `info`: the same Vulkan image shape.
bool SameDepthForm(const ImageInfo& a, const ImageInfo& b) {
    return a.guest_address == b.guest_address && a.guest_size == b.guest_size &&
           a.pixel_format == b.pixel_format && a.type == b.type && a.size == b.size &&
           a.resources == b.resources && a.num_samples == b.num_samples &&
           a.num_bits == b.num_bits && a.pitch == b.pitch && a.tile_mode == b.tile_mode &&
           a.props.is_depth == b.props.is_depth && a.props.has_stencil == b.props.has_stencil &&
           a.props.is_tiled == b.props.is_tiled && a.props.is_block == b.props.is_block;
}
} // namespace

void TextureCache::SwapDepthForm(ImageId image_id, const ImageInfo& new_info) {
    ImageId twin_id{};
    if (const auto it = depth_twins.find(image_id.index); it != depth_twins.end()) {
        twin_id = it->second;
        if (!SameDepthForm(slot_images[twin_id].info, new_info)) {
            DeleteImage(twin_id);
            depth_twins.erase(it);
            twin_id = {};
        }
    }
    if (!twin_id) {
        twin_id = slot_images.insert(instance, runtime, slot_image_views, new_info);
    }
    // The insert may have moved the storage: take both images after it.
    Image& image = slot_images[image_id];
    Image& twin = slot_images[twin_id];
    // The Vulkan shape matches (SameDepthForm); the guest description (tiling, bank swizzle, mip layout,
    // metadata) is the new one in full: a reused twin kept the old guest fields.
    twin.info = new_info;
    // When creating a depth buffer through overlap resolution don't clear it on first use.
    twin.info.meta_info.htile_clear_mask = 0;
    runtime.CopyColorAndDepth(&image, &twin);

    // The metadata of the form that goes away is dropped, as when its image was freed.
    const auto& meta_info = image.info.meta_info;
    DcCmaskMetadata::EraseOwned(metadata_mutex, surface_metas, meta_info.cmask_addr,
                                meta_info.fmask_addr, meta_info.htile_addr, MetaType::CMask,
                                MetaType::FMask, MetaType::HTile, MetaType::CpuRevokedCMask);

    // Everything that belongs to the Vulkan image changes hands; the registration, page tracking,
    // usage, LRU entry and the CPU/GPU state of the memory stay with the registered image.
    std::swap(image.info, twin.info);
    std::swap(image.aspect_mask, twin.aspect_mask);
    std::swap(image.supported_samples, twin.supported_samples);
    std::swap(image.usage_flags, twin.usage_flags);
    std::swap(image.format_features, twin.format_features);
    std::swap(image.backing_images, twin.backing_images);
    std::swap(image.backing, twin.backing);
    std::swap(image.image_uid, twin.image_uid);
    std::swap(image.mip_hashes, twin.mip_hashes);
    std::swap(image.hash, twin.hash);
    image.binding = {};
    twin.binding = {};
    // The kept form holds no metadata (dropped above), so deleting it later drops nothing in use.
    twin.info.meta_info = {};
    image.flags &= ~ImageFlagBits::Dirty;
    depth_twins[image_id.index] = twin_id;
    // Lookups memoized on the registry (bindings, targets, views) must not reuse the old form.
    ++registry_generation;
}

void TextureCache::FreeDepthTwin(ImageId image_id) {
    if (const auto it = depth_twins.find(image_id.index); it != depth_twins.end()) {
        const ImageId twin_id = it->second;
        depth_twins.erase(it);
        DeleteImage(twin_id);
    }
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NumFramesBeforeRemoval;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool guest_size_only =
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || guest_size_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            !cache_image.info.resources.Contains(image_info.resources)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Reported for the first few only: this is not fatal any more, and a game that keeps
        // reusing one address for two shapes would fill the log with it.
        static std::atomic<u32> reported{};
        const bool tell = reported.fetch_add(1) < 3;
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        if (tell) {
            LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);
        }
        // The address holds a shape none of the cases above can turn into the requested one. As in
        // the other reuse cases, drop the old image when it is old enough and let the caller make a
        // new one: this ended the port before, which is what the crash reports were.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // If we don't have an allocated image, we create one here
                // Otherwise it's later created from guest memory and the GPU data is lost
                // And reads/writes go to different images.
                if (!merged_image_id) {
                    merged_image_id =
                        slot_images.insert(instance, runtime, slot_image_views, image_info);
                    RegisterImage(merged_image_id);
                    RefreshImage(slot_images[merged_image_id]);
                    TrackImage(merged_image_id);
                }
                auto& merged_image = slot_images[merged_image_id];
                runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                FreeImage(cache_image_id);
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info_ref, ImageId image_id) {
    // `info_ref` may live inside a slot image: inserting can move the storage, so work on a copy.
    const ImageInfo info = info_ref;
    if constexpr (DC_DIAGNOSTICS) DcStats::image_creates[1].fetch_add(1, std::memory_order_relaxed);
    if (info.size.width == 768 && info.size.height == 512) {
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_created[1].fetch_add(1, std::memory_order_relaxed);
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_created_stale.fetch_add(DcStats::MirrorStale(info.guest_address), std::memory_order_relaxed);
    }
    const auto new_image_id = slot_images.insert(instance, runtime, slot_image_views, info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    RefreshImage(new_image);
    runtime.CopyImage(&src_image, &new_image);

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    DC_PIPE_CHECK("TextureCache::FindImage");
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    std::scoped_lock lock{mutex};

    u64 key_hash = info.guest_address ^ info.guest_size << 17 ^ u64(info.pixel_format) << 40 ^
                   u64(info.size.width) << 24 ^ info.size.height ^ u64(desc.type) << 58 ^
                   u64(exact_fmt) << 63;
    key_hash = (key_hash ^ key_hash >> 33) * 0xFF51AFD7ED558CCDull;
    key_hash = (key_hash ^ key_hash >> 33) * 0xC4CEB9FE1A85EC53ull;
    key_hash ^= key_hash >> 33;
    auto& cached = find_image_cache[key_hash % find_image_cache.size()];
    // An exact match stays valid while that image is registered with the same description;
    // resolved overlaps (views into other images) only until any image registration changes.
    const auto still_exact = [&] {
        if (cached.view_mip >= 0 || cached.view_slice >= 0 || !cached.image_id) {
            return false;
        }
        const Image& image = slot_images[cached.image_id];
        return True(image.flags & ImageFlagBits::Registered) &&
               image.info.guest_address == info.guest_address &&
               image.info.guest_size == info.guest_size && image.info.size == info.size &&
               image.info.pixel_format == info.pixel_format;
    };
    if ((cached.generation == registry_generation.load(std::memory_order_relaxed) || still_exact()) &&
        cached.address == info.guest_address &&
        cached.size == info.guest_size && cached.extent == info.size &&
        cached.format == info.pixel_format && cached.type == info.type &&
        cached.exact_fmt == exact_fmt && cached.binding == desc.type &&
        cached.levels == info.resources.levels && cached.layers == info.resources.layers &&
        !DcToggle::Disabled(DcToggle::FindImageCache)) {
        Image& image = slot_images[cached.image_id];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        if (cached.view_mip > 0) {
            desc.view_info.range.base.level = cached.view_mip;
        }
        if (cached.view_slice > 0) {
            desc.view_info.range.base.layer = cached.view_slice;
        }
        return cached.image_id;
    }

    ImageIds image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    ImageId image_id{};

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            // A copy: the overlap handling can add images, which moves the slot storage.
            const ImageInfo merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        if constexpr (DC_DIAGNOSTICS) DcStats::image_creates[2].fetch_add(1, std::memory_order_relaxed);
        if (info.size.width == 768 && info.size.height == 512) {
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_created[2].fetch_add(1, std::memory_order_relaxed);
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_created_stale.fetch_add(DcStats::MirrorStale(info.guest_address), std::memory_order_relaxed);
        }
        image_id = slot_images.insert(instance, runtime, slot_image_views, info);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    cached = FindImageCacheEntry{
        .address = info.guest_address,
        .size = info.guest_size,
        .extent = info.size,
        .format = info.pixel_format,
        .type = info.type,
        .exact_fmt = exact_fmt,
        .binding = desc.type,
        .levels = info.resources.levels,
        .layers = info.resources.layers,
        .generation = registry_generation.load(std::memory_order_relaxed),
        .image_id = image_id,
        .view_mip = view_mip,
        .view_slice = view_slice,
    };
    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    ImageIds image_ids;
    // upstream : only images that start at `address` qualify, and an image is registered on
    // every page it covers, its first one included: that page alone holds all of them. Walking every page of a
    // large texel buffer range cost tens of microseconds per bind (inFAMOUS: 23.2 -> 30.7 FPS).
    if (const auto it = page_table.find(address >> Traits::PageBits); it != nullptr) {
        for (const ImageId image_id : *it) {
            Image& image = slot_images[image_id];
            if (image.info.guest_address != address) {
                continue;
            }
            if (ensure_valid && !image.SafeToDownload()) {
                continue;
            }
            image_ids.push_back(image_id);
        }
    }
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    if (refresh) {
        UpdateImage(image_id);
    }
    if (memo && !DcToggle::Disabled(DcToggle::TextureViewMemo)) {
        if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id) {
            return slot_image_views[memo->view_id];
        }
        ImageView& view = image.FindView(desc.view_info);
        const auto& ids = image.backing->image_view_ids;
        const u32 last = image.backing->last_view;
        memo->image_id = image_id;
        memo->backing = image.backing;
        memo->view_id = last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last]
                                                                                    : ids.back();
        return view;
    }
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    static const bool replace_kind = [] {
        const char* v = std::getenv("DC_META_REPLACE_KIND");
        return !(v && v[0] == '0');
    }();
    if (desc.info.meta_info.cmask_addr) {
        // A colour target's CMASK can reuse an address previously registered as HTILE or FMASK
        // (e.g. the 768x512 reflection/mirror HDR target on track switch in VR). Without replacing
        // the kind, IsColorMetaCleared rejects the stale HTILE entry and the target stops clearing.
        const auto old_kind = DcCmaskMetadata::Register(
            metadata_mutex, surface_metas, desc.info.meta_info.cmask_addr,
            MetaDataInfo{.type = MetaType::CMask}, MetaType::CMask, MetaType::CpuRevokedCMask,
            replace_kind);
        if (old_kind) {
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 4) {
                std::printf("GPU: the CMASK of a %ux%u colour target at %#llx replaces metadata of kind %d there "
                            "(DC_META_REPLACE_KIND=0 turns this off)\n",
                            image.info.size.width, image.info.size.height,
                            static_cast<unsigned long long>(desc.info.meta_info.cmask_addr), int(*old_kind));
            }
        }
        image.info.meta_info.cmask_addr = desc.info.meta_info.cmask_addr;
    }

    if (desc.info.meta_info.fmask_addr) {
        DcCmaskMetadata::Register(metadata_mutex, surface_metas, desc.info.meta_info.fmask_addr,
                                 MetaDataInfo{.type = MetaType::FMask}, MetaType::CMask,
                                 MetaType::CpuRevokedCMask, replace_kind);
        image.info.meta_info.fmask_addr = desc.info.meta_info.fmask_addr;
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        // a depth target's HTILE takes the address over from metadata of another kind (cmask_metadata.h).
        // DC_META_REPLACE_KIND=0: the address keeps its first kind, as before.
        static const bool replace_kind = [] {
            const char* v = std::getenv("DC_META_REPLACE_KIND");
            return !(v && v[0] == '0');
        }();
        const auto old_kind = DcCmaskMetadata::Register(
            metadata_mutex, surface_metas, desc.info.meta_info.htile_addr,
            MetaDataInfo{.type = MetaType::HTile, .clear_mask = image.info.meta_info.htile_clear_mask},
            MetaType::CMask, MetaType::CpuRevokedCMask, replace_kind);
        if (old_kind) {
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 4) {
                std::printf("GPU: the HTILE of a %ux%u depth target at %#llx replaces metadata of kind %d there "
                            "(DC_META_REPLACE_KIND=0 turns this off)\n",
                            image.info.size.width, image.info.size.height,
                            static_cast<unsigned long long>(desc.info.meta_info.htile_addr), int(*old_kind));
            }
        }
        image.info.meta_info.htile_addr = desc.info.meta_info.htile_addr;
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        ImageId stencil_id{};
        ForEachImageInRegion(desc.info.stencil_addr, desc.info.stencil_size,
                             [&](ImageId image_id, Image& image) {
                                 if (image.info.guest_address == desc.info.stencil_addr) {
                                     stencil_id = image_id;
                                 }
                             });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            if constexpr (DC_DIAGNOSTICS) DcStats::image_creates[3].fetch_add(1, std::memory_order_relaxed);
            stencil_id = slot_images.insert(instance, runtime, slot_image_views, info);
            RegisterImage(stencil_id);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, image.image_uid);
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::RefreshImage(Image& image) {
    DcStats::CheckCeConflict(image.info.guest_address, image.info.guest_size, "an image upload");
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    // The mirror scene's pictures live in memory the game reuses for other things. While its draws are
    // skipped the picture on the GPU is the only valid one: a refresh from guest memory would replace it
    // with whatever the game left there (cars sampling it flicker).
    if (DcStats::mirror_skipping.load(std::memory_order_relaxed) &&
        True(image.flags & ImageFlagBits::GpuModified) && image.info.size.width == 768 &&
        image.info.size.height == 512 && DcStats::IsMirrorTarget(image.info.guest_address)) {
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_refresh_blocked.fetch_add(1, std::memory_order_relaxed);
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }
    DcStats::Timer timer{DcStats::t_refresh};

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    // button prompts that follow the input device (prompts.cpp)
    DcPrompts::OnUpload(image.info.guest_address, image.info.mips_layout[0].size, image.info.size.width,
                        image.info.size.height, image.info.resources.levels, image.info.num_bits);

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);

    if constexpr (DC_DIAGNOSTICS) DcStats::image_upload_bytes.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    boost::container::small_vector<vk::BufferImageCopy, 14> image_copies;
    const u32 vk_width = image.backing->image.image_ci.extent.width;
    const u32 vk_height = image.backing->image.image_ci.extent.height;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];

        // Protect GPU modified resources from accidental CPU reuploads.
        if (is_gpu_modified && !is_gpu_dirty) {
            const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
            const u64 hash = XXH3_64bits(addr + mip_offset, mip_size);
            if (image.mip_hashes[m] == hash) {
                continue;
            }
            image.mip_hashes[m] = hash;
        }

        // The host image can be smaller than the guest's (clamped by device limits).
        const u32 extent_width = std::min({mip_pitch ? mip_pitch : width, width, vk_width >> m ? vk_width >> m : 1u});
        const u32 extent_height = std::min({mip_height ? mip_height : height, height, vk_height >> m ? vk_height >> m : 1u});
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, float extra_lod_bias, bool isotropic) {
    // Fast per-thread direct-mapped memo: avoids mutex, XXH3, hash map lookup, and LRU churn
    // on the 99.9% repeat sampler binds within each GC tick.
    u64 s0 = 0, s1 = 0;
    static_assert(sizeof(sampler) == 16);
    std::memcpy(&s0, &sampler, 8);
    std::memcpy(&s1, reinterpret_cast<const u8*>(&sampler) + 8, 8);
    const u32 lod_bits = std::bit_cast<u32>(extra_lod_bias);
    const u32 flags = u32(is_depth) | (u32(isotropic) << 1);
    const u64 gen = sampler_generation.load(std::memory_order_acquire);
    const u64 tick = gc_tick;
    const u64 mix = (s0 ^ (s1 * 0x9E3779B97F4A7C15ull) ^ (u64(lod_bits) << 32) ^
                     (u64(flags) << 17)) *
                    0xFF51AFD7ED558CCDull;
    struct SamplerMemo {
        const TextureCache* owner = nullptr;
        u64 generation = 0;
        u64 tick = ~0ULL;
        u64 s0 = 0, s1 = 0;
        u32 lod_bits = 0, flags = 0;
        vk::Sampler handle{};
    };
    static thread_local std::array<SamplerMemo, 128> sampler_memo{};
    auto& memo = sampler_memo[(mix ^ (mix >> 32)) & (sampler_memo.size() - 1)];
    if (memo.owner == this && memo.generation == gen && memo.tick == tick && memo.s0 == s0 &&
        memo.s1 == s1 && memo.lod_bits == lod_bits && memo.flags == flags) {
        return memo.handle;
    }

    // Compare and plain uses of one S# need separate samplers; so do extra LOD biases and isotropic ones.
    const u64 hash = HashCombine(HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                             u64(lod_bits)),
                                 u64(isotropic));

    vk::Sampler handle{};
    {
        std::scoped_lock lock{samplers_mutex};
        const auto [it, new_sampler] = samplers.try_emplace(hash, instance, sampler, border_color_base,
                                                            is_depth, extra_lod_bias, isotropic);
        if (new_sampler) {
            auto& created = samplers.at(hash);
            created.lru_id = sampler_lru_cache.Insert(hash, tick);
            created.lru_touched_tick = tick;
            handle = created.Handle();
        } else {
            if (it->second.lru_touched_tick != tick) {
                it->second.lru_touched_tick = tick;
                sampler_lru_cache.Touch(it->second.lru_id, tick);
            }
            handle = it->second.Handle();
        }
    }
    memo = {this, gen, tick, s0, s1, lod_bits, flags, handle};
    return handle;
}

void TextureCache::RegisterImage(ImageId image_id) {
    if constexpr (DC_DIAGNOSTICS) DcStats::images_registered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    ++registry_generation;
    ++membership_generation;
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    image_bytes += Common::AlignUp(image.info.guest_size, 1024);
    {
        // For the pressure report: what is being created, to tell a pile-up from images made again and again.
        static std::mutex created_mutex;
        std::scoped_lock lock{created_mutex};
        auto& slot = dc_created[{image.info.size.width, image.info.size.height, int(image.info.pixel_format)}];
        ++slot.first;
        slot.second += image.info.guest_size;
    }
    image.lru_id = lru_cache.Insert(image_id, gc_tick);
    image.lru_touched_tick = gc_tick;
    ForEachPage(image.info.guest_address, image.info.guest_size,
                [this, image_id](u64 page) { page_table[page].push_back(image_id); });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    ++registry_generation;
    ++membership_generation;
    lru_cache.Free(image.lru_id);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    image_bytes -= Common::AlignUp(image.info.guest_size, 1024);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        if (page_it == nullptr) {
            UNREACHABLE_MSG("Unregistering unregistered page=0x{:x}", page << PageShift);
            return;
        }
        auto& image_ids = *page_it;
        const auto vector_it = std::ranges::find(image_ids, image_id);
        if (vector_it == image_ids.end()) {
            ASSERT_MSG(false, "Unregistering unregistered image in page=0x{:x}", page << PageShift);
            return;
        }
        image_ids.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    if constexpr (DC_DIAGNOSTICS) DcStats::image_tracking[0].fetch_add(1, std::memory_order_relaxed);
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    if (!image.IsTracked()) {
        // Re-track the whole image
        image.track_addr = image_begin;
        image.track_addr_end = image_end;
        tracker.UpdatePageWatchers<1>(image_begin, image.info.guest_size);
    } else {
        if (image_begin < image.track_addr) {
            TrackImageHead(image_id);
        }
        if (image.track_addr_end < image_end) {
            TrackImageTail(image_id);
        }
    }
}

void TextureCache::TrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    if (image_begin == image.track_addr) {
        return;
    }
    ASSERT(image.track_addr != 0 && image_begin < image.track_addr);
    const auto size = image.track_addr - image_begin;
    image.track_addr = image_begin;
    tracker.UpdatePageWatchers<1>(image_begin, size);
}

void TextureCache::TrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_end == image.track_addr_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0 && image.track_addr_end < image_end);
    const auto addr = image.track_addr_end;
    const auto size = image_end - image.track_addr_end;
    image.track_addr_end = image_end;
    tracker.UpdatePageWatchers<1>(addr, size);
}

void TextureCache::UntrackImage(ImageId image_id) {
    if constexpr (DC_DIAGNOSTICS) DcStats::image_tracking[1].fetch_add(1, std::memory_order_relaxed);
    auto& image = slot_images[image_id];
    if (!image.IsTracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    image.track_addr = 0;
    image.track_addr_end = 0;
    if (size != 0) {
        tracker.UpdatePageWatchers<false>(addr, size);
    }
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (!image.IsTracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(image_begin, size);
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (!image.IsTracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(addr, size);
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
        // on integrated GPUs (Steam Deck) the usage covers system-memory heaps holding
        // much more than images (buffers backing guest memory), and the startup budget left
        // ~1 GB after its 8 GB system reserve: usage stayed above the critical mark, so the
        // collector evicted images used two or three frames ago on every submission and wrote
        // GPU-written ones back. Compare with the driver's current budget instead.
        // DC_GC_BUDGET_MB=N: this rule with a fixed budget on any GPU (tests on a desktop).
        static const u64 forced_budget = [] {
            const char* env = std::getenv("DC_GC_BUDGET_MB");
            return env ? std::strtoull(env, nullptr, 10) << 20 : 0;
        }();
        // on discrete GPUs too (DC_GC_DRIVER_BUDGET=0 reverts to the startup rule). With the startup
        // rule an 8 GB card got a 2.5 GB pressure mark, compared with all device memory in use (buffers,
        // swapchain, ...: ~3.6 GB in a race), so every submission evicted textures that were then created and
        // uploaded again (~67 evictions per 5 s). Measured, 3 pairs: day 1% low 39.3 -> 43.9, 0.1% 32.8 ->
        // 38.3, night 1% 46.9 -> 50.0 FPS (DC_GC_BUDGET_MB=7000 vs default).
        static const bool driver_budget = [] {
            const char* env = std::getenv("DC_GC_DRIVER_BUDGET");
            return !(env && env[0] == '0');
        }();
        if (instance.IsIntegrated() || driver_budget || forced_budget) {
            const u64 budget = forced_budget ? forced_budget : instance.GetDeviceMemoryBudgetNow();
            if (budget != 0) {
                trigger_gc_memory = budget / 10 * 7;
                pressure_gc_memory = budget / 100 * 85;
                critical_gc_memory = budget / 100 * 95;
            }
        }
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    std::scoped_lock lock{mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    // A mark counts only where evicting textures can bring the usage under it. On 8 GB cards the
    // other memory alone can sit over the mark; evicting then only re-uploads textures every frame.
    const auto relievable = [&](u64 mark) {
        return total_used_memory - std::min(total_used_memory, mark) < image_bytes / 2;
    };
    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory && relievable(pressure_gc_memory);
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory &&
                    relievable(critical_gc_memory);
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    // an image that cannot be freed now (GPU-written tiled, or one that needs a download
    // while there is no pressure) used to use up a deletion and stay at the front of the queue.
    // When the oldest images were all of that kind every pass freed nothing and texture memory
    // only grew (12.5 GB on a 9.3 GB budget in our logs). Such an image now moves to the back of
    // the queue for free, and a pass looks at no more than 256 images. DC_GC_SKIP_FIX=0 reverts.
    static const bool skip_fix = [] {
        const char* env = std::getenv("DC_GC_SKIP_FIX");
        return !(env && env[0] == '0');
    }();
    u32 visits = 0;
    const auto clean_up = [&](ImageId image_id) {
        if (num_deletions == 0) {
            return true;
        }
        auto& image = slot_images[image_id];
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        // This is a workaround for now. We can't handle non-linear image downloads.
        const bool cannot_free = (tiled && download) || (download && !pressured);
        if (skip_fix) {
            if (++visits > 256) {
                return true;
            }
            if (cannot_free) {
                lru_cache.Touch(image.lru_id, gc_tick);
                ++gc_skipped;
                return false;
            }
            --num_deletions;
        } else {
            --num_deletions;
            if (cannot_free) {
                return false;
            }
        }
        if (download) {
            // synchronously, while the image still protects its pages. A deferred
            // write-back landed after FreeImage had unprotected them, over whatever the game
            // had meanwhile stored there (e.g. its heap after unloading an area).
            DownloadImageMemory(image_id, true);
            ++gc_downloads;
        }
        ++gc_evictions;
        if constexpr (DC_DIAGNOSTICS) DcTrace::evictions.fetch_add(1, std::memory_order_relaxed);
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        visits = 0;
        lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
    // evictions under memory pressure, at most every 5 s (DC_FRAME_STATS or not).
    if (pressured || gc_downloads != 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            std::printf("Texture cache: memory pressure, %llu of %llu MiB (critical %llu): "
                        "%llu images evicted, %llu written back, %llu could not be freed since "
                        "the last report\n",
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)(critical_gc_memory >> 20),
                        (unsigned long long)gc_evictions, (unsigned long long)gc_downloads,
                        (unsigned long long)gc_skipped);
            {
                // What the cache holds: the biggest groups of images by size, format and kind, to see what piles up.
                struct Group { u64 bytes = 0, count = 0; u32 w = 0, h = 0; int format = 0; bool tiled = false, download = false; };
                std::map<std::tuple<u32, u32, int, bool, bool>, Group> groups;
                for (auto& image : slot_images) {
                    const bool tiled = image.info.IsTiled(), download = image.SafeToDownload();
                    auto& g = groups[{image.info.size.width, image.info.size.height, int(image.info.pixel_format), tiled, download}];
                    g.bytes += image.info.guest_size;
                    ++g.count;
                    g.w = image.info.size.width;
                    g.h = image.info.size.height;
                    g.format = int(image.info.pixel_format);
                    g.tiled = tiled;
                    g.download = download;
                }
                std::vector<Group> sorted;
                for (const auto& entry : groups) {
                    sorted.push_back(entry.second);
                }
                std::sort(sorted.begin(), sorted.end(), [](const Group& a, const Group& b) { return a.bytes > b.bytes; });
                for (size_t i = 0; i < sorted.size() && i < 4; ++i) {
                    std::printf("Texture cache: group %zu: %llu images %ux%u format %d%s%s, %llu MiB\n", i + 1,
                                (unsigned long long)sorted[i].count, sorted[i].w, sorted[i].h, sorted[i].format,
                                sorted[i].tiled ? " tiled" : "", sorted[i].download ? " GPU-written" : "",
                                (unsigned long long)(sorted[i].bytes >> 20));
                }
            }
            {
                std::vector<std::pair<std::tuple<u32, u32, int>, std::pair<u64, u64>>> made(dc_created.begin(), dc_created.end());
                u64 made_count = 0;
                for (const auto& m : made) {
                    made_count += m.second.first;
                }
                std::sort(made.begin(), made.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
                std::printf("Texture cache: %llu images made since the last report\n", (unsigned long long)made_count);
                for (size_t i = 0; i < made.size() && i < 3; ++i) {
                    std::printf("Texture cache: made %llu of %ux%u format %d, %llu MiB\n", (unsigned long long)made[i].second.first,
                                std::get<0>(made[i].first), std::get<1>(made[i].first), std::get<2>(made[i].first),
                                (unsigned long long)(made[i].second.second >> 20));
                }
                dc_created.clear();
            }
            gc_report_time = now;
            gc_evictions = gc_downloads = gc_skipped = 0;
        }
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    std::scoped_lock lock{samplers_mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](u64 hash) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        auto it = samplers.find(hash);
        const size_t lru_id = it->second.lru_id;
        // Recently submitted work may still use the sampler: destroy it once the GPU is past it.
        scheduler.DeferOperation([retired = std::move(it.value())] { (void)retired; });
        samplers.erase(it);
        sampler_lru_cache.Free(lru_id);
        sampler_generation.fetch_add(1, std::memory_order_release);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::RunGarbageCollector() {
    SCOPE_EXIT {
        ++gc_tick;
    };

    GarbageCollectImages();
    GarbageCollectSamplers();
}

void TextureCache::TouchImage(const Image& image) {
    if (image.lru_touched_tick <= gc_tick && (gc_tick - image.lru_touched_tick) < 8) {
        return;
    }
    image.lru_touched_tick = gc_tick;
    lru_cache.Touch(image.lru_id, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id) {
    DcStats::NoteImageFree(reinterpret_cast<std::uint64_t>(__builtin_return_address(0)));
    {
        const auto& freed = slot_images[image_id].info;
        if (freed.size.width == 768 && freed.size.height == 512) {
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_freed.fetch_add(1, std::memory_order_relaxed);
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_img_freed_stale.fetch_add(DcStats::MirrorStale(freed.guest_address), std::memory_order_relaxed);
        }
    }
    Image& image = slot_images[image_id];
    ASSERT_MSG(!image.IsTracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    DcCmaskMetadata::EraseOwned(metadata_mutex, surface_metas, meta_info.cmask_addr,
                                meta_info.fmask_addr, meta_info.htile_addr, MetaType::CMask,
                                MetaType::FMask, MetaType::HTile, MetaType::CpuRevokedCMask);

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.erase(image_view_id);
            }
        }
        slot_images.erase(image_id);
    });
}

std::optional<TextureCache::MetaType> TextureCache::IsMeta(VAddr address) const {
    return DcCmaskMetadata::Query(metadata_mutex, surface_metas, address, MetaType::CpuRevokedCMask);
}

bool TextureCache::IsMetaCleared(VAddr address, u32 slice) const {
    return DcCmaskMetadata::Cleared(metadata_mutex, surface_metas, address, slice,
                                   MetaType::CpuRevokedCMask);
}

bool TextureCache::ClearMeta(VAddr address) {
    return DcCmaskMetadata::Clear(metadata_mutex, surface_metas, address, MetaType::CpuRevokedCMask);
}

// a colour target's own queries: an entry of another kind at its CMASK address (a depth target's HTILE that
// took the address over, FindDepthTarget) is not its metadata: not cleared, and left as it is.
bool TextureCache::IsColorMetaCleared(VAddr address, u32 slice) const {
    std::scoped_lock lock{metadata_mutex};
    const auto it = surface_metas.find(address);
    return it != surface_metas.end() && it->second.type == MetaType::CMask && (it->second.clear_mask & (1u << slice));
}

void TextureCache::TouchColorMeta(VAddr address, u32 slice) {
    std::scoped_lock lock{metadata_mutex};
    const auto it = surface_metas.find(address);
    if (it != surface_metas.end() && it->second.type == MetaType::CMask) {
        it.value().clear_mask &= ~(1u << slice);
    }
}

bool TextureCache::TouchMeta(VAddr address, u32 slice, bool is_clear) {
    return DcCmaskMetadata::Touch(metadata_mutex, surface_metas, address, slice, is_clear,
                                 MetaType::CpuRevokedCMask);
}

void TextureCache::RevokeCmaskForCpuUpload(VAddr address, u64 size) {
    static_assert(sizeof(MetaType) == 4 && alignof(MetaType) == 4);
    static_assert(sizeof(MetaDataInfo) == 8 && alignof(MetaDataInfo) == 4);
    DcCmaskMetadata::Revoke(metadata_mutex, surface_metas, address, size, MetaType::CMask,
                            MetaType::CpuRevokedCMask, registry_generation, MetaType::HTile);
}

} // namespace VideoCore
