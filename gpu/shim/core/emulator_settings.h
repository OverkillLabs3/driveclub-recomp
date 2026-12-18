#include "../diagnostics.h"
// Settings used by the video core, read once from DC_* environment
// variables (defaults as the original except the pipeline cache, which is on).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>
#include "common/types.h"

u32 DcDisplayRefreshHz(); // dcgpu.cpp: primary display refresh rate, 60 when unknown

enum GpuReadbacksMode : int { Disabled, Relaxed, Precise };

class EmulatorSettingsImpl {
public:
    static EmulatorSettingsImpl* GetInstance() { static EmulatorSettingsImpl s; return &s; }
    static bool Flag(const char* name, bool fallback) {
        const char* v = std::getenv(name);
        return v ? (v[0] == '1' || v[0] == 'y' || v[0] == 't') : fallback;
    }
    static long Number(const char* name, long fallback) {
        const char* v = std::getenv(name);
        return v ? std::strtol(v, nullptr, 10) : fallback;
    }
    s32 GetGpuId() { static const auto value = s32(Number("DC_GPU_ID", -1)); return value; }
    u32 GetInternalScreenWidth() { static const auto value = u32(Number("DC_INTERNAL_WIDTH", 1920)); return value; }
    u32 GetInternalScreenHeight() { static const auto value = u32(Number("DC_INTERNAL_HEIGHT", 1080)); return value; }
    std::string GetPresentMode() { const char* v = std::getenv("DC_PRESENT_MODE"); return v ? v : "Mailbox"; }
    int GetRcasAttenuation() { static const auto value = int(Number("DC_RCAS_ATTENUATION", 250)); return value; }
    // Relaxed by default: without readbacks FaceGen reads stale GPU-written vertices
    // (vertex explosions); in Hunter's Nightmare it costs no measurable frame rate.
    u32 GetReadbacksMode() { static const auto value = u32(Number("DC_READBACKS", GpuReadbacksMode::Precise)); return value; }
    // DC_VBLANK_HZ=0 (uncapped presets): vblank runs at 480 Hz so a finished frame is
    // shown within ~2 ms instead of waiting for the next display-rate vblank (below the display
    // rate frames alternated 10/20 ms at 100 Hz: judder), and GetFrameLimit() caps the rate at
    // the display refresh, at most 120 (above ~120 FPS movement timing breaks: running slows).
    // An explicit DC_VBLANK_HZ is used as given, without a limit (measurements).
    u32 GetVblankFrequency() {
        static const u32 value = [] {
            const long hz = Number("DC_VBLANK_HZ", 60);
            return hz > 0 ? u32(hz) : 480u;
        }();
        return value;
    }
    /// Frames per second the present thread lets through; 0 = no limit. DC_FPS_LIMIT overrides.
    u32 GetFrameLimit() {
        static const u32 value = [] {
            // DC_FPS_CAP=<n> wins over DC_FPS_LIMIT (which the launcher sets), as the benchmark's
            // "ran" line already reports it: a test cap (40 FPS = 3 refreshes at 120 Hz) with any launcher.
            const long cap = Number("DC_FPS_CAP", -1);
            if (cap >= 0) return u32(cap);
            const long limit = Number("DC_FPS_LIMIT", -1);
            if (limit >= 0) return u32(limit);
            return Number("DC_VBLANK_HZ", 60) > 0 ? 0u : std::min<u32>(DcDisplayRefreshHz(), 120);
        }();
        return value;
    }
    bool IsCopyGpuBuffers() { static const auto value = Flag("DC_COPY_GPU_BUFFERS", false); return value; }
    bool IsDirectMemoryAccessEnabled() { static const auto value = Flag("DC_DIRECT_MEMORY_ACCESS", false); return value; }
    bool IsDumpShaders() { static const auto value = DC_DIAGNOSTICS && Flag("DC_DUMP_SHADERS", false); return value; }
    bool IsFsrEnabled() { static const auto value = Flag("DC_FSR1", false); return value; }
    bool IsHdrAllowed() { static const auto value = Flag("DC_HDR", false); return value; }
    bool IsNullGPU() { static const auto value = Flag("DC_NULL_GPU", false); return value; }
    bool IsPatchShaders() { return false; }
    bool IsPipelineCacheArchived() { return false; }
    bool IsPipelineCacheEnabled() { static const auto value = Flag("DC_PIPELINE_CACHE", true); return value; }
    bool IsRcasEnabled() { static const auto value = Flag("DC_RCAS", true); return value; }
    bool IsReadbackLinearImagesEnabled() { static const auto value = Flag("DC_READBACK_LINEAR", true); return value; }
    bool IsRenderdocEnabled() { return false; }
    bool IsShaderCollect() { return false; }
    bool IsUserfaultfdTracking() { return false; }
    bool IsVkCrashDiagnosticEnabled() { return false; }
    bool IsVkGuestMarkersEnabled() { static const auto value = DC_DIAGNOSTICS && Flag("DC_VK_MARKERS", false); return value; }
    bool IsVkHostMarkersEnabled() { static const auto value = DC_DIAGNOSTICS && Flag("DC_VK_MARKERS", false); return value; }
    bool IsVkValidationCoreEnabled() { return true; }
    bool IsVkValidationEnabled() { static const auto value = DC_DIAGNOSTICS && Flag("DC_VK_VALIDATION", false); return value; }
    bool IsVkValidationGpuEnabled() { return false; }
    bool IsVkValidationSyncEnabled() { static const auto value = DC_DIAGNOSTICS && Flag("DC_VK_VALIDATION_SYNC", false); return value; }
    // online play through a shadNet server (DC_ONLINE=1, set by the launcher).
    static std::string Text(const char* name, const char* fallback) {
        const char* v = std::getenv(name);
        return v && v[0] ? v : fallback;
    }
    bool IsConnectedToNetwork() { static const auto value = Flag("DC_ONLINE", false); return value; }
    bool IsShadNetEnabled() { return IsConnectedToNetwork() && !shadnet_session_disabled.load(); }
    void SetShadNetSessionDisabled(bool v) { shadnet_session_disabled.store(v); }
    std::string GetShadNetServer() { return Text("DC_SHADNET_SERVER", "127.0.0.1:31313"); }
    std::string GetShadNetWebApiServer() { return Text("DC_SHADNET_WEBAPI", "http://127.0.0.1:31315"); }
    bool IsUPnPEnabled() { static const auto value = Flag("DC_UPNP", true); return value; }

private:
    std::atomic<bool> shadnet_session_disabled{false};
};
#define EmulatorSettings (*EmulatorSettingsImpl::GetInstance())
