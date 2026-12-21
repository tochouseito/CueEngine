#include "DX12TexturePool.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <utility>

#include <Profiler/TransferTrace.h>

namespace cue::dx12
{
namespace
{
static_assert(k_textureDimensionLimit <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION);

struct TextureLayout final
{
    D3D12_RESOURCE_DESC description{};
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::uint64_t uploadBytes = 0;
    std::uint64_t residentBytes = 0;
};

/// @brief CPU 側の形式と色空間を D3D12 の Texture と SRV が使う形式に変換する
[[nodiscard]] DXGI_FORMAT texture_dxgi_format(TextureFormat a_format, TextureColorSpace a_colorSpace) noexcept
{
    const bool isSrgb = a_colorSpace == TextureColorSpace::Srgb;
    switch (a_format)
    {
    case TextureFormat::Rgba8:
        return isSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    case TextureFormat::Rgba16Float:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case TextureFormat::Bc1:
        return isSrgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
    case TextureFormat::Bc2:
        return isSrgb ? DXGI_FORMAT_BC2_UNORM_SRGB : DXGI_FORMAT_BC2_UNORM;
    case TextureFormat::Bc3:
        return isSrgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
    case TextureFormat::Bc4:
        return DXGI_FORMAT_BC4_UNORM;
    case TextureFormat::Bc5:
        return DXGI_FORMAT_BC5_UNORM;
    case TextureFormat::Bc7:
        return isSrgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
    }
    return DXGI_FORMAT_UNKNOWN;
}

/// @brief CPU の Mip 行と D3D12 が要求する Copy 用の配置が一致することを確認する
[[nodiscard]] Result<TextureLayout> get_texture_layout(ID3D12Device &a_device, const TextureData &a_source)
{
    using R = Result<TextureLayout>;
    const auto validated = validate_texture_data(a_source);
    if (!validated.has_value())
        return R::failure(*validated.try_error());

    TextureLayout layout;
    layout.description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    layout.description.Width = a_source.width;
    layout.description.Height = a_source.height;
    layout.description.DepthOrArraySize = a_source.isCube ? 6u : 1u;
    layout.description.MipLevels = static_cast<UINT16>(a_source.mipCount);
    layout.description.SampleDesc.Count = 1;
    layout.description.Format = texture_dxgi_format(a_source.format, a_source.colorSpace);
    const auto subresourceCount = a_source.mipCount * layout.description.DepthOrArraySize;
    layout.footprints.resize(subresourceCount);
    std::array<UINT, 6 * k_textureMipLimit> rows{};
    std::array<UINT64, 6 * k_textureMipLimit> rowBytes{};
    a_device.GetCopyableFootprints(&layout.description, 0, subresourceCount, 0, layout.footprints.data(),
                                    rows.data(), rowBytes.data(), &layout.uploadBytes);
    if (layout.uploadBytes == 0)
    {
        return R::failure({ErrorCategory::InvalidArgument, "DX12TexturePool.texture_layout"});
    }
    if (layout.uploadBytes > k_textureDataByteLimit)
    {
        return R::failure({ErrorCategory::InvalidArgument, std::string(k_textureBudgetError)});
    }
    // Copy 用の行 Padding ではなく、Default Heap が実際に予約するサイズを予算へ算入する
    const auto allocation = a_device.GetResourceAllocationInfo(0, 1, &layout.description);
    if (allocation.SizeInBytes == 0 || allocation.SizeInBytes == (std::numeric_limits<std::uint64_t>::max)())
    {
        return R::failure({ErrorCategory::InvalidArgument, "DX12TexturePool.allocation_info"});
    }
    layout.residentBytes = allocation.SizeInBytes;
    // DDS と D3D12 のどちらも Face 内の Mip が連続する
    for (std::uint32_t index = 0; index < subresourceCount; ++index)
    {
        const auto mip = index % a_source.mipCount;
        const auto subresource = texture_mip_layout(a_source.format, a_source.width, a_source.height, mip);
        if (subresource.rowCount != rows[index] || subresource.rowBytes != rowBytes[index])
            return R::failure({ErrorCategory::InvalidArgument, "DX12TexturePool.mip_layout"});
    }
    return R::success(std::move(layout));
}

/// @brief GPU に新しい Texture を配置し、Copy を記録するための資源を確保する
[[nodiscard]] Result<DX12TextureUpload> prepare_upload(ID3D12Device &a_device,
    std::shared_ptr<const TextureResource> a_source, TextureLayout &a_layout, std::uint64_t a_generation,
    std::stop_token a_stop)
{
    using R = Result<DX12TextureUpload>;
    auto texture = std::make_shared<DX12SceneTexture>();
    texture->source = std::move(a_source);
    texture->generation = a_generation;
    texture->residentBytes = a_layout.residentBytes;

    // GPU 描画用は Default Heap に固定し、CPU からの転送には一時的な Upload Buffer を用意する
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const auto created = a_device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &a_layout.description,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture->resource));
    if (FAILED(created))
        return R::failure({ErrorCategory::PlatformFailure, "DX12TexturePool.create_texture", created});
    texture->resource->SetName(L"CueEngine Scene Texture");
    auto staging = DX12GpuResource::create_buffer(a_device, {a_layout.uploadBytes, GpuMemoryUsage::Upload},
                                                  L"CueEngine Scene Texture Upload");
    if (!staging.has_value())
        return R::failure(*staging.try_error());

