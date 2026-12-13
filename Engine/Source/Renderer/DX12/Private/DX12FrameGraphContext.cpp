#include <DX12/DX12FrameGraphContext.h>

#include <algorithm>
#include <cmath>
#include <limits>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12FrameGraphFrames.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PipelineManager.h>

namespace cue::dx12
{
/// @brief Pass が参照する情報を記録期間へ限定する
DX12FrameGraphContext::DX12FrameGraphContext(const DX12FrameGraphRecordContext &a_record) noexcept
    : FrameGraphContext(a_record.width, a_record.height, a_record.frameIndex, a_record.command),
      m_command(&a_record.command), m_resources(&a_record.resources), m_plan(&a_record.plan), m_pass(&a_record.pass),
      m_frames(&a_record.frames), m_pipelines(&a_record.pipelines)
{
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
    if (!allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) ||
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
    if (!allows(a_target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) || !resource(a_target) ||
        m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording ||
        !m_command->command_list())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.set_render_target"});
    }
    auto rtvResult = m_frames->rtv(frame_index(), a_target);
    if (!rtvResult.has_value())
    {
        return Result<void>::failure(*rtvResult.try_error());
    }
    // 現在の PSO と描画先 Texture の Format を照合する
    const auto targetFormat = m_plan->resources()[a_target.index].textureDesc.format;
    if (m_pipelineFormat && *m_pipelineFormat != targetFormat)
    {
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_target.format"});
    }
    if (m_pipeline.is_valid())
    {
        auto depth = m_pipelines->validate_depth_target(m_pipeline, std::nullopt);
        if (!depth.has_value())
            return depth;
    }
    const auto rtv = *rtvResult.try_value();
    m_depthFormat.reset();
    m_targetFormat = targetFormat;
    command_list().OMSetRenderTargets(1, &rtv, false, nullptr);
    return Result<void>::success();
}

/// @brief DepthWrite の宣言と最適化 Clear 値を照合して Clear する
Result<void> DX12FrameGraphContext::clear_depth(FrameGraphResourceHandle a_depth, float a_value)
{
    if (!allows(a_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite) ||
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

/// @brief 記録前に両描画先の宣言と寸法を検証して Bind する
Result<void> DX12FrameGraphContext::set_render_targets(FrameGraphResourceHandle a_color,
                                                       FrameGraphResourceHandle a_depth)
{
    if (!allows(a_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite) || !resource(a_depth) ||
        !resource(a_color) || resource(a_depth)->GetDesc().Width != resource(a_color)->GetDesc().Width ||
        resource(a_depth)->GetDesc().Height != resource(a_color)->GetDesc().Height)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_targets"});
    auto dsv = m_frames->dsv(frame_index(), a_depth);
    if (!dsv.has_value())
        return Result<void>::failure(*dsv.try_error());
    auto rtv = m_frames->rtv(frame_index(), a_color);
    if (!rtv.has_value())
        return Result<void>::failure(*rtv.try_error());
    if (!allows(a_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget) ||
        m_command->type() != QueueType::Graphics || m_command->state() != CommandState::Recording)
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.set_render_targets.color"});
    const auto targetFormat = m_plan->resources()[a_color.index].textureDesc.format;
    if (m_pipelineFormat && *m_pipelineFormat != targetFormat)
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument, "DX12FrameGraphContext.set_render_targets.format"});
    const auto depthFormat = m_plan->resources()[a_depth.index].textureDesc.format;
    if (m_pipeline.is_valid())
    {
        auto compatible = m_pipelines->validate_depth_target(m_pipeline, depthFormat);
        if (!compatible.has_value())
            return compatible;
    }
    m_targetFormat = targetFormat;
    m_depthFormat = depthFormat;
    command_list().OMSetRenderTargets(1, rtv.try_value(), false, dsv.try_value());
    return Result<void>::success();
}

/// @brief ShaderRead の SRV を現在の Graphics Root Signature に Bind する
Result<void> DX12FrameGraphContext::bind_texture2d(FrameGraphResourceHandle a_source, std::uint32_t a_rootParameter)
{
    const bool hasShaderRead = allows(a_source, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead) ||
                               allows(a_source, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead) ||
                               allows(a_source, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
    if (!hasShaderRead || !resource(a_source) || !m_frames->srv_heap() || m_command->type() != QueueType::Graphics ||
        m_command->state() != CommandState::Recording || !m_command->command_list())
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
        ID3D12DescriptorHeap *heaps[] = {m_frames->srv_heap()};
        command_list().SetDescriptorHeaps(1, heaps);
        m_isSrvHeapBound = true;
    }
    command_list().SetGraphicsRootDescriptorTable(a_rootParameter, *srvResult.try_value());
    m_boundParameters |= std::uint64_t{1} << a_rootParameter;
    return Result<void>::success();
}

