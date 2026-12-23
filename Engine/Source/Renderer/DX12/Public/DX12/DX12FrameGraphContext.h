#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>

#include <d3d12.h>
#include <wrl/client.h>

#include <DX12/DX12FrameGraphExecutor.h>
#include <FrameGraph/FrameGraph.h>

namespace cue::dx12
{
class DX12FrameGraphFrames;
class DX12GpuResource;
class DX12GpuDiagnostics;
class DX12PipelineManager;
struct DX12SamplerBinding;

/// @brief 描画用 SRV Heap 内の連続領域。呼出元の Frame が GPU 完了まで Heap を保持する
struct DX12GraphicsTable final
{
    std::uint32_t rootParameter;
    std::uint32_t first;
    std::uint32_t count;
};

/// @brief Pass 記録中だけ使う Frame 情報と非所有の依存参照
///
/// 参照先は Pass の execute が戻るまで維持する。Context はこの構造体自体を保持しない
struct DX12FrameGraphRecordContext final
{
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t frameIndex;
    DX12GpuCommandContext &command;
    const DX12FrameGraphPassContext &resources;
    const FrameGraphPlan &plan;
    const FrameGraphPassPlan &pass;
    DX12FrameGraphFrames &frames;
    DX12PipelineManager &pipelines;
    DX12GpuDiagnostics *diagnostics = nullptr;
    std::uint32_t passIndex = 0;
};

/// @brief 論理 Resource 操作を DX12 Command に変換する記録時 Context
///
/// 物理 Resource と Descriptor は Backend が所有し、Pass の execute 中だけ借用する
class DX12FrameGraphContext final : public FrameGraphContext
{
  public:
    /// @brief 記録中の List、Pass 宣言、枠ごとの Resource と View を借用する
    explicit DX12FrameGraphContext(const DX12FrameGraphRecordContext &a_record) noexcept;

    /// @brief 対応する描画先だけを Native Render Pass としてまとめて記録する
    [[nodiscard]] bool begin_native_render_pass() override;
    /// @brief 記録完了または記録失敗時に描画区間を閉じる
    void end_native_render_pass() noexcept override;
    /// @brief 計測・検証時に現在の記録方式を返す
    [[nodiscard]] bool native_render_pass_active() const noexcept
    {
        return m_renderPass.Get() != nullptr;
    }

    /// @brief GPU 計測が有効な枠だけ間接引数の統計を書き込む
    [[nodiscard]] bool captures_statistics() const noexcept;

    /// @brief Draw の入力数と、AS 使用時の出力カウンターを同じ Pass の枠に記録する
    [[nodiscard]] Result<void> capture_draws(FrameGraphResourceHandle a_counts, std::uint32_t a_pages,
                                            std::uint32_t a_candidates,
                                            const FrameGraphResourceHandle *a_meshletOutput = nullptr);

    /// @brief Pass が RenderTarget と宣言した任意の Texture を Clear する
    [[nodiscard]] Result<void> clear_render_target(FrameGraphResourceHandle a_target,
                                                   const std::array<float, 4> &a_color) override;

    /// @brief Pass の Write 宣言に対応する RTV を描画先に設定する
    [[nodiscard]] Result<void> set_render_target(FrameGraphResourceHandle a_target) override;

    /// @brief DepthWrite 宣言と DSV を検証し、Depth を Clear する
    [[nodiscard]] Result<void> clear_depth(FrameGraphResourceHandle a_depth, float a_value = 1.0f) override;

    /// @brief 現在の Graphics Pass が書き込む Color / Depth の内容を破棄する
    [[nodiscard]] Result<void> discard_attachment(FrameGraphResourceHandle a_target) override;

