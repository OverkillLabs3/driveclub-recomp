#include "../../../shim/bbport_diagnostics.h"
// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_frame_info.h"
#include "bbport_cpu.h"
#include <thread>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <functional>

#include "bbport_copy.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_toggles.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_pass_stats.h"
#include "video_core/renderer_vulkan/vr/vr_foveation.h"
#include "video_core/renderer_vulkan/vk_reflex.h"
#include "bbport_threads.h"

extern "C" void bbgpu_print_recent_passes(void);
extern "C" void bbgpu_note_device_lost(void);

namespace VideoCore {
bool FewerBarriers(); // texture_cache/image.cpp
}

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

Scheduler::Scheduler(const Instance& instance, bool threaded_recording)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
    // bbport: BB_VK_RECORD_THREAD=0 records on the calling thread.
    const char* env = std::getenv("BB_VK_RECORD_THREAD");
    if (threaded_recording && !(env && env[0] == '0')) {
        record_chunk = AcquireChunk();
        recorder_thread = std::jthread(std::bind_front(&Scheduler::RecorderThread, this));
        recording_threaded = true;
    }
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    AllocateWorkerCommandBuffers();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    if (recorder_thread.joinable()) {
        SyncRecording();
        {
            std::scoped_lock lk{recorder_mutex};
            recorder_stop = true;
        }
        recorder_thread.request_stop();
        recorder_cv.notify_all();
        recorder_thread.join();
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

bool Scheduler::ContinuesPass(const RenderState& next) const {
    static const bool enabled = [this] {
        const char* env = std::getenv("BB_PASS_CONTINUE");
        if (env && *env) return *env != '0';
        return instance.GetDriverID() == vk::DriverId::eMoltenvk;
    }();
    if (!enabled || !is_rendering) {
        return false;
    }
    const RenderState& open = render_state;
    if (open.width != next.width || open.height != next.height || open.num_layers != next.num_layers ||
        next.num_color_attachments > open.num_color_attachments) {
        return false;
    }
    const auto& od = open.depth_stencil_attachment;
    const auto& nd = next.depth_stencil_attachment;
    if (od.image_view != nd.image_view || od.image_layout != nd.image_layout ||
        od.has_depth != nd.has_depth || od.has_stencil != nd.has_stencil || nd.depth_clear ||
        nd.stencil_clear) {
        return false;
    }
    for (u32 i = 0; i < open.num_color_attachments; ++i) {
        const auto& o = open.color_attachments[i];
        if (i >= next.num_color_attachments) {
            if (o.image_view) {
                return false;
            }
            continue;
        }
        const auto& n = next.color_attachments[i];
        if (n.is_clear || n.image_view != o.image_view || n.image_layout != o.image_layout) {
            return false;
        }
    }
    return true;
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    BB_PIPE_CHECK_OBJ("Scheduler::BeginRendering", static_cast<const void*>(this));
    if (is_rendering && (render_state == new_state || ContinuesPass(new_state))) {
        return;
    }
    EndRendering();
    is_rendering = true;
    render_state = new_state;
    if (render_state.num_color_attachments > 0) {
        BbFrame::NoteRender(render_state.width, render_state.height);
    }

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    // bbport: BB_FEWER_BARRIERS: an aspect a read-only layout cannot write is not stored either (STORE writes even
    // when no draw did), so the target's barriers can treat the pass as reads only.
    const bool fewer = VideoCore::FewerBarriers();
    const bool depth_read_only = fewer && !db.depth_clear &&
                                 (db.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                                  db.image_layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
                                  db.image_layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal);
    const bool stencil_read_only = fewer && !db.stencil_clear &&
                                   (db.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                                    db.image_layout == vk::ImageLayout::eStencilReadOnlyOptimal);
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = depth_read_only ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = stencil_read_only ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    // bbport: BB_FEWER_BARRIERS: a clearing pass can stay in the writable layout earlier instances wrote it in, so no
    // image barrier orders its clear after their writes. One memory barrier where the instance
    // begins covers every subresource whatever ended the previous instance.
    if (fewer && ((db.has_depth && db.depth_clear) || (db.has_stencil && db.stencil_clear))) {
        constexpr auto tests = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits2::eLateFragmentTests;
        const vk::MemoryBarrier2 clear_barrier = {
            .srcStageMask = tests,
            .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
            .dstStageMask = tests,
            .dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
        };
        if (!recording_threaded) {
            current_cmdbuf.pipelineBarrier2(
                vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &clear_barrier});
        } else {
            Record([clear_barrier](vk::CommandBuffer cmdbuf) {
                cmdbuf.pipelineBarrier2(
                    vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &clear_barrier});
            });
        }
    }

    if (PassStats::Enabled()) {
        auto& ps = PassStats::Get();
        const u64 px = u64(render_state.width) * render_state.height * std::max<u64>(render_state.num_layers, 1);
        u64 load = 0, clear = 0, store = 0;
        for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
            (render_state.color_attachments[i].is_clear ? clear : load) += px;
            store += px;
        }
        if (db.has_depth) {
            (db.depth_clear ? clear : load) += px;
            store += depth_read_only ? 0 : px;
        }
        if (db.has_stencil) {
            (db.stencil_clear ? clear : load) += px;
            store += stencil_read_only ? 0 : px;
        }
        PassStats::Add(ps.passes);
        if (render_state.width < 256 && render_state.height < 256) PassStats::Add(ps.small_passes);
        PassStats::Add(ps.load_px, load);
        PassStats::Add(ps.clear_px, clear);
        PassStats::Add(ps.store_px, store);
        u32 clears = 0;
        for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
            clears |= render_state.color_attachments[i].is_clear ? 1u << i : 0;
        }
        clears |= db.has_depth && db.depth_clear ? 0x100 : 0;
        clears |= db.has_stencil && db.stencil_clear ? 0x200 : 0;
        PassStats::Pass({render_state.width, render_state.height, render_state.num_layers,
                         render_state.num_color_attachments,
                         db.has_depth ? (depth_read_only ? 2u : 1u) : 0u, db.has_stencil ? 1u : 0u, clears,
                         render_state.num_color_attachments
                             ? u32(reinterpret_cast<uintptr_t>(static_cast<VkImageView>(render_state.color_attachments[0].image_view))) : 0u},
                        load + store,
                        db.has_depth || db.has_stencil
                            ? u64(reinterpret_cast<uintptr_t>(static_cast<VkImageView>(db.image_view))) : 0);
    }

    // VR foveated rendering: one rate per texel of the map
    const vk::RenderingFragmentShadingRateAttachmentInfoKHR shading_rate = {
        .imageView = render_state.shading_rate_view,
        .imageLayout = vk::ImageLayout::eFragmentShadingRateAttachmentOptimalKHR,
        .shadingRateAttachmentTexelSize = Vr::Foveation::TexelSize(),
    };
    const vk::RenderingInfo rendering_info = {
        .pNext = render_state.shading_rate_view ? &shading_rate : nullptr,
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .viewMask = render_state.view_mask, // VR multiview
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    if (PassStats::Labels()) {
        PassStats::LabelText label{};
        const auto view = [](vk::ImageView v) {
            return u32(reinterpret_cast<uintptr_t>(static_cast<VkImageView>(v)));
        };
        std::snprintf(label.data(), label.size(), "pass %ux%u x%u c%u %#x d%u %#x clr%x", render_state.width,
                      render_state.height, render_state.num_layers, render_state.num_color_attachments,
                      render_state.num_color_attachments ? view(render_state.color_attachments[0].image_view) : 0,
                      db.has_depth ? (depth_read_only ? 2u : 1u) : 0u, view(db.image_view),
                      render_state.color_attachments[0].is_clear | (db.depth_clear ? 0x100u : 0u));
        Record([label](vk::CommandBuffer cmdbuf) {
            cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = label.data()});
        });
    }
    if (!recording_threaded) {
        current_cmdbuf.beginRendering(rendering_info);
        return;
    }
    // The attachment infos live on this stack frame: the recorded closure keeps copies.
    Record([info = rendering_info, color_attachments, depth_attachment, stencil_attachment,
            shading_rate](vk::CommandBuffer cmdbuf) mutable {
        if (info.pNext) {
            info.pNext = &shading_rate;
        }
        info.pColorAttachments = color_attachments.data();
        if (info.pDepthAttachment) {
            info.pDepthAttachment = &depth_attachment;
        }
        if (info.pStencilAttachment) {
            info.pStencilAttachment = &stencil_attachment;
        }
        cmdbuf.beginRendering(info);
    });
}

