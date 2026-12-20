// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <xxhash.h>
#include "common/serdes.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "settings.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/shader_build.h"

namespace Serialization {
/* Increment these versions when the translator or serialized layout changes. */
static u32 ShaderBinaryVersion() {
    // Read the saved startup setting only after DcSettings::Load.
    static const u32 version = [] {
        const char* nan = std::getenv("DC_NAN_MINMAX");
        const char* undef = std::getenv("DC_UNDEF_ZERO");
        const char* lds = std::getenv("DC_LDS_BOUNDS");
        const char* wide = std::getenv("DC_WIDE_LOADS");
        const char* motion_log = std::getenv("DC_MOTION_SELECT_LOG");
        const char* no_fma = std::getenv("DC_SPIRV_NO_FMA");
        const char* manual_interp = std::getenv("DC_MANUAL_INTERP");
        // 82: four-phase convex repeat sampling without the coarsest-mip mean/gain.
        // 83: vehicle motion vectors for DLSS (the motion shaders changed).
        // 84: Fragment/Compute FFMA contraction, HW interpolation on NVIDIA, LegacyMul fast-path.
        // The sources that decide the cache's contents are hashed at build time (DC_SHADER_BUILD).
        u32 build = 0;
        for (const char* c = DC_SHADER_BUILD; *c; ++c) {
            build = build * 31u + static_cast<u8>(*c);
        }
        const u32 flags = (84u << 16) +
               (std::getenv("DC_VR_SHIFT_INFINITE") ? 128u : 0u) +
               (DcSettings::Get().startup_texture_repetition ? 1024u : 0u) +
               (nan && std::atoi(nan) != 0 ? 1u : 0u) +
               (undef && std::atoi(undef) != 0 ? 2u : 0u) +
               (motion_log && motion_log[0] == '1' ? 4u : 0u) +
               (lds && lds[0] == '0' ? 8u : 0u) +
               (std::getenv("DR_NO_WAVE_FIX") ? 16u : 0u) +
               (no_fma && no_fma[0] == '1' ? 32u : 0u) +
               (manual_interp && manual_interp[0] == '1' ? 64u : 0u) +
               (!wide || !wide[0] || wide[0] == '1' ? 512u : 0u) +
               // DC_CONTRACTION: which stages keep NoContraction (all of them adds nothing).
               (static_cast<u32>(Shader::Contraction()) << 11);
        return build ^ flags;
    }();
    return version;
}
// Each translator generation and switch combination keeps its own cache.
u32 ShaderCacheVersion() { return ShaderBinaryVersion(); }
static constexpr u32 ShaderMetaVersion = 10u;
static constexpr u32 PipelineKeyVersion = 9u;

} // namespace Serialization

namespace Vulkan {

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

u64 RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, u64 binary_hash) {
    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion());

    meta.Write(binary_hash);

    spec.Serialize(ar);
    info.Serialize(ar);

    auto data = ar.TakeOff();
    const u64 hash = XXH3_64bits(data.data(), data.size());
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", hash), std::move(data));
    return hash;
}