    // 各 Mip の Texel／Block 行を D3D12 の Placement と Row Pitch に合わせて配置する
    const auto &source = texture->source->data;
    const auto mipBytes = source.mip_bytes();
    std::vector<std::byte> padded(static_cast<std::size_t>(a_layout.uploadBytes));
    std::size_t sourceOffset = 0;
    for (std::uint32_t index = 0; index < a_layout.footprints.size(); ++index)
    {
        if (a_stop.stop_requested())
        {
            return R::failure({ErrorCategory::InvalidState, "DX12TexturePool.prepare.cancelled"});
        }
        const auto &footprint = a_layout.footprints[index];
        const auto layout = texture_mip_layout(source.format, source.width, source.height, index % source.mipCount);
        auto *destination = padded.data() + static_cast<std::size_t>(footprint.Offset);
        for (std::size_t row = 0; row < layout.rowCount; ++row)
        {
            std::memcpy(destination + row * footprint.Footprint.RowPitch, mipBytes.data() + sourceOffset,
                        layout.rowBytes);
            sourceOffset += layout.rowBytes;
        }
    }
    auto written = (*staging.try_value())->write(0, padded);
    if (!written.has_value())
        return R::failure(*written.try_error());
    return R::success({std::move(texture), staging.take_value(), std::move(a_layout.footprints)});
}

/// @brief 完成した Slot 割り当てに対応する共有 Heap を作成する
[[nodiscard]] Result<void> initialize_heap(ID3D12Device &a_device, DX12TextureTable &a_table)
{
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    desc.NumDescriptors = a_table.slotCount;
    const auto created = a_device.CreateDescriptorHeap(&desc, IID_PPV_ARGS(&a_table.heap));
    if (FAILED(created))
        return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12TexturePool.create_heap", created});
    a_table.heap->SetName(L"CueEngine Scene Texture Descriptors");
    write_scene_texture_descriptors(a_device, a_table, a_table.heap->GetCPUDescriptorHandleForHeapStart());
    return Result<void>::success();
}
} // namespace

