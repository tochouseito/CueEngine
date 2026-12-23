#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include <Assets/ShaderData.h>
#include <Foundation/Path.h>
#include <RHI/PipelineManager.h>

namespace cue
{
class IFileSystem;
}

namespace cue::dx12
{
class DX12RenderDevice;
class DX12GpuCommandContext;
class DX12RayQueryPipeline;

/// @brief Graph が描画先と VB を照合するための情報。形式の配列は Command が保持する PSO から借用する
struct DX12GraphicsBindings final
{
    std::span<const GpuTextureFormat> formats;
    std::uint32_t inputSlots;
};

/// @brief 直接 Indexing 用の SRV Heap と同時に設定する Sampler。呼出元が GPU 完了まで保持する
struct DX12SamplerBinding final
{
    ID3D12DescriptorHeap &heap;
    std::uint32_t rootParameter;
    std::uint32_t index;
};

/// @brief Manager 作成後の実体共有と永続 Cache の累積結果
struct PipelineCacheStats final
{
    std::uint64_t shaderMemoryHits = 0;
    std::uint64_t shaderDiskHits = 0;
    std::uint64_t shaderCompilations = 0;
    std::uint64_t shaderCompileNanoseconds = 0;
    std::uint64_t rootHits = 0;
    std::uint64_t rootMisses = 0;
    std::uint64_t pipelineHits = 0;
    std::uint64_t pipelineMisses = 0;
    std::uint64_t diskHits = 0;
    std::uint64_t diskMisses = 0;
    std::uint64_t diskRejected = 0;
    std::uint64_t diskLoadFailures = 0;
    std::uint64_t diskSaveFailures = 0;
    std::uint64_t creationNanoseconds = 0;
};

/// @brief Shader Bytecode、Root Signature、Graphics／Compute PSO を Registry で所有する
///
/// Backend が所有し、Registry と生成処理を Manager 内で直列化する。Command は Native 実体を共有保持する
/// 同じ Manager を複数 Thread から呼び出せる。呼出側は Command の操作を直列化し、破棄前に全呼出を終える
class DX12PipelineManager final : public IPipelineManager
{
    struct CreateToken final
    {
    };

  public:
    /// @brief create 内部でのみ空の所有状態を構築する
    explicit DX12PipelineManager(CreateToken) noexcept;
    /// @brief Device を保持し、Cook 済み Shader または開発用 Compiler を準備する
    /// Cook 済み Shader が指定された場合、空でも実行時コンパイルを行わず配列を破棄まで共有する
    /// Compiler が必要なときに指定 FileSystem を破棄まで借用する。未指定なら Windows 実装を内部所有する
    /// 空の Cache Directory では永続 Cache を使わない
    [[nodiscard]] static Result<std::unique_ptr<DX12PipelineManager>> create(DX12RenderDevice &a_device,
        IFileSystem *a_files = nullptr, std::shared_ptr<const std::vector<CookedShader>> a_cookedShaders = {},
        const Path &a_pipelineCacheDirectory = {});
    /// @brief Registry の所有を解放する。記録・提出済み Command の参照は独立して残る
    ~DX12PipelineManager() override;
    /// @brief Registry の複製を禁止する
    DX12PipelineManager(const DX12PipelineManager &) = delete;
    /// @brief Registry の複製を禁止する
    DX12PipelineManager &operator=(const DX12PipelineManager &) = delete;
    /// @brief RHI の Binding を Native Root Signature へ変換する
    [[nodiscard]] Result<RootSignatureHandle> create_root_signature(RootSignatureDesc a_desc) override;
    /// @brief Stage と Variant に対応する Bytecode を取得して Registry に保持する
    [[nodiscard]] Result<ShaderBlobHandle> create_shader_blob(ShaderCompileDesc a_desc) override;
    /// @brief Pack に指定 Variant が含まれるか照会する。実行時の Compile や Registry の更新は行わない
    [[nodiscard]] Result<bool> has_cooked_shader(const ShaderCompileDesc &a_desc) const;
    /// @brief 開発用 Shader と生存中の全 PSO を再生成し、成功したときだけ既存 Handle の参照先を切り替える
    /// Render Thread の Frame 記録前に同じ Device と FileSystem を渡す。記録済み Command は旧世代を保持する
    [[nodiscard]] Result<std::size_t> reload_shaders(DX12RenderDevice &a_device, IFileSystem *a_files = nullptr);
    /// @brief 開発用のコンパイル結果を PSO とは別の専用保存先で再利用する
    void enable_shader_cache(DX12RenderDevice &a_device, const Path &a_directory);
    /// @brief 依存ファイルの変更を一度だけ通知する。Cook 済みの製品では常に false
    [[nodiscard]] bool shader_sources_changed();
    /// @brief Root と Shader の所属と Stage を検証して Graphics PSO を生成する
    [[nodiscard]] Result<PipelineStateHandle> create_graphics_pipeline(GraphicsPipelineStateDesc a_desc) override;
    /// @brief Root と CS の所属と Stage を検証して Compute PSO を生成する
    [[nodiscard]] Result<PipelineStateHandle> create_compute_pipeline(ComputePipelineStateDesc a_desc) override;
  private:
    friend class DX12RayQueryPipeline;
    /// @brief 既存の Registry 内で Root と Shader の世代を検証し、DXR 専用の実体を組み立てる
    [[nodiscard]] Result<void> initialize_ray_query(RootSignatureHandle a_root, ShaderBlobHandle a_shader,
                                                    DX12RayQueryPipeline &a_pipeline);

