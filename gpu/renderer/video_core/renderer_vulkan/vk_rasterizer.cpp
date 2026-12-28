#include "../../../shim/diagnostics.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include "common/bytes_equal.h"
#include "cpu.h"
#include <cstring>
#include <cstdlib>
#include <optional>
#include <set>
#include <chrono>
#include <mutex>
#include <unordered_set>
#include <xxhash.h>
#include "video_core/renderer_vulkan/ui_composition.h"
#include "settings.h"
#include "frame_info.h"
#include "motion_blur.h"
extern "C" int runtime_motion_blur_clock(float*, uint64_t*);
#include "toggles.h"
#include "vr.h"
#include "frametrace.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "recent.h"
#include "video_core/renderer_vulkan/vk_drive_motion.h"
#include "video_core/renderer_vulkan/vk_cube_lod_check.h"
#include "video_core/texture_cache/sampler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vehicle_motion_policy.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include <vulkan/vulkan_format_traits.hpp>
#include "video_core/renderer_vulkan/vk_pass_stats.h"
#include "video_core/renderer_vulkan/vr/vr_multiview.h" // VR multiview
#include "video_core/renderer_vulkan/vr/vr_foveation.h" // VR foveated rendering
#include <filesystem>
#include <map>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan_format_traits.hpp>
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "helper_threads.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {
DriveMotion* g_drive_motion = nullptr;
bool g_taa_noted = false; ///< BindBuffers noted the anti-aliasing camera last time (its threads, one at a time)
// The game's anti-aliasing pass carries its camera matrices: frame generation takes its motion
// vectors from them.
void NoteTaaBuffer(u64 hash, u32 slot, const void* data, u32 size) {
    // The anti-aliasing pass has several variants (by resolution): recognise its two constant
    // buffers by size and content. Slot 0: a 4x4 affine move, then matrices. Slot 1: the
    // projection at dword 48 (reversed Z, infinite far plane).
    if (!g_drive_motion || slot > 1 || !data) {
        return;
    }
    std::array<float, 128> f{};
    if (slot == 0 && size == 416) {
        std::memcpy(f.data(), data, 104 * sizeof(float));
        if (f[3] != 0.0f || f[7] != 0.0f || f[11] != 0.0f || f[15] != 1.0f) {
            return;
        }
    } else if (slot == 1 && size == 512) {
        std::memcpy(f.data(), data, 128 * sizeof(float));
        if (!(f[48] > 0.1f && f[48 + 5] > 0.1f && f[48 + 11] == -1.0f && f[48 + 14] > 0.0f &&
              f[48 + 14] < 1.0f)) {
            return;
        }
    } else {
        return;
    }
    if (slot == 1) {
        DcVr::NoteProjection(f[48], f[48 + 5], f[48 + 10], f[48 + 14]); // VR: tells the driver's head camera apart
    }
    if (slot == 1 && DcVr::JitterLog()) {
        // every 3 s: the projections of each shape (x and y scale) and the off-centre terms they came with (row
        // vectors: [56] and [57] shift the picture; a TAA jitter gives many values a fraction of a pixel apart)
        struct Shape {
            float x = 0, y = 0;
            int calls = 0;
            std::vector<std::pair<float, float>> shifts;
        };
        static std::vector<Shape> shapes;
        static auto since = std::chrono::steady_clock::now();
        Shape* shape = nullptr;
        for (auto& sh : shapes) {
            if (std::fabs(sh.x - f[48]) < 1e-4f && std::fabs(sh.y - f[53]) < 1e-4f) shape = &sh;
        }
        if (!shape && shapes.size() < 16) {
            shapes.push_back({f[48], f[53]});
            shape = &shapes.back();
        }
        if (shape) {
            ++shape->calls;
            const std::pair<float, float> shift{f[56], f[57]};
            if (shape->shifts.size() < 64 &&
                std::find(shape->shifts.begin(), shape->shifts.end(), shift) == shape->shifts.end()) {
                shape->shifts.push_back(shift);
            }
        }
        if (std::chrono::steady_clock::now() - since > std::chrono::seconds(3)) {
            since = std::chrono::steady_clock::now();
            for (const auto& sh : shapes) {
                float lx = 1e9f, hx = -1e9f, ly = 1e9f, hy = -1e9f;
                for (const auto& [a, b] : sh.shifts) lx = std::min(lx, a), hx = std::max(hx, a), ly = std::min(ly, b), hy = std::max(hy, b);
                std::printf("VR jitter: projection %.4f x %.4f (%.0f deg high), %d calls, %zu shifts: x %.6f..%.6f, y "
                            "%.6f..%.6f\n",
                            sh.x, sh.y, 2.0 * std::atan(1.0 / sh.y) * 57.2958, sh.calls, sh.shifts.size(), lx, hx, ly, hy);
            }
            std::fflush(stdout);
            shapes.clear();
        }
    }
    g_drive_motion->OnTaaConstants(slot, f.data(), size / 4);
}
// Validate the motion-blur pass independently of resolution / shader permutation.
// It consumes camera constants, post-process constants, and 64 object motion matrices.
bool MotionBlurConstants(const Shader::Info& stage, u32 index, u64 size) {
    if ((DcSettings::Get().motion_blur_reference.load() == 0 && !DcVr::Active()) ||
        stage.sw_stage != Shader::SwStage::Fragment || index != 1 ||
        size != DriveMotionBlur::Bytes || stage.buffers.size() < 3) return false;
    return !stage.buffers[0].IsSpecial() && !stage.buffers[2].IsSpecial() &&
           stage.buffers[0].GetSharp(stage).GetSize() == 512 &&
           stage.buffers[2].GetSharp(stage).GetSize() == 12288;
}
bool CorrectMotionBlur(const Shader::Info& stage, void* data, u64 size) {
    if (DcVr::Active()) {
        // VR: no camera motion blur (DriveMotionBlur::Zero)
        const bool zeroed = DriveMotionBlur::Zero(data, size);
        static std::atomic<bool> told{};
        if (zeroed && !told.exchange(true)) {
            std::printf("MotionBlur: off in VR (shader=%08x)\n", u32(stage.pgm_hash));
        }
        return zeroed;
    }
    const int reference = DcSettings::Get().motion_blur_reference.load();
    float raw_dt=0; uint64_t stamp=0;
    runtime_motion_blur_clock(&raw_dt,&stamp);
    static thread_local DriveMotionBlur::IntervalHistory history;
    const float dt = history.Observe(stamp,raw_dt);
    if (!DriveMotionBlur::Correct(data, size, dt, reference)) return false;
    static std::atomic<int> logged_reference{};
    if (logged_reference.exchange(reference) != reference) {
        std::printf("MotionBlur: %s shader=%08x simulated_dt=%.6f coefficient=%.6f\n",
                    reference == 30 ? "Slow" : "Fast", u32(stage.pgm_hash), dt,
                    reinterpret_cast<const float*>(data)[DriveMotionBlur::ExposureWord]);
        std::fflush(stdout);
    }
    return true;
}
} // namespace


static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    // Before the rasterizer is bound: Liverpool enqueues buffers only once it sees it.
    draw_prep = std::make_unique<DrawPreparation>(pipeline_cache);
    scene_targets = std::make_unique<SceneTargets>(instance, scheduler, runtime, texture_cache);
    null_resources = std::make_unique<NullResources>(instance);
    if (DC_DIAGNOSTICS && instance.IsBufferMarkerSupported()) {
        crumb_buffer = std::make_unique<VideoCore::Buffer>(instance, 0, 256, VideoCore::MemoryType::HostUncached,
                                                          "Breadcrumbs");
        if (crumb_buffer->mapped_data.data()) {
            DcRecent::crumb = reinterpret_cast<volatile u32*>(crumb_buffer->mapped_data.data());
            *DcRecent::crumb = 0;
        }
    }
    // Object motion first: it fixes the buffer addresses the motion shader variants embed.
    object_motion = std::make_unique<ObjectMotion>(instance, scheduler);
    camera_motion = std::make_unique<CameraMotion>(instance, scheduler, texture_cache, runtime);
    camera_motion->SetObjectMotion(object_motion.get());
    upscaler = std::make_unique<TemporalUpscaler>(instance, scheduler, texture_cache, runtime,
                                                  *camera_motion, *scene_targets);
    g_drive_motion = &upscaler->GetDriveMotion();
    drive_aa = std::make_unique<DriveAA>(instance, scheduler, texture_cache, runtime,
                                         upscaler->GetDriveMotion(), *camera_motion);
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    GpuProfiler::Init(instance, scheduler);
    if (DrawPipeWanted()) {
        constant_ring = std::make_unique<ConstantRing>(instance, scheduler);
        draw_pipe = std::make_unique<DrawPipe>(&RunDrawPacket, this);
        if (DcStats::PipeCheckEnabled()) {
            static DrawPipe* checked_pipe = nullptr;
            checked_pipe = draw_pipe.get();
            DcStats::pipe_scheduler.store(&scheduler);
            DcStats::pipe_in_flight = [] { return checked_pipe && checked_pipe->InFlight(); };
        }
    }
    // this thread joins the texture binding helper before it changes image state.
    if (bind_helper.Available()) {
        runtime.SetImageAccessHook(&JoinBindHelper, this);
    }
    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        buffer_cache.ApplyQueuedStores();
        buffer_cache.RecordEarlyReadbacks();
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
}

Rasterizer::~Rasterizer() = default;

inline const AmdGpu::Regs& Rasterizer::Regs() const {
    return stage_regs ? *stage_regs : liverpool->regs;
}

inline AmdGpu::CbDbExtent Rasterizer::CbExtent(u32 index) const {
    return stage_regs ? pipe_cb_extent[index] : liverpool->last_cb_extent[index];
}

inline const AmdGpu::ComputeProgram& Rasterizer::CsRegs() const {
    return stage_cs ? *stage_cs : liverpool->GetCsRegs();
}

inline AmdGpu::CbDbExtent Rasterizer::DbExtent() const {
    return stage_regs ? pipe_db_extent : liverpool->last_db_extent;
}

namespace {
/// magic_enum::enum_contains, from a table: it scans every enumerator (per texture per draw).
bool IsKnownFormat(AmdGpu::DataFormat data_fmt, AmdGpu::NumberFormat num_fmt) {
    static const auto tables = [] {
        std::pair<std::array<bool, 256>, std::array<bool, 256>> t{};
        for (const auto value : magic_enum::enum_values<AmdGpu::DataFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.first[static_cast<u32>(value)] = true;
            }
        }
        for (const auto value : magic_enum::enum_values<AmdGpu::NumberFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.second[static_cast<u32>(value)] = true;
            }
        }
        return t;
    }();
    const u32 d = static_cast<u32>(data_fmt), n = static_cast<u32>(num_fmt);
    return d < 256 && n < 256 && tables.first[d] && tables.second[n];
}
} // namespace

bool Rasterizer::FilterDraw() {
    const auto& regs = Regs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

template <typename... Parts>
VideoCore::ImageId Rasterizer::FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                                  LastTarget& last, auto&& make_desc,
                                                  const Parts&... parts) {
    static_assert((sizeof(Parts) + ...) <= 256, "target memo key too large");
    // the key size is fixed per call site: compare inline instead of a CRT memcmp call.
    constexpr u32 KeySize = (sizeof(Parts) + ...);
    std::array<u8, 256> key{};
    u32 key_size = 0;
    const auto append = [&](const auto& part) {
        std::memcpy(key.data() + key_size, &part, sizeof(part));
        key_size += sizeof(part);
    };
    (append(parts), ...);
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !DcToggle::Disabled(DcToggle::TextureBindingMemo);
    if (memo_enabled && last.generation == generation && last.key_size == key_size &&
        Common::BytesEqual<KeySize>(last.key.data(), key.data())) {
        texture_cache.MarkFound(last.image_id);
        return last.image_id;
    }
    const auto remember = [&](VideoCore::ImageId image_id) {
        last.key = key;
        last.key_size = key_size;
        last.generation = generation;
        last.image_id = image_id;
    };
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < key_size; i += 8) {
        u64 word;
        std::memcpy(&word, key.data() + i, 8);
        hash = (hash ^ word) * 0x100000001B3ull;
        hash ^= hash >> 29;
    }
    auto& memo = target_memo[hash % target_memo.size()];
    if (memo.generation == generation && memo.key_size == key_size &&
        Common::BytesEqual<KeySize>(memo.key.data(), key.data()) && memo_enabled) {
        desc = memo.desc;
        texture_cache.MarkFound(memo.image_id);
        remember(memo.image_id);
        return memo.image_id;
    }
    make_desc();
    const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
    if (generation == texture_cache.RegistryGeneration()) {
        memo.key = key;
        memo.key_size = key_size;
        memo.generation = generation;
        memo.image_id = image_id;
        memo.desc = desc;
        remember(image_id);
    } else {
        last.generation = ~0ULL;
    }
    return image_id;
}

// VR eye dump (the = key, DcVr::EyeDump): one frame's two-layer render targets by guest address, with the vertex shaders
// that drew into them, saved when the HUD starts.
struct EyeDumpTarget {
    VideoCore::ImageId id;
    std::string writers;
};
static bool eye_dump_armed = false;
static int eye_dump_step = 0; // dump_each: the frame of the sequence being saved (0: nothing hidden)
static std::map<u64, EyeDumpTarget> eye_dump_targets;

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = CbExtent(cb);
        const u32 tag = 1;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[cb], [&] { std::construct_at(&desc, col_buf, hint); }, tag,
            col_buf, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
        if (eye_dump_armed && Vr::Multiview::Stereo(image)) {
            auto& target = eye_dump_targets[col_buf.Address()];
            target.id = image_id;
            char vs[64]; // the vertex shader and its viewport's half size, offset and the scissor's size
            const auto& vp = regs.viewports[0];
            std::snprintf(vs, sizeof(vs), " %llx[%gx%g+%g+%g s%ux%u]",
                          (unsigned long long)pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash, vp.xscale,
                          vp.yscale, vp.xoffset, vp.yoffset,
                          u32(regs.screen_scissor.bottom_right_x - regs.screen_scissor.top_left_x),
                          u32(regs.screen_scissor.bottom_right_y - regs.screen_scissor.top_left_y));
            if (target.writers.find(vs) == std::string::npos && target.writers.size() < 6000) {
                target.writers += vs;
            }
        }
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = DbExtent();
        auto& [image_id, desc] = db_desc;
        const u32 tag = 2;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[AmdGpu::NUM_COLOR_BUFFERS],
            [&] {
                std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                  htile_address, hint);
            },
            tag, regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
        if (eye_dump_armed && Vr::Multiview::Stereo(image)) { // the eye dump: depth too
            auto& target = eye_dump_targets[regs.depth_buffer.DepthAddress()];
            target.id = image_id;
            char vs[24];
            std::snprintf(vs, sizeof(vs), " %llx",
                          (unsigned long long)pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
            if (target.writers.find(vs) == std::string::npos && target.writers.size() < 6000) {
                target.writers += vs;
            }
        }
    } else {
        db_desc.first = {};
    }
    // the G-buffer pass (5+ color targets) holds the scene depth, and its constants the
    // main camera (shadow passes bind the same layout with the light's camera).
    // DriveClub's scene G-buffer has three color targets. Ignore the optional motion output
    // at slot 7 when identifying those guest targets.
    const u32 guest_color_targets = std::popcount(key.mrt_mask & 0x7f);
    gbuffer_draw = camera_motion->Enabled() && guest_color_targets >= 3 && db_desc.first;
    vr_draw_targets = guest_color_targets; // VR: the G-buffer pass's three targets, motion output aside
    // HDR output: a 3D scene is drawn in this frame (its G-buffer: three or more targets and depth).
    if (std::popcount(key.mrt_mask) >= 3 && db_desc.first &&
        DcSettings::Get().hdr_output.load(std::memory_order_relaxed)) {
        hdr_scene = true;
    }
    if (gbuffer_draw) {
        camera_motion->OnGBufferPass(db_desc.first);
    }
    // The overlay's Render size: the scene is the largest G-buffer pass (three color targets and a depth target),
    // also when it is as large as the output. Otherwise a half-size pass of the frame was shown for it whenever the
    // render size equals the output size and the game's own anti-aliasing is on.
    if (std::popcount(key.mrt_mask) == 3 && db_desc.first && cb_descs[0].first) {
        const auto& scene_size = texture_cache.GetImage(db_desc.first).info.size;
        DcFrame::NoteScene(scene_size.width, scene_size.height);
    }
    // Frame generation: the G-buffer pass (three color targets and a depth target) holds the scene depth.
    if ((DcSettings::Get().frame_gen != DcSettings::FrameGenOff || drive_aa->Active()) &&
        guest_color_targets == 3 &&
        db_desc.first && cb_descs[0].first) {
        // The biggest one of the frame: the mirror and reflection probe scenes use the same layout.
        const auto& size = texture_cache.GetImage(db_desc.first).info.size;
        if (u64(size.width) * size.height >= fg_depth_area) {
            fg_depth = db_desc.first;
            fg_depth_area = u64(size.width) * size.height;
        }
    }
    // VR: the scene depth for the other eye: the biggest G-buffer pass's (three targets) since the HUD split.
    if (guest_color_targets == 3 && db_desc.first && cb_descs[0].first && DcVr::HudLayer()) {
        const auto& size = texture_cache.GetImage(db_desc.first).info.size;
        if (u64(size.width) * size.height >= vr_depth_area) {
            vr_depth = db_desc.first;
            vr_depth_area = u64(size.width) * size.height;
        }
    }
    if (upscaler->Enabled() && cb_descs[0].first) {
        upscaler->OnColorTarget(cb_descs[0].first);
    }
    // scene color: a full-size RGBA16F target drawn with the scene depth.
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        cb_descs[0].first && std::popcount(key.mrt_mask) <= 2) {
        const auto& color = texture_cache.GetImage(cb_descs[0].first);
        const auto& depth = texture_cache.GetImage(db_desc.first);
        if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            color.info.size.width == depth.info.size.width &&
            color.info.size.height == depth.info.size.height) {
            upscaler->OnSceneColor(cb_descs[0].first);
            // Blended geometry without depth writes (not full-screen passes): transparents and
            // effects start. Blended layers writing depth (decals, wet/blood ground) are
            // surfaces and stay in the history.
            if (regs.blend_control[0].enable && !regs.color_buffers[0].info.blend_bypass &&
                !regs.depth_control.depth_write_enable &&
                (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
                upscaler->OnBlendedSceneDraw();
            } else if (regs.num_indices <= 6 && regs.num_instances.NumInstances() <= 1) {
                // A full-screen pass over the scene (the fog composite): the transparents are in.
                upscaler->OnSceneComposite();
            }
        }
    }
}

static std::pair<u32, u32> GetDrawOffsets(
    const AmdGpu::Regs& regs, const Shader::Info& info,
    const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (fetch_shader) {
        if (vertex_offset == 0 && fetch_shader->vertex_offset_sgpr != -1) {
            vertex_offset = info.UserData()[fetch_shader->vertex_offset_sgpr];
        }
        if (fetch_shader->instance_offset_sgpr != -1) {
            instance_offset = info.UserData()[fetch_shader->instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = Regs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsColorMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchColorMeta(col_buf.CmaskAddress(), slice);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

// two-stage draw pipeline (vk_draw_pipe.h). Packet layout, 8-byte aligned parts:
// DrawPacket, u16 block indices, u32 block words (RegDirty::BlockWords each), then per stage a
// PacketStage with its user data and flattened user data, then (verification) the full file.
namespace {
enum class PacketKind : u32 { Draw, Task, Dispatch, Special, Indirect, IndirectDispatch };
struct TaskPacket {
    PacketKind kind;
    u32 size;
    Rasterizer::OrderedTask task;
};
struct DrawPacket {
    PacketKind kind;
    const Pipeline* pipeline;
    const PreparedDraw* prepared;
    u32 index_offset;
    u8 is_indexed;
    u8 regs_reset;
    u16 num_blocks;
    u32 num_stages;
    u32 verify;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cb_extent;
    AmdGpu::CbDbExtent db_extent;
    u64 ring_end; ///< constant ring position after this packet's copies
};
struct PacketStage {
    const Shader::Info* info;
    VAddr pgm_base;
    u32 ud_size;
    u32 flat_size;
    u32 num_ring;
    u32 num_pointer_reads; ///< fetch V#s read through user-data pointers (Info::PointerRead)
};
constexpr u32 AlignPacket(u32 size) {
    return (size + 7) & ~7u;
}
u32 VerifyInterval() {
    static const u32 interval = [] {
        const char* env = DC_DIAGNOSTIC_ENV("DC_PIPE_VERIFY");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return interval;
}
} // namespace

bool Rasterizer::DrawPipeWanted() {
    const char* env = std::getenv("DC_DRAW_PIPE");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Stage B spins while draws flow. Measured ahead with 16 threads (+19%) and with 4 cores /
    // 8 threads (taskset, Steam Deck-like: +18%).
    return DcThreads::Available() >= 8;
}

bool Rasterizer::UseDrawPipe() const {
    return draw_pipe && !host_markers_enabled && !DcToggle::Disabled(DcToggle::DrawPipeline);
}

bool Rasterizer::OnStageA() const {
#ifdef _WIN32
    // Windows: libc++ compares std::thread::id through winpthreads' pthread_equal,
    // which asks the kernel (GetThreadId) for both threads: two system calls per check, many
    // per draw. The numeric thread id comes from the TEB.
    return static_cast<u32>(gettid()) == liverpool->GetGpuCommandProcessorThreadId();
#else
    return std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
#endif
}

namespace {
/// Stage A: cycles waited per drain site (DC_FRAME_STATS), keyed by function name and line.
std::unordered_map<const char*, std::unordered_map<u32, u64>> drain_sites;
} // namespace

void Rasterizer::DrainDrawPipe(u32 reason, u32 line, const char* function) {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    static const bool stats = DC_DIAGNOSTIC_ENV("DC_FRAME_STATS") != nullptr;
    if (!stats) {
        draw_pipe->Drain(reason);
        return;
    }
    const u64 before = draw_pipe->drain_cycles;
    draw_pipe->Drain(reason);
    if (const u64 waited = draw_pipe->drain_cycles - before) {
        drain_sites[function][line] += waited;
    }
}

bool Rasterizer::IsGpuSideThread() const {
    return OnStageA() || DrawPipe::OnStageB();
}

bool Rasterizer::IsGpuSideThreadId(u32 tid) const {
    // The userfaultfd thread handles the fault while the faulting thread waits: without locks
    // only if that thread owns the caches. The GPU command thread does not while the draw
    // recording thread may be running, so its faults take the locked path of guest threads.
    if (draw_pipe) {
        return tid == draw_pipe->StageBThreadId();
    }
    return tid == liverpool->GetGpuCommandProcessorThreadId();
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size) {
    if (!draw_pipe || !size) {
        return;
    }
    // Draws write the same buffers over and over: an entry for the range only moves on.
    // noted while the writing packet is built (before Begin/Commit): Head() is still the end of the
    // previous packet, already reached after any drain, so the next draw could copy the stale CPU bytes into
    // the constant ring. Unreachable until the packet is committed (ResolvePendingWrites).
    const u64 position = UnresolvedWrite;
    const VAddr end = address + size;
    for (auto& write : pending_writes) {
        if (address <= write.end && write.begin <= end) {
            write.begin = std::min(write.begin, address);
            write.end = std::max(write.end, end);
            write.position = position;
            pending_min = std::min(pending_min, address);
            pending_max = std::max(pending_max, end);
            return;
        }
    }
    pending_writes.push_back({address, end, position});
    pending_min = std::min(pending_min, address);
    pending_max = std::max(pending_max, end);
}

void Rasterizer::ResolvePendingWrites() {
    for (auto& write : pending_writes) {
        if (write.position == UnresolvedWrite) {
            write.position = draw_pipe->Head();
        }
    }
}

bool Rasterizer::PendingWriteOverlaps(VAddr address, u64 size) {
    if (pending_writes.empty() || address >= pending_max || address + size <= pending_min) {
        return false;
    }
    const u64 consumed = draw_pipe->Consumed();
    // Now and then drop entries whose writes the recording thread has done: the bounds shrink.
    if ((++pending_checks & 63) == 0) {
        std::erase_if(pending_writes, [consumed](const PendingWrite& write) {
            return consumed >= write.position;
        });
        pending_min = ~VAddr{0};
        pending_max = 0;
        for (const auto& write : pending_writes) {
            pending_min = std::min(pending_min, write.begin);
            pending_max = std::max(pending_max, write.end);
        }
    }
    const VAddr end = address + size;
    for (const auto& write : pending_writes) {
        if (address < write.end && write.begin < end && write.position > consumed) {
            return true;
        }
    }
    return false;
}

void Rasterizer::CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                           boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out) {
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !DcToggle::Disabled(DcToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage &&
                candidate.num_buffers == stage.buffers.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(),
                                        instance.UniformMinAlignment());
    const auto copy = [&](u32 index, const void* source, VAddr address, u64 size) {
        const auto offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            return;
        }
        u8* dst = constant_ring->Data(*offset);
        const bool motion_blur = MotionBlurConstants(stage, index, size);
        // the bindings the CPU reads again (the anti-aliasing camera check's 416/512-byte slots 0 and 1, the
        // 864-byte camera motion constants, the cube prefilter's LOD, the motion-blur correction) are written to the
        // ring's cached copy first when the ring is VRAM: reading write-combined memory back over PCIe cost ~1.5 ms a
        // frame on the draw recording thread with DLAA/DLSS/FSR or frame generation on (the camera check runs then).
        static const bool sniff_always = [] {
            const char* env = std::getenv("DC_TAA_SNIFF");
            return env && env[0] == '1';
        }();
        const bool taa_needed = sniff_always ||
                                DcSettings::Get().frame_gen != DcSettings::FrameGenOff ||
                                drive_aa->Active();
        const bool host_read =
            constant_ring->HasHostCopy() &&
            (motion_blur || size == 864 ||
             (taa_needed && index <= 1 && (size == 416 || size == 512)) ||
             (size == 512 && DcVr::Active()) || // VR: the G-buffer camera (DcVr::NoteCameraConstants)
             (Vr::Multiview::Enabled() && (size == 1936 || Vr::Multiview::EyeLightBinding(stage.pgm_hash, index))) ||
             (index == 0 && stage.pgm_hash == 0xc56053b9 && stage.sw_stage == Shader::SwStage::Compute));
        u8* write = host_read ? constant_ring->HostCopy(*offset) : dst;
        if (source) {
            std::memcpy(write, source, size);
        } else {
            memory->CopySparseMemory(address, write, size);
        }
        // Patch only this draw's shadow, before publishing it to the recording thread.
        if (motion_blur) CorrectMotionBlur(stage, write, size);
        if (host_read) {
            std::memcpy(dst, write, size);
        }
        constant_ring->Flush(*offset, size);
        out.push_back({index, static_cast<u32>(size), *offset, address, host_read});
    };
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                !stage.flattened_ud_buf.empty()) {
                copy(index, stage.flattened_ud_buf.data(), 0,
                     stage.flattened_ud_buf.size() * sizeof(u32));
            }
            continue;
        }
        const auto vsharp = prepared_stage ? prepared_stage->buffer_sharps[index]
                                           : desc.GetSharp(stage);
        const VAddr address = vsharp.base_address;
        if (address == 0 || vsharp.GetSize() == 0) {
            continue;
        }
        const u64 size = memory->ClampRangeSize(address, vsharp.GetSize());
        if (desc.is_written) {
            NotePendingGpuWrite(address, size);
            continue;
        }
        // The stream path of BufferCache::ObtainBuffer, taken here: small, read-only, not
        // written by the GPU (now or by work still queued for the recording thread).
        if (size == 0 || size > VideoCore::BufferCache::STREAM_THRESHOLD ||
            buffer_cache.IsRegionGpuModified(address, size) || PendingWriteOverlaps(address, size)) {
            continue;
        }
        copy(index, nullptr, address, size);
    }
}

