#include <DX12/DX12FrameGraphResources.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PlacedResourceAllocator.h>
#include <DX12/DX12RenderDevice.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
/// @brief 同じ配置を共有する全実体を一単位にし、論理 Handle や記録用の View は保持しない
struct DX12FrameGraphSlot final
{
    std::vector<GpuBufferDesc> buffers;
    std::vector<GpuTexture2DDesc> textures;
    std::vector<std::unique_ptr<DX12GpuResource>> resources;

    /// @brief 生成時の全パラメーターを比較する。Aliasing のため Slot 内の順序も一致が必要
    [[nodiscard]] bool matches(const DX12FrameGraphSlot &a_requested) const
    {
        const auto sameBuffer = [](const auto &a_lhs, const auto &a_rhs)
        {
            return a_lhs.byteSize == a_rhs.byteSize && a_lhs.memory == a_rhs.memory &&
                   a_lhs.isUnorderedAccess == a_rhs.isUnorderedAccess;
        };
        const auto sameTexture = [](const auto &a_lhs, const auto &a_rhs)
        {
            return a_lhs.width == a_rhs.width && a_lhs.height == a_rhs.height &&
                   a_lhs.mipLevels == a_rhs.mipLevels && a_lhs.format == a_rhs.format &&
                   a_lhs.isRenderTarget == a_rhs.isRenderTarget && a_lhs.isShaderReadable == a_rhs.isShaderReadable &&
                   a_lhs.clearColor == a_rhs.clearColor && a_lhs.isDepthStencil == a_rhs.isDepthStencil &&
                   a_lhs.clearDepth == a_rhs.clearDepth && a_lhs.arraySize == a_rhs.arraySize &&
                   a_lhs.isUnorderedAccess == a_rhs.isUnorderedAccess;
        };
        return std::ranges::equal(buffers, a_requested.buffers, sameBuffer) &&
               std::ranges::equal(textures, a_requested.textures, sameTexture);
    }

    /// @brief Alias Slot 全体で共有する Heap を借用する
    [[nodiscard]] ID3D12Heap *heap() const noexcept
    {
        return resources.front()->placement_heap();
    }
};

/// @brief GPU が参照し終えた Slot だけを Device ごとに共有する。呼び出し側で Device の Lock を保持する
class DX12FrameGraphCache final
{
  public:
    /// @brief 同じ Heap を共有する Slot が複数あっても保持容量は一度だけ数える
    void trim(std::uint64_t a_budget)
    {
        while (m_bytes > a_budget)
        {
            erase(m_slots.begin());
        }
    }

    /// @brief 一致する Slot の所有権を一つの描画枠へ移動する
    void acquire(DX12FrameGraphSlot &a_slot)
    {
        const auto match = std::ranges::find_if(m_slots, [&](const auto &a_entry) { return a_entry->matches(a_slot); });
        if (match != m_slots.end())
        {
            auto entry = erase(match);
            a_slot.resources = std::move(entry->resources);
        }
    }

    /// @brief 余剰分を古い順に破棄する。キャッシュ用メモリが不足しても通常の解放は可能
    void recycle(std::unique_ptr<DX12FrameGraphSlot> a_slot, std::uint64_t a_budget)
    {
        auto *heap = a_slot->heap();
        if (!heap || heap->GetDesc().SizeInBytes > a_budget)
        {
            return;
        }
        const auto bytes = contains(heap) ? 0 : heap->GetDesc().SizeInBytes;
        try
        {
            m_slots.push_back(std::move(a_slot));
        }
        catch (const std::bad_alloc &)
        {
            return;
        }
        m_bytes += bytes;
        trim(a_budget);
    }

  private:
    /// @brief 同じ Heap 上に他の回収済み Slot が残っているかを調べる
    [[nodiscard]] bool contains(ID3D12Heap *a_heap) const
    {
        return std::ranges::any_of(m_slots, [&](const auto &a_slot) { return a_slot->heap() == a_heap; });
    }

