#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <Foundation/Result.h>
#include <RHI/GpuResource.h>

namespace cue
{
/// @brief Manager の所属と Slot の世代を識別する非所有 Root Signature Handle
struct RootSignatureHandle final
{
    std::uint32_t index = 0;
    std::uint64_t generation = 0;
    std::uint64_t managerId = 0;

    /// @brief 初期値のままか判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return generation != 0 && managerId != 0;
    }
};

/// @brief Manager の所属と Slot の世代を識別する非所有 Shader Blob Handle
struct ShaderBlobHandle final
{
    std::uint32_t index = 0;
    std::uint64_t generation = 0;
    std::uint64_t managerId = 0;

    /// @brief 初期値のままか判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return generation != 0 && managerId != 0;
    }
};

/// @brief Manager の所属と Slot の世代を識別する非所有 Pipeline Handle
struct PipelineStateHandle final
{
    std::uint32_t index = 0;
    std::uint64_t generation = 0;
    std::uint64_t managerId = 0;

    /// @brief 初期値のままか判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return generation != 0 && managerId != 0;
    }
};

/// @brief コンパイル対象の Shader Stage
enum class ShaderStage
{
    Vertex,
    Pixel,
    Compute,
    Mesh,
    Amplification,
    Library
};
/// @brief Root Parameter の GPU Binding 方式
enum class RootParameterType
{
    SrvTable,
    CbvTable,
    UavTable,
    Constants,
    ConstantBuffer,
    ShaderResource,
    UnorderedAccess,
    SamplerTable
};
/// @brief Root Parameter が参照される Shader Stage
enum class ShaderVisibility
{
    All,
    Vertex,
    Pixel,
    Mesh,
    Amplification
};
/// @brief Primitive の接続方式
enum class PrimitiveTopology
{
    Triangle,
    Line,
    Point
};
/// @brief Rasterizer が除外する面
enum class CullMode
{
    None,
    Front,
    Back
};
/// @brief Texture Sample の補間方式
enum class SamplerFilter
{
    Point,
    Linear,
    Anisotropic
};
/// @brief Texture 座標の境界処理
enum class SamplerAddressMode
{
    Clamp,
    Wrap
};

/// @brief Backend に依存しない一つの Root Binding
struct RootParameterDesc final
{
    // Root に直接置く値か、Descriptor Table かを指定する
    RootParameterType type = RootParameterType::SrvTable;
    // この Parameter を参照できる Shader Stage
    ShaderVisibility visibility = ShaderVisibility::All;
    // HLSL の Register 番号と対応付ける
    std::uint32_t shaderRegister = 0;
    // 同じ Register 番号を別の空間として分離する
    std::uint32_t registerSpace = 0;
    // Descriptor または定数の要素数
    std::uint32_t count = 1;
};

/// @brief Root Signature に固定する Sampler
struct StaticSamplerDesc final
{
    std::uint32_t shaderRegister = 0;
    std::uint32_t registerSpace = 0;
    ShaderVisibility visibility = ShaderVisibility::Pixel;
    SamplerFilter filter = SamplerFilter::Linear;
    SamplerAddressMode address = SamplerAddressMode::Clamp;
    // Anisotropic のときだけ 1～16 を指定し、それ以外は 1 に固定する
    std::uint32_t maxAnisotropy = 1;
};

/// @brief Root Signature の構成を値として所有する
struct RootSignatureDesc final
{
    std::string name;
    // Pass が指定する順番を Root Parameter の Index とする
    std::vector<RootParameterDesc> parameters;
    // Root に固定して通常の Binding を不要にする Sampler 群
    std::vector<StaticSamplerDesc> samplers;
    // Resource の Heap に Graphics Shader から直接アクセスする。利用する Pass が Heap を設定する
    bool isDirectResourceHeapIndexingEnabled = false;
    // Mesh Shader のように頂点を Shader 内で取得する経路では無効にする
    bool isInputAssemblerAllowed = true;
};

/// @brief HLSL とコンパイル条件を値として所有する
struct ShaderCompileDesc final
{
    std::string name;
    std::string filePath; // 相対 Path は Engine/Shader を基準に解決する
    std::string entryPoint;
    ShaderStage stage = ShaderStage::Vertex;
    std::string targetProfile;        // 空なら通常は Shader Model 6.0、Mesh と Amplification は 6.5
    std::vector<std::string> defines; // NAME または NAME=VALUE
};

enum class VertexElementFormat
{
    Float2,
    Float3,
    Float4,
};

/// @brief 分離頂点 Stream の一属性を記述する
struct VertexInputElement final
{
    std::string semantic;
    std::uint32_t semanticIndex = 0;
    std::uint32_t inputSlot = 0;
    std::uint32_t byteOffset = 0;
    VertexElementFormat format = VertexElementFormat::Float3;
};