void Rasterizer::PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                          bool is_indexed, u32 index_offset, const AmdGpu::ComputeProgram* cs,
                          const IndirectDraw* indirect) {
    auto& dirty = liverpool->pipe_dirty;
    if (!pipe_synced) {
        // Stage B has not run yet: its register copy starts as this one.
        pipe_regs = liverpool->regs;
        dirty.Clear();
        pipe_synced = true;
    }
    std::array<u16, AmdGpu::RegDirty::NumBlocks> blocks;
    u32 num_blocks = 0;
    dirty.blocks.ForEach([&](u32 block) { blocks[num_blocks++] = static_cast<u16>(block); });
    const auto stages =
        pipeline ? pipeline->GetStages() : std::span<const Shader::Info* const>{};
    // Constants: copied here into the ring, the recording thread only binds them.
    thread_local std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                            Shader::MaxStageTypes>
        rings;
    // the vertex V#s, read now through the user-data pointer: stage B binds these, so the constant
    // engine may dump new tables over the old ones without waiting for B (DC_PIPE_CE_NODRAIN).
    thread_local boost::container::static_vector<Shader::Info::PointerRead, 32> pointer_reads;
    pointer_reads.clear();
    const Shader::Info* fetch_stage = nullptr;
    if (pipeline && !cs) {
        const auto* graphics = static_cast<const GraphicsPipeline*>(pipeline);
        const auto& fetch = graphics->GetFetchShader();
        const auto* vs = stages.size() > u32(Shader::SwStage::Vertex)
                             ? stages[u32(Shader::SwStage::Vertex)] : nullptr;
        if (fetch && vs && fetch->attributes.size() <= pointer_reads.capacity()) {
            fetch_stage = vs;
            for (const auto& attrib : fetch->attributes) {
                Shader::Info::PointerRead read{attrib.sgpr_base, attrib.dword_offset, 0, {}};
                const auto raw = vs->ReadUdReg<AmdGpu::Buffer>(attrib.sgpr_base, attrib.dword_offset);
                static_assert(sizeof(raw) == sizeof(read.words));
                std::memcpy(read.words, &raw, sizeof(read.words));
                pointer_reads.push_back(read);
            }
        }
    }
    // every range a stage of this draw writes is noted before any read-only binding is copied into the
    // ring: a read copied first would no longer alias a write declared by a later binding or stage.
    if (constant_ring && !DcToggle::Disabled(DcToggle::ConstantRing)) {
        for (const auto* stage : stages) {
            if (!stage) {
                continue;
            }
            for (const auto& desc : stage->buffers) {
                if (desc.IsSpecial() || !desc.is_written) {
                    continue;
                }
                const auto vsharp = desc.GetSharp(*stage);
                if (vsharp.base_address != 0 && vsharp.GetSize() != 0) {
                    NotePendingGpuWrite(vsharp.base_address,
                                        memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
                }
            }
        }
    }
    u32 num_stages = 0;
    u32 size = sizeof(DrawPacket) + AlignPacket(num_blocks * sizeof(u16)) +
               num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    for (const auto* stage : stages) {
        if (stage) {
            auto& ring = rings[num_stages];
            ring.clear();
            if (constant_ring && !DcToggle::Disabled(DcToggle::ConstantRing)) {
                CollectRingBindings(*stage, used_prepared, ring);
            }
            ++num_stages;
            size += sizeof(PacketStage) +
                    AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                                sizeof(u32)) +
                    u32(ring.size() * sizeof(RingBinding));
            if (stage == fetch_stage) {
                size += u32(pointer_reads.size() * sizeof(Shader::Info::PointerRead));
            }
        }
    }
    if (cs) {
        size += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        size += AlignPacket(sizeof(IndirectDraw));
    }
    const u32 interval = VerifyInterval();
    const bool verify = interval && (draw_pipe->packets % interval) == 0;
    if (verify) {
        size += sizeof(AmdGpu::Regs);
    }

    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet.kind = cs         ? (indirect ? PacketKind::IndirectDispatch : PacketKind::Dispatch)
                  : indirect ? PacketKind::Indirect
                  : pipeline ? PacketKind::Draw
                             : PacketKind::Special;
    packet.pipeline = pipeline;
    packet.prepared = used_prepared;
    packet.index_offset = index_offset;
    packet.is_indexed = is_indexed;
    packet.regs_reset = dirty.reset;
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.num_stages = num_stages;
    packet.verify = verify;
    packet.cb_extent = liverpool->last_cb_extent;
    packet.db_extent = liverpool->last_db_extent;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    out += sizeof(DrawPacket);
    std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
    out += AlignPacket(num_blocks * sizeof(u16));
    for (u32 i = 0; i < num_blocks; ++i) {
        std::memcpy(out,
                    liverpool->regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        out += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    u32 stage_index = 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto& ring = rings[stage_index++];
        auto& header = *reinterpret_cast<PacketStage*>(out);
        const u32 num_reads = stage == fetch_stage ? u32(pointer_reads.size()) : 0;
        header = {stage,
                  stage->pgm_base,
                  static_cast<u32>(stage->user_data.size()),
                  static_cast<u32>(stage->flattened_ud_buf.size()),
                  static_cast<u32>(ring.size()),
                  num_reads};
        out += sizeof(PacketStage);
        std::memcpy(out, ring.data(), ring.size() * sizeof(RingBinding));
        out += ring.size() * sizeof(RingBinding);
        std::memcpy(out, pointer_reads.data(), num_reads * sizeof(Shader::Info::PointerRead));
        out += num_reads * sizeof(Shader::Info::PointerRead);
        std::memcpy(out, stage->user_data.data(), stage->user_data.size_bytes());
        std::memcpy(out + stage->user_data.size_bytes(), stage->flattened_ud_buf.data(),
                    stage->flattened_ud_buf.size() * sizeof(u32));
        out += AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                           sizeof(u32));
    }
    if (cs) {
        std::memcpy(out, cs, sizeof(AmdGpu::ComputeProgram));
        out += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        std::memcpy(out, indirect, sizeof(IndirectDraw));
        out += AlignPacket(sizeof(IndirectDraw));
    }
    if (verify) {
        std::memcpy(out, &liverpool->regs, sizeof(AmdGpu::Regs));
        out += sizeof(AmdGpu::Regs);
    }
    dirty.Clear();
    // copies stage A queued for work recorded before this hand-off: stage B may submit it.
    DcCopy::FlushBatch();
    draw_pipe->Commit(static_cast<u32>(out - start));
    ResolvePendingWrites();
    PrintPipeStats();
}

void Rasterizer::RetireSubmission() {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    while (!pipe_keepalive.empty() && draw_pipe->Reached(pipe_keepalive.front().first)) {
        pipe_keepalive.pop_front();
    }
    if (!draw_pipe->Idle()) {
        pipe_keepalive.emplace_back(draw_pipe->Head(), draw_prep->KeepCurrent());
    }
}

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u64 toggle,
                            bool writes_guest_memory) {
    if (!UseDrawPipe() || DcToggle::Disabled(toggle)) {
        DrainDrawPipe(DrawPipe::ReasonRasterizer);
        task(*this, static_cast<const u8*>(data));
        return false;
    }
    const u32 total = sizeof(TaskPacket) + AlignPacket(size);
    u8* out = draw_pipe->Begin(total);
    *reinterpret_cast<TaskPacket*>(out) = {PacketKind::Task, size, task};
    std::memcpy(out + sizeof(TaskPacket), data, size);
    DcCopy::FlushBatch();
    draw_pipe->Commit(total);
    ResolvePendingWrites();
    // DC_MEMWAIT_ALL=1: every PipelinedMemoryWrites task holds back the next selection, as before.
    static const bool all_tasks = [] {
        const char* env = std::getenv("DC_MEMWAIT_ALL");
        return env && env[0] == '1';
    }();
    if (toggle == DcToggle::PipelinedMemoryWrites && (writes_guest_memory || all_tasks)) {
        last_memory_task = draw_pipe->Head();
    }
    return true;
}

void Rasterizer::WaitQueuedMemoryWrites() {
    // the selection reads guest memory (SRT walk, fetch V#s, sharps) a queued
    // WriteData or DmaData may still change; only that packet has to have run, not the whole ring.
    if (draw_pipe && last_memory_task && OnStageA()) {
        draw_pipe->WaitFor(last_memory_task);
    }
}

void Rasterizer::RunDrawPacket(void* context, const u8* data, u32 size) {
    auto& self = *static_cast<Rasterizer*>(context);
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::Task) {
        const auto& task = *reinterpret_cast<const TaskPacket*>(data);
        task.task(self, data + sizeof(TaskPacket));
        return;
    }
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    const u8* in = data + sizeof(DrawPacket);
    const auto* blocks = reinterpret_cast<const u16*>(in);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    auto& regs = self.pipe_regs;
    if (packet.regs_reset) {
        regs.SetDefaults();
    }
    for (u32 i = 0; i < packet.num_blocks; ++i) {
        std::memcpy(regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords, in,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        in += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    ASSERT(packet.num_stages <= Shader::Info::MaxUdSnapshots);
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        self.ring_stages[i] = {stage.info, reinterpret_cast<const RingBinding*>(in),
                               stage.num_ring};
        in += stage.num_ring * sizeof(RingBinding);
        const auto* reads = reinterpret_cast<const Shader::Info::PointerRead*>(in);
        in += stage.num_pointer_reads * sizeof(Shader::Info::PointerRead);
        const auto* words = reinterpret_cast<const u32*>(in);
        Shader::Info::SetUdSnapshot(i, {stage.info, words, stage.ud_size,
                                        words + stage.ud_size, stage.flat_size, stage.pgm_base,
                                        reads, stage.num_pointer_reads});
        in += AlignPacket((stage.ud_size + stage.flat_size) * sizeof(u32));
    }
    Shader::Info::SetNumUdSnapshots(packet.num_stages);
    self.num_ring_stages = packet.num_stages;
    const AmdGpu::ComputeProgram* cs = nullptr;
    if (packet.kind == PacketKind::Dispatch || packet.kind == PacketKind::IndirectDispatch) {
        cs = reinterpret_cast<const AmdGpu::ComputeProgram*>(in);
        in += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    const IndirectDraw* indirect = nullptr;
    if (packet.kind == PacketKind::Indirect || packet.kind == PacketKind::IndirectDispatch) {
        indirect = reinterpret_cast<const IndirectDraw*>(in);
        in += AlignPacket(sizeof(IndirectDraw));
    }
    if (packet.verify) {
        // The resource tables the GPU thread walked must read the same now: else a write
        // still queued here (WriteData, DMA) changed them after that thread read them.
        static u32 flat_reports = 0;
        for (u32 i = 0; i < packet.num_stages && flat_reports < 32; ++i) {
            const auto& snapshot = Shader::Info::UdSnapshots()[i];
            const auto& srt = snapshot.info->srt_info;
            // Stages the pipeline selection did not refresh (no user data) keep their tables.
            if (!srt.walker_func || snapshot.flat_size == 0 || snapshot.user_data_size == 0) {
                continue;
            }
            std::vector<u32> flat(snapshot.flat_size);
            std::memcpy(flat.data(), snapshot.user_data,
                        std::min(snapshot.user_data_size, snapshot.flat_size) * sizeof(u32));
            // Pointers in the tables may be stale by now: a fault only skips the check.
            sigjmp_buf recover;
            if (sigsetjmp(recover, 0)) {
                runtime_fault_recover = nullptr;
                continue;
            }
            runtime_fault_recover = &recover;
            srt.walker_func(snapshot.user_data, flat.data());
            runtime_fault_recover = nullptr;
            if (std::memcmp(flat.data(), snapshot.flat, snapshot.flat_size * sizeof(u32)) != 0) {
                u32 first = 0, count = 0;
                for (u32 w = 0; w < snapshot.flat_size; ++w) {
                    if (flat[w] != snapshot.flat[w]) {
                        first = count++ ? first : w;
                    }
                }
                std::printf("Draw pipe: resource tables of shader %016llx changed after the GPU "
                            "thread read them (%u of %u words, first %u: %#x -> %#x, user data "
                            "%u words)\n",
                            static_cast<unsigned long long>(snapshot.info->pgm_hash), count,
                            snapshot.flat_size, first, snapshot.flat[first], flat[first],
                            snapshot.user_data_size);
                ++flat_reports;
            }
        }
        const auto* live = reinterpret_cast<const AmdGpu::Regs*>(in);
        in += sizeof(AmdGpu::Regs);
        static u32 reports = 0;
        for (u32 block = 0; block < AmdGpu::RegDirty::NumBlocks && reports < 32; ++block) {
            const u32 at = block * AmdGpu::RegDirty::BlockWords;
            if (std::memcmp(regs.reg_array.data() + at, live->reg_array.data() + at,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32)) != 0) {
                for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != live->reg_array[w]) {
                        std::printf("Draw pipe: register copy differs at word %#x (%#x vs %#x)\n",
                                    w, regs.reg_array[w], live->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
        }
    }
    ASSERT(static_cast<u32>(in - data) == size);
    stage_regs = &regs;
    self.pipe_cb_extent = packet.cb_extent;
    self.pipe_db_extent = packet.db_extent;
    if (packet.kind == PacketKind::Special) {
        // A draw FilterDraw handles (fast clear elimination, resolve, depth copy, skip).
        FrameCapture::Poll();
        self.scheduler.PopPendingOperations();
        self.FilterDraw();
    } else if (cs) {
        stage_cs = cs;
        const auto* pipeline = static_cast<const ComputePipeline*>(packet.pipeline);
        if (indirect) {
            self.DispatchIndirectRecord(pipeline, indirect->args, indirect->stride);
        } else {
            self.DispatchRecord(pipeline);
        }
        stage_cs = nullptr;
    } else if (indirect) {
        self.DrawIndirectRecord(static_cast<const GraphicsPipeline*>(packet.pipeline),
                                packet.is_indexed, *indirect);
    } else {
        self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                        packet.is_indexed, packet.index_offset);
    }
    Shader::Info::SetNumUdSnapshots(0);
    self.num_ring_stages = 0;
    if (self.constant_ring) {
        self.constant_ring->Stamp(packet.ring_end);
    }
}

void Rasterizer::PrintPipeStats() {
    static const bool stats = DC_DIAGNOSTIC_ENV("DC_FRAME_STATS") != nullptr;
    if (!stats || (draw_pipe->packets & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    static u64 last_packets = 0, last_drains = 0, last_drain_cycles = 0, last_busy = 0;
    static u64 last_tsc = DcCpu::Cycles();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const u64 tsc = DcCpu::Cycles();
    const double cycles = double(tsc - last_tsc);
    const u64 busy = draw_pipe->busy_cycles.load(std::memory_order_relaxed);
    std::printf("Draw pipe: %.0f draws/s pipelined, %.0f drains/s that waited, stage A waited "
                "%.1f%%, stage B busy %.1f%%\n",
                (draw_pipe->packets - last_packets) / seconds,
                (draw_pipe->drains - last_drains) / seconds,
                100.0 * (draw_pipe->drain_cycles - last_drain_cycles) / cycles,
                100.0 * (busy - last_busy) / cycles);
    std::printf("  drains by reason/s:");
    for (u32 r = 0; r < DrawPipe::NumReasons; ++r) {
        if (const u64 n = draw_pipe->drains_by_reason[r]) {
            static constexpr const char* names[] = {"ConstRam", "commands", "compute",
                                                    "submission end", "draw", "rasterizer"};
            const double share = 100.0 * draw_pipe->cycles_by_reason[r] / cycles;
            draw_pipe->cycles_by_reason[r] = 0;
            if (r < 256) {
                std::printf(" %s=%.0f (%.1f%%)",
                            magic_enum::enum_name(AmdGpu::PM4ItOpcode(r)).data(), n / seconds,
                            share);
            } else {
                std::printf(" %s=%.0f (%.1f%%)", names[r - 256], n / seconds, share);
            }
        }
    }
    std::printf("\n  stage A waits over 0.5%%:");
    for (const auto& [function, lines] : drain_sites) {
        for (const auto& [line, waited] : lines) {
            if (waited * 200 > cycles) {
                std::printf(" %s:%u %.1f%%", function, line, 100.0 * waited / cycles);
            }
        }
    }
    std::printf("\n");
    drain_sites.clear();
    draw_pipe->drains_by_reason = {};
    window = now;
    last_tsc = tsc;
    last_packets = draw_pipe->packets;
    last_drains = draw_pipe->drains;
    last_drain_cycles = draw_pipe->drain_cycles;
    last_busy = busy;
}

bool Rasterizer::FilterDrawPasses() const {
    // FilterDraw's checks without its side effects: false when it would skip the draw or run
    // a pass of its own (fast clear elimination, resolve, depth/stencil copy).
    const auto& regs = Regs();
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const bool depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const bool stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    return !(mode == Mode::Disable && (depth_copy || stencil_copy));
}

// Performance option DC_MIRROR_RATE=N: the second, small scene the game renders every frame (768x512, the mirror
// views) is drawn only every Nth frame (0: never). Its targets keep their last picture in between.
static bool SkipMirrorDraw(const AmdGpu::Regs& regs) {
    static const u32 rate = [] {
        const char* env = std::getenv("DC_MIRROR_RATE");
        const u32 value = env ? u32(std::max(0, std::atoi(env))) : 1u;
        DcStats::mirror_skipping.store(value != 1, std::memory_order_relaxed);
        return value;
    }();
    if (rate == 1 && !DcStats::enabled) {
        return false;
    }
    const bool color = bool(regs.color_buffers[0]);
    const bool small_scene = color ? (regs.color_buffers[0].Pitch() == 768 && regs.color_buffers[0].Height() == 512)
                                   : (regs.depth_buffer.DepthValid() && regs.depth_buffer.Pitch() == 768 &&
                                      regs.depth_buffer.Height() == 512);
    if (!small_scene) {
        return false;
    }
    if constexpr (DC_DIAGNOSTICS) DcStats::mirror_seen.fetch_add(1, std::memory_order_relaxed);
    // A depth-only pass at this size is not a picture the game shows: its depth feeds the game's own
    // visibility decisions (which objects to draw), and a stale one drops moving objects such as cars.
    // Only draws with a color target (the mirror pictures) are skipped.
    if (!color) {
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_depth_only.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    {
        const u32 n = regs.num_indices;
        const u32 bucket = n < 100 ? 0 : n < 300 ? 1 : n < 1000 ? 2 : n < 3000 ? 3 : n < 10000 ? 4 : 5;
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_size_hist[bucket].fetch_add(1, std::memory_order_relaxed);
        if (regs.num_instances.NumInstances() > 1) {
            if constexpr (DC_DIAGNOSTICS) DcStats::mirror_size_hist[6].fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Draws of N indices or more are never skipped (DC_MIRROR_KEEP_ABOVE=N, default 3000, 0: skip all). The big
    // meshes in this pass are the cars: the final picture of a car depends on them every frame, and skipping them
    // made the whole car flicker. Only the small objects are skipped.
    static const u32 keep_above = [] {
        const char* env = std::getenv("DC_MIRROR_KEEP_ABOVE");
        return env ? u32(std::max(0, std::atoi(env))) : 3000u;
    }();
    if (keep_above && regs.num_indices >= keep_above) {
        return false;
    }
    // Each target is refreshed on every Nth frame it is used in, not on every Nth frame overall: the
    // game may alternate between several targets, and a global frame count would then always skip the
    // same one, leaving a picture that never updates next to a fresh one (flicker).
    struct Target {
        u64 key;
        u64 frame;
        u32 uses;
        bool skip;
    };
    static Target targets[8];
    static u32 num_targets = 0;
    const u64 key = color ? u64(regs.color_buffers[0].Address()) : u64(regs.depth_buffer.DepthAddress());
    Target* target = nullptr;
    for (u32 i = 0; i < num_targets; ++i) {
        if (targets[i].key == key) {
            target = &targets[i];
            break;
        }
    }
    if (!target) {
        target = &targets[num_targets < 8 ? num_targets++ : 0];
        // Staggered: the targets start at different points of the cycle, so one of them is refreshed
        // on most frames and each picture changes a little at a time instead of all of them jumping
        // together (that looked like flicker on the cars, and made every Nth frame much heavier).
        *target = {key, ~0ull, rate == 0 ? 0u : u32(target - targets), false};
        DcStats::mirror_keys[target - targets].store(key, std::memory_order_relaxed);
    }
    const u64 frame = DcStats::gpu_frames.load(std::memory_order_relaxed);
    if (target->frame != frame) {
        target->frame = frame;
        target->skip = rate == 0 ? target->uses++ != 0 : (target->uses++ % rate) != 0;
        DcStats::mirror_stale[target - targets].store(target->skip, std::memory_order_relaxed);
    }
    DcStats::mirror_targets.store(num_targets, std::memory_order_relaxed);
    if constexpr (DC_DIAGNOSTICS) DcStats::mirror_skipped.fetch_add(target->skip, std::memory_order_relaxed);
    return target->skip;
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset, const PreparedDraw* prepared) {
    RENDERER_TRACE;
    if constexpr (DC_DIAGNOSTICS) DcStats::draws.fetch_add(1, std::memory_order_relaxed);
    if (SkipMirrorDraw(Regs())) {
        // A draw that reads the mirror scene's own pictures keeps the simulation behind them in step (rain on the
        // windscreen, wipers): it is drawn every frame.
        bool feedback = false;
        if (DcStats::mirror_feedback_count.load(std::memory_order_relaxed) != 0) {
            if (const GraphicsPipeline* candidate = pipeline_cache.GetGraphicsPipeline({}, prepared)) {
                for (const Shader::Info* info : candidate->GetStages()) {
                    feedback = feedback || (info && DcStats::IsMirrorFeedback(info->pgm_hash));
                }
            }
        }
        if (!feedback) {
            return;
        }
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_feedback_kept.fetch_add(1, std::memory_order_relaxed);
    }

    // with the draw pipeline this thread only selects the pipeline and hands the draw
    // to the recording thread (DrawRecord there); draws FilterDraw handles itself run here.
    const bool pipelined = UseDrawPipe();
    if (pipelined && !FilterDrawPasses() &&
        !DcToggle::Disabled(DcToggle::PipelinedMemoryWrites)) {
        PostDraw(nullptr, nullptr, false, 0);
        return;
    }
    if (!pipelined || !FilterDrawPasses()) {
        DcStats::PhaseTimer filter_timer{DcStats::phase_ns[0]};
        DrainDrawPipe(DrawPipe::ReasonDraw);
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }
    WaitQueuedMemoryWrites();
    const GraphicsPipeline* pipeline;
    const PreparedDraw* used_prepared;
    {
        DcStats::PhaseTimer lookup_timer{DcStats::phase_ns[1]};
        pipeline = pipeline_cache.GetGraphicsPipeline({}, prepared);
        used_prepared = pipeline_cache.UsedPrepared();
        if (pipeline && pipeline->IsRectReplay() && (is_indexed || Regs().index_offset != 0)) {
            // the replayed rect counts vertices itself from 0; an indexed one or one with a vertex
            // offset keeps the tessellation path.
            pipeline_cache.SetNoRectReplay(true);
            pipeline = pipeline_cache.GetGraphicsPipeline({}, nullptr);
            pipeline_cache.SetNoRectReplay(false);
            used_prepared = nullptr;
        }
    }
    if (prepared) {
        draw_prep->Count(pipeline != nullptr && used_prepared == prepared);
    }
    if (!pipeline) {
        return;
    }
    if (pipelined && FilterDrawPasses()) {
        PostDraw(pipeline, used_prepared, is_indexed, index_offset);
        return;
    }
    DrawRecord(pipeline, used_prepared, is_indexed, index_offset);
}

// VR diagnostics (vr.ini draw_trace = 1, without a headset too), on the recording thread. Every 10 s one frame's draws
// into the display buffer, from the scene's composite on: where the HUD starts (the VR split) and what is drawn
// before it. And over 600 frames the shaders drawn in only one of the two kinds of frames: in VR the eyes' frames,
// otherwise even and odd frames (something the game draws every other frame lands in one eye only).
class VrDrawTrace {
public:
    void Draw(const GraphicsPipeline* pipeline, u32 indices, bool display, bool frame_start, u32 display_draws,
              u32 target_width, u32 target_height, bool color, const float* viewport) {
        const u64 vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
        u64 ps = 0;
        if (const Shader::Info* info = pipeline->GetStages()[u32(Shader::SwStage::Fragment)]) {
            ps = info->pgm_hash;
        }
        if (frame_start) {
            EndFrame();
            if (logging) {
                // the draws before the composite: what the scene's last passes draw (the minimap's track is one)
                std::printf("VR trace: the last %u draws before the composite (oldest first):\n", recent_count);
                for (u32 i = 0; i < recent_count; ++i) {
                    const Recent& r = recent[(recent_next + 64 - recent_count + i) % 64];
                    std::printf("VR trace:   vs %llx ps %llx, %u indices, into %ux%u\n", (unsigned long long)r.vs,
                                (unsigned long long)r.ps, r.indices, r.width, r.height);
                }
            }
            recent_count = 0;
            if (logging) {
                // colour draws into a part of a big target (a viewport): a corner picture such as the minimap's
                std::printf("VR trace: colour draws into a part of their target, last frame (%zu):\n", parts_shown.size());
                for (const Part& part : parts_shown) {
                    std::printf("VR trace:   vs %llx ps %llx, %u draws (%u indices), viewport %d,%d %dx%d of %ux%u\n",
                                (unsigned long long)part.vs, (unsigned long long)part.ps, part.draws, part.indices,
                                part.x, part.y, part.w, part.h, part.target_width, part.target_height);
                }
            }
        }
        if (std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 3) {
            scene = true; // a G-buffer pass: a 3D frame
        }
        if (!display) {
            auto& use = frame[(vs << 32) ^ ps];
            use.vs = vs, use.ps = ps;
            ++use.draws;
            use.indices += indices;
            ++gap;
            pending = false;
            recent[recent_next] = {vs, ps, indices, target_width, target_height};
            recent_next = (recent_next + 1) % 64;
            recent_count = std::min(recent_count + 1, 64u);
            const int w = int(2.0f * std::fabs(viewport[0])), h = int(2.0f * std::fabs(viewport[2]));
            if (color && target_width >= 1000 && w > 0 && w < int(target_width) / 2) {
                const int x = int(viewport[1] - std::fabs(viewport[0])), y = int(viewport[3] - std::fabs(viewport[2]));
                Part* found = nullptr;
                for (Part& part : parts) {
                    if (part.vs == vs && part.ps == ps && part.x == x && part.y == y && part.w == w && part.h == h) {
                        found = &part;
                    }
                }
                if (!found && parts.size() < 24) {
                    found = &parts.emplace_back(Part{vs, ps, 0, 0, x, y, w, h, target_width, target_height});
                }
                if (found) {
                    ++found->draws;
                    found->indices += indices;
                }
            }
            return;
        }
        if (display_draws == 2) {
            pending = true;
        }
        const bool split = pending && !DcVr::SceneOverlay(vs);
        if (split) {
            pending = false;
        }
        if (logging && logged < 48) {
            ++logged;
            std::printf("VR trace: display draw %u: vs %llx ps %llx, %u indices, %u other draws before it%s%s\n",
                        logged, (unsigned long long)vs, (unsigned long long)ps, indices, gap,
                        DcVr::SceneOverlay(vs) ? " (scene overlay)" : "", split ? " <- the HUD starts here" : "");
        }
        gap = 0;
    }

private:
    struct Use {
        u64 vs = 0, ps = 0;
        u32 frames[2]{};
        u64 draws[2]{}, indices[2]{};
    };
    struct Part {
        u64 vs = 0, ps = 0;
        u32 draws = 0, indices = 0;
        int x = 0, y = 0, w = 0, h = 0;
        u32 target_width = 0, target_height = 0;
    };
    struct Recent {
        u64 vs = 0, ps = 0;
        u32 indices = 0, width = 0, height = 0;
    };
    struct FrameUse {
        u64 vs = 0, ps = 0;
        u32 draws = 0;
        u64 indices = 0;
    };

    void EndFrame() {
        const auto now = std::chrono::steady_clock::now();
        if (logging) {
            logging = false;
            std::printf("VR trace: end of the frame (%u display draws)\n", logged);
        }
        // the frame that ends here: its eye (its camera found in the G-buffer pass) or its parity
        const int eye = DcVr::DrawnEye();
        const int kind = eye >= 0 ? eye : int(frame_index++ & 1);
        const bool vr = eye >= 0;
        if (scene && (vr != vr_window || frames[0] + frames[1] == 0)) {
            uses.clear();
            frames[0] = frames[1] = 0;
            vr_window = vr;
        }
        if (scene) {
            ++frames[kind];
            for (const auto& [key, f] : frame) {
                auto& use = uses[key];
                use.vs = f.vs, use.ps = f.ps;
                ++use.frames[kind];
                use.draws[kind] += f.draws;
                use.indices[kind] += f.indices;
            }
            // [ then ]: the shaders of the frames after ] that the frames after [ did not draw
            if (const int mark = DcVr::TraceMark()) {
                compare_kind = mark, compare_left = 120;
                (mark == 1 ? normal : extra).clear();
                std::printf("VR trace: %s frames for 120 frames\n", mark == 1 ? "taking the normal" : "comparing the");
            }
            if (compare_left) {
                auto& set = compare_kind == 1 ? normal : extra;
                for (const auto& [key, f] : frame) {
                    auto& use = set[key];
                    use.vs = f.vs, use.ps = f.ps, use.draws = std::max(use.draws, f.draws);
                    use.indices = std::max(use.indices, f.indices);
                }
                if (--compare_left == 0 && compare_kind == 2) {
                    std::printf("VR trace: drawn now and not in the normal frames:\n");
                    for (const auto& [key, f] : extra) {
                        const auto it = normal.find(key);
                        if (it == normal.end()) {
                            std::printf("VR trace:   vs %llx ps %llx, up to %u draws, %llu indices a frame\n",
                                        (unsigned long long)f.vs, (unsigned long long)f.ps, f.draws,
                                        (unsigned long long)f.indices);
                        }
                    }
                    std::printf("VR trace: end of the list\n");
                }
            }
            if (now - last_sequence > std::chrono::seconds(10)) {
                last_sequence = now;
                logging = true;
                logged = 0;
                std::printf("VR trace: a 3D frame's draws into the display buffer, from the composite on:\n");
            }
        }
        frame.clear();
        if (scene) {
            parts_shown.swap(parts);
        }
        parts.clear();
        scene = false;
        gap = 0;
        pending = false;
        if (frames[0] + frames[1] >= 600) {
            Report();
            uses.clear();
            frames[0] = frames[1] = 0;
        }
    }

    void Report() {
        const char* names[2] = {vr_window ? "left" : "even", vr_window ? "right" : "odd"};
        struct Line {
            float score;
            const Use* use;
        };
        std::vector<Line> lines;
        for (const auto& [key, use] : uses) {
            const float a = float(use.draws[0]) / float(std::max(frames[0], 1u));
            const float b = float(use.draws[1]) / float(std::max(frames[1], 1u));
            const float high = std::max(a, b), low = std::min(a, b);
            // or as many draws, but of other sizes (an object drawn with a shared shader in one eye only)
            const float ia = float(use.indices[0]) / float(std::max(frames[0], 1u));
            const float ib = float(use.indices[1]) / float(std::max(frames[1], 1u));
            const float ihigh = std::max(ia, ib), ilow = std::min(ia, ib);
            if ((high >= 0.5f && low < 0.6f * high) || (ihigh >= 100.0f && ilow < 0.8f * ihigh)) {
                lines.push_back({ihigh > 0.0f ? 1.0f - ilow / ihigh : 0.0f, &use});
            }
        }
        std::sort(lines.begin(), lines.end(), [](const Line& x, const Line& y) { return x.score > y.score; });
        std::printf("VR trace: %u %s and %u %s frames, %zu shader pairs drawn much more in one kind%s\n", frames[0],
                    names[0], frames[1], names[1], lines.size(), lines.empty() ? "" : ":");
        for (size_t i = 0; i < lines.size() && i < 12; ++i) {
            const Use& u = *lines[i].use;
            std::printf("VR trace:   vs %llx ps %llx: %s %.2f draws (%.0f indices) a frame, in %.0f%% of them; "
                        "%s %.2f (%.0f), in %.0f%%\n",
                        (unsigned long long)u.vs, (unsigned long long)u.ps, names[0],
                        float(u.draws[0]) / float(std::max(frames[0], 1u)),
                        float(u.indices[0]) / float(std::max(frames[0], 1u)),
                        100.0f * float(u.frames[0]) / float(std::max(frames[0], 1u)), names[1],
                        float(u.draws[1]) / float(std::max(frames[1], 1u)),
                        float(u.indices[1]) / float(std::max(frames[1], 1u)),
                        100.0f * float(u.frames[1]) / float(std::max(frames[1], 1u)));
        }
    }

    std::unordered_map<u64, FrameUse> frame;
    std::unordered_map<u64, FrameUse> normal, extra; ///< the [ and ] keys' frames
    int compare_kind = 0;
    u32 compare_left = 0;
    std::unordered_map<u64, Use> uses;
    u32 frames[2]{};
    u64 frame_index = 0;
    bool vr_window = false, scene = false, logging = false, pending = false;
    u32 logged = 0, gap = 0;
    Recent recent[64];
    std::vector<Part> parts, parts_shown;
    u32 recent_next = 0, recent_count = 0;
    std::chrono::steady_clock::time_point last_sequence{};
};

// The VR audit's names for a draw: its vertex and pixel shaders.
static void AuditNames(const GraphicsPipeline* pipeline) {
    const auto stages = pipeline->GetStages();
    const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
    const Shader::Info* ps = stages[u32(Shader::SwStage::Fragment)];
    Vr::Multiview::SetDrawHash(vs ? vs->pgm_hash : 0, ps ? ps->pgm_hash : 0);
}

// VR: the game's glow at DcVr::GlowScale, in place (both eyes' layers in true stereo). The composite then adds less.
void Rasterizer::VrScaleGlow() {
    const VideoCore::ImageId id = std::exchange(vr_glow, VideoCore::ImageId{});
    const float scale = DcVr::GlowScale();
    if (!id || scale >= 1.0f) {
        return;
    }
    VideoCore::Image* image = texture_cache.TryGetImage(id, vr_glow_uid);
    const char* problem = !image                                                         ? "its image is gone"
                          : image->info.pixel_format != vk::Format::eB10G11R11UfloatPack32 ? "another format"
                          : !(image->usage_flags & vk::ImageUsageFlagBits::eStorage)       ? "no storage use"
                                                                                           : nullptr;
    if (problem) {
        static std::atomic<int> told{0};
        if (told++ < 4) {
            std::printf("VR: the glow is left as the game draws it (%s)\n", problem);
            std::fflush(stdout);
        }
        return;
    }
    const auto& ci = image->backing->image.image_ci;
    const u32 width = ci.extent.width, height = ci.extent.height, layers = ci.arrayLayers;
    scheduler.EndRendering();
    runtime.Transit(image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite);
    runtime.FlushBarriers();
    const auto device = instance.GetDevice();
    const vk::ImageView view = Check(device.createImageView({
        .image = image->GetImage(),
        .viewType = vk::ImageViewType::e2DArray,
        .format = vk::Format::eB10G11R11UfloatPack32,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, layers},
    }));
    scheduler.DeferOperation([device, view] { device.destroyImageView(view); });
    scheduler.Record([view, width, height, layers, scale](vk::CommandBuffer cmdbuf) {
        DcVr::ScaleGlow(cmdbuf, view, width, height, layers, scale);
    });
    static std::atomic<int> last{-1};
    const int percent = int(scale * 100.0f + 0.5f);
    if (last.exchange(percent * 4 + int(std::min(layers, 3u))) != percent * 4 + int(std::min(layers, 3u))) {
        std::printf("VR: the game's glow at %d%% (%ux%u, %u eyes)\n", percent, width, height, layers);
        std::fflush(stdout);
    }
}

// Both layers of each target the frame drew into (raw pixels, the Vulkan format's bytes; the list in targets.txt).
void Rasterizer::DumpEyeTargets(int step) {
    const char* user = std::getenv("DC_GPU_USER_DIR");
    const u64 hidden = DcVr::DumpHide(step);
    char sub[64];
    // each press its own folder (the first and a later lap compared): the press number in front
    static int press = 0;
    if (step == 0) {
        ++press;
    }
    std::snprintf(sub, sizeof(sub), "%02d_step%02d_%llx", press, step, (unsigned long long)hidden);
    const std::filesystem::path directory =
        std::filesystem::path(user && *user ? user : ".") / "eye_dump" / sub;
    static const u64 only = [] { // dump_target = <hex>: that target alone
        const char* v = std::getenv("DC_VR_DUMP_TARGET");
        return v ? std::strtoull(v, nullptr, 16) : 0ull;
    }();
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    std::string list;
    scheduler.EndRendering();
    std::vector<std::pair<VideoCore::Image*, std::string>> images;
    for (const auto& [address, target] : eye_dump_targets) {
        auto& image = texture_cache.GetImage(target.id);
        if ((only && address != only) || !Vr::Multiview::Stereo(image)) {
            continue;
        }
        runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                        vk::AccessFlagBits2::eTransferRead);
        char name[96];
        // the host image's size (scaled targets are larger than the guest's)
        const auto& extent = image.backing->image.image_ci.extent;
        std::snprintf(name, sizeof(name), "%llx_%ux%u_fmt%d", (unsigned long long)address, extent.width, extent.height,
                      int(image.info.pixel_format));
        images.emplace_back(&image, name);
        list += std::string(name) + " drawn by vs" + target.writers + "\n";
    }
    runtime.FlushBarriers();
    const vk::CommandBuffer cmdbuf = scheduler.CommandBuffer();
    for (const auto& [image, name] : images) {
        const u32 w = image->backing->image.image_ci.extent.width, h = image->backing->image.image_ci.extent.height;
        // depth: its depth aspect alone (four bytes a pixel for D32 and D32S8)
        const bool depth = image->aspect_mask & vk::ImageAspectFlagBits::eDepth ? true : false;
        const VkDeviceSize size = VkDeviceSize(w) * h * (depth ? 4 : vk::blockSize(image->info.pixel_format));
        for (u32 eye = 0; eye < 2; ++eye) {
            const VkBufferCreateInfo buffer_ci{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .size = size,
                .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            };
            const VmaAllocationCreateInfo alloc_ci{
                .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            };
            VkBuffer buffer{};
            VmaAllocation allocation{};
            VmaAllocationInfo info{};
            if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation, &info) !=
                VK_SUCCESS) {
                continue;
            }
            const vk::BufferImageCopy region{
                .imageSubresource = {depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor, 0,
                                     eye, 1},
                .imageExtent = {w, h, 1},
            };
            cmdbuf.copyImageToBuffer(image->GetImage(), vk::ImageLayout::eTransferSrcOptimal, buffer, region);
            const std::string file = (directory / (name + "_eye" + std::to_string(eye) + ".raw")).string();
            scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info, size,
                                              file] {
                vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
                if (FILE* f = std::fopen(file.c_str(), "wb")) {
                    std::fwrite(info.pMappedData, 1, size, f);
                    std::fclose(f);
                }
                vmaDestroyBuffer(allocator, buffer, allocation);
            });
        }
    }
    if (FILE* f = std::fopen((directory / "targets.txt").string().c_str(), "w")) {
        std::fputs(list.c_str(), f);
        std::fclose(f);
    }
    std::printf("VR: eye dump: %zu targets, both eyes, in %s\n", images.size(), directory.string().c_str());
    std::fflush(stdout);
    eye_dump_targets.clear();
}

