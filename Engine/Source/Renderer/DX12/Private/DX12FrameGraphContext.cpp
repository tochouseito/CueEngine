#include <DX12/DX12FrameGraphContext.h>

#include <algorithm>
#include <cmath>
#include <limits>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12FrameGraphFrames.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PipelineManager.h>
#include <Profiler/TracyProfiling.h>
#include <Profiler/TransferTrace.h>
#include <RHI/MeshPool.h>

#include "DX12GpuDiagnostics.h"

namespace cue::dx12
{
/// @brief Pass が参照する情報を記録期間へ限定する
DX12FrameGraphContext::DX12FrameGraphContext(const DX12FrameGraphRecordContext &a_record) noexcept
    : FrameGraphContext(a_record.width, a_record.height, a_record.frameIndex, a_record.command),
      m_command(&a_record.command), m_resources(&a_record.resources), m_plan(&a_record.plan), m_pass(&a_record.pass),
      m_frames(&a_record.frames), m_pipelines(&a_record.pipelines), m_diagnostics(a_record.diagnostics),
      m_passIndex(a_record.passIndex)
{
}

/// @brief 宣言した順に RTV を並べ、D32 の場合は Stencil を使用しない。検証完了前には記録しない
bool DX12FrameGraphContext::begin_native_render_pass()
{
    if (!m_frames->supports_native_render_pass() || m_command->type() != QueueType::Graphics ||
        m_command->state() != CommandState::Recording || !m_command->command_list() || m_renderPass)
    {
        return false;
    }
    std::array<D3D12_RENDER_PASS_RENDER_TARGET_DESC, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> colors{};
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth{};
    UINT count = 0;
    bool hasDepth = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    for (const auto &use : m_pass->uses)
    {
        if (!use.attachment)
        {
            // UAV 等を併用する Pass は従来の命令列で記録する
            if (use.access == FrameGraphAccess::Write || use.state == FrameGraphResourceState::UnorderedAccess)
            {
                return false;
            }
            continue;
        }
        auto *texture = resource(use.resource);
        const auto &desc = m_plan->resources()[use.resource.index].textureDesc;
        if (!texture || (width && (width != desc.width || height != desc.height)))
        {
            return false;
        }
        width = desc.width;
        height = desc.height;
        D3D12_RENDER_PASS_BEGINNING_ACCESS begin{};
        D3D12_RENDER_PASS_ENDING_ACCESS end{};
        begin.Type = use.attachment->load == FrameGraphLoad::Clear ? D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR
                   : use.attachment->load == FrameGraphLoad::Discard ? D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD
                                                                    : D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
        end.Type = use.attachment->store == FrameGraphStore::Discard ? D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD
                                                                      : D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        if (desc.isDepthStencil)
        {
            auto dsv = m_frames->dsv(frame_index(), use.resource);
            if (hasDepth || !dsv.has_value())
            {
                return false;
            }
            if (use.attachment->load == FrameGraphLoad::Clear)
            {
                begin.Clear.ClearValue.Format = DXGI_FORMAT_D32_FLOAT;
                begin.Clear.ClearValue.DepthStencil.Depth = desc.clearDepth;
            }
            depth.cpuDescriptor = dsv.take_value();
            depth.DepthBeginningAccess = begin;
            depth.DepthEndingAccess = end;
            depth.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
            depth.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
            hasDepth = true;
        }
        else
        {
            auto rtv = m_frames->rtv(frame_index(), use.resource);
            if (count >= colors.size() || !rtv.has_value())
            {
                return false;
            }
            if (use.attachment->load == FrameGraphLoad::Clear)
            {
                begin.Clear.ClearValue.Format = texture->GetDesc().Format;
                std::copy(desc.clearColor.begin(), desc.clearColor.end(), begin.Clear.ClearValue.Color);
            }
            colors[count++] = {rtv.take_value(), begin, end};
        }
    }
    if ((!count && !hasDepth) || FAILED(command_list().QueryInterface(IID_PPV_ARGS(&m_renderPass))))
    {
        return false;
    }
    m_renderPass->BeginRenderPass(count, count ? colors.data() : nullptr, hasDepth ? &depth : nullptr,
                                  D3D12_RENDER_PASS_FLAG_NONE);
    return true;
}

/// @brief 後続の Transition や Aliasing Barrier を記録する前に描画区間を終了する
void DX12FrameGraphContext::end_native_render_pass() noexcept
{
    if (m_renderPass)
    {
        m_renderPass->EndRenderPass();
        m_renderPass.Reset();
    }
}

/// @brief この枠での間接引数の統計の有効性を返す
bool DX12FrameGraphContext::captures_statistics() const noexcept
{
    return m_frames->captures_statistics(frame_index());
}

/// @brief Pass が宣言した間接引数と書き込み用 UAV だけを計測に使用する
Result<void> DX12FrameGraphContext::capture_draws(FrameGraphResourceHandle a_counts, std::uint32_t a_pages,
                                                  std::uint32_t a_candidates,
                                                  const FrameGraphResourceHandle *a_meshletOutput)
{
    auto *counts = indirect_buffer(a_counts);
    auto *output = a_meshletOutput && allows(*a_meshletOutput, FrameGraphAccess::Write,
                                             FrameGraphResourceState::UnorderedAccess)
        ? resource(*a_meshletOutput) : nullptr;
    if (!counts || (a_meshletOutput && !output))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.capture_draws"});
    }
    return m_frames->capture_draws(frame_index(), m_passIndex, *counts, a_pages, a_candidates, output);
}

