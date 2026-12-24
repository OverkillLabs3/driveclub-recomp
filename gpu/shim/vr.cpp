// SPDX-License-Identifier: GPL-2.0-or-later
// VR (experimental), see vr.h and packaging/vr/README.md.
//
// How it works:
// - The head camera hook (DriveClub 1.28, InstallHeadHook): the game's driver head camera update is patched at one
//   place to call dcvr_head_hook, which replaces the camera's world matrix the renderer draws from: the car body's
//   turn and the headset's (rigid: not the game's head on springs), at the seat point plus the headset's movement.
//   Every call is kept with its head pose and camera position (head_history).
// - Alternate frames: each call moves the camera to the next eye, ipd/2 along the head's own x axis.
// - The frame's camera: the G-buffer pass's constants hold the position of the camera the frame is drawn from
//   (NoteCameraConstants); matched with the hook's history it names the frame's eye and exact head pose, so no
//   frame goes to the wrong eye and none is stated at a guessed pose.
// - The picture: the game's display buffer at the output resolution (NoteFrame, vr_copy.comp; the window's picture
//   is scaled for the monitor). Each eye keeps its last picture; the headset's swapchain holds both side by side and
//   the projection layer states each at the pose it was drawn from, so the runtime turns it to the head's pose now.
// - Elsewhere (menus, loading, other cameras) the picture is a still screen in front of the player.
// - The HUD apart (hud_layer): the game draws its frame's composite into the display buffer and every HUD element over
//   it. At the first HUD draw of a frame with a 3D scene the display buffer is copied out (the scene) and cleared, so
//   the HUD draws alone (its alpha made its coverage: the pipeline cache's blend). In the car the eyes get the scene
//   and the HUD is a panel of its own, fixed in front of the seat; the window and the still screen get both again.
//
// vr.ini (next to DriveClubGame.exe), key = value lines, all optional:
//   afr = 1              stereo by alternate frames (each eye gets half the frame rate); 0: one picture for both eyes
//   ipd = 0.063          the distance between the eyes, metres
//   rigid = 1            the camera is fixed to the car body; 0: the game's simulated head (on springs) plus the headset
//   seat_x, seat_y, seat_z  where the eyes sit relative to the game's head point, metres along the car's axes (x left,
//                        y up, z forward; 0: the game's own); the seat keys move it 2 cm (with Ctrl 10 cm) while
//                        driving and keep it in the user folder's vr_seat.ini, which wins over these
//   key_recentre = 0, key_up = 2, key_down = 1, key_left = 5, key_right = 6, key_forward = 4, key_back = 3
//                        the keys (one character, F1..F12, pageup, home, ...); the keypad works too (5, 8/2, 4/6,
//                        9/3)
//   smoothing = 1        steadies a head that holds still ("1 euro" filter); smooth_hz = 0.5 (lower: steadier),
//                        smooth_turn = 0.05 and smooth_move = 0.1 (how fast it lets go, per degree/s and per cm/s)
//   frame_pose = 1       each frame is stated to the headset with the turn it was really drawn with (the game turns
//                        the camera up to a few degrees after the hook: its view-projection's axes); 0: the hook's
//   frame_pose_max = 45  frame_pose states a turn after the hook up to this many degrees (a fast nod: 10-23)
//   cockpit_vfov = 90    the driver's head camera's vertical field of view in the headset, degrees (VR sets the
//                        game's field of view for it while on: SetFieldOfView; F5/F6 do not apply then)
//   screen_vfov = 40     the height of the still screen, degrees
//   runtime_fov = 1      the driver's head camera draws each eye with the field of view the runtime gives that eye
//                        (often lopsided: wider outwards; drawn symmetric, each side as wide as the wider one) and the
//                        eyes as far apart as the runtime says (ipd, when set here, wins); 0: one symmetric field of
//                        view (cockpit_vfov) for both eyes
//   screen_quad = 1      the still screen is a panel in the room (an OpenXR quad layer, screen_distance = 2 m
//                        ahead); 0: a picture stated at the recentred head (some runtimes keep it on the face)
//   latency_ms = 33      only for a frame whose camera was not found: the head pose of that long ago is stated
//   hud_layer = 1        in the car the HUD is a panel of its own (0: drawn into the picture, as on a screen)
//   turn_comp = 0        alternate frames: the older eye's picture is turned by how far the car turned since it was
//                        drawn (1: fully, 0.5: half; 0 off): the world outside stays steady in turns, the cockpit in
//                        that eye moves instead. key_turn (9) switches it on and off while driving
//   reproject = 0        1: each frame the other eye is made from this frame's picture and depth (moved sideways by
//                        the eye distance; what was hidden comes from that eye's last picture): both eyes show the
//                        same moment, every frame. Needs the HUD drawn apart and an eye-shaped size.
//                        2: the game draws from between the eyes (no alternate frames) and both eyes are made from it,
//                        each moved half the eye distance; what was hidden is filled from the background beside it.
//                        key_reproject (8) goes off, 1, 2 while driving
//   hud_distance = 1.1, hud_width = 1.4, hud_y = 0
//                        the HUD panel: metres ahead of the seat, its width (16:9), metres above the eyes
// The recentre key (0, or keypad 5) makes the direction the head faces straight ahead.
#define XR_NO_PROTOTYPES
#define XR_USE_GRAPHICS_API_VULKAN
#include "video_core/renderer_vulkan/vk_common.h"
#include "vr.h"
// VR multiview (video_core/renderer_vulkan/vr/vr_multiview.h): both eyes drawn in each frame
namespace Vulkan::Vr::Multiview {
bool Requested();
bool Enabled();
void SetShift(float shift);
} // namespace Vulkan::Vr::Multiview
#include "settings.h"
#include "video_core/host_shaders/vr_copy_comp.h"
#include "video_core/host_shaders/vr_hud_comp.h"
#include "video_core/host_shaders/vr_window_comp.h"
#include "video_core/host_shaders/vr_reproject_comp.h"
#include "video_core/host_shaders/vr_resample_comp.h"
#include "video_core/host_shaders/vr_glow_comp.h"
#include "video_core/host_shaders/vr_smaa_blend_comp.h"
#include "video_core/host_shaders/vr_smaa_edges_comp.h"
#include "video_core/host_shaders/vr_smaa_weights_comp.h"
#include "../third_party/smaa/AreaTex.h"
#include "../third_party/smaa/SearchTex.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <string>
#include <utility>

#include <miniz.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#ifdef _WIN32
#include <windows.h>
#endif

extern "C" uintptr_t runtime_image_base; // src/probe.c: where the guest's image is
extern "C" volatile int runtime_image_ready; // src/probe.c: set once the loader has finished with its protection
extern "C" int runtime_vehicle_camera_at(const float* position); // src/runtime_horizon_lock.inc
extern "C" int runtime_scene_debug_time(float* hours, float* compression); // src/runtime_scene_debug.inc

namespace DcVr {
std::mutex* g_queue_mutex = nullptr; // set by the presenter: every queue submission is made under it
}

namespace {

constexpr float Pi = 3.14159265358979f;
#define VKF VULKAN_HPP_DEFAULT_DISPATCHER

struct Functions {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr;
    PFN_xrCreateInstance CreateInstance;
    PFN_xrGetSystem GetSystem;
    PFN_xrGetSystemProperties GetSystemProperties;
    PFN_xrCreateSession CreateSession;
    PFN_xrPollEvent PollEvent;
    PFN_xrBeginSession BeginSession;
    PFN_xrEndSession EndSession;
    PFN_xrWaitFrame WaitFrame;
    PFN_xrBeginFrame BeginFrame;
    PFN_xrEndFrame EndFrame;
    PFN_xrCreateReferenceSpace CreateReferenceSpace;
    PFN_xrLocateSpace LocateSpace;
    PFN_xrLocateViews LocateViews;
    PFN_xrGetInstanceProperties GetInstanceProperties;
    PFN_xrEnumerateSwapchainFormats EnumerateSwapchainFormats;
    PFN_xrCreateSwapchain CreateSwapchain;
    PFN_xrDestroySwapchain DestroySwapchain;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage;
    PFN_xrWaitSwapchainImage WaitSwapchainImage;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage;
    PFN_xrGetVulkanInstanceExtensionsKHR GetVulkanInstanceExtensionsKHR;
    PFN_xrGetVulkanDeviceExtensionsKHR GetVulkanDeviceExtensionsKHR;
    PFN_xrGetVulkanGraphicsDeviceKHR GetVulkanGraphicsDeviceKHR;
    PFN_xrGetVulkanGraphicsRequirementsKHR GetVulkanGraphicsRequirementsKHR;
} xr{};

struct Settings {
    bool afr = true, rigid = true, smoothing = true;
    int auto_recentre = 1; // recentre on getting into the car: 1 the first time after the start, 2 every time (after
                           // 3 s or more out of the car, the key too), 0 only by the key
    bool diag = false; // diag = 1: the hook goes in without a headset too and logs the game's head point
    float ipd = 0.063f;
    float seat[3] = {0.0f, 0.0f, 0.0f}; // from the game's own head point (each car its own); vr_seat.ini keeps the keys
    float smooth_hz = 0.5f, smooth_turn = 0.05f, smooth_move = 0.1f;
    float cockpit_vfov = 90.0f, screen_vfov = 40.0f, latency_ms = 33.0f;
    bool hud_layer = true;
    float hud_distance = 1.1f, hud_width = 1.4f, hud_y = 0.0f;
    float turn_comp = 0.0f;
    bool screen_quad = true;
    // The window (for watching and recording): 1 one eye's frames (window_eye: 0 left, 1 right) at 16:9, the scene's
    // middle band with the HUD and the menus stretched back to 16:9; 0 every frame as the headset gets it.
    bool window = true;
    // mirror = 0 (default; DC_VR_MIRROR=1, vr.ini mirror = 1, or Ctrl+M turns it on): skips rendering/presenting
    // the desktop mirror while VR is active, leaving a clean black window and avoiding extra monitor upscale + DWM present.
    bool mirror = false;
    int window_eye = 0;
    bool runtime_fov = true;
    // resample = 1: in true stereo each eye goes to the runtime at its own angles and its own pixels per degree (the
    // size it asks for), resampled here (Lanczos, linear light): the runtime shows it pixel for pixel. 0: the drawn
    // picture's part the runtime sees, which it stretches itself (19% at a 5 degree edge margin). The / key.
    bool resample = true;
    bool eye_copy = true; // pixel for pixel: the SMAA result's part shown is copied, no shader pass (0: the shader)
    // resample_kernel = 0 to 4: what the resample does when the scene has more pixels than the headset's picture (the
    // Headset picture scale above 100). 0: nothing, the runtime gets the drawn pixels of its angles as they are and
    // takes them to the headset itself, as other games' supersampling does (the sharpest: in SteamVR any filter of ours
    // before the runtime's own lost detail, 2026-11-10). 1 to 4, our filter down to the runtime's size: 1 Lanczos 2
    // widened by all of the supersampling (the softest, vr9), 2 Lanczos 3 widened by all of it, 3 Lanczos 3 widened by
    // half of it, 4 Lanczos 3 not widened. Shift and the / key go through them (ResampleKernel).
    int resample_kernel = 0;
    // half_rate = 1: the game's frame limit is half the headset's rate (FrameLimitHz; the , key)
    bool half_rate = false;
    bool ipd_set = false; // ipd given in vr.ini
    float screen_distance = 2.0f;
    int reproject = 0;
    // diagnostics, without a headset too: draw_trace = 1 (DrawTrace), hide_shader = <hex> ... (HiddenShader)
    bool draw_trace = false;
    // the head pose stated for a frame takes the turn the game gave the camera after the hook (frame_pose)
    bool frame_pose = true;
    // frame_pose_max: a turn after the hook up to this many degrees is stated. The game draws a frame with the camera of
    // a moment before the hook's (at 30-60 FPS 1-4 degrees behind a still head), so a fast nod (150-300 degrees/s)
    // left the frame 10-23 degrees behind: with the old 10 such frames were stated at the hook's turn and the
    // picture jumped up and down by that much.
    float frame_pose_max = 45.0f;
    uint64_t hidden[32]{};
    // dump_each = 1: hide_shader's list is not hidden in play; the = key saves one frame as it is and then one frame
    // with each of them hidden alone (EyeDump, DumpHide)
    bool dump_each = false;
    // game_taa = 0: the game's temporal anti-aliasing is left out (GameTaaOff); FXAA stays the launcher's row
    bool game_taa = true;
    // edge_margin = <degrees>: the eyes are drawn this much wider to the left and the right than the runtime's field of
    // view, and the layer states it: what reprojects the picture (frame generation, the runtime's turning) finds the
    // scene there instead of black edges when the head turns. The same pixels cover more: at 45 degrees a side, about
    // 11% less sharp across at 3 degrees, 19% at 5. Generated frames in the headset (SSW, ASW) do not get it.
    // edge_margin_v: the same up and down (for nodding).
    float edge_margin = 0.0f, edge_margin_v = 0.0f;
    // ffr = 1: fixed foveated rendering in true stereo (Vr::Foveation): full rate within ffr_inner degrees of the
    // middle of each eye, 2x2 out to ffr_outer, 4x4 beyond. ffr_down < 1 brings the lower part nearer (the dials).
    bool ffr = false;
    // smaa = 1: SMAA on each eye's scene before it goes to the runtime (SmaaPicture; DC_VR_SMAA, the \ key)
    bool smaa = false;
    // glow = <percent>: the game's glow (its bloom, a blurred copy of the picture added over it) in true stereo, 100 as
    // the game draws it (GlowScale; DC_VR_GLOW, Shift and the \ key)
    int glow = 100;
    // exposure_log = 1: the game's auto-exposure value four times a second with the head's pitch, in flat play too
    bool exposure_log = false;
    bool jitter_log = false; // JitterLog
    bool cockpit_pose = true; // cockpit_pose = 0 in vr.ini restores the original camera path
    // pose_log = 1 (development): the moments a frame may be stated to the headset with another turn than it was drawn
    // with (a camera jump after the hook, a frame without its camera, the head smoothing starting over), with the
    // head's speed and pitch then, and each second the head turns fast (PoseLog)
    bool pose_log = false;
    // dev_keys = 1 (or draw_trace): the keys for comparing and saving pictures (7, 8, 9, - ` . , / ' \ ; =). Without it
    // only recentring, the seat and the exposure ([ ]) answer: the rest of the keyboard is the game's.
    bool dev_keys = false;
    // The game's auto-exposure in VR (FilterExposure): exposure_bias in EV (+ brighter, - darker; the [ and ] keys),
    // exposure_time the seconds it takes to adapt, held while the head looks exposure_hold degrees up or down or more
    // (the dark dash and the bright sky swung it by three stops and more). exposure_filter = 0: the game's own.
    bool exposure_filter = true;
    float exposure_bias = 0.0f, exposure_time = 1.0f, exposure_hold = 15.0f;
    // exposure_rate: in the car (after its first 3 s) the exposure brightens at most this many stops a minute beyond its
    // level of the last minutes (0: no cap); it darkens as the game's does.
    // The game meters the whole frame, so a shaded turn or the dark dash raised it and the road flashed white when
    // the turn opened up; a few seconds of that now move it by a fraction of a stop, while a sunset in a race (a
    // slower change) is followed as the game sets it. No fixed ceiling: night tracks need 7-9 stops more than day.
    float exposure_rate = 3.0f;
    // exposure_gate: once the game has wanted a picture brighter (by half a stop or more) than the one shown for this
    // many seconds, the exposure_rate cap lets go and the exposure follows the game (exposure_time). A shaded turn or
    // trees pass within it and stay capped; a tunnel or a long shade does not (capped, a tunnel stayed 9 stops too
    // dark). 0: always capped, as in vr7. Replayed (with exposure_down 0.5) on a 2-minute headset log with a tunnel:
    // swings 0.54 stop in 2 s (the game's own 0.77, flat play 0.45; vr7 0.21), on average 0.24 stop darker than the
    // game (vr7 0.71), in the tunnel at most 2.8 stops darker (vr7 8.7) and within a stop of it after about 1.5 s.
    float exposure_gate = 1.5f;
    // exposure_down: the seconds it takes to darken (exposure_time is for brightening). Out of a tunnel, after the
    // gate let the exposure follow the game up, 1 s left the road 2.5 stops brighter than the game's for a while;
    // 0.5 s at most 1.1 stops (on the same log), with swings 0.54 instead of 0.51.
    float exposure_down = 0.5f;
    // meter_middle: the game meters the whole eye, and in the headset that is mostly the dark cabin (roof, pillars, the
    // legs), so it brightens the outside until the road, the walls and the cars wash out. With this the exposure follows
    // the middle of the eye instead, the part a 16:9 screen shows (60 degrees high), as the game was made for:
    // 1 = fully (the default: on a measured race the middle was 1.4-1.8 stops brighter than the whole eye, and that
    // looked right in the headset, overcast and readable), 0.5 = half way (log), 0 = the game's own metering.
    float meter_middle = 1.0f;
    // exposure_smooth = 1: our own smoothing of the game's exposure (exposure_time, exposure_down, exposure_hold,
    // exposure_rate, exposure_gate), made while the game metered the whole cabin; 0 (the default): the game's own speed,
    // a tunnel's brightness at once (the launcher's "Smooth exposure changes in VR")
    bool exposure_smooth = false;
    float ffr_inner = 35.0f, ffr_outer = 42.0f, ffr_down = 0.8f;
    // hide_target = <hex> ...: draws into a render target at these guest addresses are skipped (the audit's names)
    uint64_t hidden_targets[4]{};
    // recentre, seat up, down, left, right, forward, back: the number row (on every keyboard); the keypad works too
    // and the turn compensation, the reprojection, the DLSS model
    int keys[10] = {'0', '2', '1', '5', '6', '4', '3', '9', '8', '7'};
} settings;

struct State {
    bool failed = false;
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    int64_t swapchain_format = 0;
    uint32_t recommended_width = 0, recommended_height = 0; // the runtime's picture size per eye
    std::string system_name;      // the headset, as the runtime names it
    bool extensions_given = false; // AppendInstanceExtensions ran (OpenXR may start before it: the Auto size)
    uint32_t swapchain_width = 0, swapchain_height = 0;
    std::vector<XrSwapchainImageVulkanKHR> images;
    // the HUD's panel (a quad layer)
    XrSwapchain hud_swapchain = XR_NULL_HANDLE;
    uint32_t hud_width = 0, hud_height = 0;
    std::vector<XrSwapchainImageVulkanKHR> hud_images;
    bool hud_acquired = false;
    long long hud_us = 0; // its last picture
    bool running = false;
    // the frame between RecordFrame and AfterSubmit
    bool frame_begun = false, image_acquired = false;
    XrFrameState frame_state{XR_TYPE_FRAME_STATE};
    uint32_t width = 0, height = 0;   // one eye's picture
    bool afr_frame = false;           // the two eyes' last pictures side by side
    bool frame_tagged = false;        // one picture, its head pose known exactly
    XrPosef frame_pose{};
    int frame_eye = -1;      // the eye that frame was drawn for (-1: the middle)
    float frame_car[9]{};    // the car's axes (rows, world) of that frame: the turn compensation's reference
    bool turn_on = false;    // the car turn compensation (turn_comp, key_turn)
    XrView eyes[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; // the runtime's eyes this frame (xrLocateViews, LOCAL space)
    float logged_eyes[6]{};  // what was logged last: both eyes' horizontal angles and their distance
    bool reproject_frame = false; // this frame's layer: both eyes at the frame's head
    bool resampled_frame = false; // and each eye resampled to the runtime's angles (resample): `resampled_fov`
    XrFovf resampled_fov[2]{};
    bool cockpit_shown = false;
    long long cockpit_left_us = 0; // when the cockpit view was left last
    long long tagged_us = 0;       // the last frame drawn from the driver's head camera (tagged)
    bool cockpit_now = false;      // this frame's layer is the cockpit's (RecordFrame, for AfterSubmit)
    long long untracked_us = 0;    // since when the head's position has not been tracked (the centre waits for it)
    XrVector3f last_head{};        // the head's last place in the room (a jump: the runtime's room moved)
    long long last_head_us = 0;
    bool room_moved = false;       // the runtime said its room (LOCAL) moves
    // the recentred head
    bool have_centre = false;
    bool manual_centre = false; // the player recentred by the key: their aim (the wheel lined up) is kept from then on
    bool auto_centred = false;  // recentred on getting into the car (done once after the start)
    float centre_yaw = 0.0f;
    XrVector3f centre_position{0, 0, 0};
} st;

std::atomic<bool> active{false};
// The eyes made from depth (reproject, key_reproject): 0 off, 1 the other eye from each alternate frame, 2 both eyes
// from a frame drawn between them.
std::atomic<int> reproject_mode{0};
std::atomic<bool> hiding{true}; // hide_shader / hide_target in effect (the \ key)
std::atomic<uint64_t> solo_hide{0}; // dump_each: the one shader hidden in the frame being saved
std::atomic<bool> eye_dump{false};     // True stereo: the = key asks for one frame's two-layer targets (EyeDump)
std::atomic<bool> dlss_capture{false}; // the - key (without draw_trace): DLSS's inputs of 8 frames (DlssCapture)
std::atomic<int> game_taa_key{-1};     // the ; key: the game's TAA off and on in play (-1: as vr.ini says)
std::atomic<int> mirror_key{-1};       // Ctrl+M: desktop monitor mirror off and on in play (-1: as vr.ini/env says)
std::atomic<bool> hud_layer_off{false};    // the ` key: the HUD's own layer left out (only the scene's goes to the runtime)
constexpr int kHeadsetSeries = 8;     // the . key: frames saved
std::atomic<int> headset_shot{0};       // the . key: frames still to save (the first: both eyes as PNGs)
std::atomic<bool> resample_key_off{false}; // the / key: the runtime's own stretch, to compare
std::atomic<int> resample_kernel_key{-1};   // Shift and the / key: the resample's filter (-1: as vr.ini says)
std::atomic<int> half_rate_key{-1};         // the , key: half the headset's rate on (1) or off (0); -1 vr.ini's
std::atomic<bool> ffr_key_off{false};  // the ' key: foveated rendering off to compare (FfrOn)
std::atomic<long long> cockpit_since_us{0}; // when the in-car view began (0: not in it), for exposure_rate
std::atomic<int> glow_key{-1};         // Shift and the \ key: the glow as the game draws it (1) or as set (0)
std::atomic<int> smaa_key{-1};         // the \ key: SMAA on (1) or off (0); -1 vr.ini's / the launcher's
bool mv_shift_on = true; // multiview: each eye's clip shift (key 8 turns it off to compare)
std::atomic<int> trace_mark{0}; // draw_trace: 1 the [ key was pressed, 2 the ] key
// draw_trace: the minus key moves the eyes' order by one frame (the next call draws the same eye again)
std::atomic<int> eye_shifts{0};
std::string instance_extension_storage, device_extension_storage;
std::deque<std::string> extension_names;

long long NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool Ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) {
        return true;
    }
    std::printf("VR: %s failed (%d)\n", what, int(r));
    return false;
}

#ifdef _WIN32
std::wstring ExeDir() {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe, n);
    return dir.substr(0, dir.find_last_of(L"\\/") + 1);
}

// The seat the keys set: vr_seat.ini in the user folder (data\user, with the saves: it moves to a new install with
// them), next to the game when there is none.
std::wstring SeatPath() {
    const wchar_t* user = _wgetenv(L"DC_GPU_USER_DIR");
    return (user && *user ? std::wstring(user) + L"\\" : ExeDir()) + L"vr_seat.ini";
}
#endif

void ReadSeat() {
#ifdef _WIN32
    FILE* f = _wfopen(SeatPath().c_str(), L"rb");
    if (!f) {
        return;
    }
    char line[128];
    float value = 0;
    while (std::fgets(line, sizeof line, f)) {
        if (std::sscanf(line, " seat_x = %f", &value) == 1) settings.seat[0] = value;
        else if (std::sscanf(line, " seat_y = %f", &value) == 1) settings.seat[1] = value;
        else if (std::sscanf(line, " seat_z = %f", &value) == 1) settings.seat[2] = value;
    }
    std::fclose(f);
    std::printf("VR: the seat from vr_seat.ini: x %.2f, y %.2f, z %.2f m\n", settings.seat[0], settings.seat[1],
                settings.seat[2]);
#endif
}

bool SaveSeat() {
#ifdef _WIN32
    FILE* f = _wfopen(SeatPath().c_str(), L"wb");
    if (!f) {
        return false;
    }
    std::fprintf(f,
                 "# VR: where the eyes sit relative to the game's own head point, metres (x left, y up, z forward).\n"
                 "# The seat keys write it; delete this file for the game's own seat.\n"
                 "seat_x = %.2f\nseat_y = %.2f\nseat_z = %.2f\n",
                 settings.seat[0], settings.seat[1], settings.seat[2]);
    std::fclose(f);
    return true;
#else
    return false;
#endif
}

// The headset's eye angles from the last session (vr_eyes.ini in the user folder, beside vr_seat.ini): the Auto
// headset picture is chosen before a session can give them.
#ifdef _WIN32
std::wstring EyesPath() {
    const wchar_t* user = _wgetenv(L"DC_GPU_USER_DIR");
    return (user && *user ? std::wstring(user) + L"\\" : ExeDir()) + L"vr_eyes.ini";
}
#endif

bool ReadEyes(XrFovf (&eyes)[2]) {
#ifdef _WIN32
    FILE* f = _wfopen(EyesPath().c_str(), L"rb");
    if (!f) {
        return false;
    }
    char line[256];
    bool same = false;
    int found = 0;
    while (std::fgets(line, sizeof line, f)) {
        if (!std::strncmp(line, "system = ", 9)) {
            std::string name = line + 9;
            while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
            same = name == st.system_name;
        }
        for (int e = 0; e < 2; ++e) {
            XrFovf& v = eyes[e];
            if (std::sscanf(line, e == 0 ? " left = %f %f %f %f" : " right = %f %f %f %f", &v.angleLeft, &v.angleRight,
                            &v.angleUp, &v.angleDown) == 4) {
                found |= 1 << e;
            }
        }
    }
    std::fclose(f);
    return same && found == 3;
#else
    return false;
#endif
}

void SaveEyes(const XrFovf (&eyes)[2]) {
#ifdef _WIN32
    FILE* f = _wfopen(EyesPath().c_str(), L"wb");
    if (!f) {
        return;
    }
    std::fprintf(f,
                 "# VR: the headset's eyes as its runtime gave them last (radians: left right up down), for the Auto "
                 "headset picture.\nsystem = %s\nleft = %.5f %.5f %.5f %.5f\nright = %.5f %.5f %.5f %.5f\n",
                 st.system_name.c_str(), eyes[0].angleLeft, eyes[0].angleRight, eyes[0].angleUp, eyes[0].angleDown,
                 eyes[1].angleLeft, eyes[1].angleRight, eyes[1].angleUp, eyes[1].angleDown);
    std::fclose(f);
#endif
}