    /// @brief 最後の Slot のみが Heap の保持量を減らす
    std::unique_ptr<DX12FrameGraphSlot> erase(std::vector<std::unique_ptr<DX12FrameGraphSlot>>::iterator a_slot)
    {
        auto entry = std::move(*a_slot);
        m_slots.erase(a_slot);
        if (!contains(entry->heap()))
        {
            m_bytes -= entry->heap()->GetDesc().SizeInBytes;
        }
        return entry;
    }

    std::vector<std::unique_ptr<DX12FrameGraphSlot>> m_slots;
    std::uint64_t m_bytes = 0;
};

/// @brief リサイズ前の回収済み Heap を即時解放する
void DX12FrameGraphResources::clear_reuse_cache(DX12RenderDevice &a_device)
{
    std::lock_guard lock(a_device.m_graphCacheMutex);
    a_device.m_graphCache.reset();
}

/// @brief create の内部でのみ空の Resource 所有者を構築する
DX12FrameGraphResources::DX12FrameGraphResources(CreateToken) noexcept
{
}

/// @brief Plan の Alias Slot を実体化し、全 Placed Resource の Activation を計画する
Result<std::unique_ptr<DX12FrameGraphResources>> DX12FrameGraphResources::create(DX12RenderDevice &a_device,
                                                                                 const FrameGraphPlan &a_plan,
                                                                                 std::uint64_t a_reuseBudgetBytes)
{
    using GraphResult = Result<std::unique_ptr<DX12FrameGraphResources>>;
    // Transient の各用途は Native Resource の生成時に許可されている必要がある
    for (const auto &pass : a_plan.passes())
    {
        for (const auto &use : pass.uses)
        {
            if (a_plan.resources()[use.resource.index].isImported)
            {
                continue;
            }
            const auto &resource = a_plan.resources()[use.resource.index];
            if ((use.state == FrameGraphResourceState::RenderTarget &&
                 (resource.kind != GpuResourceKind::Texture2D || !resource.textureDesc.isRenderTarget)) ||
                ((use.state == FrameGraphResourceState::DepthRead ||
                  use.state == FrameGraphResourceState::DepthWrite) &&
                 (resource.kind != GpuResourceKind::Texture2D || !resource.textureDesc.isDepthStencil)) ||
                (use.state == FrameGraphResourceState::UnorderedAccess &&
                 (resource.kind != GpuResourceKind::Buffer || !resource.bufferDesc.isUnorderedAccess)))
            {
                return GraphResult::failure(
                    {ErrorCategory::InvalidArgument, "DX12FrameGraphResources.create.unsupported_state"});
            }
        }
    }
    try
    {
        auto graph = std::make_unique<DX12FrameGraphResources>(CreateToken{});
        graph->m_reuseBudget = a_reuseBudgetBytes;
        graph->m_device = &a_device;
        graph->m_poolResources.resize(a_plan.resources().size(), nullptr);
        graph->m_slots.reserve(a_plan.alias_slots().size());
        graph->m_barriers.resize(a_plan.passes().size());
        graph->m_planId = a_plan.id();
        if (!a_plan.resources().empty())
        {
            graph->m_graphId = a_plan.resources().front().handle.graphId;
        }
        for (const auto &resource : a_plan.resources())
        {
            if (resource.firstUse && resource.frameBufferSize)
            {
                graph->m_growingIndices.push_back(resource.handle.index);
            }
        }
        graph->m_growingBuffers.resize(graph->m_growingIndices.size());

        // 未使用の Slot だけを取得する。Graph 自身が所有する間は他の Graph から見えない
        std::unique_ptr<DX12PlacedResourceAllocator> allocator;
        {
            std::lock_guard lock(a_device.m_graphCacheMutex);
            if (a_device.m_graphCache)
            {
                a_device.m_graphCache->trim(a_reuseBudgetBytes);
            }
        }
        for (const auto &slot : a_plan.alias_slots())
        {
            auto entry = std::make_unique<DX12FrameGraphSlot>();
            for (const auto handle : slot.resources)
            {
                const auto &resource = a_plan.resources()[handle.index];
                if (slot.kind == GpuResourceKind::Buffer)
                {
                    entry->buffers.push_back(resource.bufferDesc);
                }
                else
                {
                    entry->textures.push_back(resource.textureDesc);
                }
            }
            if (a_reuseBudgetBytes)
            {
                std::lock_guard lock(a_device.m_graphCacheMutex);
                if (a_device.m_graphCache)
                {
                    a_device.m_graphCache->acquire(*entry);
                }
            }
            if (entry->resources.empty())
            {
                // 物理配置は従来と同じ Allocator を利用する。Graph 内の一時資源は Slot が専有する
                if (!allocator)
                {
                    auto created = DX12PlacedResourceAllocator::create(a_device);
                    if (!created.has_value())
                    {
                        return GraphResult::failure(*created.try_error());
                    }
                    allocator = created.take_value();
                }
                auto created = slot.kind == GpuResourceKind::Buffer
                                   ? allocator->create_alias_buffers(entry->buffers)
                                   : allocator->create_alias_texture2ds(entry->textures);
                if (!created.has_value())
                {
                    return GraphResult::failure(*created.try_error());
                }
                entry->resources = created.take_value();
            }
            if (entry->resources.size() != slot.resources.size())
            {
                return GraphResult::failure({ErrorCategory::InvalidState, "DX12FrameGraphResources.create.group_size"});
            }
            // 新 Plan の Handle と Activation は再利用せず、新しい実行順に従って毎回再構成する
            ID3D12Resource *previous = nullptr;
            for (std::size_t index = 0; index < slot.resources.size(); ++index)
            {
                const auto handle = slot.resources[index];
                const auto &planned = a_plan.resources()[handle.index];
                auto *resource = entry->resources[index].get();
                if (!resource || !resource->resource())
                {
                    return GraphResult::failure(
                        {ErrorCategory::InvalidState, "DX12FrameGraphResources.create.pool_resource"});
                }
                // Alias 後の未初期化などを Debug Layer の報告から論理リソースまで追えるようにする
                if (!planned.name.empty())
                {
                    const auto label = utf8_to_utf16(planned.name);
                    if (label.has_value())
                    {
                        resource->resource()->SetName(label.try_value()->c_str());
                    }
                }
                graph->m_poolResources[handle.index] = resource;
                D3D12_RESOURCE_BARRIER activation{};
                activation.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                activation.Aliasing.pResourceBefore = previous;
                activation.Aliasing.pResourceAfter = resource->resource();
                graph->m_barriers[*planned.firstUse].push_back(activation);
                previous = activation.Aliasing.pResourceAfter;
            }
            graph->m_slots.push_back(std::move(entry));
        }
        return GraphResult::success(std::move(graph));
    }
    catch (const std::bad_alloc &)
    {
        return GraphResult::failure({ErrorCategory::PlatformFailure, "DX12FrameGraphResources.create.allocation"});
    }
}