/// @brief 実行中 Pass の Resource 使用宣言だけを許可する
bool DX12FrameGraphContext::allows(FrameGraphResourceHandle a_handle, FrameGraphAccess a_access,
                                   FrameGraphResourceState a_state) const noexcept
{
    return std::any_of(m_pass->uses.begin(), m_pass->uses.end(),
                       [a_handle, a_access, a_state](const FrameGraphUse &a_use)
                       {
                           return a_use.resource.graphId == a_handle.graphId &&
                                  a_use.resource.index == a_handle.index && a_use.access == a_access &&
                                  a_use.state == a_state;
                       });
}

/// @brief 論理 Handle と枠の RTV の対応を検証して Clear を記録する
Result<void> DX12FrameGraphContext::clear_render_target(FrameGraphResourceHandle a_target,
                                                        const std::array<float, 4> &a_color)
{
    if (m_renderPass || !allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) ||
        a_target.index >= m_plan->resources().size() || !resource(a_target) ||
        m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording ||
        !m_command->command_list())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.clear_render_target"});
    }
    // Placed RT の最適化 Clear 値と異なる色は Debug Layer 上で記録を進めない
    if (m_plan->resources()[a_target.index].textureDesc.clearColor != a_color)
    {
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument, "DX12FrameGraphContext.clear_render_target.color"});
    }
    // 宣言した RenderTarget に対応する、この Frame の RTV を取得する
    auto rtvResult = m_frames->rtv(frame_index(), a_target);
    if (!rtvResult.has_value())
    {
        return Result<void>::failure(*rtvResult.try_error());
    }
    command_list().ClearRenderTargetView(*rtvResult.try_value(), a_color.data(), 0, nullptr);
    return Result<void>::success();
}

/// @brief Pass が宣言した任意の RTV を単一描画先として Bind する
Result<void> DX12FrameGraphContext::set_render_target(FrameGraphResourceHandle a_target)
{
    return bind_render_targets(std::span{&a_target, 1}, std::nullopt);
}

/// @brief DepthWrite の宣言と最適化 Clear 値を照合して Clear する
Result<void> DX12FrameGraphContext::clear_depth(FrameGraphResourceHandle a_depth, float a_value)
{
    if (m_renderPass || !allows(a_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite) ||
        a_depth.index >= m_plan->resources().size() || !resource(a_depth) || m_command->type() != QueueType::Graphics ||
        m_command->state() != CommandState::Recording || !std::isfinite(a_value) || a_value < 0 || a_value > 1 ||
        m_plan->resources()[a_depth.index].textureDesc.clearDepth != a_value)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.clear_depth"});
    auto dsv = m_frames->dsv(frame_index(), a_depth);
    if (!dsv.has_value())
        return Result<void>::failure(*dsv.try_error());
    command_list().ClearDepthStencilView(*dsv.try_value(), D3D12_CLEAR_FLAG_DEPTH, a_value, 0, 0, nullptr);
    return Result<void>::success();
}

/// @brief 描画可能な State にある Texture だけを全体破棄する
Result<void> DX12FrameGraphContext::discard_attachment(FrameGraphResourceHandle a_target)
{
    auto *target = resource(a_target);
    if (m_renderPass || !target || m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording ||
        !m_command->command_list() ||
        (!allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) &&
         !allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite)))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.discard_attachment"});
    }
    command_list().DiscardResource(target, nullptr);
    return Result<void>::success();
}

/// @brief 記録前に両描画先の宣言と寸法を検証して Bind する
Result<void> DX12FrameGraphContext::set_render_targets(FrameGraphResourceHandle a_color,
                                                       FrameGraphResourceHandle a_depth)
{
    return bind_render_targets(std::span{&a_color, 1}, a_depth);
}

/// @brief Shader の出力順に Color Target と Depth Target を設定する
Result<void> DX12FrameGraphContext::set_render_targets(std::span<const FrameGraphResourceHandle> a_colors,
                                                       FrameGraphResourceHandle a_depth)
{
    return bind_render_targets(a_colors, a_depth);
}

Result<void> DX12FrameGraphContext::set_render_targets(std::span<const FrameGraphResourceHandle> a_colors)
{
    return bind_render_targets(a_colors, std::nullopt);
}

/// @brief 個数、形式、寸法、使用宣言を検証してから描画先を変更する
Result<void> DX12FrameGraphContext::bind_render_targets(std::span<const FrameGraphResourceHandle> a_colors,
                                                        std::optional<FrameGraphResourceHandle> a_depth)
{
    if ((a_colors.empty() && !a_depth) || a_colors.size() > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        (m_pipeline.is_valid() && (m_isComputeBound || m_pipelineFormats.size() != a_colors.size())) ||
        m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording ||
        !m_command->command_list())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.set_render_targets"});
    }
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
    std::array<ID3D12Resource *, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> textures{};
    D3D12_RESOURCE_DESC firstDesc{};
    for (std::size_t index = 0; index < a_colors.size(); ++index)
    {
        const auto color = a_colors[index];
        auto *texture = resource(color);
        if (!texture || !allows(color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) ||
            std::find(textures.begin(), textures.begin() + index, texture) != textures.begin() + index)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_targets.color"});
        }
        const auto desc = texture->GetDesc();
        if (index == 0)
        {
            firstDesc = desc;
        }
        if (desc.Width != firstDesc.Width || desc.Height != firstDesc.Height ||
            (!m_pipelineFormats.empty() &&
             m_plan->resources()[color.index].textureDesc.format != m_pipelineFormats[index]))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_targets.format"});
        }
        auto rtv = m_frames->rtv(frame_index(), color);
        if (!rtv.has_value())
        {
            return Result<void>::failure(*rtv.try_error());
        }
        textures[index] = texture;
        rtvs[index] = rtv.take_value();
    }
    std::optional<GpuTextureFormat> depthFormat;
    std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> depthHandle;
    if (a_depth)
    {
        auto *texture = resource(*a_depth);
        if (!texture || !allows(*a_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_targets.depth"});
        }
        const auto desc = texture->GetDesc();
        if (!a_colors.empty() && (desc.Width != firstDesc.Width || desc.Height != firstDesc.Height))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_targets.depth"});
        }
        auto dsv = m_frames->dsv(frame_index(), *a_depth);
        if (!dsv.has_value())
        {
            return Result<void>::failure(*dsv.try_error());
        }
        depthHandle = dsv.take_value();
        depthFormat = m_plan->resources()[a_depth->index].textureDesc.format;
    }
    if (m_pipeline.is_valid())
    {
        auto compatible = m_pipelines->validate_depth_target(m_pipeline, depthFormat);
        if (!compatible.has_value())
        {
            return compatible;
        }
    }
    if (m_renderPass)
    {
        // BeginRenderPass で固定した順序を変えず、通常経路と同じ Pipeline 検証だけを行う
        std::size_t index = 0;
        bool depth = false;
        for (const auto &use : m_pass->uses)
        {
            if (!use.attachment)
            {
                continue;
            }
            if (use.state == FrameGraphResourceState::DepthWrite)
            {
                depth = true;
                if (!a_depth || a_depth->index != use.resource.index)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.native_depth"});
                }
            }
            else if (index >= a_colors.size() || a_colors[index++].index != use.resource.index)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.native_color"});
            }
        }
        if (index != a_colors.size() || depth != a_depth.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.native_targets"});
        }
    }
    m_targetFormat = a_colors.empty() ? std::nullopt
                                     : std::optional{m_plan->resources()[a_colors.front().index].textureDesc.format};
    m_depthFormat = depthFormat;
    if (!m_renderPass)
    {
        command_list().OMSetRenderTargets(static_cast<UINT>(a_colors.size()), a_colors.empty() ? nullptr : rtvs.data(),
                                          false, depthHandle ? &*depthHandle : nullptr);
    }
    return Result<void>::success();
}