// A key name of vr.ini: one character (a letter, a digit, [ ] ; and so on), F1..F12 or a few names. 0: unknown.
int KeyCode(const char* name) {
#ifdef _WIN32
    std::string n = name;
    for (auto& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (n.size() == 1) {
        const SHORT scan = VkKeyScanA(n[0]);
        return scan == -1 ? 0 : (scan & 0xff);
    }
    if (n[0] == 'f' && n.size() <= 3) {
        const int f = std::atoi(n.c_str() + 1);
        if (f >= 1 && f <= 12) return VK_F1 + f - 1;
    }
    static const struct {
        const char* name;
        int code;
    } names[] = {{"pageup", VK_PRIOR}, {"pagedown", VK_NEXT}, {"home", VK_HOME}, {"end", VK_END},
                 {"insert", VK_INSERT}, {"delete", VK_DELETE}, {"up", VK_UP}, {"down", VK_DOWN},
                 {"left", VK_LEFT}, {"right", VK_RIGHT}, {"space", VK_SPACE}, {"tab", VK_TAB}};
    for (const auto& k : names) {
        if (n == k.name) return k.code;
    }
#endif
    return 0;
}

// The launcher's VR tab: DC_VR_FFR = 0 (off) to 3 (strong), DC_VR_EDGE_MARGIN = degrees, DC_VR_EXPOSURE_BIAS = EV,
// DC_VR_SMAA = 0 or 1, DC_VR_GLOW = percent, DC_VR_SMOOTHING = 0 (off), 1 (light) or 2 (strong). They come after
// vr.ini.
void LauncherSettings() {
    if (const char* v = std::getenv("DC_VR_METER"); v && *v) {
        settings.meter_middle = std::clamp(float(std::atof(v)) / 100.0f, 0.0f, 1.0f);
        std::printf("VR: the exposure meters the middle of the eye %.0f%%\n", settings.meter_middle * 100.0f);
    }
    if (const char* v = std::getenv("DC_VR_EXPOSURE_SMOOTH"); v && *v) {
        settings.exposure_smooth = *v != '0';
        std::printf("VR: exposure changes %s\n", settings.exposure_smooth ? "smoothed (ours)" : "at the game's own speed");
    }
    if (const char* v = std::getenv("DC_VR_AUTO_RECENTRE"); v && *v) {
        settings.auto_recentre = std::clamp(std::atoi(v), 0, 2);
        std::printf("VR: recentring on getting into the car: %s\n",
                    settings.auto_recentre == 0   ? "off (only by the key)"
                    : settings.auto_recentre == 1 ? "the first time after the start"
                                                  : "every time");
    }
    if (const char* v = std::getenv("DC_VR_SMOOTHING"); v && *v) {
        // Light: 2 Hz still, about 7 Hz at 5 cm/s or 20 degrees/s (a few hundredths of a second behind). Strong (the
        // earlier default): 0.5 Hz still, 1 Hz at 5 cm/s: a slow lean was about a sixth of a second behind.
        const int level = std::clamp(std::atoi(v), 0, 2);
        settings.smoothing = level > 0;
        if (level == 1) {
            settings.smooth_hz = 2.0f, settings.smooth_turn = 0.25f, settings.smooth_move = 1.0f;
        } else if (level == 2) {
            settings.smooth_hz = 0.5f, settings.smooth_turn = 0.05f, settings.smooth_move = 0.1f;
        }
        std::printf("VR: head smoothing %s\n", level == 0 ? "off" : level == 1 ? "light" : "strong");
    }
    if (const char* v = std::getenv("DC_VR_GLOW"); v && *v) {
        settings.glow = std::clamp(std::atoi(v), 0, 100);
    }
    if (const char* v = std::getenv("DC_VR_SMAA"); v && *v) {
        settings.smaa = *v != '0';
    }
    if (const char* v = std::getenv("DC_VR_FFR"); v && *v) {
        static constexpr float zones[4][2] = {{35.0f, 42.0f}, {40.0f, 48.0f}, {35.0f, 42.0f}, {28.0f, 36.0f}};
        const int level = std::clamp(std::atoi(v), 0, 3);
        settings.ffr = level > 0;
        settings.ffr_inner = zones[level][0], settings.ffr_outer = zones[level][1];
    }
    if (const char* v = std::getenv("DC_VR_EDGE_MARGIN"); v && *v) {
        settings.edge_margin = std::clamp(float(std::atof(v)), 0.0f, 10.0f);
    }
    if (const char* v = std::getenv("DC_VR_EXPOSURE_BIAS"); v && *v) {
        settings.exposure_bias = std::clamp(float(std::atof(v)), -4.0f, 4.0f);
    }
    if (const char* v = std::getenv("DC_VR_MIRROR"); v && *v) {
        settings.mirror = *v != '0';
        std::printf("VR: monitor mirror %s (DC_VR_MIRROR=%s; Ctrl+M toggles)\n",
                    settings.mirror ? "on" : "off", v);
    }
}

void ReadSettings() {
#ifdef _WIN32
    FILE* f = _wfopen((ExeDir() + L"vr.ini").c_str(), L"rb");
    if (!f) {
        LauncherSettings();
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        char key[64] = "", name[32] = "";
        if (std::sscanf(line, " key_%63[a-z_] = %31s", key, name) == 2) {
            static const char* const actions[10] = {"recentre", "up",   "down", "left",      "right",
                                                    "forward",  "back", "turn", "reproject", "dlss_model"};
            for (int a = 0; a < 10; ++a) {
                if (std::string(key) == actions[a]) {
                    const int code = KeyCode(name);
                    if (code) settings.keys[a] = code;
                    else std::printf("VR: vr.ini: unknown key '%s'\n", name);
                }
            }
            continue;
        }
        // dlss_model = auto, k, l or m: DLSS's model (preset) in VR (the launcher rewrites driveclub.ini)
        if (std::sscanf(line, " dlss_model = %31s", name) == 1) {
            const char c = char(std::tolower(static_cast<unsigned char>(name[0])));
            DcSettings::Get().dlss_model = c == 'k' ? 11 : c == 'l' ? 12 : c == 'm' ? 13 : 0;
            continue;
        }
        // hide_shader = dc8e480a 44606ffd: draws with these vertex or pixel shaders are skipped (up to 32, hex)
        char list[200] = "";
        if (std::sscanf(line, " hide_shader = %199[^\r\n#]", list) == 1) {
            char* at = list;
            for (uint64_t& hash : settings.hidden) {
                while (*at == ' ' || *at == ',' || *at == '\t') ++at;
                char* end = at;
                hash = std::strtoull(at, &end, 16);
                if (end == at) break;
                std::printf("VR: draws with shader %llx are hidden (hide_shader)\n", (unsigned long long)hash);
                at = end;
            }
            continue;
        }
        // audit_vs = d7c64806: the audit lists that shader's passes, their reads and writes (DC_VR_AUDIT_VS)
        if (std::sscanf(line, " audit_vs = %199[0-9a-fA-F]", list) == 1) {
            _putenv((std::string("DC_VR_AUDIT_VS=") + list).c_str());
            continue;
        }
        // audit_addr = 5034670000: the audit lists the passes that write there (DC_VR_AUDIT_ADDR)
        if (std::sscanf(line, " audit_addr = %199[0-9a-fA-F]", list) == 1) {
            _putenv((std::string("DC_VR_AUDIT_ADDR=") + list).c_str());
            continue;
        }
        // dump_target = 500ac50000: the eye dump saves that render target alone (DC_VR_DUMP_TARGET)
        if (std::sscanf(line, " dump_target = %199[0-9a-fA-F]", list) == 1) {
            _putenv((std::string("DC_VR_DUMP_TARGET=") + list).c_str());
            continue;
        }
        // hide_target = 50101a8000: draws into the render target at that guest address are skipped (up to 4, hex)
        if (std::sscanf(line, " hide_target = %199[^\r\n#]", list) == 1) {
            char* at = list;
            for (uint64_t& address : settings.hidden_targets) {
                while (*at == ' ' || *at == ',' || *at == '\t') ++at;
                char* end = at;
                address = std::strtoull(at, &end, 16);
                if (end == at) break;
                std::printf("VR: draws into %llx are hidden (hide_target; the \\ key shows them again)\n",
                            (unsigned long long)address);
                at = end;
            }
            continue;
        }
        float value = 0;
        if (std::sscanf(line, " %63[a-z_] = %f", key, &value) != 2) {
            continue;
        }
        const std::string k = key;
        if (k == "afr") settings.afr = value != 0;
        else if (k == "rigid") settings.rigid = value != 0;
        else if (k == "smoothing") settings.smoothing = value != 0;
        else if (k == "auto_recentre") settings.auto_recentre = std::clamp(int(value), 0, 2);
        else if (k == "diag") settings.diag = value != 0;
        else if (k == "draw_trace") settings.draw_trace = value != 0;
        // audit = 1: the multiview audit (DC_VR_AUDIT), the passes that give both eyes one eye's picture, in the log
        else if (k == "audit" && value != 0) _putenv("DC_VR_AUDIT=1");
        // gpu_profile = 1: the GPU time of each pass in the log (DC_GPU_PROFILE; the diagnostics build only)
        else if (k == "gpu_profile" && value != 0) _putenv("DC_GPU_PROFILE=1");
        // ffr_extra = 1: foveated rendering also for the reflection trace and the ambient occlusion (the launcher's
        // "Foveated reflections and occlusion" sets it as well)
        else if (k == "ffr_extra" && value != 0) _putenv("DC_VR_FFR_EXTRA=1");
        else if (k == "dump_each") settings.dump_each = value != 0;
        else if (k == "game_taa") settings.game_taa = value != 0;
        else if (k == "edge_margin" && value >= 0.0f && value <= 10.0f) settings.edge_margin = value;
        else if (k == "edge_margin_v" && value >= 0.0f && value <= 10.0f) settings.edge_margin_v = value;
        else if (k == "ffr") settings.ffr = value != 0;
        else if (k == "smaa") settings.smaa = value != 0;
        else if (k == "glow" && value >= 0.0f && value <= 100.0f) settings.glow = int(value + 0.5f);
        else if (k == "exposure_log") settings.exposure_log = value != 0;
        else if (k == "jitter_log") settings.jitter_log = value != 0;
        else if (k == "cockpit_pose") settings.cockpit_pose = value != 0;
        else if (k == "pose_log") settings.pose_log = value != 0;
        else if (k == "dev_keys") settings.dev_keys = value != 0;
        else if (k == "exposure_filter") settings.exposure_filter = value != 0;
        else if (k == "exposure_bias" && value >= -4.0f && value <= 4.0f) settings.exposure_bias = value;
        else if (k == "exposure_time" && value >= 0.0f && value <= 10.0f) settings.exposure_time = value;
        else if (k == "exposure_hold" && value >= 0.0f && value <= 90.0f) settings.exposure_hold = value;
        else if (k == "exposure_rate" && value >= 0.0f && value <= 600.0f) settings.exposure_rate = value;
        else if (k == "exposure_gate" && value >= 0.0f && value <= 60.0f) settings.exposure_gate = value;
        else if (k == "exposure_down" && value >= 0.0f && value <= 10.0f) settings.exposure_down = value;
        else if (k == "meter_middle" && value >= 0.0f && value <= 1.0f) settings.meter_middle = value;
        else if (k == "exposure_smooth") settings.exposure_smooth = value != 0;
        else if (k == "ffr_inner" && value >= 5.0f && value <= 80.0f) settings.ffr_inner = value;
        else if (k == "ffr_outer" && value >= 5.0f && value <= 85.0f) settings.ffr_outer = value;
        else if (k == "ffr_down" && value >= 0.3f && value <= 2.0f) settings.ffr_down = value;
        else if (k == "frame_pose") settings.frame_pose = value != 0;
        else if (k == "frame_pose_max" && value >= 0.0f && value <= 180.0f) settings.frame_pose_max = value;
        else if (k == "ipd" && value > 0.0f && value < 0.2f) settings.ipd = value, settings.ipd_set = true;
        else if (k == "runtime_fov") settings.runtime_fov = value != 0;
        else if (k == "resample") settings.resample = value != 0;
        else if (k == "eye_copy") settings.eye_copy = value != 0;
        else if (k == "resample_kernel" && value >= 0 && value <= 4) settings.resample_kernel = int(value);
        else if (k == "half_rate") settings.half_rate = value != 0;
        else if (k == "seat_x") settings.seat[0] = value;
        else if (k == "seat_y") settings.seat[1] = value;
        else if (k == "seat_z") settings.seat[2] = value;
        else if (k == "smooth_hz" && value > 0.01f) settings.smooth_hz = value;
        else if (k == "smooth_turn" && value >= 0) settings.smooth_turn = value;
        else if (k == "smooth_move" && value >= 0) settings.smooth_move = value;
        else if (k == "cockpit_vfov" && value > 10) settings.cockpit_vfov = value;
        else if (k == "screen_vfov" && value > 5) settings.screen_vfov = value;
        else if (k == "latency_ms" && value >= 0) settings.latency_ms = value;
        else if (k == "hud_layer") settings.hud_layer = value != 0;
        else if (k == "hud_distance" && value > 0.2f) settings.hud_distance = value;
        else if (k == "hud_width" && value > 0.1f) settings.hud_width = value;
        else if (k == "hud_y") settings.hud_y = value;
        else if (k == "turn_comp" && value >= 0.0f && value <= 1.0f) settings.turn_comp = value;
        else if (k == "reproject" && value >= 0 && value <= 2) settings.reproject = int(value);
        else if (k == "screen_quad") settings.screen_quad = value != 0;
        else if (k == "window") settings.window = value != 0;
        else if (k == "mirror") settings.mirror = value != 0;
        else if (k == "window_eye" && (value == 0 || value == 1)) settings.window_eye = int(value);
        else if (k == "screen_distance" && value > 0.3f) settings.screen_distance = value;
    }
    std::fclose(f);
    LauncherSettings();
#endif
}

template <typename T>
void Load(T& out, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    xr.GetInstanceProcAddr(st.instance, name, &f);
    out = reinterpret_cast<T>(f);
}

// Starts OpenXR: the loader, the instance and the headset. False: VR stays off.
bool Start() {
#ifdef _WIN32
    HMODULE loader = LoadLibraryW(L"openxr_loader.dll");
    if (!loader) {
        std::printf("VR: openxr_loader.dll not found next to the game\n");
        return false;
    }
    xr.GetInstanceProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(loader, "xrGetInstanceProcAddr"));
#endif
    if (!xr.GetInstanceProcAddr) {
        return false;
    }
    Load(xr.CreateInstance, "xrCreateInstance");
    const char* const extensions[] = {XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strcpy(info.applicationInfo.applicationName, "DriveClub");
    std::strcpy(info.applicationInfo.engineName, "DriveClub Recomp");
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    info.enabledExtensionCount = 1;
    info.enabledExtensionNames = extensions;
    if (!xr.CreateInstance || !Ok(xr.CreateInstance(&info, &st.instance), "xrCreateInstance")) {
        return false;
    }
    Load(xr.GetSystem, "xrGetSystem");
    Load(xr.GetSystemProperties, "xrGetSystemProperties");
    Load(xr.CreateSession, "xrCreateSession");
    Load(xr.PollEvent, "xrPollEvent");
    Load(xr.BeginSession, "xrBeginSession");
    Load(xr.EndSession, "xrEndSession");
    Load(xr.WaitFrame, "xrWaitFrame");
    Load(xr.BeginFrame, "xrBeginFrame");
    Load(xr.EndFrame, "xrEndFrame");
    Load(xr.CreateReferenceSpace, "xrCreateReferenceSpace");
    Load(xr.LocateSpace, "xrLocateSpace");
    Load(xr.LocateViews, "xrLocateViews");
    Load(xr.GetInstanceProperties, "xrGetInstanceProperties");
    Load(xr.EnumerateSwapchainFormats, "xrEnumerateSwapchainFormats");
    Load(xr.CreateSwapchain, "xrCreateSwapchain");
    Load(xr.DestroySwapchain, "xrDestroySwapchain");
    Load(xr.EnumerateSwapchainImages, "xrEnumerateSwapchainImages");
    Load(xr.AcquireSwapchainImage, "xrAcquireSwapchainImage");
    Load(xr.WaitSwapchainImage, "xrWaitSwapchainImage");
    Load(xr.ReleaseSwapchainImage, "xrReleaseSwapchainImage");
    Load(xr.GetVulkanInstanceExtensionsKHR, "xrGetVulkanInstanceExtensionsKHR");
    Load(xr.GetVulkanDeviceExtensionsKHR, "xrGetVulkanDeviceExtensionsKHR");
    Load(xr.GetVulkanGraphicsDeviceKHR, "xrGetVulkanGraphicsDeviceKHR");
    Load(xr.GetVulkanGraphicsRequirementsKHR, "xrGetVulkanGraphicsRequirementsKHR");
    XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
    system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!Ok(xr.GetSystem(st.instance, &system_info, &st.system), "xrGetSystem (is the headset connected?)")) {
        return false;
    }
    XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
    xr.GetSystemProperties(st.instance, st.system, &props);
    XrInstanceProperties runtime{XR_TYPE_INSTANCE_PROPERTIES};
    if (xr.GetInstanceProperties && XR_SUCCEEDED(xr.GetInstanceProperties(st.instance, &runtime))) {
        std::printf("VR: runtime %s %u.%u.%u\n", runtime.runtimeName, XR_VERSION_MAJOR(runtime.runtimeVersion),
                    XR_VERSION_MINOR(runtime.runtimeVersion), unsigned(XR_VERSION_PATCH(runtime.runtimeVersion)));
    }
    std::printf("VR: headset %s\n", props.systemName);
    st.system_name = props.systemName;
    // The picture size the runtime asks for per eye (Virtual Desktop: its quality setting) and the most it takes:
    // a bigger picture is scaled down to it on the way to the headset.
    PFN_xrEnumerateViewConfigurationViews views_fn = nullptr;
    xr.GetInstanceProcAddr(st.instance, "xrEnumerateViewConfigurationViews",
                           reinterpret_cast<PFN_xrVoidFunction*>(&views_fn));
    uint32_t view_count = 0;
    XrViewConfigurationView views[2]{{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    if (views_fn && XR_SUCCEEDED(views_fn(st.instance, st.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                          &view_count, views)) &&
        view_count == 2) {
        st.recommended_width = views[0].recommendedImageRectWidth;
        st.recommended_height = views[0].recommendedImageRectHeight;
        std::printf("VR: the runtime asks for %ux%u per eye (at most %ux%u)\n", views[0].recommendedImageRectWidth,
                    views[0].recommendedImageRectHeight, views[0].maxImageRectWidth, views[0].maxImageRectHeight);
    }
    return true;
}

// "A B C" into separate names, added to `out` unless there; the names live in `extension_names` (a deque, so
// their storage never moves) for the Vulkan create infos.
void AddNames(const std::string& list, std::vector<const char*>& out) {
    size_t at = 0;
    while (at < list.size()) {
        const size_t end = list.find(' ', at);
        const std::string name = list.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? list.size() : end + 1;
        if (name.empty()) {
            continue;
        }
        bool have = false;
        for (const char* e : out) {
            have = have || (e && name == e);
        }
        if (!have) {
            extension_names.push_back(name);
            out.push_back(extension_names.back().c_str());
        }
    }
}

// ---- small maths ------------------------------------------------------------------------------------------------------
struct Quat {
    float x, y, z, w;
};
Quat Mul(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Quat AxisAngle(float x, float y, float z, float radians) {
    const float s = std::sin(radians * 0.5f);
    return {x * s, y * s, z * s, std::cos(radians * 0.5f)};
}
Quat Conj(Quat q) {
    return {-q.x, -q.y, -q.z, q.w};
}
Quat ToQuat(const XrQuaternionf& q) {
    return {q.x, q.y, q.z, q.w};
}
XrVector3f Rotate(Quat q, XrVector3f v) {
    const Quat p = Mul(Mul(q, {v.x, v.y, v.z, 0}), Conj(q));
    return {p.x, p.y, p.z};
}
float AngleDeg(const XrQuaternionf& a, const XrQuaternionf& b) {
    const float d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * std::acos(std::fmin(1.0f, d)) * 180.0f / Pi;
}
// pose_log: the head's turning speed (degrees/s) and pitch as the last frame was stated
std::atomic<float> pose_log_speed{0.0f}, pose_log_pitch{0.0f};
void PoseLog(const char* format, ...) {
    if (!settings.pose_log) {
        return;
    }
    // at most 20 lines a second
    static std::atomic<long long> window_us{0};
    static std::atomic<int> lines{0};
    const long long now = NowUs();
    if (now - window_us.load() > 1000000) {
        window_us.store(now);
        lines.store(0);
    }
    if (lines.fetch_add(1) >= 20) {
        return;
    }
    char text[320];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::printf("VR pose %.2f s: %s (head %.0f deg/s, pitch %+.0f)\n", double(now % 100000000000LL) / 1e6, text,
                pose_log_speed.load(), pose_log_pitch.load());
    std::fflush(stdout);
}
XrQuaternionf Nlerp(XrQuaternionf a, XrQuaternionf b, float t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) {
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    XrQuaternionf q{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}
// Yaw of where the head looks, degrees, right positive. OpenXR: -Z forward, +Y up.
float Yaw(const XrQuaternionf& q) {
    const float fx = -2.0f * (q.x * q.z + q.w * q.y);
    const float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    return std::atan2(fx, -fz) * 180.0f / Pi;
}

// ---- the session ------------------------------------------------------------------------------------------------------
void PollEvents() {
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (xr.PollEvent(st.instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& change = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            if (change.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                st.running = Ok(xr.BeginSession(st.session, &begin), "xrBeginSession");
            } else if (change.state == XR_SESSION_STATE_STOPPING) {
                xr.EndSession(st.session);
                st.running = false;
            } else if (change.state == XR_SESSION_STATE_EXITING || change.state == XR_SESSION_STATE_LOSS_PENDING) {
                st.running = false;
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            const auto& change = reinterpret_cast<const XrEventDataReferenceSpaceChangePending&>(event);
            if (change.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                st.room_moved = true; // the centre is taken again with the next head (under the head's lock)
                std::printf("VR: the runtime moved its room (recentring)\n");
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            st.running = false;
            st.failed = true;
            active = false;
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

bool EnsureSwapchain(XrSwapchain& swapchain, uint32_t& swapchain_width, uint32_t& swapchain_height,
                     std::vector<XrSwapchainImageVulkanKHR>& images, uint32_t width, uint32_t height) {
    if (swapchain && swapchain_width == width && swapchain_height == height) {
        return true;
    }
    // The runtime may submit to the game's queue in these calls (SteamVR: its images' keyed mutexes), so they are made
    // under the queue lock as every other submission (found by red1ty).
    std::scoped_lock lock{*DcVr::g_queue_mutex};
    if (swapchain) {
        xr.DestroySwapchain(swapchain);
        swapchain = XR_NULL_HANDLE;
    }
    if (!st.swapchain_format) {
        uint32_t count = 0;
        xr.EnumerateSwapchainFormats(st.session, 0, &count, nullptr);
        std::vector<int64_t> formats(count);
        xr.EnumerateSwapchainFormats(st.session, count, &count, formats.data());
        // The pictures hold sRGB values in RGBA8: copied bit for bit into an sRGB image, the runtime reads them right.
        for (const int64_t f : formats) {
            if (f == VK_FORMAT_R8G8B8A8_SRGB) st.swapchain_format = f;
        }
        if (!st.swapchain_format) {
            std::printf("VR: the runtime has no R8G8B8A8_SRGB swapchain\n");
            st.failed = true;
            return false;
        }
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    info.format = st.swapchain_format;
    info.sampleCount = 1;
    info.width = width;
    info.height = height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    if (!Ok(xr.CreateSwapchain(st.session, &info, &swapchain), "xrCreateSwapchain")) {
        st.failed = true;
        return false;
    }
    uint32_t count = 0;
    xr.EnumerateSwapchainImages(swapchain, 0, &count, nullptr);
    images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    xr.EnumerateSwapchainImages(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    swapchain_width = width;
    swapchain_height = height;
    std::printf("VR: swapchain %ux%u%s\n", width, height, &images == &st.hud_images ? " (the HUD)" : "");
    if (&images != &st.hud_images && st.recommended_height) {
        std::printf("VR: each eye's picture is %u pixels high, %.0f%% of the runtime's %u\n", height,
                    100.0f * float(height) / float(st.recommended_height), st.recommended_height);
    }
    return true;
}

// ---- the driver's head camera, moved by the headset -------------------------------------------------------------------
// DriveClub 1.28, the driver's head camera's update (guest +0xb916d0, `this` in r15). At the hook (guest +0xb92420)
// +0x270..+0x2a0 hold the camera's world matrix the renderer draws from (just written by +0xb93510) and +0x2d0..+0x300
// the car body's: rows of four floats, the x, y and z axis and the position, in metres; the axes point left, up and
// forward.
bool hook_installed = false;
std::mutex head_mutex;
XrPosef head_now{{0, 0, 0, 1}, {0, 0, 0}}; // the headset, LOCAL space (from the present thread)
bool head_now_valid = false;
std::atomic<long long> hook_time_us{0};    // the hook's last run: the driver's head camera is in use

// Each call of the hook: the head pose it used and the camera it left for the game.
struct HookCall {
    long long time_us = 0;
    XrPosef head{};      // the middle of the head, LOCAL space
    float position[3]{}; // the camera's world position the game draws from
    int eye = -1;        // alternate frames: 0 the left eye, 1 the right, -1 the middle
    const float* camera = nullptr; // which driver's head camera
    float car[9]{};      // the frame the head turns in (the car body's axes as rows, world): the car's turn
    float forward[3]{};  // the camera's z axis (world): with the position it names the frame's camera
    float axes[9]{};     // the camera's axes as the hook set them (rows x, y, z; world)
    float seat[3]{};     // the camera's position in the axes of `car`, from the car's own point: CarView
};
HookCall head_history[64];
std::atomic<int> drawing_eye{-1}; // the eye the head hook set the camera up for last
unsigned head_next = 0;

// The head for the game, steadied: a "1 euro" filter (Casiez et al.), whose cut-off frequency rises with the speed:
// a head holding still is smoothed hard, a turning one passes almost as it is.
struct HeadFilter {
    bool init = false;
    long long time_us = 0;
    XrPosef pose{};
    float turn_speed = 0.0f, move_speed = 0.0f; // degrees/s, cm/s (smoothed)
} head_filter;
float Alpha(float hz, float dt) {
    return 1.0f / (1.0f + 1.0f / (2.0f * Pi * hz * dt));
}
XrPosef Steady(const XrPosef& raw) {
    HeadFilter& f = head_filter;
    const long long now = NowUs();
    if (!settings.smoothing || !f.init || now - f.time_us > 200000) {
        if (settings.smoothing && f.init) {
            PoseLog("the head smoothing starts over after %.0f ms, %.1f degrees behind the head",
                    double(now - f.time_us) / 1000.0, AngleDeg(f.pose.orientation, raw.orientation));
        }
        f = {true, now, raw, 0.0f, 0.0f};
        return raw;
    }
    const float dt = std::fmax(0.001f, float(now - f.time_us) / 1e6f);
    f.time_us = now;
    const float dx = raw.position.x - f.pose.position.x, dy = raw.position.y - f.pose.position.y,
                dz = raw.position.z - f.pose.position.z;
    const float turn = AngleDeg(f.pose.orientation, raw.orientation) / dt;
    const float move = std::sqrt(dx * dx + dy * dy + dz * dz) * 100.0f / dt;
    const float speed_alpha = Alpha(2.0f, dt);
    f.turn_speed += (turn - f.turn_speed) * speed_alpha;
    f.move_speed += (move - f.move_speed) * speed_alpha;
    const float a_turn = Alpha(settings.smooth_hz + settings.smooth_turn * f.turn_speed, dt);
    const float a_move = Alpha(settings.smooth_hz + settings.smooth_move * f.move_speed, dt);
    f.pose.orientation = Nlerp(f.pose.orientation, raw.orientation, a_turn);
    f.pose.position = {f.pose.position.x + dx * a_move, f.pose.position.y + dy * a_move,
                       f.pose.position.z + dz * a_move};
    return f.pose;
}

// The game updates more than one driver's head camera (two cars' or two cameras' of one car, each frame, one after
// the other): each keeps its own seat point and its own eye for alternate frames; the frame's camera match tells
// which one is drawn.
struct CameraState {
    const float* camera = nullptr;
    long long last_us = 0;
    float seat_point[3]{};
    long long seat_time_us = 0;
    int next_eye = 0;
    int eye_shifts = 0; // the eye_shifts taken
    float diag_eye[3]{};
    long long diag_us = 0;
    float written[16]{}; // jitter_log: the head camera as the hook left it (seen again: not the game's own)
};
std::mutex camera_state_mutex;
CameraState camera_states[64];
// The camera the frames are drawn from (found by NoteCameraConstants), and when: the others (each opponent's car has
// one too) are left as the game has them.
std::atomic<const float*> drawn_camera{nullptr};
std::atomic<long long> drawn_camera_us{0};
CameraState& StateOf(const float* camera) {
    CameraState* oldest = &camera_states[0];
    for (auto& c : camera_states) {
        if (c.camera == camera) return c;
        if (c.last_us < oldest->last_us) oldest = &c;
    }
    *oldest = {};
    oldest->camera = camera;
    if (settings.diag) {
        int live = 0;
        for (const auto& c : camera_states) live += c.camera && NowUs() - c.last_us < 1000000;
        std::printf("VR diag: driver's head camera %p updated (%d updated lately)\n", (const void*)camera, live + 1);
    }
    return *oldest;
}

// diag = 1: where the game puts the driver's eyes, in the car's axes (x left, y up, z forward), each time it changes
// (another car, a restart): the head pose it builds (+0x310..+0x340, from the car's POSITION_OFFSET, the neck and the
// head-to-eyes offset) and the point of the camera the renderer draws from (+0x270).
void DiagHeadPoint(const float* camera, CameraState& state) {
    float* const last = state.diag_eye;
    long long& last_us = state.diag_us;
    const long long now = NowUs();
    const float* car = camera + 0x2d0 / 4;
    const float* drawn = camera + 0x270 / 4;
    const float* pose = camera + 0x310 / 4;
    const float eye[3] = {pose[12], pose[13], pose[14]};
    const float dx = eye[0] - last[0], dy = eye[1] - last[1], dz = eye[2] - last[2];
    if (last_us && dx * dx + dy * dy + dz * dz < 0.05f * 0.05f) {
        return;
    }
    last[0] = eye[0], last[1] = eye[1], last[2] = eye[2];
    last_us = now;
    float point[3];
    for (int i = 0; i < 3; ++i) {
        point[i] = 0.0f;
        for (int k = 0; k < 3; ++k) point[i] += (drawn[12 + k] - car[12 + k]) * car[i * 4 + k];
    }
    std::printf("VR diag: camera %p: the game's head pose puts the eyes at x %.3f y %.3f z %.3f; the drawn camera is at "
                "x %.3f y %.3f z %.3f (car axes, metres; the car's axis lengths %.3f %.3f %.3f)\n",
                (const void*)camera, eye[0], eye[1], eye[2], point[0], point[1], point[2],
                std::sqrt(car[0] * car[0] + car[1] * car[1] + car[2] * car[2]),
                std::sqrt(car[4] * car[4] + car[5] * car[5] + car[6] * car[6]),
                std::sqrt(car[8] * car[8] + car[9] * car[9] + car[10] * car[10]));
}

// ---- vr.ini jitter_log = 1: how much the game's cameras shake (without a headset too) -------------------------------
// Every 3 s, for each camera: how far it moved and turned from one frame to the next, and the shake: how much that
// changed from the frame before (none for a camera standing still or moving evenly). The turns are in arc minutes,
// split into pitch (up and down), yaw (left and right) and roll; a pixel is about 2' in the headset, 3' on a 1080p
// screen.
struct JitterTrack {
    const char* name = nullptr;
    const void* id = nullptr; // the game's camera object (the head hook), or none: told apart by projection and place
    float p00 = 0.0f, p11 = 0.0f;
    float world[16] = {};
    float move[3] = {}, turn[3] = {}; // the last frame's (world metres; radians about the camera's own axes)
    long long last_us = 0;
    int run = 0; // frames in a row: from 3 on there is a shake
    unsigned frames = 0, shakes = 0;
    long long gap_lo = 0, gap_hi = 0;
    double moved = 0.0, turned = 0.0, shake_move = 0.0, shake_up = 0.0, shake_turn[3] = {};
    float shake_move_most = 0.0f, shake_turn_most = 0.0f;
};
std::mutex jitter_mutex;
JitterTrack jitter_tracks[24];
long long jitter_since_us = 0;

void JitterReport(long long now) {
    for (JitterTrack& t : jitter_tracks) {
        if (!t.name || t.frames < 5) {
            continue;
        }
        constexpr double am = 180.0 * 60.0 / 3.14159265358979; // arc minutes per radian
        const double n = double(t.frames), s = double(std::max(t.shakes, 1u));
        char shape[64] = "";
        if (t.p11 > 0.0f) {
            std::snprintf(shape, sizeof shape, " (%.0f deg high, P %.2f x %.2f)",
                          2.0 * std::atan(1.0 / t.p11) * 180.0 / 3.14159265358979, t.p00, t.p11);
        }
        std::printf("VR jitter: %s %p%s at %.1f %.1f %.1f m: %u frames %.1f-%.1f ms apart; per frame it moves %.2f mm "
                    "and turns %.2f'; shake %.3f mm (up-down %.3f, most %.2f), pitch %.3f' yaw %.3f' roll %.3f' "
                    "(most %.2f')\n",
                    t.name, t.id, shape, t.world[12], t.world[13], t.world[14], t.frames, t.gap_lo / 1000.0,
                    t.gap_hi / 1000.0, t.moved / n * 1000.0, t.turned / n * am, t.shake_move / s * 1000.0,
                    t.shake_up / s * 1000.0, t.shake_move_most * 1000.0, t.shake_turn[0] / s * am,
                    t.shake_turn[1] / s * am, t.shake_turn[2] / s * am, t.shake_turn_most * am);
        t.frames = t.shakes = 0;
        t.gap_lo = t.gap_hi = 0;
        t.moved = t.turned = t.shake_move = t.shake_up = 0.0;
        t.shake_turn[0] = t.shake_turn[1] = t.shake_turn[2] = 0.0;
        t.shake_move_most = t.shake_turn_most = 0.0f;
    }
    std::fflush(stdout);
    jitter_since_us = now;
}

// A camera's world matrix (rows: its x, y and z axes, then its place) as the game set it up for a frame.
void JitterNote(const char* name, const void* id, const float* world, float p00 = 0.0f, float p11 = 0.0f) {
    if (!settings.jitter_log) {
        return;
    }
    const long long now = NowUs();
    std::scoped_lock lock{jitter_mutex};
    if (!jitter_since_us) {
        jitter_since_us = now;
    }
    JitterTrack* track = nullptr;
    JitterTrack* spare = nullptr;
    for (JitterTrack& t : jitter_tracks) {
        if (!t.name) {
            spare = spare ? spare : &t;
            continue;
        }
        if (t.name != name || t.id != id || std::fabs(t.p00 - p00) > 1e-3f || std::fabs(t.p11 - p11) > 1e-3f) {
            continue;
        }
        const float dx = world[12] - t.world[12], dy = world[13] - t.world[13], dz = world[14] - t.world[14];
        if (id || dx * dx + dy * dy + dz * dz < 0.5f * 0.5f) {
            track = &t;
            break;
        }
    }
    if (!track && !spare) {
        // the oldest one goes (cameras that are gone)
        spare = &jitter_tracks[0];
        for (JitterTrack& t : jitter_tracks) spare = t.last_us < spare->last_us ? &t : spare;
    }
    if (!track) {
        *spare = {};
        spare->name = name, spare->id = id, spare->p00 = p00, spare->p11 = p11;
        std::memcpy(spare->world, world, sizeof spare->world);
        spare->last_us = now, spare->run = 1;
        return;
    }
    JitterTrack& t = *track;
    const long long gap = now - t.last_us;
    if (gap < 1500 && std::memcmp(t.world, world, sizeof t.world) == 0) {
        return; // the same frame's camera again
    }
    if (gap > 250000) {
        t.run = 0; // a pause: it starts again
    }
    float move[3], turn[3];
    for (int k = 0; k < 3; ++k) move[k] = world[12 + k] - t.world[12 + k];
    // The turn since the last frame about the camera's own axes: d[i][j] = new axis i . old axis j.
    float d[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            d[i][j] = world[i * 4] * t.world[j * 4] + world[i * 4 + 1] * t.world[j * 4 + 1] +
                      world[i * 4 + 2] * t.world[j * 4 + 2];
    turn[0] = 0.5f * (d[1][2] - d[2][1]), turn[1] = 0.5f * (d[2][0] - d[0][2]), turn[2] = 0.5f * (d[0][1] - d[1][0]);
    if (t.run >= 1) {
        ++t.frames;
        t.gap_lo = t.gap_lo ? std::min(t.gap_lo, gap) : gap;
        t.gap_hi = std::max(t.gap_hi, gap);
        t.moved += std::sqrt(move[0] * move[0] + move[1] * move[1] + move[2] * move[2]);
        t.turned += std::sqrt(turn[0] * turn[0] + turn[1] * turn[1] + turn[2] * turn[2]);
    }
    if (t.run >= 2) {
        float m[3], r[3];
        for (int k = 0; k < 3; ++k) m[k] = move[k] - t.move[k], r[k] = turn[k] - t.turn[k];
        const float ml = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
        const float up = std::fabs(m[0] * world[4] + m[1] * world[5] + m[2] * world[6]);
        const float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        ++t.shakes;
        t.shake_move += ml, t.shake_up += up;
        for (int k = 0; k < 3; ++k) t.shake_turn[k] += std::fabs(r[k]);
        t.shake_move_most = std::max(t.shake_move_most, ml);
        t.shake_turn_most = std::max(t.shake_turn_most, rl);
    }
    std::memcpy(t.move, move, sizeof move);
    std::memcpy(t.turn, turn, sizeof turn);
    std::memcpy(t.world, world, sizeof t.world);
    t.last_us = now;
    ++t.run;
    if (now - jitter_since_us > 3000000) {
        JitterReport(now);
    }
}

extern "C" __attribute__((sysv_abi)) void dcvr_head_hook(float* camera) {
    if (drawn_camera.load() && drawn_camera.load() != camera && NowUs() - drawn_camera_us.load() < 1000000) {
        return; // another car's camera, not drawn
    }
    std::unique_lock state_lock{camera_state_mutex};
    CameraState& state = StateOf(camera);
    state.last_us = NowUs();
    if (settings.jitter_log) {
        JitterNote("car body", camera, camera + 0x2d0 / 4);
        if (std::memcmp(state.written, camera + 0x270 / 4, sizeof state.written) != 0) {
            JitterNote("game's head", camera, camera + 0x270 / 4); // before the headset's turn goes in
        }
    }
    if (settings.diag) {
        DiagHeadPoint(camera, state);
    }
    XrPosef head;
    float centre_yaw, seat[3];
    XrVector3f centre_position;
    {
        std::scoped_lock lock{head_mutex};
        if (!head_now_valid || !st.have_centre) {
            return;
        }
        head = Steady(head_now);
        centre_yaw = st.centre_yaw;
        centre_position = st.centre_position;
        seat[0] = settings.seat[0], seat[1] = settings.seat[1], seat[2] = settings.seat[2];
    }
    // The head relative to the recentred pose (yaw only: up stays up), in the headset's axes.
    const Quat uncentre = AxisAngle(0, 1, 0, centre_yaw * Pi / 180.0f);
    const Quat q = Mul(uncentre, ToQuat(head.orientation));
    const XrVector3f d = Rotate(uncentre, {head.position.x - centre_position.x, head.position.y - centre_position.y,
                                           head.position.z - centre_position.z});
    // To the car's axes: OpenXR is X right, Y up, Z back; the car X left, Y up, Z forward (a half turn about Y).
    const Quat qe{-q.x, q.y, -q.z, q.w};
    const XrVector3f de{-d.x, d.y, -d.z};
    float r[3][3]; // the head's turn as rows (row vectors: row i is where axis i goes)
    for (int i = 0; i < 3; ++i) {
        const XrVector3f axis = Rotate(qe, {i == 0 ? 1.0f : 0.0f, i == 1 ? 1.0f : 0.0f, i == 2 ? 1.0f : 0.0f});
        r[i][0] = axis.x, r[i][1] = axis.y, r[i][2] = axis.z;
    }
    float* const cam = camera + 0x270 / 4;
    float rest[3][3]; // the seat's frame the head turns in
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) rest[i][k] = cam[i * 4 + k];
    if (settings.rigid) {
        // The car body's frame, at the game's head point averaged over 2 s in the car's own axes: the game's head
        // sways on springs and lags the car's turns, which the player's head does not.
        const float* car = camera + 0x2d0 / 4;
        float offset[3];
        for (int i = 0; i < 3; ++i) {
            offset[i] = 0.0f;
            for (int k = 0; k < 3; ++k) offset[i] += (cam[12 + k] - car[12 + k]) * car[i * 4 + k];
        }
        float* const seat_point = state.seat_point;
        long long& seat_time_us = state.seat_time_us;
        const long long now = NowUs();
        if (!seat_time_us || now - seat_time_us > 1000000) {
            seat_point[0] = offset[0], seat_point[1] = offset[1], seat_point[2] = offset[2];
        } else {
            const float dt = float(now - seat_time_us) / 1e6f;
            for (int i = 0; i < 3; ++i) seat_point[i] += (offset[i] - seat_point[i]) * dt / (2.0f + dt);
        }
        seat_time_us = now;
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 3; ++k) rest[i][k] = car[i * 4 + k];
        for (int k = 0; k < 3; ++k) {
            cam[12 + k] = car[12 + k] + seat_point[0] * car[k] + seat_point[1] * car[4 + k] + seat_point[2] * car[8 + k];
        }
    }
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) cam[i * 4 + k] = r[i][0] * rest[0][k] + r[i][1] * rest[1][k] + r[i][2] * rest[2][k];
    for (int k = 0; k < 3; ++k)
        cam[12 + k] += (seat[0] + de.x) * rest[0][k] + (seat[1] + de.y) * rest[1][k] + (seat[2] + de.z) * rest[2][k];
    // Alternate frames: each call is the next eye, ipd/2 along the head's own x axis (the camera's x row points left:
    // the left eye is on its + side).
    int eye = -1;
    if (settings.afr && reproject_mode.load(std::memory_order_relaxed) != 2) {
        if (state.eye_shifts != eye_shifts.load(std::memory_order_relaxed)) {
            state.eye_shifts = eye_shifts.load(std::memory_order_relaxed);
            state.next_eye ^= 1; // the same eye as the last call: the order moves by one frame
        }
        eye = state.next_eye;
        state.next_eye ^= 1;
        const float side = eye == 0 ? settings.ipd * 0.5f : -settings.ipd * 0.5f;
        for (int k = 0; k < 3; ++k) cam[12 + k] += side * cam[k];
    }
    std::memcpy(state.written, cam, sizeof state.written);
    state_lock.unlock();
    std::scoped_lock lock{head_mutex};
    HookCall& call = head_history[head_next++ % 64];
    call = {NowUs(), head, {cam[12], cam[13], cam[14]}, eye, camera};
    for (int k = 0; k < 3; ++k) call.forward[k] = cam[8 + k];
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) call.axes[i * 3 + k] = cam[i * 4 + k];
    drawing_eye = eye;
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) call.car[i * 3 + k] = rest[i][k];
    const float* const body = camera + 0x2d0 / 4;
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) call.seat[i] += (cam[12 + k] - body[12 + k]) * rest[i][k];
    hook_time_us = call.time_us;
}

// The head pose of the call made `time_us` ago or before (frames whose camera was not found).
bool HeadAt(long long time_us, XrPosef& out) {
    std::scoped_lock lock{head_mutex};
    long long best = -1;
    for (const HookCall& c : head_history) {
        if (c.time_us && c.time_us <= time_us && c.time_us > best) {
            best = c.time_us;
            out = c.head;
        }
    }
    return best >= 0;
}

// ---- the scene's projection -------------------------------------------------------------------------------------------
// The game's aspect (the float at +0x729978, eboot 0xb29978) shapes the scene's projection and the HUD's canvas alike:
// an aspect of the eye's shape cuts the HUD's and the menus' edges off. The "full HUD" sizes keep it at 16:9 and draw in
// the eye's shape; the driver's head camera's projection is narrowed to the render's shape here, as the scene takes the
// camera (Scene::SetCamera at +0x5e7a20: rdi the scene, rsi {world 4x4, projection 4x4, ...}; the place was found by
// the dcport-vr fork). Every other view keeps the 16:9 projection: squeezed into the picture as the HUD is, it is shown
// at 16:9 again on the still screen.
float GameAspect() {
    if (!runtime_image_ready) {
        return 0.0f; // the headset starts first: while the loader works the whole image has no access
    }
    const float a = *reinterpret_cast<const float*>(runtime_image_base + 0x729978);
    return a > 0.5f && a < 4.0f ? a : 0.0f;
}

float RenderAspect() { // the scene's size (eboot 0x16d0544 / 0x16d0554), width / height
    if (!runtime_image_ready) {
        return 0.0f;
    }
    const uint32_t w = *reinterpret_cast<const uint32_t*>(runtime_image_base + 0x12d0544);
    const uint32_t h = *reinterpret_cast<const uint32_t*>(runtime_image_base + 0x12d0554);
    return w >= 64 && h >= 64 && w <= 16384 && h <= 16384 ? float(w) / float(h) : 0.0f;
}

// diag = 1: every 2 s while the driver's head camera's field of view is seen, how steady its projection and the layer
// stating it are: the scene hook (16:9 perspective views it saw, narrowed, left), the projections the frames were drawn
// with (anti-aliasing constants: narrowed to the render's shape or the game's 16:9), and the layer's angles.
struct ProjectionDiag {
    std::mutex mutex;
    long long since_us = 0;
    int hook_views = 0, hook_narrowed = 0, hook_other_fov = 0, hook_stale = 0;
    int notes = 0, notes_narrowed = 0, notes_wide = 0;
    float x_min = 0, x_max = 0, y_min = 0, y_max = 0;
    int layers = 0, layers_tagged = 0, layers_afr = 0;
    float tan_x_min = 0, tan_x_max = 0, tan_y_min = 0, tan_y_max = 0;
} pdiag;

void Range(float v, float& lo, float& hi, bool first) {
    lo = first || v < lo ? v : lo;
    hi = first || v > hi ? v : hi;
}

// The camera handed on is a copy (the game's own is rebuilt every frame); a ring, as more than one thread may set one.
struct alignas(16) CameraCopy {
    uint8_t bytes[0x1000]; // the description runs on past the matrices: copied whole
};
CameraCopy camera_copies[64];
std::atomic<uint32_t> camera_copy_next{0};

// The runtime's eyes (xrLocateViews, runtime_fov): each eye of the driver's head camera is drawn with its own field
// of view, and the layer states it.
std::mutex runtime_eye_mutex;
XrFovf runtime_eye_fov[2]{};   // drawn with: SymmetricFov of the runtime's
XrFovf runtime_eye_exact[2]{}; // the runtime's own (with the edge margin)
XrFovf runtime_eye_raw[2]{};   // the runtime's own, as it gives them
std::atomic<bool> runtime_eye_known{false};
std::atomic<float> game_vfov{90.0f};         // the head camera's vertical angle the game is asked for (the FOV float)
std::atomic<long long> eye_fov_us{0};        // the scene hook last drew the head camera with the runtime's eyes
std::atomic<float> eye_x{0}, eye_y{0}, eye_z22{0}, eye_z32{0}; // that projection's terms

// An eye's field of view with the edge margin (edge_margin, edge_margin_v) on each side.
XrFovf WidenFov(XrFovf f) {
    const float m = settings.edge_margin * Pi / 180.0f, mv = settings.edge_margin_v * Pi / 180.0f;
    f.angleLeft = std::max(f.angleLeft - m, -1.5f), f.angleRight = std::min(f.angleRight + m, 1.5f);
    f.angleUp = std::min(f.angleUp + mv, 1.5f), f.angleDown = std::max(f.angleDown - mv, -1.5f);
    return f;
}

// An eye's field of view made symmetric, each side as wide as its wider one: the game's shaders take the projection's
// centre for the picture's (an off-centre one lost the power lines in the left eye, and things rebuilt from depth were
// a little off). The layer gives the runtime just its own part of the picture (EyeCrop).
XrFovf SymmetricFov(const XrFovf& f) {
    const float x = std::max(-f.angleLeft, f.angleRight), y = std::max(f.angleUp, -f.angleDown);
    return {-x, x, y, -y};
}

// The part of a picture of `eye` (drawn with SymmetricFov) that is the runtime's own field of view for it, in pixels of
// a `width` x `height` picture (x, y, width, height), and that part's exact angles. Meta's runtime shows a picture at
// its own angles whatever the layer states (the symmetric picture squinted there), so the layer gives it just these.
XrFovf UnionFov(const XrFovf& a, const XrFovf& b);

// `eye`: the eye the picture was drawn for, or -1 for one drawn from the middle (UnionFov) shown to `shown`.
bool EyeCrop(int eye, int shown, uint32_t width, uint32_t height, int32_t rect[4], XrFovf& out) {
    if (shown < 0 || !settings.runtime_fov || !runtime_eye_known.load()) {
        return false;
    }
    XrFovf drawn, exact;
    {
        std::scoped_lock lock{runtime_eye_mutex};
        drawn = eye < 0 ? UnionFov(runtime_eye_fov[0], runtime_eye_fov[1]) : runtime_eye_fov[eye & 1];
        exact = runtime_eye_exact[shown & 1];
    }
    const float tx = std::tan(drawn.angleRight), ty = std::tan(drawn.angleUp);
    if (tx <= 0.0f || ty <= 0.0f) {
        return false;
    }
    // tangents across the picture: x from -tx (left edge) to tx, y from ty (top row) to -ty
    const auto column = [&](float t) { return int32_t(std::lround((t + tx) / (2.0f * tx) * float(width))); };
    const auto row = [&](float t) { return int32_t(std::lround((ty - t) / (2.0f * ty) * float(height))); };
    const int32_t x0 = std::clamp(column(std::tan(exact.angleLeft)), 0, int32_t(width) - 1);
    const int32_t x1 = std::clamp(column(std::tan(exact.angleRight)), x0 + 1, int32_t(width));
    const int32_t y0 = std::clamp(row(std::tan(exact.angleUp)), 0, int32_t(height) - 1);
    const int32_t y1 = std::clamp(row(std::tan(exact.angleDown)), y0 + 1, int32_t(height));
    rect[0] = x0, rect[1] = y0, rect[2] = x1 - x0, rect[3] = y1 - y0;
    // the angles of the whole pixels kept
    out.angleLeft = std::atan(-tx + 2.0f * tx * float(x0) / float(width));
    out.angleRight = std::atan(-tx + 2.0f * tx * float(x1) / float(width));
    out.angleUp = std::atan(ty - 2.0f * ty * float(y0) / float(height));
    out.angleDown = std::atan(ty - 2.0f * ty * float(y1) / float(height));
    return true;
}

// Both eyes' fields of view together (the middle camera of reproject = 2).
XrFovf UnionFov(const XrFovf& a, const XrFovf& b) {
    const float l = std::max(-a.angleLeft, -b.angleLeft), r = std::max(a.angleRight, b.angleRight);
    const float x = std::max(l, r);
    const float u = std::max(a.angleUp, b.angleUp), d = std::max(-a.angleDown, -b.angleDown);
    return {-x, x, u, -d};
}

// The field of view a picture of `eye` (-1: the middle) was drawn with, if it was drawn with the runtime's.
bool EyeFov(int eye, XrFovf& out) {
    if (!settings.runtime_fov || !runtime_eye_known.load()) {
        return false;
    }
    std::scoped_lock lock{runtime_eye_mutex};
    out = eye < 0 ? UnionFov(runtime_eye_fov[0], runtime_eye_fov[1]) : runtime_eye_fov[eye & 1];
    return true;
}

// The bonnet, bumper, dash and chase cameras follow the head too: the scene camera hook puts the head's pose on the
// camera's world matrix as the scene takes it, and the headset's field of view on its projection, so every pass follows
// (the way was found by the dcport-vr fork). The driver's head camera keeps its own hook.
std::atomic<long long> vehicle_view_us{0};
bool VehicleView() {
    return NowUs() - vehicle_view_us.load() <= 300000;
}

// Alternate frames: these cameras take turns as the head hook's do, a frame each. The scene can take the same camera
// twice in a frame: it is the same eye then (a car standing still keeps its matrix between frames, hence the time too).
struct VehicleEye {
    float world[16]{};
    long long time_us = 0;
    int eye = 1;
    int eye_shifts = 0; // the eye_shifts taken
} vehicle_eye;

// The head relative to the recentred pose (yaw only: up stays up), in the headset's axes (X right, Y up, Z back, as the
// scene camera's rows): r holds its turn as rows (row i is where axis i goes), d its move. False before it is known.
bool HeadTurn(bool steady, float (&r)[3][3], XrVector3f& d, XrPosef& head) {
    float centre_yaw;
    XrVector3f centre;
    {
        std::scoped_lock lock{head_mutex};
        if (!head_now_valid || !st.have_centre) {
            return false;
        }
        head = steady ? Steady(head_now) : head_now;
        centre_yaw = st.centre_yaw;
        centre = st.centre_position;
    }
    const Quat uncentre = AxisAngle(0, 1, 0, centre_yaw * Pi / 180.0f);
    const Quat q = Mul(uncentre, ToQuat(head.orientation));
    d = Rotate(uncentre, {head.position.x - centre.x, head.position.y - centre.y, head.position.z - centre.z});
    for (int i = 0; i < 3; ++i) {
        const XrVector3f axis = Rotate(q, {i == 0 ? 1.0f : 0.0f, i == 1 ? 1.0f : 0.0f, i == 2 ? 1.0f : 0.0f});
        r[i][0] = axis.x, r[i][1] = axis.y, r[i][2] = axis.z;
    }
    return true;
}

// Camera::Set (+0x72d9e0: rdi the camera, rsi the world, rdx a block: the projection, then at +0x60 six view-space
// planes, outward normals: near, left, right, bottom, top, far). The game culls with these planes, which face forward
// whatever the scene hook does later: for a vehicle camera they become the headset's field of view turned with the head
// (a copy: the game's block is rebuilt every frame). Otherwise what is behind the car would be missing.
alignas(16) float cull_block[0x110 / 4];

void HeadPlane(const float (&r)[3][3], float nx, float ny, float nz, float d, float* out) {
    const float inv = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz);
    nx *= inv, ny *= inv, nz *= inv;
    for (int k = 0; k < 3; ++k) {
        out[k] = nx * r[0][k] + ny * r[1][k] + nz * r[2][k];
    }
    out[3] = d * inv;
}

extern "C" __attribute__((ms_abi)) uint64_t dcvr_camera_cull_hook(uint64_t block) {
    const float* const in = reinterpret_cast<const float*>(block);
    const float aspect = GameAspect();
    if (!VehicleView() || !aspect || in[11] != -1.0f || in[0] <= 0.3f || in[0] >= 2.0f) {
        return block; // the player's view only (the mirrors are narrower: their P00 is above 2)
    }
    const float ratio = in[5] / in[0] / aspect;
    float r[3][3];
    XrVector3f d;
    XrPosef head;
    XrFovf fov{};
    if (ratio < 0.96f || ratio > 1.045f || !EyeFov(-1, fov) || !HeadTurn(false, r, d, head)) {
        return block;
    }
    std::memcpy(cull_block, in, sizeof cull_block);
    constexpr float margin = 0.13f; // the eyes' offsets and the head turning until the frame is shown
    const float left = std::tan(fov.angleLeft) - margin, right = std::tan(fov.angleRight) + margin;
    const float up = std::tan(fov.angleUp) + margin, down = std::tan(fov.angleDown) - margin;
    float* const planes = cull_block + 0x60 / 4;
    const float near_d = planes[3], far_d = planes[23];
    HeadPlane(r, 0.0f, 0.0f, 1.0f, near_d, planes + 0);
    HeadPlane(r, -1.0f, 0.0f, -left, 0.0f, planes + 4);
    HeadPlane(r, 1.0f, 0.0f, right, 0.0f, planes + 8);
    HeadPlane(r, 0.0f, -1.0f, -down, 0.0f, planes + 12);
    HeadPlane(r, 0.0f, 1.0f, up, 0.0f, planes + 16);
    HeadPlane(r, 0.0f, 0.0f, -1.0f, far_d, planes + 20);
    return reinterpret_cast<uint64_t>(cull_block);
}

// The game can rotate the cockpit camera again between the head hook and Camera::Set.
// Reuse the closest recent head sample at this position, preferring the newest on ties.
// Called under head_mutex. Keep the original view if there is no reliable match.
static bool RestoreCockpitOrientation(float* world, const HookCall (&history)[64], long long now) {
    const HookCall* best = nullptr;
    float closest = 0.002f * 0.002f;
    for (const auto& c : history) {
        if (!c.camera || !c.time_us || c.time_us > now || now - c.time_us > 150000)
            continue;
        float dist = 0;
        for (int k = 0; k < 3; ++k) {
            const float d = world[12 + k] - c.position[k];
            dist += d * d;
        }
        if (dist < closest || (best && dist == closest && c.time_us > best->time_us)) {
            best = &c;
            closest = dist;
        }
    }
    if (!best) return false;
    if (closest > 0.0005f * 0.0005f || now - best->time_us > 80000) return false;
    // Head hook: left/up/forward. Scene: right/up/back. Preserve translation and projection.
    for (int i = 0; i < 3; ++i) {
        float norm = 0;
        for (int k = 0; k < 3; ++k) {
            const float v = best->axes[3 * i + k];
            norm += v * v;
        }
        if (!(norm > 0.99f && norm < 1.01f)) return false;
    }
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k)
            world[4 * i + k] = (i == 1 ? 1.0f : -1.0f) * best->axes[3 * i + k];
    return true;
}

// Camera::Set copies the 4 rows before building both the scene view and its visibility planes.
extern "C" __attribute__((ms_abi)) uint64_t CockpitView(uint64_t world, uint64_t* saved_block) {
    const auto* p = reinterpret_cast<const float*>(*saved_block);
    if (settings.cockpit_pose && settings.rigid && Vulkan::Vr::Multiview::Enabled() &&
        p[11] == -1.0f && p[0] > 0.3f && p[0] < 2.0f && p[5] > 0.0f) {
        const float aspect = GameAspect();
        const float ratio = aspect > 0 ? p[5] / p[0] / aspect : 0;
        const float vfov = 2.0f * std::atan(1.0f / p[5]) * 180.0f / Pi;
        const float asked = game_vfov.load();
        const auto* input = reinterpret_cast<const float*>(world);
        if (ratio >= 0.96f && ratio <= 1.045f && vfov > asked - 3 && vfov < asked + 60 &&
            !runtime_vehicle_camera_at(input + 12)) {
            alignas(16) static thread_local float view[16];
            std::memcpy(view, input, sizeof view);
            bool matched;
            {
                std::scoped_lock lock{head_mutex};
                matched = RestoreCockpitOrientation(view, head_history, NowUs());
            }
            if (matched) {
                if (settings.jitter_log) {
                    JitterNote("before visibility", nullptr, input, p[0], p[5]);
                    JitterNote("after correction", nullptr, view, p[0], p[5]);
                }
                return reinterpret_cast<uint64_t>(view);
            }
        }
    }
    *saved_block = dcvr_camera_cull_hook(*saved_block);
    return world;
}

extern "C" __attribute__((ms_abi)) uint64_t dcvr_scene_camera_hook(uint64_t camera, uint64_t*) {
    const float* proj = reinterpret_cast<const float*>(camera) + 16;
    if (settings.jitter_log && proj[11] == -1.0f && proj[0] > 0.0f && proj[5] > 0.0f) {
        JitterNote("scene camera", nullptr, reinterpret_cast<const float*>(camera), proj[0], proj[5]);
    }
    const float aspect = GameAspect(), render = RenderAspect();
    const bool own_fov = settings.runtime_fov && runtime_eye_known.load();
    if (!aspect || !render || (!own_fov && std::fabs(render / aspect - 1.0f) < 0.01f)) {
        return camera; // the render has the game's shape
    }
    if (proj[11] != -1.0f || proj[0] <= 0.0f || proj[5] <= 0.0f) {
        return camera; // not a perspective view
    }
    const float ratio = proj[5] / proj[0] / aspect;
    const float vfov = 2.0f * std::atan(1.0f / proj[5]) * 180.0f / Pi;
    // A wider angle than asked for, while the head hook runs, is still the driver's head camera: the buggy's boost
    // widens it (tens of degrees); the eyes' own angles replace it below. A narrower one is another camera.
    const float asked = game_vfov.load();
    const bool other_fov = vfov <= asked - 3.0f || vfov >= asked + 60.0f;
    const bool stale = NowUs() - hook_time_us.load() > 300000;
    if (settings.diag && ratio >= 0.96f && ratio <= 1.045f) {
        std::scoped_lock lock{pdiag.mutex};
        ++pdiag.hook_views;
        pdiag.hook_narrowed += !other_fov && !stale;
        pdiag.hook_other_fov += other_fov;
        pdiag.hook_stale += !other_fov && stale;
    }
    const bool main_shape = ratio >= 0.96f && ratio <= 1.045f;
    const bool vehicle = main_shape && runtime_vehicle_camera_at(reinterpret_cast<const float*>(camera) + 12);
    if (!main_shape || ((other_fov || stale) && !vehicle)) {
        return camera; // not the driver's head camera (a mirror, a reflection's face, a menu's camera)
    }
    CameraCopy& copy = camera_copies[camera_copy_next.fetch_add(1) % 64];
    std::memcpy(copy.bytes, reinterpret_cast<const void*>(camera), sizeof copy.bytes);
    float* const p = reinterpret_cast<float*>(copy.bytes) + 16;
    // The eye this camera was set up for: the head hook's call at its position (the game may set up the next frame's
    // camera before this one is drawn), else the last one.
    int eye = drawing_eye.load();
    bool head_call = false;
    {
        const float* world = reinterpret_cast<const float*>(camera);
        std::scoped_lock lock{head_mutex};
        for (const HookCall& c : head_history) {
            const float dx = world[12] - c.position[0], dy = world[13] - c.position[1], dz = world[14] - c.position[2];
            if (c.time_us && c.camera && dx * dx + dy * dy + dz * dz < 0.002f * 0.002f) {
                eye = c.eye;
                head_call = true;
                break;
            }
        }
    }
    if (vehicle && !head_call) {
        float r[3][3];
        XrVector3f d;
        XrPosef head;
        if (!HeadTurn(true, r, d, head)) {
            return camera;
        }
        const float* const from = reinterpret_cast<const float*>(camera);
        float* const w = reinterpret_cast<float*>(copy.bytes);
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 3; ++k) w[i * 4 + k] = r[i][0] * from[k] + r[i][1] * from[4 + k] + r[i][2] * from[8 + k];
        for (int k = 0; k < 3; ++k) w[12 + k] = from[12 + k] + d.x * from[k] + d.y * from[4 + k] + d.z * from[8 + k];
        // As the head hook notes its calls: the frame then finds its camera and head (these rows point right and back,
        // the hook's left and forward).
        std::scoped_lock lock{head_mutex};
        eye = -1;
        if (settings.afr && reproject_mode.load(std::memory_order_relaxed) != 2) {
            const long long now = NowUs();
            if (now - vehicle_eye.time_us >= 3000 || std::memcmp(vehicle_eye.world, from, sizeof vehicle_eye.world) != 0) {
                vehicle_eye.eye ^= 1;
                if (vehicle_eye.eye_shifts != eye_shifts.load(std::memory_order_relaxed)) {
                    vehicle_eye.eye_shifts = eye_shifts.load(std::memory_order_relaxed);
                    vehicle_eye.eye ^= 1; // the same eye as the last call: the order moves by one frame
                }
            }
            std::memcpy(vehicle_eye.world, from, sizeof vehicle_eye.world);
            vehicle_eye.time_us = now;
            eye = vehicle_eye.eye;
            // ipd/2 along the head's own x axis (this row points right: the left eye is on its - side)
            const float side = eye == 0 ? -settings.ipd * 0.5f : settings.ipd * 0.5f;
            for (int k = 0; k < 3; ++k) w[12 + k] += side * w[k];
        }
        drawing_eye = eye;
        HookCall& call = head_history[head_next++ % 64];
        call = {NowUs(), head, {w[12], w[13], w[14]}, eye, nullptr};
        for (int k = 0; k < 3; ++k) {
            call.forward[k] = -w[8 + k];
            call.axes[k] = -w[k], call.axes[3 + k] = w[4 + k], call.axes[6 + k] = -w[8 + k];
            call.car[k] = -from[k], call.car[3 + k] = from[4 + k], call.car[6 + k] = -from[8 + k];
        }
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 3; ++k) call.seat[i] += (w[12 + k] - from[12 + k]) * call.car[i * 3 + k];
        vehicle_view_us = call.time_us;
    }
    XrFovf fov{};
    if (own_fov && EyeFov(eye, fov)) {
        // the eye's own frustum (row vectors: P[2][0], P[2][1] its offsets, the game's jitter kept on top)
        const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
        const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
        p[0] = 2.0f / (r - l);
        p[5] = 2.0f / (u - d);
        p[8] += (r + l) / (r - l);
        p[9] += (u + d) / (u - d);
        eye_x = p[0], eye_y = p[5], eye_z22 = p[10], eye_z32 = p[14];
        eye_fov_us = NowUs();
    } else {
        p[0] = p[5] / render;
    }
    if (Vulkan::Vr::Multiview::Enabled()) {
        // multiview: each eye half the eye distance aside, as a clip x shift (left +, right -; emit_spirv_vr.h)
        Vulkan::Vr::Multiview::SetShift(mv_shift_on ? p[0] * settings.ipd * 0.5f : 0.0f);
    }
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("VR: the driver's head camera drawn %s (the render's shape %.3f, the game's aspect %.3f)\n",
                    own_fov ? "with each eye's own field of view from the runtime" : "in the render's shape", render,
                    aspect);
    }
    return reinterpret_cast<uint64_t>(copy.bytes);
}

// A hook at a function's entry: bytes `expected` there are replaced by a jump to a trampoline that keeps the registers
// the handler (Windows ABI) may change (rax too, though the jump in uses it), calls handler(rsi, &saved_rdx)
// and puts its result in rsi, then runs the replaced instructions
// (position independent) and goes back.
bool HookEntry(size_t offset, const uint8_t* expected, size_t size,
               uint64_t(__attribute__((ms_abi)) * handler)(uint64_t, uint64_t*)) {
#ifdef _WIN32
    uint8_t* site = reinterpret_cast<uint8_t*>(runtime_image_base + offset);
    if (size < 13 || std::memcmp(site, expected, size) != 0) {
        return false;
    }
    uint8_t* t = static_cast<uint8_t*>(VirtualAlloc(nullptr, 256, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) {
        return false;
    }
    size_t n = 0;
    const auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) t[n++] = b;
    };
    put({0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53}); // push rax rcx rdx r8 r9 r10 r11
    put({0x48, 0x81, 0xec, 0x80, 0x00, 0x00, 0x00});                         // sub rsp, 0x80 (16-aligned for the call)
    for (int i = 0; i < 6; ++i) {
        put({0xf3, 0x0f, 0x7f, uint8_t(0x44 + 8 * i), 0x24, uint8_t(0x20 + 16 * i)}); // movdqu [rsp+0x20+16i], xmm<i>
    }
    put({0x48, 0x89, 0xf1}); // mov rcx, rsi
    put({0x48, 0x8d, 0x94, 0x24, 0xa0, 0x00, 0x00, 0x00}); // lea rdx, [rsp+0xa0] (saved rdx)
    put({0x48, 0xb8}); // mov rax, imm64
    const uint64_t hook = reinterpret_cast<uint64_t>(handler);
    std::memcpy(t + n, &hook, 8), n += 8;
    put({0xff, 0xd0}); // call rax
    put({0x48, 0x89, 0xc6}); // mov rsi, rax
    for (int i = 0; i < 6; ++i) {
        put({0xf3, 0x0f, 0x6f, uint8_t(0x44 + 8 * i), 0x24, uint8_t(0x20 + 16 * i)}); // movdqu xmm<i>, [rsp+0x20+16i]
    }
    put({0x48, 0x81, 0xc4, 0x80, 0x00, 0x00, 0x00});                         // add rsp, 0x80
    put({0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58, 0x5a, 0x59, 0x58}); // pop r11 r10 r9 r8 rdx rcx rax
    std::memcpy(t + n, expected, size), n += size;
    put({0xff, 0x25, 0, 0, 0, 0}); // jmp [rip]
    const uint64_t back = reinterpret_cast<uint64_t>(site + size);
    std::memcpy(t + n, &back, 8), n += 8;
    FlushInstructionCache(GetCurrentProcess(), t, n);
    // The jump in: mov rax, imm64; jmp rax (12 bytes: rax is free at a function's entry), a nop.
    uint8_t jump[13] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0, 0x90};
    const uint64_t to = reinterpret_cast<uint64_t>(t);
    std::memcpy(jump + 2, &to, 8);
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof jump, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    std::memcpy(site, jump, sizeof jump);
    VirtualProtect(site, sizeof jump, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof jump);
    return true;