// VR metering (DcVr::NoteMeter): every 4th quarter-size scene copy, its drawn rectangle of the left eye's layer is
// read back (R11G11B10, about 2 MB) and its mean log luminance taken over the whole and over the middle (MeterBox).
void Rasterizer::MeterCopy(VideoCore::ImageId id, s32 x, s32 y, u32 w, u32 h) {
    static u32 count = 0;
    if (count++ % 4 != 0) {
        return;
    }
    auto& image = texture_cache.GetImage(id);
    const auto& extent = image.backing->image.image_ci.extent;
    if (image.info.pixel_format != vk::Format::eB10G11R11UfloatPack32 || x < 0 || y < 0 || w < 16 || h < 16 ||
        u32(x) + w > extent.width || u32(y) + h > extent.height) {
        return;
    }
    const VkDeviceSize size = VkDeviceSize(w) * h * 4;
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
    };
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation, &info) != VK_SUCCESS) {
        return;
    }
    scheduler.EndRendering();
    runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferRead);
    runtime.FlushBarriers();
    const vk::BufferImageCopy region{
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .imageOffset = {x, y, 0},
        .imageExtent = {w, h, 1},
    };
    scheduler.CommandBuffer().copyImageToBuffer(image.GetImage(), vk::ImageLayout::eTransferSrcOptimal, buffer,
                                                region);
    float box[4];
    DcVr::MeterBox(box);
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info, w, h,
                                      bx0 = u32(box[0] * float(w)), bx1 = u32(box[1] * float(w)),
                                      by0 = u32(box[2] * float(h)), by1 = u32(box[3] * float(h))] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        const u32* texels = static_cast<const u32*>(info.pMappedData);
        // B10G11R11: R in bits 0-10 (6-bit mantissa), G 11-21, B 22-31 (5-bit); every 2nd texel each way
        const auto unpack = [](u32 v, u32 mbits) {
            const u32 e = v >> mbits, m = v & ((1u << mbits) - 1);
            return e == 0 ? std::ldexp(float(m) / float(1u << mbits), -14)
                          : std::ldexp(1.0f + float(m) / float(1u << mbits), int(e) - 15);
        };
        double full = 0.0, middle = 0.0;
        u32 full_n = 0, middle_n = 0;
        for (u32 j = 0; j < h; j += 2) {
            for (u32 i = 0; i < w; i += 2) {
                const u32 v = texels[size_t(j) * w + i];
                const float lum = 0.2126f * unpack(v & 0x7ff, 6) + 0.7152f * unpack((v >> 11) & 0x7ff, 6) +
                                  0.0722f * unpack(v >> 22, 5);
                const double l = std::log(std::max(lum, 1e-4f));
                full += l, ++full_n;
                if (i >= bx0 && i < bx1 && j >= by0 && j < by1) {
                    middle += l, ++middle_n;
                }
            }
        }
        if (full_n && middle_n > 16) {
            DcVr::NoteMeter(full / full_n, middle / middle_n);
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
}

void Rasterizer::DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                            bool is_indexed, u32 index_offset) {
    buffer_cache.ApplyQueuedStores(); // guest stores emulated since the last recording
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    FlushBeforeDraw(); // on the thread that records (stage B with the two-stage pipe)
    const auto& regs = Regs();
    // the pass copying a finished frame to a display buffer; the previous draw's
    // target is that frame.
    const bool display_draw =
        regs.color_buffers[0] && FrameCapture::IsDisplayBuffer(regs.color_buffers[0].Address());
    if (display_draw) {
        // Frame generation: the first display draw is the game's scene composite; the picture
        // before the UI is the display buffer once it is done, at the start of the second.
        if (!fg_in_display) {
            fg_display_draws = 0;
        }
        ++fg_display_draws;
        if (fg_display_draws == 2 && DcSettings::Get().frame_gen != DcSettings::FrameGenOff) {
            fg_capture_pending = true;
        }
        if (fg_display_draws == 2 && DcVr::HudLayer()) {
            vr_hud_pending = true; // VR: the HUD starts here (after any scene overlays)
        }
        // HDR output: the first display draw after a 3D scene is its composite; the next one
        // starts the UI, and the display buffer before it is the picture before the UI.
        if (DcSettings::Get().hdr_output.load(std::memory_order_relaxed)) {
            const VAddr address = regs.color_buffers[0].Address();
            if (hdr_scene) {
                hdr_scene = false;
                hdr_capture_next = true;
                hdr_scene_image = {};
                hdr_scene_upscaled = false;
                InvalidateHdrHudless(address);
            } else if (hdr_capture_next) {
                hdr_capture_next = false;
                hdr_capture_pending = true;
            }
        }
        fg_in_display = true;
    } else {
        fg_in_display = false;
        vr_hud_pending = false;
    }
    // Several draws target the display buffer in one game frame (scene composite, then UI).
    // Advance temporal state only once, at the first display draw that closes the scene.
    const bool frame_display = display_draw && fg_display_draws == 1;
    if (frame_display) {
        // The frame counter also drives the mirror update rate: it must not depend on the upscaler.
        NoteFrameStart();
        vr_ffr_scene = false;
        drive_aa->NextFrame();
        if (camera_motion->Enabled()) {
            scene_started = false;
            camera_motion->OnDisplayPass(cb_descs[0].first);
            if (upscaler->OnFrameStart()) {
                object_motion->InvalidateHistory();
                camera_motion->InvalidateHistory();
            }
            camera_motion->SetJitter(drive_aa->Active() ? drive_aa->Jitter()
                                                        : (upscaler->Active() ? upscaler->Jitter()
                                                                              : std::array<float, 2>{}));
            static const char* scene_debug = DC_DIAGNOSTIC_ENV("DC_SCENE_DEBUG");
            scene_debug_frame = scene_debug && std::remove(scene_debug) == 0;
            scene_targets->debug = scene_debug_frame;
        }
    }
    if (DcVr::DrawTrace()) {
        static VrDrawTrace trace;
        const bool color = bool(regs.color_buffers[0]);
        trace.Draw(pipeline, regs.num_indices, display_draw, frame_display, fg_display_draws,
                   color ? regs.color_buffers[0].Pitch() : regs.depth_buffer.Pitch(),
                   color ? regs.color_buffers[0].Height() : regs.depth_buffer.Height(), color,
                   std::array<float, 4>{regs.viewports[0].xscale, regs.viewports[0].xoffset,
                                        regs.viewports[0].yscale, regs.viewports[0].yoffset}.data());
    }
    {
        const Shader::Info* fragment = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (DcVr::HiddenShader(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                               fragment ? fragment->pgm_hash : 0)) {
            return; // VR diagnostics: hide_shader
        }
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && DcVr::HiddenTarget(regs.color_buffers[cb].Address())) {
                return; // VR diagnostics: hide_target
            }
        }
    }
    // VR: the game's glow, made by vs 611c6f6a and added over the picture by the composite (vs 8d52ab95, the first
    // display draw), is scaled just before the composite reads it
    const u64 draw_vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
    if (draw_vs == 0x8d52ab95) {
        VrScaleGlow();
    } else if (frame_display) {
        vr_glow = {};
    }
    bind_prepared = used_prepared;
    motion_draw = pipeline->GetGraphicsKey().motion_vectors;
    motion_geometry = 0;

    {
        DcStats::PhaseTimer timer{DcStats::phase_ns[2]};
        PrepareRenderState(pipeline);
    }
    if (draw_vs == 0x611c6f6a && cb_descs[0].first && DcVr::GlowScale() < 1.0f) {
        vr_glow = cb_descs[0].first;
        vr_glow_uid = texture_cache.GetImage(vr_glow).image_uid;
    }
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first,
                         UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2));
    }
    const PreparedDraw* draw_prepared = bind_prepared;
    // vertex and index buffers are resolved while the helper binds textures (their
    // commands are recorded after BeginRendering, as before).
    draw_inputs = {pipeline, draw_prepared, index_offset, is_indexed, true, false};
    bool bound;
    {
        DcStats::PhaseTimer timer{DcStats::phase_ns[3]};
        AuditNames(pipeline); // VR audit
        bound = BindResources(pipeline);
    }
    bind_prepared = nullptr; // indirect draws and dispatches bind without prepared sharps
    const bool inputs_resolved = draw_inputs.resolved;
    draw_inputs.pending = false;
    if (!bound) {
        return;
    }
    if (hdr_capture_pending) {
        hdr_capture_pending = false;
        CaptureHdrHudless(cb_descs[0].first, regs.color_buffers[0].Address());
    }
    if (vr_hud_pending && !DcVr::SceneOverlay(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash)) {
        // VR: the first HUD draw: the scene is copied out and the display buffer cleared, so the HUD draws alone
        vr_hud_pending = false;
        if (eye_dump_armed) {
            eye_dump_armed = false;
            DumpEyeTargets(eye_dump_step);
            // dump_each: the next frame with the next shader of the list hidden alone
            const u64 next = DcVr::DumpHide(eye_dump_step + 1);
            DcVr::SetSoloHide(next);
            if (next) {
                ++eye_dump_step;
                eye_dump_armed = true;
                eye_dump_targets.clear();
            }
        }
        if (!eye_dump_armed && DcVr::EyeDump()) {
            eye_dump_armed = true;
            eye_dump_step = 0;
            DcVr::DumpHide(0);
            eye_dump_targets.clear();
        }
        const VideoCore::ImageId scene_depth = std::exchange(vr_depth, VideoCore::ImageId{});
        vr_depth_area = 0;
        if (DcVr::SceneDrawn() && cb_descs[0].first) {
            auto& display = texture_cache.GetImage(cb_descs[0].first);
            scheduler.EndRendering();
            runtime.Transit(&display, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite);
            VideoCore::Image* depth = scene_depth ? &texture_cache.GetImage(scene_depth) : nullptr;
            if (depth) {
                runtime.Transit(depth, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                                vk::AccessFlagBits2::eTransferRead);
            }
            runtime.FlushBarriers();
            DcVr::TakeScene(VkCommandBuffer(scheduler.CommandBuffer()), VkImage(display.GetImage()),
                            VkFormat(display.info.pixel_format), display.info.size.width,
                            display.info.size.height, depth ? VkImage(depth->GetImage()) : VK_NULL_HANDLE,
                            depth ? VkFormat(depth->info.pixel_format) : VK_FORMAT_UNDEFINED,
                            depth ? depth->info.size.width : 0, depth ? depth->info.size.height : 0,
                            Vr::Multiview::Stereo(display)); // VR multiview: the right eye's scene too
        }
    }
    std::optional<DcStats::PhaseTimer> phase;
    phase.emplace(DcStats::phase_ns[4]);
    const auto state = BeginRendering(pipeline);
    phase.emplace(DcStats::phase_ns[5]);
    if (fg_capture_pending) {
        fg_capture_pending = false;
        if (fg_depth) {
            const u64 display_address = regs.color_buffers[0].Address();
            upscaler->CaptureFrameGen(fg_depth, display_address);
            upscaler->CaptureHudless(cb_descs[0].first, display_address);
        }
        fg_depth = {};
        fg_depth_area = 0;
    }

    if (!inputs_resolved) {
        ResolveVertexBuffers(pipeline, draw_prepared);
        if (is_indexed) {
            ResolveIndexBuffer(index_offset);
        }
    }
    EmitVertexBuffers();
    if (is_indexed) {
        EmitIndexBuffer();
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    // screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    {
        // DC_RT_STATS=1: how much geometry the scene's G-buffer draws carry per second (what a ray tracing
        // acceleration structure would have to hold). Only counts; nothing is captured.
        static const bool rt_stats = std::getenv("DC_RT_STATS") != nullptr;
        static u64 draws = 0, triangles = 0, instanced = 0, indexed = 0, frames = 0;
        static auto window_start = std::chrono::steady_clock::now();
        if (rt_stats && frame_display) {
            ++frames;
        }
        if (rt_stats && motion_draw) {
            ++draws;
            indexed += is_indexed ? 1 : 0;
            instanced += regs.num_instances.NumInstances() > 1 ? 1 : 0;
            triangles += u64(regs.num_indices) / 3 * regs.num_instances.NumInstances();
            const auto now = std::chrono::steady_clock::now();
            if (now - window_start >= std::chrono::seconds(5)) {
                const u64 f = frames ? frames : 1;
                std::printf("RT stats: per frame %llu G-buffer draws (%llu indexed, %llu instanced), %llu triangles\n",
                            (unsigned long long)(draws / f), (unsigned long long)(indexed / f),
                            (unsigned long long)(instanced / f), (unsigned long long)(triangles / f));
                draws = triangles = instanced = indexed = frames = 0;
                window_start = now;
            }
        }
    }
    if (motion_draw && motion_geometry) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto [base_vertex, first_instance] =
            GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
        const u32 index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
        const VAddr index_address = is_indexed
            ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size : 0;
        // Vehicle parts keep broad history. Other draws retain the original
        // palette-only gate before scanning long index lists.
        const auto* motion_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const bool vehicle_motion = motion_ps && VehicleMotionScope::VehicleProgram(motion_ps->pgm_hash);
        static const bool force_all_motion =
            VehicleMotionScope::ExplicitAll(std::getenv("DC_OBJECT_MOTION_ALL"));
        bool gated = !VehicleMotionScope::Broad(vehicle_motion, force_all_motion);
        u64 motion_state = 0;
        for (const auto& resource : vs.buffers) {
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || buffer.GetStride() != 16) continue;
            const auto role = Motion::ClassifyBuffer(size);
            if (role == Motion::BufferRole::Skeleton) {
                gated = false;
                break;
            }
            const VAddr address = buffer.base_address;
            if ((role == Motion::BufferRole::SmallSkeleton ||
                 VehicleMotionScope::HashModelState(vehicle_motion, size)) &&
                memory->IsValidGpuMapping(address, 0) &&
                memory->ClampRangeSize(address, size) == size) {
                motion_state = XXH3_64bits_withSeed(reinterpret_cast<const void*>(address), size,
                                                  motion_state);
            }
        }
        push_data.motion_param = 0;
        if (!gated || object_motion->Moving({.shader = vs.pgm_hash,
                                             .geometry = motion_geometry,
                                             .indices = index_address,
                                             .index_count = regs.num_indices,
                                             .instances = regs.num_instances.NumInstances(),
                                             .first_instance = first_instance},
                                            motion_state)) {
            Motion::VertexRange range{base_vertex, regs.num_indices};
            u64 topology = 0;
            if (is_indexed) {
                range = {};
                const u64 bytes = u64(regs.num_indices) * index_size;
                if (index_address && memory->IsValidGpuMapping(index_address, 0) &&
                    memory->ClampRangeSize(index_address, bytes) == bytes) {
                    const bool restart = regs.enable_primitive_restart != 0;
                    const u32 count = regs.num_indices;
                    const auto scanned = object_motion->IndexRange(
                        {index_address, count, index_size, s32(base_vertex), restart}, [&] {
                            const auto* data = reinterpret_cast<const void*>(index_address);
                            const auto scan_range =
                                index_size == 2
                                    ? Motion::IndexedRange(
                                          std::span(static_cast<const u16*>(data), count),
                                          s32(base_vertex), restart)
                                    : Motion::IndexedRange(
                                          std::span(static_cast<const u32*>(data), count),
                                          s32(base_vertex), restart);
                            return Motion::IndexRangeCache::Result{scan_range,
                                                                   XXH3_64bits(data, bytes)};
                        });
                    range = scanned.range;
                    topology = scanned.topology;
                }
            }
            push_data.motion_param = object_motion->PrepareDraw({
                .shader = vs.pgm_hash,
                .geometry = motion_geometry,
                .indices = index_address,
                .topology = topology,
                .index_count = regs.num_indices,
                .instances = regs.num_instances.NumInstances(),
                .first_instance = first_instance,
                .vertices = range,
            });
        }
    }
    pipeline->BindResources(
        std::span<vk::WriteDescriptorSet>{set_writes.data(), set_write_index}, push_data);
    // jitter geometry drawn with the scene depth, not full-screen passes (a shifted
    // full-screen quad leaves an edge column unwritten).
    draw_jitter = {};
    if (drive_aa->Active() && db_desc.first && db_desc.first == fg_depth &&
        (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
        draw_jitter = drive_aa->Jitter();
    } else if (upscaler->Active() && db_desc.first && db_desc.first == camera_motion->Depth() &&
               (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
        draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed);
    MarkPass(pipeline, state);
    scheduler.BeginRendering(state);
    if (PassStats::Shapes()) {
        const auto& sc = scheduler.GetDynamicState().scissors;
        if (!sc.empty()) {
            PassStats::Scissor(state.width, state.height, sc[0].offset.x, sc[0].offset.y, sc[0].extent.width,
                               sc[0].extent.height);
        }
    }

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const vk::Pipeline handle = pipeline->Handle();
    // a replayed rect list draws two triangles (six vertices) per rect of three.
    const u32 num_indices = pipeline->IsRectReplay() ? regs.num_indices / 3 * 6 : regs.num_indices;
    const u32 num_instances = regs.num_instances.NumInstances();
    const u32 first_vertex = vertex_offset;
    const u32 first_instance = instance_offset;
    // The number DcRecent::Draw below gives this draw; the GPU writes it when its command processor gets here.
    const vk::Buffer crumb_handle = DC_DIAGNOSTICS && DcRecent::crumb ? crumb_buffer->Handle() : vk::Buffer{};
    const u32 crumb = DC_DIAGNOSTICS ? DcRecent::next.load(std::memory_order_relaxed) + 1 : 0;
    PassStats::Add(PassStats::Get().draws);
    PassStats::Add(PassStats::Get().draws_total);
    if (PassStats::Shapes() && regs.primitive_type == AmdGpu::PrimitiveType::RectList) {
        const auto* ps_info = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const auto& rs = scheduler.GetRenderState();
        PassStats::Rect({vs_info.pgm_hash, ps_info ? ps_info->pgm_hash : 0, num_indices, num_instances,
                         fetch_shader ? u32(fetch_shader->attributes.size()) : 0u, is_indexed ? 1u : 0u,
                         PassStats::Get().draws_total.load() == PassStats::Get().pass_start.load() + 1 ? 1u : 0u, rs.width,
                         rs.height});
    }
    const vk::Pipeline vr_handle = Vr::Multiview::Variant(handle, state.view_mask); // VR multiview: both eyes
    const bool bind_pipe = scheduler.ShouldBindGraphicsPipeline(vr_handle);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (bind_pipe) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, vr_handle);
        }
        if (is_indexed) {
            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex), first_instance);
        } else {
            cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
        }
        if (crumb_handle) {
            cmdbuf.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, crumb_handle, 0, crumb);
        }
    });
    {
        const auto* recent_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        DcRecent::Draw(vs_info.pgm_hash, recent_ps ? recent_ps->pgm_hash : 0, num_indices, num_instances);
    }
    if (FrameCapture::Active()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        FrameCapture::Draw(vs_info.pgm_hash, ps ? ps->pgm_hash : 0, num_indices, num_instances);
        {
            std::string line = fmt::format("\n  draw vs {:08x} ps {:08x} idx {} inst {} z {}{} attrs",
                                           u32(vs_info.pgm_hash), u32(ps ? ps->pgm_hash : 0), num_indices,
                                           num_instances, u32(regs.depth_control.depth_enable),
                                           u32(regs.depth_control.depth_write_enable));
            if (fetch_shader) {
                for (const auto& at : fetch_shader->attributes) {
                    line += fmt::format(" [s{} n{} df{} nf{} i{}]", at.semantic, at.num_elements, at.data_format,
                                        at.num_format, at.instance_data);
                }
            }
            FrameCapture::Note(line.c_str());
        }
        if (const auto& bc = regs.blend_control[0]; bc.enable && regs.color_buffers[0]) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  blend ps %08x idx %u: src %u dst %u func %u z %u%u",
                          u32(ps ? ps->pgm_hash : 0), num_indices, u32(bc.color_src_factor),
                          u32(bc.color_dst_factor), u32(bc.color_func),
                          u32(regs.depth_control.depth_enable),
                          u32(regs.depth_control.depth_write_enable));
            FrameCapture::Note(note);
        }
    }
    DebugState.IncDrawCall();
    // VR: the game's quarter-size copy of the lit scene (ps 0d240764, the exposure's and the glow's source) is read for
    // metering the middle of the eye (vr.ini meter_middle)
    if (DcVr::MeterWanted() && cb_descs[0].first) {
        const auto* meter_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (meter_ps && meter_ps->pgm_hash == 0x0d240764) {
            const auto& vp = regs.viewports[0];
            MeterCopy(cb_descs[0].first, s32(vp.xoffset - vp.xscale), s32(vp.yoffset + vp.yscale),
                      u32(std::fabs(vp.xscale) * 2.0f + 0.5f), u32(std::fabs(vp.yscale) * 2.0f + 0.5f));
        }
    }

    ResetBindings(false);
    phase.emplace(DcStats::phase_ns[6]);
    scheduler.KickRecording();
    FlushLongBatch();
}