  public:
    /// @brief Root Handle を失効させ、依存 PSO が借用する実体は残す
    [[nodiscard]] Result<void> retire(RootSignatureHandle a_handle) override;
    /// @brief Shader Handle を失効させて CPU Blob を解放する
    [[nodiscard]] Result<void> retire(ShaderBlobHandle a_handle) override;
    /// @brief PSO Handle を失効させ、Command の共有参照へ寿命を引き継ぐ
    [[nodiscard]] Result<void> retire(PipelineStateHandle a_handle) override;
    /// @brief Graphics Pipeline を記録し、Shader の出力順に描画先 Format を借用する
    /// 返り値は Command が保持する Pipeline の記録を参照する
    /// 直接 Indexing を使う場合、呼出側は指定 Heap とその Descriptor を GPU 完了まで保持する
    [[nodiscard]] Result<DX12GraphicsBindings> bind_graphics(DX12GpuCommandContext &a_command,
                                                             PipelineStateHandle a_handle,
                                                             ID3D12DescriptorHeap *a_resourceHeap = nullptr,
                                                             const DX12SamplerBinding *a_sampler = nullptr);
    /// @brief Compute Pipeline を記録して Native 実体の寿命を Command へ保持する
    [[nodiscard]] Result<void> bind_compute(DX12GpuCommandContext &a_command, PipelineStateHandle a_handle);
    /// @brief 単一 Texture の Binding 先が SRV Table か検証する
    [[nodiscard]] Result<void> validate_texture_binding(PipelineStateHandle a_handle,
                                                        std::uint32_t a_rootParameter) const;
    /// @brief Root Parameter の種類と要素数の完全一致を確認し、Shader の可視範囲を返す
    [[nodiscard]] Result<ShaderVisibility> validate_root_parameter(PipelineStateHandle a_handle,
                                                                   std::uint32_t a_rootParameter,
                                                                   RootParameterType a_type,
                                                                   std::size_t a_count = 1) const;
    /// @brief 指定した実行 Stage と、Draw または Dispatch に必要な Root Parameter を検証する
    [[nodiscard]] Result<void> validate_bindings(PipelineStateHandle a_handle,
                                                 std::uint64_t a_boundParameters,
                                                 std::optional<ShaderStage> a_executionStage = std::nullopt) const;
    /// @brief Context と同じ Device の生成基盤か確認する
    [[nodiscard]] ID3D12Device *device() const noexcept;
    /// @brief 実体共有と永続 Cache の計測結果を値で受け取る
    [[nodiscard]] PipelineCacheStats cache_stats() const;

    /// @brief Root 定数 1 個と Indexed Draw の 24 Byte 間接描画 Signature を生成する
    /// 返り値は呼出側が所有し、最後の GPU 参照終了まで保持する
    [[nodiscard]] Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>> create_mesh_command_signature(
        PipelineStateHandle a_pipeline, std::uint32_t a_drawIndexRootParameter);

    /// @brief Root 定数と 3 DWORD の Mesh Dispatch をその順で格納する間接実行 Signature を生成する
    /// 返り値は呼出側が所有し、最後の GPU 参照終了まで保持する
    [[nodiscard]] Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>> create_mesh_dispatch_command_signature(
        PipelineStateHandle a_pipeline, std::uint32_t a_rootParameter, std::uint32_t a_constantCount);

    /// @brief Graphics PSO の Depth 設定と実際の DSV の有無・形式を照合する
    [[nodiscard]] Result<void> validate_depth_target(PipelineStateHandle a_pipeline,
                                                     std::optional<GpuTextureFormat> a_depth) const;

  private:
    /// @brief 対応する Graphics 経路だけが利用できる間接実行 Signature を生成する
    [[nodiscard]] Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>> create_indirect_signature(
        PipelineStateHandle a_pipeline, std::uint32_t a_rootParameter, std::uint32_t a_constantCount,
        bool a_usesMeshShader);

    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace cue::dx12