void write_scene_texture_descriptors(ID3D12Device &a_device, const DX12TextureTable &a_table,
                                     D3D12_CPU_DESCRIPTOR_HANDLE a_start) noexcept
{
    // 新しい Heap の未登録 Slot も Null SRV で埋めて Tier 1 に対応する
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const auto stride = a_device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (const auto &texture : std::span(a_table.slots).first(a_table.slotCount - 1))
    {
        auto *resource = texture ? texture->resource.Get() : nullptr;
        const auto resourceDesc = resource ? resource->GetDesc() : D3D12_RESOURCE_DESC{};
        view.Format = resource ? resourceDesc.Format : DXGI_FORMAT_R8G8B8A8_UNORM;
        view.Texture2D.MipLevels = resource ? resourceDesc.MipLevels : 1u;
        a_device.CreateShaderResourceView(resource, &view, a_start);
        a_start.ptr += stride;
    }
    // Cube を同じ Heap に置き、Tier 1 でも既存の Descriptor 総数内へ収める
    write_scene_environment_descriptor(a_device, nullptr, a_start);
}

void write_scene_environment_descriptor(ID3D12Device &a_device, ID3D12Resource *a_cube,
                                        D3D12_CPU_DESCRIPTOR_HANDLE a_slot) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Format = a_cube ? a_cube->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT;
    view.TextureCube.MipLevels = a_cube ? a_cube->GetDesc().MipLevels : 1u;
    a_device.CreateShaderResourceView(a_cube, &view, a_slot);
}

bool same_scene_texture(const TextureResource &a_left, const TextureResource &a_right) noexcept
{
    const auto &left = a_left.data;
    const auto &right = a_right.data;
    return &a_left == &a_right || (left.width == right.width && left.height == right.height &&
        left.colorSpace == right.colorSpace && left.format == right.format && left.mipCount == right.mipCount &&
        left.isCube == right.isCube &&
        std::ranges::equal(left.mip_bytes(), right.mip_bytes()));
}

DX12TextureHandle DX12TextureTable::find(std::string_view a_assetId) const noexcept
{
    for (std::uint32_t slot = 1; slot < slotCount; ++slot)
    {
        if (slots[slot] && slots[slot]->source->assetId == a_assetId)
            return {slot, slots[slot]->generation};
    }
    return {};
}

std::uint32_t DX12TextureTable::shader_index(DX12TextureHandle a_handle) const noexcept
{
    if (a_handle.slot == 0 || a_handle.slot >= slotCount || !slots[a_handle.slot] ||
        slots[a_handle.slot]->generation != a_handle.generation)
        return 0;
    return a_handle.slot;
}

void DX12TextureUpload::record(ID3D12GraphicsCommandList &a_list) const
{
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = staging->resource();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    D3D12_TEXTURE_COPY_LOCATION target{};
    target.pResource = destination->resource.Get();
    target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    // Material の Copy Queue は COMMON から昇格し、Graphics 上の Cubemap は呼出側が明示遷移する
    for (std::uint32_t index = 0; index < footprints.size(); ++index)
    {
        source.PlacedFootprint = footprints[index];
        target.SubresourceIndex = index;
        a_list.CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    }
#if defined(CUE_ENABLE_TRACYX)
    trace_copy_recorded(destination->source->data.mip_bytes().size());
#endif
}

DX12TexturePool::DX12TexturePool(std::uint64_t a_budgetBytes, bool a_useExtendedTable) noexcept
    : m_budgetBytes(a_budgetBytes),
      m_slotCount(a_useExtendedTable ? k_extendedSceneTextureCount : k_sceneTextureCount)
{
}