// Submits the open command buffer once it holds DC_FLUSH_DRAWS draws (0: only at the usual points). The GPU then
// starts on the first draws of a frame while the rest are still recorded, and a guest readback waits for the last
// batch only, not for the whole frame recorded so far.
namespace {
// The UNORM format of an 8-bit display buffer (the HDR pass compares sRGB encoded values), or
// undefined for other formats.
vk::Format HdrHudlessViewFormat(vk::Format format) {
    switch (format) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
        return vk::Format::eR8G8B8A8Unorm;
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
        return vk::Format::eB8G8R8A8Unorm;
    default:
        return vk::Format::eUndefined;
    }
}
} // namespace

void Rasterizer::InvalidateHdrHudless(VAddr address) {
    for (auto& copy : hdr_hudless) {
        if (copy.address == address) {
            copy.valid = false;
            copy.scene_valid = false;
        }
    }
}

void Rasterizer::CaptureHdrHudless(VideoCore::ImageId display, VAddr address) {
    if (!display) {
        return;
    }
    auto& image = texture_cache.GetImage(display);
    const vk::Format view_format = HdrHudlessViewFormat(image.info.pixel_format);
    const u32 w = image.info.size.width, h = image.info.size.height;
    if (view_format == vk::Format::eUndefined) {
        return;
    }
    HdrHudlessCopy* copy = nullptr;
    for (auto& c : hdr_hudless) {
        if (c.address == address) {
            copy = &c;
        }
    }
    if (!copy) {
        copy = &hdr_hudless[hdr_hudless_next++ % hdr_hudless.size()];
        copy->address = address;
        copy->width = 0;
    }
    if (copy->width != w || copy->height != h || copy->format != image.info.pixel_format) {
        scheduler.WaitSubmitted();  // the presenter may still read the old one
        copy->view.reset();
        copy->image = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
        copy->image.Create(vk::ImageCreateInfo{
            .flags = vk::ImageCreateFlagBits::eMutableFormat,
            .imageType = vk::ImageType::e2D,
            .format = image.info.pixel_format,
            .extent = {w, h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        copy->view = Check(instance.GetDevice().createImageViewUnique({
            .image = vk::Image(copy->image),
            .viewType = vk::ImageViewType::e2D,
            .format = view_format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        copy->width = w;
        copy->height = h;
        copy->format = image.info.pixel_format;
    }
    scheduler.EndRendering();
    runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::PipelineStageFlags2 src,
                             vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst,
                             vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src,
            .srcAccessMask = src_access,
            .dstStageMask = dst,
            .dstAccessMask = dst_access,
            .oldLayout = from,
            .newLayout = to,
            .image = vk::Image(copy->image),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
            vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmdbuf.copyImage(image.GetImage(), vk::ImageLayout::eTransferSrcOptimal, vk::Image(copy->image),
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageCopy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                   .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                   .extent = {w, h, 1}});
    barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead);
    copy->valid = true;

    // The scene before tone mapping: DriveAA's upscaled picture (General) or the game's image.
    vk::Image scene_source{};
    vk::Format scene_format{};
    u32 sw = 0, sh = 0;
    if (hdr_scene_upscaled && drive_aa->UpscaledResult(scene_source, sw, sh)) {
        scene_format = vk::Format::eR16G16B16A16Sfloat;
        const vk::MemoryBarrier2 written{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    } else if (hdr_scene_image) {
        auto& scene = texture_cache.GetImage(hdr_scene_image);
        runtime.Transit(&scene, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eTransfer,
                        vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
        scene_source = scene.GetImage();
        scene_format = scene.info.pixel_format;
        sw = scene.info.size.width;
        sh = scene.info.size.height;
    }
    copy->scene_valid = false;
    if (!scene_source) {
        return;
    }
    if (copy->scene_width != sw || copy->scene_height != sh || copy->scene_format != scene_format) {
        scheduler.WaitSubmitted();
        copy->scene_view.reset();
        copy->scene = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
        copy->scene.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = scene_format,
            .extent = {sw, sh, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        copy->scene_view = Check(instance.GetDevice().createImageViewUnique({
            .image = vk::Image(copy->scene),
            .viewType = vk::ImageViewType::e2D,
            .format = scene_format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        copy->scene_width = sw;
        copy->scene_height = sh;
        copy->scene_format = scene_format;
    }
    const auto scene_barrier = [&](vk::ImageLayout from, vk::ImageLayout to,
                                   vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                                   vk::PipelineStageFlags2 dst, vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src,
            .srcAccessMask = src_access,
            .dstStageMask = dst,
            .dstAccessMask = dst_access,
            .oldLayout = from,
            .newLayout = to,
            .image = vk::Image(copy->scene),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    scene_barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                  vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead,
                  vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmdbuf.copyImage(scene_source, vk::ImageLayout::eGeneral, vk::Image(copy->scene),
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageCopy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                   .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                   .extent = {sw, sh, 1}});
    scene_barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                  vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                  vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead);
    copy->scene_valid = true;
    static bool reported = false;
    if (!reported) {
        reported = true;
        std::printf("HDR: the picture before the UI, %ux%u %s; the scene, %ux%u %s%s\n", w, h,
                    vk::to_string(image.info.pixel_format).c_str(), sw, sh,
                    vk::to_string(scene_format).c_str(), hdr_scene_upscaled ? " (upscaled)" : "");
    }
}

vk::ImageView Rasterizer::HdrScene(VAddr address) const {
    for (const auto& copy : hdr_hudless) {
        if (copy.address == address && copy.valid && copy.scene_valid && copy.scene_view) {
            return *copy.scene_view;
        }
    }
    return {};
}

vk::ImageView Rasterizer::HdrHudless(VAddr address) const {
    for (const auto& copy : hdr_hudless) {
        if (copy.address == address && copy.valid && copy.view) {
            return *copy.view;
        }
    }
    return {};
}

void Rasterizer::FlushLongBatch() {
    static const u32 interval = [] {
        const char* env = std::getenv("DC_FLUSH_DRAWS");
#ifdef __linux__
        const long def = 512;
#else
        const long def = 96;
#endif
        const long v = env ? std::atol(env) : def;
        return v <= 0 ? 0u : u32(std::max<long>(v, 64));
    }();
    // on stage B too: while packets are in flight it owns the scheduler (two-stage pipe). Skipped there
    // before, the pipe lost the 96-draw batching and the guest waited twice as long for readbacks.
    if (!interval) {
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    if (tick != batch_tick) {
        batch_tick = tick;
        batch_draws = 0;
    }
    ++batch_draws;
    // on a tile-based GPU (Apple, through MoltenVK) a submit ends the open render pass and the next
    // draw reloads its attachments. A due flush waits for a draw with other render targets (FlushBeforeDraw,
    // before that draw records anything) unless it runs far past the interval.
    if (batch_draws >= interval) {
        if (DeferFlushInPass() && scheduler.IsRenderingAny() && batch_draws < interval * 8) {
            held_targets = TargetsKey();
            flush_held = true;
            return;
        }
        flush_held = false;
        batch_draws = 0;
        scheduler.Flush();
        batch_tick = scheduler.CurrentTick();
    }
}

bool Rasterizer::DeferFlushInPass() const {
    static const bool defer = [this] {
        const char* env = std::getenv("DC_FLUSH_IN_PASS");
        if (env && *env) return *env == '0';
#ifdef __linux__
        return true;
#else
        return instance.GetDriverID() == vk::DriverId::eMoltenvk;
#endif
    }();
    return defer;
}

u64 Rasterizer::TargetsKey() const {
    // The render targets in the registers: a cheap guess at whether the next draw keeps the open pass.
    const auto& regs = Regs();
    u64 key = u64(regs.depth_buffer.DepthAddress()) * 0x9E3779B97F4A7C15ull;
    for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
        key = (key ^ u64(regs.color_buffers[i].Address())) * 0x100000001B3ull;
    }
    return key;
}

void Rasterizer::FlushBeforeDraw() {
    // A flush FlushLongBatch held back goes before a draw whose targets differ (it begins another pass), or once
    // the open pass has ended some other way; nothing of the draw is recorded yet.
    if (!flush_held) return;
    if (scheduler.CurrentTick() != batch_tick) {
        flush_held = false; // something else submitted meanwhile
        return;
    }
    if (scheduler.IsRenderingAny() && TargetsKey() == held_targets) return;
    flush_held = false;
    batch_draws = 0;
    scheduler.Flush();
    batch_tick = scheduler.CurrentTick();
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    if (SkipMirrorDraw(Regs())) {
        return;
    }
    // like direct draws, handed to the recording thread after the pipeline selection
    // (else the GPU thread waited here for a whole frame of queued draws).
    const bool pipelined = UseDrawPipe() && FilterDrawPasses() &&
                           !DcToggle::Disabled(DcToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }
    WaitQueuedMemoryWrites();

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
        .is_indirect = true,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }
    const IndirectDraw indirect = {arg_address + offset, count_address, stride, max_count};
    if (pipelined) {
        PostDraw(pipeline, nullptr, is_indexed, 0, nullptr, &indirect);
        return;
    }
    DrawIndirectRecord(pipeline, is_indexed, indirect);
}

void Rasterizer::DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                                    const IndirectDraw& indirect) {
    buffer_cache.ApplyQueuedStores(); // guest stores emulated before this work
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    const VAddr count_address = indirect.count;
    const u32 stride = indirect.stride;
    const u32 max_count = indirect.max_count;

    // Indirect arguments may be GPU-written: leave these draws on camera fallback.
    motion_draw = false;
    motion_geometry = 0;
    PrepareRenderState(pipeline);
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first,
                         UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2));
    }
    AuditNames(pipeline); // VR audit
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(indirect.args, stride * max_count, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    // screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    pipeline->BindResources(
        std::span<vk::WriteDescriptorSet>{set_writes.data(), set_write_index}, push_data);
    draw_jitter = {};
    if (drive_aa->Active() && db_desc.first && db_desc.first == fg_depth) {
        draw_jitter = drive_aa->Jitter();
    } else if (upscaler->Active() && db_desc.first && db_desc.first == camera_motion->Depth()) {
        draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed);
    MarkPass(pipeline, state);
    scheduler.BeginRendering(state);
    if (PassStats::Shapes()) {
        const auto& sc = scheduler.GetDynamicState().scissors;
        if (!sc.empty()) {
            PassStats::Scissor(state.width, state.height, sc[0].offset.x, sc[0].offset.y, sc[0].extent.width,
                               sc[0].extent.height);
        }
    }

    ASSERT(stride == (is_indexed ? sizeof(VkDrawIndexedIndirectCommand)
                                 : sizeof(VkDrawIndirectCommand)));
    const vk::Pipeline handle = pipeline->Handle();
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const vk::Buffer counts = count_address != 0 ? count_buffer->Handle() : vk::Buffer{};
    const u64 counts_offset = count_address != 0 ? count_offset : 0;
    const vk::Pipeline vr_handle = Vr::Multiview::Variant(handle, state.view_mask); // VR multiview: both eyes
    const bool bind_pipe = scheduler.ShouldBindGraphicsPipeline(vr_handle);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (bind_pipe) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, vr_handle);
        }
        if (is_indexed) {
            if (counts) {
                cmdbuf.drawIndexedIndirectCount(args, args_offset, counts, counts_offset, max_count,
                                                stride);
            } else {
                cmdbuf.drawIndexedIndirect(args, args_offset, max_count, stride);
            }
        } else if (counts) {
            cmdbuf.drawIndirectCount(args, args_offset, counts, counts_offset, max_count, stride);
        } else {
            cmdbuf.drawIndirect(args, args_offset, max_count, stride);
        }
    });
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    if constexpr (DC_DIAGNOSTICS) DcStats::dispatches.fetch_add(1, std::memory_order_relaxed);
    // like draws, handed to the draw recording thread after the pipeline selection.
    const bool pipelined = UseDrawPipe() && !DcToggle::Disabled(DcToggle::PipelinedDispatch);
    if (!pipelined) {
        DrainDrawPipe();
    }
    WaitQueuedMemoryWrites();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        PostDraw(pipeline, nullptr, false, 0, &CsRegs());
        return;
    }
    DispatchRecord(pipeline);
}

void Rasterizer::DispatchRecord(const ComputePipeline* pipeline) {
    buffer_cache.ApplyQueuedStores();
    fg_in_display = false;
    FrameCapture::Poll();
    gbuffer_draw = false;
    skip_mirror_dispatch = false;

    scheduler.PopPendingOperations();

    const auto& cs_program = CsRegs();

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (DcQuarantine::Contains(cs.pgm_hash)) {
        return;
    }
    // After the resource binding: its transfers (image uploads, downloads) mark themselves.
    const auto mark = [&] {
        if (auto* profiler = GpuProfiler::Get()) {
            profiler->Mark(cs.pgm_hash ^ 0xD15Aull, [&] {
                return fmt::format("dispatch cs {:016x} ({}x{}x{} groups)", cs.pgm_hash,
                                   cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
            });
        }
    };
    if (upscaler->Enabled()) {
        upscaler->OnDispatch(cs.pgm_hash);
    }
    if (ExecuteShaderHLE(cs, Regs(), cs_program, *this)) {
        return;
    }

    // The game's light culling reads the depth tile bounds (HTILE). Depth here is a plain image, so
    // that memory is never written: hand the shader expanded tiles that cover the full depth range,
    // so no light is dropped or kept by mistake.
    {
        static const bool fill_htile = [] {
            const char* env = std::getenv("DC_HTILE_FILL");
            return env && std::atoi(env) != 0;  // off unless DC_HTILE_FILL=1: it ran and changed nothing visible
        }();
        if (fill_htile) {
            static struct {
                VAddr address;
                u32 bytes;
                u64 frame;
            } done[16];
            const u64 frame = DcStats::gpu_frames.load(std::memory_order_relaxed);
            for (const auto& desc : cs.buffers) {
                if (desc.IsSpecial() || desc.is_written) {
                    continue;
                }
                const auto sharp = desc.GetSharp(cs);
                const VAddr address = sharp.base_address;
                const auto meta = texture_cache.IsMeta(address);
                if (!meta || *meta != VideoCore::TextureCache::MetaType::HTile) {
                    continue;
                }
                const u32 bytes = sharp.GetSize() & ~3u;
                if (!bytes || bytes >= (64u << 20)) {
                    continue;
                }
                bool fresh = false;
                for (auto& d : done) {
                    if (d.address == address && d.bytes == bytes) {
                        fresh = d.frame != frame;
                        d.frame = frame;
                        goto found;
                    }
                }
                {
                    static u32 next;
                    auto& d = done[next++ % 16];
                    d = {address, bytes, frame};
                    fresh = true;
                }
            found:
                if (fresh) {
                    FillBuffer(address, bytes, 0xFFFC000Fu, false);
                    static u32 logged;
                    if (logged++ < 4) {
                        LOG_WARNING(Render_Vulkan, "HTILE read by a compute shader: filled {:#x} ({} bytes)",
                                 address, bytes);
                    }
                }
            }
        }
    }

    Vr::Multiview::SetDrawHash(cs.pgm_hash); // VR audit
    Vr::Multiview::SetDispatchHash(cs.pgm_hash); // VR multiview: the computes that run per eye (EyeCompute)
    if (!BindResources(pipeline)) {
        return;
    }
    if (skip_mirror_dispatch) {
        skip_mirror_dispatch = false;
        if constexpr (DC_DIAGNOSTICS) DcStats::mirror_dispatch_skipped.fetch_add(1, std::memory_order_relaxed);
        ResetBindings(true);
        return;
    }
    // vr.ini game_taa = 0: the game's temporal anti-aliasing (its resolve, cs 0x403f86d4: the lit HDR picture in,
    // the anti-aliased one out) gives the picture as drawn: a copy of its input into its output. Variants that write
    // anything else (the menu cameras' masks for later passes) still run. FSR and DLSS replace the result anyway.
    // The resolve is known as DriveAA knows it (OnTaa below): 6 to 8 images, the lit HDR picture first, the G-buffer's
    // RGBA8, depth (R32) and its history last (R32); the hash is only DCPort's.
    const auto taa_format = [&](u32 i) { return texture_cache.GetImage(bound_images[i]).info.pixel_format; };
    const bool taa_pass = bound_images.size() == cs.images.size() &&
                          (cs.pgm_hash == 0x403f86d4 ||
                           (cs.images.size() >= 6 && cs.images.size() <= 8 &&
                            taa_format(0) == vk::Format::eB10G11R11UfloatPack32 &&
                            taa_format(1) == vk::Format::eR8G8B8A8Unorm && taa_format(2) == vk::Format::eR32Sfloat &&
                            taa_format(u32(cs.images.size()) - 1) == vk::Format::eR32Sfloat));
    if (taa_pass) {
        vr_ffr_scene = false; // VR foveated rendering: the scene is done
    }
    if (!drive_aa->Active() && DcVr::GameTaaOff() && taa_pass) {
        const auto& format = taa_format;
        constexpr auto hdr = vk::Format::eB10G11R11UfloatPack32;
        u32 out = 0, written_hdr = 0, written_other = 0;
        std::string list;
        for (u32 i = 0; i < cs.images.size(); ++i) {
            if (cs.images[i].is_written) {
                ++(format(i) == hdr ? written_hdr : written_other);
            }
            if (cs.images[i].is_written && format(i) == hdr && !out) {
                out = i;
            }
            list += fmt::format(" [{} {}]", vk::to_string(format(i)), cs.images[i].is_written ? "written" : "read");
        }
        // one HDR picture out, nothing else but R32 (its depth history): the masks of the menu cameras' variants are
        // for later passes, those run
        bool masks = false;
        for (u32 i = 0; i < cs.images.size(); ++i) {
            masks |= cs.images[i].is_written && format(i) != hdr && format(i) != vk::Format::eR32Sfloat;
        }
        const bool leave_out = out && written_hdr == 1 && !masks;
        static std::mutex told_mutex;
        static std::set<std::string> told;
        {
            std::scoped_lock lock{told_mutex};
            if (told.insert(list).second) {
                std::printf("Anti-aliasing: the game's TAA, cs %#llx (%zu images:%s)%s\n",
                            (unsigned long long)cs.pgm_hash, cs.images.size(), list.c_str(),
                            leave_out ? ": left out" : ": kept (it makes masks for later passes)");
                std::fflush(stdout);
            }
        }
        if (leave_out) {
            auto& src = texture_cache.GetImage(bound_images[0]);
            auto& dst = texture_cache.GetImage(bound_images[out]);
            const auto& src_ci = src.backing->image.image_ci;
            const auto& dst_ci = dst.backing->image.image_ci;
            if (src_ci.extent == dst_ci.extent) {
                static std::atomic_flag told = ATOMIC_FLAG_INIT;
                if (!told.test_and_set()) {
                    std::printf("Anti-aliasing: the game's TAA is off (game_taa = 0): the frame goes on as drawn\n");
                }
                scheduler.EndRendering();
                runtime.Transit(&src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                                vk::AccessFlagBits2::eTransferRead);
                runtime.Transit(&dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer,
                                vk::AccessFlagBits2::eTransferWrite);
                runtime.FlushBarriers();
                const u32 layers = std::min(src_ci.arrayLayers, dst_ci.arrayLayers); // VR multiview: both eyes
                const vk::ImageCopy region{
                    .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, layers},
                    .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, layers},
                    .extent = src_ci.extent,
                };
                scheduler.Record([from = src.GetImage(), to = dst.GetImage(), region](vk::CommandBuffer cmdbuf) {
                    cmdbuf.copyImage(from, vk::ImageLayout::eTransferSrcOptimal, to,
                                     vk::ImageLayout::eTransferDstOptimal, region);
                });
                ResetBindings(true);
                return;
            }
        }
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    static const bool skip_dead_taa_enabled = [] {
        const char* env = std::getenv("DC_SKIP_DEAD_TAA");
        return !(env && env[0] == '0');
    }();

    // Dead TAA history copy: when DriveAA replaced a maskless 6-image TAA dispatch this frame,
    // the immediate history-copy dispatch writes only to the game's TAA history buffers that are
    // read solely by that skipped TAA shader.
    if (skip_dead_taa_enabled && dead_taa_output && drive_aa->Active() &&
        bound_images.size() == 4 && cs.images.size() == 4 &&
        std::ranges::none_of(cs.buffers, [](const auto& b) { return b.is_written; })) {
        bool reads_out = false;
        bool writes_hist_color = false;
        bool writes_hist_depth = false;
        bool writes_other = false;
        for (u32 i = 0; i < 4; ++i) {
            const auto id = bound_images[i];
            if (cs.images[i].is_written) {
                if (id == dead_taa_hist_color) {
                    writes_hist_color = true;
                } else if (id == dead_taa_hist_depth) {
                    writes_hist_depth = true;
                } else {
                    writes_other = true;
                }
            } else if (id == dead_taa_output) {
                reads_out = true;
            }
        }
        if (reads_out && writes_hist_color && writes_hist_depth && !writes_other) {
            dead_taa_output = {};
            dead_taa_hist_color = {};
            dead_taa_hist_depth = {};
            ResetBindings(true);
            return;
        }
    }

    // Detect the game's temporal anti-aliasing pass BEFORE dispatching it: when image_count == 6
    // (racing, no menu/fade masks written) and no other image or SSBO is written, DriveAA replaces
    // 100% of bound_images[out] without reading it, so the game's own TAA dispatch is dead work.
    bool matched_taa = false;
    bool skip_game_taa = false;
    u32 taa_out = 0;
    bool taa_dc_ok = false;
    DriveAA::DcInputs taa_dc_inputs{};
    if (drive_aa->Active() && fg_depth) {
        const auto format = [&](u32 i) {
            return texture_cache.GetImage(bound_images[i]).info.pixel_format;
        };
        constexpr auto hdr = vk::Format::eB10G11R11UfloatPack32;
        const u32 image_count = static_cast<u32>(bound_images.size());
        if ((image_count == 6 || image_count == 7 || image_count == 8) && cs.images.size() == image_count &&
            format(0) == hdr && format(1) == vk::Format::eR8G8B8A8Unorm &&
            format(2) == vk::Format::eR32Sfloat &&
            format(image_count - 1) == vk::Format::eR32Sfloat) {
            // Menu cameras use one or two R8 masks before the HDR result. The
            // eight-image variant appears across pre-race camera fade transitions.
            // Keep the game's dispatch when masks are present so later passes get them.
            const bool one_mask = image_count == 7;
            const bool two_masks = image_count == 8;
            const bool valid_mask = image_count == 6 ||
                (one_mask &&
                 (format(3) == vk::Format::eR8Srgb || format(3) == vk::Format::eR8Uint) &&
                 format(5) == hdr) ||
                (two_masks && format(3) == vk::Format::eR8Srgb && cs.images[3].is_written &&
                 format(4) == vk::Format::eR8Uint && !cs.images[4].is_written &&
                 format(6) == hdr);
            const u32 out = two_masks ? 5 : one_mask ? 4 :
                cs.images[3].is_written ? 3 : cs.images[4].is_written ? 4 : 0;
            if (valid_mask && out && cs.images[out].is_written && format(out) == hdr) {
                matched_taa = true;
                taa_out = out;
                if (cs.buffers.size() >= 3 &&
                    !cs.buffers[0].IsSpecial() && !cs.buffers[1].IsSpecial() && !cs.buffers[2].IsSpecial()) {
                    const u64 alignment = instance.StorageMinAlignment();
                    taa_dc_ok = true;
                    for (u32 b = 0; b < 3; ++b) {
                        const auto sharp = cs.buffers[b].GetSharp(cs);
                        const VAddr addr = sharp.base_address;
                        const u32 size = sharp.GetSize();
                        if (!addr || !size) {
                            taa_dc_ok = false;
                            break;
                        }
                        auto [buf, offset] = buffer_cache.ObtainBuffer(addr, size, false);
                        if (!buf) {
                            taa_dc_ok = false;
                            break;
                        }
                        const u64 offset_aligned = Common::AlignDown(offset, alignment);
                        const u64 adjust = offset - offset_aligned;
                        taa_dc_inputs.buffers[b] = {
                            .buffer = buf->Handle(),
                            .offset = offset_aligned,
                            .size = size + adjust,
                        };
                        taa_dc_inputs.dword_offsets[b] = static_cast<u32>(adjust / 4);
                    }
                    if (taa_dc_ok && memory->IsValidGpuMapping(cs.buffers[0].GetSharp(cs).base_address, 0)) {
                        const auto* f0 = reinterpret_cast<const float*>(cs.buffers[0].GetSharp(cs).base_address);
                        taa_dc_inputs.tan_half_fov_y = f0[93];
                    }
                }
                if (skip_dead_taa_enabled && image_count == 6 &&
                    std::ranges::none_of(cs.buffers, [](const auto& b) { return b.is_written; })) {
                    bool only_out_written = true;
                    for (u32 i = 0; i < image_count; ++i) {
                        if (i != out && cs.images[i].is_written) {
                            only_out_written = false;
                            break;
                        }
                    }
                    if (only_out_written &&
                        drive_aa->WillReplaceTaa(bound_images[0], fg_depth, bound_images[out], taa_dc_ok)) {
                        skip_game_taa = true;
                    }
                }
            }
        }
    }

    scheduler.EndRendering();
    if (!skip_game_taa) {
        mark();
        pipeline->BindResources(
            std::span<vk::WriteDescriptorSet>{set_writes.data(), set_write_index}, push_data);

        const vk::Pipeline handle = pipeline->Handle();
        const u32 dim_x = cs_program.dim_x, dim_y = cs_program.dim_y, dim_z = cs_program.dim_z;
        const vk::Buffer crumb_handle = DC_DIAGNOSTICS && DcRecent::crumb ? crumb_buffer->Handle() : vk::Buffer{};
        const u32 crumb = DC_DIAGNOSTICS ? DcRecent::next.load(std::memory_order_relaxed) + 1 : 0;
        DcRecent::Dispatch(cs.pgm_hash, dim_x, dim_y, dim_z);
        if (FrameCapture::Active()) {
            FrameCapture::Dispatch(cs.pgm_hash, dim_x, dim_y, dim_z);
        }
        PassStats::Add(PassStats::Get().dispatches);
        PassStats::Add(PassStats::Get().dispatches_total);
        PassStats::LabelText label{};
        if (PassStats::Labels()) {
            std::snprintf(label.data(), label.size(), "cs %016llx %ux%ux%u",
                          static_cast<unsigned long long>(cs.pgm_hash), dim_x, dim_y, dim_z);
        }
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            if (label[0]) cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = label.data()});
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
            cmdbuf.dispatch(dim_x, dim_y, dim_z);
            if (label[0]) cmdbuf.endDebugUtilsLabelEXT();
            if (crumb_handle) {
                cmdbuf.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, crumb_handle, 0, crumb);
            }
        });
        Vr::Multiview::SecondEye(scheduler, pipeline->GetLayout(), push_data, handle, dim_x, dim_y, dim_z);
        DebugState.IncDispatch();
    }

    if (matched_taa) {
        drive_aa->OnTaa(bound_images[0], fg_depth, bound_images[taa_out], bound_images[1],
                        taa_dc_ok ? &taa_dc_inputs : nullptr);
        if (skip_game_taa) {
            dead_taa_output = bound_images[taa_out];
            dead_taa_hist_color = bound_images[taa_out == 3 ? 4 : 3];
            dead_taa_hist_depth = bound_images[5];
        }
    }

    ResetBindings(true);
    scheduler.KickRecording();
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    // handed to the recording thread like direct dispatches.
    const bool pipelined = UseDrawPipe() && !DcToggle::Disabled(DcToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
    }
    WaitQueuedMemoryWrites();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        const IndirectDraw indirect = {address + offset, 0, size, 1};
        PostDraw(pipeline, nullptr, false, 0, &CsRegs(), &indirect);
        return;
    }
    DispatchIndirectRecord(pipeline, address + offset, size);
}

