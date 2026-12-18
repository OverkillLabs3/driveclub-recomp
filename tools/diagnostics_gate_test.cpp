#include "../gpu/shim/diagnostics.h"
#include "../gpu/shim/recent.h"
#include "../gpu/shim/toggles.h"
#include "../gpu/shim/core/emulator_settings.h"
#include "../gpu/renderer/video_core/renderer_vulkan/vk_frame_capture.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

static void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    assert(_putenv_s(name, value) == 0);
#else
    assert(setenv(name, value, 1) == 0);
#endif
}

int main() {
    SetEnv("DC_QUARANTINE", "0");
    const auto trigger = std::filesystem::temp_directory_path() /
        ("driveclub-diagnostics-gate-" + std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    { std::ofstream file(trigger); assert(file); file << "capture"; }
    SetEnv("DC_CAPTURE_TRIGGER", trigger.string().c_str());
    SetEnv("DC_DUMP_SHADERS", "1");
    SetEnv("DC_VK_MARKERS", "1");
    SetEnv("DC_VK_VALIDATION", "1");
    assert(std::getenv("DC_CAPTURE_TRIGGER"));
    assert(bool(DC_DIAGNOSTIC_ENV("DC_CAPTURE_TRIGGER")) == bool(DC_DIAGNOSTICS));
    auto* settings = EmulatorSettingsImpl::GetInstance();
    assert(settings->IsDumpShaders() == bool(DC_DIAGNOSTICS));
    assert(settings->IsVkGuestMarkersEnabled() == bool(DC_DIAGNOSTICS));
    assert(settings->IsVkHostMarkersEnabled() == bool(DC_DIAGNOSTICS));
    assert(settings->IsVkValidationEnabled() == bool(DC_DIAGNOSTICS));
    DcRecent::Draw(1, 2, 3, 4);
    DcRecent::Dispatch(1, 2, 3, 4);
    assert(DcRecent::next.load() == (DC_DIAGNOSTICS ? 2u : 0u));
    // Mirror feedback is functional state; disabling statistics must not disable it.
    DcStats::NoteMirrorFeedback(0x12345678);
    assert(DcStats::IsMirrorFeedback(0x12345678));
    assert(!DcStats::IsMirrorFeedback(0x12345679));
    using Vulkan::FrameCapture;
    for (unsigned i = 0; i < 24; ++i) {
        FrameCapture::AddDisplayBuffer(0x12345000 + i * 0x1000);
        FrameCapture::AddDisplayBuffer(0x12345000 + i * 0x1000);
        assert(FrameCapture::IsDisplayBuffer(0x12345000 + i * 0x1000));
    }
    assert(!FrameCapture::IsDisplayBuffer(0x12345001));
    const auto flips = FrameCapture::Flips();
    FrameCapture::OnFlip(0x12345000);
    assert(FrameCapture::Flips() == flips + 1);
    assert(FrameCapture::Active() == bool(DC_DIAGNOSTICS));
    assert(std::filesystem::exists(trigger) == !bool(DC_DIAGNOSTICS));
    if (std::filesystem::exists(trigger)) assert(std::filesystem::remove(trigger));
    std::printf("PASS: %s build diagnostic flags, capture trigger, breadcrumbs; functional flips, display registry overflow and mirror feedback preserved.\n",
                DC_DIAGNOSTICS ? "diagnostic" : "normal");
}