/// @brief 宣言された Texture の SRV を現在の Graphics または Compute Root Signature に Bind する
Result<void> DX12FrameGraphContext::bind_texture2d(FrameGraphResourceHandle a_source, std::uint32_t a_rootParameter)
{
    const bool hasShaderRead = allows(a_source, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead) ||
                               allows(a_source, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead) ||
                               (!m_isComputeBound && allows(a_source, FrameGraphAccess::Read,
                                                            FrameGraphResourceState::PixelShaderRead));
    if (m_hasDirectResourceHeapBinding || !hasShaderRead || !resource(a_source) || !m_frames->srv_heap() ||
        !can_bind() || m_command->type() == QueueType::Copy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.bind_texture2d"});
    }
    // 指定 Root Parameter が Texture Binding を受け付けるか検証する
    auto validation = m_pipelines->validate_texture_binding(m_pipeline, a_rootParameter);
    if (!validation.has_value())
    {
        return validation;
    }
    // この Frame の Texture SRV を Shader の参照先にする
    auto srvResult = m_frames->srv(frame_index(), a_source);
    if (!srvResult.has_value())
    {
        return Result<void>::failure(*srvResult.try_error());
    }
    if (!m_isSrvHeapBound)
    {
        m_boundParameters &= ~m_tableParameters;
        m_tableParameters = 0;
        ID3D12DescriptorHeap *heaps[] = {m_frames->srv_heap()};
        command_list().SetDescriptorHeaps(1, heaps);
        m_isSrvHeapBound = true;
    }
    const auto srv = srvResult.take_value();
    if (m_isComputeBound)
    {
        command_list().SetComputeRootDescriptorTable(a_rootParameter, srv);
    }
    else
    {
        command_list().SetGraphicsRootDescriptorTable(a_rootParameter, srv);
    }
    m_tableParameters |= std::uint64_t{1} << a_rootParameter;
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief Pixel 以外の Stage 専用の SRV は Non-Pixel の Read State を受け付ける
bool DX12FrameGraphContext::allows_buffer_srv(FrameGraphResourceHandle a_handle,
                                               ShaderVisibility a_visibility) const noexcept
{
    if (allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead) ||
        allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::GenericRead))
    {
        return true;
    }
    if (m_isComputeBound || a_visibility == ShaderVisibility::Vertex || a_visibility == ShaderVisibility::Mesh ||
        a_visibility == ShaderVisibility::Amplification)
    {
        return allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
    }
    return a_visibility == ShaderVisibility::Pixel &&
           allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
}

/// @brief Pipeline が無効化済み、または記録を終えた List への Binding を拒否する
bool DX12FrameGraphContext::can_bind() const noexcept
{
    return m_pipeline.is_valid() && m_command->state() == CommandState::Recording && m_command->command_list();
}

/// @brief Shader Visibility と一致する状態の Buffer だけを Root SRV として参照する
Result<void> DX12FrameGraphContext::bind_buffer_srv(FrameGraphResourceHandle a_source, std::uint32_t a_rootParameter)
{
    if (!can_bind())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.bind_buffer_srv.pipeline"});
    }
    auto root = m_pipelines->validate_root_parameter(m_pipeline, a_rootParameter, RootParameterType::ShaderResource);
    if (!root.has_value())
    {
        return Result<void>::failure(*root.try_error());
    }
    auto *buffer = resource(a_source);
    if (!allows_buffer_srv(a_source, *root.try_value()) || !buffer ||
        buffer->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.bind_buffer_srv"});
    }
    const auto address = buffer->GetGPUVirtualAddress();
    if (m_isComputeBound)
    {
        command_list().SetComputeRootShaderResourceView(a_rootParameter, address);
    }
    else
    {
        command_list().SetGraphicsRootShaderResourceView(a_rootParameter, address);
    }
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief 外部所有の履歴も Draw 前の Root Parameter 検証に含める
Result<void> DX12FrameGraphContext::bind_external_graphics_uav(const DX12GpuResource &a_buffer,
                                                               std::uint32_t a_rootParameter)
{
    if (m_isComputeBound)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.external_uav"});
    }
    return bind_external_buffer_uav(a_buffer, a_rootParameter);
}