void Rasterizer::DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr address,
                                        u32 size) {
    buffer_cache.ApplyQueuedStores(); // guest stores emulated before this work
    scheduler.PopPendingOperations();
    const u32 offset = 0;

    Vr::Multiview::SetDrawHash(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash); // VR audit
    Vr::Multiview::SetDispatchHash(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash); // VR multiview: EyeCompute
    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(
        std::span<vk::WriteDescriptorSet>{set_writes.data(), set_write_index}, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        cmdbuf.dispatchIndirect(args, args_offset);
    });
    Vr::Multiview::SecondEye(scheduler, pipeline->GetLayout(), push_data, handle, 0, 0, 0, args,
                             args_offset); // VR multiview: the right eye
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
}

u64 Rasterizer::Flush() {
    DrainDrawPipe();
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    DrainDrawPipe();
    scheduler.Finish(7);
}

void Rasterizer::OnSubmit() {
    DrainDrawPipe();
    if (fault_process_pending) {
        fault_process_pending = false;
        buffer_cache.ProcessFaultBuffer();
    }
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

const PreparedStage* Rasterizer::FindPreparedStage(const Shader::Info& stage) const {
    // Sharps a draw-preparation worker read from the same flattened user data.
    if (!bind_prepared || DcToggle::Disabled(DcToggle::PreparedResources)) {
        return nullptr;
    }
    for (u32 i = 0; i < bind_prepared->num_stages; ++i) {
        const auto& candidate = bind_prepared->stages[i];
        if (&candidate.program->info == &stage &&
            candidate.num_images == stage.images.size() &&
            candidate.num_samplers == stage.samplers.size() &&
            candidate.num_buffers == stage.buffers.size()) {
            return &candidate;
        }
    }
    return nullptr;
}

bool Rasterizer::BindHelperWanted() {
    // A spinning helper pays off only with cores to spare (the recording thread spins too).
    const char* env = std::getenv("DC_TEXTURE_HELPER");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Measured neutral on 16 threads (docs/parallel_gpu.md): opt-in.
    return false;
}

bool Rasterizer::HelperEligible(const Pipeline* pipeline) const {
    if (pipeline->IsCompute() || !bind_helper.Available() || FrameCapture::Active() ||
        DcToggle::Disabled(DcToggle::TextureBindHelper) ||
        DcToggle::Disabled(DcToggle::TextureBindingMemo) ||
        DcToggle::Disabled(DcToggle::UpdateImageFastPath)) {
        return false;
    }
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        // Mip arrays make the descriptor layout depend on the T#s.
        for (const auto& image : stage->images) {
            if (image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                return false;
            }
        }
        // Storage writes invalidate cached images from the buffer side.
        for (const auto& buffer : stage->buffers) {
            if (!buffer.IsSpecial() && buffer.is_written) {
                return false;
            }
        }
    }
    return true;
}

bool Rasterizer::TexturesBindableOnHelper(const Shader::Info& stage,
                                          const PreparedStage* prepared) {
    const u64 generation = texture_cache.RegistryGeneration();
    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        if (image_desc.is_written) {
            return false;
        }
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            continue; // null descriptor
        }
        const auto& entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        if (entry.found_generation != generation) {
            return false;
        }
        VideoCore::ImageId image_id = entry.found_id;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
            image_id = depth_image_id;
            image = &texture_cache.GetImage(image_id);
        }
        if (image->binding.needs_rebind || !texture_cache.IsUpToDate(image_id) ||
            scene_targets->Tracks(image->image_uid) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
            return false;
        }
    }
    return true;
}

void Rasterizer::RunTextureTask(void* context) {
    auto& self = *static_cast<Rasterizer*>(context);
    auto& task = self.texture_task;
    for (u32 i = 0; i < task.count; ++i) {
        auto& stage = task.stages[i];
        if (!self.TexturesBindableOnHelper(*stage.info, stage.prepared)) {
            return;
        }
        auto binding = stage.binding;
        u32 write_index = stage.write_index;
        self.BindTextures(*stage.info, stage.prepared, binding, write_index, task.barrier, true);
        task.completed = i + 1;
    }
}

void Rasterizer::JoinBindHelper(void* context) {
    if (!BindHelper::OnHelper()) {
        static_cast<Rasterizer*>(context)->bind_helper.Join();
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    set_write_index = 0;
    buffer_infos.clear();
    image_infos.clear();
    // G-buffer passes sample material textures for a scene rendered below the output
    // size; the temporal upscaler restores the detail of the output's mip level (FSR guide:
    // log2(render / output)). Shadows, post-processing and UI keep the guest's bias.
    sampler_lod_bias = 0.0f;
    if (!pipeline->IsCompute() && !DcToggle::Disabled(DcToggle::SceneMipBias) &&
        std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                      0xff) >= 5) {
        sampler_lod_bias = upscaler->SceneMipBias();
        static float reported = 0.0f;
        if (sampler_lod_bias != reported) {
            reported = sampler_lod_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", sampler_lod_bias);
        }
    } else if (!pipeline->IsCompute() && drive_aa->Upscaling() &&
               std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                             0xff) == 3) {
        // The G-buffer passes: material textures at the output size's detail.
        sampler_lod_bias = drive_aa->MipBias();
    }

    bool uses_dma = false;

    static const bool stats = DC_DIAGNOSTIC_ENV("DC_FRAME_STATS") != nullptr;
    if (stats && ((helper_full + helper_partial + helper_serial) & 1023) == 0) {
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::seconds(5)) {
            window = now;
            const double forks = std::max<double>(1, helper_full + helper_partial);
            std::printf("Texture helper: %llu binds in parallel, %llu partly, %llu serial; "
                        "per fork %.0f cycles helper task, %.0f cycles GPU thread wait\n",
                        static_cast<unsigned long long>(helper_full),
                        static_cast<unsigned long long>(helper_partial),
                        static_cast<unsigned long long>(helper_serial),
                        bind_helper.task_cycles.exchange(0) / forks,
                        bind_helper.wait_cycles / forks);
            bind_helper.wait_cycles = 0;
            helper_full = helper_partial = helper_serial = 0;
        }
    }

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(Regs());
    if (!HelperEligible(pipeline)) {
        ++helper_serial;
        size_t total_writes = 0;
        for (const auto* stage : pipeline->GetStages()) {
            if (stage) {
                total_writes += stage->buffers.size() + stage->images.size() + stage->samplers.size();
            }
        }
        if (set_writes.size() < total_writes) [[unlikely]] {
            set_writes.resize(total_writes);
        }
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            BindBuffers(*stage, prepared, binding, push_data, set_write_index);
            BindTextures(*stage, prepared, binding, set_write_index, needs_barrier);
            uses_dma |= stage->uses_dma;
        }
    } else {
        // textures on the helper, buffers here. Without mip arrays every stage's
        // descriptors are [buffers][images][samplers], one each, so both sides know their
        // binding numbers and descriptor write slots up front.
        struct BufferStage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<BufferStage, Shader::MaxStageTypes> buffer_stages;
        auto& task = texture_task;
        task.count = 0;
        task.completed = 0;
        task.barrier = false;
        size_t total_writes = 0;
        for (const auto* stage : pipeline->GetStages()) {
            if (stage) {
                total_writes += stage->buffers.size() + stage->images.size() + stage->samplers.size();
            }
        }
        if (set_writes.size() < total_writes) [[unlikely]] {
            set_writes.resize(total_writes);
        }
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            const u32 num_buffers = static_cast<u32>(stage->buffers.size());
            const u32 num_descriptors =
                num_buffers + static_cast<u32>(stage->images.size() + stage->samplers.size());
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            buffer_stages[task.count] = {stage, prepared, binding, set_write_index};
            auto texture_binding = binding;
            texture_binding.buffer += num_buffers;
            texture_binding.unified += num_buffers;
            task.stages[task.count] = {stage, prepared, texture_binding,
                                       set_write_index + num_buffers};
            ++task.count;
            binding.buffer += num_buffers;
            binding.unified += num_descriptors;
            set_write_index += num_descriptors;
            uses_dma |= stage->uses_dma;
        }
        bind_helper.Fork(&RunTextureTask, this);
        for (u32 i = 0; i < task.count; ++i) {
            auto& stage = buffer_stages[i];
            BindBuffers(*stage.info, stage.prepared, stage.binding, push_data, stage.write_index);
        }
        if (draw_inputs.pending && !DcToggle::Disabled(DcToggle::EarlyDrawInputs)) {
            ResolveVertexBuffers(draw_inputs.pipeline, draw_inputs.prepared);
            if (draw_inputs.is_indexed) {
                ResolveIndexBuffer(draw_inputs.index_offset);
            }
            draw_inputs.resolved = true;
        }
        bind_helper.Join();
        needs_barrier |= task.barrier;
        ++(task.completed == task.count ? helper_full
                                        : task.completed ? helper_partial : helper_serial);
        // Stages the helper left (an image needing work that records commands).
        for (u32 i = task.completed; i < task.count; ++i) {
            auto& stage = task.stages[i];
            u32 write_index = stage.write_index;
            BindTextures(*stage.info, stage.prepared, stage.binding, write_index, needs_barrier);
        }
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        fault_process_pending = true;
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    ResolveVertexBuffers(pipeline, prepared);
    EmitVertexBuffers();
}

void Rasterizer::EmitVertexBuffers() {
    // only the used entries go into the recording chunk (the static vectors hold 32 of
    // each: ~3 KiB copied per draw). Batch chunk allocations and fuse vertex input + bind into
    // one recorded command when deferred.
    auto& v = vertex_binds;
    const bool dynamic_input = instance.IsVertexInputDynamicState();
    const u32 num_buffers = v.num_buffers;
    const bool deferred = scheduler.IsRecordingDeferred();
    const bool bind_vi =
        dynamic_input &&
        scheduler.ShouldSetVertexInput(
            std::span<const vk::VertexInputBindingDescription2EXT>{v.bindings.data(),
                                                                   v.bindings.size()},
            std::span<const vk::VertexInputAttributeDescription2EXT>{v.attributes.data(),
                                                                     v.attributes.size()});
    if (!deferred) {
        if (bind_vi) {
            scheduler.Record([bindings = std::span<const vk::VertexInputBindingDescription2EXT>{v.bindings.data(), v.bindings.size()},
                              attributes = std::span<const vk::VertexInputAttributeDescription2EXT>{
                                  v.attributes.data(), v.attributes.size()}](vk::CommandBuffer cmdbuf) {
                cmdbuf.setVertexInputEXT(bindings, attributes);
            });
        }
        if (num_buffers == 0) {
            return;
        }
        if (dynamic_input) {
            scheduler.Record([num_buffers, buffers = v.host_buffers.data(),
                              offsets = v.host_offsets.data()](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindVertexBuffers(0, num_buffers, buffers, offsets);
            });
            return;
        }
        scheduler.Record([num_buffers, buffers = v.host_buffers.data(),
                          offsets = v.host_offsets.data(), sizes = v.host_sizes.data(),
                          strides = v.host_strides.data()](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers2(0, num_buffers, buffers, offsets, sizes, strides);
        });
        return;
    }
    if (dynamic_input) {
        if (!bind_vi && num_buffers == 0) {
            return;
        }
        const size_t n_bind = bind_vi ? v.bindings.size() : 0;
        const size_t n_attr = bind_vi ? v.attributes.size() : 0;
        scheduler.ReserveRecordData(
            n_bind * sizeof(v.bindings[0]) + n_attr * sizeof(v.attributes[0]) +
            num_buffers * (sizeof(vk::Buffer) + sizeof(vk::DeviceSize)) + 192);
        vk::VertexInputBindingDescription2EXT* b_dst = nullptr;
        vk::VertexInputAttributeDescription2EXT* a_dst = nullptr;
        if (bind_vi) {
            b_dst = scheduler.AllocateRecordArray<vk::VertexInputBindingDescription2EXT>(n_bind);
            if (n_bind) std::memcpy(b_dst, v.bindings.data(), n_bind * sizeof(v.bindings[0]));
            a_dst = scheduler.AllocateRecordArray<vk::VertexInputAttributeDescription2EXT>(n_attr);
            if (n_attr) std::memcpy(a_dst, v.attributes.data(), n_attr * sizeof(v.attributes[0]));
        }
        const std::span<const vk::VertexInputBindingDescription2EXT> bindings{b_dst, n_bind};
        const std::span<const vk::VertexInputAttributeDescription2EXT> attributes{a_dst, n_attr};
        if (num_buffers == 0) {
            scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
                cmdbuf.setVertexInputEXT(bindings, attributes);
            });
            return;
        }
        auto* buf_dst = scheduler.AllocateRecordArray<vk::Buffer>(num_buffers);
        auto* off_dst = scheduler.AllocateRecordArray<vk::DeviceSize>(num_buffers);
        std::memcpy(buf_dst, v.host_buffers.data(), num_buffers * sizeof(vk::Buffer));
        std::memcpy(off_dst, v.host_offsets.data(), num_buffers * sizeof(vk::DeviceSize));
        if (bind_vi) {
            scheduler.Record([bindings, attributes, num_buffers, buf_dst, off_dst](vk::CommandBuffer cmdbuf) {
                cmdbuf.setVertexInputEXT(bindings, attributes);
                cmdbuf.bindVertexBuffers(0, num_buffers, buf_dst, off_dst);
            });
        } else {
            scheduler.Record([num_buffers, buf_dst, off_dst](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindVertexBuffers(0, num_buffers, buf_dst, off_dst);
            });
        }
        return;
    }
    if (num_buffers == 0) {
        return;
    }
    scheduler.ReserveRecordData(num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize)) + 192);
    auto* buf_dst = scheduler.AllocateRecordArray<vk::Buffer>(num_buffers);
    auto* off_dst = scheduler.AllocateRecordArray<vk::DeviceSize>(num_buffers);
    auto* sz_dst = scheduler.AllocateRecordArray<vk::DeviceSize>(num_buffers);
    auto* st_dst = scheduler.AllocateRecordArray<vk::DeviceSize>(num_buffers);
    std::memcpy(buf_dst, v.host_buffers.data(), num_buffers * sizeof(vk::Buffer));
    std::memcpy(off_dst, v.host_offsets.data(), num_buffers * sizeof(vk::DeviceSize));
    std::memcpy(sz_dst, v.host_sizes.data(), num_buffers * sizeof(vk::DeviceSize));
    std::memcpy(st_dst, v.host_strides.data(), num_buffers * sizeof(vk::DeviceSize));
    scheduler.Record([num_buffers, buf_dst, off_dst, sz_dst, st_dst](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindVertexBuffers2(0, num_buffers, buf_dst, off_dst, sz_dst, st_dst);
    });
}

void Rasterizer::ResolveVertexBuffers(const GraphicsPipeline* pipeline,
                                      const PreparedDraw* prepared) {
    const auto& regs = Regs();
    auto& v = vertex_binds;
    v.num_buffers = 0;
    v.host_buffers.clear();
    v.host_offsets.clear();
    v.host_sizes.clear();
    v.host_strides.clear();
    auto& attributes = v.attributes;
    auto& bindings = v.bindings;
    attributes.clear();
    bindings.clear();
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    // Inputs a draw-preparation worker read from the same registers and (verified) user data.
    const auto& fetch = pipeline->GetFetchShader();
    const PreparedVertexInputs* ready =
        prepared && prepared->vertex.valid && instance.IsVertexInputDynamicState() && fetch &&
                fetch->attributes.size() == prepared->vertex.count && !FrameCapture::Active() &&
                !DcToggle::Disabled(DcToggle::PreparedResources)
            ? &prepared->vertex
            : nullptr;
    if (ready) {
        attributes.assign(ready->attributes, ready->attributes + ready->count);
        bindings.assign(ready->bindings, ready->bindings + ready->count);
        guest_buffers.assign(ready->buffers, ready->buffers + ready->count);
    } else {
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }
    if (motion_draw && !guest_buffers.empty()) {
        // Include every stream: identical position buffers can be paired with different
        // skinning/instance data. Index topology and base offsets are matched separately.
        motion_geometry = ready ? ready->buffers_hash
                                : XXH3_64bits(guest_buffers.data(),
                                              guest_buffers.size() * sizeof(AmdGpu::Buffer));
    }
    // Object motion research: vertex streams of G-buffer draws.
    if (FrameCapture::Active() && gbuffer_draw) {
        for (const auto& vb : guest_buffers) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  gb vb at %#llx size %u stride %u",
                          (unsigned long long)vb.base_address, u32(vb.GetSize()),
                          u32(vb.GetStride()));
            FrameCapture::Note(note);
        }
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    VertexInputs<BufferRange> ranges_merged{};
    if (ready) {
        for (u32 i = 0; i < ready->num_ranges; ++i) {
            ranges_merged.emplace_back(ready->ranges[i].base, ready->ranges[i].end);
        }
    } else {
        for (const auto& buffer : guest_buffers) {
            if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
            }
        }
    }

    // Merge connecting ranges together
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
    }

    // Bind vertex buffers
    auto& host_buffers = v.host_buffers;
    auto& host_offsets = v.host_offsets;
    auto& host_sizes = v.host_sizes;
    auto& host_strides = v.host_strides;
    u32 stream_with_memory = 0;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                ready ? ranges_merged.begin() + ready->range_index[stream_with_memory++]
                      : std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                            return buffer.base_address >= range.base_address &&
                                   buffer.base_address < range.end_address;
                        });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(null_resources->VertexBuffer());
            host_offsets.push_back(0);
        }
        host_sizes.push_back(host_buffers.back() == null_resources->VertexBuffer()
                                 ? null_resources->VertexSize(buffer.GetSize())
                                 : buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    v.num_buffers = static_cast<u32>(guest_buffers.size());
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    ResolveIndexBuffer(index_offset);
    EmitIndexBuffer();
}

void Rasterizer::EmitIndexBuffer() {
    if (!scheduler.ShouldBindIndexBuffer(index_bind.handle, index_bind.offset, index_bind.type)) {
        return;
    }
    scheduler.Record([handle = index_bind.handle, offset = index_bind.offset,
                      type = index_bind.type](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindIndexBuffer(handle, offset, type);
    });
}

void Rasterizer::ResolveIndexBuffer(u32 index_offset) {
    const auto& regs = Regs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    index_bind = {buffer->Handle(), offset, index_type};
}

void Rasterizer::ResetBindings(bool is_compute) {
    buffer_cache.NoteBindingsRecorded();
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                // the next draw takes the full path, which turns the pending clear into one (the memo only
                // looks at register clears). Same recording thread as BeginRendering.
                begin_memo.valid = false;
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    // Render-pass setup normally resolves HTILE fast clears. A compute copy can be
    // the first reader when an empty depth pass has no draws, so materialize the
    // clear before copying the source's old pixels (including depth-to-color copies).
    if (src_image.info.props.is_depth) {
        const VAddr htile_address = src_image.info.meta_info.htile_addr;
        // HTILE metadata tracks up to 32 independently cleared slices.
        const u32 num_slices = std::min(src_image.info.resources.layers, 32u);
        for (u32 slice = 0; slice < num_slices; ++slice) {
            if (!texture_cache.IsMetaCleared(htile_address, slice)) {
                continue;
            }
            VideoCore::SubresourceRange range;
            range.base.layer = slice;
            range.extent.layers = 1;
            runtime.ClearDepth(&src_image, range, Regs().depth_clear);
            texture_cache.TouchMeta(htile_address, slice, false);
        }
    }
    // When the two forms cannot be copied between, let the game's own compute copy run.
    return runtime.CopyColorAndDepth(&src_image, &dst_image);
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid and the component counts must match
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth ||
        AmdGpu::NumComponents(buf1.GetDataFmt()) != vk::componentCount(image1.info.pixel_format)) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