#else
    return false;
#endif
}

void InstallSceneCameraHook() {
    static const uint8_t expected[13] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,  // push rbp; mov rbp, rsp;
                                         0x41, 0x55, 0x41, 0x54, 0x53};                    // push r15, r14, r13, r12, rbx
    static bool installed = false;
    if (installed) {
        return;
    }
    if (!HookEntry(0x5e7a20, expected, sizeof expected, &dcvr_scene_camera_hook)) {
        std::printf("VR: the scene camera hook does not fit this game version: the full HUD sizes are not drawn right\n");
        return;
    }
    installed = true;
    std::printf("VR: scene camera hook in\n");
    static const uint8_t cull[13] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, // push rbp; mov rbp, rsp; r15, r14
                                     0x53, 0x50, 0x49, 0x89, 0xd6};                   // push rbx, rax; mov r14, rdx
    std::printf("VR: culling hook %s\n",
                HookEntry(0x72d9e0, cull, sizeof cull, &CockpitView) ? "in" : "does not fit this game version");
}

void InstallHeadHook() {
#ifdef _WIN32
    static const uint8_t expected[14] = {0xc4, 0xc1, 0x79, 0x6f, 0x87, 0x10, 0x03, 0x00, 0x00,  // vmovdqa xmm0,[r15+0x310]
                                         0xc5, 0xf9, 0x70, 0xc8, 0x00};                       // vpshufd xmm1,xmm0,0
    uint8_t* site = reinterpret_cast<uint8_t*>(runtime_image_base + 0xb92420);
    if (hook_installed || !runtime_image_base || std::memcmp(site, expected, sizeof expected) != 0) {
        if (!hook_installed) {
            std::printf("VR: the head camera hook does not fit this game version: no head tracking\n");
        }
        return;
    }
    // The trampoline: dcvr_head_hook(r15), the two instructions the jump replaces, back after them.
    uint8_t* t = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) {
        return;
    }
    size_t n = 0;
    const uint8_t mov_rdi_r15[] = {0x4c, 0x89, 0xff};
    std::memcpy(t + n, mov_rdi_r15, 3), n += 3;
    t[n++] = 0x48, t[n++] = 0xb8; // mov rax, imm64
    const uint64_t hook = reinterpret_cast<uint64_t>(&dcvr_head_hook);
    std::memcpy(t + n, &hook, 8), n += 8;
    t[n++] = 0xff, t[n++] = 0xd0; // call rax
    std::memcpy(t + n, expected, sizeof expected), n += sizeof expected;
    t[n++] = 0xff, t[n++] = 0x25, t[n++] = 0, t[n++] = 0, t[n++] = 0, t[n++] = 0; // jmp [rip]
    const uint64_t back = reinterpret_cast<uint64_t>(site + sizeof expected);
    std::memcpy(t + n, &back, 8), n += 8;
    FlushInstructionCache(GetCurrentProcess(), t, n);
    // At the site: jmp [rip] to the trampoline (14 bytes).
    uint8_t jump[14] = {0xff, 0x25, 0, 0, 0, 0};
    const uint64_t to = reinterpret_cast<uint64_t>(t);
    std::memcpy(jump + 6, &to, 8);
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof jump, PAGE_EXECUTE_READWRITE, &old)) {
        return;
    }
    std::memcpy(site, jump, sizeof jump);
    VirtualProtect(site, sizeof jump, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof jump);
    hook_installed = true;
    std::printf("VR: head camera hook in\n");
    InstallSceneCameraHook();