/// @brief Graph をまたがず同一 Queue で順序を保証する履歴を Compute と Graphics で共用する
Result<void> DX12FrameGraphContext::bind_external_buffer_uav(const DX12GpuResource &a_buffer,
                                                            std::uint32_t a_rootParameter)
{
    if (!can_bind() || a_buffer.kind() != GpuResourceKind::Buffer ||
        a_buffer.memory_usage() != GpuMemoryUsage::Default || !a_buffer.resource() ||
        (a_buffer.resource()->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.external_uav"});
    }
    auto valid = m_pipelines->validate_root_parameter(m_pipeline, a_rootParameter, RootParameterType::UnorderedAccess);
    if (!valid.has_value())
    {
        return Result<void>::failure(*valid.try_error());
    }
    const auto address = a_buffer.resource()->GetGPUVirtualAddress();
    if (m_isComputeBound)
    {
        command_list().SetComputeRootUnorderedAccessView(a_rootParameter, address);
    }
    else
    {
        command_list().SetGraphicsRootUnorderedAccessView(a_rootParameter, address);
    }
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief 呼出側が保持する読み取り専用 Buffer を設定し、Draw の Binding 検証に反映する
Result<void> DX12FrameGraphContext::bind_external_graphics_srv(const DX12GpuResource &a_buffer,
                                                               std::uint32_t a_rootParameter)
{
    if (m_isComputeBound)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.external_srv"});
    }
    return bind_external_buffer_srv(a_buffer, a_rootParameter);
}

/// @brief 所有者が状態を保証した Buffer を設定し、Draw と Dispatch の Binding 検証に反映する
Result<void> DX12FrameGraphContext::bind_external_buffer_srv(const IGpuResource &a_buffer,
                                                             std::uint32_t a_rootParameter,
                                                             std::uint64_t a_byteOffset)
{
    const auto *buffer = dynamic_cast<const DX12GpuResource *>(&a_buffer);
    if (!can_bind() || !buffer || !buffer->belongs_to(m_pipelines->device()) ||
        buffer->kind() != GpuResourceKind::Buffer ||
        buffer->memory_usage() == GpuMemoryUsage::Readback || !buffer->resource() ||
        a_byteOffset % sizeof(std::uint32_t) != 0 || a_byteOffset >= buffer->buffer_size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.external_srv"});
    }
    auto root = m_pipelines->validate_root_parameter(m_pipeline, a_rootParameter, RootParameterType::ShaderResource);
    if (!root.has_value())
    {
        return Result<void>::failure(*root.try_error());
    }
    const auto address = buffer->resource()->GetGPUVirtualAddress() + a_byteOffset;
    if (m_isComputeBound)
    {
        command_list().SetComputeRootShaderResourceView(a_rootParameter, address);
    }
    else
    {
        command_list().SetGraphicsRootShaderResourceView(a_rootParameter, address);
    }
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief Pass に宣言された State と Native Buffer の UAV 対応を照合する
Result<void> DX12FrameGraphContext::bind_buffer_uav(FrameGraphResourceHandle a_buffer, std::uint32_t a_rootParameter)
{
    if (!can_bind())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.bind_buffer_uav.pipeline"});
    }
    auto root = m_pipelines->validate_root_parameter(m_pipeline, a_rootParameter, RootParameterType::UnorderedAccess);
    if (!root.has_value())
    {
        return Result<void>::failure(*root.try_error());
    }
    auto *buffer = resource(a_buffer);
    if ((!allows(a_buffer, FrameGraphAccess::Read, FrameGraphResourceState::UnorderedAccess) &&
         !allows(a_buffer, FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess)) ||
        !buffer)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.bind_buffer_uav"});
    }
    const auto desc = buffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.bind_buffer_uav.resource"});
    }
    const auto address = buffer->GetGPUVirtualAddress();
    if (m_isComputeBound)
    {
        command_list().SetComputeRootUnorderedAccessView(a_rootParameter, address);
    }
    else
    {
        command_list().SetGraphicsRootUnorderedAccessView(a_rootParameter, address);
    }
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief Root の型と Queue を確認した後にだけ、専用の UAV を確保する
Result<void> DX12FrameGraphContext::bind_gpu_diagnostics(std::uint32_t a_rootParameter)
{
    if (!can_bind() || !m_diagnostics || m_command->type() == QueueType::Copy || !m_pipelines->device())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GPU.Diagnostics.unavailable"});
    }
    auto root = m_pipelines->validate_root_parameter(m_pipeline, a_rootParameter, RootParameterType::UnorderedAccess);
    if (!root.has_value())
    {
        return Result<void>::failure(*root.try_error());
    }
    auto address = m_diagnostics->begin(*m_pipelines->device(), command_list(), m_passIndex);
    if (!address.has_value())
    {
        return Result<void>::failure(*address.try_error());
    }
    if (m_isComputeBound)
    {
        command_list().SetComputeRootUnorderedAccessView(a_rootParameter, address.take_value());
    }
    else
    {
        command_list().SetGraphicsRootUnorderedAccessView(a_rootParameter, address.take_value());
    }
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief 宣言された個数をまとめて設定し、未初期化の Root Constants を残さない
Result<void> DX12FrameGraphContext::set_root_constants(std::uint32_t a_rootParameter,
                                                       std::span<const std::uint32_t> a_values)
{
    if (!can_bind())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.set_root_constants.pipeline"});
    }
    auto root = m_pipelines->validate_root_parameter(m_pipeline, a_rootParameter, RootParameterType::Constants,
                                                     a_values.size());
    if (!root.has_value())
    {
        return Result<void>::failure(*root.try_error());
    }
    const auto count = static_cast<UINT>(a_values.size());
    if (m_isComputeBound)
    {
        command_list().SetComputeRoot32BitConstants(a_rootParameter, count, a_values.data(), 0);
    }
    else
    {
        command_list().SetGraphicsRoot32BitConstants(a_rootParameter, count, a_values.data(), 0);
    }
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief Pipeline の Native 実体を Command に保持して Graphics Binding を初期化する
Result<void> DX12FrameGraphContext::set_graphics_pipeline(PipelineStateHandle a_pipeline)
{
    return bind_graphics_pipeline(a_pipeline, nullptr);
}

