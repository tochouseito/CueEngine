#include <DX12/DX12FrameGraphResources.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12GpuResourcePool.h>
#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
/// @brief create の内部でのみ空の Resource 所有者を構築する
DX12FrameGraphResources::DX12FrameGraphResources(CreateToken) noexcept
{
}

/// @brief Plan の Alias Slot を実体化し、全 Placed Resource の Activation を計画する
Result<std::unique_ptr<DX12FrameGraphResources>> DX12FrameGraphResources::create(DX12RenderDevice &a_device,
                                                                                 const FrameGraphPlan &a_plan)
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
    // Graph の一時資源を所有する専用の ResourcePool を用意する
    auto poolResult = DX12GpuResourcePool::create(a_device);
    if (!poolResult.has_value())
    {
        return GraphResult::failure(*poolResult.try_error());
    }
    try
    {
        auto graph = std::make_unique<DX12FrameGraphResources>(CreateToken{});
        graph->m_pool = poolResult.take_value();
        graph->m_device = &a_device;
        graph->m_poolResources.resize(a_plan.resources().size(), nullptr);
        graph->m_poolLeases.reserve(a_plan.resources().size());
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

        // Plan の Alias Slot ごとに同じ配置領域の実体群を生成する
        for (const auto &slot : a_plan.alias_slots())
        {
            Result<std::vector<GpuResourceHandle>> createdResult = Result<std::vector<GpuResourceHandle>>::failure(
                {ErrorCategory::InvalidState, "DX12FrameGraphResources.create.slot"});
            if (slot.kind == GpuResourceKind::Buffer)
            {
                std::vector<GpuBufferDesc> descs;
                descs.reserve(slot.resources.size());
                // 論理 Buffer の生成仕様を Slot 内の順序で集める
                for (const auto handle : slot.resources)
                {
                    descs.push_back(a_plan.resources()[handle.index].bufferDesc);
                }
                createdResult = graph->m_pool->create_alias_buffers(descs);
            }
            else
            {
                std::vector<GpuTexture2DDesc> descs;
                descs.reserve(slot.resources.size());
                // Texture の生成仕様も Slot の使用順に揃える
                for (const auto handle : slot.resources)
                {
                    descs.push_back(a_plan.resources()[handle.index].textureDesc);
                }
                createdResult = graph->m_pool->create_alias_texture2ds(descs);
            }
            if (!createdResult.has_value() || createdResult.try_value()->size() != slot.resources.size())
            {
                return GraphResult::failure(
                    createdResult.has_value()
                        ? Error{ErrorCategory::InvalidState, "DX12FrameGraphResources.create.group_size"}
                        : *createdResult.try_error());
            }
            auto created = createdResult.take_value();

            ID3D12Resource *previous = nullptr;
            for (std::size_t index = 0; index < slot.resources.size(); ++index)
            {
                const auto handle = slot.resources[index];
                const auto &planned = a_plan.resources()[handle.index];
                // Graph の生存中に Native 実体を参照する Lease を保持する
                auto leaseResult = graph->m_pool->acquire(created[index], GpuResourceAccess::Write);
                if (!leaseResult.has_value())
                {
                    return GraphResult::failure(*leaseResult.try_error());
                }
                auto lease = leaseResult.take_value();
                auto *resource = dynamic_cast<DX12GpuResource *>(lease->resource());
                if (!resource || !resource->resource())
                {
                    return GraphResult::failure(
                        {ErrorCategory::InvalidState, "DX12FrameGraphResources.create.pool_resource"});
                }
                graph->m_poolResources[handle.index] = resource;
                graph->m_poolLeases.push_back(std::move(lease));
                D3D12_RESOURCE_BARRIER activation{};
                activation.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                activation.Aliasing.pResourceBefore = previous;
                activation.Aliasing.pResourceAfter = resource->resource();
                graph->m_barriers[*planned.firstUse].push_back(activation);
                previous = activation.Aliasing.pResourceAfter;
            }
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
            if (previous >= required)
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
            const auto doubled = previous <= (std::numeric_limits<std::uint64_t>::max)() / 2 ? previous * 2 : 0;
            desc.byteSize = (std::max)(required, doubled);
            auto created = DX12GpuResource::create_buffer(*m_device->device(), desc, L"CueEngine FrameGraph Buffer");
            if (!created.has_value() && desc.byteSize != required)
            {
                // 確保の余裕が足りなければ、今回必要な容量だけで試す
                desc.byteSize = required;
                created = DX12GpuResource::create_buffer(*m_device->device(), desc, L"CueEngine FrameGraph Buffer");
            }
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            pending.emplace_back(index, created.take_value());
        }
        for (auto &[index, buffer] : pending)
        {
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
    if (m_completion)
    {
        // 最後の提出が終わるまで一時 Resource の所有を解除しない
        auto result = m_completion->wait();
        if (!result.has_value())
        {
            return result;
        }
    }
    m_barriers.clear();
    m_poolResources.clear();
    m_poolLeases.clear();
    m_growingBuffers.clear();
    if (m_pool)
    {
        // Lease の返却後に Pool の資源をまとめて停止する
        auto result = m_pool->shutdown();
        if (!result.has_value())
        {
            return result;
        }
        m_pool.reset();
    }
    m_completion.reset();
    m_isClosed = true;
    return Result<void>::success();
}
} // namespace cue::dx12