#endif
}

// ---- the field of view ------------------------------------------------------------------------------------------------
// The game builds every camera's projection from half its angle: the angle times the float at +0x12efac4 (0.5; the
// launcher's field of view slider and F5/F6 change it, see camera_fov_apply in src/runtime_pad.c). The driver's head
// camera's angle is 60.18 degrees (FOCAL_LENGTH 14.01 mm, HALF_SENSOR_HEIGHT 8.12 mm in its settings): while VR is
// on, the float makes it cockpit_vfov (the other cameras widen alike; they are on the still screen).
constexpr float kCockpitVfov = 60.18f;
void SetFieldOfView() {
#ifdef _WIN32
    if (!hook_installed || !runtime_image_ready) {
        return; // another game version, its address is not known to be this; or the loader is not done
    }
    float* const k = reinterpret_cast<float*>(runtime_image_base + 0x12efac4);
    // With the runtime's eyes the game's own angle covers both (its culling), a little more; the projection is set
    // per eye in the scene hook.
    float vfov = settings.cockpit_vfov;
    XrFovf both{};
    if (EyeFov(-1, both)) {
        vfov = 2.0f * std::max(both.angleUp, -both.angleDown) * 180.0f / Pi + 4.0f;
    }
    game_vfov = vfov;
    const float wanted = 0.5f * vfov / kCockpitVfov;
    if (std::fabs(*k - wanted) < 1e-6f) {
        return;
    }
    DWORD old = 0;
    if (VirtualProtect(k, 4, PAGE_READWRITE, &old)) {
        *k = wanted;
        VirtualProtect(k, 4, old, &old);
    }
#endif
}

// ---- the driver's head camera or a still screen ---------------------------------------------------------------------
// The projections the game draws with come from its anti-aliasing constants; the reflection cube map's faces (exactly
// square 90 x 90 degrees) come in between, so the cockpit's is kept apart: the driver's head camera is in use while
// its field of view was seen in the last 2 s and the hook ran in the last 300 ms.
std::atomic<float> cockpit_x{0.0f}, cockpit_y{0.0f};
std::atomic<float> cockpit_z22{0.0f}, cockpit_z32{0.0f}; // depth = near / distance - z22, near = z32 (reversed)
std::atomic<long long> cockpit_time_us{0};
bool Cockpit() {
    const long long now = NowUs();
    return hook_installed && (now - cockpit_time_us.load() <= 2000000 || now - eye_fov_us.load() <= 2000000) &&
           now - hook_time_us.load() <= 300000;
}

// ---- pictures ---------------------------------------------------------------------------------------------------------
struct GpuImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;        // RGBA8 storage
    VkImageView sample_view = VK_NULL_HANDLE; // sampled, in sample_format
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM, sample_format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
};
struct Gpu {
    bool ready = false;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDescriptorSetLayout copy_set = VK_NULL_HANDLE;
    VkPipelineLayout copy_layout = VK_NULL_HANDLE;
    VkPipeline copy_pipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout hud_set = VK_NULL_HANDLE;
    VkPipelineLayout hud_layout = VK_NULL_HANDLE;
    VkPipeline hud_pipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout window_set = VK_NULL_HANDLE;
    VkPipelineLayout window_layout = VK_NULL_HANDLE;
    VkPipeline window_pipeline = VK_NULL_HANDLE;
    GpuImage window;           // the window's picture (settings.window), SHADER_READ_ONLY_OPTIMAL once made
    bool window_valid = false;
    VkDescriptorSetLayout reproject_set = VK_NULL_HANDLE;
    VkPipelineLayout reproject_layout = VK_NULL_HANDLE;
    VkPipeline reproject_pipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout resample_set = VK_NULL_HANDLE;
    VkPipelineLayout resample_layout = VK_NULL_HANDLE;
    VkPipeline resample_pipeline = VK_NULL_HANDLE;
    // SMAA (SmaaPicture): its three passes, a linear sampler, its two tables (SHADER_READ_ONLY_OPTIMAL once
    // uploaded from `smaa_staging`), the edges and weights (shared by the eyes, drawn one after the other) and each
    // eye's result
    VkDescriptorSetLayout smaa_set = VK_NULL_HANDLE;
    VkPipelineLayout smaa_layout = VK_NULL_HANDLE;
    VkPipeline smaa_pipeline[3]{};
    VkSampler smaa_sampler = VK_NULL_HANDLE;
    GpuImage smaa_area, smaa_search;
    bool smaa_tables = false;
    VkBuffer smaa_staging = VK_NULL_HANDLE;
    VkDeviceMemory smaa_staging_memory = VK_NULL_HANDLE;
    GpuImage smaa_edges, smaa_weights, smaa_out[2];
    // the game's glow scaled in place (ScaleGlow)
    VkDescriptorSetLayout glow_set = VK_NULL_HANDLE;
    VkPipelineLayout glow_layout = VK_NULL_HANDLE;
    VkPipeline glow_pipeline = VK_NULL_HANDLE;
    std::mutex mutex;             // the pictures: made on the renderer's thread, read on the present thread
    std::vector<GpuImage> retired; // replaced by a resize (rare), kept: the GPU may still read them
    // The display buffer of each presenter frame, keyed by the frame's image, with the frame's camera.
    struct FramePicture {
        VkImage frame = VK_NULL_HANDLE;
        GpuImage picture; // RGBA8 holding sRGB values, TRANSFER_SRC_OPTIMAL (the scene alone when `split`)
        GpuImage hud;     // split: the HUD (premultiplied), TRANSFER_SRC_OPTIMAL
        GpuImage whole;   // split: scene and HUD, SHADER_READ_ONLY_OPTIMAL (the window samples it)
        bool split = false;
        GpuImage other;   // reprojected: the other eye from this frame, TRANSFER_SRC_OPTIMAL (mode 2: the left)
        GpuImage right;   // mode 2: the right eye
        bool reprojected = false;
        bool both = false; // mode 2: both eyes made (other, right)
        bool resampled = false; // multiview: other and right at the runtime's angles (`fov`) and pixels per degree;
                                // AFR: other is this frame's eye (`fov[eye]`) so
        XrFovf fov[2]{};
        uint32_t width = 0, height = 0;
        bool valid = false;
        unsigned last_use = 0;
        bool tagged = false; // its camera was found: drawn for `eye` with `head`
        int eye = -1;
        XrPosef head{};
        float car[9]{};
    } pictures[4];
    unsigned picture_uses = 0;
    // The display buffer before the HUD (TakeScene): a ring, as the GPU may still read the last one; `scene_ready`
    // names the one taken since the last presenter frame.
    GpuImage scenes[3];
    GpuImage scenes_right[3]; // multiview: the right eye's scene (layer 1 of the display buffer)
    bool right_ok[3]{};
    GpuImage depths[3];   // their frames' scene depth (sample_view: the depth aspect), SHADER_READ_ONLY_OPTIMAL
    bool depth_ok[3]{};
    GpuImage hits;        // the reprojection's nearest-pixel record (R32_UINT)
    unsigned scene_next = 0;
    int scene_ready = -1;
    // Alternate frames: each eye's last picture and the head it was drawn for.
    GpuImage eye_picture[2];
    XrPosef eye_head[2]{};
    float eye_car[2][9]{};
    bool eye_valid[2]{};
    // and whether it was resampled to the runtime's angles and pixels (resample): then `eye_fov`, shown whole
    bool eye_resampled[2]{};
    XrFovf eye_fov[2]{};
} gpu;

struct ReprojectPush {
    float size[2];
    float k;   // pixels per unit of depth + z22
    float z22;
    int32_t pass_index;
    int32_t have_last;
};

struct CopyPush {
    float size[2];
    float encode;
    float power = 1.0f, contrast = 1.0f, brightness = 0.0f; // the picture (PicturePush)
};

// The launcher's picture (gamma, contrast, brightness), as the presenter gives post_process.frag for the window: the
// headset's copies get it too (the window's picture is made from the display buffer before that pass).
CopyPush PicturePush(float width, float height, bool encode) {
    const auto& picture = DcSettings::Get();
    return {{width, height}, encode ? 1.0f : 0.0f, float(picture.picture_gamma.load()) / 220.0f,
            float(picture.picture_contrast.load()) / 100.0f, float(picture.picture_brightness.load()) / 400.0f};
}

struct ResamplePush {
    float size[2];
    float scene_size[2];
    float scale[2];  // scene pixels per pixel
    float offset[2]; // the scene position of the left top corner
    float encode;
    float power, contrast, brightness;
    float lobes, widen; // the kernel (ResampleKernel)
};

// The resample's filter: Lanczos lobes and how much of the supersampling widens it (vr.ini resample_kernel)
int ResampleKernel() {
    const int key = resample_kernel_key.load(std::memory_order_relaxed);
    return key >= 0 ? key : settings.resample_kernel;
}
constexpr int kKernels = 5;
constexpr float kKernelLobes[kKernels] = {1.0f, 2.0f, 3.0f, 3.0f, 3.0f};
constexpr float kKernelWiden[kKernels] = {0.0f, 1.0f, 1.0f, 0.5f, 0.0f};
constexpr const char* kKernelName[kKernels] = {
    "none, the drawn pixels go to the runtime as they are", "Lanczos 2, widened (the softest, vr9)",
    "Lanczos 3, widened", "Lanczos 3, widened by half", "Lanczos 3, not widened"};

struct WindowPush {
    float size[2];
    float source[2];
    float band_y;
    float encode;
    float mode;
    float fit; // the canvas has the frame's shape: shown whole at the window's height (vr_window.comp)
};

template <size_t N>
VkPipeline MakePipeline(const uint32_t (&code)[N], VkPipelineLayout layout) {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof(code);
    mi.pCode = code;
    VkShaderModule module = VK_NULL_HANDLE;
    if (VKF.vkCreateShaderModule(gpu.device, &mi, nullptr, &module) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VKF.vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
    VKF.vkDestroyShaderModule(gpu.device, module, nullptr);
    return pipeline;
}

// A compute pipeline with push descriptors: `sampled` sampled images, then `storage` storage images, and CopyPush.
template <size_t N>
void MakeCompute(const uint32_t (&code)[N], uint32_t sampled, uint32_t storage, VkDescriptorSetLayout& set,
                 VkPipelineLayout& layout, VkPipeline& pipeline, uint32_t push_size = sizeof(CopyPush)) {
    VkDescriptorSetLayoutBinding b[8]{};
    for (uint32_t i = 0; i < sampled + storage; ++i) {
        b[i].binding = i;
        b[i].descriptorType = i < sampled ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    si.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    si.bindingCount = sampled + storage;
    si.pBindings = b;
    VKF.vkCreateDescriptorSetLayout(gpu.device, &si, nullptr, &set);
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.setLayoutCount = 1;
    li.pSetLayouts = &set;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &range;
    VKF.vkCreatePipelineLayout(gpu.device, &li, nullptr, &layout);
    pipeline = MakePipeline(code, layout);
}

// SMAA's pipelines: its five tables and pictures sampled through gpu.smaa_sampler, then the storage image it writes.
struct SmaaPush {
    float rt_metrics[4]; // 1 / width, 1 / height, width, height
    float encode;
    float pad[3];
};

struct GlowPush {
    uint32_t size[2];
    float scale;
    float pad;
};

void MakeSmaa() {
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (VKF.vkCreateSampler(gpu.device, &sci, nullptr, &gpu.smaa_sampler) != VK_SUCCESS) {
        return;
    }
    VkDescriptorSetLayoutBinding b[6]{};
    for (uint32_t i = 0; i < 6; ++i) {
        b[i].binding = i;
        b[i].descriptorType = i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    si.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    si.bindingCount = 6;
    si.pBindings = b;
    VKF.vkCreateDescriptorSetLayout(gpu.device, &si, nullptr, &gpu.smaa_set);
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SmaaPush)};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.setLayoutCount = 1;
    li.pSetLayouts = &gpu.smaa_set;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &range;
    VKF.vkCreatePipelineLayout(gpu.device, &li, nullptr, &gpu.smaa_layout);
    gpu.smaa_pipeline[0] = MakePipeline(VR_SMAA_EDGES_COMP, gpu.smaa_layout);
    gpu.smaa_pipeline[1] = MakePipeline(VR_SMAA_WEIGHTS_COMP, gpu.smaa_layout);
    gpu.smaa_pipeline[2] = MakePipeline(VR_SMAA_BLEND_COMP, gpu.smaa_layout);
}

void GpuInit(VkPhysicalDevice physical, VkDevice device) {
    gpu.device = device;
    gpu.physical = physical;
    MakeCompute(VR_COPY_COMP, 1, 1, gpu.copy_set, gpu.copy_layout, gpu.copy_pipeline);
    MakeCompute(VR_HUD_COMP, 2, 3, gpu.hud_set, gpu.hud_layout, gpu.hud_pipeline);
    MakeCompute(VR_WINDOW_COMP, 2, 1, gpu.window_set, gpu.window_layout, gpu.window_pipeline, sizeof(WindowPush));
    MakeCompute(VR_REPROJECT_COMP, 1, 4, gpu.reproject_set, gpu.reproject_layout, gpu.reproject_pipeline,
                sizeof(ReprojectPush));
    MakeCompute(VR_RESAMPLE_COMP, 1, 1, gpu.resample_set, gpu.resample_layout, gpu.resample_pipeline,
                sizeof(ResamplePush));
    MakeSmaa();
    MakeCompute(VR_GLOW_COMP, 0, 1, gpu.glow_set, gpu.glow_layout, gpu.glow_pipeline, sizeof(GlowPush));
    gpu.ready = gpu.copy_pipeline != VK_NULL_HANDLE;
}

// `format` (RGBA8 unless said), MUTABLE_FORMAT when `views` (SampleView then makes views of other formats).
bool MakeImage(GpuImage& img, uint32_t width, uint32_t height, VkImageUsageFlags usage,
               VkFormat format = VK_FORMAT_R8G8B8A8_UNORM, bool views = false) {
    if (img.image && img.width == width && img.height == height && img.format == format) {
        return true;
    }
    if (img.image) {
        gpu.retired.push_back(img);
        img = {};
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.flags = views ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VKF.vkCreateImage(gpu.device, &ii, nullptr, &img.image) != VK_SUCCESS) {
        img = {};
        return false;
    }
    VkMemoryRequirements req;
    VKF.vkGetImageMemoryRequirements(gpu.device, img.image, &req);
    VkPhysicalDeviceMemoryProperties props;
    VKF.vkGetPhysicalDeviceMemoryProperties(gpu.physical, &props);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i) {
        if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = i;
        }
    }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || VKF.vkAllocateMemory(gpu.device, &ai, nullptr, &img.memory) != VK_SUCCESS) {
        VKF.vkDestroyImage(gpu.device, img.image, nullptr);
        img = {};
        return false;
    }
    VKF.vkBindImageMemory(gpu.device, img.image, img.memory, 0);
    if (usage & VK_IMAGE_USAGE_STORAGE_BIT) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = views ? VK_FORMAT_R8G8B8A8_UNORM : format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VKF.vkCreateImageView(gpu.device, &vi, nullptr, &img.view);
    }
    img.width = width;
    img.height = height;
    img.format = format;
    return true;
}