Result<void> DX12FrameGraphContext::set_graphics_pipeline(PipelineStateHandle a_pipeline,
                                                         ID3D12DescriptorHeap &a_resourceHeap,
                                                         const DX12SamplerBinding *a_sampler)
{
    return bind_graphics_pipeline(a_pipeline, &a_resourceHeap, a_sampler);
}

Result<void> DX12FrameGraphContext::bind_graphics_pipeline(PipelineStateHandle a_pipeline,
                                                          ID3D12DescriptorHeap *a_resourceHeap,
                                                          const DX12SamplerBinding *a_sampler)
{
    // PSO を Command に保持させてから Graphics 状態を設定する
    auto result = m_pipelines->bind_graphics(*m_command, a_pipeline, a_resourceHeap, a_sampler);
    if (!result.has_value())
    {
        return Result<void>::failure(*result.try_error());
    }
    m_pipeline = a_pipeline;
    m_pipelineFormats = result.try_value()->formats;
    m_inputSlots = result.try_value()->inputSlots;
    m_targetFormat.reset();
    m_depthFormat.reset();
    m_boundParameters = a_sampler ? std::uint64_t{1} << a_sampler->rootParameter : 0;
    m_indexCapacity = 0;
    m_tableParameters = m_boundParameters;
    m_isComputeBound = false;
    m_hasDirectResourceHeapBinding = a_resourceHeap != nullptr;
    if (m_hasDirectResourceHeapBinding)
    {
        m_isSrvHeapBound = false;
    }
    return Result<void>::success();
}

/// @brief Graphics の Binding を引き継がず Compute Root と Pipeline を設定する
Result<void> DX12FrameGraphContext::set_compute_pipeline(PipelineStateHandle a_pipeline)
{
    // Compute PSO の設定成功後に Context の状態を更新する
    auto result = m_pipelines->bind_compute(*m_command, a_pipeline);
    if (!result.has_value())
    {
        return result;
    }
    m_pipeline = a_pipeline;
    m_pipelineFormats = {};
    m_targetFormat.reset();
    m_depthFormat.reset();
    m_boundParameters = 0;
    m_indexCapacity = 0;
    m_tableParameters = 0;
    m_isComputeBound = true;
    m_hasDirectResourceHeapBinding = false;
    return Result<void>::success();
}

/// @brief Native Scissor の整数範囲と Graph の描画範囲を検証する
Result<void> DX12FrameGraphContext::set_viewport_scissor(std::uint32_t a_width, std::uint32_t a_height)
{
    if (a_width == 0 || a_height == 0 || a_width > width() || a_height > height() ||
        a_width > static_cast<std::uint32_t>((std::numeric_limits<LONG>::max)()) ||
        a_height > static_cast<std::uint32_t>((std::numeric_limits<LONG>::max)()) ||
        m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.viewport"});
    }
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(a_width), static_cast<float>(a_height), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(a_width), static_cast<LONG>(a_height)};
    command_list().RSSetViewports(1, &viewport);
    command_list().RSSetScissorRects(1, &scissor);
    m_hasViewport = true;
    return Result<void>::success();
}

Result<void> DX12FrameGraphContext::set_output_viewport(FrameGraphResourceHandle a_target, std::uint32_t a_x,
                                                         std::uint32_t a_y, std::uint32_t a_width,
                                                         std::uint32_t a_height)
{
    auto *texture = resource(a_target);
    if (!texture || (!allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) &&
                     !allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite)) ||
        !a_width || !a_height || m_command->type() != QueueType::Graphics ||
        m_command->state() != CommandState::Recording)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.output_viewport"});
    }
    const auto desc = texture->GetDesc();
    if (std::uint64_t{a_x} + a_width > desc.Width || std::uint64_t{a_y} + a_height > desc.Height)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.output_bounds"});
    }
    const D3D12_VIEWPORT viewport{float(a_x), float(a_y), float(a_width), float(a_height), 0, 1};
    const D3D12_RECT scissor{LONG(a_x), LONG(a_y), LONG(a_x + a_width), LONG(a_y + a_height)};
    command_list().RSSetViewports(1, &viewport);
    command_list().RSSetScissorRects(1, &scissor);
    m_hasViewport = true;
    return Result<void>::success();
}

