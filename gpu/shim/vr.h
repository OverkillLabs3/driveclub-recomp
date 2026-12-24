// SPDX-License-Identifier: GPL-2.0-or-later
// VR (experimental, off by default): the game in an OpenXR headset. The headset moves the driver's head camera (a
// hook in the game's camera update, DriveClub 1.28), stereo comes from alternate frames (one frame drawn from the left
// eye, the next from the right), and each frame goes to its eye with the exact head pose it was drawn from. Menus and
// other cameras are a still screen in front of the player. Setup and settings: packaging/vr/README.md.
//
// On only with DC_VR=1 (the launcher's VR switch) or a vr.ini next to DriveClubGame.exe, and only once an OpenXR
// headset answers; otherwise every entry point returns at once and nothing else changes.
#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "video_core/renderer_vulkan/vk_common.h"

namespace DcVr {

/// Every queue submission of the renderer is made under this mutex; set by the presenter.
extern std::mutex* g_queue_mutex;
/// VR asked for (DC_VR or vr.ini), read once.
bool Wanted();
/// A headset session exists: the per-frame entry points have work to do.
bool Active();
/// VR: desktop monitor mirror is turned off (DC_VR_MIRROR=0, vr.ini mirror = 0, or Ctrl+M while playing).
bool MirrorOff();
/// Turns the VR picture's own SMAA on: what the game's anti-aliasing falls back to in VR when DLSS cannot run
/// (FSR 3.1 is not made for the two-eye picture).
void ForceSmaa();
/// The headset's refresh rate (from its frame timing), 0 before its first frame or without a headset.
uint32_t HeadsetHz();
/// The game's frame limit in VR: the headset's rate, or half of it (vr.ini half_rate = 1, the , key): each frame then
/// shows for exactly two of the headset's refreshes instead of one or two in turn. 0 without a headset.
uint32_t FrameLimitHz();

/// Before vkCreateInstance: starts OpenXR and adds the instance extensions its runtime needs.
void AppendInstanceExtensions(std::vector<const char*>& extensions);
/// Before vkCreateDevice: the device extensions the runtime needs (`out` gets them once).
void AppendDeviceExtensions(VkInstance instance, VkPhysicalDevice physical_device, std::vector<const char*>& out);
/// After vkCreateDevice: the OpenXR session on the game's device and queue, and the head camera hook.
void OnDevice(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device, uint32_t queue_family,
              uint32_t queue_index);

/// The game's projection (anti-aliasing constants, slot 1): tells the driver's head camera apart.
/// Also the depth terms (row vectors: z22 = P[2][2], z32 = P[3][2], the near plane of the reversed depth).
void NoteProjection(float x_scale, float y_scale, float z22, float z32);
/// A 512-byte constant buffer of a G-buffer draw (three colour targets): floats 108..110 are the position of the
/// camera the frame is drawn from, which names the head pose and eye of the frame.
void NoteCameraConstants(const float* data);
/// The HUD drawn apart: the rasterizer, at a frame's first HUD draw into the display buffer (the second draw there,
/// not a SceneOverlay draw) with a 3D scene drawn (SceneDrawn), calls TakeScene with the display buffer in
/// TRANSFER_SRC_OPTIMAL: it is copied out and cleared to transparent black, and stays in TRANSFER_SRC_OPTIMAL. The
/// pipeline cache makes the alpha of blended draws into the display buffer their coverage while HudLayer().
bool HudLayer();
/// The eye the frame being drawn is for (alternate frames, its camera found in the G-buffer pass), or -1: for DLSS
/// per eye.
int DrawnEye();
/// The frame being drawn: its view in the axes of the car the head rides in, `view` nine floats (rows x right, y up,
/// z back), `seat` three (metres). False without a matched camera. For the motion of what is fixed in the car.
bool CarView(float* view, float* seat);
/// DLSS capture: the picture the headset gets for the frame being drawn is saved to `path` (+ "_eyeN_WxH_rgba8.raw").
void CapturePicture(const char* path);
/// The eye of the head hook's call that put the camera at `position` (world, within 1 cm), or -1; `distance` gets the
/// nearest call's distance. For DLSS per eye: the camera of the very frame being upscaled.
int EyeAt(const float* position, float& distance);
bool SceneOverlay(uint64_t vs_hash);
/// Diagnostics (vr.ini, without a headset too): draw_trace = 1 logs one frame's draws into the display buffer every
/// 10 s and the shaders drawn in only one eye's frames (without VR: only every other frame).
bool DrawTrace();
/// draw_trace: 1 once after the [ key, 2 once after the ] key, else 0: which frames to compare.
int TraceMark();
/// vr.ini hide_shader = <hex> ...: draws with one of these vertex or pixel shaders are skipped.
bool HiddenShader(uint64_t vs_hash, uint64_t ps_hash);
/// vr.ini hide_target = <hex> ...: draws into a render target at one of these guest addresses are skipped. The \ key
/// turns hide_shader and hide_target off and on.
bool HiddenTarget(uint64_t address);
/// True stereo diagnostics: the = key was pressed (once): the next frame's two-layer render targets are saved, both
/// eyes, as they are when the HUD starts (DC_GPU_USER_DIR/eye_dump).
bool EyeDump();
/// The - key (vr.ini draw_trace off) was pressed (once): DLSS's inputs of the next 8 frames are saved
/// (DC_GPU_USER_DIR/dlss_capture, as dlss_capture.trigger does).
bool DlssCapture();
/// vr.ini game_taa = 0 (or DC_GAME_TAA=0, without VR too): the game's temporal anti-aliasing is left out, the frame
/// goes on as drawn (with the Game anti-aliasing; FSR and DLSS replace it anyway).
bool GameTaaOff();
/// VR: how much of the game's glow (its bloom) the frame keeps, 1 as the game draws it (vr.ini glow, DC_VR_GLOW;
/// Shift and the \ key give the game's own for a comparison).
float GlowScale();
/// The glow scaled in place: `view` a storage view (GENERAL) of its B10G11R11 image, `layers` the eyes. False without
/// the pipeline.
bool ScaleGlow(VkCommandBuffer cmd, VkImageView view, uint32_t width, uint32_t height, uint32_t layers, float scale);
/// vr.ini ffr = 1: fixed foveated rendering asked for (read before the device is made).
bool FfrWanted();
/// vr.ini exposure_log = 1 in VR: the auto-exposure value goes to the log (development).
bool ExposureLog();
/// vr.ini jitter_log = 1 (without a headset too): the game's anti-aliasing constants that move by a fraction of a
/// pixel from frame to frame (a TAA jitter) go to the log, and how much each of the game's cameras (the car body, the
/// game's head, the mirrors) shakes from frame to frame.
bool JitterLog();
/// The game's auto-exposure value as it reads it (average luminance, exposure; their product is kept): in VR it adapts
/// over vr.ini exposure_time seconds, holds while the head looks up or down, and takes exposure_bias.
void FilterExposure(float* value);
/// vr.ini meter_middle: the exposure meters the middle of the eye (a 16:9 screen's part): MeterCopy reads the game's
/// quarter-size scene copy every few frames and gives the mean log luminance of the whole and of the middle (MeterBox,
/// fractions x0 x1 y0 y1 of the eye's picture).
bool MeterWanted();
void MeterBox(float* box);
void NoteMeter(double full_log, double middle_log);
float MeterRatio();
/// The head's pitch in degrees (up positive), for the log.
float HeadPitch();
/// Foveated rendering now (asked for and not turned off with the ' key).
bool FfrOn();
/// Its zones in degrees from the middle of an eye (full rate inside `inner`, 2x2 to `outer`, 4x4 beyond) and the
/// factor that brings the lower part nearer.
void FfrZones(float& inner, float& outer, float& down);
/// The tangents of the field of view both eyes are drawn with (true stereo), or false before the runtime gives it.
bool DrawnTangents(float& right, float& up, float& down);
/// vr.ini dump_each = 1: the shader to hide alone in the dump's frame `step` (1.., hide_shader's list), 0 when the
/// list is done (or without dump_each, or for step 0: the frame as it is).
uint64_t DumpHide(int step);
/// Draws with this vertex or pixel shader are skipped (0: none), whatever hide_shader says.
void SetSoloHide(uint64_t hash);
bool SceneDrawn();
/// `depth` (TRANSFER_SRC_OPTIMAL, stays so; may be null): the frame's scene depth, for reproject.
/// `stereo`: the display buffer has the right eye in layer 1 (multiview): it is copied out too.
void TakeScene(VkCommandBuffer cmd, VkImage display, VkFormat format, uint32_t width, uint32_t height, VkImage depth,
               VkFormat depth_format, uint32_t depth_width, uint32_t depth_height, bool stereo = false);
/// A presenter frame was made from the game's display buffer (`display_view`: SHADER_READ_ONLY_OPTIMAL, in
/// `display_format`, at the output resolution; null for HDR): the headset gets that picture, with the frame's camera.
/// `alpha_view`: the same with its alpha (the window's view makes it one), for the HUD's coverage.
/// Returns the view the window shows instead (the scene and the HUD put together again, or vr.ini window = 1: one
/// eye's frames at 16:9), or null; `window_width` / `window_height` get its size when it is not the display buffer's.
VkImageView NoteFrame(VkCommandBuffer cmd, VkImage frame, VkImageView display_view, VkImageView alpha_view,
                      VkFormat display_format, uint32_t display_width, uint32_t display_height,
                      uint32_t* window_width = nullptr, uint32_t* window_height = nullptr,
                      bool* vr_captured = nullptr, bool skip_window = false);
/// Present: `image` (the window's picture, TRANSFER_SRC_OPTIMAL) is the fallback when the frame has no picture.
void RecordFrame(VkCommandBuffer cmd, VkImage image, uint32_t width, uint32_t height);
/// After the present submission (under the queue's submit lock): the headset's layer goes out.
void AfterSubmit();

} // namespace DcVr