std::pair<const u8*, u32> Rasterizer::EyeBindingBytes(const Shader::Info& stage, const PreparedStage* prepared,
                                                      u32 index) {
    if (const RingBinding* ring = num_ring_stages ? FindRingBinding(stage, index) : nullptr) {
        return {ring->host_copy ? constant_ring->HostCopy(ring->offset) : constant_ring->Data(ring->offset),
                ring->size};
    }
    if (stage.buffers[index].IsSpecial()) {
        return {nullptr, 0};
    }
    const auto sharp = prepared ? prepared->buffer_sharps[index] : stage.buffers[index].GetSharp(stage);
    if (sharp.base_address == 0 || !memory->IsValidGpuMapping(sharp.base_address, 0)) {
        return {nullptr, 0};
    }
    return {reinterpret_cast<const u8*>(sharp.base_address), u32(sharp.GetSize())};
}

bool Rasterizer::BindEyeCopies(const void* left, const void* right, u32 bytes, vk::WriteDescriptorSet& write) {
    // The copies keep the binding's offset adjustment (push data): the constants start `adjust` bytes in.
    const u64 adjust = buffer_infos.back().range > bytes ? buffer_infos.back().range - bytes : 0;
    if (adjust > 256 || adjust + bytes > 2304) {
        return false;
    }
    auto& stream = buffer_cache.GetStreamBuffer();
    const u64 alignment = instance.StorageMinAlignment();
    for (int eye = 0; eye < 2; ++eye) {
        std::array<u8, 2304> copy{};
        std::memcpy(copy.data() + adjust, eye == 0 ? left : right, bytes);
        const u64 offset = stream.Copy(copy.data(), u32(adjust + bytes), alignment);
        const vk::DescriptorBufferInfo info{stream.Handle(), offset, adjust + bytes};
        if (eye == 0) {
            buffer_infos.back() = info;
        } else {
            buffer_infos.push_back(info);
        }
    }
    write.descriptorCount = 2;
    write.pBufferInfo = &buffer_infos[buffer_infos.size() - 2];
    return true;
}

// VR multiview: the scene constants (fog, the sun's shadow matrix), one copy per eye in a two-eye pass. The eye offset
// comes from the main camera's constants among the stage's bindings (512 bytes, the render size twice at dwords 96-105).
bool Rasterizer::BindEyeSceneConstants(const Shader::Info& stage, const PreparedStage* prepared, u32 buffer_index,
                                       vk::WriteDescriptorSet& write) {
    // The binding's range rules out all but the scene constants first: this runs for every buffer of every draw.
    const u64 range = buffer_infos.back().range;
    if (range < 1936 || range > 1936 + 256 || !Vr::Multiview::Enabled() ||
        stage.sw_stage == Shader::SwStage::Compute) {
        return false;
    }
    const auto [scene, scene_bytes] = EyeBindingBytes(stage, prepared, buffer_index);
    if (!scene || scene_bytes != 1936 || Vr::Multiview::PassViewMask(texture_cache, cb_descs, 1, db_desc) != 0b11) {
        return false;
    }
    const float* camera = nullptr;
    for (u32 i = 0; i < stage.buffers.size() && !camera; ++i) {
        const auto [bytes, size] = EyeBindingBytes(stage, prepared, i);
        if (bytes && size == 512) {
            const auto* c = reinterpret_cast<const float*>(bytes);
            if (c[96] > 0.f && c[96] == c[104] && c[97] == c[105]) {
                camera = c;
            }
        }
    }
    std::array<std::vector<u32>, 2> eyes;
    if (!camera ||
        !Vr::Multiview::EyeSceneConstants(reinterpret_cast<const u32*>(scene), scene_bytes, camera, eyes)) {
        return false;
    }
    static std::atomic_flag told = ATOMIC_FLAG_INIT;
    if (!told.test_and_set()) {
        std::printf("VR multiview: per-eye scene constants in use\n");
    }
    return BindEyeCopies(eyes[0].data(), eyes[1].data(), scene_bytes, write);
}

// VR multiview: a deferred spot light's constants, one copy per eye in a two-eye pass.
bool Rasterizer::BindEyeLightConstants(const Shader::Info& stage, const PreparedStage* prepared, u32 buffer_index,
                                       vk::WriteDescriptorSet& write) {
    if (!Vr::Multiview::EyeLightBinding(stage.pgm_hash, buffer_index) || stage.buffers.size() <= buffer_index ||
        Vr::Multiview::PassViewMask(texture_cache, cb_descs, 1, db_desc) != 0b11) {
        return false;
    }
    const auto [light, light_bytes] = EyeBindingBytes(stage, prepared, buffer_index);
    const auto [camera, camera_bytes] = EyeBindingBytes(stage, prepared, 0);
    if (!light || !camera || camera_bytes != 512 || light_bytes > 256) {
        return false;
    }
    std::array<std::array<u32, 64>, 2> eyes;
    if (!Vr::Multiview::EyeLightConstants(reinterpret_cast<const u32*>(light), light_bytes,
                                          reinterpret_cast<const float*>(camera), eyes)) {
        return false;
    }
    static std::atomic_flag told = ATOMIC_FLAG_INIT;
    if (!told.test_and_set()) {
        std::printf("VR multiview: per-eye light constants in use\n");
    }
    return BindEyeCopies(eyes[0].data(), eyes[1].data(), light_bytes, write);
}

void Rasterizer::BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                             Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data, u32& write_index) {
    const u64 alignment = instance.StorageMinAlignment();
    // the anti-aliasing pass's camera (NoteTaaBuffer) only feeds frame generation and DriveAA. Recognising
    // it reads every 416/512-byte constant buffer of slots 0 and 1, and from 1080p render the constant ring is in VRAM:
    // uncached reads over PCIe, ~14% of the draw recording thread at 1440p.
    // Skipped while neither runs (checked per call: both can be switched on in game); DC_TAA_SNIFF=1 always.
    static const bool sniff_always = [] {
        const char* env = std::getenv("DC_TAA_SNIFF");
        return env && env[0] == '1';
    }();
    // VR needs the projection too (DcVr::NoteProjection: the driver's head camera's field of view).
    const bool note_taa = sniff_always || DcSettings::Get().frame_gen != DcSettings::FrameGenOff ||
                          drive_aa->Active() || DcVr::Active();
    // While neither consumer runs the camera is not refreshed: its readiness is dropped when they go off, so one
    // switched back on waits for both constant buffers again instead of an old camera.
    if (g_taa_noted && !note_taa && g_drive_motion) {
        g_drive_motion->Consume();
    }
    g_taa_noted = note_taa;
    const RingStage* ring_stage = nullptr;
    for (u32 i = 0; i < num_ring_stages; ++i) {
        if (ring_stages[i].info == &stage) {
            ring_stage = &ring_stages[i];
            break;
        }
    }
    u32 ring_cursor = 0;
    for (u32 buffer_index = 0; buffer_index < stage.buffers.size(); ++buffer_index) {
        const auto& desc = stage.buffers[buffer_index];
        const RingBinding* ring = nullptr;
        if (ring_stage && ring_cursor < ring_stage->count &&
            ring_stage->bindings[ring_cursor].index == buffer_index) {
            ring = &ring_stage->bindings[ring_cursor++];
        }
        if (ring) {
            // Copied by the GPU command thread into the constant ring (read-only).
            if (!desc.IsSpecial()) {
                // The copy the draw binds, made at decode: the guest memory may hold a later draw's values.
                const u8* ring_data = ring->host_copy ? constant_ring->HostCopy(ring->offset)
                                                      : constant_ring->Data(ring->offset);
                if (ring->size == 864 && gbuffer_draw) {
                    camera_motion->OnConstants(reinterpret_cast<const float*>(ring_data));
                }
                if (note_taa) {
                    NoteTaaBuffer(stage.pgm_hash, buffer_index, ring_data, ring->size);
                }
                if (ring->size == 512 && vr_draw_targets == 3 && DcVr::Active()) {
                    DcVr::NoteCameraConstants(reinterpret_cast<const float*>(ring_data));
                }
                push_data.AddOffset(binding.buffer, 0);
            }
            buffer_infos.emplace_back(constant_ring->Handle(), ring->offset, ring->size);
        } else if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                // The GDS writes of a shader (the count of rain drops) are noted like any other buffer's, so the
                // copy that reads the count into memory waits for that shader.
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.FlatUserData().size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.FlatUserData().data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (Regs().clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.push_back(null_resources->BufferInfo());
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = Regs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = CsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp =
                prepared ? prepared->buffer_sharps[buffer_index] : desc.GetSharp(stage);
            if (note_taa && vsharp.base_address != 0 && memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                NoteTaaBuffer(stage.pgm_hash, buffer_index, reinterpret_cast<const void*>(vsharp.base_address),
                              vsharp.GetSize());
            }
            if (vsharp.GetSize() == 864 && gbuffer_draw &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                camera_motion->OnConstants(reinterpret_cast<const float*>(vsharp.base_address));
            }
            if (vsharp.GetSize() == 512 && vr_draw_targets == 3 && DcVr::Active() && vsharp.base_address != 0 &&
                memory->ClampRangeSize(vsharp.base_address, 512) == 512) {
                DcVr::NoteCameraConstants(reinterpret_cast<const float*>(vsharp.base_address));
            }
            // Object motion research: the vertex shader buffers of G-buffer draws.
            if (FrameCapture::Active() && gbuffer_draw && stage.sw_stage == Shader::SwStage::Vertex &&
                vsharp.base_address != 0 && memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                const auto* f = reinterpret_cast<const float*>(vsharp.base_address);
                char note[192];
                std::snprintf(note, sizeof(note),
                              "\n  gb vs %08x slot %u at %#llx size %u stride %u: %g %g %g %g",
                              u32(stage.pgm_hash), binding.buffer,
                              (unsigned long long)vsharp.base_address, u32(vsharp.GetSize()),
                              u32(vsharp.GetStride()), f[0], f[1], f[2], f[3]);
                FrameCapture::Note(note);
            }
            if (FrameCapture::Active() && vsharp.base_address != 0 && vsharp.GetSize() != 0 &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                FrameCapture::Buffer(stage.pgm_hash, binding.buffer, vsharp.base_address,
                                     reinterpret_cast<const void*>(vsharp.base_address),
                                     memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            }
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.push_back(null_resources->BufferInfo());
            } else {
                u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                if (desc.is_written) {
                    // DC_READBACK_LOG names the shader that wrote what the guest reads back.
                    if constexpr (DC_DIAGNOSTICS) DcTrace::writer_tag.store(stage.pgm_hash ^ (u64(stage.sw_stage) << 60), std::memory_order_relaxed);
                }
                auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                // The non-ring path needs its own immutable copy as well. Never modify
                // shared guest constants or a GPU-written buffer in place.
                if (!desc.is_written && MotionBlurConstants(stage, buffer_index, size) &&
                    !buffer_cache.IsRegionGpuModified(vsharp.base_address, size)) {
                    std::array<float, DriveMotionBlur::Bytes / sizeof(float)> shadow;
                    memory->CopySparseMemory(vsharp.base_address, reinterpret_cast<u8*>(shadow.data()), size);
                    if (CorrectMotionBlur(stage, shadow.data(), size)) {
                        auto& stream = buffer_cache.GetStreamBuffer();
                        offset = stream.Copy(shadow.data(), size, alignment);
                        buffer = &stream;
                    }
                }
                // DriveClub reads hardware HTILE for local-light/probe culling. Vulkan depth
                // writes do not update that guest metadata; captured tiles stay at 0x0000000f.
                // In this shader bits 18..31 are Zmin and bits 12..17 encode the Z span through
                // a 64-entry table. Index 63 expands to 16383, so 0x0003f00f covers [0,1].
                // Local volumes are tested against actual per-pixel positions by 2c918c06.
                static const bool lighting_cull_fix = [] {
                    const char* value = std::getenv("DC_LIGHTING_CULL_FIX");
                    return !value || std::atoi(value) != 0; // enabled by default; 0 restores baseline
                }();
                if (lighting_cull_fix && stage.pgm_hash == 0xbfce517cull && buffer_index == 1) {
                    runtime.FillBuffer(buffer, offset, size, 0x0003f00fu);
                    static u32 logged{};
                    if (logged++ < 8) {
                        LOG_WARNING(Render_Vulkan,
                                    "DriveClub culling: expanded HTILE at {:#x}, {} bytes",
                                    vsharp.base_address, size);
                    }
                }
                bool host_lighting_list = false;
                const bool list_writer = stage.pgm_hash == 0xbfce517cull && buffer_index == 5;
                const bool list_reader = stage.pgm_hash == 0x2c918c06ull && buffer_index == 1;
                if (lighting_cull_fix && (list_writer || list_reader) && !stage.buffers.empty()) {
                    const auto constants = stage.buffers[0].GetSharp(stage);
                    if (constants.GetSize() >= 112 &&
                        memory->IsValidGpuMapping(constants.base_address, 112)) {
                        const auto* words = reinterpret_cast<const u32*>(constants.base_address);
                        const u32 w = words[22], h = words[23];
                        if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                            const u64 tiles = u64((w + 15) / 16) * ((h + 15) / 16);
                            const u64 required = tiles * 100; // count + up to 24 volume IDs
                            if (required > size) {
                                auto& replacement = lighting_lists[vsharp.base_address];
                                if (list_writer && (!replacement || replacement->SizeBytes() < required)) {
                                    if (replacement) {
                                        scheduler.DeferOperation([old = std::move(replacement)] {});
                                    }
                                    replacement = std::make_unique<VideoCore::Buffer>(
                                        instance, 0, required, VideoCore::MemoryType::DeviceLocal,
                                        "DriveClub expanded lighting tile list");
                                    LOG_WARNING(Render_Vulkan,
                                                "DriveClub culling: resized host tile list {} -> {} bytes ({}x{})",
                                                size, required, w, h);
                                }
                                if (replacement && replacement->SizeBytes() >= required) {
                                    buffer = replacement.get();
                                    offset = 0;
                                    size = required;
                                    host_lighting_list = true;
                                    if (list_writer) {
                                        // The cached culling shader also guards writes with the
                                        // original descriptor's record count in the first live UD.
                                        push_data.ud_regs[0] = static_cast<u32>(tiles);
                                    }
                                }
                            }
                        }
                    }
                }
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                Vr::Multiview::NoteBuffer(vsharp.base_address, size, desc.is_written, adjust); // VR multiview
                // the stream buffer is only written by the host (copies of read-only
                // guest data, reused after the GPU finished with it): no GPU hazard to track.
                // ~500k such binds per second in DriveClub each inserted a barrier tracker range.
                static const bool track_stream = [] {
                    const char* env = std::getenv("DC_TRACK_STREAM");
                    return env && env[0] == '1';
                }();
                if (track_stream || desc.is_written || !buffer_cache.IsHostWrittenBuffer(buffer)) {
                    bound_buffers.emplace_back(buffer, offset, size, desc.is_written);
                    needs_barrier |=
                        runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                }
                if (desc.is_written && !host_lighting_list) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
            }
        }

        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pImageInfo = nullptr;
        set_write.pBufferInfo = &buffer_infos.back();
        set_write.pTexelBufferView = nullptr;
        if (!BindEyeLightConstants(stage, prepared, buffer_index, set_write) &&
            !BindEyeSceneConstants(stage, prepared, buffer_index, set_write)) {
            Vr::Multiview::EyeBufferWrite(instance, runtime, desc.IsSpecial(), set_write,
                                          buffer_infos); // VR multiview: the right eye's descriptor
        }
        ++binding.buffer;
    }
}

Rasterizer::ImageDescCacheEntry& Rasterizer::CachedImageDescEntry(const AmdGpu::Image& sharp,
                                                                   const Shader::ImageResource& res,
                                                                   u64 hash) {
    std::array<u64, 4> key;
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 flags = u32(res.is_written) | u32(res.is_depth) << 1 | u32(res.is_array) << 2 |
                      u32(res.native_cube) << 3;
    // Two-way set associative: a frame binds a few thousand distinct T#s.
    auto* set = &image_desc_cache[(hash % (image_desc_cache.size() / 2)) * 2];
    const auto matches = [&](const ImageDescCacheEntry& e) {
        return e.flags == flags && e.sharp == key;
    };
    const bool disabled = DcToggle::Disabled(DcToggle::ImageDescCache);
    ImageDescCacheEntry* slot = nullptr;
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        // Replace the least recently used way that no binding of this call points at.
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (slot->pinned == bind_epoch) {
            slot = slot == &set[0] ? &set[1] : &set[0];
        }
        if (slot->pinned == bind_epoch) {
            slot = &image_desc_overflow.emplace_back();
        }
    }
    slot->last_use = ++desc_use_counter;
    auto& entry = *slot;
    if (entry.flags != flags || entry.sharp != key ||
        DcToggle::Disabled(DcToggle::ImageDescCache)) {
        entry.desc = VideoCore::TextureCache::ImageDesc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.found_generation = ~0ULL;
        entry.view_memo = {};
    }
    return entry;
}


// DC_RANGE_BARRIERS: see BindTextures.
static bool RangeBarriers() {
    static const bool on = [] {
        const char* env = std::getenv("DC_RANGE_BARRIERS");
        return env ? env[0] != '0' : !Vulkan::g_gcn_conservative_paths.load(std::memory_order_relaxed);
    }();
    return on;
}

static bool Overlap(const VideoCore::SubresourceRange& a, const VideoCore::SubresourceRange& b) {
    return a.base.level < b.base.level + b.extent.levels && b.base.level < a.base.level + a.extent.levels &&
           a.base.layer < b.base.layer + b.extent.layers && b.base.layer < a.base.layer + a.extent.layers;
}