/// @brief Descriptor Heap を変更する前に全 Table の範囲と Root 定義を照合する
Result<void> DX12FrameGraphContext::bind_graphics_tables(ID3D12DescriptorHeap &a_heap,
                                                         std::span<const DX12GraphicsTable> a_tables,
                                                         const DX12SamplerBinding *a_sampler)
{
    if (!can_bind() || m_isComputeBound || m_hasDirectResourceHeapBinding || a_tables.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.tables"});
    }
    const auto visible = [&](ID3D12DescriptorHeap &a_tableHeap, D3D12_DESCRIPTOR_HEAP_TYPE a_type)
    {
        const auto desc = a_tableHeap.GetDesc();
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        return desc.Type == a_type && (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
               SUCCEEDED(a_tableHeap.GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == m_pipelines->device();
    };
    if (!visible(a_heap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.tables.heap"});
    }
    const auto capacity = a_heap.GetDesc().NumDescriptors;
    std::uint64_t mask = 0;
    for (const auto &table : a_tables)
    {
        if (table.rootParameter >= 64 || (mask & (std::uint64_t{1} << table.rootParameter)) ||
            table.first >= capacity || table.count == 0 || table.count > capacity - table.first ||
            !m_pipelines->validate_root_parameter(m_pipeline, table.rootParameter, RootParameterType::SrvTable,
                                                   table.count).has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.tables.srv"});
        }
        mask |= std::uint64_t{1} << table.rootParameter;
    }
    if (a_sampler && (!visible(a_sampler->heap, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
                      a_sampler->index >= a_sampler->heap.GetDesc().NumDescriptors || a_sampler->rootParameter >= 64 ||
                      !m_pipelines->validate_root_parameter(m_pipeline, a_sampler->rootParameter,
                                                            RootParameterType::SamplerTable).has_value()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.tables.sampler"});
    }

    // Heap 切替で以前の Table は無効になる。Root SRV と定数はそのまま残す
    ID3D12DescriptorHeap *heaps[] = {&a_heap, a_sampler ? &a_sampler->heap : nullptr};
    command_list().SetDescriptorHeaps(a_sampler ? 2 : 1, heaps);
    if (a_sampler)
    {
        auto handle = a_sampler->heap.GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64{a_sampler->index} *
                      m_pipelines->device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        command_list().SetGraphicsRootDescriptorTable(a_sampler->rootParameter, handle);
        mask |= std::uint64_t{1} << a_sampler->rootParameter;
    }
    const auto stride = m_pipelines->device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (const auto &table : a_tables)
    {
        auto handle = a_heap.GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64{table.first} * stride;
        command_list().SetGraphicsRootDescriptorTable(table.rootParameter, handle);
    }
    m_boundParameters = (m_boundParameters & ~m_tableParameters) | mask;
    m_tableParameters = mask;
    m_isSrvHeapBound = false;
    return Result<void>::success();
}

/// @brief 全 Stream と Index の検証を終えてから IA へ一括設定する
Result<void> DX12FrameGraphContext::bind_mesh(const MeshDrawRange &a_range, MeshVertexOrigin a_origin)
{
    if (!can_bind() || m_isComputeBound || m_command->type() != QueueType::Graphics ||
        (a_origin != MeshVertexOrigin::Page && a_origin != MeshVertexOrigin::Mesh) || a_range.baseVertex < 0 ||
        (a_range.indexFormat != MeshIndexFormat::Uint16 && a_range.indexFormat != MeshIndexFormat::Uint32))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.mesh"});
    }
    const auto address = [&](const MeshBufferView &a_view) -> D3D12_GPU_VIRTUAL_ADDRESS
    {
        const auto *buffer = dynamic_cast<const DX12GpuResource *>(a_view.resource);
        if (!buffer || !buffer->resource() || !buffer->belongs_to(m_pipelines->device()) ||
            buffer->kind() != GpuResourceKind::Buffer ||
            buffer->memory_usage() == GpuMemoryUsage::Readback || a_view.byteSize > buffer->buffer_size() ||
            !a_view.stride || !a_view.byteSize || a_view.byteSize % a_view.stride != 0)
        {
            return 0;
        }
        return buffer->resource()->GetGPUVirtualAddress();
    };
    const auto &indices = a_range.indices;
    const auto indexAddress = address(indices);
    const bool narrow = a_range.indexFormat == MeshIndexFormat::Uint16;
    if (!indexAddress || indices.stride != (narrow ? 2u : 4u) || !a_range.indexCount ||
        a_range.firstIndex >= indices.byteSize / indices.stride ||
        a_range.indexCount > indices.byteSize / indices.stride - a_range.firstIndex)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.mesh.indices"});
    }

    // Depth は Position だけ、Masked は Position と UV のように PSO が使う Stream だけを借用する
    std::array<D3D12_VERTEX_BUFFER_VIEW, 3> vertices{};
    if ((m_inputSlots & 1u) == 0 || (m_inputSlots >> vertices.size()) != 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.mesh.layout"});
    }
    auto vertexCapacity = (std::numeric_limits<std::uint32_t>::max)();
    for (std::size_t stream = 0; stream < vertices.size(); ++stream)
    {
        if ((m_inputSlots & (1u << stream)) == 0)
        {
            continue;
        }
        const auto &source = a_range.vertices[stream];
        const auto start = address(source);
        const auto base = static_cast<std::uint32_t>(a_range.baseVertex);
        if (!start || source.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
            base >= source.byteSize / source.stride)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.mesh.vertices"});
        }
        const auto offset = a_origin == MeshVertexOrigin::Mesh ? base * source.stride : 0u;
        vertices[stream] = {start + offset, source.byteSize - offset, source.stride};
        vertexCapacity = (std::min)(vertexCapacity, (source.byteSize - offset) / source.stride);
    }
    const D3D12_INDEX_BUFFER_VIEW view{indexAddress, indices.byteSize, narrow ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
    command_list().IASetVertexBuffers(0, static_cast<UINT>(vertices.size()), vertices.data());
    command_list().IASetIndexBuffer(&view);
    m_indexCapacity = indices.byteSize / indices.stride;
    m_vertexCapacity = vertexCapacity;
    m_vertexOrigin = a_origin;
    return Result<void>::success();
}

/// @brief Pipeline、Target、Viewport と Root Binding が揃っていることを確認する
Result<void> DX12FrameGraphContext::validate_draw(ShaderStage a_stage, std::uint64_t a_commandParameters) const
{
    if (!can_bind() || m_isComputeBound || (!m_targetFormat && !m_depthFormat) || !m_hasViewport ||
        m_command->type() != QueueType::Graphics)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.draw"});
    }
    auto depth = m_pipelines->validate_depth_target(m_pipeline, m_depthFormat);
    if (!depth.has_value())
    {
        return depth;
    }
    return m_pipelines->validate_bindings(m_pipeline, m_boundParameters | a_commandParameters, a_stage);
}

/// @brief 設定済みの Page の外側を参照する Draw は記録しない
Result<void> DX12FrameGraphContext::draw_indexed_instanced(std::uint32_t a_indexCount, std::uint32_t a_instanceCount,
                                                           std::uint32_t a_firstIndex, std::int32_t a_baseVertex,
                                                           std::uint32_t a_firstInstance)
{
    if (!a_indexCount || !a_instanceCount || a_firstIndex >= m_indexCapacity ||
        a_indexCount > m_indexCapacity - a_firstIndex || a_baseVertex < 0 ||
        static_cast<std::uint32_t>(a_baseVertex) >= m_vertexCapacity ||
        (m_vertexOrigin == MeshVertexOrigin::Mesh && a_baseVertex != 0))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.draw_indexed.range"});
    }
    auto validation = validate_draw(ShaderStage::Vertex, 0);
    if (!validation.has_value())
    {
        return validation;
    }
    command_list().DrawIndexedInstanced(a_indexCount, a_instanceCount, a_firstIndex, a_baseVertex, a_firstInstance);
    return Result<void>::success();
}

/// @brief 引数列と件数の両方について宣言、整列、最大読取範囲を検証する
Result<void> DX12FrameGraphContext::execute_indirect(const FrameGraphMeshCommands &a_commands)
{
    const bool mesh = a_commands.kind == MeshIndirectKind::DispatchMesh;
    if ((!mesh && (a_commands.kind != MeshIndirectKind::DrawIndexed || !m_indexCapacity ||
                   m_vertexOrigin != MeshVertexOrigin::Page || a_commands.constantCount != 1)) || !a_commands.maxCommands || !a_commands.constantCount)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.indirect.command"});
    }
    // Signature が Root 0 を設定する。その他の Parameter は通常の Draw と同じ条件で検証する
    auto valid = validate_draw(mesh ? ShaderStage::Mesh : ShaderStage::Vertex, 1);
    if (!valid.has_value())
    {
        return valid;
    }
    const auto &args = a_commands;
    const auto stride = sizeof(std::uint32_t) * std::uint64_t{args.constantCount} +
                        (mesh ? sizeof(D3D12_DISPATCH_MESH_ARGUMENTS) : sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    auto *arguments = indirect_buffer(args.arguments);
    auto *counts = indirect_buffer(args.counts);
    if (!arguments || !counts || stride != args.stride || args.argumentOffset % 4 || args.countOffset % 4 ||
        args.argumentOffset >= arguments->GetDesc().Width || args.countOffset >= counts->GetDesc().Width ||
        args.maxCommands > (arguments->GetDesc().Width - args.argumentOffset) / stride ||
        counts->GetDesc().Width - args.countOffset < sizeof(std::uint32_t) ||
        !m_pipelines->validate_root_parameter(m_pipeline, 0, RootParameterType::Constants,
                                              args.constantCount).has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.indirect.range"});
    }
    auto signature = mesh ? m_pipelines->create_mesh_dispatch_command_signature(m_pipeline, 0, args.constantCount)
                          : m_pipelines->create_mesh_command_signature(m_pipeline, 0);
    if (!signature.has_value())
    {
        return Result<void>::failure(*signature.try_error());
    }
    command_list().ExecuteIndirect(signature.try_value()->Get(), args.maxCommands, arguments, args.argumentOffset,
                                   counts, args.countOffset);
    // ExecuteIndirect が上書きした Root は後続の通常描画に引き継げない
    m_boundParameters &= ~std::uint64_t{1};
    return Result<void>::success();
}

/// @brief 頂点数と Instance 数を検証して Draw を記録する
Result<void> DX12FrameGraphContext::draw_instanced(std::uint32_t a_vertexCount, std::uint32_t a_instanceCount,
                                                   std::uint32_t a_firstVertex, std::uint32_t a_firstInstance)
{
    if (!a_vertexCount || !a_instanceCount)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.draw"});
    }
    auto validation = validate_draw(ShaderStage::Vertex, 0);
    if (!validation.has_value())
    {
        return validation;
    }
    command_list().DrawInstanced(a_vertexCount, a_instanceCount, a_firstVertex, a_firstInstance);
    return Result<void>::success();
}