// A sampled view of `img` in `format` (its own, or another of its size when made with views).
VkImageView SampleView(GpuImage& img, VkFormat format) {
    if (img.sample_view && img.sample_format == format) {
        return img.sample_view;
    }
    if (img.sample_view) {
        GpuImage old{};
        old.sample_view = img.sample_view; // the GPU may still read it
        gpu.retired.push_back(old);
        img.sample_view = VK_NULL_HANDLE;
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (VKF.vkCreateImageView(gpu.device, &vi, nullptr, &img.sample_view) != VK_SUCCESS) {
        img.sample_view = VK_NULL_HANDLE;
    }
    img.sample_format = format;
    return img.sample_view;
}

// A depth copy (`format` with its depth and maybe stencil) whose sample_view reads the depth.
bool MakeDepth(GpuImage& img, uint32_t width, uint32_t height, VkFormat format) {
    if (img.image && img.width == width && img.height == height && img.format == format) {
        return true;
    }
    if (img.image) {
        gpu.retired.push_back(img);
        img = {};
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VKF.vkCreateImage(gpu.device, &ii, nullptr, &img.image) != VK_SUCCESS) {
        img = {};
        return false;
    }
    VkMemoryRequirements req;
    VKF.vkGetImageMemoryRequirements(gpu.device, img.image, &req);
    VkPhysicalDeviceMemoryProperties props;
    VKF.vkGetPhysicalDeviceMemoryProperties(gpu.physical, &props);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i) {
        if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = i;
        }
    }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || VKF.vkAllocateMemory(gpu.device, &ai, nullptr, &img.memory) != VK_SUCCESS) {
        VKF.vkDestroyImage(gpu.device, img.image, nullptr);
        img = {};
        return false;
    }
    VKF.vkBindImageMemory(gpu.device, img.image, img.memory, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VKF.vkCreateImageView(gpu.device, &vi, nullptr, &img.sample_view);
    img.width = width;
    img.height = height;
    img.format = format;
    return img.sample_view != VK_NULL_HANDLE;
}

VkImageAspectFlags DepthAspects(VkFormat format) {
    return format == VK_FORMAT_D32_SFLOAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT ||
                   format == VK_FORMAT_D16_UNORM_S8_UINT
               ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
               : VK_IMAGE_ASPECT_DEPTH_BIT;
}

void DepthBarrier(VkCommandBuffer cmd, VkImage image, VkFormat format, VkImageLayout from, VkImageLayout to,
                  VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {DepthAspects(format), 0, 1, 0, 1};
    VKF.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
}

void ComputeBarrier(VkCommandBuffer cmd) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    VKF.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b,
                             0, nullptr, 0, nullptr);
}

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
             VkAccessFlags dst_access) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VKF.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
}