void Scheduler::EndRendering() {
    BB_PIPE_CHECK_OBJ("Scheduler::EndRendering", static_cast<const void*>(this));
    if (!is_rendering) {
        return;
    }
    PassStats::Ended(__builtin_return_address(0), "end by");
    is_rendering = false;
    Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endRendering(); });
    if (PassStats::Labels()) {
        Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endDebugUtilsLabelEXT(); });
    }
}

void Scheduler::TraceDirectRecording(void* caller) {
    static const bool enabled = [] {
        const char* env = BB_DIAGNOSTIC_ENV("BB_RECORDER_TRACE");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 calls;
    std::scoped_lock lk{mutex};
    ++callers[caller];
    if (++calls % 2000) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
#ifdef _WIN32
        struct { const char* dli_fname; void* dli_fbase; } info{nullptr, nullptr};
#else
        Dl_info info{};
        dladdr(top[i].second, &info);
#endif
        std::printf("Recorder sync caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
}

std::unique_ptr<RecordChunk> Scheduler::AcquireChunk() {
    std::scoped_lock lk{recorder_mutex};
    if (free_chunks.empty()) {
        return std::make_unique<RecordChunk>();
    }
    auto chunk = std::move(free_chunks.back());
    free_chunks.pop_back();
    return chunk;
}

void Scheduler::SignalAfterHostCopies(std::function<void()> signal) {
    if (!IsRecordingDeferred()) {
        WaitHostCopies();
        signal();
        return;
    }
    BbCopy::FlushBatch();
    deferred_signals_issued.fetch_add(1, std::memory_order_relaxed);
    Record([signal = std::move(signal), done = deferred_signals_done](vk::CommandBuffer) mutable {
        BbCopy::AfterCopies([signal = std::move(signal), done = std::move(done)] {
            signal();
            done->fetch_add(1, std::memory_order_release);
        });
    });
    KickRecording(true);
}

void Scheduler::WaitDeferredSignals() {
    const u64 issued = deferred_signals_issued.load(std::memory_order_relaxed);
    if (deferred_signals_done->load(std::memory_order_acquire) >= issued ||
        BbToggle::Disabled(BbToggle::OrderedGuestWrites)) {
        return;
    }
    BbStats::WaitTimer timer{BbStats::host_copies_wait_ns};
    KickRecording(true);
    while (deferred_signals_done->load(std::memory_order_acquire) < issued) {
        // Helps the copy threads the signals wait for.
        BbCopy::WaitAsync();
        std::this_thread::yield();
    }
}

void Scheduler::WaitHostCopies() {
    if (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
        BbStats::WaitTimer timer{BbStats::host_copies_wait_ns};
        if constexpr (BB_DIAGNOSTICS) BbStats::host_copy_waits.fetch_add(1, std::memory_order_relaxed);
        KickRecording(true);
        while (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
            std::this_thread::yield();
        }
    }
    BbStats::WaitTimer timer{BbStats::copy_threads_wait_ns};
    BbCopy::WaitAsync();
}

void Scheduler::KickRecording(bool force) {
    if (!recording_threaded) {
        return;
    }
    // Callers kick where nobody holds the raw command buffer: deferral resumes.
    direct_mode = false;
    // Batches of tens of KiB keep the queue handoff cheap relative to the work it carries.
    if (!force && full_chunks.empty() && CurrentChunk().Size() < 32 * 1024) {
        return;
    }
    if (full_chunks.empty() && CurrentChunk().Empty()) {
        return;
    }
    // The chunk that takes the current one's place, taken first and swapped in below: the
    // current chunk is never null, not even for a fault handler recording on this thread
    // meanwhile.
    std::unique_ptr<RecordChunk> next = record_chunk->Empty() ? nullptr : AcquireChunk();
    bool wake;
    {
        std::scoped_lock lk{recorder_mutex};
        for (auto& chunk : full_chunks) {
            recorder_queue.push_back(std::move(chunk));
        }
        if (next) {
            record_chunk.swap(next); // next: the chunk handed over
            recorder_queue.push_back(std::move(next));
        }
        wake = recorder_sleeping;
        queued_chunks.store(recorder_queue.size(), std::memory_order_release);
    }
    full_chunks.clear();
    // A busy recorder picks the new chunks up by itself: waking it is a syscall per draw.
    if (wake) {
        recorder_cv.notify_one();
    }
}

void Scheduler::SyncRecording() {
    if (!recording_threaded) {
        return;
    }
    KickRecording(true);
    BbStats::WaitTimer timer{BbStats::sync_recording_ns};
    std::unique_lock lk{recorder_mutex};
    if (!recorder_queue.empty() || recorder_busy) {
        recorder_sync_waiting = true;
        recorder_idle_cv.wait(lk, [this] { return recorder_queue.empty() && !recorder_busy; });
        recorder_sync_waiting = false;
    }
}

void Scheduler::RecorderThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("bb:VkRecorder");
    BbThreads::MakeImportant();
    BbThreads::ReserveCoreForCurrentThread(BbThreads::kRecorderThread);
    static const auto spin_time =
        std::chrono::microseconds(BbThreads::Available() >= 12 ? 200 : 20);
    std::unique_ptr<RecordChunk> chunk;
    while (true) {
        if (!chunk) {
            // Only spin and read the clock when no chunk is already queued.
            if (queued_chunks.load(std::memory_order_acquire) == 0) {
                const auto spin_until = std::chrono::steady_clock::now() + spin_time;
                for (u32 spins = 1; queued_chunks.load(std::memory_order_acquire) == 0; ++spins) {
                    BbCpu::Pause();
                    if (!(spins & 255) &&
                        (stoken.stop_requested() || std::chrono::steady_clock::now() >= spin_until)) {
                        break;
                    }
                }
            }
            std::unique_lock lk{recorder_mutex};
            if (recorder_queue.empty() && !recorder_stop) {
                recorder_sleeping = true;
                recorder_cv.wait(lk, [this] { return !recorder_queue.empty() || recorder_stop; });
                recorder_sleeping = false;
            }
            if (recorder_queue.empty()) {
                return; // stop requested
            }
            chunk = std::move(recorder_queue.front());
            recorder_queue.pop_front();
            queued_chunks.store(recorder_queue.size(), std::memory_order_release);
            recorder_busy = true;
        }
        // current_cmdbuf only changes after SyncRecording(), which waits for this thread.
        chunk->Execute(current_cmdbuf);
        {
            std::scoped_lock lk{recorder_mutex};
            free_chunks.push_back(std::move(chunk));
            if (!recorder_queue.empty()) {
                // Immediately grab the next queued chunk under the same lock acquisition.
                chunk = std::move(recorder_queue.front());
                recorder_queue.pop_front();
                queued_chunks.store(recorder_queue.size(), std::memory_order_release);
                continue;
            }
            recorder_busy = false;
            if (recorder_sync_waiting) {
                recorder_idle_cv.notify_all();
            }
        }
    }
}

void Scheduler::Flush(SubmitInfo& info) {
    BB_PIPE_CHECK_OBJ("Scheduler::Flush", static_cast<const void*>(this));
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish(u32 site) {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    SubmitExecution(info);
    Wait(presubmit_tick, site);
}

void Scheduler::WaitSubmitted() {
    const u64 tick = CurrentTick();
    if (tick > 1) {
        Wait(tick - 1, 5);
    }
}

void Scheduler::Wait(u64 tick, u32 site) {
    if (!work_semaphore.IsFree(tick)) PassStats::Add(PassStats::Get().waits);
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    BbStats::WaitTimer timer{BbStats::tick_wait_ns};
    BbStats::WaitTimer site_timer{BbStats::wait_site_ns[site & 7]};
    work_semaphore.Wait(tick);
}

void Scheduler::PopPendingOperations() {
    if (num_pending_ops.load(std::memory_order_acquire) == 0) {
        return; // every draw comes here
    }
    std::unique_lock lk(pending_ops_mutex);
    // bbport: this runs on every draw and dispatch. Querying the timeline semaphore is an
    // ioctl, so it is skipped when nothing waits and done once per 32 calls (~0.3 ms; reading
    // the clock per draw instead was itself a hot spot).
    if (pending_ops.empty()) {
        return;
    }
    if (!work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        if ((++pending_polls & 31) != 0 && !BbToggle::Disabled(BbToggle::PendingPollLimit)) {
            return;
        }
        work_semaphore.Refresh();
    }
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
        num_pending_ops.fetch_sub(1, std::memory_order_release);
    }
}

void Scheduler::SetSubmissionFrameId(u64 frame_id) {
    // The guest can submit the next source frame's graphics work before the previous source's
    // flip has been processed (no FIFO ordering is guaranteed across the submit and flip
    // paths), so the buffer open here can still hold the previous source's unflushed commands.
    // Submit them under the identity they were recorded with before adopting the new one;
    // otherwise that work would be attributed to this frame. The caller
    // (Rasterizer::SetSubmissionFrameId) has already drained the draw-recording thread, so
    // submitting here cannot race a draw into a submitted buffer.
    //
    // Only flush when something was actually recorded into the current buffer. When the natural
    // PrepareFrame boundary already flushed it, or a submission recorded nothing, an extra
    // empty submission would overwrite the driver's latency window with tiny work and add
    // markers for no reason. When the identity is unchanged (several submissions inside one
    // source frame) there is nothing to split and the buffer keeps accumulating.
    if (has_recorded_work && recording_id.RecordingId() != frame_id) {
        Flush();
    }
    // Apply immediately: the very next allocation records under the accepted identity, not
    // the stale one, and every later allocation in this submission reuses it because
    // AllocateWorkerCommandBuffers no longer clears the captured value.
    recording_id.BeginSubmission(frame_id);
    Reflex::SetRecordingFrameId(recording_id.RecordingId());
}

void Scheduler::AllocateWorkerCommandBuffers() {
    // bbport: while a top-level graphics submission owns the recording identity, every
    // command buffer allocated for it keeps that captured identity. Only a scheduler that
    // never captured one (presenter blits, compute, initialization) reads the live counter.
    // The value is deliberately NOT cleared here: clearing it after the first allocation made
    // later flushes inside the same submission fall back to the late-global counter.
    recording_id.Allocate(Reflex::CurrentSimFrameId());
    Reflex::SetRecordingFrameId(recording_id.RecordingId());
    has_recorded_work = false;

    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };

    current_cmdbuf = command_pool.Commit();
    Check(current_cmdbuf.begin(begin_info));

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
        has_recorded_work = true;
    }