Result<DX12TextureUpdate> DX12TexturePool::prepare(ID3D12Device &a_device, const sceneTextureSources &a_sources,
    bool a_clearCache, std::stop_token a_stop, const std::shared_ptr<SceneUploadBudget> &a_budget) const
{
    using R = Result<DX12TextureUpdate>;
    const auto materialSlots = m_slotCount - 1;
    if (a_sources.size() >= materialSlots)
        return R::failure({ErrorCategory::InvalidArgument, "DX12TexturePool.capacity"});

    struct TextureSlotPlan final
    {
        std::shared_ptr<const TextureResource> source;
        std::shared_ptr<const DX12SceneTexture> reused;
        TextureLayout layout;
    };
    std::array<TextureSlotPlan, k_extendedSceneTextureCount> slots;
    std::uint64_t usedBytes = 0;
    std::uint64_t uploadBytes = 0;
    std::uint64_t peakUploadBytes = 0;

    // 使用中だった Asset ID を元の Slot に割り当て、未変更なら GPU Texture を共有する
    for (const auto &[assetId, source] : a_sources)
    {
        if (source->data.isCube)
        {
            return R::failure({ErrorCategory::InvalidArgument, "DX12TexturePool.material_requires_texture2d"});
        }
        const auto handle = m_table ? m_table->find(assetId) : DX12TextureHandle{};
        if (handle.slot == 0)
            continue;
        auto &plan = slots[handle.slot];
        plan.source = source;
        const auto &previous = m_table->slots[handle.slot];
        if (same_scene_texture(*previous->source, *source))
            plan.reused = previous;
    }

    // 初めて使う Asset は空き Slot を優先し、足りないときだけ現在未使用の Slot を再利用する
    std::uint32_t nextEmpty = 1;
    std::uint32_t nextUnused = 1;
    for (const auto &[assetId, source] : a_sources)
    {
        if (m_table && m_table->find(assetId).slot != 0)
            continue;
        while (nextEmpty < materialSlots &&
               (slots[nextEmpty].source || (m_table && m_table->slots[nextEmpty])))
            ++nextEmpty;
        if (nextEmpty < materialSlots)
        {
            slots[nextEmpty++].source = source;
            continue;
        }
        while (nextUnused < materialSlots && slots[nextUnused].source)
            ++nextUnused;
        if (nextUnused == materialSlots)
            return R::failure({ErrorCategory::InvalidState, "DX12TexturePool.slot"});
        slots[nextUnused++].source = source;
    }

    // 新しい Texture を確保する前に、現 Materials が必要とする転送量を確認する
    for (auto &plan : slots)
    {
        if (a_stop.stop_requested())
        {
            return R::failure({ErrorCategory::InvalidState, "DX12TexturePool.prepare.cancelled"});
        }
        if (!plan.source)
            continue;
        std::uint64_t bytes = 0;
        if (plan.reused)
        {
            bytes = plan.reused->residentBytes;
        }
        else
        {
            auto layout = get_texture_layout(a_device, plan.source->data);
            if (!layout.has_value())
                return R::failure(*layout.try_error());
            plan.layout = layout.take_value();
            bytes = plan.layout.residentBytes;
            // 既存の転送元に、次の Texture の Upload Buffer と一時整列領域が重なる
            peakUploadBytes = (std::max)(peakUploadBytes, uploadBytes + 2 * plan.layout.uploadBytes);
            uploadBytes += plan.layout.uploadBytes;
        }
        if (bytes > m_budgetBytes - usedBytes)
        {
            return R::failure({ErrorCategory::InvalidArgument, std::string(k_textureBudgetError)});
        }
        usedBytes += bytes;
    }

    // 空いている範囲には直前の Texture を残し、Material が参照を戻したときの再転送を避ける
    DX12TextureUpdate update;
    auto reservation = SceneUploadReservation::create(a_budget, peakUploadBytes);
    if (!reservation.has_value())
    {
        return R::failure(std::move(*reservation.try_error()));
    }
    update.reservation = reservation.take_value();
    DX12TextureTable table;
    table.slotCount = m_slotCount;
    auto generation = m_generation;
    for (std::uint32_t slot = 1; slot < m_slotCount; ++slot)
    {
        if (a_stop.stop_requested())
        {
            return R::failure({ErrorCategory::InvalidState, "DX12TexturePool.prepare.cancelled"});
        }
        auto &plan = slots[slot];
        if (plan.reused)
        {
            table.slots[slot] = plan.reused;
        }
        else if (plan.source)
        {
            auto upload = prepare_upload(a_device, plan.source, plan.layout, ++generation, a_stop);
            if (!upload.has_value())
                return R::failure(*upload.try_error());
            update.uploads.push_back(upload.take_value());
            table.slots[slot] = update.uploads.back().destination;
        }
        else if (m_table && !a_clearCache)
        {
            const auto &previous = m_table->slots[slot];
            if (previous && previous->residentBytes <= m_budgetBytes - usedBytes)
            {
                table.slots[slot] = previous;
                usedBytes += previous->residentBytes;
            }
        }
    }

    table.residentBytes = usedBytes;
    update.reservation.shrink(uploadBytes);
    if (m_table && m_table->slots == table.slots)
    {
        update.table = m_table;
        return R::success(std::move(update));
    }
    auto initialized = initialize_heap(a_device, table);
    if (!initialized.has_value())
        return R::failure(*initialized.try_error());
    update.table = std::make_shared<const DX12TextureTable>(std::move(table));
    return R::success(std::move(update));
}