/// Whether a compute dispatch using `image` in GENERAL can go without a barrier after the dispatches since the
/// image's last barrier; if so its ranges join theirs.
template <typename Ranges>
static bool ContinueGeneralRun(VideoCore::Image& image, const Ranges& read, const Ranges& written) {
    auto& run = image.backing->general_ranges;
    const auto& state = image.backing->state;
    static std::atomic<u64> skipped{0}, barriers{0}, logged{0};
    const bool same_state = run.valid && run.epoch == image.backing->access_epoch &&
                            image.backing->subresource_states.empty() && state.layout == vk::ImageLayout::eGeneral &&
                            state.access_mask == (vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite) &&
                            run.read.size() + read.size() <= 64 && run.written.size() + written.size() <= 64;
    const auto hits = [](const auto& ranges, const auto& others) {
        for (const auto& r : ranges) {
            for (const auto& o : others) {
                if (Overlap(r, o)) {
                    return true;
                }
            }
        }
        return false;
    };
    const bool skip =
        same_state && !hits(read, run.written) && !hits(written, run.written) && !hits(written, run.read);
    if (logged.fetch_add(1, std::memory_order_relaxed) < 24) {
        std::string text;
        for (const auto* ranges : {&read, &written}) {
            text += ranges == &read ? " reads" : " writes";
            for (const auto& r : *ranges) {
                text += fmt::format(" [mip {}+{} layer {}+{}]", r.base.level, r.extent.levels, r.base.layer,
                                    r.extent.layers);
            }
        }
        std::printf("DC_RANGE_BARRIERS: image %llx %ux%u%s: %s\n",
                    static_cast<unsigned long long>(image.info.guest_address),
                    image.info.size.width, image.info.size.height, text.c_str(),
                    skip ? "no barrier" : same_state ? "barrier (overlap)" : "barrier (new run)");
    }
    if (!skip) {
        barriers.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    run.read.insert(run.read.end(), read.begin(), read.end());
    run.written.insert(run.written.end(), written.begin(), written.end());
    if ((skipped.fetch_add(1, std::memory_order_relaxed) & 4095) == 0) {
        std::printf("DC_RANGE_BARRIERS: %llu compute barriers skipped, %llu kept (image %llx %ux%u, %u mips, %u layers)\n",
                    static_cast<unsigned long long>(skipped.load()), static_cast<unsigned long long>(barriers.load()),
                    static_cast<unsigned long long>(image.info.guest_address), image.info.size.width,
                    image.info.size.height, image.info.resources.levels, image.info.resources.layers);
    }
    return true;
}

void Rasterizer::BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool& barrier, bool on_helper) {
    const u32 first_image_idx = image_infos.size();
    TextureSet* set_slot = nullptr;
    // A draw into the display buffer may be the one OnComposite waits for: never a memoized set.
    const bool composite_pending = fg_in_display && (drive_aa->LatePending() || hdr_capture_next);
    if (!on_helper && !composite_pending &&
        BindTexturesFromSet(stage, prepared, first_image_idx, barrier, set_slot)) {
        // Descriptor writes: one per image (no mip arrays in a memoized set).
        for (u32 i = 0; i < stage.images.size(); ++i) {
            auto& set_write = set_writes[write_index++];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified++;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = 1;
            set_write.descriptorType = vk::DescriptorType::eSampledImage;
            set_write.pImageInfo = &image_infos[first_image_idx + i];
            set_write.pBufferInfo = nullptr;
            set_write.pTexelBufferView = nullptr;
        }
        BindSamplers(stage, prepared, binding, write_index);
        return;
    }
    image_bindings.clear();
    image_binding_entries.clear();
    image_desc_overflow.clear();
    image_desc_storage.clear();
    ++bind_epoch;
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    // TextureSetMemo: what this call resolves, to remember when the set qualifies.
    std::array<TextureSetEntry, TextureSet::MaxImages> resolved{};
    bool set_ok = set_slot != nullptr;
    // SampleSceneProxies: bindings that may read a reduced scene proxy instead of the native
    // image (normalized sampling only; see Shader::ImageResource::needs_native).
    boost::container::small_vector<bool, 16> binding_proxy_ok;
    // What an empty binding is bound with: null, or a placeholder without nullDescriptor.
    boost::container::small_vector<vk::DescriptorImageInfo, 16> binding_null_info;
    const bool sample_proxies = !DcToggle::Disabled(DcToggle::SampleSceneProxies) &&
                                !on_helper && scene_targets->Reduced();
    // Upscaling: the game's anti-aliased picture is replaced by the upscaled one where it is
    // sampled by UV.
    const bool drive_redirect = !on_helper && drive_aa->Upscaling();

    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        // a hash lookup per texture per draw for a diagnostic only.
        static const bool warn_meta = std::getenv("DC_WARN_META_TEXTURE") != nullptr;
        if (warn_meta && texture_cache.IsMeta(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            binding_null_info.push_back(null_resources->ImageInfo(image_desc, tsharp));
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            binding_null_info.push_back(null_resources->ImageInfo(image_desc, tsharp));
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // Same as image_desc.NumBindings(stage), without fetching the T# again.
        const u32 num_bindings =
            mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex
                ? static_cast<u32>(tsharp.last_level - tsharp.base_level + 1)
                : 1u;
        const bool proxy_candidate = (sample_proxies || drive_redirect) && num_bindings == 1 &&
                                     !image_desc.needs_native && !image_desc.is_written &&
                                     mip_fallback_mode == Shader::MipStorageFallbackMode::None;

        auto& desc_entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        // DC_SCENE_DEBUG: proxied scene targets this binding reads at the native size, and why.
        const auto debug_native = [&](const VideoCore::Image& image) {
            if (!scene_debug_frame || proxy_candidate || !image.scene_proxy) return;
            std::printf("Scene native read: %s %016llx %s %ux%u needs_native %d written %d "
                        "bindings %u mip_fallback %d\n",
                        stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                        (unsigned long long)stage.pgm_hash,
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, int(image_desc.needs_native),
                        int(image_desc.is_written), num_bindings, int(mip_fallback_mode));
        };
        for (auto i = 0; i < num_bindings; i++) {
            // a plain binding (no mip override) of the same T# resolves to the same image
            // while no image was registered or unregistered.
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                desc_entry.found_generation == texture_cache.RegistryGeneration() &&
                !DcToggle::Disabled(DcToggle::TextureBindingMemo)) {
                desc_entry.pinned = bind_epoch;
                auto& [image_id, _] =
                    image_bindings.emplace_back(desc_entry.found_id, &desc_entry.found_desc);
                image_binding_entries.push_back(&desc_entry);
                binding_proxy_ok.push_back(proxy_candidate);
                binding_null_info.push_back(null_resources->ImageInfo(image_desc, tsharp));
                texture_cache.MarkFound(image_id);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                }
                debug_native(*image);
                if (image->binding.is_bound) {
                    image->binding.force_general |= image_desc.is_written;
                }
                image->binding.is_bound = 1u;
                continue;
            }
            auto& desc = image_desc_storage.emplace_back(desc_entry.desc);
            auto& [image_id, _] = image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(proxy_candidate);
            binding_null_info.push_back(null_resources->ImageInfo(image_desc, tsharp));

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            const u64 generation = texture_cache.RegistryGeneration();
            image_id = texture_cache.FindImage(desc);
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                generation == texture_cache.RegistryGeneration() &&
                desc_entry.pinned != bind_epoch) {
                desc_entry.found_generation = generation;
                desc_entry.found_id = image_id;
                desc_entry.found_desc = desc;
                desc_entry.view_memo = {};
            }
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            debug_native(*image);
            if (DcStats::mirror_skipping.load(std::memory_order_relaxed) && image->info.size.width == 768 &&
                image->info.size.height == 512 && DcStats::IsMirrorTarget(image->info.guest_address)) {
                if (DcStats::enabled) {
                    DcStats::NoteMirrorConsumer(image->info.guest_address,
                                                stage.pgm_hash ^ (image_desc.is_written ? (1ull << 63) : 0ull));
                }
                // A compute pass working from a picture that was not redrawn this frame would apply the same input
                // again (a simulation that accumulates, such as water on the windscreen, then jumps): it is dropped
                // together with the draws, so its result simply stays as it was.
                if (stage.sw_stage == Shader::SwStage::Compute && DcStats::MirrorStale(image->info.guest_address)) {
                    skip_mirror_dispatch = true;
                }
                // A draw into the mirror scene that reads one of its pictures is a feedback pass: learn its shader.
                if (!image_desc.is_written && stage.sw_stage != Shader::SwStage::Compute &&
                    Regs().color_buffers[0] && Regs().color_buffers[0].Pitch() == 768 &&
                    Regs().color_buffers[0].Height() == 512) {
                    DcStats::NoteMirrorFeedback(stage.pgm_hash);
                }
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // DC_RANGE_BARRIERS (default on, =0 off). A compute dispatch that samples an image and stores into it
    // binds the whole image in GENERAL, and every such dispatch emitted a full barrier: DriveClub's cube prefilter
    // (cs c56053b9, 54 dispatches a frame, one mip of one face each) ran one dispatch at a time, ~10 us each even for
    // 1x1 mips. Such a dispatch needs no barrier when what it reads does not
    // overlap what the dispatches since the last barrier wrote, and what it writes overlaps nothing they read or
    // wrote; any other access to the image (GetBarriers bumps access_epoch) ends that run.
    struct GeneralUse {
        VideoCore::ImageId id;
        boost::container::small_vector<VideoCore::SubresourceRange, 4> read, written;
        bool handled;
        bool narrowed;
    };
    boost::container::small_vector<GeneralUse, 4> general_uses;
    // DC_CUBE_LOD_RANGE (=2 default, =1, =0 off). The cube prefilter (cs c56053b9) samples the cube with one
    // explicit LOD, CB dword 22 converted from an integer, and stores one face of one mip. Its read range is the levels
    // that LOD selects (Vulkan level selection with the sampler's clamps and mip mode) instead of the whole view, so
    // the faces of one mip need no barrier between them. Gated on: sampler bias 0 (it applies to an explicit LOD), no
    // view minimum LOD, the ring copy of the CB (the bytes the GPU reads), one sampled image and one sampler.
    // =1 narrows only for an isotropic sampler (DC_ANISO forces anisotropy on this one), and a
    // linear mip mode keeps the next level as read (fetched with weight 0). =2 narrows at an integer LOD and samples
    // that dispatch with point mips and no anisotropy (the same texels and weights: one level, zero derivatives), after
    // CubeLodSelfTest showed on this GPU that the two samplers return identical bits (once per S# and format; a
    // failure keeps the whole view; DC_CUBE_LOD_RANGE_SELFTEST=0 skips it). Any doubt: the whole view.
    struct CubeLod {
        float lambda;
        bool linear;
        AmdGpu::Sampler sharp;
    };
    std::optional<CubeLod> cube_lod;
    u32 cube_sampler = 0; // BindSamplers: 1 isotropic, 2 point mips
    static const int cube_mode = [] {
        // Default =2; =0 off.
        const char* env = std::getenv("DC_CUBE_LOD_RANGE");
        return !env ? 2 : env[0] == '0' ? 0 : env[0] == '1' ? 1 : 2;
    }();
    if (cube_mode && RangeBarriers() && stage.sw_stage == Shader::SwStage::Compute &&
        stage.pgm_hash == 0xc56053b9 && stage.samplers.size() == 1 && !stage.buffers.empty() &&
        !stage.buffers[0].IsSpecial() && !stage.samplers[0].is_depth &&
        std::ranges::count_if(image_bindings, [](const auto& b) {
            return b.second->type != VideoCore::TextureCache::BindingType::Storage;
        }) == 1) {
        const RingBinding* ring = num_ring_stages ? FindRingBinding(stage, 0) : nullptr;
        const auto ssharp = prepared ? prepared->sampler_sharps[0] : stage.samplers[0].GetSharp(stage);
        const bool anisotropic = VideoCore::UsesAnisotropy(instance, ssharp, false);
        u32 lod = ~0u;
        if (ring && ring->size >= 23 * sizeof(u32) && ssharp.LodBias() == 0.0f &&
            ssharp.MinLod() <= ssharp.MaxLod() && (cube_mode == 2 || !anisotropic)) {
            const u8* ring_data = ring->host_copy ? constant_ring->HostCopy(ring->offset)
                                                  : constant_ring->Data(ring->offset);
            std::memcpy(&lod, ring_data + 22 * sizeof(u32), sizeof(lod));
            cube_lod = CubeLod{std::min(std::max(float(lod), ssharp.MinLod()), ssharp.MaxLod()),
                               ssharp.mip_filter == AmdGpu::MipFilter::Linear, ssharp};
        }
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            std::printf("DC_CUBE_LOD_RANGE: ring %s lod %u bias %.3f min %.3f max %.3f mip filter %u%s -> %s\n",
                        ring ? "yes" : "no", lod, ssharp.LodBias(), ssharp.MinLod(), ssharp.MaxLod(),
                        u32(ssharp.mip_filter.Value()), anisotropic ? " anisotropic" : "",
                        cube_lod ? "narrow" : "whole view");
        }
    }
    // DC_CUBE_LOD_RANGE=2: whether the swapped sampler samples like the game's on this GPU (CubeLodSelfTest).
    const auto cube_sampler_verified = [&](const AmdGpu::Sampler& game, const AmdGpu::Sampler& swapped,
                                           const VideoCore::ImageViewInfo& view) {
        static const bool skip = [] {
            const char* env = std::getenv("DC_CUBE_LOD_RANGE_SELFTEST");
            return env && env[0] == '0';
        }();
        if (skip) {
            return true;
        }
        static std::mutex mutex;
        static std::unordered_map<u64, bool> verified;
        // The test image is shaped like the sampled view: its format, swizzle, level count, and a cube view when the
        // shader samples the cube natively (seamless filtering across faces).
        const bool cube = view.type == AmdGpu::ImageType::Cube;
        const std::array<u32, 7> shape{u32(view.format),      view.range.extent.levels, u32(view.mapping.r),
                                       u32(view.mapping.g), u32(view.mapping.b),       u32(view.mapping.a),
                                       u32(cube)};
        const u64 hash = XXH3_64bits(&game, sizeof(game)) ^ (XXH3_64bits(shape.data(), sizeof(shape)) * 31);
        std::scoped_lock lk{mutex};
        if (const auto it = verified.find(hash); it != verified.end()) {
            return it->second;
        }
        const auto reference = texture_cache.GetSampler(game, Regs().ta_bc_base, false, 0.0f);
        const auto candidate = texture_cache.GetSampler(swapped, Regs().ta_bc_base, false, 0.0f, true);
        const bool ok = CubeLodSelfTest(instance, reference, candidate, view.format, view.range.extent.levels,
                                        view.mapping,
                                        VideoCore::UsesAnisotropy(instance, game, false)
                                            ? "game sampler (anisotropic) vs point mips, isotropic"
                                            : "game sampler vs point mips, isotropic",
                                        cube);
        verified.emplace(hash, ok);
        return ok;
    };
    if (RangeBarriers() && stage.sw_stage == Shader::SwStage::Compute) {
        for (const auto& [id, desc_ptr] : image_bindings) {
            if (!id) {
                continue;
            }
            const auto& image = texture_cache.GetImage(id);
            if (!image.binding.force_general || image.binding.is_target || image.info.props.is_depth ||
                image.scene_proxy) {
                continue;
            }
            const auto it = std::ranges::find(general_uses, id, &GeneralUse::id);
            GeneralUse& use =
                it != general_uses.end() ? *it : general_uses.emplace_back(GeneralUse{id, {}, {}, false, false});
            const bool stored = desc_ptr->type == VideoCore::TextureCache::BindingType::Storage;
            auto range = desc_ptr->view_info.range;
            if (!stored && cube_lod && range.extent.levels > 0 && desc_ptr->view_info.min_lod == 0) {
                // Vulkan: d' = clamp(lambda, 0, q); nearest: ceil(d' + 0.5) - 1 or floor(d' + 0.5) (both
                // allowed); linear: floor(d') and min(floor(d') + 1, q).
                const u32 q = range.extent.levels - 1;
                const float d = std::min(std::max(cube_lod->lambda, 0.0f), float(q));
                const bool integer = float(u32(d)) == d;
                bool narrow = true;
                u32 lo, hi;
                if (cube_mode == 2) {
                    // One level, sampled with point mips and no anisotropy.
                    auto swapped = cube_lod->sharp;
                    swapped.mip_filter.Assign(AmdGpu::MipFilter::Point);
                    narrow = integer && cube_sampler_verified(cube_lod->sharp, swapped, desc_ptr->view_info);
                    lo = hi = u32(d);
                } else if (cube_lod->linear) {
                    lo = u32(std::floor(d));
                    hi = std::min(lo + 1, q);
                } else {
                    lo = u32(std::ceil(d + 0.5f)) - 1;
                    hi = std::min(u32(std::floor(d + 0.5f)), q);
                }
                if (narrow) {
                    const auto view = range;
                    range.base.level += lo;
                    range.extent.levels = hi - lo + 1;
                    use.narrowed = true;
                    cube_sampler = cube_mode == 2 ? 3 : 0;
                    static std::atomic<u32> logged{0};
                    if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
                        std::printf("DC_CUBE_LOD_RANGE: image %llx lambda %.3f %s view [mip %u+%u] -> reads [mip "
                                    "%u+%u layer %u+%u]%s\n",
                                    static_cast<unsigned long long>(image.info.guest_address), cube_lod->lambda,
                                    cube_lod->linear ? "linear" : "nearest", view.base.level, view.extent.levels,
                                    range.base.level, range.extent.levels, range.base.layer, range.extent.layers,
                                    cube_sampler ? " (point mips, isotropic)" : "");
                    }
                }
            }
            (stored ? use.written : use.read).push_back(range);
        }
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 binding_index = 0; binding_index < image_bindings.size(); ++binding_index) {
        auto& [image_id, desc_ptr] = image_bindings[binding_index];
        auto* memo_entry = image_binding_entries[binding_index];
        const auto& desc = *desc_ptr;
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.push_back(binding_null_info[binding_index]);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                auto& rebind_desc = image_desc_storage.emplace_back(desc);
                desc_ptr = &rebind_desc;
                image_id = texture_cache.FindImage(rebind_desc);
                memo_entry = nullptr;
                set_ok = false;
            }

            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            auto& image_view = texture_cache.FindTexture(
                image_id, desc, memo_entry ? &memo_entry->view_memo : nullptr, !on_helper);
            const auto binding = image.binding;

            // Upscaling: the draw scaling the game's picture into the display buffer gets it
            // upscaled by FSR or DLSS (DriveAA::OnComposite) and samples that instead, below.
            if (drive_redirect && composite_pending && binding_proxy_ok[binding_index] && !is_storage &&
                !binding.is_target && drive_aa->WantsComposite(image)) {
                drive_aa->OnComposite(image_id);
            }
            // HDR output: the scene picture the composite samples (the upscaled one when it
            // stands in), copied with the picture before the UI.
            if (hdr_capture_next && fg_in_display && !on_helper && !is_storage) {
                if (drive_redirect && drive_aa->Redirects(image_id)) {
                    hdr_scene_upscaled = true;
                } else if (image.info.pixel_format == vk::Format::eB10G11R11UfloatPack32 &&
                           (!hdr_scene_image ||
                            u64(image.info.size.width) * image.info.size.height >
                                u64(texture_cache.GetImage(hdr_scene_image).info.size.width) *
                                    texture_cache.GetImage(hdr_scene_image).info.size.height)) {
                    hdr_scene_image = image_id;
                }
            }
            if (drive_redirect && binding_proxy_ok[binding_index] && !is_storage &&
                !binding.force_general && !binding.is_target && drive_aa->Redirects(image_id)) {
                vk::ImageView redirected;
                vk::ImageLayout redirected_layout;
                drive_aa->Redirect(image_view.info.mapping, redirected, redirected_layout);
                image.usage.texture = 1u;
                image_infos.emplace_back(VK_NULL_HANDLE, redirected, redirected_layout);
                set_ok = false;
                continue;
            }
            // a proxied scene image sampled with normalized coordinates reads the proxy:
            // no resample to the native size (the native image is not touched).
            if (binding_proxy_ok[binding_index] && !is_storage && !binding.force_general &&
                !binding.is_target &&
                !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                if (const auto proxy = scene_targets->SampleProxy(image, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, proxy->view, proxy->layout);
                    if (set_ok && binding_index < resolved.size()) {
                        resolved[binding_index] = {image_id, proxy->view, image.backing,
                                                   desc.view_info.range, true};
                    }
                    ++proxy_samples;
                    continue;
                }
            }
            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                const auto use = std::ranges::find(general_uses, image_id, &GeneralUse::id);
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else if (use != general_uses.end()) {
                    // DC_RANGE_BARRIERS: once per image and dispatch.
                    if (!use->handled) {
                        use->handled = true;
                        const bool joined = ContinueGeneralRun(image, use->read, use->written);
                        if (use->narrowed) {
                            static std::atomic<u64> cube_skips{0}, cube_total{0};
                            cube_skips.fetch_add(joined, std::memory_order_relaxed);
                            if ((cube_total.fetch_add(1, std::memory_order_relaxed) & 2047) == 0) {
                                std::printf("DC_CUBE_LOD_RANGE: %llu of %llu dispatches without a barrier\n",
                                            static_cast<unsigned long long>(cube_skips.load()),
                                            static_cast<unsigned long long>(cube_total.load()));
                            }
                        }
                        if (!joined) {
                            barrier |= runtime.Transit(
                                &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
                            auto& run = image.backing->general_ranges;
                            run.read.assign(use->read.begin(), use->read.end());
                            run.written.assign(use->written.begin(), use->written.end());
                            run.epoch = image.backing->access_epoch;
                            run.valid = true;
                        }
                    }
                } else {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
                }
            } else {
                if (is_storage) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    if (FrameCapture::Active() && stage.sw_stage == Shader::SwStage::Vertex &&
                        !image.info.props.is_depth) {
                        DumpVertexTexture(instance, scheduler, runtime, image);
                    }
                    barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            Vr::Multiview::NoteImage(image, is_storage); // VR multiview
            if (FrameCapture::Active()) {
                FrameCapture::Sampled(image.info, is_storage);
            }

            vk::ImageView view = *image_view.image_view;
            vk::ImageLayout layout = image.backing->state.layout;
            if (upscaler->Enabled()) {
                // the display pass reads the upscaled frame (scaled presets).
                upscaler->RedirectSampled(image_id, image_view.info, view, layout);
            }
            image_infos.emplace_back(VK_NULL_HANDLE, view, layout);
            if (set_ok && binding_index < resolved.size()) {
                resolved[binding_index] = {image_id, *image_view.image_view, image.backing,
                                           desc.view_info.range};
                set_ok = !is_storage && !binding.force_general && !binding.is_target;
            }
        }
    }
    if (set_ok && image_bindings.size() == stage.images.size()) {
        // Remember the set: the same T#s resolve the same way while no image is (un)registered.
        // Membership only: a form switch changes the image's backing, which the hit path checks per entry.
        set_slot->generation = texture_cache.MembershipGeneration();
        set_slot->scene_generation = scene_targets->Generation();
        set_slot->count = static_cast<u32>(stage.images.size());
        std::copy_n(resolved.begin(), set_slot->count, set_slot->entries.begin());
    } else if (set_slot) {
        set_slot->key = 0;
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& desc = *image_bindings[image_binding_idx].second;
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];
        set_write.pBufferInfo = nullptr;
        set_write.pTexelBufferView = nullptr;

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    BindSamplers(stage, prepared, binding, write_index, cube_sampler);
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index, u32 sampler0) {
    for (u32 sampler_index = 0; sampler_index < stage.samplers.size(); ++sampler_index) {
        const auto& sampler = stage.samplers[sampler_index];
        auto ssharp =
            prepared ? prepared->sampler_sharps[sampler_index] : sampler.GetSharp(stage);
        // DC_CUBE_LOD_RANGE=2 (BindTextures): sampler 0 with point mips (2) and without anisotropy (1).
        const bool isotropic = sampler_index == 0 && (sampler0 & 1);
        if (sampler_index == 0 && (sampler0 & 2)) {
            ssharp.mip_filter.Assign(AmdGpu::MipFilter::Point);
        }
        const auto vk_sampler = texture_cache.GetSampler(
            ssharp, Regs().ta_bc_base, sampler.is_depth, sampler.is_depth ? 0.0f : sampler_lod_bias, isotropic);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
        set_write.pBufferInfo = nullptr;
        set_write.pTexelBufferView = nullptr;
    }
}

