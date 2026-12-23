#include "DX12ScenePicking.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <utility>

#include <DX12/DX12FrameGraphContext.h>

namespace cue::dx12
{
DX12ScenePicking::DX12ScenePicking(std::size_t a_frameCount) : m_frames(a_frameCount)
{
}

Result<void> DX12ScenePicking::setup_targets(FrameGraphBuilder &a_builder, GraphicsPipelineStateDesc a_pipeline,
                                              ShaderCompileDesc a_pixel)
{
    GpuTexture2DDesc color;
    color.width = 1;
    color.height = 1;
    color.format = GpuTextureFormat::Rgba32Float;
    color.isRenderTarget = true;
    color.clearColor = {};
    auto target = a_builder.create_transient_texture2d("Scene.Pick.Pixel", color);
    if (!target.has_value())
    {
        return Result<void>::failure(*target.try_error());
    }
    m_color = target.take_value();
    GpuTexture2DDesc depth;
    depth.width = 1;
    depth.height = 1;
    depth.format = GpuTextureFormat::D32Float;
    depth.isDepthStencil = true;
    auto depthTarget = a_builder.create_transient_texture2d("Scene.Pick.Depth", depth);
    if (!depthTarget.has_value())
    {
        return Result<void>::failure(*depthTarget.try_error());
    }
    m_depth = depthTarget.take_value();
    auto vertex = a_builder.create_shader_blob(
        {"Scene.Pick.VS", "Hlsl/ScenePicking.hlsl", "vs_pick", ShaderStage::Vertex});
    if (!vertex.has_value())
    {
        return Result<void>::failure(*vertex.try_error());
    }
    // 既存 PS の Texture Table のサイズ指定を引き継ぐ
    a_pixel.name = "Scene.Pick.PS";
    a_pixel.filePath = "Hlsl/ScenePicking.hlsl";
    a_pixel.entryPoint = "ps_pick";
    auto pixel = a_builder.create_shader_blob(std::move(a_pixel));
    if (!pixel.has_value())
    {
        return Result<void>::failure(*pixel.try_error());
    }
    a_pipeline.name = "Scene.Pick";
    a_pipeline.vertexShader = vertex.take_value();
    a_pipeline.pixelShader = pixel.take_value();
    // 元の Forward PSO に速度の出力先があっても、選択結果は ID の 1 枚だけ
    a_pipeline.renderTargetFormat = color.format;
    a_pipeline.additionalRenderTargetFormats.clear();
    auto pipeline = a_builder.create_graphics_pipeline(std::move(a_pipeline));
    if (!pipeline.has_value())
    {
        return Result<void>::failure(*pipeline.try_error());
    }
    m_pipeline = pipeline.take_value();
    return Result<void>::success();
}

Result<void> DX12ScenePicking::describe_targets(FrameGraphBuilder &a_builder)
{
    auto color = a_builder.use(m_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    if (!color.has_value())
    {
        return color;
    }
    return a_builder.use(m_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite);
}

void DX12ScenePicking::collect(std::uint32_t a_slot)
{
    auto &frame = m_frames[a_slot];
    auto query = std::move(frame.query);
    if (!query || !frame.submitted || query.use_count() == 1)
    {
        return;
    }
    // 同じ枠を使うときには Graph が前回の Fence を確認済み。追加の GPU 待機を発生させない
    std::array<float, 4> pixel{};
    auto result = frame.readback->read(0, std::as_writable_bytes(std::span{pixel}));
    if (!result.has_value() || !std::isfinite(pixel[0]) || pixel[0] < 0 || pixel[0] > 16777216.0f)
    {
        return;
    }
    if (pixel[0] != 0)
    {
        const auto index = static_cast<std::size_t>(pixel[0]) - 1;
        // 常駐候補は Transform が Object と一対一。CPU 間引きや Billboard は記録時の対応表を使う
        if ((!frame.indices.empty() && index >= frame.indices.size()) ||
            (frame.indices.empty() && index >= frame.objectCount) ||
            !std::isfinite(pixel[1]) || pixel[1] < 0 || pixel[1] > 1)
        {
            return;
        }
        query->objectIndex = frame.indices.empty() ? index : frame.indices[index];
        query->depth = pixel[1];
        query->depthGradient = {pixel[2] * frame.width * 0.5f, -pixel[3] * frame.height * 0.5f};
        query->pixelCenter = {(2.0f * frame.x + 1.0f) / frame.width - 1.0f,
                              1.0f - (2.0f * frame.y + 1.0f) / frame.height};
    }
    query->ready.store(true, std::memory_order_release);
}

Result<void> DX12ScenePicking::bind(FrameGraphContext &a_context, ID3D12Device &a_device,
                                    const std::shared_ptr<ScenePickQuery> &a_query,
                                    std::vector<std::size_t> &a_indices, std::size_t a_objectCount)
{
    auto &frame = m_frames[a_context.frame_index()];
    if (!frame.readback)
    {
        auto buffer = DX12GpuResource::create_buffer(a_device,
            {D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, GpuMemoryUsage::Readback}, L"Scene.Pick.Readback");
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        frame.readback = buffer.take_value();
    }
    frame.query = a_query;
    frame.indices.swap(a_indices);
    frame.objectCount = a_objectCount;
    frame.submitted = false;
    frame.width = a_context.width();
    frame.height = a_context.height();
    const auto pixel = [](float a_coordinate, std::uint32_t a_size)
    {
        return (std::min)(static_cast<std::uint32_t>((a_coordinate + 1.0f) * 0.5f * a_size), a_size - 1);
    };
    frame.x = pixel(a_query->ndc.x, frame.width);
    frame.y = pixel(-a_query->ndc.y, frame.height);
    auto result = a_context.set_graphics_pipeline(m_pipeline);
    if (result.has_value())
    {
        result = a_context.set_render_targets(m_color, m_depth);
    }
    if (result.has_value())
    {
        result = a_context.clear_render_target(m_color, {});
    }
    if (result.has_value())
    {
        result = a_context.clear_depth(m_depth, 1.0f);
    }
    return result;
}

void DX12ScenePicking::set_viewport(DX12FrameGraphContext &a_context) const
{
    auto &list = a_context.command_list();
    const auto &frame = m_frames[a_context.frame_index()];
    const D3D12_VIEWPORT viewport{-static_cast<float>(frame.x), -static_cast<float>(frame.y),
                                  static_cast<float>(frame.width), static_cast<float>(frame.height), 0, 1};
    constexpr D3D12_RECT k_scissor{0, 0, 1, 1};
    list.RSSetViewports(1, &viewport);
    list.RSSetScissorRects(1, &k_scissor);
}

const char *DX12ScenePicking::name() const noexcept
{
    return "Scene.Pick.Readback";
}

QueueType DX12ScenePicking::type() const noexcept
{
    return QueueType::Graphics;
}

Result<void> DX12ScenePicking::setup(FrameGraphBuilder &)
{
    return Result<void>::success();
}

Result<void> DX12ScenePicking::describe_resources(FrameGraphBuilder &a_builder)
{
    return a_builder.use(m_color, FrameGraphAccess::Read, FrameGraphResourceState::CopySource);
}

Result<void> DX12ScenePicking::execute(FrameGraphContext &a_context)
{
    auto &frame = m_frames[a_context.frame_index()];
    if (!frame.query)
    {
        return Result<void>::success();
    }
    auto *native = dynamic_cast<DX12FrameGraphContext *>(&a_context);
    auto *pixel = native ? native->resource(m_color) : nullptr;
    if (!pixel)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Pick.context"});
    }
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = pixel;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = frame.readback->resource();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
    native->command_list().CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    return Result<void>::success();
}

void DX12ScenePicking::on_frame_submitted(std::uint32_t a_slot) noexcept
{
    m_frames[a_slot].submitted = true;
}
} // namespace cue::dx12