    /// @brief RTV と DepthWrite 宣言済み DSV を同時に設定する
    [[nodiscard]] Result<void> set_render_targets(FrameGraphResourceHandle a_color,
                                                  FrameGraphResourceHandle a_depth) override;
    /// @brief RTV と DepthWrite 宣言済み DSV を設定する。空の Color 配列は Depth 専用 Pipeline 用
    [[nodiscard]] Result<void> set_render_targets(std::span<const FrameGraphResourceHandle> a_colors,
                                                  FrameGraphResourceHandle a_depth) override;
    /// @brief 深度を書き込まない Pass に複数の RTV を設定する
    [[nodiscard]] Result<void> set_render_targets(std::span<const FrameGraphResourceHandle> a_colors);

    /// @brief Pass の ShaderRead 宣言に対応する SRV を Root Table に設定する
    [[nodiscard]] Result<void> bind_texture2d(FrameGraphResourceHandle a_source,
                                              std::uint32_t a_rootParameter) override;
    /// @brief Graph 外の読み取り専用 Default Buffer を Graphics Root の SRV に設定する
    /// @brief Pass が所有し書込状態を保証した履歴 Buffer を Graphics の Root UAV に設定する
    [[nodiscard]] Result<void> bind_external_buffer_uav(const DX12GpuResource &a_buffer,
                                                        std::uint32_t a_rootParameter);

    /// @brief 描画専用。呼出側が遷移と GPU 完了までの寿命を保証する
    [[nodiscard]] Result<void> bind_external_graphics_uav(const DX12GpuResource &a_buffer,
                                                          std::uint32_t a_rootParameter);

    /// 呼出側が Shader 読み取り可能な State と提出完了までの寿命を保証する
    [[nodiscard]] Result<void> bind_external_graphics_srv(const DX12GpuResource &a_buffer,
                                                         std::uint32_t a_rootParameter);
    /// @brief 所有者が提出完了まで保持する読み取り可能な Buffer の指定位置を参照する
    [[nodiscard]] Result<void> bind_external_buffer_srv(const IGpuResource &a_buffer,
                                                       std::uint32_t a_rootParameter,
                                                       std::uint64_t a_byteOffset = 0) override;
    /// @brief 借用中の Mesh Page を設定する。Index は常に Page 先頭を基準とする
    [[nodiscard]] Result<void> bind_mesh(const MeshDrawRange &a_range, MeshVertexOrigin a_origin) override;
    /// @brief 設定済みの Index Buffer から指定範囲を描画する
    [[nodiscard]] Result<void> draw_indexed_instanced(std::uint32_t a_indexCount, std::uint32_t a_instanceCount,
                                                     std::uint32_t a_firstIndex, std::int32_t a_baseVertex,
                                                     std::uint32_t a_firstInstance) override;
    /// @brief Pass で IndirectArgument と宣言した引数と件数から Command を実行する
    [[nodiscard]] Result<void> execute_indirect(const FrameGraphMeshCommands &a_commands) override;
    /// @brief 同一の可視 Heap 上の SRV Table と任意の Sampler をまとめて設定する
    [[nodiscard]] Result<void> bind_graphics_tables(ID3D12DescriptorHeap &a_heap,
                                                     std::span<const DX12GraphicsTable> a_tables,
                                                     const DX12SamplerBinding *a_sampler);

    /// @brief Pass の Read 宣言と Root 定義を検証し、Buffer SRV を設定する
    [[nodiscard]] Result<void> bind_buffer_srv(FrameGraphResourceHandle a_source,
                                               std::uint32_t a_rootParameter) override;
    /// @brief Pass の UnorderedAccess 宣言と Root 定義を検証し、Buffer UAV を設定する
    [[nodiscard]] Result<void> bind_buffer_uav(FrameGraphResourceHandle a_buffer,
                                               std::uint32_t a_rootParameter) override;
    /// @brief 診断用 Shader から呼び出す Root UAV を一つ設定する。各 Pass で一度だけ呼ぶ
    [[nodiscard]] Result<void> bind_gpu_diagnostics(std::uint32_t a_rootParameter);
    /// @brief 32 Bit 定数の個数を検証して Root Parameter 全体を設定する
    [[nodiscard]] Result<void> set_root_constants(std::uint32_t a_rootParameter,
                                                   std::span<const std::uint32_t> a_values) override;

