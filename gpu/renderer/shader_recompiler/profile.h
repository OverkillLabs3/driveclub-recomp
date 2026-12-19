// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Shader {

struct Profile {
    u32 max_viewport_width{};
    u32 max_viewport_height{};
    u32 max_shared_memory_size{};
    u32 supported_spirv{0x00010000};
    u32 subgroup_size{};
    u32 sparse_page_shift{};
    bool support_int8{};
    bool support_int16{};
    bool support_int64{};
    bool support_float16{};
    bool support_float64{};
    bool supports_denorm_behavior_independence{};
    bool supports_rounding_mode_independence{};
    bool support_fp16_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp16_round_to_zero{};
    bool support_fp32_denorm_preserve{};
    bool support_fp32_denorm_flush{};
    bool support_fp32_round_to_zero{};
    bool support_fp64_denorm_preserve{};
    bool support_fp64_denorm_flush{};
    bool support_fp64_round_to_zero{};
    bool support_fp16_signed_zero_inf_nan_preserve{};
    bool support_fp32_signed_zero_inf_nan_preserve{};
    bool support_fp64_signed_zero_inf_nan_preserve{};
    bool supports_image_load_store_lod{};
    bool supports_native_cube_calc{};
    bool supports_native_cube_array{};
    bool supports_trinary_minmax{};
    bool supports_buffer_fp32_atomic_min_max{};
    bool supports_image_fp32_atomic_min_max{};
    bool supports_buffer_int64_atomics{};
    bool supports_shared_int64_atomics{};
    bool supports_workgroup_explicit_memory_layout{};
    bool supports_amd_shader_explicit_vertex_parameter{};
    bool supports_fragment_shader_barycentric{};
    bool supports_shader_subgroup_clock{};
    bool has_broken_spirv_clamp{};
    bool lower_left_origin_mode{};
    bool needs_manual_interpolation{};
    /// NVIDIA without fragment shader barycentrics (Pascal and older).
    bool needs_integer_interpolation_fix{};
    bool needs_lds_barriers{};
    /// out-of-range workgroup memory reads give zero and writes do nothing (emit_spirv_shared_memory.cpp).
    bool lds_bounds_checks{true};
    /// Also synchronize LDS accesses of compute workgroups larger than a GCN wave (see
    /// SharedMemoryBarrierPass), for code relying on the 64 invocations of a wave in lockstep.
    bool lds_barriers_multi_wave{};
    /// Compute workgroups spanning several host subgroups are synchronized after the buffer
    /// stores of their uniform loops (see WaveMemoryBarrierPass), for code exchanging data
    /// through memory within a GCN wave.
    bool wave_memory_barriers{};
    bool needs_buffer_offsets{};
    bool needs_unorm_fixup{};
    bool needs_clip_distance_emulation{};
    bool supports_shader_stencil_export{};
    /// Fragment shaders without the float denorm flush and the signed zero/inf/nan preserve modes. AMD's Windows
    /// driver turns its optimizations down for both: a 127 tap blur took 3.7 ms with them and 0.5 ms without
    /// (measured by another port on an RX 9070 XT). Rounding modes stay. DC_RELAXED_FLOAT=0/1 overrides.
    bool relaxed_fragment_float{};

    bool operator==(const Profile&) const = default;
};

} // namespace Shader
