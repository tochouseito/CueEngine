#pragma once

#include <utility>

#include <Foundation/DisplaySettings.h>
#include <FrameGraph/FrameGraph.h>

namespace cue
{
/// @brief FinalColorTexture を全画面三角形で BackBuffer へ描画する表示 Pass
///
/// SwapChain の Present は Graph 提出後に Host が行う
class PresentToSwapChainPass final : public FrameGraphPass
{
public:
    /// @brief 表示元と BackBuffer は setup で名前から取得する
    explicit PresentToSwapChainPass(DisplayRect a_viewport = {}) noexcept : m_viewport(a_viewport) {}

    /// @brief 診断用の名前を返す
    [[nodiscard]] const char* name() const noexcept override
    {
        return "PresentToSwapChain";
    }

    /// @brief BackBuffer を扱う Queue を返す
    [[nodiscard]] QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 表示元と描画先を取得し、Root、HLSL と Graphics Pipeline の生成を依頼する
    [[nodiscard]] Result<void> setup(FrameGraphBuilder& a_builder) override
    {
        // 共有の最終色と外部 Back Buffer の論理 Handle を取得する
        auto colorResult = a_builder.get_texture("FinalColorTexture");
        auto backResult = a_builder.get_texture("BackBuffer");
        if (!colorResult.has_value() || !backResult.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "PresentToSwapChainPass.setup"});
        }
        m_finalColor = colorResult.take_value();
        m_backBuffer = backResult.take_value();
        auto targetDesc = a_builder.texture_desc(m_backBuffer);
        if (!targetDesc.has_value())
        {
            return Result<void>::failure(*targetDesc.try_error());
        }
        if (m_viewport.width)
        {
            m_hasBars = m_viewport.width != targetDesc.try_value()->width ||
                        m_viewport.height != targetDesc.try_value()->height;
        }
        // FinalColor 用 SRV と固定 Sampler を持つ Root Signature を要求する
        RootSignatureDesc rootDesc;
        rootDesc.name = "PresentToSwapChain.Root";
        rootDesc.parameters.push_back({RootParameterType::SrvTable, ShaderVisibility::Pixel, 0});
        rootDesc.samplers.push_back({0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp});
        auto rootResult = a_builder.create_root_signature(std::move(rootDesc));
        if (!rootResult.has_value())
        {
            return Result<void>::failure(*rootResult.try_error());
        }
        auto vsResult = a_builder.create_shader_blob(
            {"PresentToSwapChain.VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vsResult.has_value())
        {
            return Result<void>::failure(*vsResult.try_error());
        }
        auto psResult = a_builder.create_shader_blob(
            {"PresentToSwapChain.PS", "Hlsl/FullscreenTriangle.hlsl", "ps_main", ShaderStage::Pixel});
        if (!psResult.has_value())
        {
            return Result<void>::failure(*psResult.try_error());
        }
        // 表示先の Format とコンパイル済み Shader から PSO を要求する
        GraphicsPipelineStateDesc pipelineDesc;
        pipelineDesc.name = "PresentToSwapChain.Pipeline";
        pipelineDesc.rootSignature = rootResult.take_value();
        pipelineDesc.vertexShader = vsResult.take_value();
        pipelineDesc.pixelShader = psResult.take_value();
        pipelineDesc.renderTargetFormat = targetDesc.try_value()->format;
        auto pipelineResult = a_builder.create_graphics_pipeline(std::move(pipelineDesc));
        if (!pipelineResult.has_value())
        {
            return Result<void>::failure(*pipelineResult.try_error());
        }
        m_pipeline = pipelineResult.take_value();
        return Result<void>::success();
    }

    /// @brief ShaderRead と RenderTarget の Access と State を宣言する
    [[nodiscard]] Result<void> describe_resources(FrameGraphBuilder& a_builder) override
    {
        auto sourceResult = a_builder.use(m_finalColor, FrameGraphAccess::Read,
                                          FrameGraphResourceState::ShaderRead);
        if (!sourceResult.has_value())
        {
            return sourceResult;
        }
        return a_builder.use(m_backBuffer, FrameGraphAccess::Write,
                             FrameGraphResourceState::RenderTarget);
    }

    /// @brief 生成済み Pipeline と宣言済み Texture を使い、全画面三角形の Draw を記録する
    [[nodiscard]] Result<void> execute(FrameGraphContext& a_context) override
    {
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_context.set_render_target(m_backBuffer);
        if (!target.has_value())
        {
            return target;
        }
        // FinalColor の SRV を Root Parameter 0 へ設定する
        auto binding = a_context.bind_texture2d(m_finalColor, 0);
        if (!binding.has_value())
        {
            return binding;
        }
        if (m_hasBars)
        {
            auto cleared = a_context.clear_render_target(m_backBuffer, {0, 0, 0, 1});
            if (!cleared.has_value())
            {
                return cleared;
            }
        }
        auto viewport = m_hasBars || (m_viewport.width && (m_viewport.width != a_context.width() ||
                                                           m_viewport.height != a_context.height()))
            ? a_context.set_output_viewport(m_backBuffer, m_viewport.x, m_viewport.y, m_viewport.width, m_viewport.height)
            : a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        // Vertex Buffer を使わず、Vertex ID から三頂点を生成する
        return a_context.draw_instanced(3, 1);
    }

private:
  DisplayRect m_viewport{};
  bool m_hasBars = false;
  PipelineStateHandle m_pipeline;
  FrameGraphResourceHandle m_finalColor;
  FrameGraphResourceHandle m_backBuffer;
};
} // namespace cue