/// @brief GPU が参照中の Native Resource を先に解放しない
DX12FrameGraphResources::~DX12FrameGraphResources()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("DX12FrameGraphResources.shutdown", *result.try_error(), LogLevel::Fatal);
        std::terminate();
    }
}

/// @brief Graph ID と Index を検証して所有する一時 Resource を貸す
DX12GpuResource *DX12FrameGraphResources::resource(FrameGraphResourceHandle a_handle) const noexcept
{
    if (m_isClosed || a_handle.graphId != m_graphId || a_handle.graphId == 0 ||
        a_handle.index >= m_poolResources.size())
    {
        return nullptr;
    }
    return m_poolResources[a_handle.index];
}

/// @brief 使用中の実体には触れず、再利用待ちだけを予算に収める
void DX12FrameGraphResources::set_reuse_budget(std::uint64_t a_bytes) noexcept
{
    m_reuseBudget = a_bytes;
    trim_buffers(a_bytes);
    if (m_device && !m_isClosed)
    {
        std::lock_guard lock(m_device->m_graphCacheMutex);
        if (m_device->m_graphCache)
        {
            m_device->m_graphCache->trim(a_bytes);
        }
    }
}

/// @brief 一時的な空き容量の確保で他の Graph の回収済み Slot を破棄しない
void DX12FrameGraphResources::trim_buffers(std::uint64_t a_bytes) noexcept
{
    while (m_cachedBytes > a_bytes)
    {
        m_cachedBytes -= m_cachedBuffers.front().allocationBytes;
        m_cachedBuffers.erase(m_cachedBuffers.begin());
    }
}

