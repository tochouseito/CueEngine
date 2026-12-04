#include "DX12SceneMaterials.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <new>
#include <utility>

#include <DX12/DX12Backend.h>
#include <DX12/DX12CommandPool.h>
#include <DX12/DX12RenderDevice.h>
#include <Foundation/Uuid.h>

namespace cue::dx12
{
/// @brief 提出した Copy の宛先と転送元を Command の完了まで維持する
struct SceneMaterialTransfer final
{
    std::shared_ptr<const SceneMaterialSet> materials;
    std::vector<DX12TextureUpload> textures;
    std::unique_ptr<DX12GpuResource> staging;
};

namespace
{
constexpr std::size_t k_maxMaterialAssets = 4095;
static_assert(sizeof(SceneMaterialRecord) == 20 && offsetof(SceneMaterialRecord, textureIndex) == 16);

/// @brief 描画時の読み取りへ引き渡せるよう Copy の前後を COMMON で揃える
void transition(ID3D12GraphicsCommandList &a_list, ID3D12Resource &a_resource, D3D12_RESOURCE_STATES a_before,
                D3D12_RESOURCE_STATES a_after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {&a_resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a_before, a_after};
    a_list.ResourceBarrier(1, &barrier);
}

/// @brief Material レコードの新しい世代を転送可能な状態にする
[[nodiscard]] Result<void> prepare_records(ID3D12Device &a_device, SceneMaterialSet &a_materials,
                                          SceneMaterialTransfer &a_transfer)
{
    using R = Result<void>;
    // Root SRV が読む連続レコード用に、新しい Default Buffer と転送元の Upload Buffer を用意する
    const auto bytes = std::as_bytes(std::span{a_materials.values});
    auto destination = DX12GpuResource::create_buffer(a_device, {bytes.size()}, L"CueEngine Material Table");
    if (!destination.has_value())
        return R::failure(*destination.try_error());
    auto staging = DX12GpuResource::create_buffer(a_device, {bytes.size(), GpuMemoryUsage::Upload},
                                                  L"CueEngine Material Table Upload");
    if (!staging.has_value())
        return R::failure(*staging.try_error());
    auto written = (*staging.try_value())->write(0, bytes);
    if (!written.has_value())
        return written;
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

void SceneMaterialUpdate::release_staging() noexcept
{
    if (!transfer)
        return;
    // Command Pool 側が同じ提出レコードを保持中でも、Copy の完了後なら Upload Buffer を直ちに返せる
    transfer->textures.clear();
    transfer->staging.reset();
    transfer->materials.reset();
    transfer.reset();
}

Result<SceneMaterialUpdate> submit_scene_materials(DX12Backend &a_backend,
    DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers, bool a_keepUnusedTextures)
{
    using R = Result<SceneMaterialUpdate>;
    if (a_materials.size() > k_maxMaterialAssets)
        return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.capacity"});
    try
    {
        // Material の Asset ID と Texture の内容を確認してから GPU 資源を準備する
        auto materials = std::make_shared<SceneMaterialSet>();
        sceneTextureSources textureSources;
        for (const auto &material : a_materials)
        {
            if (material.assetId.empty() || !std::ranges::all_of(material.baseColor, [](float a_value)
                { return std::isfinite(a_value) && a_value >= 0.0f && a_value <= 1.0f; }))
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.definition:" + material.assetId});
            const auto index = static_cast<std::uint32_t>(materials->ids.size()) + 1;
            if (!materials->ids.emplace(material.assetId, index).second)
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.duplicate_id:" + material.assetId});
            if (!material.texture)
                continue;
            const auto &assetId = material.texture->assetId;
            if (!is_valid_uuid_text(assetId))
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.texture_id:" + assetId});
            const auto [texture, inserted] = textureSources.try_emplace(assetId, material.texture);
            if (!inserted && !same_scene_texture(*texture->second, *material.texture))
                return R::failure({ErrorCategory::InvalidArgument, "SceneMaterials.texture_conflict:" + assetId});
        }

        auto &device = *a_backend.get_resource_context()->device.device();
        auto textureUpdate = a_texturePool.prepare(device, textureSources, !a_keepUnusedTextures || a_materials.empty());
        if (!textureUpdate.has_value())
            return R::failure(*textureUpdate.try_error());
        auto textures = textureUpdate.take_value();
        materials->textures = std::move(textures.table);

        // CPU では Texture の世代を扱い、GPU に渡す Material Record では SRV Slot へ変換する
        materials->values.reserve(a_materials.size() + 1);
        materials->values.push_back({{1, 1, 1, 1}, 0});
        for (const auto &material : a_materials)
        {
            DX12TextureHandle handle;
            if (material.texture)
                handle = materials->textures->find(material.texture->assetId);
            materials->values.push_back({material.baseColor, materials->textures->shader_index(handle)});
        }

        const bool recordsChanged = !a_previous || a_previous->values != materials->values;
        if (!recordsChanged)
        {
            if (a_previous->textures == materials->textures && a_previous->ids == materials->ids)
                return R::success({a_previous, {}, {}});
            materials->records = a_previous->records;
        }

        // SRV が同じ Slot のまま Texture だけ差し替わる場合は、既存の Material Buffer を再利用する
        if (recordsChanged || !textures.uploads.empty())
        {
            auto transfer = std::make_shared<SceneMaterialTransfer>();
            transfer->materials = materials;
            transfer->textures = std::move(textures.uploads);
            if (recordsChanged)
            {
                auto prepared = prepare_records(device, *materials, *transfer);
                if (!prepared.has_value())
                    return R::failure(*prepared.try_error());
            }
            auto submitted = submit_transfers(a_backend, transfer, a_transfers);
            if (!submitted.has_value())
                return R::failure(*submitted.try_error());
            return R::success({std::move(materials), submitted.take_value(), std::move(transfer)});
        }
        return R::success({std::move(materials), {}, {}});
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneMaterials.create_allocation"});
    }
}

Result<std::shared_ptr<const SceneMaterialSet>> create_scene_materials(DX12Backend &a_backend,
    DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers)
{
    using R = Result<std::shared_ptr<const SceneMaterialSet>>;
    auto submitted = submit_scene_materials(a_backend, a_texturePool, a_previous, a_materials, a_transfers, true);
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