    /// @brief Root と PSO を設定して Command の寿命保持を開始する
    [[nodiscard]] Result<void> set_graphics_pipeline(PipelineStateHandle a_pipeline) override;
    /// @brief 直接 Indexing を使う Graphics Root より先に、指定された Resource Heap を設定する
    /// 呼出側は Heap をバインドして描画した Frame の GPU 完了まで保持する
    [[nodiscard]] Result<void> set_graphics_pipeline(PipelineStateHandle a_pipeline,
                                                    ID3D12DescriptorHeap &a_resourceHeap,
                                                    const DX12SamplerBinding *a_sampler = nullptr);
    /// @brief Compute Root と PSO を設定する
    [[nodiscard]] Result<void> set_compute_pipeline(PipelineStateHandle a_pipeline) override;
    /// @brief Graph の描画範囲内へ Viewport と Scissor を設定する
    [[nodiscard]] Result<void> set_viewport_scissor(std::uint32_t a_width, std::uint32_t a_height) override;
    /// @brief 描画先の Resource 寸法で検証して中央表示する
    [[nodiscard]] Result<void> set_output_viewport(FrameGraphResourceHandle a_target, std::uint32_t a_x,
                                                   std::uint32_t a_y, std::uint32_t a_width,
                                                   std::uint32_t a_height) override;
    /// @brief Graphics の設定と Binding を検証して Draw を記録する
    [[nodiscard]] Result<void> draw_instanced(std::uint32_t a_vertexCount, std::uint32_t a_instanceCount,
                                              std::uint32_t a_firstVertex = 0,
                                              std::uint32_t a_firstInstance = 0) override;
    /// @brief Compute 設定と Group 数を検証して Dispatch を記録する
    [[nodiscard]] Result<void> dispatch(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z) override;

    /// @brief 同一形状の二次元 Texture 間に Copy を記録する
    [[nodiscard]] Result<void> copy_texture2d(FrameGraphResourceHandle a_source,
                                              FrameGraphResourceHandle a_destination) override;

    /// @brief CPU が同期済みの Upload Buffer から宣言済み CopyDestination の指定範囲へ転送する
    /// 呼出側は GPU 完了まで転送元を保持する。転送元は固定の GenericRead 状態で使用する
    [[nodiscard]] Result<void> copy_upload_buffer(const IGpuResource &a_source,
                                                  FrameGraphResourceHandle a_destination, std::uint64_t a_byteSize,
                                                  std::uint64_t a_sourceOffset = 0,
                                                  std::uint64_t a_destinationOffset = 0) override;

    /// @brief Backend 固有 Pass が必要な場合だけ Native List を借用する
    [[nodiscard]] ID3D12GraphicsCommandList &command_list() const noexcept;

    /// @brief Compute で専用の SRV Heap に切り替える。次回の Graph Texture 参照では再度 Heap を設定する
    void bind_compute_heap(ID3D12DescriptorHeap &a_heap) noexcept
    {
        ID3D12DescriptorHeap *heaps[] = {&a_heap};
        command_list().SetDescriptorHeaps(1, heaps);
        // 旧 Heap の Table は再設定するまで Dispatch に使えない
        m_boundParameters &= ~m_tableParameters;
        m_tableParameters = 0;
        m_isSrvHeapBound = false;
    }

    /// @brief DXR 構築資源を GPU 完了まで保持するため、現在記録中の Context を借用する
    [[nodiscard]] DX12GpuCommandContext &command_context() const noexcept
    {
        return *m_command;
    }

