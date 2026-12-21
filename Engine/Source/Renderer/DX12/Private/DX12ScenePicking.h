#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include <DX12/DX12GpuResource.h>
#include <SceneRender/SceneRenderer.h>

namespace cue::dx12
{
/// @brief 主 View の間接描画を一画素だけ再生し、同じ Queue で読み戻す
class DX12ScenePicking final : public FrameGraphPass
{
  public:
    /// @brief Upload と同じ数の GPU 枠を用意し、実際の Buffer は要求時に作る
    explicit DX12ScenePicking(std::size_t a_frameCount);
    /// @brief MeshPass と同じ Root Signature の選択用 PSO と専用の描画先を登録する
    [[nodiscard]] Result<void> setup_targets(FrameGraphBuilder &a_builder, GraphicsPipelineStateDesc a_pipeline,
                                              ShaderCompileDesc a_pixel);
    /// @brief MeshPass が選択結果と深度を書き込むことを宣言する
    [[nodiscard]] Result<void> describe_targets(FrameGraphBuilder &a_builder);
    /// @brief GPU 枠の Fence 完了後だけ前回の結果を公開する
    void collect(std::uint32_t a_slot);
    /// @brief 一画素の描画先を初期化し、今回の Transform と Object の対応を保持する
    [[nodiscard]] Result<void> bind(FrameGraphContext &a_context, ID3D12Device &a_device,
                                    const std::shared_ptr<ScenePickQuery> &a_query,
                                    std::vector<std::size_t> &a_indices, std::size_t a_objectCount);
    /// @brief 元画面の選択画素が専用ターゲットの原点に重なるようにする
    void set_viewport(ID3D12GraphicsCommandList &a_list, const FrameGraphContext &a_context) const;

    /// @brief 描画と別の Copy 区間を計測する
    [[nodiscard]] const char *name() const noexcept override;
    /// @brief 元の描画と同じ Graphics Queue で順序を保証する
    [[nodiscard]] QueueType type() const noexcept override;
    /// @brief この Pass では既存の資源だけを借用する
    [[nodiscard]] Result<void> setup(FrameGraphBuilder &) override;
    /// @brief 選択用 Color を RenderTarget から CopySource に変更する
    [[nodiscard]] Result<void> describe_resources(FrameGraphBuilder &a_builder) override;
    /// @brief 選択のあった GPU 枠だけを専用 Readback へ転送する
    [[nodiscard]] Result<void> execute(FrameGraphContext &a_context) override;
    /// @brief 提出を確認できた枠だけを次の回収対象にする
    void on_frame_submitted(std::uint32_t a_slot) noexcept override;

  private:
    struct Frame final
    {
        std::shared_ptr<ScenePickQuery> query;
        std::unique_ptr<DX12GpuResource> readback;
        std::vector<std::size_t> indices;
        std::size_t objectCount = 0;
        std::uint32_t x = 0;
        std::uint32_t y = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        bool submitted = false;
    };
    FrameGraphResourceHandle m_color;
    FrameGraphResourceHandle m_depth;
    PipelineStateHandle m_pipeline;
    std::vector<Frame> m_frames;
};
} // namespace cue::dx12