/// @brief 非 MSAA の Graphics Pipeline 設定
struct GraphicsPipelineStateDesc final
{
    std::string name;
    RootSignatureHandle rootSignature;
    ShaderBlobHandle vertexShader;
    ShaderBlobHandle pixelShader;
    GpuTextureFormat renderTargetFormat = GpuTextureFormat::Rgba8Unorm;
    PrimitiveTopology topology = PrimitiveTopology::Triangle;
    CullMode cullMode = CullMode::None;
    bool isWireframe = false;
    bool isAlphaBlendEnabled = false;
    // 線形色を Accumulation Target へ足す場合に SrcAlpha + One を選ぶ
    bool isAdditiveBlendEnabled = false;
    // 出力 RGB がアルファ乗算済みの場合に One + InvSrcAlpha を選ぶ
    bool isPremultipliedAlphaBlendEnabled = false;
    std::vector<VertexInputElement> inputElements;
    bool isDepthEnabled = false;
    GpuTextureFormat depthFormat = GpuTextureFormat::D32Float;
    bool isFrontCounterClockwise = false;
    // Depth Test を有効にしたまま既存 Depth への書き込みを止める
    bool isDepthWriteEnabled = true;
    bool isDepthEqualAccepted = false;
    // Line の画素カバレッジを Alpha へ反映する。境界を背景となじませるには Alpha Blend も有効にする
    bool isLineAntialiasingEnabled = false;
    // SV_Target1 以降の形式を Shader の出力順に指定する
    std::vector<GpuTextureFormat> additionalRenderTargetFormats;
    // 指定時は Vertex Shader と Input Layout を使わず Mesh Shader で Primitive を生成する
    ShaderBlobHandle meshShader;
    // Mesh Shader と組み合わせて Group の起動を制御する
    ShaderBlobHandle amplificationShader;
    // Pixel Shader と RTV を持たず、Depth を描画先として使う
    bool isDepthOnly = false;
};

/// @brief Compute Pipeline の依存 Handle と設定
struct ComputePipelineStateDesc final
{
    std::string name;
    RootSignatureHandle rootSignature;
    ShaderBlobHandle computeShader;
};

/// @brief Shader、Root Signature と Pipeline の生成・所有・世代管理の契約
///
/// Backend が所有し、呼出側は操作を直列化する。Handle は非所有で retire 時に失効する
/// 記録中と提出済み Command が Pipeline と Root の実体を GPU 完了まで保持する
/// Shader Blob は CPU の生成入力であり、PSO 生成後の retire は PSO を無効化しない
class IPipelineManager
{
  public:
    /// @brief 具体 Manager の所有状態を解放する
    virtual ~IPipelineManager() = default;
    /// @brief 所有 Registry の複製を禁止する
    IPipelineManager(const IPipelineManager &) = delete;
    /// @brief 所有 Registry の複製を禁止する
    IPipelineManager &operator=(const IPipelineManager &) = delete;

    /// @brief Root の構成を検証して生成し、失敗時は何も公開しない
    [[nodiscard]] virtual Result<RootSignatureHandle> create_root_signature(RootSignatureDesc a_desc) = 0;
    /// @brief 設定した形式と Variant の Shader Blob を保持し、診断を Error へ返す
    [[nodiscard]] virtual Result<ShaderBlobHandle> create_shader_blob(ShaderCompileDesc a_desc) = 0;
    /// @brief 同じ Manager の Root、VS または MS、PS を使って Graphics PSO を生成する
    [[nodiscard]] virtual Result<PipelineStateHandle> create_graphics_pipeline(GraphicsPipelineStateDesc a_desc) = 0;
    /// @brief 同じ Manager の Root と CS を使って Compute PSO を生成する
    [[nodiscard]] virtual Result<PipelineStateHandle> create_compute_pipeline(ComputePipelineStateDesc a_desc) = 0;
    /// @brief Handle を失効させ、参照中の Pipeline が持つ Root の実体は維持する
    [[nodiscard]] virtual Result<void> retire(RootSignatureHandle a_handle) = 0;
    /// @brief CPU 入力の Blob を解放する
    [[nodiscard]] virtual Result<void> retire(ShaderBlobHandle a_handle) = 0;
    /// @brief Handle を失効させ、Command が参照する実体は GPU 完了まで維持する
    [[nodiscard]] virtual Result<void> retire(PipelineStateHandle a_handle) = 0;

  protected:
    /// @brief 具体 Manager の生成経路だけが基底契約を構築する
    IPipelineManager() = default;
};
} // namespace cue