/// @brief 再利用待ちの容量を返す
std::uint64_t DX12FrameGraphResources::cached_buffer_bytes() const noexcept
{
    return m_cachedBytes;
}

/// @brief 既存の GPU 枠の完了を確認してから、新しい容量を一括公開する
Result<void> DX12FrameGraphResources::prepare_buffers(const FrameGraphPlan &a_plan)
{
    if (!matches_plan(a_plan))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphResources.prepare_buffers.plan"});
    }
    try
    {
        std::vector<std::pair<std::size_t, std::unique_ptr<DX12GpuResource>>> pending;
        for (std::size_t index = 0; index < m_growingIndices.size(); ++index)
        {
            const auto &planned = a_plan.resources()[m_growingIndices[index]];
            const auto required = (std::max)(planned.bufferDesc.byteSize, planned.frameBufferSize());
            const auto &buffer = m_growingBuffers[index];
            const auto previous = buffer ? buffer->buffer_size() : 0;
            // 小さい揺らぎでは増設済みの領域を維持する。履歴依存の入力は縮小しない
            const bool shrink = planned.allowsRecycling && previous > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
                                required <= previous / 4;
            if (previous >= required && !shrink)
            {
                continue;
            }
            if (pending.empty() && m_completion)
            {
                const auto status = m_completion->completion_status();
                if (!status.has_value())
                {
                    return Result<void>::failure(*status.try_error());
                }
                if (!*status.try_value())
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidState, "DX12FrameGraphResources.prepare_buffers.in_flight"});
                }
            }
            auto desc = planned.bufferDesc;
            const auto doubled = !shrink && previous <= (std::numeric_limits<std::uint64_t>::max)() / 2
                                     ? previous * 2 : 0;
            desc.byteSize = (std::max)(required, doubled);
            if (planned.allowsRecycling)
            {
                // 同じ容量、Heap、型、アクセス権だけを貸し出す。生存する参照や View は持たない
                const auto match = std::find_if(m_cachedBuffers.begin(), m_cachedBuffers.end(),
                    [&desc](const CachedBuffer &a_cached)
                    {
                        const auto native = a_cached.resource->resource()->GetDesc();
                        const auto flags = desc.isUnorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                                                   : D3D12_RESOURCE_FLAG_NONE;
                        return native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                               native.Format == DXGI_FORMAT_UNKNOWN && native.Width == desc.byteSize &&
                               native.Flags == flags && a_cached.resource->memory_usage() == desc.memory;
                    });
                if (match != m_cachedBuffers.end())
                {
                    pending.emplace_back(index, std::move(match->resource));
                    m_cachedBytes -= match->allocationBytes;
                    m_cachedBuffers.erase(match);
                    continue;
                }
            }
            auto created = DX12GpuResource::create_buffer(*m_device->device(), desc, L"CueEngine FrameGraph Buffer");
            if (!created.has_value() && (desc.byteSize != required || m_cachedBytes != 0))
            {
                // 予算が逼迫した場合は予備を全て返し、必要な容量だけで試す
                m_cachedBuffers.clear();
                m_cachedBytes = 0;
                desc.byteSize = required;
                created = DX12GpuResource::create_buffer(*m_device->device(), desc, L"CueEngine FrameGraph Buffer");
            }
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            pending.emplace_back(index, created.take_value());
        }
        if (!pending.empty())
        {
            // 一括公開を始めた後は、保持リストの拡張失敗を起こさない
            m_cachedBuffers.reserve(m_cachedBuffers.size() + pending.size());
        }
        for (auto &[index, buffer] : pending)
        {
            auto &old = m_growingBuffers[index];
            if (old && m_reuseBudget && a_plan.resources()[m_growingIndices[index]].allowsRecycling)
            {
                const auto native = old->resource()->GetDesc();
                const auto bytes = m_device->device()->GetResourceAllocationInfo(0, 1, &native).SizeInBytes;
                if (bytes > 0 && bytes <= m_reuseBudget)
                {
                    const auto limit = m_reuseBudget;
                    trim_buffers(limit - bytes);
                    m_cachedBuffers.push_back({std::move(old), bytes});
                    m_cachedBytes += bytes;
                }
            }
            m_poolResources[m_growingIndices[index]] = buffer.get();
            m_growingBuffers[index] = std::move(buffer);
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure(
            {ErrorCategory::PlatformFailure, "DX12FrameGraphResources.prepare_buffers.allocation"});
    }
}