void Copy(VkCommandBuffer cmd, VkImage from, VkImage to, uint32_t width, uint32_t height, int32_t to_x) {
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstOffset = {to_x, 0, 0};
    copy.extent = {width, height, 1};
    VKF.vkCmdCopyImage(cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
}

// ---- the camera of the frame being drawn ------------------------------------------------------------------------------
struct FrameCamera {
    bool found = false;
    int eye = -1;
    XrPosef head{};
    float car[9]{};
    float view[9]{}, seat[3]{}; // CarView: the frame's own view, HookCall's seat
};
std::mutex camera_mutex;
FrameCamera camera_now; // the frame being drawn

// DLSS capture: the picture the headset gets (CapturePicture asks for the next frame's; written a few frames later,
// once the GPU has copied it).
std::mutex capture_mutex;
std::string capture_path;
struct PictureDump {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    std::string path;
    int wait = 0;
    uint32_t width = 0, height = 0;
    bool png = false; // written as a PNG (the RGBA8 holds sRGB values), else raw
};
std::vector<PictureDump> picture_dumps;

void ReadKeys() {
#ifdef _WIN32
    // The keys are read system-wide: only while one of the game's windows is in front, or typing in a chat (a 0, a [)
    // recentred the view and changed the exposure.
    {
        DWORD pid = 0;
        const HWND front = GetForegroundWindow();
        const bool ours = front && GetWindowThreadProcessId(front, &pid) && pid == GetCurrentProcessId();
        static bool was_ours = true;
        if (ours != was_ours) {
            was_ours = ours;
            std::printf("VR: the game's window %s\n", ours ? "is in front again: the VR keys work"
                                                         : "is not in front: the VR keys wait for it");
        }
        if (!ours) {
            return;
        }
    }
    // Recentre, and the seat up/down, left/right and forward/back by 2 cm (Ctrl: 10 cm): the keys of vr.ini (the
    // number row 0, 2/1, 5/6, 4/3 by default) or the keypad (5, 8/2, 4/6, 9/3).
    const bool dev = settings.dev_keys || settings.draw_trace;
    static bool was[10];
    static const int keypad[10] = {VK_NUMPAD5, VK_NUMPAD8, VK_NUMPAD2, VK_NUMPAD4, VK_NUMPAD6,
                                   VK_NUMPAD9, VK_NUMPAD3, 0,          0,          0};
    for (int k = 0; k < 10; ++k) {
        const bool down = (k < 7 || dev) &&
                          ((GetAsyncKeyState(settings.keys[k]) & 0x8000) != 0 || (GetAsyncKeyState(keypad[k]) & 0x8000) != 0);
        if (down && !was[k]) {
            std::scoped_lock lock{head_mutex};
            if (k == 0) {
                st.have_centre = false;
                const bool row = (GetAsyncKeyState(settings.keys[k]) & 0x8000) != 0;
                std::printf("VR: the recentre key (%s)%s\n", row ? "the number row's" : "keypad 5",
                            !st.manual_centre && settings.auto_recentre == 1 ? ": no more recentring on getting into the car"
                                                                        : "");
                st.manual_centre = true;
            } else if (k == 8 && Vulkan::Vr::Multiview::Requested()) {
                mv_shift_on = !mv_shift_on;
                std::printf("VR: multiview eye offset %s\n", mv_shift_on ? "on" : "off (both eyes the same)");
            } else if (k == 8) {
                const int mode = (reproject_mode.load() + 1) % 3;
                reproject_mode = mode;
                std::printf("VR: eyes from depth: %s\n", mode == 0   ? "off (alternate frames)"
                                                       : mode == 1 ? "1 (the other eye from each frame)"
                                                                   : "2 (both eyes from the middle)");
            } else if (k == 9) {
                // DLSS's model: auto, K, L, M, auto... (a new feature of each eye, its history starts again)
                std::atomic<int>& model = DcSettings::Get().dlss_model;
                const int next = model.load() == 0 ? 11 : model.load() >= 13 ? 0 : model.load() + 1;
                model = next;
                std::printf("VR: DLSS model %s\n", next == 0 ? "auto" : next == 11 ? "K" : next == 12 ? "L" : "M");
            } else if (k == 7 && Vulkan::Vr::Multiview::Requested()) {
                settings.window_eye = 1 - settings.window_eye;
                std::printf("VR: multiview: the window shows the %s eye\n", settings.window_eye == 0 ? "left" : "right");
            } else if (k == 7) {
                st.turn_on = !st.turn_on;
                std::printf("VR: car turn compensation %s (%.2f)\n", st.turn_on ? "on" : "off",
                            settings.turn_comp > 0.0f ? settings.turn_comp : 1.0f);
            } else {
                const int axis = k <= 2 ? 1 : k <= 4 ? 0 : 2;
                const float size = (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 0.10f : 0.02f;
                settings.seat[axis] += (k % 2 == 1) ? size : -size;
                std::printf("VR: seat_x = %.2f, seat_y = %.2f, seat_z = %.2f (%s)\n", settings.seat[0],
                            settings.seat[1], settings.seat[2],
                            SaveSeat() ? "kept in vr_seat.ini" : "vr_seat.ini could not be written");
            }
        }
        was[k] = down;
    }
    static bool was_shift = false;
    const bool shift_down = settings.draw_trace && (GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0;
    if (shift_down && !was_shift) {
        const int shifts = ++eye_shifts;
        std::printf("VR trace: the eyes' order moved by one frame (%d): each eye now gets the frames the other got\n",
                    shifts);
    }
    was_shift = shift_down;
    // The - key, draw_trace off: DLSS's inputs of the next 8 frames (colour, depth, motion; the left eye)
    static bool was_capture = false;
    const bool capture_down = settings.dev_keys && !settings.draw_trace && (GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0;
    if (capture_down && !was_capture) {
        dlss_capture = true;
        std::printf("VR: DLSS capture asked for\n");
        std::fflush(stdout);
    }
    was_capture = capture_down;
    // The ` key: the HUD's layer off and on (to compare the scene alone, one layer, as most games send it)
    static bool was_hud = false;
    const bool hud_down = dev && DcVr::Active() && (GetAsyncKeyState(VK_OEM_3) & 0x8000) != 0;
    if (hud_down && !was_hud) {
        const bool off = !hud_layer_off.load();
        hud_layer_off = off;
        std::printf("VR: the HUD's layer %s (the ` key)\n", off ? "off: the scene alone goes to the runtime" : "on");
        std::fflush(stdout);
    }
    was_hud = hud_down;
    // The . key: the next frame's two eyes as the runtime gets them, saved as PNGs (to compare with the headset's view)
    static bool was_shot = false;
    const bool shot_down = dev && Vulkan::Vr::Multiview::Requested() && (GetAsyncKeyState(VK_OEM_PERIOD) & 0x8000) != 0;
    if (shot_down && !was_shot) {
        headset_shot = kHeadsetSeries;
        std::printf("VR: headset shot asked for (the . key)\n");
        std::fflush(stdout);
    }
    was_shot = shot_down;
    // The , key: half the headset's rate off and on (to compare)
    static bool was_half = false;
    const bool half_down = dev && DcVr::Active() && (GetAsyncKeyState(VK_OEM_COMMA) & 0x8000) != 0;
    if (half_down && !was_half) {
        const int key = half_rate_key.load();
        const bool on = !(key < 0 ? settings.half_rate : key != 0);
        half_rate_key = on ? 1 : 0;
        std::printf("VR: the game's frame limit %u FPS, %s the headset's %u Hz (the , key)\n",
                    on ? DcVr::HeadsetHz() / 2 : DcVr::HeadsetHz(), on ? "half" : "all of", DcVr::HeadsetHz());
        std::fflush(stdout);
    }
    was_half = half_down;
    // The / key: the resample to the runtime's angles off and on (to compare)
    static bool was_resample = false;
    const bool slash = dev && settings.resample && DcVr::Active() && (GetAsyncKeyState(VK_OEM_2) & 0x8000) != 0;
    const bool slash_shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool resample_down = slash && !slash_shift;
    // Shift and the / key: the resample's next filter
    static bool was_kernel = false;
    const bool kernel_down = slash && slash_shift;
    if (kernel_down && !was_kernel) {
        const int next = (ResampleKernel() + 1) % kKernels;
        resample_kernel_key = next;
        std::printf("VR: the resample's filter %d: %s (Shift and the / key)\n", next, kKernelName[next]);
        std::fflush(stdout);
    }
    was_kernel = kernel_down;
    if (resample_down && !was_resample) {
        const bool off = !resample_key_off.load();
        resample_key_off = off;
        std::printf("VR: %s (the / key)\n", off ? "the runtime stretches the drawn picture itself"
                                                 : "each eye resampled to the runtime's own angles and pixels");
        std::fflush(stdout);
    }
    was_resample = resample_down;
    // The ' key: foveated rendering off and on (to compare)
    static bool was_ffr = false;
    const bool ffr_pressed = dev && settings.ffr && (GetAsyncKeyState(VK_OEM_7) & 0x8000) != 0;
    if (ffr_pressed && !was_ffr) {
        const bool off = !ffr_key_off.load();
        ffr_key_off = off;
        std::printf("VR: foveated rendering %s (the ' key)\n", off ? "off" : "on");
        std::fflush(stdout);
    }
    was_ffr = ffr_pressed;
    // The \ key: SMAA off and on (to compare); with Shift the glow as set and as the game draws it. With vr.ini
    // hide_shader or hide_target the key is theirs (below)
    const bool backslash = dev && Vulkan::Vr::Multiview::Requested() && !settings.hidden[0] && !settings.hidden_targets[0] &&
                           (GetAsyncKeyState(VK_OEM_5) & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    static bool was_glow = false;
    const bool glow_down = backslash && shift;
    if (glow_down && !was_glow) {
        const bool game = glow_key.load() != 1;
        glow_key = game ? 1 : 0;
        std::printf("VR: the glow at %d%% (Shift and the \\ key)\n", game ? 100 : settings.glow);
        std::fflush(stdout);
    }
    was_glow = glow_down;
    static bool was_smaa = false;
    const bool smaa_down = backslash && !shift;
    if (smaa_down && !was_smaa) {
        const int key = smaa_key.load();
        const bool on = !(key < 0 ? settings.smaa : key != 0);
        smaa_key = on ? 1 : 0;
        std::printf("VR: SMAA %s (the \\ key)\n", on ? "on" : "off");
        std::fflush(stdout);
    }
    was_smaa = smaa_down;
    // Ctrl+M: toggle the desktop monitor mirror off and on while playing in VR (respects DC_HOTKEYS=0).
    static const bool hotkeys_off = [] {
        const char* v = std::getenv("DC_HOTKEYS");
        return v && v[0] == '0';
    }();
    static bool was_mirror = false;
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool mirror_down = !hotkeys_off && DcVr::Active() && ctrl && (GetAsyncKeyState('M') & 0x8000) != 0;
    if (mirror_down && !was_mirror) {
        const bool now_on = DcVr::MirrorOff(); // off now -> turn on
        mirror_key.store(now_on ? 1 : 0, std::memory_order_relaxed);
        std::printf("VR: monitor mirror %s (Ctrl+M)\n", now_on ? "on" : "off");
        std::fflush(stdout);
    }
    was_mirror = mirror_down;
    // The ; key: the game's TAA off and on (to compare; vr.ini game_taa sets how it starts)
    static bool was_taa = false;
    const bool taa_down = dev && DcVr::Wanted() && (GetAsyncKeyState(VK_OEM_1) & 0x8000) != 0;
    if (taa_down && !was_taa) {
        const bool on = DcVr::GameTaaOff(); // off now: it goes on
        game_taa_key = on ? 1 : 0;
        std::printf("VR: the game's TAA %s (the ; key)\n", on ? "on" : "off");
        std::fflush(stdout);
    }
    was_taa = taa_down;
    // True stereo diagnostics: the = key saves one frame's two-layer render targets, both eyes (EyeDump)
    static bool was_dump = false;
    const bool dump_down = dev && Vulkan::Vr::Multiview::Requested() && (GetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0;
    if (dump_down && !was_dump) {
        eye_dump = true;
        std::printf("VR: eye dump asked for (the next frame)\n");
        std::fflush(stdout);
    }
    was_dump = dump_down;
    // hide_shader / hide_target: the \ key shows what they hide and hides it again
    static bool was_hide = false;
    const bool hide_down = (settings.hidden[0] || settings.hidden_targets[0]) && (GetAsyncKeyState(VK_OEM_5) & 0x8000) != 0;
    if (hide_down && !was_hide) {
        const bool on = !hiding.load();
        hiding = on;
        std::printf("VR: hide_shader / hide_target %s\n", on ? "on (hidden)" : "off (drawn)");
        std::fflush(stdout);
    }
    was_hide = hide_down;
    // Without draw_trace: [ and ] make the picture a quarter stop darker and brighter (the auto-exposure's bias)
    static bool was_bias[2] = {};
    for (int i = 0; i < 2; ++i) {
        const bool down = !settings.draw_trace && DcVr::Active() && (GetAsyncKeyState(i == 0 ? VK_OEM_4 : VK_OEM_6) & 0x8000) != 0;
        if (down && !was_bias[i]) {
            settings.exposure_bias = std::clamp(settings.exposure_bias + (i == 0 ? -0.25f : 0.25f), -4.0f, 4.0f);
            std::printf("VR: exposure %+.2f EV (the [ and ] keys; vr.ini exposure_bias)\n", settings.exposure_bias);
            std::fflush(stdout);
        }
        was_bias[i] = down;
    }
    // draw_trace: [ takes the shaders of the next frames as the normal ones, ] prints what the next frames draw beyond them
    static bool was_mark[2] = {};
    for (int i = 0; i < 2; ++i) {
        const bool down = settings.draw_trace && (GetAsyncKeyState(i == 0 ? VK_OEM_4 : VK_OEM_6) & 0x8000) != 0;
        if (down && !was_mark[i]) {
            trace_mark = i + 1;
        }
        was_mark[i] = down;
    }
#endif
}

} // namespace

namespace DcVr {

bool Wanted() {
    static const bool wanted = [] {
        const char* env = std::getenv("DC_VR");
        if (env && *env) {
            return *env != '0';
        }
#ifdef _WIN32
        return GetFileAttributesW((ExeDir() + L"vr.ini").c_str()) != INVALID_FILE_ATTRIBUTES;
#else
        return false;
#endif
    }();
    return wanted;
}

bool Active() {
    return active.load(std::memory_order_relaxed);
}

bool MirrorOff() {
    if (!Active() || !st.running) {
        return false;
    }
    const int key = mirror_key.load(std::memory_order_relaxed);
    return key >= 0 ? key == 0 : !settings.mirror;
}

void ForceSmaa() {
    smaa_key = 1;
}

static std::atomic<uint32_t> headset_hz{0};

uint32_t HeadsetHz() {
    return Active() ? headset_hz.load(std::memory_order_relaxed) : 0;
}

uint32_t FrameLimitHz() {
    const uint32_t hz = HeadsetHz();
    const int key = half_rate_key.load();
    return (key < 0 ? settings.half_rate : key != 0) ? hz / 2 : hz;
}

// OpenXR's instance and the headset, once (the Auto headset picture may start it before Vulkan).
bool StartOnce() {
    if (st.instance) {
        return true;
    }
    if (!Wanted() || st.failed) {
        return false;
    }
    ReadSettings();
    ReadSeat();
    st.turn_on = settings.turn_comp > 0.0f;
    reproject_mode = settings.reproject;
    if (Vulkan::Vr::Multiview::Requested()) {
        reproject_mode = 2; // the camera between the eyes, both eyes from each frame (their layers)
        std::printf("VR: multiview: both eyes drawn in every frame (DC_VR_STEREO=mv); key 8 turns the eye "
                    "offset off and on\n");
    }
    if (!Start() || !xr.GetVulkanInstanceExtensionsKHR) {
        st.failed = true;
        std::printf("VR: off\n");
        return false;
    }
    return true;
}

void AppendInstanceExtensions(std::vector<const char*>& extensions) {
    if (!Wanted() || st.failed || st.extensions_given || !StartOnce()) {
        return;
    }
    st.extensions_given = true;
    uint32_t size = 0;
    xr.GetVulkanInstanceExtensionsKHR(st.instance, st.system, 0, &size, nullptr);
    instance_extension_storage.assign(size, '\0');
    xr.GetVulkanInstanceExtensionsKHR(st.instance, st.system, size, &size, instance_extension_storage.data());
    instance_extension_storage.resize(std::strlen(instance_extension_storage.c_str()));
    AddNames(instance_extension_storage, extensions);
}

void AppendDeviceExtensions(VkInstance instance, VkPhysicalDevice physical_device, std::vector<const char*>& out) {
    if (!st.instance || st.failed) {
        return;
    }
    VkPhysicalDevice wanted = VK_NULL_HANDLE;
    if (Ok(xr.GetVulkanGraphicsDeviceKHR(st.instance, st.system, instance, &wanted), "xrGetVulkanGraphicsDeviceKHR") &&
        wanted != physical_device) {
        std::printf("VR: the headset wants another graphics card than the game uses\n");
    }
    uint32_t size = 0;
    xr.GetVulkanDeviceExtensionsKHR(st.instance, st.system, 0, &size, nullptr);
    device_extension_storage.assign(size, '\0');
    xr.GetVulkanDeviceExtensionsKHR(st.instance, st.system, size, &size, device_extension_storage.data());
    device_extension_storage.resize(std::strlen(device_extension_storage.c_str()));
    AddNames(device_extension_storage, out);
    // Also the Win32 interop a layer between us and the runtime may need without saying so: OFXR's Vulkan->D3D12
    // bridge on SteamVR loads vkImportSemaphoreWin32HandleKHR from our device and refuses every swapchain without it
    // (its failure stage 5), though SteamVR's list (as OFXR passes it on) never names it.
    uint32_t count = 0;
    VKF.vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> have(count);
    VKF.vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, have.data());
    std::string added;
    for (const char* name : {"VK_KHR_external_memory", "VK_KHR_external_memory_win32", "VK_KHR_external_semaphore",
                             "VK_KHR_external_semaphore_win32", "VK_KHR_timeline_semaphore"}) {
        bool supported = false, listed = false;
        for (const VkExtensionProperties& e : have) supported = supported || std::strcmp(e.extensionName, name) == 0;
        for (const char* e : out) listed = listed || (e && std::strcmp(e, name) == 0);
        if (supported && !listed) {
            out.push_back(name);
            added += added.empty() ? name : std::string(" ") + name;
        }
    }
    std::printf("VR: Vulkan device extensions the runtime asks for: %s%s%s\n",
                device_extension_storage.empty() ? "(none)" : device_extension_storage.c_str(),
                added.empty() ? "" : "; added for layers: ", added.c_str());
}

void OnDevice(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device, uint32_t queue_family,
              uint32_t queue_index) {
    if (Wanted() && (settings.diag || settings.jitter_log)) {
        InstallHeadHook(); // without a headset too: the hook only logs then
    }
    if (!st.instance || st.failed) {
        return;
    }
    XrGraphicsRequirementsVulkanKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    xr.GetVulkanGraphicsRequirementsKHR(st.instance, st.system, &requirements);
    XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    binding.instance = instance;
    binding.physicalDevice = physical_device;
    binding.device = device;
    binding.queueFamilyIndex = queue_family;
    binding.queueIndex = queue_index;
    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
    info.next = &binding;
    info.systemId = st.system;
    if (!Ok(xr.CreateSession(st.instance, &info, &st.session), "xrCreateSession")) {
        st.failed = true;
        return;
    }
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    xr.CreateReferenceSpace(st.session, &space, &st.local);
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    xr.CreateReferenceSpace(st.session, &space, &st.view);
    GpuInit(physical_device, device);
    if (!gpu.ready) {
        std::printf("VR: the picture copy could not be set up\n");
        st.failed = true;
        return;
    }
    InstallHeadHook();
    active = true;
    std::printf("VR: on (%s, ipd %.1f mm, %s camera); keypad 5 recentres\n",
                settings.afr ? "stereo by alternate frames" : "one picture for both eyes", settings.ipd * 1000.0f,
                settings.rigid ? "car-fixed" : "the game's head");
}

void DiagProjection(float x_scale, float y_scale, bool cockpit_fov) {
    std::scoped_lock lock{pdiag.mutex};
    const long long now = NowUs();
    if (cockpit_fov) {
        const bool first = pdiag.notes++ == 0;
        Range(x_scale, pdiag.x_min, pdiag.x_max, first);
        Range(y_scale, pdiag.y_min, pdiag.y_max, first);
        const float aspect = GameAspect(), render = RenderAspect(), shape = y_scale / x_scale;
        pdiag.notes_narrowed += render && std::fabs(shape / render - 1.0f) < 0.02f;
        pdiag.notes_wide += aspect && std::fabs(shape / aspect - 1.0f) < 0.02f && std::fabs(render / aspect - 1.0f) > 0.01f;
    }
    if (!pdiag.since_us) {
        pdiag.since_us = now;
    }
    if (now - pdiag.since_us < 2000000) {
        return;
    }
    if (pdiag.notes) {
        std::printf("VR diag: 2 s: scene hook %d views (%d narrowed, %d other field of view, %d without the head hook); "
                    "frames' projection %d (%d narrowed, %d 16:9), x %.4f..%.4f y %.4f..%.4f; layer %d (%d tagged, %d "
                    "alternate), tan x %.4f..%.4f y %.4f..%.4f\n",
                    pdiag.hook_views, pdiag.hook_narrowed, pdiag.hook_other_fov, pdiag.hook_stale, pdiag.notes,
                    pdiag.notes_narrowed, pdiag.notes_wide, pdiag.x_min, pdiag.x_max, pdiag.y_min, pdiag.y_max,
                    pdiag.layers, pdiag.layers_tagged, pdiag.layers_afr, pdiag.tan_x_min, pdiag.tan_x_max,
                    pdiag.tan_y_min, pdiag.tan_y_max);
    }
    pdiag.since_us = now;
    pdiag.hook_views = pdiag.hook_narrowed = pdiag.hook_other_fov = pdiag.hook_stale = 0;
    pdiag.notes = pdiag.notes_narrowed = pdiag.notes_wide = 0;
    pdiag.layers = pdiag.layers_tagged = pdiag.layers_afr = 0;
}

void NoteProjection(float x_scale, float y_scale, float z22, float z32) {
    if (settings.diag && hook_installed && x_scale > 0.1f && y_scale > 0.1f) {
        // without a headset too
        DiagProjection(x_scale, y_scale,
                       std::fabs(2.0f * std::atan(1.0f / y_scale) * 180.0f / Pi - settings.cockpit_vfov) < 3.0f);
    }
    if (!Active() || x_scale <= 0.1f || y_scale <= 0.1f) {
        return;
    }
    const float vfov = 2.0f * std::atan(1.0f / y_scale) * 180.0f / Pi;
    if (std::fabs(vfov - settings.cockpit_vfov) < 3.0f && std::fabs(x_scale / y_scale - 1.0f) > 0.02f) {
        cockpit_x = x_scale;
        cockpit_z22 = z22;
        cockpit_z32 = z32;
        cockpit_y = y_scale;
        cockpit_time_us = NowUs();
    }
}

std::atomic<bool> scene_drawn{false}; // a G-buffer pass since the last HUD split: a 3D scene this frame

// How the frames' cameras were matched (logged every 30 s): frames, frames with several calls within 2 mm, and those
// where the first of them in the ring (the old match) was not the best.
struct MatchStats {
    long long since_us = 0;
    unsigned frames = 0, ambiguous = 0, first_wrong = 0;
    float worst_deg = 0.0f;    // the old match's turn from the best one, the most seen
    double frame_sum = 0.0;    // the frame's own turn from the hook's (degrees): sum, count, most
    unsigned frame_count = 0;
    float frame_most = 0.0f;
} match_stats;

void NoteCameraConstants(const float* data) {
    // Many draws bind 512 bytes (the mirror's and the reflections' cameras too): each is tried until one is a camera
    // the hook gave the game (2 mm). Several calls can be within 2 mm of it: a head turning about its own middle
    // hardly moves, so the turn decides too. The constants' view-projection (floats 0-15, column-major) has the
    // camera's z axis as its w row (floats 3, 7, 11); the best match is the one turned most alike, the newest of
    // equals. (The first within 2 mm, as before, could be a call from up to half a second back with another turn:
    // the headset was told the wrong pose and the picture jumped when the next frame came.)
    if (!Active()) {
        return;
    }
    scene_drawn.store(true, std::memory_order_relaxed);
    std::scoped_lock lock{camera_mutex};
    if (camera_now.found) {
        return;
    }
    const float wl = std::sqrt(data[3] * data[3] + data[7] * data[7] + data[11] * data[11]);
    const bool have_w = wl > 1e-6f && std::isfinite(wl);
    std::scoped_lock head_lock{head_mutex};
    const HookCall* best = nullptr;
    const HookCall* first = nullptr;
    float best_score = 0.0f;
    unsigned close_calls = 0;
    const auto score_of = [&](const HookCall& c) {
        if (!have_w) {
            return 0.0f;
        }
        const float fl = std::sqrt(c.forward[0] * c.forward[0] + c.forward[1] * c.forward[1] +
                                   c.forward[2] * c.forward[2]);
        const float dot = (data[3] * c.forward[0] + data[7] * c.forward[1] + data[11] * c.forward[2]) /
                          (wl * std::fmax(fl, 1e-6f));
        return 1.0f - std::fabs(dot); // 0: the same direction
    };
    for (const HookCall& c : head_history) {
        const float dx = data[108] - c.position[0], dy = data[109] - c.position[1], dz = data[110] - c.position[2];
        if (!c.time_us || dx * dx + dy * dy + dz * dz >= 0.002f * 0.002f) {
            continue;
        }
        ++close_calls;
        if (!first) {
            first = &c;
        }
        const float score = score_of(c);
        if (!best || score < best_score - 1e-7f || (score <= best_score + 1e-7f && c.time_us > best->time_us)) {
            best = &c;
            best_score = score;
        }
    }
    if (!best) {
        return;
    }
    camera_now = {true, best->eye, best->head};
    std::memcpy(camera_now.car, best->car, sizeof best->car);
    std::memcpy(camera_now.seat, best->seat, sizeof best->seat);
    // The view's rows (x right, y up, z back) in the car's axes, for what is fixed in the car (CarView): the hook's
    // axes point left and forward. The frame's own axes replace them below: the game turns the camera a little after
    // the hook, and DLSS saw the cockpit swim by that turn (0.2-0.45 degrees) where its vectors left it out.
    const auto view_in_car = [&](const float* axes, float* view) {
        static const float sign[3] = {-1.0f, 1.0f, -1.0f};
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 3; ++k)
                view[i * 3 + k] = sign[i] * (axes[i * 3] * best->car[k * 3] + axes[i * 3 + 1] * best->car[k * 3 + 1] +
                                             axes[i * 3 + 2] * best->car[k * 3 + 2]);
    };
    view_in_car(best->axes, camera_now.view);
    // The frame's own camera axes: its view-projection's rows x, y and w are P00 x + P20 z, P11 y + P21 z and z (the
    // view's rows, world); made orthonormal, each signed like the hook's. The turn from the hook's axes to them, in
    // the camera's own axes (the game turns the camera a little after the hook: 1-4 degrees seen), is put on the
    // stated head (the camera's x and z are the headset's -x and -z), so the headset turns the picture by what it
    // was really drawn with.
    float frame_deg = -1.0f;
    if (have_w) {
        float b[3][3];
        const float rows[3][3] = {{data[0], data[4], data[8]}, {data[1], data[5], data[9]}, {data[3], data[7], data[11]}};
        const auto dot3 = [](const float* u, const float* v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
        const auto unit = [&](float* v) {
            const float l = std::sqrt(dot3(v, v));
            if (!(l > 1e-6f)) return false;
            for (int k = 0; k < 3; ++k) v[k] /= l;
            return true;
        };
        bool ok = true;
        for (int k = 0; k < 3; ++k) b[2][k] = rows[2][k];
        ok = ok && unit(b[2]);
        // x without z, then y without z and x (Gram-Schmidt)
        for (int i = 0; i < 2 && ok; ++i) {
            for (int k = 0; k < 3; ++k) b[i][k] = rows[i][k];
            for (const int j : {2, 0}) {
                if (j == i || (i == 0 && j == 0)) continue;
                const float d = dot3(b[i], b[j]);
                for (int k = 0; k < 3; ++k) b[i][k] -= d * b[j][k];
            }
            ok = ok && unit(b[i]);
        }
        if (ok) {
            // signed like the hook's axes
            for (int i = 0; i < 3; ++i) {
                if (dot3(b[i], best->axes + i * 3) < 0.0f) {
                    for (int k = 0; k < 3; ++k) b[i][k] = -b[i][k];
                }
            }
            // q[i][j] = hook axis i . frame axis j, the headset's axes (x and z flipped)
            static const float flip[3] = {-1.0f, 1.0f, -1.0f};
            float q[3][3];
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) q[i][j] = flip[i] * flip[j] * dot3(best->axes + i * 3, b[j]);
            Quat t;
            const float trace = q[0][0] + q[1][1] + q[2][2];
            if (trace > 0.0f) {
                const float r = std::sqrt(1.0f + trace) * 2.0f;
                t = {(q[2][1] - q[1][2]) / r, (q[0][2] - q[2][0]) / r, (q[1][0] - q[0][1]) / r, 0.25f * r};
                const float n = std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z + t.w * t.w);
                t = {t.x / n, t.y / n, t.z / n, t.w / n};
                frame_deg = 2.0f * std::acos(std::fmin(1.0f, std::fabs(t.w))) * 180.0f / Pi;
                const bool within = frame_deg < settings.frame_pose_max;
                if (within) {
                    view_in_car(b[0], camera_now.view);
                }
                if (settings.frame_pose && within) {
                    const Quat h = Mul(ToQuat(camera_now.head.orientation), t);
                    camera_now.head.orientation = {h.x, h.y, h.z, h.w};
                }
                if (frame_deg >= 3.0f) {
                    PoseLog("the game turned the camera %.1f degrees after the hook (%s)", frame_deg,
                            within ? "stated" : "NOT stated: over frame_pose_max");
                }
            }
        }
    }
    drawn_camera = best->camera;
    drawn_camera_us = NowUs();
    // the log
    MatchStats& m = match_stats;
    const long long now = NowUs();
    if (!m.since_us) {
        m.since_us = now;
    }
    ++m.frames;
    if (frame_deg >= 0.0f) {
        m.frame_sum += frame_deg;
        ++m.frame_count;
        m.frame_most = std::fmax(m.frame_most, frame_deg);
    }
    if (close_calls > 1) {
        ++m.ambiguous;
    }
    if (first != best) {
        ++m.first_wrong;
        const float deg = AngleDeg(first->head.orientation, best->head.orientation);
        m.worst_deg = std::fmax(m.worst_deg, deg);
    }
    if (now - m.since_us > 30000000) {
        std::printf("VR: frame cameras over 30 s: %u frames, %u matched among several calls within 2 mm (the "
                    "first of them, the old match, %u times another call, up to %.1f degrees off); the game turned "
                    "the camera after the hook by %.2f degrees on average, %.2f the most%s\n",
                    m.frames, m.ambiguous, m.first_wrong, m.worst_deg,
                    m.frame_count ? float(m.frame_sum / m.frame_count) : 0.0f, m.frame_most,
                    !have_w ? " (no view direction in the constants)"
                    : settings.frame_pose ? "" : " (not stated: frame_pose = 0)");
        m = {now, 0, 0, 0, 0.0f, 0.0, 0, 0.0f};
    }
}

// ---- the HUD apart -----------------------------------------------------------------------------------------------------
bool HudLayer() {
    return Active() && settings.hud_layer && gpu.ready && gpu.hud_pipeline;
}

int TraceMark() {
    return trace_mark.exchange(0);
}

bool DrawTrace() {
    return Wanted() && settings.draw_trace;
}

bool HiddenShader(uint64_t vs_hash, uint64_t ps_hash) {
    if (const uint64_t solo = solo_hide.load(std::memory_order_relaxed); solo && (solo == vs_hash || solo == ps_hash)) {
        return true;
    }
    if (!settings.hidden[0] || settings.dump_each || !hiding.load(std::memory_order_relaxed)) {
        return false;
    }
    for (const uint64_t hash : settings.hidden) {
        if (hash && (hash == vs_hash || hash == ps_hash)) {
            return true;
        }
    }
    return false;
}

bool EyeDump() {
    return eye_dump.exchange(false);
}

// ---- metering the middle of the eye (meter_middle) ----------------------------------------------------------------
std::atomic<float> meter_ratio{1.0f};
std::atomic<long long> meter_us{0};
bool MeterWanted() {
    return Active() && settings.exposure_filter && settings.meter_middle > 0.0f;
}
void MeterBox(float* box) {
    // the part of the left eye a 16:9 screen at the cockpit's 60.18 degrees shows: tangents +-0.5795 up and down,
    // +-1.0303 to the sides; as fractions of the eye's picture, top-left at 0
    box[0] = 0.0f, box[1] = 1.0f, box[2] = 0.25f, box[3] = 0.75f;
    XrFovf fov{};
    if (!EyeFov(0, fov)) {
        return;
    }
    const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
    const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
    if (!(r > l) || !(u > d)) {
        return;
    }
    const float tv = std::tan(kCockpitVfov * 0.5f * Pi / 180.0f), th = tv * 16.0f / 9.0f;
    box[0] = std::clamp((-th - l) / (r - l), 0.0f, 1.0f);
    box[1] = std::clamp((th - l) / (r - l), 0.0f, 1.0f);
    box[2] = std::clamp((u - tv) / (u - d), 0.0f, 1.0f);
    box[3] = std::clamp((u + tv) / (u - d), 0.0f, 1.0f);
}
void NoteMeter(double full_log, double middle_log) {
    // in log luminance: the ratio full / middle, the share of it meter_middle asks for, at most 3 stops down and 1 up
    const double stops = std::clamp((full_log - middle_log) / 0.6931472 * settings.meter_middle, -3.0, 1.0);
    meter_ratio = float(std::exp2(stops));
    meter_us = NowUs();
    static long long logged_us = 0;
    if (settings.exposure_log && NowUs() - logged_us > 1000000) {
        logged_us = NowUs();
        std::printf("VR exposure meter: the middle is %+.2f stops from the whole eye, exposure %+.2f stops\n",
                    (middle_log - full_log) / 0.6931472, stops);
    }
}
float MeterRatio() {
    // stale (no copy for a second: menus, another camera): the game's own
    return MeterWanted() && NowUs() - meter_us.load() < 1000000 ? meter_ratio.load() : 1.0f;
}

void FilterExposure(float* value) {
    // value: the exposure the picture is scaled by (bigger: brighter, so a + bias brightens) and its reciprocal term, their product the game's key
    if (!Active() || !settings.exposure_filter || !(value[0] > 0.0f) || !(value[1] > 0.0f)) {
        return;
    }
    const float key = value[0] * value[1];
    // meter_middle: the game's value scaled by the full eye's mean luminance over the middle's (both geometric, from
    // the game's own quarter-size copy of the scene, MeterCopy in vk_rasterizer.cpp); the product stays the game's.
    value[0] *= MeterRatio();
    static float held = 0.0f; // the log luminance used
    static bool started = false;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.5f);
    last = now;
    const float measured = std::log(value[0]);
    if (!started) {
        held = measured;
        started = true;
    }
    // Getting into the car: the next 3 s of exposure values (counted as they arrive: the game sends none while the
    // car loads, and a night race after a day one is 11 stops away) take the track's level quickly and uncapped
    static long long settled_for = 0;
    static float settle_left = 0.0f;
    const long long since = cockpit_since_us.load(std::memory_order_relaxed);
    if (since != settled_for) {
        settled_for = since;
        settle_left = since != 0 ? 3.0f : 0.0f;
        if (since != 0 && settings.exposure_log) {
            std::printf("VR: exposure settles in the car (3 s of values)\n");
            std::fflush(stdout);
        }
    }
    const bool settling = settle_left > 0.0f;
    if (settling) {
        settle_left -= dt;
    }
    // looking down at the dash or up at the sky: keep the road's exposure
    // exposure_smooth = 0 (the default since the middle is metered): the game's own speed, no hold, no cap
    const bool smooth = settings.exposure_smooth;
    if (settling || !smooth || std::fabs(HeadPitch()) < settings.exposure_hold) {
        const float time = !smooth ? 0.0f
                         : settling ? std::min(settings.exposure_time, 0.5f)
                         : measured < held ? settings.exposure_down : settings.exposure_time;
        const float a = time > 0.0f ? 1.0f - std::exp(-dt / time) : 1.0f;
        float next = held + a * (measured - held);
        // exposure_rate: in the car after that, brightening is capped at exposure_rate stops a minute (more in a race
        // with the time sped up: a sunset at 15x moves the game's exposure 4.7 stops a minute), so a shaded turn
        // cannot raise it and flash the road when the turn opens up. Darkening (a sunnier stretch, out of a tunnel)
        // follows the game: capped, the road stayed 2-3 stops too bright for 5-7 s. Brightening back to the level of
        // the last minutes (after the sun in the eyes, a bright stretch) is not capped either: `recent`, which sinks to
        // the exposure used by half exposure_rate (scaled alike with the time, so a dawn does not keep the night's).
        // Replayed on a 31-minute log: >1 stop brighter than the game 18 s (176 s capped both ways), >1 stop darker
        // 158 s (170 s; the shade it does not follow).
        static float recent = 0.0f;
        // exposure_gate: how long the game has wanted it half a stop (0.35 in log luminance) or more brighter
        static float brighter_for = 0.0f;
        brighter_for = measured > held + 0.35f ? brighter_for + dt : 0.0f;
        const bool gate_open = settings.exposure_gate > 0.0f && brighter_for >= settings.exposure_gate;
        if (smooth && settings.exposure_rate > 0.0f && since != 0 && !settling && !gate_open) {
            float hours = 0.0f, compression = 1.0f;
            if (!runtime_scene_debug_time(&hours, &compression) || !std::isfinite(compression)) {
                compression = 1.0f;
            }
            const float rate = settings.exposure_rate * std::clamp(compression / 5.0f, 1.0f, 40.0f);
            const float step = rate / 60.0f * dt * 0.6931472f;
            recent = std::max(held, recent - 0.5f * step);
            if (next > held) {
                next = std::min(next, std::max(recent, held + step));
            }
        } else {
            recent = held;
        }
        held = next;
    }
    const float luminance = std::exp(held) * std::exp2(settings.exposure_bias);
    value[0] = luminance;
    value[1] = key / luminance;
}

bool ExposureLog() {
    // Flat play too (VR off: vr.ini is read here, once), to compare the game's exposure on the monitor with the headset's.
    static const bool flat = [] {
        if (Wanted()) {
            return false;
        }
        ReadSettings();
        if (settings.exposure_log) {
            std::printf("VR exposure log: on in flat play (vr.ini exposure_log)\n");
        }
        return settings.exposure_log;
    }();
    return Active() ? settings.exposure_log : flat;
}

bool JitterLog() {
    return Wanted() && settings.jitter_log;
}

float HeadPitch() {
    const XrQuaternionf q = st.frame_pose.orientation;
    // the head's forward (-z) turned by q: its y is the sine of the pitch
    const float fy = 2.0f * (q.w * q.x - q.y * q.z);
    return std::asin(std::clamp(fy, -1.0f, 1.0f)) * 180.0f / Pi;
}

bool FfrWanted() {
    return Wanted() && settings.ffr;
}

bool FfrOn() {
    return FfrWanted() && !ffr_key_off.load(std::memory_order_relaxed);
}

void FfrZones(float& inner, float& outer, float& down) {
    inner = settings.ffr_inner;
    outer = std::max(settings.ffr_outer, settings.ffr_inner);
    down = settings.ffr_down;
}

bool DrawnTangents(float& right, float& up, float& down) {
    XrFovf fov{};
    if (!EyeFov(-1, fov)) {
        return false;
    }
    right = std::tan(fov.angleRight), up = std::tan(fov.angleUp), down = std::tan(-fov.angleDown);
    return right > 0.0f && up > 0.0f && down > 0.0f;
}

float GlowScale() {
    if (!Wanted() || glow_key.load(std::memory_order_relaxed) == 1) {
        return 1.0f;
    }
    return float(std::clamp(settings.glow, 0, 100)) / 100.0f;
}

bool GameTaaOff() {
    static const bool env_off = [] {
        const char* v = std::getenv("DC_GAME_TAA");
        return v && v[0] == '0';
    }();
    const int key = game_taa_key.load(std::memory_order_relaxed);
    return key >= 0 ? key == 0 : env_off || (Wanted() && !settings.game_taa);
}

bool DlssCapture() {
    return dlss_capture.exchange(false);
}

uint64_t DumpHide(int step) {
    if (!settings.dump_each) {
        return 0;
    }
    return step >= 1 && step <= 32 ? settings.hidden[step - 1] : 0;
}

void SetSoloHide(uint64_t hash) {
    solo_hide = hash;
}

bool HiddenTarget(uint64_t address) {
    if (!settings.hidden_targets[0] || !hiding.load(std::memory_order_relaxed)) {
        return false;
    }
    for (const uint64_t target : settings.hidden_targets) {
        if (target && target == address) {
            return true;
        }
    }
    return false;
}

bool SceneOverlay(uint64_t vs_hash) {
    // drawn over the composite before the HUD, part of the scene (found by the dcport-vr fork). 0x44606ffd comes after
    // it too, drawn twice with thousands of indices: the minimap's track, which belongs to the HUD with its car dots.
    return vs_hash == 0xdc8e480a;
}

void CapturePicture(const char* path) {
    std::scoped_lock lock{capture_mutex};
    capture_path = path ? path : "";
}

int DrawnEye() {
    if (!Active() || !settings.afr || reproject_mode.load() == 2) {
        return -1;
    }
    std::scoped_lock lock{camera_mutex};
    return camera_now.found ? camera_now.eye : -1;
}

bool CarView(float* view, float* seat) {
    if (!Active()) {
        return false;
    }
    std::scoped_lock lock{camera_mutex};
    if (!camera_now.found) {
        return false;
    }
    std::memcpy(view, camera_now.view, sizeof camera_now.view);
    std::memcpy(seat, camera_now.seat, sizeof camera_now.seat);
    return true;
}

int EyeAt(const float* position, float& distance) {
    distance = 1e9f;
    if (!Active() || !settings.afr || reproject_mode.load() == 2) {
        return -1;
    }
    std::scoped_lock lock{head_mutex};
    int eye = -1;
    for (const HookCall& c : head_history) {
        if (!c.time_us) {
            continue;
        }
        const float dx = position[0] - c.position[0], dy = position[1] - c.position[1], dz = position[2] - c.position[2];
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d < distance) {
            distance = d;
            eye = c.eye;
        }
    }
    return distance < 0.01f ? eye : -1;
}

bool SceneDrawn() {
    return scene_drawn.load(std::memory_order_relaxed);
}

VkFormat last_display_format = VK_FORMAT_UNDEFINED; // the presenter's view of the display buffer

void TakeScene(VkCommandBuffer cmd, VkImage display, VkFormat format, uint32_t width, uint32_t height, VkImage depth,
               VkFormat depth_format, uint32_t depth_width, uint32_t depth_height, bool stereo) {
    scene_drawn.store(false, std::memory_order_relaxed);
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        break;
    default:
        return; // a format the split pass does not read
    }
    std::scoped_lock lock{gpu.mutex};
    const unsigned index = gpu.scene_next++ % 3;
    GpuImage& scene = gpu.scenes[index];
    if (!MakeImage(scene, width, height, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, format, true)) {
        return;
    }
    // `display` is in TRANSFER_SRC_OPTIMAL and stays so
    Barrier(cmd, scene.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    Copy(cmd, display, scene.image, width, height, 0);
    Barrier(cmd, scene.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    // multiview: the right eye's scene from layer 1
    GpuImage& right = gpu.scenes_right[index];
    gpu.right_ok[index] = stereo && MakeImage(right, width, height, VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                  VK_IMAGE_USAGE_SAMPLED_BIT, format, true);
    if (gpu.right_ok[index]) {
        Barrier(cmd, right.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy layer1{};
        layer1.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 1};
        layer1.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        layer1.extent = {width, height, 1};
        VKF.vkCmdCopyImage(cmd, display, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, right.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &layer1);
        Barrier(cmd, right.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    Barrier(cmd, display, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkClearColorValue clear{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, stereo ? 2u : 1u};
    VKF.vkCmdClearColorImage(cmd, display, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    Barrier(cmd, display, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    // the frame's scene depth, for the other eye (reproject); not when both eyes are drawn (true stereo reads none)
    gpu.depth_ok[index] = false;
    if (depth && reproject_mode.load() != 0 && !gpu.right_ok[index] && depth_width == width && depth_height == height &&
        (depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT || depth_format == VK_FORMAT_D32_SFLOAT) &&
        MakeDepth(gpu.depths[index], width, height, depth_format)) {
        // `depth` is in TRANSFER_SRC_OPTIMAL and stays so
        GpuImage& copy = gpu.depths[index];
        DepthBarrier(cmd, copy.image, depth_format, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        region.extent = {width, height, 1};
        VKF.vkCmdCopyImage(cmd, depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        DepthBarrier(cmd, copy.image, depth_format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        gpu.depth_ok[index] = true;
    }
    gpu.scene_ready = int(index);
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("VR: the HUD drawn apart (display buffer %ux%u, format %d)\n", width, height, int(format));
    }
}

// The other eye (`other`) from the frame's picture and depth: the camera moved by the eye distance along its own x
// axis (to the right for the right eye). A point at `distance` moves by -b * x_scale / distance in NDC, and
// 1 / distance = (depth + z22) / z32 (reversed depth), so k = -b * x_scale / z32 * width / 2 pixels per unit.
// `out`: the picture seen from `b` metres to the side (right positive); holes from `last` (that eye's last picture),
// or from the background beside them when there is none.
bool Reproject(VkCommandBuffer cmd, Gpu::FramePicture& entry, GpuImage& depth, GpuImage& out, float b,
               GpuImage* last_picture) {
    const bool own = NowUs() - eye_fov_us.load() <= 2000000;
    const float x_scale = own ? eye_x.load() : cockpit_x.load(), z22 = own ? eye_z22.load() : cockpit_z22.load(),
                z32 = own ? eye_z32.load() : cockpit_z32.load();
    const uint32_t w = entry.width, h = entry.height;
    if (!gpu.reproject_pipeline || x_scale <= 0.1f || z32 <= 0.0f ||
        !MakeImage(out, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        !MakeImage(gpu.hits, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_FORMAT_R32_UINT)) {
        return false;
    }
    GpuImage& last = last_picture ? *last_picture : entry.picture;
    const bool have_last = last_picture && last.view && last.width == w && last.height == h;
    const float k = -b * x_scale / z32 * float(w) * 0.5f;
    Barrier(cmd, entry.picture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (have_last) {
        Barrier(cmd, last.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    Barrier(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_SHADER_WRITE_BIT);
    Barrier(cmd, gpu.hits.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VKF.vkCmdClearColorImage(cmd, gpu.hits.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    Barrier(cmd, gpu.hits.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    VkDescriptorImageInfo infos[5] = {{VK_NULL_HANDLE, depth.sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {VK_NULL_HANDLE, entry.picture.view, VK_IMAGE_LAYOUT_GENERAL},
                                      {VK_NULL_HANDLE, have_last ? last.view : entry.picture.view,
                                       VK_IMAGE_LAYOUT_GENERAL},
                                      {VK_NULL_HANDLE, gpu.hits.view, VK_IMAGE_LAYOUT_GENERAL},
                                      {VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.reproject_pipeline);
    VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.reproject_layout, 0, 5, writes);
    for (int pass = 0; pass < 3; ++pass) {
        const ReprojectPush push{{float(w), float(h)}, k, z22, pass, have_last ? 1 : 0};
        VKF.vkCmdPushConstants(cmd, gpu.reproject_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        VKF.vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
        ComputeBarrier(cmd);
    }
    Barrier(cmd, entry.picture.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    if (have_last) {
        Barrier(cmd, last.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    Barrier(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("VR: eyes from depth (%ux%u, %.1f pixels at 1 m)\n", w, h, -b * x_scale * float(w) * 0.5f);
    }
    return true;
}

void QueueDump(VkCommandBuffer cmd, VkImage image, uint32_t width, uint32_t height, const std::string& path, bool png);

// DLSS capture: the files of earlier dumps whose copies are done; a copy of this picture (in TRANSFER_SRC) if asked.
void DumpPictures(VkCommandBuffer cmd, const GpuImage& picture, uint32_t width, uint32_t height, int eye) {
    for (auto it = picture_dumps.begin(); it != picture_dumps.end();) {
        if (--it->wait > 0) {
            ++it;
            continue;
        }
        void* data = nullptr;
        if (VKF.vkMapMemory(gpu.device, it->memory, 0, it->size, 0, &data) == VK_SUCCESS) {
            size_t png_size = 0;
            void* png = it->png ? tdefl_write_image_to_png_file_in_memory_ex(data, int(it->width), int(it->height), 4,
                                                                             &png_size, 3, MZ_FALSE)
                                : nullptr;
            if (FILE* f = std::fopen(it->path.c_str(), "wb")) {
                if (png) {
                    std::fwrite(png, 1, png_size, f);
                } else {
                    std::fwrite(data, 1, size_t(it->size), f);
                }
                std::fclose(f);
                if (it->png) {
                    std::printf("VR: saved %s\n", it->path.c_str());
                    std::fflush(stdout);
                }
            }
            mz_free(png);
            VKF.vkUnmapMemory(gpu.device, it->memory);
        }
        VKF.vkDestroyBuffer(gpu.device, it->buffer, nullptr);
        VKF.vkFreeMemory(gpu.device, it->memory, nullptr);
        it = picture_dumps.erase(it);
    }
    std::string path;
    {
        std::scoped_lock lock{capture_mutex};
        path = std::exchange(capture_path, {});
    }
    if (path.empty() || !cmd || !picture.image) {
        return;
    }
    char suffix[64];
    std::snprintf(suffix, sizeof suffix, "_eye%d_%ux%u_rgba8.raw", eye, width, height);
    QueueDump(cmd, picture.image, width, height, path + suffix, false);
}

// A copy of `image` (RGBA8, TRANSFER_SRC_OPTIMAL) written to `path` a few frames later (DumpPictures).
void QueueDump(VkCommandBuffer cmd, VkImage image, uint32_t width, uint32_t height, const std::string& path, bool png) {
    PictureDump dump;
    dump.size = VkDeviceSize(width) * height * 4;
    dump.path = path;
    dump.wait = 8;
    dump.width = width, dump.height = height;
    dump.png = png;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = dump.size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (VKF.vkCreateBuffer(gpu.device, &bi, nullptr, &dump.buffer) != VK_SUCCESS) {
        return;
    }
    VkMemoryRequirements req;
    VKF.vkGetBufferMemoryRequirements(gpu.device, dump.buffer, &req);
    VkPhysicalDeviceMemoryProperties props;
    VKF.vkGetPhysicalDeviceMemoryProperties(gpu.physical, &props);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i) {
        if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
        }
    }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || VKF.vkAllocateMemory(gpu.device, &ai, nullptr, &dump.memory) != VK_SUCCESS) {
        VKF.vkDestroyBuffer(gpu.device, dump.buffer, nullptr);
        return;
    }
    VKF.vkBindBufferMemory(gpu.device, dump.buffer, dump.memory, 0);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    VKF.vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dump.buffer, 1, &region);
    picture_dumps.push_back(std::move(dump));
}

// The window's picture (settings.window): 16:9 from one eye's frames, the other eye's showing the last one again
// (vr_window.comp; `mode` its mode). When the game's canvas has the frame's own shape (the full HUD sizes in the car:
// nothing to stretch back) the window is 16:9 all the same, the canvas whole over the scene's band (fit); before, the
// monitor showed the eye's nearly square frame between black bars.
VkImageView WindowPicture(VkCommandBuffer cmd, VkImageView canvas, VkImageView scene, int mode, bool encode,
                          uint32_t width, uint32_t height, const FrameCamera& camera, uint32_t* window_width,
                          uint32_t* window_height) {
    const float game = GameAspect(), render = RenderAspect();
    if (!settings.window || !gpu.window_pipeline || !canvas || !scene || !game || !render) {
        return VK_NULL_HANDLE;
    }
    const bool fit = game < render * 1.05f;
    const float aspect = fit ? 16.0f / 9.0f : game;
    if (float(width) / float(height) * 1.05f > aspect) {
        return VK_NULL_HANDLE; // the frame is about as wide as the window would be already
    }
    const uint32_t band = std::min(height, uint32_t(float(width) / aspect + 0.5f)) & ~1u;
    const VkImage before = gpu.window.image;
    if (!band || !MakeImage(gpu.window, width, band, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_FORMAT_R8G8B8A8_UNORM, true)) {
        return VK_NULL_HANDLE;
    }
    if (gpu.window.image != before) {
        gpu.window_valid = false;
    }
    const VkImageView window_view =
        SampleView(gpu.window, encode ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM);
    if (!window_view) {
        return VK_NULL_HANDLE;
    }
    if (!gpu.window_valid || !camera.found || camera.eye < 0 || camera.eye == settings.window_eye) {
        Barrier(cmd, gpu.window.image, gpu.window_valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        VkDescriptorImageInfo infos[3] = {{VK_NULL_HANDLE, canvas, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                          {VK_NULL_HANDLE, scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                          {VK_NULL_HANDLE, gpu.window.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            writes[i].pImageInfo = &infos[i];
        }
        const WindowPush push{{float(width), float(band)}, {float(width), float(height)}, float((height - band) / 2),
                              encode ? 1.0f : 0.0f, float(mode), fit ? 1.0f : 0.0f};
        VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.window_pipeline);
        VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.window_layout, 0, 3, writes);
        VKF.vkCmdPushConstants(cmd, gpu.window_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        VKF.vkCmdDispatch(cmd, (width + 7) / 8, (band + 7) / 8, 1);
        Barrier(cmd, gpu.window.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        gpu.window_valid = true;
        static uint32_t told = 0;
        if (const uint32_t key = (width << 16) ^ (band << 1) ^ (fit ? 1u : 0u); key != told) {
            told = key;
            std::printf("VR: the window shows the %s eye at %ux%u%s (vr.ini window = 0: every frame)\n",
                        settings.window_eye == 0 ? "left" : "right", width, band,
                        fit ? ", the game's canvas whole over it" : ", the game's canvas stretched back to 16:9");
        }
    }
    if (window_width) *window_width = width;
    if (window_height) *window_height = band;
    return window_view;
}

// Multiview, resample: `eye`'s picture at the runtime's own angles for it (with the edge margin; `fov` gets them) and
// at the pixels per degree of the size it asks for, from its scene (`scene_view`, `width` x `height`, drawn with
// SymmetricFov). RGBA8 holding sRGB values, TRANSFER_SRC_OPTIMAL, as ScenePicture's.
bool ScaleGlow(VkCommandBuffer cmd, VkImageView view, uint32_t width, uint32_t height, uint32_t layers, float scale) {
    if (!gpu.glow_pipeline) {
        return false;
    }
    const VkDescriptorImageInfo info{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &info;
    const GlowPush push{{width, height}, scale, 0.0f};
    VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.glow_pipeline);
    VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.glow_layout, 0, 1, &write);
    VKF.vkCmdPushConstants(cmd, gpu.glow_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    VKF.vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, layers);
    return true;
}

bool SmaaOn() {
    const int key = smaa_key.load(std::memory_order_relaxed);
    return gpu.smaa_pipeline[0] && gpu.smaa_pipeline[1] && gpu.smaa_pipeline[2] && (key < 0 ? settings.smaa : key != 0);
}

// SMAA's area and search tables, recorded into `cmd` once (the host copy stays: the GPU reads it later).
bool SmaaTables(VkCommandBuffer cmd) {
    if (gpu.smaa_tables) {
        return true;
    }
    if (!MakeImage(gpu.smaa_area, AREATEX_WIDTH, AREATEX_HEIGHT,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_FORMAT_R8G8_UNORM) ||
        !MakeImage(gpu.smaa_search, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_FORMAT_R8_UNORM) ||
        !SampleView(gpu.smaa_area, VK_FORMAT_R8G8_UNORM) || !SampleView(gpu.smaa_search, VK_FORMAT_R8_UNORM)) {
        return false;
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = AREATEX_SIZE + SEARCHTEX_SIZE;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (VKF.vkCreateBuffer(gpu.device, &bi, nullptr, &gpu.smaa_staging) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    VKF.vkGetBufferMemoryRequirements(gpu.device, gpu.smaa_staging, &req);
    VkPhysicalDeviceMemoryProperties props;
    VKF.vkGetPhysicalDeviceMemoryProperties(gpu.physical, &props);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i) {
        if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
        }
    }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* data = nullptr;
    if (type == UINT32_MAX || VKF.vkAllocateMemory(gpu.device, &ai, nullptr, &gpu.smaa_staging_memory) != VK_SUCCESS) {
        VKF.vkDestroyBuffer(gpu.device, gpu.smaa_staging, nullptr);
        gpu.smaa_staging = VK_NULL_HANDLE;
        return false;
    }
    VKF.vkBindBufferMemory(gpu.device, gpu.smaa_staging, gpu.smaa_staging_memory, 0);
    if (VKF.vkMapMemory(gpu.device, gpu.smaa_staging_memory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS) {
        return false;
    }
    std::memcpy(data, areaTexBytes, AREATEX_SIZE);
    std::memcpy(static_cast<uint8_t*>(data) + AREATEX_SIZE, searchTexBytes, SEARCHTEX_SIZE);
    VKF.vkUnmapMemory(gpu.device, gpu.smaa_staging_memory);
    const struct {
        GpuImage& img;
        VkDeviceSize offset;
    } tables[2] = {{gpu.smaa_area, 0}, {gpu.smaa_search, AREATEX_SIZE}};
    for (const auto& t : tables) {
        Barrier(cmd, t.img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.bufferOffset = t.offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {t.img.width, t.img.height, 1};
        VKF.vkCmdCopyBufferToImage(cmd, gpu.smaa_staging, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                   &region);
        Barrier(cmd, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    gpu.smaa_tables = true;
    return true;
}

// Multiview: SMAA 1x on an eye's scene (`scene_view`, sampled, SHADER_READ_ONLY_OPTIMAL; `encode`: the view decodes
// sRGB) into gpu.smaa_out[eye]. Its sampled view, of the scene's kind (sRGB or not, SHADER_READ_ONLY_OPTIMAL), takes
// the scene's place; null when SMAA is off or could not be made.
VkImageView SmaaPicture(VkCommandBuffer cmd, VkImageView scene_view, bool encode, uint32_t width, uint32_t height,
                        int eye) {
    if (!SmaaOn() || !SmaaTables(cmd)) {
        return VK_NULL_HANDLE;
    }
    constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    GpuImage& out = gpu.smaa_out[eye];
    if (!MakeImage(gpu.smaa_edges, width, height, usage) || !MakeImage(gpu.smaa_weights, width, height, usage) ||
        !MakeImage(out, width, height, usage, VK_FORMAT_R8G8B8A8_UNORM, true)) {
        return VK_NULL_HANDLE;
    }
    const VkImageView edges = SampleView(gpu.smaa_edges, VK_FORMAT_R8G8B8A8_UNORM);
    const VkImageView weights = SampleView(gpu.smaa_weights, VK_FORMAT_R8G8B8A8_UNORM);
    const VkImageView result = SampleView(out, encode ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM);
    if (!edges || !weights || !result) {
        return VK_NULL_HANDLE;
    }
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("VR: SMAA on each eye at %ux%u (High preset; the \\ key)\n", width, height);
        std::fflush(stdout);
    }
    SmaaPush push{};
    push.rt_metrics[0] = 1.0f / float(width), push.rt_metrics[1] = 1.0f / float(height);
    push.rt_metrics[2] = float(width), push.rt_metrics[3] = float(height);
    push.encode = encode ? 1.0f : 0.0f;
    const auto sampled = [](uint32_t binding, VkImageView view, VkDescriptorImageInfo& info) {
        info = {gpu.smaa_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &info;
        return w;
    };
    // One pass: its inputs (binding, view), then `target` written (GENERAL), left SHADER_READ_ONLY_OPTIMAL.
    const auto pass = [&](int index, std::initializer_list<std::pair<uint32_t, VkImageView>> inputs, GpuImage& target) {
        Barrier(cmd, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_SHADER_WRITE_BIT);
        VkDescriptorImageInfo infos[5]{};
        VkWriteDescriptorSet writes[5]{};
        uint32_t n = 0;
        for (const auto& [binding, view] : inputs) {
            writes[n] = sampled(binding, view, infos[n]);
            ++n;
        }
        infos[n] = {VK_NULL_HANDLE, target.view, VK_IMAGE_LAYOUT_GENERAL};
        writes[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[n].dstBinding = 5;
        writes[n].descriptorCount = 1;
        writes[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[n].pImageInfo = &infos[n];
        ++n;
        VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.smaa_pipeline[index]);
        VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.smaa_layout, 0, n, writes);
        VKF.vkCmdPushConstants(cmd, gpu.smaa_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        VKF.vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
        Barrier(cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    };
    pass(0, {{0, scene_view}}, gpu.smaa_edges);
    pass(1, {{1, edges}, {2, gpu.smaa_area.sample_view}, {3, gpu.smaa_search.sample_view}}, gpu.smaa_weights);
    pass(2, {{0, scene_view}, {4, weights}}, out);
    return result;
}

bool ResampledPicture(VkCommandBuffer cmd, VkImageView scene_view, GpuImage& out, bool encode, uint32_t width,
                      uint32_t height, int eye, XrFovf& fov, const GpuImage* direct = nullptr) {
    if (!settings.resample || resample_key_off.load() || !gpu.resample_pipeline || !settings.runtime_fov ||
        !runtime_eye_known.load() || !st.recommended_width || !st.recommended_height) {
        return false;
    }
    XrFovf drawn, raw;
    {
        std::scoped_lock lock{runtime_eye_mutex};
        drawn = runtime_eye_fov[eye], fov = runtime_eye_exact[eye], raw = runtime_eye_raw[eye];
    }
    // tangents: the scene from -sx to sx (left to right) and sy to -sy (top to bottom)
    const float sx = std::tan(drawn.angleRight), sy = std::tan(drawn.angleUp);
    const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
    const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
    const float raw_x = std::tan(raw.angleRight) - std::tan(raw.angleLeft);
    const float raw_y = std::tan(raw.angleUp) - std::tan(raw.angleDown);
    if (sx <= 0.0f || sy <= 0.0f || r <= l || u <= d || raw_x <= 0.0f || raw_y <= 0.0f) {
        return false;
    }
    // the runtime's pixels per tangent, over the angles shown (wider with the edge margin)
    uint32_t w = uint32_t(std::lround(float(st.recommended_width) * (r - l) / raw_x));
    uint32_t h = uint32_t(std::lround(float(st.recommended_height) * (u - d) / raw_y));
    if (w < 64 || h < 64 || w > 16384 || h > 16384) {
        return false;
    }
    const float shown_w = float(width) * (r - l) / (2.0f * sx), shown_h = float(height) * (u - d) / (2.0f * sy);
    float scale_x = shown_w / float(w), scale_y = shown_h / float(h);
    float offset_x = (l + sx) / (2.0f * sx) * float(width), offset_y = (sy - u) / (2.0f * sy) * float(height);
    // drawn at the runtime's pixels per degree (the Auto headset picture): its own pixels as they are, at their angles.
    // Supersampled (more pixels than the runtime's) the same, unless vr.ini resample_kernel asks for our filter: the
    // runtime takes the big picture to the headset in one step, as with other games
    const bool supersampled = scale_x > 1.01f && scale_y > 1.01f && ResampleKernel() == 0;
    const bool whole = supersampled || (std::fabs(scale_x - 1.0f) < 0.01f && std::fabs(scale_y - 1.0f) < 0.01f);
    const float scale_x_drawn = scale_x, scale_y_drawn = scale_y;
    if (whole) {
        const int32_t x0 = std::clamp(int32_t(std::lround(offset_x)), 0, int32_t(width) - 64);
        const int32_t y0 = std::clamp(int32_t(std::lround(offset_y)), 0, int32_t(height) - 64);
        w = std::min(uint32_t(std::lround(shown_w)), width - uint32_t(x0));
        h = std::min(uint32_t(std::lround(shown_h)), height - uint32_t(y0));
        fov.angleLeft = std::atan(-sx + 2.0f * sx * float(x0) / float(width));
        fov.angleRight = std::atan(-sx + 2.0f * sx * float(x0 + int32_t(w)) / float(width));
        fov.angleUp = std::atan(sy - 2.0f * sy * float(y0) / float(height));
        fov.angleDown = std::atan(sy - 2.0f * sy * float(y0 + int32_t(h)) / float(height));
        scale_x = scale_y = 1.0f;
        offset_x = float(x0), offset_y = float(y0);
    }
    if (!MakeImage(out, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return false;
    }
    static uint32_t logged[5]{};
    if (logged[0] != w || logged[1] != h || logged[2] != width || logged[3] != height || logged[4] != uint32_t(whole)) {
        logged[0] = w, logged[1] = h, logged[2] = width, logged[3] = height, logged[4] = uint32_t(whole);
        if (supersampled) {
            std::printf("VR: each eye goes to the runtime at %ux%u, the drawn pixels of its angles as they are (the "
                        "drawn %ux%u, supersampled %.2fx across, %.2fx down: the runtime brings it to the headset; "
                        "resample, the / key; Shift and / our filters)\n",
                        w, h, width, height, scale_x_drawn, scale_y_drawn);
        } else if (whole) {
            std::printf("VR: each eye goes to the runtime at %ux%u, pixel for pixel (the drawn %ux%u has the runtime's "
                        "own pixels per degree; resample, the / key)\n",
                        w, h, width, height);
        } else {
            std::printf("VR: each eye goes to the runtime at %ux%u, its own pixels per degree (the drawn %ux%u has "
                        "%.0fx%.0f of them: %s %.2fx across, %.2fx down; resample, the / key)\n",
                        w, h, width, height, shown_w, shown_h, shown_w >= float(w) ? "supersampled" : "stretched",
                        shown_w / float(w), shown_h / float(h));
        }
        std::fflush(stdout);
    }
    // Pixel for pixel from an RGBA8 picture (the SMAA result, alpha 1, SHADER_READ_ONLY_OPTIMAL, left so):
    // its bytes are the picture already, so the part shown is copied, no shader pass (vr.ini eye_copy = 0: the shader)
    if (whole && direct && direct->image && settings.eye_copy && direct->width == width && direct->height == height &&
        (direct->format == VK_FORMAT_R8G8B8A8_UNORM || direct->format == VK_FORMAT_R8G8B8A8_SRGB)) {
        Barrier(cmd, direct->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        Barrier(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.srcOffset = {int32_t(std::lround(offset_x)), int32_t(std::lround(offset_y)), 0};
        region.extent = {w, h, 1};
        VKF.vkCmdCopyImage(cmd, direct->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        Barrier(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        Barrier(cmd, direct->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
        return true;
    }
    Barrier(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_SHADER_WRITE_BIT);
    VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, scene_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    ResamplePush push{};
    push.size[0] = float(w), push.size[1] = float(h);
    push.scene_size[0] = float(width), push.scene_size[1] = float(height);
    push.scale[0] = scale_x, push.scale[1] = scale_y;
    push.offset[0] = offset_x, push.offset[1] = offset_y;
    push.encode = encode ? 1.0f : 0.0f;
    push.power = 1.0f, push.contrast = 1.0f, push.brightness = 0.0f;
    const int kernel = std::clamp(ResampleKernel(), 1, kKernels - 1); // 0 never resamples (whole above)
    push.lobes = kKernelLobes[kernel], push.widen = kKernelWiden[kernel];
    VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.resample_pipeline);
    VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.resample_layout, 0, 2, writes);
    VKF.vkCmdPushConstants(cmd, gpu.resample_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    VKF.vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
    Barrier(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT);
    return true;
}

// Multiview: an eye's picture (RGBA8 holding sRGB values, TRANSFER_SRC_OPTIMAL) from its scene (`scene_view`, sampled).
bool ScenePicture(VkCommandBuffer cmd, VkImageView scene_view, GpuImage& out, bool encode, uint32_t width,
                  uint32_t height) {
    if (!MakeImage(out, width, height, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    Barrier(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_SHADER_WRITE_BIT);
    VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, scene_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    const CopyPush push{{float(width), float(height)}, encode ? 1.0f : 0.0f};
    VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.copy_pipeline);
    VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.copy_layout, 0, 2, writes);
    VKF.vkCmdPushConstants(cmd, gpu.copy_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    VKF.vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
    Barrier(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT);
    return true;
}

VkImageView NoteFrame(VkCommandBuffer cmd, VkImage frame, VkImageView display_view, VkImageView alpha_view,
                      VkFormat display_format, uint32_t display_width, uint32_t display_height,
                      uint32_t* window_width, uint32_t* window_height, bool* vr_captured, bool skip_window) {
    if (vr_captured) {
        *vr_captured = false;
    }
    if (!Active()) {
        return VK_NULL_HANDLE;
    }
    FrameCamera camera;
    {
        std::scoped_lock lock{camera_mutex};
        camera = camera_now;
        camera_now = {};
    }
    std::scoped_lock lock{gpu.mutex};
    Gpu::FramePicture* entry = nullptr;
    for (auto& e : gpu.pictures) {
        if (e.frame == frame) entry = &e;
    }
    const int scene_index = std::exchange(gpu.scene_ready, -1);
    if (display_view) {
        last_display_format = display_format;
    }
    if (!st.running || !display_view || !display_width || !display_height) {
        if (entry) entry->valid = false;
        return VK_NULL_HANDLE;
    }
    if (!entry) {
        entry = &gpu.pictures[0];
        for (auto& e : gpu.pictures) {
            if (e.last_use < entry->last_use) entry = &e;
        }
        entry->frame = frame;
    }
    entry->last_use = ++gpu.picture_uses;
    entry->valid = false;
    entry->split = false;
    entry->reprojected = false;
    entry->both = false;
    entry->resampled = false;
    if (!MakeImage(entry->picture, display_width, display_height,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return VK_NULL_HANDLE;
    }
    const VkFormat f = display_format;
    const bool encode = f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    GpuImage* const scene = scene_index >= 0 ? &gpu.scenes[scene_index] : nullptr;
    if (scene && alpha_view && scene->width == display_width && scene->height == display_height &&
        MakeImage(entry->hud, display_width, display_height, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
        MakeImage(entry->whole, display_width, display_height,
                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                  VK_FORMAT_R8G8B8A8_UNORM, true)) {
        // the HUD drawn apart: the scene, the HUD and both together, from one pass
        VkImageView scene_view = SampleView(*scene, display_format);
        if (scene_view && camera.found && !Vulkan::Vr::Multiview::Enabled() && SmaaOn()) {
            // AFR: SMAA on this frame's eye before the HUD is put apart (true stereo does both eyes below)
            if (const VkImageView smaa = SmaaPicture(cmd, scene_view, encode, display_width, display_height, 0)) {
                scene_view = smaa;
            }
        }
        const VkImageView whole_view = SampleView(entry->whole, encode ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM);
        if (scene_view && whole_view) {
            for (GpuImage* img : {&entry->picture, &entry->hud, &entry->whole}) {
                Barrier(cmd, img->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            }
            VkDescriptorImageInfo infos[5] = {{VK_NULL_HANDLE, alpha_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                              {VK_NULL_HANDLE, scene_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                              {VK_NULL_HANDLE, entry->picture.view, VK_IMAGE_LAYOUT_GENERAL},
                                              {VK_NULL_HANDLE, entry->hud.view, VK_IMAGE_LAYOUT_GENERAL},
                                              {VK_NULL_HANDLE, entry->whole.view, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet writes[5]{};
            for (uint32_t i = 0; i < 5; ++i) {
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = i >= 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                writes[i].pImageInfo = &infos[i];
            }
            const CopyPush push = PicturePush(float(display_width), float(display_height), encode);
            VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.hud_pipeline);
            VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.hud_layout, 0, 5, writes);
            VKF.vkCmdPushConstants(cmd, gpu.hud_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            VKF.vkCmdDispatch(cmd, (display_width + 7) / 8, (display_height + 7) / 8, 1);
            for (GpuImage* img : {&entry->picture, &entry->hud}) {
                Barrier(cmd, img->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            }
            Barrier(cmd, entry->whole.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            entry->width = display_width, entry->height = display_height;
            entry->tagged = camera.found;
            entry->eye = camera.eye;
            entry->head = camera.head;
            std::memcpy(entry->car, camera.car, sizeof camera.car);
            entry->split = true;
            entry->valid = true;
            DumpPictures(cmd, entry->picture, display_width, display_height, camera.found ? camera.eye : -1);
            const int mode = reproject_mode.load();
            VkImageView window_scene = scene_view;
            if (Vulkan::Vr::Multiview::Enabled() && camera.found && camera.eye < 0 && gpu.right_ok[scene_index] &&
                gpu.scenes_right[scene_index].width == display_width) {
                // multiview: the left eye's scene (layer 0) and the right eye's (layer 1), both drawn this frame
                VkImageView left_view = scene_view;
                VkImageView right_view = SampleView(gpu.scenes_right[scene_index], display_format);
                bool smaa_done = false; // the eyes' views are the SMAA results (gpu.smaa_out)
                if (right_view && SmaaOn()) {
                    // SMAA on each eye's scene first (the HUD is apart): the eyes are then made from its result
                    const VkImageView left_smaa =
                        SmaaPicture(cmd, left_view, encode, display_width, display_height, 0);
                    const VkImageView right_smaa =
                        left_smaa ? SmaaPicture(cmd, right_view, encode, display_width, display_height, 1)
                                  : VK_NULL_HANDLE;
                    if (left_smaa && right_smaa) {
                        left_view = left_smaa, right_view = right_smaa;
                        smaa_done = true;
                    }
                }
                entry->resampled =
                    right_view &&
                    ResampledPicture(cmd, left_view, entry->other, encode, display_width, display_height, 0,
                                     entry->fov[0], smaa_done ? &gpu.smaa_out[0] : nullptr) &&
                    ResampledPicture(cmd, right_view, entry->right, encode, display_width, display_height, 1,
                                     entry->fov[1], smaa_done ? &gpu.smaa_out[1] : nullptr);
                entry->both = right_view && (entry->resampled ||
                                             (ScenePicture(cmd, left_view, entry->other, encode, display_width,
                                                           display_height) &&
                                              ScenePicture(cmd, right_view, entry->right, encode, display_width,
                                                           display_height)));
                if (const int left = headset_shot.load(); entry->both && left > 0) {
                    // the . key: both eyes exactly as the runtime gets them (DC_GPU_USER_DIR/headset_shots), then the
                    // left eye of the next frames raw (kHeadsetSeries in all: what moves from frame to frame)
                    headset_shot = left - 1;
                    const char* user = std::getenv("DC_GPU_USER_DIR");
                    const std::string dir = std::string(user && *user ? user : ".") + "/headset_shots";
                    static char stamp[16];
                    const int k = kHeadsetSeries - left;
                    if (k == 0) {
                        std::error_code ignored;
                        std::filesystem::create_directories(dir, ignored);
                        const std::time_t now = std::time(nullptr);
                        if (const std::tm* t = std::localtime(&now)) {
                            std::snprintf(stamp, sizeof stamp, "%02d%02d%02d", t->tm_hour, t->tm_min, t->tm_sec);
                        }
                    }
                    char name[96];
                    for (int e = 0; e < (k == 0 ? 2 : 0); ++e) {
                        const GpuImage& img = e == 0 ? entry->other : entry->right;
                        std::snprintf(name, sizeof name, "/%s_%s_%ux%u.png", stamp, e == 0 ? "left" : "right",
                                      img.width, img.height);
                        QueueDump(cmd, img.image, img.width, img.height, dir + name, true);
                    }
                    std::snprintf(name, sizeof name, "/%s_seq%d_left_%ux%u_rgba8.raw", stamp, k, entry->other.width,
                                  entry->other.height);
                    QueueDump(cmd, entry->other.image, entry->other.width, entry->other.height, dir + name, false);
                }
                if (entry->both && settings.window_eye == 1) {
                    window_scene = right_view; // key 9: the right eye on the monitor
                }
            } else if (mode == 1 && camera.found && camera.eye >= 0 && gpu.depth_ok[scene_index]) {
                const int other = 1 - camera.eye;
                entry->reprojected = Reproject(cmd, *entry, gpu.depths[scene_index], entry->other,
                                               other == 1 ? settings.ipd : -settings.ipd,
                                               gpu.eye_valid[other] ? &gpu.eye_picture[other] : nullptr);
            } else if (mode == 0 && settings.afr && camera.found && camera.eye >= 0) {
                // AFR: this frame's eye resampled to the runtime's angles and pixels, as true stereo does both
                entry->resampled = ResampledPicture(cmd, scene_view, entry->other, encode, display_width,
                                                    display_height, camera.eye, entry->fov[camera.eye]);
            } else if (mode == 2 && camera.found && camera.eye < 0 && gpu.depth_ok[scene_index]) {
                entry->both = Reproject(cmd, *entry, gpu.depths[scene_index], entry->other, -0.5f * settings.ipd,
                                        nullptr) &&
                              Reproject(cmd, *entry, gpu.depths[scene_index], entry->right, 0.5f * settings.ipd,
                                        nullptr);
            }
            if (vr_captured) {
                *vr_captured = true;
            }
            if (skip_window) {
                return VK_NULL_HANDLE;
            }
            if (const VkImageView window = WindowPicture(cmd, alpha_view, window_scene, 0, encode, display_width,
                                                         display_height, camera, window_width, window_height)) {
                return window;
            }
            return whole_view; // the window shows both together
        }
    }
    Barrier(cmd, entry->picture.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_SHADER_WRITE_BIT);
    VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, display_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {VK_NULL_HANDLE, entry->picture.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    const CopyPush push = PicturePush(float(display_width), float(display_height), encode);
    VKF.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.copy_pipeline);
    VKF.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.copy_layout, 0, 2, writes);
    VKF.vkCmdPushConstants(cmd, gpu.copy_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    VKF.vkCmdDispatch(cmd, (display_width + 7) / 8, (display_height + 7) / 8, 1);
    Barrier(cmd, entry->picture.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    entry->width = display_width, entry->height = display_height;
    entry->tagged = camera.found;
    entry->eye = camera.eye;
    entry->head = camera.head;
    std::memcpy(entry->car, camera.car, sizeof camera.car);
    entry->valid = true;
    if (vr_captured) {
        *vr_captured = true;
    }
    DumpPictures(cmd, entry->picture, display_width, display_height, camera.found ? camera.eye : -1);
    if (skip_window) {
        return VK_NULL_HANDLE;
    }
    // the window: the menus' canvas stretched back to 16:9, or a frame of the driver's view drawn whole (its band)
    return WindowPicture(cmd, display_view, display_view, camera.found ? 2 : 1, encode, display_width, display_height,
                         camera, window_width, window_height);
}

void RecordFrame(VkCommandBuffer cmd, VkImage image, uint32_t width, uint32_t height) {
    if (!Active() || st.failed) {
        return;
    }
    PollEvents();
    if (!st.running) {
        return;
    }
    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    st.frame_state = {XR_TYPE_FRAME_STATE};
    if (!Ok(xr.WaitFrame(st.session, &wait, &st.frame_state), "xrWaitFrame")) {
        return;
    }
    if (st.frame_state.predictedDisplayPeriod > 0) {
        const uint32_t hz = uint32_t(1e9 / double(st.frame_state.predictedDisplayPeriod) + 0.5);
        const uint32_t was = headset_hz.load(std::memory_order_relaxed);
        // A whole fraction of the rate is the runtime holding frames back, not the headset: SteamVR swings between
        // 120, 60, 40 and 30 Hz many times a second, and the game's limit went with it.
        const double times = hz ? double(was) / double(hz) : 0.0;
        const bool fraction = hz < was && times >= 1.9 && std::fabs(times - std::round(times)) < 0.05;
        if (hz >= 30 && hz <= 1000 && !fraction && (hz > was + 1 || hz + 1 < was)) { // a small wobble keeps the limit where it is
            headset_hz.store(hz, std::memory_order_relaxed);
            std::printf("VR: the headset runs at %u Hz: the game's frame limit follows it\n", hz);
        }
    }
    {
        std::scoped_lock lock{*g_queue_mutex};
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        if (!Ok(xr.BeginFrame(st.session, &begin), "xrBeginFrame")) {
            return;
        }
    }
    st.frame_begun = true;

    SetFieldOfView(); // each frame: the launcher's own setting is applied once the game reads the pad
    // The head now: for the game's camera (the hook) and the still screen's place.
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xr.LocateSpace(st.view, st.local, st.frame_state.predictedDisplayTime, &location)) &&
        (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        ReadKeys();
        std::scoped_lock lock{head_mutex};
        // The centre is taken where the head is tracked: the first frames after the start can hold a stand-in
        // position (0, -1, 0: the menu below the seat). A runtime that never tracks it is centred after 3 s.
        constexpr XrSpaceLocationFlags tracked =
            XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        const bool position_tracked = (location.locationFlags & tracked) == tracked;
        if (position_tracked) {
            st.untracked_us = 0;
        } else if (!st.untracked_us) {
            st.untracked_us = NowUs();
        }
        // Virtual Desktop starts with a stand-in head (0, -1, 0) it calls tracked, then the real one: a head does not
        // move 25 cm from one tracked frame to the next, so such a jump is the room moving: the centre is taken again.
        if (st.room_moved) {
            st.room_moved = false;
            st.have_centre = false;
        }
        const XrVector3f& at = location.pose.position;
        const float dx = at.x - st.last_head.x, dy = at.y - st.last_head.y, dz = at.z - st.last_head.z;
        if (st.have_centre && position_tracked && st.last_head_us && NowUs() - st.last_head_us < 1000000 &&
            dx * dx + dy * dy + dz * dz > 0.25f * 0.25f) {
            st.have_centre = false;
            std::printf("VR: the head jumped %.2f m (the runtime's room moved: recentring)\n",
                        std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        if (position_tracked) {
            st.last_head = at;
            st.last_head_us = NowUs();
        }
        if (!st.have_centre && (position_tracked || NowUs() - st.untracked_us > 3000000)) {
            st.centre_yaw = Yaw(location.pose.orientation);
            st.centre_position = location.pose.position;
            st.have_centre = true;
            std::printf("VR: recentred (the head at %.2f, %.2f, %.2f m in the room%s)\n", location.pose.position.x,
                        location.pose.position.y, location.pose.position.z,
                        position_tracked ? "" : "; its position not tracked for 3 s");
        }
        head_now = location.pose;
        head_now_valid = true;
    }
    // The runtime's own eyes (their fields of view and places): logged when they change, for comparing runtimes.
    static long long views_us = 0;
    if (xr.LocateViews && NowUs() - views_us > 1000000) {
        views_us = NowUs();
        XrViewLocateInfo view_info{XR_TYPE_VIEW_LOCATE_INFO};
        view_info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        view_info.displayTime = st.frame_state.predictedDisplayTime;
        view_info.space = st.local;
        XrViewState view_state{XR_TYPE_VIEW_STATE};
        uint32_t count = 0;
        XrView located[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        if (XR_SUCCEEDED(xr.LocateViews(st.session, &view_info, &view_state, 2, &count, located)) && count == 2) {
            st.eyes[0] = located[0], st.eyes[1] = located[1];
            {
                std::scoped_lock lock{runtime_eye_mutex};
                // edge_margin: wider on every side (drawn and stated)
                const auto widen = WidenFov;
                runtime_eye_fov[0] = SymmetricFov(widen(located[0].fov));
                runtime_eye_fov[1] = SymmetricFov(widen(located[1].fov));
                runtime_eye_exact[0] = widen(located[0].fov), runtime_eye_exact[1] = widen(located[1].fov);
                runtime_eye_raw[0] = located[0].fov, runtime_eye_raw[1] = located[1].fov;
            }
            runtime_eye_known = located[0].fov.angleRight > located[0].fov.angleLeft;
            const XrVector3f a = located[0].pose.position, b = located[1].pose.position;
            const float dist = std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
            const float now[6] = {located[0].fov.angleLeft, located[0].fov.angleRight, located[1].fov.angleLeft,
                                  located[1].fov.angleRight, dist, located[0].fov.angleUp};
            bool changed = false;
            for (int i = 0; i < 6; ++i) changed |= std::fabs(now[i] - st.logged_eyes[i]) > (i == 4 ? 0.001f : 0.01f);
            if (!settings.ipd_set && dist > 0.045f && dist < 0.085f) {
                settings.ipd = dist; // the runtime's eye distance (the headset's own setting)
            }
            if (changed) {
                std::copy(now, now + 6, st.logged_eyes);
                const XrFovf seen[2] = {located[0].fov, located[1].fov};
                SaveEyes(seen); // for the next start's Auto headset picture
                const float d = 180.0f / Pi;
                std::printf("VR: the runtime's eyes: left %.1f/%.1f/%.1f/%.1f, right %.1f/%.1f/%.1f/%.1f degrees "
                            "(left/right/up/down), %.1f mm apart; our picture: %.1f degrees each side, eyes %.1f mm "
                            "apart\n",
                            located[0].fov.angleLeft * d, located[0].fov.angleRight * d, located[0].fov.angleUp * d,
                            located[0].fov.angleDown * d, located[1].fov.angleLeft * d, located[1].fov.angleRight * d,
                            located[1].fov.angleUp * d, located[1].fov.angleDown * d, dist * 1000.0f,
                            cockpit_x.load() > 0.1f ? std::atan(1.0f / cockpit_x.load()) * d : 0.0f,
                            settings.ipd * 1000.0f);
                if (settings.edge_margin > 0.0f || settings.edge_margin_v > 0.0f) {
                    std::printf("VR: the eyes drawn %.1f degrees wider to each side, %.1f up and down (vr.ini "
                                "edge_margin, edge_margin_v)\n",
                                settings.edge_margin, settings.edge_margin_v);
                }
            }
        }
    }

    // The frame's picture at the output resolution (the window's picture when there is none, or when the display
    // buffer is smaller than the window: loading screens).
    VkImage source = image;
    const Gpu::FramePicture* made = nullptr;
    {
        std::scoped_lock lock{gpu.mutex}; // the entry stays until this frame is presented and made again
        for (const auto& e : gpu.pictures) {
            // (an eye-shaped picture can be narrower than the window: 2496x2688 on a 2560x1440 monitor)
            if (e.frame == image && e.valid && (e.tagged || MirrorOff() || e.width >= width || e.height >= height)) {
                made = &e;
                source = e.picture.image;
                width = e.width, height = e.height;
            }
        }
    }
    // The cockpit while the frames are the driver's head camera's (tagged): the hook also runs while another camera
    // draws (the fly-by before a race, the car already on the track), whose frames go to the still screen.
    const long long now_us = NowUs();
    if (made && made->tagged) {
        st.tagged_us = now_us;
    }
    const bool cockpit = (Cockpit() || VehicleView()) && now_us - st.tagged_us <= 300000;
    st.cockpit_now = cockpit;
    if (made && made->split && !cockpit) {
        // a still screen: the scene and the HUD together (the window has read it)
        source = made->whole.image;
        Barrier(cmd, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (made && made->split && cockpit && st.frame_state.shouldRender &&
        EnsureSwapchain(st.hud_swapchain, st.hud_width, st.hud_height, st.hud_images, made->width, made->height)) {
        // the HUD's panel
        uint32_t hud_index = 0;
        XrSwapchainImageAcquireInfo hud_acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo hud_wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        hud_wait.timeout = 100000000; // 100 ms
        bool hud_ready;
        {
            std::scoped_lock lock{*g_queue_mutex}; // the runtime may submit to the game's queue (EnsureSwapchain)
            hud_ready = Ok(xr.AcquireSwapchainImage(st.hud_swapchain, &hud_acquire, &hud_index),
                           "xrAcquireSwapchainImage") &&
                        Ok(xr.WaitSwapchainImage(st.hud_swapchain, &hud_wait), "xrWaitSwapchainImage");
        }
        if (hud_ready) {
            st.hud_acquired = true;
            const VkImage target = st.hud_images[hud_index].image;
            Barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT);
            Copy(cmd, made->hud.image, target, made->width, made->height, 0);
            Barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
            st.hud_us = NowUs();
        }
    }
    const int eye = settings.afr && cockpit && made && made->tagged ? made->eye : -1;
    // resampled eyes: the swapchain at their size
    const bool resampled = cockpit && made && made->tagged && made->both && made->resampled &&
                           made->other.width == made->right.width && made->other.height == made->right.height;
    // AFR: this frame's eye resampled (the swapchain and both eyes' pictures at its size)
    const bool afr_resampled = eye >= 0 && made->resampled && !made->both && !made->reprojected &&
                               made->other.width && made->other.height;
    if (resampled || afr_resampled) {
        width = made->other.width, height = made->other.height;
    }
    if (!st.frame_state.shouldRender ||
        !EnsureSwapchain(st.swapchain, st.swapchain_width, st.swapchain_height, st.images,
                         settings.afr ? width * 2 : width, height)) {
        return;
    }
    uint32_t index = 0;
    {
        std::scoped_lock lock{*g_queue_mutex}; // the runtime may submit to the game's queue (EnsureSwapchain)
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (!Ok(xr.AcquireSwapchainImage(st.swapchain, &acquire, &index), "xrAcquireSwapchainImage")) {
            return;
        }
        XrSwapchainImageWaitInfo image_wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        image_wait.timeout = 100000000; // 100 ms
        if (!Ok(xr.WaitSwapchainImage(st.swapchain, &image_wait), "xrWaitSwapchainImage")) {
            return;
        }
    }
    st.image_acquired = true;
    st.width = width;
    st.height = height;
    st.frame_tagged = cockpit && made && made->tagged;
    st.frame_eye = st.frame_tagged ? made->eye : -1;
    if (st.frame_tagged) {
        st.frame_pose = made->head;
        std::memcpy(st.frame_car, made->car, sizeof st.frame_car);
    }
    if (eye >= 0) {
        // the frame's picture becomes its eye's
        GpuImage& pic = gpu.eye_picture[eye];
        if (pic.width != width || pic.height != height) {
            gpu.eye_valid[0] = gpu.eye_valid[1] = false;
        }
        if (MakeImage(pic, width, height,
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) {
            Barrier(cmd, pic.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            Copy(cmd, afr_resampled ? made->other.image : source, pic.image, width, height, 0);
            Barrier(cmd, pic.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            gpu.eye_resampled[eye] = afr_resampled;
            gpu.eye_fov[eye] = made->fov[eye];
            gpu.eye_head[eye] = made->head;
            std::memcpy(gpu.eye_car[eye], made->car, sizeof made->car);
            gpu.eye_valid[eye] = true;
        }
    }
    const VkImage target = st.images[index].image;
    Barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    const bool both = cockpit && made && made->tagged && made->both && made->other.width == width &&
                      made->right.width == width;
    // mode 2 draws from the middle: no eye's last picture is current
    st.afr_frame = settings.afr && cockpit &&
                   (both || ((gpu.eye_valid[0] || gpu.eye_valid[1]) && reproject_mode.load() != 2));
    st.reproject_frame = st.afr_frame && ((eye >= 0 && made->reprojected && made->other.width == width) || both);
    st.resampled_frame = both && resampled;
    if (st.resampled_frame) {
        st.resampled_fov[0] = made->fov[0], st.resampled_fov[1] = made->fov[1];
    }
    if (both) {
        // both eyes made from this frame, drawn between them
        Copy(cmd, made->other.image, target, width, height, 0);
        Copy(cmd, made->right.image, target, width, height, int32_t(width));
    } else if (st.reproject_frame) {
        // both eyes of this frame: its own picture and the other eye made from it
        Copy(cmd, gpu.eye_picture[eye].image, target, width, height, int32_t(eye * width));
        Copy(cmd, made->other.image, target, width, height, int32_t((1 - eye) * width));
    } else if (st.afr_frame) {
        // each eye's last picture in its half (the other eye's until both have one)
        for (int e = 0; e < 2; ++e) {
            Copy(cmd, gpu.eye_picture[gpu.eye_valid[e] ? e : 1 - e].image, target, width, height, int32_t(e * width));
        }
    } else {
        Copy(cmd, source, target, width, height, 0);
    }
    Barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
}

// The turn the world made relative to the car between two frames (`from`, `to`: the car's axes as rows, world),
// applied to `orientation` (LOCAL space), `amount` of it. A direction d in the world is A d in a car's own axes, so a
// picture drawn at `from` shows what is now at A_to A_from^T of it: turned by that, in the headset's axes (the car's
// X and Z flipped) about the recentred yaw.
XrQuaternionf CarTurn(const float (&from)[9], const float (&to)[9], float centre_yaw, float amount,
                      const XrQuaternionf& orientation) {
    float m[3][3];
    static const float flip[3] = {-1.0f, 1.0f, -1.0f};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            m[i][j] = flip[i] * flip[j] *
                      (to[i * 3] * from[j * 3] + to[i * 3 + 1] * from[j * 3 + 1] + to[i * 3 + 2] * from[j * 3 + 2]);
    // the matrix's quaternion (rotation of column vectors)
    Quat q;
    const float trace = m[0][0] + m[1][1] + m[2][2];
    if (trace > 0.0f) {
        const float r = std::sqrt(1.0f + trace) * 2.0f;
        q = {(m[2][1] - m[1][2]) / r, (m[0][2] - m[2][0]) / r, (m[1][0] - m[0][1]) / r, 0.25f * r};
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        const float r = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
        q = {0.25f * r, (m[0][1] + m[1][0]) / r, (m[0][2] + m[2][0]) / r, (m[2][1] - m[1][2]) / r};
    } else if (m[1][1] > m[2][2]) {
        const float r = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
        q = {(m[0][1] + m[1][0]) / r, 0.25f * r, (m[1][2] + m[2][1]) / r, (m[0][2] - m[2][0]) / r};
    } else {
        const float r = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
        q = {(m[0][2] + m[2][0]) / r, (m[1][2] + m[2][1]) / r, 0.25f * r, (m[1][0] - m[0][1]) / r};
    }
    const Quat uncentre = AxisAngle(0, 1, 0, centre_yaw * Pi / 180.0f);
    q = Mul(Mul(Conj(uncentre), q), uncentre);
    const XrQuaternionf turn = Nlerp({0, 0, 0, 1}, {q.x, q.y, q.z, q.w}, amount);
    const Quat out = Mul(ToQuat(turn), ToQuat(orientation));
    return {out.x, out.y, out.z, out.w};
}

void AfterSubmit() {
    if (!st.frame_begun) {
        return;
    }
    st.frame_begun = false;
    XrCompositionLayerProjectionView views[2]{};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad hud{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad screen{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[2] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer),
                                                     reinterpret_cast<XrCompositionLayerBaseHeader*>(&hud)};
    if (st.hud_acquired) {
        st.hud_acquired = false;
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr.ReleaseSwapchainImage(st.hud_swapchain, &release);
    }
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = st.frame_state.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    if (st.image_acquired) {
        st.image_acquired = false;
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr.ReleaseSwapchainImage(st.swapchain, &release);
        const bool cockpit = st.cockpit_now;
        if (cockpit != st.cockpit_shown) {
            st.cockpit_shown = cockpit;
            cockpit_since_us = cockpit ? NowUs() : 0;
            // Getting into the car (a race starts, a restart, another car): the player sits as they drive now, so the
            // head is recentred there, once: the first time after the start (the headset may have been on the desk
            // when the game started). Later races, restarts and cars keep the centre, as the key or this set it: the
            // head is rarely straight ahead when a race starts, and a few degrees off turns the wheel against the
            // real one.
            // auto_recentre = 2: every time (as in vr10), unless the cockpit view was left only for a moment.
            const bool every = settings.auto_recentre == 2 &&
                               (!st.cockpit_left_us || NowUs() - st.cockpit_left_us > 3000000);
            const bool first = settings.auto_recentre == 1 && !st.manual_centre && !st.auto_centred;
            if (cockpit && (every || first)) {
                std::scoped_lock lock{head_mutex};
                st.have_centre = false;
                st.auto_centred = true;
                std::printf("VR: getting into the car%s: recentring%s\n", first ? " the first time" : "",
                            first ? " (later only by the key)" : "");
            }
            if (!cockpit) {
                st.cockpit_left_us = NowUs();
            }
            std::printf("VR: %s\n", cockpit ? "driver's head camera: the head moves the view" : "still screen");
        }
        // The pose each picture is stated at: the runtime turns it from there to the head's pose now.
        XrPosef pose{};
        float tan_y = std::tan(settings.screen_vfov * 0.5f * Pi / 180.0f);
        // A still screen: the game's aspect (the full HUD sizes squeeze a 16:9 picture into the eye's shape), else the
        // picture's own shape.
        const float game_aspect = hook_installed ? GameAspect() : 0.0f;
        float tan_x = tan_y * (game_aspect ? game_aspect : float(st.width) / float(st.height));
        if (cockpit) {
            // the scene's own field of view, from its projection (the picture's shape need not be the scene's)
            // (with the runtime's eyes the cockpit's own projection is not seen: the scene hook's then; neither yet:
            // the still screen's angles, not an endless field of view)
            const float y_scale = cockpit_y.load() > 0.1f ? cockpit_y.load() : eye_y.load();
            const float x_scale = cockpit_x.load() > 0.1f ? cockpit_x.load() : eye_x.load();
            if (y_scale > 0.1f) {
                tan_y = 1.0f / y_scale;
                tan_x = x_scale > 0.1f ? 1.0f / x_scale : tan_y * float(st.width) / float(st.height);
            }
            if (st.frame_tagged) {
                pose = st.frame_pose; // the head this frame was drawn for
            } else if (!HeadAt(NowUs() - (long long)(settings.latency_ms * 1000.0f), pose)) {
                pose = head_now;
            }
            if (settings.pose_log) {
                // the head's speed between stated frames; a frame without its camera; a fast turn once a second
                static XrQuaternionf last{};
                static long long last_us = 0, fast_us = 0;
                const long long now = NowUs();
                const XrQuaternionf q = head_now.orientation;
                if (last_us && now > last_us) {
                    pose_log_speed.store(AngleDeg(last, q) / (float(now - last_us) / 1e6f));
                }
                last = q, last_us = now;
                const XrVector3f fwd = Rotate(ToQuat(q), {0.0f, 0.0f, -1.0f});
                pose_log_pitch.store(std::asin(std::clamp(fwd.y, -1.0f, 1.0f)) * 180.0f / Pi);
                if (!st.frame_tagged) {
                    PoseLog("a frame without its camera: the head of %.0f ms ago stated", double(settings.latency_ms));
                } else if (pose_log_speed.load() > 100.0f && now - fast_us > 1000000) {
                    fast_us = now;
                    PoseLog("the head turns fast; this frame stated %.1f degrees from the head now",
                            AngleDeg(pose.orientation, q));
                }
            }
        } else {
            // a still screen straight ahead of the recentred head
            const Quat q = AxisAngle(0, 1, 0, -st.centre_yaw * Pi / 180.0f);
            pose.orientation = {q.x, q.y, q.z, q.w};
            pose.position = st.centre_position;
        }
        if (settings.diag && cockpit) {
            std::scoped_lock lock{pdiag.mutex};
            const bool first = pdiag.layers++ == 0;
            pdiag.layers_tagged += st.frame_tagged;
            pdiag.layers_afr += st.afr_frame;
            Range(tan_x, pdiag.tan_x_min, pdiag.tan_x_max, first);
            Range(tan_y, pdiag.tan_y_min, pdiag.tan_y_max, first);
        }
        for (int e = 0; e < 2; ++e) {
            auto& v = views[e];
            v.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            v.pose = pose;
            v.subImage.imageRect = {{0, 0}, {int32_t(st.width), int32_t(st.height)}};
            if (st.reproject_frame) {
                // both eyes of this frame's head, ipd/2 to each side (OpenXR's x points right)
                const XrPosef& h = st.frame_pose;
                const XrVector3f side = Rotate(ToQuat(h.orientation),
                                               {e == 0 ? -settings.ipd * 0.5f : settings.ipd * 0.5f, 0, 0});
                v.pose.orientation = h.orientation;
                v.pose.position = {h.position.x + side.x, h.position.y + side.y, h.position.z + side.z};
                v.subImage.imageRect.offset.x = int32_t(e * st.width);
            } else if (st.afr_frame) {
                // this eye's last picture, at the head it was drawn for, ipd/2 to the side (OpenXR's x points right)
                const int from = gpu.eye_valid[e] ? e : 1 - e;
                const XrPosef& h = gpu.eye_head[from];
                const XrVector3f side = Rotate(ToQuat(h.orientation),
                                               {from == 0 ? -settings.ipd * 0.5f : settings.ipd * 0.5f, 0, 0});
                v.pose.orientation = h.orientation;
                v.pose.position = {h.position.x + side.x, h.position.y + side.y, h.position.z + side.z};
                if (st.turn_on && st.frame_tagged) {
                    // the world turned past the car since this picture was drawn (the headset only knows the head)
                    const float amount = settings.turn_comp > 0.0f ? settings.turn_comp : 1.0f;
                    v.pose.orientation = CarTurn(gpu.eye_car[from], st.frame_car, st.centre_yaw, amount, h.orientation);
                }
                v.subImage.imageRect.offset.x = int32_t(e * st.width);
            }
            v.fov = {-std::atan(tan_x), std::atan(tan_x), std::atan(tan_y), -std::atan(tan_y)};
            // each picture's own field of view when the eyes were drawn with the runtime's: the eye it was drawn for
            // (a picture made from another eye's keeps that eye's)
            if (cockpit && st.frame_tagged) {
                const int drawn = st.reproject_frame ? st.frame_eye : st.afr_frame ? (gpu.eye_valid[e] ? e : 1 - e) : -1;
                XrFovf own{};
                if ((st.reproject_frame || st.afr_frame) && EyeFov(drawn, own)) {
                    v.fov = own;
                    int32_t crop[4];
                    if (EyeCrop(drawn, drawn >= 0 ? drawn : e, st.width, st.height, crop, own)) {
                        v.fov = own; // just the runtime's own angles of the picture
                        v.subImage.imageRect.offset.x += crop[0];
                        v.subImage.imageRect.offset.y += crop[1];
                        v.subImage.imageRect.extent = {crop[2], crop[3]};
                    }
                }
            }
            if (cockpit && st.frame_tagged && st.afr_frame && !st.reproject_frame) {
                // AFR: an eye's picture resampled to the runtime's own angles, whole
                const int from = gpu.eye_valid[e] ? e : 1 - e;
                if (gpu.eye_resampled[from]) {
                    v.fov = gpu.eye_fov[from];
                    v.subImage.imageRect = {{int32_t(e * st.width), 0}, {int32_t(st.width), int32_t(st.height)}};
                }
            }
            if (cockpit && st.frame_tagged && st.reproject_frame && st.resampled_frame) {
                // already at the runtime's own angles, whole
                v.fov = st.resampled_fov[e];
                v.subImage.imageRect = {{int32_t(e * st.width), 0}, {int32_t(st.width), int32_t(st.height)}};
            }
            v.subImage.swapchain = st.swapchain;
        }
        layer.space = st.local;
        layer.viewCount = 2;
        layer.views = views;
        end.layerCount = 1;
        end.layers = layers;
        if (!cockpit && settings.screen_quad) {
            // a still screen: a panel screen_distance ahead of the recentred head, of the same angle
            const Quat q = AxisAngle(0, 1, 0, -st.centre_yaw * Pi / 180.0f);
            const XrVector3f ahead = Rotate(q, {0, 0, -settings.screen_distance});
            screen.space = st.local;
            screen.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            screen.subImage.swapchain = st.swapchain;
            screen.subImage.imageRect = {{0, 0}, {int32_t(st.width), int32_t(st.height)}};
            screen.pose.orientation = {q.x, q.y, q.z, q.w};
            screen.pose.position = {st.centre_position.x + ahead.x, st.centre_position.y + ahead.y,
                                    st.centre_position.z + ahead.z};
            screen.size = {2.0f * settings.screen_distance * tan_x, 2.0f * settings.screen_distance * tan_y};
            layers[0] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&screen);
        }
        if (cockpit && st.hud_swapchain && NowUs() - st.hud_us < 500000 && !hud_layer_off.load()) {
            // the HUD: a panel fixed ahead of the seat (the recentred head), level, facing the player; its last
            // picture stays up through a frame without one
            const float aspect = GameAspect() ? GameAspect() : 16.0f / 9.0f;
            const Quat q = AxisAngle(0, 1, 0, -st.centre_yaw * Pi / 180.0f);
            const XrVector3f ahead = Rotate(q, {0, settings.hud_y, -settings.hud_distance});
            hud.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT; // premultiplied
            hud.space = st.local;
            hud.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            hud.subImage.swapchain = st.hud_swapchain;
            hud.subImage.imageRect = {{0, 0}, {int32_t(st.hud_width), int32_t(st.hud_height)}};
            hud.pose.orientation = {q.x, q.y, q.z, q.w};
            hud.pose.position = {st.centre_position.x + ahead.x, st.centre_position.y + ahead.y,
                                 st.centre_position.z + ahead.z};
            hud.size = {settings.hud_width, settings.hud_width / aspect}; // the HUD's 16:9 canvas
            end.layerCount = 2;
        }
    }
    Ok(xr.EndFrame(st.session, &end), "xrEndFrame");
}

} // namespace DcVr

// The Auto headset picture (dcgpu.h): the drawn picture is SymmetricFov of each eye with the edge margin, of which the
// runtime shows its own angles; its pixels per tangent there are the recommended size's over the runtime's own angles.
extern "C" int dcgpu_vr_auto_size(uint32_t* width, uint32_t* height) {
    const char* want = std::getenv("DC_VR_AUTO_SIZE");
    if (!want || std::atoi(want) == 0 || !DcVr::StartOnce() || !st.recommended_width ||
        !st.recommended_height) {
        return 0;
    }
    float w = float(st.recommended_width), h = float(st.recommended_height);
    XrFovf eyes[2]{};
    const bool known = ReadEyes(eyes);
    if (known) {
        for (const XrFovf& raw : eyes) {
            const XrFovf drawn = SymmetricFov(WidenFov(raw));
            const float raw_x = std::tan(raw.angleRight) - std::tan(raw.angleLeft);
            const float raw_y = std::tan(raw.angleUp) - std::tan(raw.angleDown);
            if (raw_x > 0.0f && raw_y > 0.0f) {
                w = std::max(w, float(st.recommended_width) * 2.0f * std::tan(drawn.angleRight) / raw_x);
                h = std::max(h, float(st.recommended_height) * 2.0f * std::tan(drawn.angleUp) / raw_y);
            }
        }
    }
    // DC_VR_SCALE (the launcher's Headset picture scale, percent per side): above 100 supersampled (the resample
    // takes it down to the runtime's size), below it the runtime's size is stretched from a smaller picture
    int scale = 100;
    if (const char* v = std::getenv("DC_VR_SCALE"); v && *v) {
        scale = std::clamp(std::atoi(v), 50, 200);
    }
    w *= float(scale) / 100.0f, h *= float(scale) / 100.0f;
    // the game's sizes are multiples of 8
    *width = std::clamp((uint32_t(std::ceil(w)) + 7u) / 8u * 8u, 640u, 16384u);
    *height = std::clamp((uint32_t(std::ceil(h)) + 7u) / 8u * 8u, 640u, 8640u);
    if (known && scale != 100) {
        std::printf("VR: Auto headset picture at %d%%: %ux%u per eye, %.2fx per side what draws the runtime's %ux%u "
                    "pixel for pixel (the eyes of %s from vr_eyes.ini)\n",
                    scale, *width, *height, scale / 100.0, st.recommended_width, st.recommended_height,
                    st.system_name.c_str());
    } else if (known) {
        std::printf("VR: Auto headset picture: %ux%u per eye, so that the runtime's %ux%u are drawn pixel for pixel "
                    "(the eyes of %s from vr_eyes.ini)\n",
                    *width, *height, st.recommended_width, st.recommended_height,
                    st.system_name.c_str());
    } else {
        std::printf("VR: Auto headset picture: %ux%u per eye, the runtime's own size: this headset's eyes are not known "
                    "yet; from the next start the game draws the exact size (vr_eyes.ini)\n",
                    *width, *height);
    }
    std::fflush(stdout);
    return 1;
}