u64 RegisterShaderBinary(std::vector<u32>&& spv) {
    const u64 hash = XXH3_64bits(spv.data(), spv.size() * sizeof(u32));
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}", hash),
                                       std::move(spv));
    return hash;
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, u64& binary_hash) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion()) {
        return false;
    }

    meta.Read(binary_hash);

    spec.Deserialize(ar);
    info.Deserialize(ar);

    // Motion vertex shaders embed session-local buffer device addresses. They must be
    // recompiled for the current allocation, never loaded from a previous process.
    if (info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_vectors) {
        return false;
    }

    if (spec.fetch_shader_data) {
        fetch_shader_data = spec.fetch_shader_data;
    }
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    sel = PipelineSelection{.regs = sel.regs};
    SCOPE_EXIT { sel = PipelineSelection{.regs = sel.regs}; };
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty() || XXH3_64bits(meta_blob.data(), meta_blob.size()) != compute_key.value) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        return false;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    it.value() =
        std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile, *pipeline_cache,
                                          compute_key, *sel.infos[0], sel.modules[0], sdata, true);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    sel = PipelineSelection{.regs = sel.regs};
    SCOPE_EXIT { sel = PipelineSelection{.regs = sel.regs}; };
    sel.graphics_key.Deserialize(ar);
    // Object-history vertex shaders embed this session's buffer addresses.
    if (sel.graphics_key.motion_vectors) {
        return false;
    }

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty() || XXH3_64bits(meta_blob.data(), meta_blob.size()) != hash) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            return false;
        }
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    ASSERT(is_new);

    it.value() = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
        sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    u64 binary_hash{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader;
    if (!LoadShaderMeta(ar, program->info, fetch_shader, spec, binary_hash)) {
        return false;
    }
    const bool motion = sel.graphics_key.motion_vectors != 0;
    if ((program->info.hw_stage == Shader::HwStage::Fragment &&
         spec.runtime_info.hw.fs.motion_vectors != motion) ||
        (program->info.hw_stage == Shader::HwStage::Vertex &&
         spec.runtime_info.hw.vs.motion_vectors != motion)) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}", binary_hash),
                                       spv);
    if (spv.empty() || XXH3_64bits(spv.data(), spv.size() * sizeof(u32)) != binary_hash) {
        return false;
    }

    const u64 cache_hash = program->info.sw_stage == Shader::SwStage::Compute
                               ? compute_key.value
                               : sel.graphics_key.stage_hashes[stage];
    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(spv, instance.GetDevice());
        it_pgm.value() = std::move(program);
    } else {
        const auto it = std::ranges::find(it_pgm.value()->modules, cache_hash,
                                          &Program::Module::cache_hash);
        if (it != it_pgm.value()->modules.end()) {
            sel.runtime_infos[stage] = it->spec.runtime_info;
            sel.infos[stage] = &it_pgm.value()->info;
            sel.modules[stage] = it->module;
            if (fetch_shader) {
                sel.fetch_shader = std::move(fetch_shader);
            }
            return true;
        }
        module = CompileSPV(spv, instance.GetDevice());
    }
    sel.runtime_infos[stage] = spec.runtime_info;
    spec.info = &it_pgm.value()->info;
    it_pgm.value()->AddPermut(module, std::move(spec), cache_hash);

    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;
    if (fetch_shader) {
        sel.fetch_shader = std::move(fetch_shader);
    }

    return true;
}

void PipelineCache::WarmUp() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }

    Storage::DataBase::Instance().Open();

    // Check if cache is compatible
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return;
    }
    if (profile_data.size() != sizeof(Shader::Profile)) {
        LOG_WARNING(Render, "Pipeline cache profile has unexpected size ({} != {})",
                    profile_data.size(), sizeof(Shader::Profile));
    }
    Shader::Profile cached_profile{};
    if (profile_data.size() == sizeof(Shader::Profile)) {
        std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
    }
    if (profile_data.size() != sizeof(Shader::Profile) || cached_profile != profile) {
        // upstream closed the cache for the session here, so it was never rewritten
        // and every later session compiled every shader again (stutters on each new area).
        // Start a fresh cache for this build and GPU instead.
        LOG_WARNING(Render, "Pipeline cache isn't compatible with current system: rebuilding it");
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();
        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return;
    }

    // AMD and Intel: pipelines rebuilt from the cache crash on the second launch (device lost, reads of
    // unmapped addresses) while a cold start is fine, so they compile on demand. DC_PRELOAD=1 forces it.
    const auto driver = instance.GetDriverID();
    const bool amd = driver == vk::DriverId::eAmdProprietary || driver == vk::DriverId::eAmdOpenSource ||
                     driver == vk::DriverId::eMesaRadv ||
                     driver == vk::DriverId::eIntelProprietaryWindows ||
                     driver == vk::DriverId::eIntelOpenSourceMESA;
    const char* force = std::getenv("DC_PRELOAD");
    if (force ? force[0] != '1' : amd) {
        LOG_INFO(Render, "Pipeline preload skipped");
        Storage::DataBase::Instance().FinishPreload();
        return;
    }

    u32 num_pipelines{};
    u32 num_total_pipelines{};

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;

            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            bool result{};
            if (is_compute) {
                result = LoadComputePipeline(ar);
            } else {
                result = LoadGraphicsPipeline(ar);
            }

            if (result) {
                ++num_pipelines;
            }
        });

    LOG_INFO(Render, "Preloaded {} pipelines", num_pipelines);
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(static_cast<const u8*>(SrtWalkerCode(walker_func)), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
        if (!walker_func) {
            return false;
        }
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (fetch_shader_data) {
        spec.Write(sizeof(*fetch_shader_data));
        fetch_shader_data->Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