/// @brief Compute と Vertex では Non-Pixel、Pixel では Pixel の Read State が必要になる
bool DX12FrameGraphContext::allows_buffer_srv(FrameGraphResourceHandle a_handle,
                                               ShaderVisibility a_visibility) const noexcept
{
    if (allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead) ||
        allows(a_handle, FrameGraphAccess::Read, FrameGraphResourceState::GenericRead))
    {
        return true;
    }
    if (m_isComputeBound || a_visibility == ShaderVisibility::Vertex)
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
    // PSO を Command に保持させてから Graphics 状態を設定する
    auto result = m_pipelines->bind_graphics(*m_command, a_pipeline);
    if (!result.has_value())
    {
        return Result<void>::failure(*result.try_error());
    }
    m_pipeline = a_pipeline;
    m_pipelineFormat = result.take_value();
    m_targetFormat.reset();
    m_depthFormat.reset();
    m_boundParameters = 0;
    m_isComputeBound = false;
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
    m_pipelineFormat.reset();
    m_targetFormat.reset();
    m_depthFormat.reset();
    m_boundParameters = 0;
    m_isComputeBound = true;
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

/// @brief Pipeline、Target、Viewport と Root Binding が揃ってから Draw を記録する
Result<void> DX12FrameGraphContext::draw_instanced(std::uint32_t a_vertexCount, std::uint32_t a_instanceCount,
                                                   std::uint32_t a_firstVertex, std::uint32_t a_firstInstance)
{
    if (!m_pipelineFormat || !m_targetFormat || m_pipelineFormat != m_targetFormat || !m_hasViewport ||
        a_vertexCount == 0 || a_instanceCount == 0 || m_command->type() != QueueType::Graphics ||
        m_command->state() != CommandState::Recording)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.draw"});
    }
    auto depth = m_pipelines->validate_depth_target(m_pipeline, m_depthFormat);
    if (!depth.has_value())
        return depth;
    // Draw 前に必要な Root Binding の設定漏れを検出する
    auto validation = m_pipelines->validate_bindings(m_pipeline, m_boundParameters);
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
    auto validation = m_pipelines->validate_bindings(m_pipeline, m_boundParameters);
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
    return Result<void>::success();
}

/// @brief Graph の CopyDestination 宣言を使い、外部 Upload の固定状態から転送する
Result<void> DX12FrameGraphContext::copy_upload_buffer(const DX12GpuResource &a_source,
                                                       FrameGraphResourceHandle a_destination,
                                                       std::uint64_t a_byteSize, std::uint64_t a_sourceOffset,
                                                       std::uint64_t a_destinationOffset)
{
    auto *destination = resource(a_destination);
    if (!allows(a_destination, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination) || !destination ||
        !a_source.resource() || a_source.memory_usage() != GpuMemoryUsage::Upload ||
        a_source.kind() != GpuResourceKind::Buffer || destination == a_source.resource() ||
        m_command->state() != CommandState::Recording || !m_command->command_list())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.copy_upload_buffer"});
    }
    const auto &planned = m_plan->resources()[a_destination.index];
    const auto capacity = planned.frameBufferSize ? destination->GetDesc().Width : planned.bufferDesc.byteSize;
    if (planned.kind != GpuResourceKind::Buffer || planned.bufferDesc.memory == GpuMemoryUsage::Upload ||
        a_byteSize == 0 || a_destinationOffset > capacity || a_byteSize > capacity - a_destinationOffset ||
        a_sourceOffset > a_source.buffer_size() ||
        a_byteSize > a_source.buffer_size() - a_sourceOffset)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphContext.copy_upload_buffer.range"});
    }
    command_list().CopyBufferRegion(destination, a_destinationOffset, a_source.resource(), a_sourceOffset, a_byteSize);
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
    auto valid = validate_external_graphics(a_format);
    if (!a_record || !valid.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphContext.external_graphics"});
    }
    // Callback が Context API を使っても、Native 状態を後から書き換えた Cache は残さない
    // 外部描画が変更した Pipeline と Binding の追跡情報を無効化する
    const auto invalidate = [&]()
    {
        m_pipeline = {};
        m_pipelineFormat.reset();
        m_targetFormat.reset();
        m_depthFormat.reset();
        m_boundParameters = 0;
        m_isComputeBound = false;
        m_hasViewport = false;
        m_isSrvHeapBound = false;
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