/// @brief Pass の実行前に必要な Activation を記録順のまま返す
std::span<const D3D12_RESOURCE_BARRIER> DX12FrameGraphResources::barriers_before_pass(
    std::size_t a_passIndex) const noexcept
{
    if (m_isClosed || a_passIndex >= m_barriers.size())
    {
        return {};
    }
    return m_barriers[a_passIndex];
}

/// @brief 別の Build 結果から作られた Alias Barrier の混入を防ぐ
bool DX12FrameGraphResources::matches_plan(const FrameGraphPlan &a_plan) const noexcept
{
    return !m_isClosed && a_plan.id() != 0 && a_plan.id() == m_planId;
}

/// @brief 同じ Queue への最後の Submit の完了点を保持する
Result<void> DX12FrameGraphResources::mark_submitted(std::shared_ptr<ICommandCompletion> a_completion)
{
    if (m_isClosed || !a_completion)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphResources.mark_submitted"});
    }
    m_completion = std::move(a_completion);
    return Result<void>::success();
}

/// @brief 登録済み Completion が終わってから Barrier の Pointer と Resource を解放する
Result<void> DX12FrameGraphResources::shutdown()
{
    if (m_isClosed)
    {
        return Result<void>::success();
    }
    bool removed = m_device && is_device_removed(m_device->device());
    if (m_completion && !removed)
    {
        // 最後の提出が終わるまで一時 Resource の所有を解除しない
        auto result = m_completion->wait();
        removed = m_device && is_device_removed(m_device->device());
        if (!result.has_value() && !removed)
        {
            return result;
        }
    }
    m_barriers.clear();
    m_poolResources.clear();
    m_growingBuffers.clear();
    trim_buffers(0);
    if (!removed && m_reuseBudget && m_device && !m_slots.empty())
    {
        // 喪失した Device の資源は再利用せず、未確認の待機失敗なら元の Graph が所有し続ける
        std::lock_guard lock(m_device->m_graphCacheMutex);
        auto &cache = m_device->m_graphCache;
        try
        {
            if (!cache)
            {
                cache = std::make_shared<DX12FrameGraphCache>();
            }
            for (auto &slot : m_slots)
            {
                cache->recycle(std::move(slot), m_reuseBudget);
            }
        }
        catch (const std::bad_alloc &)
        {
            // キャッシュは任意のため、そのまま解放して終了する
        }
    }
    m_slots.clear();
    m_completion.reset();
    m_isClosed = true;
    return Result<void>::success();
}
} // namespace cue::dx12