/// @brief 未設定 Root Binding と D3D12 の Group 上限超過を拒否する
Result<void> DX12FrameGraphContext::dispatch(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
{
    if (!m_isComputeBound || a_x == 0 || a_y == 0 || a_z == 0 || a_x > 65535 || a_y > 65535 || a_z > 65535 ||
        m_command->type() == QueueType::Copy || m_command->state() != CommandState::Recording)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.dispatch"});
    }
    // Dispatch の前提となる Compute Pipeline と Binding を確認する
    auto validation = m_pipelines->validate_bindings(m_pipeline, m_boundParameters, ShaderStage::Compute);
    if (!validation.has_value())
    {
        return validation;
    }
    command_list().Dispatch(a_x, a_y, a_z);
    return Result<void>::success();
}

/// @brief 同一形状で別の物理 Texture にだけ Copy を記録する
Result<void> DX12FrameGraphContext::copy_texture2d(FrameGraphResourceHandle a_source,
                                                   FrameGraphResourceHandle a_destination)
{
    auto *source = resource(a_source);
    auto *destination = resource(a_destination);
    if (!allows(a_source, FrameGraphAccess::Read, FrameGraphResourceState::CopySource) ||
        !allows(a_destination, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination) || !source ||
        !destination || source == destination ||
        (m_command->type() != QueueType::Graphics && m_command->type() != QueueType::Copy) ||
        m_command->state() != CommandState::Recording || !m_command->command_list())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.copy_texture2d"});
    }
    // 全体 Copy を行えるよう、転送元と転送先の形状を照合する
    const auto sourceDesc = source->GetDesc();
    const auto destinationDesc = destination->GetDesc();
    if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        destinationDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sourceDesc.Width != destinationDesc.Width ||
        sourceDesc.Height != destinationDesc.Height || sourceDesc.Format != destinationDesc.Format ||
        sourceDesc.DepthOrArraySize != destinationDesc.DepthOrArraySize ||
        sourceDesc.MipLevels != destinationDesc.MipLevels ||
        sourceDesc.SampleDesc.Count != destinationDesc.SampleDesc.Count ||
        sourceDesc.SampleDesc.Quality != destinationDesc.SampleDesc.Quality)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.copy_texture2d.shape"});
    }
    command_list().CopyResource(destination, source);
