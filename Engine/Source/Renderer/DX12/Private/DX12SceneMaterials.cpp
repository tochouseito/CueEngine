#include "DX12SceneMaterials.h"

#include "DX12SceneMeshes.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <new>
#include <utility>

#include <DX12/DX12Backend.h>
#include <DX12/DX12CommandPool.h>
#include <DX12/DX12RenderDevice.h>
#include <Foundation/Uuid.h>
#include <Jobs/JobSystem.h>
#include <Profiler/TransferTrace.h>

namespace cue::dx12
{
/// @brief GPU の参照終了後に、Worker が転送元だけを破棄する
struct RetiredSceneUploads final
{
    SceneUploadReservation textures;
    SceneUploadReservation records;
    // 既定 Slot は転送されないため、拡張 Table の Slot 数で Material の 1 枚も収まる
    std::array<std::unique_ptr<DX12GpuResource>, k_extendedSceneTextureCount> buffers;

    /// @brief 全 Buffer を実際に返してから、新たな転送に容量を譲る
    void release() noexcept
    {
        for (auto &buffer : buffers)
        {
            buffer.reset();
        }
        textures.shrink(0);
        records.shrink(0);
    }
};

/// @brief 提出した Copy の宛先と転送元を Command の完了まで維持する
struct SceneMaterialTransfer final
{
    std::shared_ptr<const SceneMaterialSet> materials;
    SceneUploadReservation textureReservation;
    SceneUploadReservation recordReservation;
    std::vector<DX12TextureUpload> textures;
    std::unique_ptr<DX12GpuResource> staging;
    std::shared_ptr<RetiredSceneUploads> retirement;
};

namespace
{
static_assert(sizeof(MetallicRoughness) == 8 && offsetof(MetallicRoughness, roughness) == 4);
static_assert(sizeof(SceneMaterialRecord) == 128 && offsetof(SceneMaterialRecord, textureIndex) == 16 &&
              offsetof(SceneMaterialRecord, metallicRoughnessBinding) == 20 &&
              offsetof(SceneMaterialRecord, metallicRoughness) == 24 &&
              offsetof(SceneMaterialRecord, alphaMode) == 32 && offsetof(SceneMaterialRecord, alphaCutoff) == 36 &&
              offsetof(SceneMaterialRecord, layers) == 52 && offsetof(SceneMaterialRecord, anisotropyTexture) == 112 &&
              offsetof(SceneMaterialRecord, coatNormalTexture) == 116 &&
              offsetof(SceneMaterialRecord, textureExtent) == 120 && offsetof(SceneMaterialRecord, textureLevels) == 124);

/// @brief 用途に関係なく同じ UUID・同じ内容の Texture を一度だけ準備する
[[nodiscard]] Result<void> register_texture_source(sceneTextureSources &a_sources,
    const std::shared_ptr<const TextureResource> &a_resource)
{
    using R = Result<void>;
    if (!a_resource)
    {
        return R::success();
    }
    const auto &assetId = a_resource->assetId;
    if (!is_valid_uuid_text(assetId))
    {
        return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.texture_id:" + assetId});
    }
    const auto [texture, inserted] = a_sources.try_emplace(assetId, a_resource);
    if (!inserted && !same_scene_texture(*texture->second, *a_resource))
    {
        return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.texture_conflict:" + assetId});
    }
    return R::success();
}

/// @brief 同じ描画世代の Table から Shader が参照する Slot を求める
[[nodiscard]] std::uint32_t texture_index(const DX12TextureTable &a_table,
    const std::shared_ptr<const TextureResource> &a_texture) noexcept
{
    return a_texture ? a_table.shader_index(a_table.find(a_texture->assetId)) : 0;
}

/// @brief 描画時の読み取りへ引き渡せるよう Copy の前後を COMMON で揃える
void transition(ID3D12GraphicsCommandList &a_list, ID3D12Resource &a_resource, D3D12_RESOURCE_STATES a_before,
                D3D12_RESOURCE_STATES a_after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {&a_resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a_before, a_after};
    a_list.ResourceBarrier(1, &barrier);
}

/// @brief Mip 数の上位 24 bit に命令ヘッダーの絶対位置を記録する。0 は固定入力のみ
[[nodiscard]] Result<void> append_material_program(SceneMaterialSet &a_set, const MaterialProgram &a_program,
                                                   std::size_t a_recordCount)
{
    using R = Result<void>;
    constexpr std::size_t k_registersPerRecord = sizeof(SceneMaterialRecord) / 16;
    const std::uint64_t first = a_recordCount * k_registersPerRecord + a_set.programData.size();
    if (first > 0x00ffffffu)
    {
        return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.program_offset"});
    }
    auto &record = a_set.values.back();
    record.textureLevels |= static_cast<std::uint32_t>(first << 8);
    a_set.programData.push_back({a_program.count, a_program.opacity, 0, 0});
    a_set.programData.push_back(a_program.outputs);
    for (const auto &op : std::span(a_program.instructions).first(a_program.count))
    {
        a_set.usesMaterialTime |= op.op == MaterialOperation::Time;
        a_set.programData.push_back({static_cast<std::uint32_t>(op.op), op.a, op.b, op.c});
        a_set.programData.push_back(std::bit_cast<std::array<std::uint32_t, 4>>(op.value));
    }
    return R::success();
}

/// @brief Material レコードの新しい世代を転送可能な状態にする
[[nodiscard]] Result<void> prepare_records(ID3D12Device &a_device, SceneMaterialSet &a_materials,
                                          SceneMaterialTransfer &a_transfer)
{
    using R = Result<void>;
    // Root SRV が読む連続レコード用に、新しい Default Buffer と転送元の Upload Buffer を用意する
    const auto bytes = std::as_bytes(std::span{a_materials.values});
    const auto program = std::as_bytes(std::span{a_materials.programData});
    const auto size = bytes.size() + program.size();
    auto destination = DX12GpuResource::create_buffer(a_device, {size}, L"CueEngine Material Table");
    if (!destination.has_value())
        return R::failure(*destination.try_error());
    auto staging = DX12GpuResource::create_buffer(a_device, {size, GpuMemoryUsage::Upload},
                                                  L"CueEngine Material Table Upload");
    if (!staging.has_value())
        return R::failure(*staging.try_error());
    auto written = (*staging.try_value())->write(0, bytes);
    if (!written.has_value())
        return written;
    if (!program.empty())
    {
        auto appended = (*staging.try_value())->write(bytes.size(), program);
        if (!appended.has_value())
        {
            return appended;
        }
    }
    a_materials.records = destination.take_value();
    a_transfer.staging = staging.take_value();
    return R::success();
}

/// @brief Texture と Material の変更分を同じ Copy Queue に提出し、完了点を所有して返す
[[nodiscard]] Result<commandCompletion> submit_transfers(DX12Backend &a_backend,
    const std::shared_ptr<SceneMaterialTransfer> &a_transfer, SceneAssetTransferCounts &a_transfers)
{
    using R = Result<commandCompletion>;
    auto queueResult = a_backend.get_queue_pool()->acquire(QueueType::Copy);
    if (!queueResult.has_value())
        return R::failure(*queueResult.try_error());
    auto queue = queueResult.take_value();
    auto &commands = *a_backend.get_command_pool();
    auto commandResult = commands.acquire(QueueType::Copy);
    if (!commandResult.has_value())
        return R::failure(*commandResult.try_error());
    auto command = commandResult.take_value();
    auto *native = dynamic_cast<DX12GpuCommandContext *>(command.get());
    if (!native)
        return R::failure({ErrorCategory::InvalidState, "SceneMaterials.command"});

    // Copy が GPU に渡った後にエラーが起きても、CommandPool が完了まで資源を保持する
    auto retained = native->retain(a_transfer);
    if (!retained.has_value())
        return R::failure(*retained.try_error());
    auto &list = *native->command_list();
    for (const auto &texture : a_transfer->textures)
        texture.record(list);
    if (a_transfer->staging)
    {
        auto &target = *a_transfer->materials->records->resource();
        transition(list, target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list.CopyBufferRegion(&target, 0, a_transfer->staging->resource(), 0, a_transfer->staging->buffer_size());
        trace_copy_recorded(a_transfer->staging->buffer_size());
        transition(list, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    }
    auto closed = command->close();
    if (!closed.has_value())
        return R::failure(std::move(*closed.try_error()));
    auto submitted = commands.submit(*queue, *command);
    if (!submitted.has_value())
        return R::failure(*submitted.try_error());
    a_transfers.textures += a_transfer->textures.size();
    if (a_transfer->staging)
        ++a_transfers.materialBuffers;
    return submitted;
}
} // namespace

void collect_material_instances(const SceneMaterialSet &a_set, RenderObjectData &a_object,
                                std::span<const SceneMeshSection> a_sections, std::vector<std::uint32_t> &a_sources,
                                std::vector<materialRow> &a_values)
{
    constexpr auto k_rows = sizeof(SceneMaterialRecord) / sizeof(materialRow);
    for (const auto &parameter : a_object.materialParameters)
    {
        const auto section = std::ranges::find(a_sections, parameter.slotId, &SceneMeshSection::materialSlotId);
        if (section == a_sections.end() && (!a_sections.empty() || parameter.slotId != "default"))
        {
            continue;
        }
        // 描画資源の切り替え待ち、または同じ Slot を既に置換した場合は上書きしない
        const auto material = scene_mesh::resolve_material(a_object, section == a_sections.end() ? nullptr : &*section);
        if (!material || *material != parameter.materialId)
        {
            continue;
        }
        const auto id = a_set.ids.at(parameter.materialId);
        const auto definitions = a_set.bindings.find(id);
        if (definitions == a_set.bindings.end())
        {
            continue;
        }

        // 同じ Slot の全定数を命令順に揃える。一部だけ解除した場合も保存済みの値で確実に復元する
        const auto offset = (a_set.values[id].textureLevels >> 8) - a_set.values.size() * k_rows;
        for (const auto &binding : definitions->second)
        {
            const auto found = std::ranges::find_if(a_object.materialParameters,
                                                    [&](const auto &a_value)
                                                    {
                                                        return a_value.slotId == parameter.slotId &&
                                                               a_value.materialId == parameter.materialId &&
                                                               a_value.name == binding.name &&
                                                               a_value.width == binding.width;
                                                    });
            a_values.push_back(found == a_object.materialParameters.end()
                                   ? a_set.programData[offset + 3 + 2 * binding.instruction]
                                   : std::bit_cast<materialRow>(found->value));
        }
        auto alias = "@instance/" + std::to_string(a_set.values.size() + a_sources.size());
        a_sources.push_back(id);
        auto &slots = a_object.materialSlotOverrides;
        auto slot = std::ranges::find(slots, parameter.slotId, &RenderMaterialSlotOverride::slotId);
        if (slot != slots.end())
        {
            slot->materialAssetId = std::move(alias);
        }
        else
        {
            slots.push_back({parameter.slotId, std::move(alias)});
        }
    }
}

Result<void> SceneMaterialInstances::prepare(const std::shared_ptr<const SceneMaterialSet> &a_source,
                                             std::vector<std::uint32_t> a_sources)
{
    using R = Result<void>;
    if (a_sources.empty())
    {
        *this = {};
        return R::success();
    }
    if (source.lock() == a_source && sources == a_sources)
    {
        return R::success();
    }

    // Record の直後に命令列が続く。要素数が増えた分だけ既存の絶対位置も移す
    constexpr auto k_rows = sizeof(SceneMaterialRecord) / sizeof(materialRow);
    constexpr auto k_maxOffset = 0x00ffffffu;
    const auto count = a_source->values.size() + a_sources.size();
    if (count > k_maxOffset / k_rows)
    {
        return R::failure({ErrorCategory::InvalidArgument, "MaterialInstances.capacity"});
    }
    auto next = std::make_shared<SceneMaterialSet>(*a_source);
    next->values.reserve(count);
    for (auto &record : next->values)
    {
        const auto start = record.textureLevels >> 8;
        if (start != 0)
        {
            const auto moved = start + a_sources.size() * k_rows;
            if (moved > k_maxOffset)
            {
                return R::failure({ErrorCategory::InvalidArgument, "MaterialInstances.offset"});
            }
            record.textureLevels = (record.textureLevels & 255u) | static_cast<std::uint32_t>(moved << 8);
        }
    }
    for (const auto id : a_sources)
    {
        // 独自の Texture や PSO は作らず、命令と係数の部分だけを共有 Table の末尾に複製する
        const auto first = count * k_rows + next->programData.size();
        if (first > k_maxOffset)
        {
            return R::failure({ErrorCategory::InvalidArgument, "MaterialInstances.program"});
        }
        if (id >= a_source->values.size() || !a_source->bindings.contains(id))
        {
            return R::failure({ErrorCategory::InvalidArgument, "MaterialInstances.source"});
        }
        auto record = a_source->values[id];
        const auto offset = (record.textureLevels >> 8) - a_source->values.size() * k_rows;
        const auto program = std::span(a_source->programData).subspan(offset);
        const auto words = program.first(2 + 2 * program.front()[0]);
        next->programData.insert(next->programData.end(), words.begin(), words.end());
        record.textureLevels = (record.textureLevels & 255u) | static_cast<std::uint32_t>(first << 8);
        const auto index = static_cast<std::uint32_t>(next->values.size());
        if (!next->ids.emplace("@instance/" + std::to_string(index), index).second)
        {
            return R::failure({ErrorCategory::InvalidArgument, "MaterialInstances.reserved_id"});
        }
        next->values.push_back(record);
        for (const auto &binding : a_source->bindings.at(id))
        {
            // 2 行のヘッダーに続き、各命令の 2 行目が定数
            next->parameterRows.push_back(static_cast<std::uint32_t>(first + 3 + 2 * binding.instruction));
        }
    }
    source = a_source;
    sources = std::move(a_sources);
    layout = std::move(next);
    return R::success();
}

Result<void> FrameMaterialBuffer::update(ID3D12Device &a_device, const std::shared_ptr<const SceneMaterialSet> &a_set,
                                         std::span<const materialRow> a_values)
{
    using R = Result<void>;
    if (a_values.size() != a_set->parameterRows.size())
    {
        return R::failure({ErrorCategory::InvalidState, "MaterialInstances.layout"});
    }
    if (a_values.empty())
    {
        *this = {};
        return R::success();
    }
    if (layout.lock() != a_set)
    {
        const auto records = std::as_bytes(std::span(a_set->values));
        const auto program = std::as_bytes(std::span(a_set->programData));
        auto next = DX12GpuResource::create_buffer(a_device, {records.size() + program.size(), GpuMemoryUsage::Upload},
                                                   L"CueEngine Frame Material Instances");
        if (!next.has_value())
        {
            return R::failure(*next.try_error());
        }
        auto written = (*next.try_value())->write(0, records);
        if (!written.has_value())
        {
            return written;
        }
        written = (*next.try_value())->write(records.size(), program);
        if (!written.has_value())
        {
            return written;
        }
        previous.clear();
        previous.reserve(a_values.size());
        buffer = next.take_value();
        layout = a_set;
    }
    for (std::size_t i = 0; i < a_values.size(); ++i)
    {
        if (i < previous.size() && previous[i] == a_values[i])
        {
            continue;
        }
        auto written =
            buffer->write(a_set->parameterRows[i] * sizeof(materialRow), std::as_bytes(a_values.subspan(i, 1)));
        if (!written.has_value())
        {
            return written;
        }
        if (i == previous.size())
        {
            previous.push_back(a_values[i]);
        }
        else
        {
            previous[i] = a_values[i];
        }
    }
    return R::success();
}

void SceneMaterialUpdate::release_staging() noexcept
{
    if (!transfer)
        return;
    // Command Pool 側が同じ提出レコードを保持中でも、Copy の完了後なら Upload Buffer を直ちに返せる
    transfer->textures.clear();
    transfer->staging.reset();
    transfer->textureReservation.shrink(0);
    transfer->recordReservation.shrink(0);
    transfer->materials.reset();
    transfer->retirement.reset();
    transfer.reset();
}

Result<bool> SceneMaterialUpdate::retire_staging(JobSystem &a_jobs)
{
    using R = Result<bool>;
    if (!transfer)
    {
        return R::success(true);
    }
    try
    {
        if (!transfer->retirement)
        {
            auto retired = std::make_shared<RetiredSceneUploads>();
            retired->textures = std::move(transfer->textureReservation);
            retired->records = std::move(transfer->recordReservation);
            std::size_t index = 0;
            for (auto &texture : transfer->textures)
            {
                retired->buffers[index++] = std::move(texture.staging);
            }
            retired->buffers[index] = std::move(transfer->staging);
            transfer->retirement = std::move(retired);
        }
        // 満杯時に Job の捕捉が破棄されても、次回の提出まで転送元と予約を保持する
        auto queued = a_jobs.submit([retired = transfer->retirement](std::stop_token)
        {
            retired->release();
            return Result<void>::success();
        });
        if (!queued.has_value())
        {
            const auto &error = *queued.try_error();
            return error.operation == "JobSystem.submit.full" ? R::success(false) : R::failure(error);
        }
        release_staging();
        return R::success(true);
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneMaterials.retirement_allocation"});
    }
}

Result<SceneMaterialUpdate> prepare_scene_materials(ID3D12Device &a_device,
    const DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, bool a_keepUnusedTextures, std::stop_token a_stop,
    const std::shared_ptr<SceneUploadBudget> &a_budget)
{
    using R = Result<SceneMaterialUpdate>;
    // ID 0 は既定 Material に割り当て、GPU の Index と CPU Buffer が表現できる範囲を超えない
    if (a_materials.size() > (std::numeric_limits<std::uint32_t>::max)() ||
        a_materials.size() >= std::vector<SceneMaterialRecord>{}.max_size())
    {
        return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.capacity"});
    }
    try
    {
        // Material の Asset ID と Texture の内容を確認してから GPU 資源を準備する
        auto materials = std::make_shared<SceneMaterialSet>();
        sceneTextureSources textureSources;
        for (const auto &material : a_materials)
        {
            if (a_stop.stop_requested())
            {
                return R::failure({ErrorCategory::InvalidState, "SceneMaterials.prepare.cancelled"});
            }
            if (material.program && !is_valid_material_program(*material.program))
            {
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.program:" + material.assetId});
            }
            if (material.assetId.empty() || !std::ranges::all_of(material.baseColor, [](float a_value)
                { return std::isfinite(a_value) && a_value >= 0.0f && a_value <= 1.0f; }) ||
                 (material.metallicRoughness && !is_valid_metallic_roughness(*material.metallicRoughness)) ||
                 !is_valid_material_alpha(material.alpha))
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.definition:" + material.assetId});
            const auto index = static_cast<std::uint32_t>(materials->ids.size()) + 1;
            if (!materials->ids.emplace(material.assetId, index).second)
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.duplicate_id:" + material.assetId});

            // sRGB 変換された値や、B Channel を持たない形式を係数へ乗算しない
            const auto &factorTexture = material.metallicRoughnessTexture;
            if (factorTexture && (!material.metallicRoughness ||
                factorTexture->data.colorSpace != TextureColorSpace::Linear ||
                factorTexture->data.format == TextureFormat::Bc4 || factorTexture->data.format == TextureFormat::Bc5))
            {
                return R::failure({ErrorCategory::InvalidArgument,
                                   "SceneMaterials.metallic_roughness_texture:" + material.assetId});
            }
            const auto invalidDirection = [](const auto &a_texture)
            {
                return a_texture && (a_texture->data.colorSpace != TextureColorSpace::Linear ||
                                     a_texture->data.format == TextureFormat::Bc4);
            };
            if (!is_valid_surface_layers(material.layers) ||
                invalidDirection(material.normalTexture) || invalidDirection(material.anisotropyTexture) ||
                invalidDirection(material.coatNormalTexture) ||
                (material.occlusionTexture && material.occlusionTexture->data.colorSpace != TextureColorSpace::Linear))
            {
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.surface:" + material.assetId});
            }
            for (const auto *resource : {&material.texture, &factorTexture, &material.normalTexture,
                                         &material.emissiveTexture, &material.occlusionTexture,
                                         &material.anisotropyTexture, &material.coatNormalTexture})
            {
                auto registered = register_texture_source(textureSources, *resource);
                if (!registered.has_value())
                {
                    return R::failure(std::move(*registered.try_error()));
                }
            }
        }

        auto textureUpdate = a_texturePool.prepare(a_device, textureSources,
                                                   !a_keepUnusedTextures || a_materials.empty(), a_stop, a_budget);
        if (!textureUpdate.has_value())
            return R::failure(*textureUpdate.try_error());
        auto textures = textureUpdate.take_value();
        materials->textures = std::move(textures.table);

        // CPU では Texture の世代を扱い、GPU に渡す Material Record では SRV Slot へ変換する
        materials->values.reserve(a_materials.size() + 1);
        materials->values.push_back({{1, 1, 1, 1}, 0});
        for (const auto &material : a_materials)
        {
            const bool hasPbrOutput = material.program &&
                (material.program->outputs[1] != k_noMaterialInput || material.program->outputs[2] != k_noMaterialInput);
            const bool hasMetallicRoughness = hasPbrOutput || material.metallicRoughness.has_value() ||
                material.layers.anisotropy != 0.0f || material.layers.clearCoat > 0.0f || material.layers.sheen > 0.0f;
            const auto binding = hasMetallicRoughness
                ? 1 + texture_index(*materials->textures, material.metallicRoughnessTexture) : 0;
            // 同じ SRV Slot の再取り込みでも、寸法や Mip 数が変われば診断用の値を更新する
            const auto *texture = material.texture ? &material.texture->data : nullptr;
            const auto extent = texture ? texture->width | (texture->height << 16u) : 0u;
            materials->values.push_back({material.baseColor, texture_index(*materials->textures, material.texture),
                                         binding,
                                          material.metallicRoughness.value_or(MetallicRoughness{}),
                                          static_cast<std::uint32_t>(material.alpha.mode), material.alpha.cutoff,
                                          texture_index(*materials->textures, material.normalTexture),
                                          texture_index(*materials->textures, material.emissiveTexture),
                                          texture_index(*materials->textures, material.occlusionTexture), material.layers,
                                          texture_index(*materials->textures, material.anisotropyTexture),
                                          texture_index(*materials->textures, material.coatNormalTexture),
                                          extent, texture ? texture->mipCount : 0u});
            if (material.program && material.program->count)
            {
                if (!material.program->parameters.empty())
                {
                    materials->bindings.emplace(static_cast<std::uint32_t>(materials->values.size() - 1),
                                                material.program->parameters);
                }
                auto appended = append_material_program(*materials, *material.program, a_materials.size() + 1);
                if (!appended.has_value())
                {
                    return R::failure(*appended.try_error());
                }
            }
            materials->hasMetallicRoughness |= hasMetallicRoughness;
            materials->hasMasked |= material.alpha.mode == MaterialAlphaMode::Masked;
        }

        const bool recordsChanged = !a_previous || a_previous->values != materials->values ||
                                    a_previous->programData != materials->programData;
        if (!recordsChanged)
        {
            if (a_previous->textures == materials->textures && a_previous->ids == materials->ids &&
                a_previous->bindings == materials->bindings)
            {
                return R::success({a_previous, {}, {}});
            }
            materials->records = a_previous->records;
        }

        // Slot・寸法・Mip 数が同じ Texture の画素だけを差し替える場合は Material Buffer を再利用する
        if (recordsChanged || !textures.uploads.empty())
        {
            auto transfer = std::make_shared<SceneMaterialTransfer>();
            transfer->materials = materials;
            transfer->textures = std::move(textures.uploads);
            transfer->textureReservation = std::move(textures.reservation);
            if (recordsChanged)
            {
                auto reservation = SceneUploadReservation::create(a_budget,
                    materials->values.size() * sizeof(SceneMaterialRecord) +
                    std::as_bytes(std::span{materials->programData}).size());
                if (!reservation.has_value())
                {
                    return R::failure(std::move(*reservation.try_error()));
                }
                transfer->recordReservation = reservation.take_value();
                auto prepared = prepare_records(a_device, *materials, *transfer);
                if (!prepared.has_value())
                    return R::failure(*prepared.try_error());
            }
            return R::success({std::move(materials), {}, std::move(transfer)});
        }
        return R::success({std::move(materials), {}, {}});
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneMaterials.create_allocation"});
    }
}

Result<void> submit_scene_materials(DX12Backend &a_backend, SceneMaterialUpdate &a_update,
                                   SceneAssetTransferCounts &a_transfers)
{
    using R = Result<void>;
    try
    {
        if (a_update.transfer)
        {
            auto submitted = submit_transfers(a_backend, a_update.transfer, a_transfers);
            if (!submitted.has_value())
            {
                return R::failure(std::move(*submitted.try_error()));
            }
            a_update.completion = submitted.take_value();
        }
        return R::success();
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneMaterials.submit_allocation"});
    }
}

Result<SceneMaterialUpdate> submit_scene_materials(DX12Backend &a_backend,
    const DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers, bool a_keepUnusedTextures,
    const std::shared_ptr<SceneUploadBudget> &a_budget)
{
    auto &device = *a_backend.get_resource_context()->device.device();
    auto prepared = prepare_scene_materials(device, a_texturePool, a_previous, a_materials, a_keepUnusedTextures,
                                            {}, a_budget);
    if (!prepared.has_value())
    {
        return prepared;
    }
    auto submitted = submit_scene_materials(a_backend, *prepared.try_value(), a_transfers);
    if (!submitted.has_value())
    {
        return Result<SceneMaterialUpdate>::failure(std::move(*submitted.try_error()));
    }
    return prepared;
}

Result<std::shared_ptr<const SceneMaterialSet>> create_scene_materials(DX12Backend &a_backend,
    const DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers, bool a_keepUnusedTextures)
{
    using R = Result<std::shared_ptr<const SceneMaterialSet>>;
    auto submitted =
        submit_scene_materials(a_backend, a_texturePool, a_previous, a_materials, a_transfers, a_keepUnusedTextures);
    if (!submitted.has_value())
        return R::failure(std::move(*submitted.try_error()));
    auto update = submitted.take_value();
    if (update.completion)
    {
        auto waited = update.completion->wait();
        if (!waited.has_value())
            return R::failure(std::move(*waited.try_error()));
    }
    update.release_staging();
    return R::success(std::move(update.materials));
}
} // namespace cue::dx12