Rasterizer::BeginSignature Rasterizer::MakeBeginSignature(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    BeginSignature sig;
    const u32 num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_color && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        sig.ids[cb] = cb_descs[cb].first;
        if (cb_descs[cb].first) {
            sig.views[cb] = cb_descs[cb].second.view_info;
        }
        sig.color_samples[cb] = key.color_samples[cb];
    }
    sig.ids[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.first;
    if (db_desc.first) {
        sig.views[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.second.view_info;
    }
    sig.mrt_mask = key.mrt_mask;
    sig.num_samples = key.num_samples;
    sig.motion = key.motion_vectors;
    sig.scene_started = scene_started;
    sig.raster_scaling = upscaler->RasterScaling();
    sig.upscaler_state = upscaler->RedirectState();
    sig.generation = texture_cache.RegistryGeneration();
    std::memcpy(&sig.depth_control, &regs.depth_control, sizeof(u32));
    sig.depth_valid = regs.depth_buffer.DepthValid();
    sig.stencil_valid = regs.depth_buffer.StencilValid();
    return sig;
}

bool Rasterizer::BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                                     u32 first_image_idx, bool& barrier, TextureSet*& slot) {
    const u32 count = static_cast<u32>(stage.images.size());
    // without a prepared draw (draw preparation is off in DriveClub) the T# hashes are
    // computed here from the current user data, so the set memo works on its own. Opt out with
    // DC_TEXTURE_SET_LOCAL=0.
    static const bool local_sets = [] {
        const char* env = std::getenv("DC_TEXTURE_SET_LOCAL");
        return !(env && env[0] == '0');
    }();
    if ((!prepared && !local_sets) || count == 0 || count > TextureSet::MaxImages ||
        DcToggle::Disabled(DcToggle::TextureSetMemo) || FrameCapture::Active()) {
        return false;
    }
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            return false;
        }
    }
    std::array<u64, TextureSet::MaxImages> local_hashes;
    const u64* image_hashes = prepared ? prepared->image_hashes : local_hashes.data();
    if (!prepared) {
        for (u32 i = 0; i < count; ++i) {
            local_hashes[i] = ImageDescHash(stage.images[i].GetSharp(stage), stage.images[i]);
        }
    }
    u64 key = reinterpret_cast<u64>(&stage) * 0x9E3779B97F4A7C15ull;
    for (u32 i = 0; i < count; ++i) {
        key = (key ^ image_hashes[i]) * 0xFF51AFD7ED558CCDull;
        key ^= key >> 32;
    }
    key |= 1; // 0 marks an empty slot
    auto& set = texture_sets[key % texture_sets.size()];
    slot = &set;
    const u64 generation = texture_cache.MembershipGeneration();
    const bool match = set.key == key && set.stage == &stage && set.count == count &&
                       set.generation == generation &&
                       set.scene_generation == scene_targets->Generation() &&
                       std::equal(set.hashes.begin(), set.hashes.begin() + count,
                                  image_hashes);
    if (!match) {
        ++texture_set_why[set.key != key ? 0 : set.generation != generation ? 1 : 3];
        ++texture_set_misses;
        set.key = key;
        set.stage = &stage;
        set.count = 0;
        set.generation = ~0ull;
        std::copy_n(image_hashes, count, set.hashes.begin());
        return false;
    }
    // Every image still has the backing its view belongs to and needs no refresh.
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        // Proxy entries need a current proxy; native entries of a proxied image go through
        // BindTextures, which may sample the proxy instead.
        const bool proxies_on = !DcToggle::Disabled(DcToggle::SampleSceneProxies);
        if (image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || image.binding.force_general ||
            drive_aa->Redirects(entry.id) || !texture_cache.IsUpToDate(entry.id) ||
            (entry.proxy ? !proxies_on ||
                               !scene_targets->ProxyCurrent(image, entry.range.base.level,
                                                            entry.range.extent.levels)
                         : image.scene_proxy && proxies_on) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(entry.id))) {
            ++texture_set_why[2];
            ++texture_set_misses;
            set.generation = ~0ull;
            return false;
        }
    }
    ++texture_set_hits;
    slot = nullptr;
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            const auto& desc = stage.images[i];
            image_infos.push_back(null_resources->ImageInfo(
                desc, prepared ? prepared->image_sharps[i] : desc.GetSharp(stage)));
            continue;
        }
        texture_cache.MarkFound(entry.id);
        auto& image = texture_cache.GetImage(entry.id);
        image.binding.is_bound = 1u;
        bound_images.emplace_back(entry.id);
        image.usage.texture = 1u;
        if (entry.proxy) {
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     scene_targets->PrepareSample(image, entry.range.base.level));
            ++proxy_samples;
            continue;
        }
        const auto new_layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
        barrier |= runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                                   vk::AccessFlagBits2::eShaderRead, entry.range);
        image_infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
    }
    (void)first_image_idx;
    return true;
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    // RenderStateMemo (see BeginMemo).
    const bool memo_on = !DcToggle::Disabled(DcToggle::RenderStateMemo) && !FrameCapture::Active();
    if (DcStats::enabled && ((begin_memo_hits + begin_memo_misses) & 0x3FFFF) == 0x3FFFF) {
        std::printf("Render state memo: %llu hits, %llu misses; texture sets: %llu hits, %llu "
                    "misses\n",
                    static_cast<unsigned long long>(begin_memo_hits),
                    static_cast<unsigned long long>(begin_memo_misses),
                    static_cast<unsigned long long>(texture_set_hits),
                    static_cast<unsigned long long>(texture_set_misses));
        std::printf("  texture set misses: other key %llu, generation %llu, image check %llu, "
                    "other %llu\n",
                    (unsigned long long)texture_set_why[0], (unsigned long long)texture_set_why[1],
                    (unsigned long long)texture_set_why[2], (unsigned long long)texture_set_why[3]);
        std::printf("  scene proxies sampled directly: %llu bindings\n",
                    static_cast<unsigned long long>(proxy_samples));
        std::printf("  dynamic state memo: %llu hits, %llu misses\n",
                    static_cast<unsigned long long>(dyn_memo_hits),
                    static_cast<unsigned long long>(dyn_memo_misses));
        dyn_memo_hits = dyn_memo_misses = 0;
        proxy_samples = 0;
        texture_set_why = {};
        begin_memo_hits = begin_memo_misses = texture_set_hits = texture_set_misses = 0;
    }
    if (memo_on) {
        const auto& regs = Regs();
        const auto& key = pipeline->GetGraphicsKey();
        const auto& sig = begin_memo.signature;
        u32 depth_ctrl = 0;
        std::memcpy(&depth_ctrl, &regs.depth_control, sizeof(u32));
        bool usable = begin_memo.valid && scheduler.IsRenderingWith(begin_memo.state) &&
                      !regs.depth_render_control.depth_clear_enable &&
                      !regs.depth_render_control.stencil_clear_enable &&
                      sig.generation == texture_cache.RegistryGeneration() &&
                      sig.mrt_mask == key.mrt_mask && sig.num_samples == key.num_samples &&
                      sig.motion == key.motion_vectors && sig.scene_started == scene_started &&
                      sig.depth_control == depth_ctrl &&
                      sig.depth_valid == regs.depth_buffer.DepthValid() &&
                      sig.stencil_valid == regs.depth_buffer.StencilValid() &&
                      sig.ids[AmdGpu::NUM_COLOR_BUFFERS] == db_desc.first &&
                      sig.raster_scaling == upscaler->RasterScaling() &&
                      sig.upscaler_state == upscaler->RedirectState();
        if (usable && db_desc.first) {
            const auto& image = texture_cache.GetImage(db_desc.first);
            usable = !image.binding.is_bound && !image.binding.needs_rebind &&
                     sig.views[AmdGpu::NUM_COLOR_BUFFERS] == db_desc.second.view_info;
        }
        if (usable) {
            const u32 num_color = std::bit_width(key.mrt_mask);
            for (u32 cb = 0; cb < num_color && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
                const auto id = cb_descs[cb].first;
                if (sig.ids[cb] != id || sig.color_samples[cb] != key.color_samples[cb]) {
                    usable = false;
                    break;
                }
                if (id) {
                    const auto& image = texture_cache.GetImage(id);
                    if (image.binding.is_bound || image.binding.needs_rebind ||
                        sig.views[cb] != cb_descs[cb].second.view_info) {
                        usable = false;
                        break;
                    }
                }
            }
        }
        if (usable) {
            ++begin_memo_hits;
            attachment_feedback_loop = false;
            push_data.scene_size = begin_memo.scene_size;
            target_scale = begin_memo.target_scale;
            return begin_memo.state;
        }
        ++begin_memo_misses;
    }
    begin_memo.valid = false;
    RenderState state = BeginRenderingFull(pipeline);
    if (memo_on && !attachment_feedback_loop) {
        // (is_clear of the depth attachment shares its bytes with has_depth.)
        bool clears = state.depth_stencil_attachment.depth_clear ||
                      state.depth_stencil_attachment.stencil_clear;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            clears |= state.color_attachments[i].is_clear != 0;
        }
        if (!clears) {
            // Recomputed after the full path: it may have started the scene (scene_started).
            begin_memo = {true, MakeBeginSignature(pipeline), state, push_data.scene_size,
                          target_scale};
        }
    }
    return state;
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    using VulkanUpscalerTarget = TemporalUpscaler::Target;
    VulkanUpscalerTarget redirect{};
    bool color_redirected = false, depth_redirected = false;
    std::pair<u32, u32> guest_extent{1, 1};
    std::pair<vk::ImageView, vk::ImageLayout> original_color{};
    const auto& regs = Regs();
    const auto& key = pipeline->GetGraphicsKey();
    if (std::popcount(key.mrt_mask & 0x7f) >= 5 && db_desc.first &&
        scene_targets->EligibleScene(texture_cache.GetImage(db_desc.first))) scene_started = true;
    // A proxy attachment cannot represent MSAA or a feedback loop that reads the
    // same image through the guest's native descriptor during this draw.
    bool reduced = scene_started && upscaler->RasterScaling() && key.num_samples == 1;
    // DC_SCENE_DEBUG=<file>: once the file exists, why the passes of one frame keep the
    // native size (see NoteFrameStart).
    const bool debug_pass = scene_debug_frame && scene_started;
    std::string why;
    if (debug_pass) {
        why = fmt::format("pass vs {:08x} ps {:08x} mrt {:#x} samples {} raster_scaling {}:",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          key.mrt_mask ? pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash
                                       : 0,
                          key.mrt_mask, u32(key.num_samples), upscaler->RasterScaling());
    }
    // Only this pass's attachments: slots past the mask's width keep earlier passes' targets,
    // often the G-buffer images the lighting passes sample (bound), which kept those native.
    const u32 num_attachments = DcToggle::Disabled(DcToggle::SceneAttachmentsOnly)
                                    ? u32(cb_descs.size())
                                    : u32(std::bit_width(key.mrt_mask));
    // All attachments of a reduced pass share one proxy size (scene or half resolution).
    std::optional<SceneResolution::Size> pass_size;
    const auto same_size = [&](const VideoCore::Image& image, u32 level) {
        const auto proxy = scene_targets->ProxySize(image, level);
        if (!pass_size) pass_size = proxy;
        return *pass_size == proxy;
    };
    for (u32 cb = 0; cb < num_attachments; ++cb) {
        const auto& [id, desc] = cb_descs[cb];
        if (id) {
            const auto& image = texture_cache.GetImage(id);
            // Mip levels of eligible chains have their own proxies (SceneTargets::Get).
            if (!scene_targets->Eligible(image) || image.binding.is_bound ||
                image.binding.needs_rebind || desc.view_info.range.base.layer ||
                !same_size(image, desc.view_info.range.base.level)) reduced = false;
            if (debug_pass) {
                why += fmt::format(" [{} {}x{} eligible {} bound {} rebind {} level {} layer {}]",
                                   vk::to_string(image.info.pixel_format), image.info.size.width,
                                   image.info.size.height, scene_targets->Eligible(image),
                                   u32(image.binding.is_bound), u32(image.binding.needs_rebind),
                                   desc.view_info.range.base.level,
                                   desc.view_info.range.base.layer);
            }
        }
    }
    if (db_desc.first && (!scene_targets->Eligible(texture_cache.GetImage(db_desc.first)) ||
                          !same_size(texture_cache.GetImage(db_desc.first), 0))) {
        reduced = false;
    }
    if (debug_pass) {
        if (db_desc.first) {
            const auto& depth = texture_cache.GetImage(db_desc.first);
            why += fmt::format(" depth [{} {}x{} eligible {}]",
                               vk::to_string(depth.info.pixel_format), depth.info.size.width,
                               depth.info.size.height, scene_targets->Eligible(depth));
        }
        std::printf("Scene pass: reduced %d %s\n", reduced, why.c_str());
    }
    push_data.scene_size = reduced ? SceneResolution::Pack(scene_targets->Size()) : 0;
    if (DcStats::enabled) {
        if constexpr (DC_DIAGNOSTICS) DcStats::reduced_draws.fetch_add(reduced, std::memory_order_relaxed);
        if constexpr (DC_DIAGNOSTICS) DcStats::scene_draws.fetch_add(scene_started, std::memory_order_relaxed);
    }
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            last_targets[cb].generation = ~0ULL; // FindImage may rewrite the description
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsColorMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchColorMeta(col_buf.CmaskAddress(), slice);

        if (reduced) {
            // The native image is resolved lazily when a shader/copy actually reads it.
        } else if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image->usage.render_target = 1u;
        if (cb == 0 && upscaler->Enabled()) {
            color_redirected = upscaler->RedirectColor(image_id, desc.view_info, redirect);
            if (color_redirected) {
                guest_extent = {image->info.size.width, image->info.size.height};
                original_color = {attachment.image_view, attachment.image_layout};
                attachment.image_view = redirect.view;
                attachment.image_layout = redirect.layout;
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        // A fast clear through HTILE resets depth and stencil together: left uncleared, stencil
        // keeps old marks wherever the frame draws nothing (open sky), which hides the snow there.
        const bool is_meta_clear = texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            is_meta_clear;
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable || is_meta_clear;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                // DC_FEWER_BARRIERS: the layout textures sample depth in, also without stencil,
                                // so a read-only depth target that is also sampled stops flipping between two
                                // read-only layouts (a barrier each time).
                                : has_stencil || VideoCore::FewerBarriers()
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eDepthReadOnlyOptimal;
        // DC_FEWER_BARRIERS: a pass that clears depth or stencil writes them whatever the draw's write enables
        //: it gets a writable layout and write access.
        const bool clears = (is_depth_clear && regs.depth_buffer.DepthValid()) ||
                            (is_stencil_clear && regs.depth_buffer.StencilValid());
        if (VideoCore::FewerBarriers() && clears &&
            (new_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
             new_layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
             new_layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal)) {
            new_layout = has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                     : vk::ImageLayout::eDepthAttachmentOptimal;
        }
        // DC_FEWER_BARRIERS: a read-only depth target only reads (its store op is NONE, vk_scheduler.cpp
        // BeginRendering), so sampling it next needs no barrier.
        const bool depth_read_only = VideoCore::FewerBarriers() &&
                                     (new_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                                      new_layout == vk::ImageLayout::eDepthReadOnlyOptimal);
        if (!reduced) needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         depth_read_only ? vk::AccessFlagBits2::eDepthStencilAttachmentRead
                                                         : vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                                               vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        // the view info marks depth writes as is_storage, which only changes the view's storage usage;
        // passes with and without depth writes attach one view so they can continue each other's render pass.
        auto attachment_info = desc.view_info;
        attachment_info.is_storage = false;
        attachment.image_view = attachment_info.is_storage == desc.view_info.is_storage
                                    ? *image_view.image_view
                                    : *image.FindView(attachment_info, false).image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image.usage.depth_target = true;
        if (upscaler->Enabled()) {
            VulkanUpscalerTarget depth_redirect;
            depth_redirected = upscaler->RedirectDepth(image_id, depth_redirect);
            if (depth_redirected) {
                guest_extent = {image.info.size.width, image.info.size.height};
                attachment.image_view = depth_redirect.view;
                attachment.image_layout = depth_redirect.layout;
                redirect = depth_redirect;
            }
        }
    } else {
        state.depth_stencil_attachment = {};
    }

    // a pass drawn into the upscaler's output-size images (UI, display pass): every
    // attachment must be redirected, viewports and scissors are scaled.
    target_scale = {1.0f, 1.0f};
    if (color_redirected || depth_redirected) {
        u32 color_targets = 0;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            color_targets += state.color_attachments[cb].image_view ? 1 : 0;
        }
        const bool has_depth = bool(db_desc.first);
        if ((color_targets > 0 && !color_redirected) || (has_depth && !depth_redirected) ||
            color_targets > 1) {
            static u32 warned = 0;
            if (warned < 8) {
                ++warned;
                const auto describe = [&](VideoCore::ImageId id) {
                    if (!id) {
                        return std::string{"-"};
                    }
                    const auto& info = texture_cache.GetImage(id).info;
                    return fmt::format("{:#x} {}x{} {}", info.guest_address, info.size.width,
                                       info.size.height, vk::to_string(info.pixel_format));
                };
                std::printf("Upscaler: pass not redirected (color %s: %s, depth %s: %s, %u "
                            "targets)\n",
                            color_redirected ? "yes" : "no", describe(cb_descs[0].first).c_str(),
                            depth_redirected ? "yes" : "no", describe(db_desc.first).c_str(),
                            state.num_color_attachments);
            }
            if (color_redirected) {
                state.color_attachments[0].image_view = original_color.first;
                state.color_attachments[0].image_layout = original_color.second;
            }
            if (depth_redirected) {
                auto& depth_image = texture_cache.GetImage(db_desc.first);
                state.depth_stencil_attachment.image_view =
                    *texture_cache.FindDepthTarget(db_desc.first, db_desc.second).image_view;
                state.depth_stencil_attachment.image_layout = depth_image.backing->state.layout;
            }
        } else {
            state.width = redirect.width;
            state.height = redirect.height;
            // The UI movie viewport is now 1920x1080 even when the scene is 960x540.
            // A native viewport (or native window-space UI vertices) must not be doubled
            // again. The final display copy still uses the guest render-size coordinates.
            const auto& viewport = regs.viewports[0];
            const bool native_coordinates = redirect.native_ui &&
                (UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2) ||
                 (regs.IsClipDisabled() && !regs.viewport_control.xscale_enable &&
                  !regs.viewport_control.yscale_enable));
            target_scale = UiComposition::Scale(guest_extent.first, guest_extent.second,
                                                redirect.width, redirect.height,
                                                native_coordinates);
        }
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    if (reduced) {
        // Half-resolution passes keep the scene's factor (proxy / native = scene / 1920).
        const auto size = scene_targets->Size();
        const auto proxy = pass_size.value_or(size);
        state.width = proxy.width;
        state.height = proxy.height;
        target_scale = {float(size.width) / 1920.0f, float(size.height) / 1080.0f};
    }
    state.view_mask = Vr::Multiview::PassViewMask(texture_cache, cb_descs, state.num_color_attachments,
                                                  db_desc); // VR multiview
    // VR foveated rendering: the scene passes at the render size (two-eye ones in true stereo; in AFR each frame is
    // one eye), from the G-buffer to the anti-aliasing (not the HUD, the post-processing or the half-size passes).
    state.shading_rate_view = vk::ImageView{};
    if ((state.view_mask || !Vr::Multiview::Requested()) && Vr::Foveation::Supported()) {
        u32 render_w = 0, render_h = 0;
        const bool render_size = Vr::Fixes::RenderSize(render_w, render_h) && state.width == render_w &&
                                 state.height == render_h;
        if (render_size && std::popcount(key.mrt_mask & 0x7f) >= 3 && db_desc.first) {
            vr_ffr_scene = true; // the G-buffer pass
        }
        if (render_size && vr_ffr_scene) {
            // Only passes that draw the scene's geometry (with its depth). The full-screen passes after it stay at the
            // full rate: without the game's TAA (VR leaves it out) nothing ends the scene before the post-processing,
            // and the game's FXAA at the coarse rates darkened all but the middle. The passes left out are logged once.
            const bool geometry = bool(db_desc.first);
            if (geometry) {
                state.shading_rate_view = Vr::Foveation::Prepare(instance, scheduler, state.width, state.height);
            }
        }
        // DC_VR_FFR_EXTRA (the launcher's "Foveated reflections and occlusion", vr.ini ffr_extra = 1): the
        // reflection trace (full size, no depth) and the ambient occlusion (half size) at the eye's rates too. They
        // follow the G-buffer in the frame; measured on a Quest 2 at 100%: 56.3 -> 58.4 FPS, not seen in the headset.
        static const bool ffr_extra = std::getenv("DC_VR_FFR_EXTRA") != nullptr;
        if (ffr_extra && vr_ffr_scene && !state.shading_rate_view) {
            const Shader::Info* extra_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const u64 extra_ps = extra_fs ? extra_fs->pgm_hash : 0;
            if (extra_ps == 0x558fbbd4ull || extra_ps == 0xbf511478ull) {
                state.shading_rate_view = Vr::Foveation::Prepare(instance, scheduler, state.width, state.height);
            }
        }
        if (render_size && vr_ffr_scene) {
            const bool geometry = bool(db_desc.first);
            static std::mutex seen_mutex;
            static std::vector<std::pair<u64, u64>> seen;
            const u64 vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
            const Shader::Info* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const u64 ps = fs ? fs->pgm_hash : 0;
            std::scoped_lock lock{seen_mutex};
            if (!geometry && seen.size() < 32 && std::find(seen.begin(), seen.end(), std::pair{vs, ps}) == seen.end()) {
                seen.emplace_back(vs, ps);
                std::printf("VR: foveated rendering leaves out the full-screen pass vs %08x ps %08x (colour targets "
                            "0x%02x)\n",
                            u32(vs), u32(ps), u32(key.mrt_mask & 0xff));
                std::fflush(stdout);
            }
        }
    }
    if (FrameCapture::Active()) {
        std::array<const VideoCore::ImageInfo*, AmdGpu::NUM_COLOR_BUFFERS> colors{};
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            if (cb_descs[cb].first) {
                colors[cb] = &texture_cache.GetImage(cb_descs[cb].first).info;
            }
        }
        const auto* depth =
            db_desc.first ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        FrameCapture::BeginPass(colors.data(), state.num_color_attachments, depth);
    }
    // object motion vector attachment of G-buffer pipelines.
    if (key.motion_vectors) {
        object_motion->Attach(state, state.width, state.height);
    }
    // a pass without attachments kept the maximum framebuffer size (16384x16384, 65535 layers), which a
    // tile-based GPU walks tile by tile. Its fragments (occlusion queries count them) all lie inside the
    // screen, window and generic scissors, so the pass ends where they end.
    bool any_attachment = state.depth_stencil_attachment.image_view != vk::ImageView{};
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        any_attachment |= state.color_attachments[cb].image_view != vk::ImageView{};
    }
    static const bool empty_pass_scissor = [] {
        const char* env = std::getenv("DC_EMPTY_PASS_SCISSOR");
        return !(env && *env == '0');
    }();
    if (!any_attachment && empty_pass_scissor) {
        const s32 offset_x = regs.window_scissor.window_offset_disable ? 0 : regs.window_offset.window_x_offset;
        const s32 offset_y = regs.window_scissor.window_offset_disable ? 0 : regs.window_offset.window_y_offset;
        const s32 right = std::min({s32(regs.screen_scissor.bottom_right_x),
                                    s32(regs.window_scissor.bottom_right_x) + offset_x,
                                    s32(regs.generic_scissor.bottom_right_x) + offset_x});
        const s32 bottom = std::min({s32(regs.screen_scissor.bottom_right_y),
                                     s32(regs.window_scissor.bottom_right_y) + offset_y,
                                     s32(regs.generic_scissor.bottom_right_y) + offset_y});
        state.width = u16(std::clamp<s32>(right, 1, state.width));
        state.height = u16(std::clamp<s32>(bottom, 1, state.height));
        state.num_layers = 1;
    }
    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = CbExtent(0);
    const auto& mrt1_hint = CbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{Regs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{Regs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 Regs().color_buffers[0].Address(),
                                 Regs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = Regs();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = Regs().depth_view.slice_start;
    sub_range.extent.layers = Regs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    // DC_DEPTH_COPY_ASPECTS (default on, off on GCN AMD GPUs, =0 off, =1 on): only the planes the guest copies (force_z / force_stencil
    // dirty+valid) instead of both planes of a D32S8 image. A correctness change: this path never ran in a race
    //, so it is unmeasured; the ~1 ms once blamed on it was the depth->R32F form copy.
    static const bool aspects_only = [] {
        const char* env = std::getenv("DC_DEPTH_COPY_ASPECTS");
        return env ? env[0] != '0' : !g_gcn_conservative_paths.load(std::memory_order_relaxed);
    }();
    vk::ImageAspectFlags aspects = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
    if (aspects_only) {
        aspects = (is_depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlags{}) |
                  (is_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlags{});
    }
    if (DcStats::enabled) {
        static std::mutex logged_mutex;
        static std::unordered_set<VAddr> logged;
        std::scoped_lock lk{logged_mutex};
        if (logged.size() < 16 && logged.insert(regs.depth_buffer.DepthWriteAddress()).second) {
            std::printf("Depth-stencil copy %#llx -> %#llx %ux%u %s, depth %d stencil %d, layers %u+%u\n",
                        static_cast<unsigned long long>(regs.depth_buffer.DepthAddress()),
                        static_cast<unsigned long long>(regs.depth_buffer.DepthWriteAddress()),
                        write_image.info.size.width, write_image.info.size.height,
                        vk::to_string(write_image.info.pixel_format).c_str(), int(is_depth), int(is_stencil),
                        sub_range.base.layer, sub_range.extent.layers);
        }
    }
    runtime.CopyDepthStencil(&read_image, &write_image, aspects, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    DrainDrawPipe(); // stage B must be idle before this thread records (the queued stores included)
    buffer_cache.ApplyQueuedStores(); // guest stores emulated before this work
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        if (texture_cache.ClearMeta(address)) {
            begin_memo.valid = false; // as in IsComputeMetaClear (the draw pipe is drained above)
        }
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        if constexpr (DC_DIAGNOSTICS) DcTrace::writer_tag.store(0xF111000000000000ull | num_bytes, std::memory_order_relaxed);
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
    buffer_cache.NoteBindingsRecorded(); // the fill that wrote the stamped window is recorded
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    DrainDrawPipe(); // stage B must be idle before this thread records (the queued stores included)
    buffer_cache.ApplyQueuedStores(); // guest stores emulated before this work
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        if constexpr (DC_DIAGNOSTICS) DcTrace::writer_tag.store(0xC0B7000000000000ull | (src & 0xffffffffffull), std::memory_order_relaxed);
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
    buffer_cache.NoteBindingsRecorded(); // the copy that wrote the stamped window is recorded
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    DrainDrawPipe();
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::OnWriteFault(VAddr addr, bool assume_locks) {
    DrainDrawPipe();
    if (!InvalidateMemory(addr, 8, assume_locks)) {
        return false;
    }
    buffer_cache.ExtendWriteFault(addr);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsRangeGpuWritten(VAddr addr, u64 size) {
    if (!IsMapped(addr, size)) {
        return true;
    }
    return buffer_cache.IsRangeGpuWritten(addr, size); // lock-free (gpu_byte_map.h)
}

bool Rasterizer::StoreUntracked(VAddr addr, const void* data, u32 size) {
    if (!IsMapped(addr, size) || !buffer_cache.CanQueueUntrackedStore(addr, size)) {
        return false;
    }
    // As for a write fault: images over the range learn of the write before it happens (their hash reads the
    // backing view: the page is still protected).
    texture_cache.InvalidateMemory(addr, size);
    return buffer_cache.QueueUntrackedStore(addr, data, size);
}

bool Rasterizer::IsPageGpuModified(VAddr addr) {
    const VAddr page = Common::AlignDown(addr, 4096);
    return IsMapped(page, 4096) && buffer_cache.IsRegionGpuModified(page, 4096);
}

void Rasterizer::ProcessDownloadImages() {
    DrainDrawPipe();
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    // each thread checks its own copy of the set, taken again after a map or unmap: the
    // shared lock (a mutex and a condition variable per call) showed in the CPU profile. DC_MAPPED_COPIES=0 locks.
    static const bool copies = [] {
        const char* env = std::getenv("DC_MAPPED_COPIES");
        return !(env && env[0] == '0');
    }();
    if (!copies || DcToggle::Disabled(DcToggle::MappedRangeCopies)) {
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        return boost::icl::contains(mapped_ranges, range);
    }
    thread_local std::vector<std::pair<VAddr, VAddr>> flat_ranges;
    thread_local VAddr last_lo = 0, last_hi = 0;
    thread_local u64 generation = ~u64{0};
    const u64 cur_gen = mapped_ranges_generation.load(std::memory_order_acquire);
    if (cur_gen != generation) [[unlikely]] {
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        flat_ranges.clear();
        for (const auto& iv : mapped_ranges) {
            flat_ranges.emplace_back(iv.lower(), iv.upper());
        }
        last_lo = last_hi = 0;
        generation = mapped_ranges_generation.load(std::memory_order_relaxed);
    }
    const VAddr end = addr + size;
    if (last_lo <= addr && end <= last_hi) [[likely]] {
        return true;
    }
    for (const auto& [lo, hi] : flat_ranges) {
        if (addr < lo) {
            return false;
        }
        if (end <= hi) {
            last_lo = lo;
            last_hi = hi;
            return true;
        }
    }
    return false;
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        mapped_ranges_generation.fetch_add(1, std::memory_order_release);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    DrainDrawPipe();
    buffer_cache.InvalidateMemory(addr, size);
    texture_cache.UnmapMemory(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        mapped_ranges_generation.fetch_add(1, std::memory_order_release);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    static const bool memo_on = [] {
        const char* env = std::getenv("DC_DYN_MEMO");
        return !(env && env[0] == '0');
    }();
    auto& m = dyn_memo;
    const u32* reg_words = Regs().reg_array.data();
    const auto& write_masks = pipeline->GetGraphicsKey().write_masks;
    bool same = memo_on && m.valid && m.is_indexed == is_indexed &&
                m.feedback_loop == attachment_feedback_loop && m.jitter == draw_jitter &&
                m.scale == target_scale;
    if (same) {
        // Fixed-size SSE compares (a memcmp call per range costs more than the work it saves).
        const u32* c = m.words.data();
        same = Common::BytesEqual<20 * 4>(reg_words + 0xA000, c) &&
               Common::BytesEqual<52 * 4>(reg_words + 0xA080, c + 20) &&
               Common::BytesEqual<108 * 4>(reg_words + 0xA103, c + 72) &&
               Common::BytesEqual<7 * 4>(reg_words + 0xA200, c + 180) && reg_words[0xA282] == c[187] &&
               reg_words[0xA292] == c[188] && reg_words[0xA2A5] == c[189] &&
               Common::BytesEqual<5 * 4>(reg_words + 0xA2DF, c + 190) && reg_words[0xC242] == c[195];
    }
    if (same) {
        // The only pipeline-dependent dynamic state is color write masks; update just that if needed.
        if (m.write_masks != write_masks) {
            scheduler.GetDynamicState().SetColorWriteMasks(write_masks);
            m.write_masks = write_masks;
        }
        ++dyn_memo_hits;
    } else {
        ++dyn_memo_misses;
        UpdateViewportScissorState();
        UpdateDepthStencilState();
        UpdatePrimitiveState(is_indexed);
        UpdateRasterizationState();
        UpdateColorBlendingState(pipeline);
        if (memo_on) {
            u32* cached = m.words.data();
            for (const auto& [first, count] : DynMemo::Ranges) {
                std::memcpy(cached, reg_words + first, count * sizeof(u32));
                cached += count;
            }
            m.write_masks = write_masks;
            m.is_indexed = is_indexed;
            m.feedback_loop = attachment_feedback_loop;
            m.jitter = draw_jitter;
            m.scale = target_scale;
            m.valid = true;
        }
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.CommitWith(instance.IsDepthBoundsSupported(),
                             instance.IsDynamicColorWriteMaskSupported(),
                             instance.IsAttachmentFeedbackLoopLayoutSupported(),
                             [&](auto&& command) { scheduler.Record(std::move(command)); });
    const u8 num_samples = pipeline->GetGraphicsKey().num_samples;
    if (num_samples > 1) [[unlikely]] {
        const auto vk_samples = LiverpoolToVK::NumSamples(
            num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts());
        if (instance.IsSampleLocationsSupported(vk_samples)) {
            static_assert(offsetof(AmdGpu::Regs, aa_sample_locs_pixel) == 0xA2FE * sizeof(u32));
            const auto& regs = Regs();
            const u32 word0 = regs.aa_sample_locs_pixel[0];
            const u32 word1 = regs.aa_sample_locs_pixel[1];
            const u32 count = u32(vk_samples);
            if (dynamic_state.sample_locs_dirty || dynamic_state.sample_locs_samples != count ||
                dynamic_state.sample_locs_word0 != word0 ||
                dynamic_state.sample_locs_word1 != word1) {
                dynamic_state.sample_locs_dirty = false;
                dynamic_state.sample_locs_samples = count;
                dynamic_state.sample_locs_word0 = word0;
                dynamic_state.sample_locs_word1 = word1;
                std::array<vk::SampleLocationEXT, 8> locs{};
                const u32 n = std::min(count, 8u);
                if (word0 == 0 && word1 == 0 && count == 4) {
                    locs[0] = vk::SampleLocationEXT{0.25f, 0.25f};
                    locs[1] = vk::SampleLocationEXT{0.75f, 0.25f};
                    locs[2] = vk::SampleLocationEXT{0.25f, 0.75f};
                    locs[3] = vk::SampleLocationEXT{0.75f, 0.75f};
                } else {
                    const auto decode_loc = [](u32 w, u32 idx) -> vk::SampleLocationEXT {
                        const u8 b = u8((w >> (idx * 8u)) & 0xFFu);
                        const s32 sx = s32(s8(b << 4)) >> 4;
                        const s32 sy = s32(s8(b)) >> 4;
                        return {float(sx + 8) / 16.0f, float(sy + 8) / 16.0f};
                    };
                    for (u32 i = 0; i < n; ++i) {
                        locs[i] = decode_loc(i < 4 ? word0 : word1, i & 3u);
                    }
                }
                scheduler.Record([vk_samples, locs, n](vk::CommandBuffer cmdbuf) {
                    const vk::SampleLocationsInfoEXT info = {
                        .sampleLocationsPerPixel = vk_samples,
                        .sampleLocationGridSize = {1, 1},
                        .sampleLocationsCount = n,
                        .pSampleLocations = locs.data(),
                    };
                    cmdbuf.setSampleLocationsEXT(info);
                });
            }
        }
    }
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = Regs();

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            // sub-pixel jitter of scene geometry for the temporal upscaler; the same
            // shift as jittering the projection.
            viewport.x = (xoffset - xscale) * target_scale[0] + draw_jitter[0];
            viewport.y = (yoffset - yscale) * target_scale[1] + draw_jitter[1];
            viewport.width = xscale * 2.0f * target_scale[0];
            viewport.height = yscale * 2.0f * target_scale[1];
            // A jittered viewport ends a fraction of a pixel inside the target when the jitter is
            // negative (959.94 for a 960 row target). Radeon and Arc drivers then rasterize nothing in
            // the last row or column although its pixel centres are inside: the depth stays cleared
            // there and the lighting turns it into sky, every other frame (the white line along the
            // bottom and right edges with an upscaler). Growing the viewport by one pixel, half on each
            // side, keeps both edges past the target's and the centre, and with it the jitter, unchanged.
            // DC_JITTER_VIEWPORT_PAD=0 turns it off.
            static const bool pad = [] {
                const char* env = std::getenv("DC_JITTER_VIEWPORT_PAD");
                return !(env && env[0] == '0');
            }();
            if (pad && (draw_jitter[0] != 0.0f || draw_jitter[1] != 0.0f)) {
                const float sx = viewport.width < 0.0f ? -1.0f : 1.0f;
                const float sy = viewport.height < 0.0f ? -1.0f : 1.0f;
                viewport.x -= 0.5f * sx;
                viewport.width += sx;
                viewport.y -= 0.5f * sy;
                viewport.height += sy;
            }
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        if (target_scale[0] != 1.0f || target_scale[1] != 1.0f) {
            const auto scale = [](s32 v, float f) { return s32(std::lround(float(v) * f)); };
            const s32 x0 = scale(vp_scsr.top_left_x, target_scale[0]);
            const s32 y0 = scale(vp_scsr.top_left_y, target_scale[1]);
            const s32 x1 = scale(vp_scsr.top_left_x + s32(vp_scsr.GetWidth()), target_scale[0]);
            const s32 y1 = scale(vp_scsr.top_left_y + s32(vp_scsr.GetHeight()), target_scale[1]);
            scissors.push_back({
                .offset = {x0, y0},
                .extent = {u32(std::max(x1 - x0, 0)), u32(std::max(y1 - y0, 0))},
            });
        } else {
            scissors.push_back({
                .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
                .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
            });
        }
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    DrainDrawPipe();
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    DrainDrawPipe();
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    DrainDrawPipe();
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    DrainDrawPipe();
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan

namespace Vulkan {

void Rasterizer::MarkPass(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto* profiler = GpuProfiler::Get();
    if (!profiler || !scheduler.WillBeginRendering(state)) {
        return;
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    std::array<u64, AmdGpu::NUM_COLOR_BUFFERS + 6> parts{};
    parts[0] = state.width | u64(state.height) << 32;
    parts[1] = vs.pgm_hash;
    parts[2] = ps ? ps->pgm_hash : 0;
    parts[3] = db_desc.first ? u64(texture_cache.GetImage(db_desc.first).info.pixel_format) : 0;
    for (u32 cb = 0; cb < state.num_color_attachments && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        parts[4 + cb] = cb_descs[cb].first
                            ? u64(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format) + 1
                            : 0;
    }
    const u64 key = XXH3_64bits(parts.data(), sizeof(parts));
    profiler->Mark(key, [&] {
        std::string targets;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            targets += cb_descs[cb].first
                           ? vk::to_string(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format)
                           : std::string{"-"};
            targets += ' ';
        }
        return fmt::format("pass {}x{} [{}] depth {} vs {:016x} ps {:016x}", state.width,
                           state.height, targets,
                           db_desc.first ? vk::to_string(
                                               texture_cache.GetImage(db_desc.first).info.pixel_format)
                                         : std::string{"-"},
                           vs.pgm_hash, ps ? ps->pgm_hash : 0);
    });
}

void Rasterizer::NoteFrameStart() {
    dead_taa_output = {};
    dead_taa_hist_color = {};
    dead_taa_hist_depth = {};
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->BeginFrame();
    }
    const u64 frame = DcStats::gpu_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    // DC_BUFFER_STATS=1: how many earlier frames the GPU has not finished when the GPU thread
    // starts a frame - the lag that decides whether guest memory can be read in place.
    static const bool stats = [] {
        const char* value = DC_DIAGNOSTIC_ENV("DC_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    if (!stats) {
        return;
    }
    static std::array<u64, 16> frame_ticks{};
    static std::array<u64, 17> lag_histogram{};
    u32 lag = 0;
    for (u32 back = 1; back < frame_ticks.size() && back < frame; ++back) {
        const u64 tick = frame_ticks[(frame - back) % frame_ticks.size()];
        if (tick && !scheduler.IsFree(tick)) {
            lag = back;
        }
    }
    ++lag_histogram[lag];
    frame_ticks[frame % frame_ticks.size()] = scheduler.CurrentTick();
    if (frame % 600 == 0) {
        std::printf("GPU lag at frame start (frames not finished: count):");
        for (u32 i = 0; i < lag_histogram.size(); ++i) {
            if (lag_histogram[i]) {
                std::printf(" %u:%llu", i, static_cast<unsigned long long>(lag_histogram[i]));
            }
        }
        std::printf("\n");
        lag_histogram = {};
    }
}

} // namespace Vulkan