std::uint64_t DX12TexturePool::skybox_budget(const DX12TextureTable *a_materials) const noexcept
{
    return a_materials ? m_budgetBytes - (std::min)(m_budgetBytes, a_materials->residentBytes) : m_budgetBytes;
}

Result<DX12SkyboxUpload> DX12TexturePool::prepare_skybox(ID3D12Device &a_device,
    std::shared_ptr<const TextureResource> a_source, std::uint64_t a_residentBudgetBytes,
    const std::shared_ptr<SceneUploadBudget> &a_budget) const
{
    using R = Result<DX12SkyboxUpload>;
    if (!a_source || !a_source->data.isCube)
    {
        return R::failure({ErrorCategory::InvalidArgument, "DX12TexturePool.skybox_requires_cube"});
    }
    try
    {
        auto layout = get_texture_layout(a_device, a_source->data);
        if (!layout.has_value())
        {
            return R::failure(*layout.try_error());
        }
        if (layout.try_value()->residentBytes > a_residentBudgetBytes)
        {
            return R::failure({ErrorCategory::InvalidArgument, std::string(k_textureBudgetError)});
        }
        const auto stagingBytes = layout.try_value()->uploadBytes;
        auto reservation = SceneUploadReservation::create(a_budget, 2 * stagingBytes);
        if (!reservation.has_value())
        {
            return R::failure(*reservation.try_error());
        }
        auto upload = prepare_upload(a_device, std::move(a_source), *layout.try_value(), 0, {});
        if (!upload.has_value())
        {
            return R::failure(*upload.try_error());
        }
        reservation.try_value()->shrink(stagingBytes);
        auto skybox = std::make_shared<DX12SceneSkybox>();
        skybox->texture = upload.try_value()->destination;
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        desc.NumDescriptors = 1;
        const auto created = a_device.CreateDescriptorHeap(&desc, IID_PPV_ARGS(&skybox->heap));
        if (FAILED(created))
        {
            return R::failure({ErrorCategory::PlatformFailure, "DX12TexturePool.skybox_heap", created});
        }
        skybox->heap->SetName(L"CueEngine Skybox Descriptor");
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = layout.try_value()->description.Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.TextureCube.MipLevels = layout.try_value()->description.MipLevels;
        a_device.CreateShaderResourceView(skybox->texture->resource.Get(), &view,
                                          skybox->heap->GetCPUDescriptorHandleForHeapStart());
        return R::success({reservation.take_value(), std::move(skybox), upload.take_value()});
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "DX12TexturePool.skybox_allocation"});
    }
}

void DX12TexturePool::publish(std::shared_ptr<const DX12TextureTable> a_table) noexcept
{
    // 次の候補は、最後に採用した世代より後の番号を使う
    if (a_table)
    {
        for (const auto &texture : a_table->slots)
        {
            if (texture)
            {
                m_generation = (std::max)(m_generation, texture->generation);
            }
        }
    }
    m_table = std::move(a_table);
}
} // namespace cue::dx12