#endif
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    std::scoped_lock lk{submit_mutex};
    PassStats::Add(PassStats::Get().submits);
    if (is_rendering) PassStats::Ended(__builtin_return_address(0), "submit from");
    const u64 signal_value = work_semaphore.NextTick();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    EndRendering();
    // Flush our queued stream copies to the copy pool BEFORE SyncRecording() so copy workers
    // run in parallel while we wait for the Vulkan recorder thread to finish its last chunk.
    BbCopy::FlushBatch();
    if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
        // Until the next submission's first timestamp: mostly the GPU waiting for it.
        profiler->Mark(0x5B317ull, [] { return std::string{"(between submissions: GPU idle)"}; });
    }
    SyncRecording();
    // Guest memory copies into staging read by this submission (copy threads).
    WaitHostCopies();
    if (host_read_barrier.exchange(false, std::memory_order_relaxed)) {
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        current_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &barrier,
        });
    }
    Check(current_cmdbuf.end());

    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    static constexpr std::array<vk::PipelineStageFlags, 2> wait_stage_masks = {
        vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eColorAttachmentOutput,
    };


    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    VkLatencySubmissionPresentIdNV attribution{};
    u64 submit_reflex_id = recording_id.RecordingId();
    vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = 1U,
        .pCommandBuffers = &current_cmdbuf,
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    const auto queue = use_present_queue ? instance.GetPresentQueue() : instance.GetGraphicsQueue();
    const bool trace_reflex = submit_reflex_id && instance.IsReflexSupported() &&
        !(Reflex::UsesMarkerAttribution() && queue != instance.GetGraphicsQueue());
    if (trace_reflex) {
        // Presentation blits share the graphics queue. Their regular frame ID
        // would replace game-render attribution with a tiny copy submission.
        const auto attributed = Reflex::PrepareSubmit(queue,
            is_out_of_band ? 0 : submit_reflex_id, submit_info, attribution);
        if (!is_out_of_band) submit_reflex_id = attributed;
        if (is_out_of_band) {
            Reflex::OnForeignSubmitBegin(submit_reflex_id);
        } else {
            Reflex::OnRenderSubmitBegin(submit_reflex_id);
        }
    }

    ImGui::Core::TextureManager::Submit();
    auto submit_result = queue.submit(submit_info, info.fence);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        instance.LogDeviceLost();
    }
    if (trace_reflex && submit_reflex_id) {
        if (is_out_of_band) {
            Reflex::OnForeignSubmitEnd(submit_reflex_id);
        } else {
            Reflex::OnRenderSubmitEnd(submit_reflex_id);
        }
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    work_semaphore.Refresh();
    AllocateWorkerCommandBuffers();

    // Apply pending operations
    PopPendingOperations();
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
    // A null command buffer only updates the dirty flags, exactly as recording would.
    CommitWith(instance.IsDepthBoundsSupported(), instance.IsDynamicColorWriteMaskSupported(),
               instance.IsAttachmentFeedbackLoopLayoutSupported(), [&](auto&& command) {
                   if (cmdbuf) {
                       command(cmdbuf);
                   }
               });
}

} // namespace Vulkan
