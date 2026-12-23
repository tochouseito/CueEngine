#pragma once

#include <array>
#include <cstdint>

namespace cue
{
/// @brief GPU Resource の形状を識別する
enum class GpuResourceKind
{
    Buffer,
    Texture2D,
    Texture1D,
    Texture3D,
};

/// @brief Resource の配置先と CPU からのアクセス方法を指定する
enum class GpuMemoryUsage
{
    Default,
    Upload,
    Readback,
};

/// @brief Texture の画素形式を Backend に依存せず指定する
enum class GpuTextureFormat
{
    Rgba8Unorm,
    Bgra8Unorm,
    Rgba16Float,
    R32Float,
    D32Float,
    Rg32Uint,
    R8Unorm,
    R8Uint,
    R16Float,
    Rg16Float,
    Rg32Float,
    Rgba32Float,
    R11G11B10Float,
    Rgb10A2Unorm,
    Rgb9E5SharedExp,
    Bc6hUnsignedFloat,
    Bc6hSignedFloat,
    Bc7Unorm,
};

/// @brief 型変換で混入した未定義の画素形式を除外する
[[nodiscard]] constexpr bool is_valid_texture_format(GpuTextureFormat a_format) noexcept
{
    return a_format >= GpuTextureFormat::Rgba8Unorm && a_format <= GpuTextureFormat::Bc7Unorm;
}

/// @brief 先頭 Mip の縦横を 4 画素単位に制限する形式を識別する
[[nodiscard]] constexpr bool is_block_compressed(GpuTextureFormat a_format) noexcept
{
    return a_format == GpuTextureFormat::Bc6hUnsignedFloat || a_format == GpuTextureFormat::Bc6hSignedFloat ||
           a_format == GpuTextureFormat::Bc7Unorm;
}

/// @brief 書き込み用の Color View として公開しない形式を識別する
[[nodiscard]] constexpr bool is_sample_only_format(GpuTextureFormat a_format) noexcept
{
    return is_block_compressed(a_format) || a_format == GpuTextureFormat::Rgb9E5SharedExp;
}

/// @brief Texture の遷移対象を指定する。個数 0 は開始位置から末尾まで
struct GpuTextureRange final
{
    std::uint32_t firstMip = 0;
    std::uint32_t mipCount = 0;
    // 3D Texture の奥行き全体は Mip あたり一つの Subresource
    std::uint32_t firstSlice = 0;
    std::uint32_t sliceCount = 0;
};

/// @brief Resource を参照する用途を識別する
enum class GpuViewType
{
    RenderTarget,
    ShaderResource,
    DepthStencil,
    UnorderedAccess,
    ConstantBuffer,
};

/// @brief Constant は要素型を持たず、Structured だけが構造体の大きさを指定する
enum class GpuBufferViewFormat
{
    Constant,
    Raw,
    Structured,
    R32Uint,
    R32Sint,
    R32Float,
};

/// @brief Buffer 先頭からの Byte 範囲を指定する。暗黙の切り上げや末尾への拡張は行わない
struct GpuBufferViewDesc final
{
    GpuViewType type = GpuViewType::ConstantBuffer;
    GpuBufferViewFormat format = GpuBufferViewFormat::Constant;
    std::uint64_t byteOffset = 0;
    std::uint64_t byteSize = 0;
    std::uint32_t structureStride = 0;
};

/// @brief Buffer の容量と Heap 用途を指定する
struct GpuBufferDesc final
{
    // Buffer が保持できる Byte 数。0 は生成時に拒否する
    std::uint64_t byteSize = 0;
    // CPU アクセスと GPU 利用に応じた Heap の用途
    GpuMemoryUsage memory = GpuMemoryUsage::Default;
    // Default Heap の Buffer を Shader から書き込めるように生成する
    bool isUnorderedAccess = false;
};

/// @brief 曲線や変換表用の一次元 Color Texture を指定する
struct GpuTexture1DDesc final
{
    std::uint32_t width = 0;
    std::uint16_t mipLevels = 1;
    GpuTextureFormat format = GpuTextureFormat::Rgba8Unorm;
    std::uint16_t arraySize = 1;
    bool isUnorderedAccess = false;
    bool isRenderTarget = false;
    std::array<float, 4> clearColor{0.0f, 0.0f, 0.0f, 1.0f};
};

/// @brief Default Heap に置く二次元 Texture の形状を指定する
///
/// Texture の Upload／Readback は転送用 Buffer を介して行う
struct GpuTexture2DDesc final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Texture が持つ Mip Level の数
    std::uint16_t mipLevels = 1;
    GpuTextureFormat format = GpuTextureFormat::Rgba8Unorm;
    // RenderTarget としての生成と RTV の利用を許可する
    bool isRenderTarget = false;
    // Shader からの読取りと SRV の利用を許可する
    bool isShaderReadable = false;
    std::array<float, 4> clearColor{0.0f, 0.0f, 0.0f, 1.0f};
    // Depth Texture は D32Float を使い、後続 Pass でサンプリングする場合は isShaderReadable を指定する
    bool isDepthStencil = false;
    float clearDepth = 1.0f;
    std::uint16_t arraySize = 1;
    bool isUnorderedAccess = false;
};

/// @brief Volume、立体的な照明分布や色変換表用の三次元 Color Texture を指定する
struct GpuTexture3DDesc final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint16_t depth = 0;
    std::uint16_t mipLevels = 1;
    GpuTextureFormat format = GpuTextureFormat::Rgba8Unorm;
    bool isUnorderedAccess = false;
    bool isRenderTarget = false;
    std::array<float, 4> clearColor{0.0f, 0.0f, 0.0f, 1.0f};
};

/// @brief Backend が所有する GPU Resource の共通契約
///
/// 生成と破棄は呼出側で同期する。GPU 提出後は最終参照の Fence 完了まで所有を維持する
class IGpuResource
{
  public:
    /// @brief 派生 Resource を基底 Pointer から安全に破棄する
    virtual ~IGpuResource() = default;

    IGpuResource(const IGpuResource &) = delete;
    IGpuResource &operator=(const IGpuResource &) = delete;

    /// @brief 作成時に固定した Resource の形状を返す
    [[nodiscard]] virtual GpuResourceKind kind() const noexcept = 0;

    /// @brief 作成時に固定した Heap 用途を返す
    [[nodiscard]] virtual GpuMemoryUsage memory_usage() const noexcept = 0;

  protected:
    /// @brief Backend 固有の生成経路だけが基底契約を構築する
    IGpuResource() = default;
};
} // namespace cue