    /// @brief 検証済み RTV へ外部 Graphics 記録を行い、変更された Binding の追跡状態を失効させる
    ///
    /// Callback は記録だけを行い、Reset / Close / Submit / Barrier を実行しない
    /// 成否にかかわらず Pipeline / Root / Heap / Target / Viewport を後続描画前に再設定する
    [[nodiscard]] Result<void> record_external_graphics(
        GpuTextureFormat a_format, const std::function<Result<void>(ID3D12GraphicsCommandList &)> &a_record);

    /// @brief 外部記録前の Texture Upload 等より先に Graphics / Recording / RTV Format を検証する
    [[nodiscard]] Result<void> validate_external_graphics(GpuTextureFormat a_format) const;

    /// @brief Backend 固有 Pass が必要な場合だけ Native Resource を借用する
    [[nodiscard]] ID3D12Resource *resource(FrameGraphResourceHandle a_handle) const noexcept;

  private:
    /// @brief Pass が IndirectArgument の Read と宣言した Buffer を記録中だけ借用する
    [[nodiscard]] ID3D12Resource *indirect_buffer(FrameGraphResourceHandle a_handle) const noexcept;

    /// @brief Native の設定に成功した場合にだけ Graphics Binding の追跡を更新する
    [[nodiscard]] Result<void> bind_graphics_pipeline(PipelineStateHandle a_pipeline,
                                                     ID3D12DescriptorHeap *a_resourceHeap,
                                                     const DX12SamplerBinding *a_sampler = nullptr);
    /// @brief 描画先をすべて検証してから Output Merger を設定する
    [[nodiscard]] Result<void> bind_render_targets(std::span<const FrameGraphResourceHandle> a_colors,
                                                   std::optional<FrameGraphResourceHandle> a_depth);
    /// @brief 実行中 Pass の宣言と要求された Resource 使用が一致するか判定する
    [[nodiscard]] bool allows(FrameGraphResourceHandle a_handle, FrameGraphAccess a_access,
                              FrameGraphResourceState a_state) const noexcept;
    /// @brief Shader の可視範囲を使って適合する Read State が宣言されているか確認する
    [[nodiscard]] bool allows_buffer_srv(FrameGraphResourceHandle a_handle, ShaderVisibility a_visibility) const noexcept;
    /// @brief 追跡中の Pipeline と記録中の Native List を Binding に使えるか確認する
    [[nodiscard]] bool can_bind() const noexcept;

    /// @brief 直接描画と間接描画の共通の前提条件を検証する
    [[nodiscard]] Result<void> validate_draw(ShaderStage a_stage, std::uint64_t a_commandParameters) const;

    std::uint32_t m_inputSlots = 0;
    std::uint32_t m_indexCapacity = 0;
    std::uint32_t m_vertexCapacity = 0;
    MeshVertexOrigin m_vertexOrigin = MeshVertexOrigin::Page;
    std::uint64_t m_tableParameters = 0;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> m_renderPass;
    DX12GpuCommandContext *m_command = nullptr;
    const DX12FrameGraphPassContext *m_resources = nullptr;
    const FrameGraphPlan *m_plan = nullptr;
    const FrameGraphPassPlan *m_pass = nullptr;
    DX12FrameGraphFrames *m_frames = nullptr;
    DX12PipelineManager *m_pipelines = nullptr;
    DX12GpuDiagnostics *m_diagnostics = nullptr;
    std::uint32_t m_passIndex = 0;
    PipelineStateHandle m_pipeline;
    std::span<const GpuTextureFormat> m_pipelineFormats;
    std::optional<GpuTextureFormat> m_targetFormat;
    std::optional<GpuTextureFormat> m_depthFormat;
    // Root Signature は最大 64 Parameter に制限され、記録時に Allocation せず追跡できる
    std::uint64_t m_boundParameters = 0;
    bool m_isComputeBound = false;
    bool m_hasViewport = false;
    bool m_isSrvHeapBound = false;
    bool m_hasDirectResourceHeapBinding = false;
};
} // namespace cue::dx12