#if defined(CUE_ENABLE_TRACYX)
    if (tracy_is_connected())
    {
        // 配置用の行末 Padding を含めず、Mip ごとの有効 Byte 数だけ数える
        const auto count = static_cast<UINT>(sourceDesc.MipLevels) * sourceDesc.DepthOrArraySize;
        for (UINT index = 0; index < count; ++index)
        {
            UINT rows = 0;
            UINT64 bytes = 0;
            m_pipelines->device()->GetCopyableFootprints(&sourceDesc, index, 1, 0, nullptr, &rows, &bytes, nullptr);
            trace_copy_recorded(bytes * rows);
        }
    }
#endif
    return Result<void>::success();
}

/// @brief Graph の CopyDestination 宣言を使い、外部 Upload の固定状態から転送する
Result<void> DX12FrameGraphContext::copy_upload_buffer(const IGpuResource &a_upload,
                                                       FrameGraphResourceHandle a_destination,
                                                       std::uint64_t a_byteSize, std::uint64_t a_sourceOffset,
                                                       std::uint64_t a_destinationOffset)
{
    const auto *source = dynamic_cast<const DX12GpuResource *>(&a_upload);
    if (!source || !source->belongs_to(m_pipelines->device()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.copy_upload_buffer.device"});
    }
    auto *destination = resource(a_destination);
    if (!allows(a_destination, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination) || !destination ||
        !source->resource() || source->memory_usage() != GpuMemoryUsage::Upload ||
        source->kind() != GpuResourceKind::Buffer || destination == source->resource() ||
        m_command->state() != CommandState::Recording || !m_command->command_list())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.copy_upload_buffer"});
    }
    const auto &planned = m_plan->resources()[a_destination.index];
    const auto capacity = planned.frameBufferSize ? destination->GetDesc().Width : planned.bufferDesc.byteSize;
    if (planned.kind != GpuResourceKind::Buffer || planned.bufferDesc.memory == GpuMemoryUsage::Upload ||
        a_byteSize == 0 || a_destinationOffset > capacity || a_byteSize > capacity - a_destinationOffset ||
        a_sourceOffset > source->buffer_size() ||
        a_byteSize > source->buffer_size() - a_sourceOffset)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.copy_upload_buffer.range"});
    }
    command_list().CopyBufferRegion(destination, a_destinationOffset, source->resource(), a_sourceOffset, a_byteSize);
    trace_copy_recorded(a_byteSize);
    return Result<void>::success();
}

/// @brief 記録中の List を返す
ID3D12GraphicsCommandList &DX12FrameGraphContext::command_list() const noexcept
{
    return *m_command->command_list();
}

/// @brief Native 記録の入口で Target を検証し、通常 Context の State Cache を引き継がない
Result<void> DX12FrameGraphContext::record_external_graphics(
    GpuTextureFormat a_format, const std::function<Result<void>(ID3D12GraphicsCommandList &)> &a_record)
{
    if (!a_record)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.external_graphics"});
    }
    auto valid = validate_external_graphics(a_format);
    if (!valid.has_value())
    {
        return valid;
    }
    // Callback が Context API を使っても、Native 状態を後から書き換えた Cache は残さない
    // 外部描画が変更した Pipeline と Binding の追跡情報を無効化する
    const auto invalidate = [&]()
    {
        m_pipeline = {};
        m_pipelineFormats = {};
        m_targetFormat.reset();
        m_depthFormat.reset();
        m_boundParameters = 0;
        m_indexCapacity = 0;
        m_tableParameters = 0;
        m_isComputeBound = false;
        m_hasViewport = false;
        m_isSrvHeapBound = false;
        m_hasDirectResourceHeapBinding = false;
    };
    invalidate();
    Result<void> result = Result<void>::success();
    try
    {
        result = a_record(command_list());
    }
    catch (...)
    {
        result = Result<void>::failure({ErrorCategory::PlatformFailure, "DX12FrameGraphContext.external_callback"});
    }
    invalidate();
    return result;
}

/// @brief 未設定 Target と不一致の Format を副作用なしで拒否する
Result<void> DX12FrameGraphContext::validate_external_graphics(GpuTextureFormat a_format) const
{
    if (m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording ||
        !m_command->command_list() || !m_targetFormat || *m_targetFormat != a_format)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.external_graphics"});
    }
    if (m_pipeline.is_valid())
        return m_pipelines->validate_depth_target(m_pipeline, m_depthFormat);
    return Result<void>::success();
}

/// @brief 検証済み対応表から Native Resource を返す
ID3D12Resource *DX12FrameGraphContext::resource(FrameGraphResourceHandle a_handle) const noexcept
{
    return m_resources->resource(a_handle);
}

/// @brief Graph が IndirectArgument へ遷移した Buffer だけを描画側へ貸す
ID3D12Resource *DX12FrameGraphContext::indirect_buffer(FrameGraphResourceHandle a_handle) const noexcept
{
    if (!allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::IndirectArgument))
    {
        return nullptr;
    }
    auto *buffer = resource(a_handle);
    return buffer && buffer->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? buffer : nullptr;
}
} // namespace cue::dx12
