#include <DX12/DX12PipelineManager.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12RayScene.h>
#include <DX12/DX12RenderDevice.h>
#include <Foundation/Windows/UtfConversion.h>

#include "DX12PipelineDiskCache.h"
#include "DX12ShaderCache.h"
#include "DX12ShaderCompiler.h"

namespace cue::dx12
{
namespace
{
std::atomic<std::uint64_t> g_nextManagerId = 1;
constexpr std::size_t k_rootCacheCapacity = 256;
constexpr std::size_t k_pipelineCacheCapacity = 512;

/// @brief Registry の Slot を再利用しても古い Handle を復活させない
template <typename T> struct Slot final
{
    std::uint64_t generation = 1;
    std::shared_ptr<T> value;
};
/// @brief Root の構成と Native 実体を依存 PSO と共有する
struct RootRecord final
{
    RootSignatureDesc desc;
    std::optional<PipelineDigest> digest;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> native;
};
/// @brief PSO 生成時だけ使う CPU の Shader Bytecode と設定を保持する
struct ShaderRecord final
{
    ShaderCompileDesc desc;
    // Cook 済みの Bytecode は State の Pack 配列にあり、開発時の Bytecode は compiled が所有する
    D3D12_SHADER_BYTECODE bytecode{};
    std::optional<PipelineDigest> digest;
    Microsoft::WRL::ComPtr<IDxcBlob> compiled;
};
/// @brief Command が Manager と独立して PSO と対応 Root を維持する
struct PipelineRecord final
{
    bool isCompute = false;
    // PSO と一緒に Command に保持するため、提出後の Signature も Fence 完了まで有効
    std::mutex signatureMutex;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> meshSignature;
    std::uint64_t unusedParameters = 0;
    std::uint32_t inputSlots = 0;
    bool usesMeshShader = false;
    bool isDepthEnabled = false;
    GpuTextureFormat depthFormat = GpuTextureFormat::D32Float;
    std::vector<GpuTextureFormat> renderTargetFormats;
    PrimitiveTopology topology = PrimitiveTopology::Triangle;
    std::shared_ptr<RootRecord> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> native;
};

/// @brief バイト列が同一でも異なる File / Define から生成する場合があるため、Cache ではなく Handle に紐付ける
struct PipelineSource final
{
    std::variant<GraphicsPipelineStateDesc, ComputePipelineStateDesc> pipeline;
    ShaderCompileDesc primary;
    std::optional<ShaderCompileDesc> pixel;
    std::optional<ShaderCompileDesc> amplification;
};

/// @brief 開発用の生成条件だけを追加し、Cook 済みの実行では再コンパイル情報を確保しない
template <> struct Slot<PipelineRecord> final
{
    std::uint64_t generation = 1;
    std::shared_ptr<PipelineRecord> value;
    std::unique_ptr<PipelineSource> source{};
};

/// @brief Native Stream の型と値を D3D12 が要求する Pointer 境界で並べる
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T> struct alignas(void *) PipelineSubobject final
{
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    T value{};
};

/// @brief Input Layout を持たない MS＋PS の Pipeline State Stream を生成時だけ所有する
struct MeshPipelineStream final
{
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> root;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> meshShader;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> pixelShader;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sampleMask;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depthStencil;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samples;
};

/// @brief AS を使う PSO だけに追加の Stream Subobject を渡す
struct AmplifiedMeshPipelineStream final
{
    MeshPipelineStream mesh;
    PipelineSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> amplificationShader;
};

/// @brief 共通 Rasterizer・Depth・Target 設定から Mesh Shader PSO の Stream を構築する
HRESULT create_mesh_graphics_pipeline(const Microsoft::WRL::ComPtr<ID3D12Device> &a_device,
                                      const D3D12_GRAPHICS_PIPELINE_STATE_DESC &a_desc,
                                      const D3D12_SHADER_BYTECODE &a_meshShader,
                                      const D3D12_SHADER_BYTECODE *a_amplificationShader,
                                      ID3D12PipelineState **a_pipeline)
{
    Microsoft::WRL::ComPtr<ID3D12Device2> device;
    const auto queried = a_device.As(&device);
    if (FAILED(queried))
    {
        return queried;
    }
    AmplifiedMeshPipelineStream amplifiedStream;
    auto &stream = amplifiedStream.mesh;
    stream.root.value = a_desc.pRootSignature;
    stream.meshShader.value = a_meshShader;
    stream.pixelShader.value = a_desc.PS;
    stream.blend.value = a_desc.BlendState;
    stream.sampleMask.value = a_desc.SampleMask;
    stream.rasterizer.value = a_desc.RasterizerState;
    stream.depthStencil.value = a_desc.DepthStencilState;
    stream.topology.value = a_desc.PrimitiveTopologyType;
    stream.targets.value.NumRenderTargets = a_desc.NumRenderTargets;
    std::copy_n(a_desc.RTVFormats, a_desc.NumRenderTargets, stream.targets.value.RTFormats);
    stream.depthFormat.value = a_desc.DSVFormat;
    stream.samples.value = a_desc.SampleDesc;
    if (a_amplificationShader)
    {
        amplifiedStream.amplificationShader.value = *a_amplificationShader;
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(amplifiedStream), &amplifiedStream};
        return device->CreatePipelineState(&desc, IID_PPV_ARGS(a_pipeline));
    }
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    return device->CreatePipelineState(&desc, IID_PPV_ARGS(a_pipeline));
}

/// @brief 各 Handle の寿命とは独立して、再利用する Native 実体を保持する
template <typename T> struct CacheEntry final
{
    std::string key;
    std::shared_ptr<T> record;
};

/// @brief Pointer、Handle、構造体の Padding に依存しない Key を組み立てる
class PipelineKeyBuilder final
{
  public:
    /// @brief Native の固定設定または Key 形式を変更した場合は Version を進める
    explicit PipelineKeyBuilder(char a_kind) : m_key("CueEngine.DX12.PipelineKey.v1")
    {
        m_key.push_back(a_kind);
    }

    /// @brief 32 bit 値を固定の Byte 順に保存する
    void append(std::uint32_t a_value)
    {
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            m_key.push_back(static_cast<char>((a_value >> shift) & 0xffu));
        }
    }

    /// @brief 可変長の文字列の境界を Key に含める
    void append(std::string_view a_value)
    {
        const auto size = static_cast<std::uint64_t>(a_value.size());
        append(static_cast<std::uint32_t>(size));
        append(static_cast<std::uint32_t>(size >> 32));
        m_key.append(a_value);
    }

    /// @brief 固定長の内容識別子を Key に含める
    void append(const PipelineDigest &a_value)
    {
        m_key.append(reinterpret_cast<const char *>(a_value.data()), a_value.size());
    }

    /// @brief 構築した Key を呼出側へ移す
    std::string finish() &&
    {
        return std::move(m_key);
    }

  private:
    std::string m_key;
};

/// @brief 名前を除いた Root Parameter と Static Sampler の設定で Root を識別する
std::string root_key(const RootSignatureDesc &a_desc)
{
    PipelineKeyBuilder key('R');
    key.append(static_cast<std::uint32_t>(a_desc.parameters.size()));
    for (const auto &parameter : a_desc.parameters)
    {
        key.append(static_cast<std::uint32_t>(parameter.type));
        key.append(static_cast<std::uint32_t>(parameter.visibility));
        key.append(parameter.shaderRegister);
        key.append(parameter.registerSpace);
        key.append(parameter.count);
    }
    key.append(static_cast<std::uint32_t>(a_desc.samplers.size()));
    for (const auto &sampler : a_desc.samplers)
    {
        key.append(sampler.shaderRegister);
        key.append(sampler.registerSpace);
        key.append(static_cast<std::uint32_t>(sampler.visibility));
        key.append(static_cast<std::uint32_t>(sampler.filter));
        key.append(static_cast<std::uint32_t>(sampler.address));
        key.append(sampler.maxAnisotropy);
    }
    if (a_desc.isDirectResourceHeapIndexingEnabled)
    {
        key.append(true);
    }
    if (!a_desc.isInputAssemblerAllowed)
    {
        key.append(2u);
    }
    return std::move(key).finish();
}

/// @brief 実際の Shader 内容と Native の可変条件を Graphics PSO の Key にする
std::string graphics_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &a_desc, const RootRecord &a_root,
                         const ShaderRecord &a_geometry, const ShaderRecord *a_ps, const ShaderRecord *a_as)
{
    // Digest を取得できない場合も Native PSO は通常経路で生成する
    if (!a_root.digest || !a_geometry.digest || (a_ps && !a_ps->digest) || (a_as && !a_as->digest))
    {
        return {};
    }
    // 単一描画先の Cache を引き継ぎ、MRT は個数と出力順を Key に含める
    const bool usesMeshShader = a_geometry.desc.stage == ShaderStage::Mesh;
    const auto vertexKind = a_desc.NumRenderTargets == 1
        ? (a_desc.RasterizerState.AntialiasedLineEnable ? 'L' : 'G') : 'M';
    const char meshKind = a_as ? 'A' : 'S';
    const char kind = a_ps ? (usesMeshShader ? meshKind : vertexKind) : 'D';
    PipelineKeyBuilder key(kind);
    key.append(*a_root.digest);
    key.append(*a_geometry.digest);
    if (a_ps)
    {
        key.append(*a_ps->digest);
    }
    else
    {
        // 既存の Color Pipeline の Key を保ち、PS を持たない組合せに専用の識別子を使う
        key.append(usesMeshShader);
        key.append(a_as != nullptr);
        key.append(a_desc.RasterizerState.AntialiasedLineEnable != 0);
    }
    if (a_as)
    {
        key.append(*a_as->digest);
    }
    if (usesMeshShader || a_desc.NumRenderTargets > 1)
    {
        key.append(a_desc.NumRenderTargets);
        key.append(a_desc.RasterizerState.AntialiasedLineEnable != 0);
    }
    for (UINT index = 0; index < a_desc.NumRenderTargets; ++index)
    {
        key.append(static_cast<std::uint32_t>(a_desc.RTVFormats[index]));
    }
    key.append(static_cast<std::uint32_t>(a_desc.PrimitiveTopologyType));
    key.append(static_cast<std::uint32_t>(a_desc.RasterizerState.CullMode));
    key.append(static_cast<std::uint32_t>(a_desc.RasterizerState.FillMode));
    key.append(a_desc.RasterizerState.FrontCounterClockwise != 0);
    // Blend 無効時の Key を引き継ぎ、Blend を使う場合は RGB の係数を区別する
    const auto &blend = a_desc.BlendState.RenderTarget[0];
    key.append(blend.BlendEnable ? static_cast<std::uint32_t>(blend.SrcBlend) |
        (static_cast<std::uint32_t>(blend.DestBlend) << 8) : 0u);
    key.append(a_desc.DepthStencilState.DepthEnable != 0);
    key.append(static_cast<std::uint32_t>(a_desc.DepthStencilState.DepthWriteMask));
    key.append(static_cast<std::uint32_t>(a_desc.DepthStencilState.DepthFunc));
    key.append(static_cast<std::uint32_t>(a_desc.DSVFormat));
    key.append(a_desc.InputLayout.NumElements);
    for (UINT index = 0; index < a_desc.InputLayout.NumElements; ++index)
    {
        const auto &element = a_desc.InputLayout.pInputElementDescs[index];
        key.append(std::string_view(element.SemanticName));
        key.append(element.SemanticIndex);
        key.append(static_cast<std::uint32_t>(element.Format));
        key.append(element.InputSlot);
        key.append(element.AlignedByteOffset);
    }
    return std::move(key).finish();
}

/// @brief Root と Compute Shader の内容で Compute PSO を識別する
std::string compute_key(const RootRecord &a_root, const ShaderRecord &a_shader)
{
    if (!a_root.digest || !a_shader.digest)
    {
        return {};
    }
    PipelineKeyBuilder key('C');
    key.append(*a_root.digest);
    key.append(*a_shader.digest);
    return std::move(key).finish();
}

/// @brief Native 失敗値を操作名とともに保持する
Error pipeline_error(const char *a_operation, HRESULT a_result)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_result)};
}
/// @brief Cook の索引に使う区切り文字や埋め込み NUL がない有効な項目だけを受け付ける
bool is_shader_key_component(std::string_view a_text) noexcept
{
    return !a_text.empty() && a_text.find_first_of(std::string_view("|\r\n\0", 4)) == std::string_view::npos;
}
/// @brief Stage と指定 Profile を照合し、Cook と同じ順番で Variant の検索キーを作る
Result<std::string> cooked_shader_key(const ShaderCompileDesc &a_desc)
{
    using keyResult = Result<std::string>;
    const auto defaultProfile = default_shader_profile(a_desc.stage);
    const auto profile = a_desc.targetProfile.empty() ? defaultProfile : std::string_view(a_desc.targetProfile);
    if (defaultProfile.empty() || !profile.starts_with(defaultProfile.substr(0, 3)) ||
        !is_shader_key_component(profile) || !is_shader_key_component(a_desc.filePath) ||
        !is_shader_key_component(a_desc.entryPoint) || !std::ranges::all_of(a_desc.defines, is_shader_key_component))
    {
        return keyResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.cooked_shader_desc"});
    }

    // Define の並びも Compile 条件に含め、同じ Entry から作られた別の Variant を使わせない
    auto key = a_desc.filePath + '|' + a_desc.entryPoint + '|';
    key.append(profile).push_back('|');
    for (std::size_t index = 0; index < a_desc.defines.size(); ++index)
    {
        if (index != 0)
        {
            key += '|';
        }
        key += a_desc.defines[index];
    }
    return keyResult::success(std::move(key));
}
/// @brief 所属、世代と貸出状態を照合して Registry の実体を借用する
template <typename T, typename H>
std::shared_ptr<T> find_record(const std::vector<Slot<T>> &a_slots, H a_handle, std::uint64_t a_id)
{
    return a_handle.managerId == a_id && a_handle.is_valid() && a_handle.index < a_slots.size() &&
                   a_slots[a_handle.index].generation == a_handle.generation
               ? a_slots[a_handle.index].value
               : nullptr;
}
/// @brief 世代が尽きた Slot を再利用せず、生成物を一度だけ登録する
template <typename H, typename T>
Result<H> insert_record(std::vector<Slot<T>> &a_slots, std::shared_ptr<T> a_record, std::uint64_t a_id)
{
    // 再利用可能な Slot を探し、世代付き Handle を返す
    for (std::size_t index = 0; index < a_slots.size(); ++index)
    {
        auto &slot = a_slots[index];
        if (!slot.value && slot.generation != (std::numeric_limits<std::uint64_t>::max)())
        {
            slot.value = std::move(a_record);
            return Result<H>::success({static_cast<std::uint32_t>(index), slot.generation, a_id});
        }
    }
    if (a_slots.size() >= (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<H>::failure({ErrorCategory::InvalidState, "DX12PipelineManager.capacity"});
    }
    a_slots.push_back({1, std::move(a_record)});
    return Result<H>::success({static_cast<std::uint32_t>(a_slots.size() - 1), 1, a_id});
}

/// @brief 設定が一致する Cache の実体を取得する
template <typename T>
std::shared_ptr<T> find_cached(const std::vector<CacheEntry<T>> &a_cache, const std::string &a_key)
{
    if (a_key.empty())
    {
        return nullptr;
    }
    const auto found = std::ranges::find(a_cache, a_key, &CacheEntry<T>::key);
    return found != a_cache.end() ? found->record : nullptr;
}

/// @brief Handle を登録できた場合に限り、生成済みの実体を Cache に公開する
template <typename H, typename T>
Result<H> publish_record(std::vector<Slot<T>> &a_slots, std::vector<CacheEntry<T>> &a_cache,
                         std::size_t a_capacity, std::string a_key, std::shared_ptr<T> a_record, std::uint64_t a_id)
{
    auto result = insert_record<H>(a_slots, a_record, a_id);
    if (result.has_value() && !a_key.empty())
    {
        // Cache の枠は作成時に確保済み。古い実体を外しても Handle と Command が所有していれば生存する
        if (a_cache.size() == a_capacity)
        {
            a_cache.erase(a_cache.begin());
        }
        a_cache.push_back({std::move(a_key), std::move(a_record)});
    }
    return result;
}
/// @brief Handle を失効させ、Command や PSO が持つ共有参照へ寿命を引き継ぐ
template <typename T, typename H>
Result<void> retire_record(std::vector<Slot<T>> &a_slots, H a_handle, std::uint64_t a_id)
{
    if (!find_record(a_slots, a_handle, a_id))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.retire.handle"});
    }
    auto &slot = a_slots[a_handle.index];
    slot.value.reset();
    if constexpr (std::is_same_v<T, PipelineRecord>)
    {
        slot.source.reset();
    }
    ++slot.generation;
    return Result<void>::success();
}
/// @brief 不正な列挙値を Native API へ渡さない
bool visibility(ShaderVisibility a_visibility, D3D12_SHADER_VISIBILITY &a_native)
{
    switch (a_visibility)
    {
    case ShaderVisibility::All:
        a_native = D3D12_SHADER_VISIBILITY_ALL;
        return true;
    case ShaderVisibility::Vertex:
        a_native = D3D12_SHADER_VISIBILITY_VERTEX;
        return true;
    case ShaderVisibility::Pixel:
        a_native = D3D12_SHADER_VISIBILITY_PIXEL;
        return true;
    case ShaderVisibility::Mesh:
        a_native = D3D12_SHADER_VISIBILITY_MESH;
        return true;
    case ShaderVisibility::Amplification:
        a_native = D3D12_SHADER_VISIBILITY_AMPLIFICATION;
        return true;
    }
    return false;
}
/// @brief 現行 Color Format を Native PSO Format に対応させる
DXGI_FORMAT texture_format(GpuTextureFormat a_format)
{
    return a_format == GpuTextureFormat::D32Float || is_sample_only_format(a_format)
               ? DXGI_FORMAT_UNKNOWN
               : native_texture_format(a_format);
}
/// @brief Cache Hit でも診断名の形式を確認し、Native 用に変換する
Result<std::wstring> object_name(const std::string &a_name)
{
    if (a_name.find('\0') != std::string::npos)
    {
        return Result<std::wstring>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.name"});
    }
    return utf8_to_utf16(a_name.empty() ? "Cue.PipelineObject" : a_name);
}

/// @brief 最初に Native Object を生成したときの診断名を維持する
Result<void> name_object(ID3D12Object &a_object, const wchar_t *a_name)
{
    const HRESULT hr = a_object.SetName(a_name);
    return FAILED(hr) ? Result<void>::failure(pipeline_error("ID3D12Object.SetName", hr)) : Result<void>::success();
}
} // namespace

struct DX12PipelineManager::State final
{
    /// @brief Handle を公開する前に Cache の枠を確保し、利用中の追加割り当てと失敗を避ける
    State(const DX12RenderDevice &a_device, const Path &a_directory) : diskCache(a_device, a_directory)
    {
        rootCache.reserve(k_rootCacheCapacity);
        pipelineCache.reserve(k_pipelineCacheCapacity);
    }

    /// @brief 不変な Pipeline の参照だけ取得し、以降の Command 記録と検証は Lock の外で行う
    [[nodiscard]] std::shared_ptr<PipelineRecord> find_pipeline(PipelineStateHandle a_handle) const
    {
        std::lock_guard lock(mutex);
        return find_record(pipelines, a_handle, id);
    }

    mutable std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    // Registry の Bytecode より長く、その取得元の所有値を保持する
    std::unique_ptr<DX12ShaderCompiler> compiler;
    std::shared_ptr<const std::vector<CookedShader>> cookedShaders;
    std::uint64_t id = 0;
    std::vector<Slot<RootRecord>> roots;
    std::vector<Slot<ShaderRecord>> shaders;
    std::vector<Slot<PipelineRecord>> pipelines;
    std::vector<CacheEntry<RootRecord>> rootCache;
    std::vector<CacheEntry<PipelineRecord>> pipelineCache;
    PipelineCacheStats stats;
    DX12PipelineDiskCache diskCache;
};

/// @brief Factory が成功するまで空の所有状態を保持する
DX12PipelineManager::DX12PipelineManager(CreateToken) noexcept
{
}
/// @brief Command が参照する PSO と Root は Registry の外でも生存できる
DX12PipelineManager::~DX12PipelineManager() = default;

/// @brief Native Device と指定された Shader の取得元が揃った場合だけ Manager を公開する
Result<std::unique_ptr<DX12PipelineManager>> DX12PipelineManager::create(DX12RenderDevice &a_device,
    IFileSystem *a_files, std::shared_ptr<const std::vector<CookedShader>> a_cookedShaders,
    const Path &a_pipelineCacheDirectory)
{
    using managerResult = Result<std::unique_ptr<DX12PipelineManager>>;
    if (!a_device.device())
    {
        return managerResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.create.device"});
    }
    std::uint64_t id = g_nextManagerId.load(std::memory_order_relaxed);
    while (id != (std::numeric_limits<std::uint64_t>::max)() &&
           !g_nextManagerId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
    {
    }
    if (id == (std::numeric_limits<std::uint64_t>::max)())
    {
        return managerResult::failure({ErrorCategory::Fatal, "DX12PipelineManager.id_exhausted"});
    }
    try
    {
        auto manager = std::make_unique<DX12PipelineManager>(CreateToken{});
        manager->m_state = std::make_unique<State>(a_device, a_pipelineCacheDirectory);
        manager->m_state->device = a_device.device();
        manager->m_state->id = id;
        if (a_cookedShaders)
        {
            manager->m_state->cookedShaders = std::move(a_cookedShaders);
        }
        else
        {
            // Cook を指定した App が DXC DLL や開発機の HLSL へアクセスする経路を持たないようにする
            auto compilerResult = DX12ShaderCompiler::create(a_files, a_device.is_warp());
            if (!compilerResult.has_value())
            {
                return managerResult::failure(*compilerResult.try_error());
            }
            manager->m_state->compiler = compilerResult.take_value();
        }
        return managerResult::success(std::move(manager));
    }
    catch (const std::bad_alloc &)
    {
        return managerResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.create.allocation"});
    }
}

/// @brief Descriptor Table、Root Descriptor、Constants と Static Sampler を Native 設定へ変換する
Result<RootSignatureHandle> DX12PipelineManager::create_root_signature(RootSignatureDesc a_desc)
{
    using rootResult = Result<RootSignatureHandle>;
    if (a_desc.parameters.size() > 64 || a_desc.samplers.size() > 16)
    {
        return rootResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.root.size"});
    }
    try
    {
        const auto name = object_name(a_desc.name);
        if (!name.has_value())
        {
            return rootResult::failure(*name.try_error());
        }
        auto key = root_key(a_desc);
        std::lock_guard lock(m_state->mutex);
        if (auto cached = find_cached(m_state->rootCache, key))
        {
            ++m_state->stats.rootHits;
            return insert_record<RootSignatureHandle>(m_state->roots, std::move(cached), m_state->id);
        }
        std::vector<D3D12_ROOT_PARAMETER> parameters(a_desc.parameters.size());
        std::vector<D3D12_DESCRIPTOR_RANGE> ranges(a_desc.parameters.size());
        std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(a_desc.samplers.size());
        // 抽象 Root Parameter を Native の定義へ変換する
        for (std::size_t index = 0; index < parameters.size(); ++index)
        {
            const auto &source = a_desc.parameters[index];
            auto &target = parameters[index];
            if (!visibility(source.visibility, target.ShaderVisibility) || source.count == 0)
            {
                return rootResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.root.parameter"});
            }
            switch (source.type)
            {
            case RootParameterType::SrvTable:
            case RootParameterType::CbvTable:
            case RootParameterType::UavTable:
            case RootParameterType::SamplerTable:
            {
                auto &range = ranges[index];
                range.RangeType = source.type == RootParameterType::SrvTable       ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                                  : source.type == RootParameterType::SamplerTable ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                                  : source.type == RootParameterType::CbvTable     ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                                                                                   : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                range.NumDescriptors = source.count;
                range.BaseShaderRegister = source.shaderRegister;
                range.RegisterSpace = source.registerSpace;
                range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
                target.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                target.DescriptorTable = {1, &range};
                break;
            }
            case RootParameterType::Constants:
                target.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                target.Constants = {source.shaderRegister, source.registerSpace, source.count};
                break;
            case RootParameterType::ConstantBuffer:
            case RootParameterType::ShaderResource:
            case RootParameterType::UnorderedAccess:
                if (source.count != 1)
                {
                    return rootResult::failure(
                        {ErrorCategory::InvalidArgument, "DX12PipelineManager.root.descriptor_count"});
                }
                target.ParameterType = source.type == RootParameterType::ConstantBuffer ? D3D12_ROOT_PARAMETER_TYPE_CBV
                                       : source.type == RootParameterType::ShaderResource
                                           ? D3D12_ROOT_PARAMETER_TYPE_SRV
                                           : D3D12_ROOT_PARAMETER_TYPE_UAV;
                target.Descriptor = {source.shaderRegister, source.registerSpace};
                break;
            default:
                return rootResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.root.type"});
            }
        }
        // 固定 Sampler の設定を Root Signature の定義へ移す
        for (std::size_t index = 0; index < samplers.size(); ++index)
        {
            const auto &source = a_desc.samplers[index];
            auto &target = samplers[index];
            const bool anisotropic = source.filter == SamplerFilter::Anisotropic;
            if (!visibility(source.visibility, target.ShaderVisibility) ||
                (!anisotropic && source.filter != SamplerFilter::Point && source.filter != SamplerFilter::Linear) ||
                source.maxAnisotropy < 1 || source.maxAnisotropy > (anisotropic ? 16u : 1u) ||
                (source.address != SamplerAddressMode::Clamp && source.address != SamplerAddressMode::Wrap))
            {
                return rootResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.root.sampler"});
            }
            target.Filter = anisotropic ? D3D12_FILTER_ANISOTROPIC
                          : source.filter == SamplerFilter::Linear ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                                                                   : D3D12_FILTER_MIN_MAG_MIP_POINT;
            target.AddressU = target.AddressV = target.AddressW = source.address == SamplerAddressMode::Clamp
                                                                      ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP
                                                                      : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            target.ShaderRegister = source.shaderRegister;
            target.RegisterSpace = source.registerSpace;
            target.MaxLOD = D3D12_FLOAT32_MAX;
            target.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            target.MaxAnisotropy = source.maxAnisotropy;
        }
        D3D12_ROOT_SIGNATURE_DESC native{};
        native.NumParameters = static_cast<UINT>(parameters.size());
        native.pParameters = parameters.data();
        native.NumStaticSamplers = static_cast<UINT>(samplers.size());
        native.pStaticSamplers = samplers.data();
        native.Flags = a_desc.isInputAssemblerAllowed ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                                                     : D3D12_ROOT_SIGNATURE_FLAG_NONE;
        if (a_desc.isDirectResourceHeapIndexingEnabled)
        {
            native.Flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        }
        Microsoft::WRL::ComPtr<ID3DBlob> serialized;
        Microsoft::WRL::ComPtr<ID3DBlob> diagnostics;
        ++m_state->stats.rootMisses;
        HRESULT hr = D3D12SerializeRootSignature(&native, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &diagnostics);
        if (FAILED(hr))
        {
            return rootResult::failure(pipeline_error("D3D12SerializeRootSignature", hr));
        }
        // Root の設定と Native 実体を同じ共有 Record へ保持する
        auto record = std::make_shared<RootRecord>();
        // 直列化した定義から GPU の Root Signature を生成する
        hr = device()->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                           IID_PPV_ARGS(&record->native));
        if (FAILED(hr))
        {
            return rootResult::failure(pipeline_error("ID3D12Device.CreateRootSignature", hr));
        }
        auto nameResult = name_object(*record->native.Get(), name.try_value()->c_str());
        if (!nameResult.has_value())
        {
            return rootResult::failure(*nameResult.try_error());
        }
        record->digest = sha256(std::as_bytes(std::span(key.data(), key.size())));
        record->desc = std::move(a_desc);
        return publish_record<RootSignatureHandle>(m_state->roots, m_state->rootCache, k_rootCacheCapacity,
                                                   std::move(key), std::move(record), m_state->id);
    }
    catch (const std::bad_alloc &)
    {
        return rootResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.root.allocation"});
    }
}

Result<bool> DX12PipelineManager::has_cooked_shader(const ShaderCompileDesc &a_desc) const
{
    using shaderResult = Result<bool>;
    if (!m_state->cookedShaders)
    {
        return shaderResult::success(false);
    }
    try
    {
        const auto key = cooked_shader_key(a_desc);
        if (!key.has_value())
        {
            return shaderResult::failure(*key.try_error());
        }
        const auto &shaders = *m_state->cookedShaders;
        const auto found = std::ranges::find(shaders, *key.try_value(), &CookedShader::key);
        return shaderResult::success(found != shaders.end() && !found->bytecode.empty());
    }
    catch (const std::bad_alloc &)
    {
        return shaderResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.cooked_shader_lookup"});
    }
}

/// @brief 対応する Bytecode を取得し、成功した場合だけ Registry に公開する
Result<ShaderBlobHandle> DX12PipelineManager::create_shader_blob(ShaderCompileDesc a_desc)
{
    using shaderResult = Result<ShaderBlobHandle>;
    try
    {
        std::lock_guard lock(m_state->mutex);
        auto record = std::make_shared<ShaderRecord>();
        if (m_state->cookedShaders)
        {
            const auto key = cooked_shader_key(a_desc);
            if (!key.has_value())
            {
                return shaderResult::failure(*key.try_error());
            }
            const auto &shaders = *m_state->cookedShaders;
            const auto found = std::ranges::find(shaders, *key.try_value(), &CookedShader::key);
            if (found == shaders.end() || found->bytecode.empty())
            {
                return shaderResult::failure({ErrorCategory::InvalidState,
                    "DX12PipelineManager.cooked_shader_missing:" + *key.try_value()});
            }
            // Pack から読んだ配列を共有したまま、Bytecode を複製せず PSO の入力へ渡す
            record->bytecode = {found->bytecode.data(), found->bytecode.size()};
        }
        else
        {
            auto compiled = m_state->compiler->compile(a_desc);
            if (!compiled.has_value())
            {
                return shaderResult::failure(*compiled.try_error());
            }
            record->compiled = compiled.take_value();
            record->bytecode = {record->compiled->GetBufferPointer(), record->compiled->GetBufferSize()};
        }
        const auto *bytes = static_cast<const std::byte *>(record->bytecode.pShaderBytecode);
        record->digest = sha256(std::span(bytes, record->bytecode.BytecodeLength));
        record->desc = std::move(a_desc);
        return insert_record<ShaderBlobHandle>(m_state->shaders, std::move(record), m_state->id);
    }
    catch (const std::bad_alloc &)
    {
        return shaderResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.shader.allocation"});
    }
}

/// @brief Shader Stage、依存 Handle と描画先の形式を照合して Graphics PSO を生成する
Result<PipelineStateHandle> DX12PipelineManager::create_graphics_pipeline(GraphicsPipelineStateDesc a_desc)
{
    using pipelineResult = Result<PipelineStateHandle>;
    std::lock_guard lock(m_state->mutex);
    // PSO が参照する Root と各 Shader の Handle・世代を照合する
    auto root = find_record(m_state->roots, a_desc.rootSignature, m_state->id);
    const bool usesMeshShader = a_desc.meshShader.is_valid();
    const auto geometryStage = usesMeshShader ? ShaderStage::Mesh : ShaderStage::Vertex;
    auto geometry = find_record(m_state->shaders, usesMeshShader ? a_desc.meshShader : a_desc.vertexShader, m_state->id);
    auto ps = find_record(m_state->shaders, a_desc.pixelShader, m_state->id);
    auto amplification = find_record(m_state->shaders, a_desc.amplificationShader, m_state->id);
    const bool hasValidTarget = a_desc.isDepthOnly
        ? a_desc.isDepthEnabled && (!a_desc.pixelShader.is_valid() || (ps && ps->desc.stage == ShaderStage::Pixel)) &&
              a_desc.additionalRenderTargetFormats.empty() &&
              !a_desc.isAlphaBlendEnabled && !a_desc.isPremultipliedAlphaBlendEnabled
        : ps && ps->desc.stage == ShaderStage::Pixel && texture_format(a_desc.renderTargetFormat) != DXGI_FORMAT_UNKNOWN;
    if (!root || !geometry || geometry->desc.stage != geometryStage || !hasValidTarget ||
        (a_desc.isPremultipliedAlphaBlendEnabled && (a_desc.isAlphaBlendEnabled || a_desc.isAdditiveBlendEnabled)) ||
        (a_desc.amplificationShader.is_valid() &&
         (!usesMeshShader || !amplification || amplification->desc.stage != ShaderStage::Amplification)) ||
        (usesMeshShader && (a_desc.vertexShader.is_valid() || !a_desc.inputElements.empty() ||
                            root->desc.isInputAssemblerAllowed || a_desc.topology == PrimitiveTopology::Point)) ||
        a_desc.additionalRenderTargetFormats.size() >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        (a_desc.isDepthEnabled && a_desc.depthFormat != GpuTextureFormat::D32Float) ||
        (a_desc.topology != PrimitiveTopology::Triangle && a_desc.topology != PrimitiveTopology::Line &&
         a_desc.topology != PrimitiveTopology::Point) ||
        (a_desc.cullMode != CullMode::None && a_desc.cullMode != CullMode::Front && a_desc.cullMode != CullMode::Back))
    {
        return pipelineResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.graphics.desc"});
    }
    try
    {
        // Shader Bytecode は PSO の生成呼び出し中に参照する
        D3D12_GRAPHICS_PIPELINE_STATE_DESC native{};
        native.pRootSignature = root->native.Get();
        if (!usesMeshShader)
        {
            native.VS = geometry->bytecode;
        }
        if (ps)
        {
            native.PS = ps->bytecode;
        }
        auto &blend = native.BlendState.RenderTarget[0];
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        blend.BlendEnable = a_desc.isAlphaBlendEnabled || a_desc.isAdditiveBlendEnabled ||
                            a_desc.isPremultipliedAlphaBlendEnabled;
        blend.SrcBlend = a_desc.isPremultipliedAlphaBlendEnabled ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
        blend.DestBlend = a_desc.isAdditiveBlendEnabled ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = a_desc.isAdditiveBlendEnabled ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        native.RasterizerState.FillMode = a_desc.isWireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        native.RasterizerState.CullMode = a_desc.cullMode == CullMode::None   ? D3D12_CULL_MODE_NONE
                                          : a_desc.cullMode == CullMode::Back ? D3D12_CULL_MODE_BACK
                                                                              : D3D12_CULL_MODE_FRONT;
        native.RasterizerState.DepthClipEnable = true;
        native.RasterizerState.FrontCounterClockwise = a_desc.isFrontCounterClockwise;
        native.RasterizerState.AntialiasedLineEnable =
            a_desc.topology == PrimitiveTopology::Line && a_desc.isLineAntialiasingEnabled;
        native.DepthStencilState.DepthEnable = a_desc.isDepthEnabled;
        native.DepthStencilState.DepthWriteMask =
            a_desc.isDepthEnabled && a_desc.isDepthWriteEnabled ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        native.DepthStencilState.DepthFunc =
            a_desc.isDepthEqualAccepted ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_LESS;
        native.DepthStencilState.StencilEnable = false;
        native.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                              D3D12_COMPARISON_FUNC_ALWAYS};
        native.DepthStencilState.BackFace = native.DepthStencilState.FrontFace;
        native.DSVFormat = a_desc.isDepthEnabled ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
        std::vector<D3D12_INPUT_ELEMENT_DESC> inputs;
        if (a_desc.inputElements.size() > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT)
            return pipelineResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.graphics.inputs"});
        inputs.reserve(a_desc.inputElements.size());
        for (const auto &element : a_desc.inputElements)
        {
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            switch (element.format)
            {
            case VertexElementFormat::Float2:
                format = DXGI_FORMAT_R32G32_FLOAT;
                break;
            case VertexElementFormat::Float3:
                format = DXGI_FORMAT_R32G32B32_FLOAT;
                break;
            case VertexElementFormat::Float4:
                format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                break;
            }
            if (format == DXGI_FORMAT_UNKNOWN || element.semantic.empty() ||
                element.semantic.find('\0') != std::string::npos ||
                element.inputSlot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
                element.byteOffset > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
                return pipelineResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.graphics.input"});
            inputs.push_back({element.semantic.c_str(), element.semanticIndex, format, element.inputSlot,
                              element.byteOffset, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
        }
        native.InputLayout = {inputs.data(), static_cast<UINT>(inputs.size())};
        native.SampleMask = (std::numeric_limits<UINT>::max)();
        native.PrimitiveTopologyType =
            a_desc.topology == PrimitiveTopology::Triangle ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
            : a_desc.topology == PrimitiveTopology::Line   ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                                           : D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        if (!a_desc.isDepthOnly)
        {
            native.NumRenderTargets = 1 + static_cast<UINT>(a_desc.additionalRenderTargetFormats.size());
            native.RTVFormats[0] = texture_format(a_desc.renderTargetFormat);
        }
        for (UINT index = 1; index < native.NumRenderTargets; ++index)
        {
            native.RTVFormats[index] = texture_format(a_desc.additionalRenderTargetFormats[index - 1]);
            if (native.RTVFormats[index] == DXGI_FORMAT_UNKNOWN)
            {
                return pipelineResult::failure(
                    {ErrorCategory::InvalidArgument, "DX12PipelineManager.graphics.render_target"});
            }
        }
        native.SampleDesc.Count = 1;
        const auto name = object_name(a_desc.name);
        if (!name.has_value())
        {
            return pipelineResult::failure(*name.try_error());
        }
        auto key = graphics_key(native, *root, *geometry, ps.get(), amplification.get());
        std::unique_ptr<PipelineSource> source;
        if (m_state->compiler)
        {
            source = std::make_unique<PipelineSource>();
            source->pipeline = a_desc;
            source->primary = geometry->desc;
            if (ps)
            {
                source->pixel = ps->desc;
            }
            if (amplification)
            {
                source->amplification = amplification->desc;
            }
        }
        const auto attachSource = [&](pipelineResult a_result)
        {
            if (const auto *handle = a_result.try_value())
            {
                m_state->pipelines[handle->index].source = std::move(source);
            }
            return a_result;
        };
        if (auto cached = find_cached(m_state->pipelineCache, key))
        {
            ++m_state->stats.pipelineHits;
            return attachSource(insert_record<PipelineStateHandle>(m_state->pipelines, std::move(cached), m_state->id));
        }
        ++m_state->stats.pipelineMisses;

        // 同じ Device 上でだけ Native PSO を共有し、利用中は Root も所有する
        auto record = std::make_shared<PipelineRecord>();
        record->root = std::move(root);
        if (native.NumRenderTargets != 0)
        {
            record->renderTargetFormats.reserve(native.NumRenderTargets);
            record->renderTargetFormats.push_back(a_desc.renderTargetFormat);
            record->renderTargetFormats.insert(record->renderTargetFormats.end(),
                a_desc.additionalRenderTargetFormats.begin(), a_desc.additionalRenderTargetFormats.end());
        }
        record->isDepthEnabled = a_desc.isDepthEnabled;
        record->depthFormat = a_desc.isDepthEnabled ? a_desc.depthFormat : GpuTextureFormat::D32Float;
        record->topology = a_desc.topology;
        record->usesMeshShader = usesMeshShader;
        for (const auto &input : inputs)
        {
            record->inputSlots |= std::uint32_t{1} << input.InputSlot;
        }
        if (usesMeshShader && !amplification)
        {
            // AS の有無で共有する Root のうち、AS 専用の入力だけを検証対象から除く
            for (std::size_t index = 0; index < record->root->desc.parameters.size(); ++index)
            {
                if (record->root->desc.parameters[index].visibility == ShaderVisibility::Amplification)
                {
                    record->unusedParameters |= std::uint64_t{1} << index;
                }
            }
        }
        const auto *amplificationBytecode = amplification ? &amplification->bytecode : nullptr;
        const auto hr = usesMeshShader
            ? create_mesh_graphics_pipeline(m_state->device, native, geometry->bytecode, amplificationBytecode,
                                            record->native.GetAddressOf())
            : m_state->diskCache.create_graphics(*device(), key, native, record->native.GetAddressOf());
        if (FAILED(hr))
        {
            return pipelineResult::failure(pipeline_error(usesMeshShader ? "ID3D12Device2.CreatePipelineState"
                                                                        : "ID3D12Device.CreateGraphicsPipelineState", hr));
        }
        auto nameResult = name_object(*record->native.Get(), name.try_value()->c_str());
        if (!nameResult.has_value())
        {
            return pipelineResult::failure(*nameResult.try_error());
        }
        return attachSource(publish_record<PipelineStateHandle>(m_state->pipelines, m_state->pipelineCache,
                    k_pipelineCacheCapacity, std::move(key), std::move(record), m_state->id));
    }
    catch (const std::bad_alloc &)
    {
        return pipelineResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.graphics.allocation"});
    }
}

/// @brief 描画記録前に PSO と Depth Attachment の組合せを検証する
Result<void> DX12PipelineManager::validate_depth_target(PipelineStateHandle a_pipeline,
                                                        std::optional<GpuTextureFormat> a_depth) const
{
    auto pipeline = m_state->find_pipeline(a_pipeline);
    if (!pipeline || pipeline->isCompute || pipeline->isDepthEnabled != a_depth.has_value() ||
        (a_depth && pipeline->depthFormat != *a_depth))
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.depth_target"});
    return Result<void>::success();
}

/// @brief 同じ PSO の Root 定数へ Draw Index を書く Indexed Draw Signature を作る
Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>> DX12PipelineManager::create_mesh_command_signature(
    PipelineStateHandle a_pipeline, std::uint32_t a_drawIndexRootParameter)
{
    return create_indirect_signature(a_pipeline, a_drawIndexRootParameter, 1, false);
}

/// @brief 指定 Root 定数の直後に Mesh Dispatch の Group 数を置く Signature を作る
Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>> DX12PipelineManager::create_mesh_dispatch_command_signature(
    PipelineStateHandle a_pipeline, std::uint32_t a_rootParameter, std::uint32_t a_constantCount)
{
    return create_indirect_signature(a_pipeline, a_rootParameter, a_constantCount, true);
}

/// @brief Pipeline と Root の設定を確認し、実行方式に対応する Native Signature を作る
Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>> DX12PipelineManager::create_indirect_signature(
    PipelineStateHandle a_pipeline, std::uint32_t a_rootParameter, std::uint32_t a_constantCount, bool a_usesMeshShader)
{
    using SignatureResult = Result<Microsoft::WRL::ComPtr<ID3D12CommandSignature>>;
    auto pipeline = m_state->find_pipeline(a_pipeline);
    if (!pipeline || pipeline->isCompute || pipeline->usesMeshShader != a_usesMeshShader ||
        a_rootParameter >= pipeline->root->desc.parameters.size())
    {
        return SignatureResult::failure(
            {ErrorCategory::InvalidArgument, "DX12PipelineManager.mesh_signature.pipeline"});
    }
    const auto &parameter = pipeline->root->desc.parameters[a_rootParameter];
    if (parameter.type != RootParameterType::Constants || a_constantCount == 0 || parameter.count < a_constantCount ||
        (a_usesMeshShader && parameter.count != a_constantCount))
    {
        return SignatureResult::failure(
            {ErrorCategory::InvalidArgument, "DX12PipelineManager.mesh_signature.parameter"});
    }
    // 共通 Mesh Command は先頭 Root の全定数を書き込む。ほかの形式とは共有しない
    const bool cacheable = a_rootParameter == 0 && parameter.count == a_constantCount;
    std::lock_guard lock(pipeline->signatureMutex);
    if (cacheable && pipeline->meshSignature)
    {
        return SignatureResult::success(pipeline->meshSignature);
    }
    D3D12_INDIRECT_ARGUMENT_DESC arguments[2]{};
    arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    arguments[0].Constant.RootParameterIndex = a_rootParameter;
    arguments[0].Constant.DestOffsetIn32BitValues = 0;
    arguments[0].Constant.Num32BitValuesToSet = a_constantCount;
    arguments[1].Type = a_usesMeshShader ? D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH
                                       : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    constexpr UINT k_constantSize = sizeof(std::uint32_t);
    constexpr UINT k_meshDispatchSize = sizeof(D3D12_DISPATCH_MESH_ARGUMENTS);
    constexpr UINT k_drawIndexedSize = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    desc.ByteStride = a_constantCount * k_constantSize + (a_usesMeshShader ? k_meshDispatchSize : k_drawIndexedSize);
    static_assert(sizeof(std::uint32_t) + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) == 24);
    static_assert(sizeof(D3D12_DISPATCH_MESH_ARGUMENTS) == 12);
    desc.NumArgumentDescs = 2;
    desc.pArgumentDescs = arguments;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
    const auto created =
        device()->CreateCommandSignature(&desc, pipeline->root->native.Get(), IID_PPV_ARGS(&signature));
    if (FAILED(created))
    {
        return SignatureResult::failure(pipeline_error("ID3D12Device.CreateCommandSignature", created));
    }
    auto named = name_object(*signature.Get(), a_usesMeshShader ? L"CueEngine Mesh Dispatch Signature"
                                                              : L"CueEngine Mesh Indexed Signature");
    if (!named.has_value())
    {
        return SignatureResult::failure(*named.try_error());
    }
    if (cacheable)
    {
        pipeline->meshSignature = signature;
    }
    return SignatureResult::success(std::move(signature));
}

/// @brief CS は通常の PSO Cache を経由し、Library は DXR の State Object に渡す
Result<void> DX12PipelineManager::initialize_ray_query(RootSignatureHandle a_root, ShaderBlobHandle a_shader,
                                                       DX12RayQueryPipeline &a_pipeline)
{
    if (a_pipeline.path() == DX12RayQueryPath::Inline)
    {
        auto pipeline = create_compute_pipeline({"Ray Search", a_root, a_shader});
        if (!pipeline.has_value())
        {
            return Result<void>::failure(*pipeline.try_error());
        }
        auto record = m_state->find_pipeline(*pipeline.try_value());
        auto retired = retire(pipeline.take_value());
        if (!retired.has_value() || !record)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12RayQueryPipeline.compute"});
        }
        a_pipeline.m_root = record->root->native;
        a_pipeline.m_compute = record->native;
        return Result<void>::success();
    }
    std::lock_guard lock(m_state->mutex);
    auto root = find_record(m_state->roots, a_root, m_state->id);
    auto shader = find_record(m_state->shaders, a_shader, m_state->id);
    if (!root || !shader || shader->desc.stage != ShaderStage::Library)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12RayQueryPipeline.library"});
    }
    a_pipeline.m_root = root->native;
    return a_pipeline.build_dispatch(*m_state->device.Get(), shader->bytecode);
}

/// @brief Root と Compute Shader の組合せから Compute PSO を生成する
Result<PipelineStateHandle> DX12PipelineManager::create_compute_pipeline(ComputePipelineStateDesc a_desc)
{
    using pipelineResult = Result<PipelineStateHandle>;
    std::lock_guard lock(m_state->mutex);
    // Compute 用 Root と Shader の種類・所有系列を検証する
    auto root = find_record(m_state->roots, a_desc.rootSignature, m_state->id);
    auto shader = find_record(m_state->shaders, a_desc.computeShader, m_state->id);
    if (!root || !shader || shader->desc.stage != ShaderStage::Compute ||
        root->desc.isDirectResourceHeapIndexingEnabled)
    {
        return pipelineResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.compute.desc"});
    }
    try
    {
        const auto name = object_name(a_desc.name);
        if (!name.has_value())
        {
            return pipelineResult::failure(*name.try_error());
        }
        auto key = compute_key(*root, *shader);
        std::unique_ptr<PipelineSource> source;
        if (m_state->compiler)
        {
            source = std::make_unique<PipelineSource>();
            source->pipeline = a_desc;
            source->primary = shader->desc;
        }
        const auto attachSource = [&](pipelineResult a_result)
        {
            if (const auto *handle = a_result.try_value())
            {
                m_state->pipelines[handle->index].source = std::move(source);
            }
            return a_result;
        };
        if (auto cached = find_cached(m_state->pipelineCache, key))
        {
            ++m_state->stats.pipelineHits;
            return attachSource(insert_record<PipelineStateHandle>(m_state->pipelines, std::move(cached), m_state->id));
        }
        ++m_state->stats.pipelineMisses;
        auto record = std::make_shared<PipelineRecord>();
        record->isCompute = true;
        record->root = std::move(root);
        D3D12_COMPUTE_PIPELINE_STATE_DESC native{};
        native.pRootSignature = record->root->native.Get();
        native.CS = shader->bytecode;
        // Cook 済み Bytecode と現在の Root を使い、適合する Driver Cache があれば生成入力に渡す
        const auto hr = m_state->diskCache.create_compute(*device(), key, native, record->native.GetAddressOf());
        if (FAILED(hr))
        {
            return pipelineResult::failure(pipeline_error("ID3D12Device.CreateComputePipelineState", hr));
        }
        auto nameResult = name_object(*record->native.Get(), name.try_value()->c_str());
        if (!nameResult.has_value())
        {
            return pipelineResult::failure(*nameResult.try_error());
        }
        return attachSource(publish_record<PipelineStateHandle>(m_state->pipelines, m_state->pipelineCache,
                    k_pipelineCacheCapacity, std::move(key), std::move(record), m_state->id));
    }
    catch (const std::bad_alloc &)
    {
        return pipelineResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.compute.allocation"});
    }
}

void DX12PipelineManager::enable_shader_cache(DX12RenderDevice &a_device, const Path &a_directory)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->compiler && a_device.device() == device())
    {
        m_state->compiler->cache().disk = std::make_shared<DX12PipelineDiskCache>(a_device, a_directory);
    }
}

bool DX12PipelineManager::shader_sources_changed()
{
    std::lock_guard lock(m_state->mutex);
    return m_state->compiler && m_state->compiler->sources_changed();
}

/// @brief 別の Registry で Shader と PSO を検証し、描画中の世代へ途中結果を公開しない
Result<std::size_t> DX12PipelineManager::reload_shaders(DX12RenderDevice &a_device, IFileSystem *a_files)
{
    using reloadResult = Result<std::size_t>;
    std::lock_guard lock(m_state->mutex);
    if (!m_state->compiler || a_device.device() != device())
    {
        return reloadResult::failure({ErrorCategory::InvalidState, "DX12PipelineManager.reload.source"});
    }
    try
    {
        auto staging = create(a_device, a_files);
        if (!staging.has_value())
        {
            return reloadResult::failure(*staging.try_error());
        }
        auto candidate = staging.take_value();
        auto &registry = *candidate->m_state;
        registry.pipelineCache = m_state->pipelineCache;
        // 途中で失敗しても新しい Include の修正を検出できるように監視先だけは残す
        struct ReloadWatch final
        {
            DX12ShaderCache &current;
            DX12ShaderCache &candidate;
            bool success = false;
            ~ReloadWatch()
            {
                current.merge_watch(candidate, success);
                current.fileHits += candidate.fileHits;
                current.compilations += candidate.compilations;
                current.memoryHits += candidate.memoryHits;
                current.compileNanoseconds += candidate.compileNanoseconds;
            }
        } watch{m_state->compiler->cache(), registry.compiler->cache()};
        watch.candidate.disk = watch.current.disk;
        // 同じ Shader を多数の Pass で参照しても、同一 Variant のコンパイルは一回で済ませる
        std::unordered_map<std::string, ShaderBlobHandle> compiled;
        const auto compile = [&](const ShaderCompileDesc &a_source) -> Result<ShaderBlobHandle>
        {
            auto key = cooked_shader_key(a_source);
            if (!key.has_value())
            {
                return Result<ShaderBlobHandle>::failure(*key.try_error());
            }
            const auto found = compiled.find(*key.try_value());
            if (found != compiled.end())
            {
                return Result<ShaderBlobHandle>::success(found->second);
            }
            auto shader = candidate->create_shader_blob(a_source);
            if (const auto *handle = shader.try_value())
            {
                compiled.emplace(key.take_value(), *handle);
            }
            return shader;
        };

        auto shaders = m_state->shaders;
        for (auto &slot : shaders)
        {
            if (!slot.value)
            {
                continue;
            }
            auto shader = compile(slot.value->desc);
            if (!shader.has_value())
            {
                return reloadResult::failure(*shader.try_error());
            }
            slot.value = registry.shaders[shader.try_value()->index].value;
        }

        // Root や Blob の Handle は生成後に解放される場合があるので、PSO が所有する Root と生成条件を使う
        std::vector<std::shared_ptr<PipelineRecord>> replacements(m_state->pipelines.size());
        std::size_t count = 0;
        for (std::size_t index = 0; index < m_state->pipelines.size(); ++index)
        {
            const auto &slot = m_state->pipelines[index];
            if (!slot.value)
            {
                continue;
            }
            const auto &source = *slot.source;
            auto root = insert_record<RootSignatureHandle>(registry.roots, slot.value->root, registry.id);
            if (!root.has_value())
            {
                return reloadResult::failure(*root.try_error());
            }
            auto primary = compile(source.primary);
            if (!primary.has_value())
            {
                return reloadResult::failure(*primary.try_error());
            }
            const auto build = [&]() -> Result<PipelineStateHandle>
            {
                if (slot.value->isCompute)
                {
                    auto desc = std::get<ComputePipelineStateDesc>(source.pipeline);
                    desc.rootSignature = *root.try_value();
                    desc.computeShader = *primary.try_value();
                    return candidate->create_compute_pipeline(std::move(desc));
                }
                auto desc = std::get<GraphicsPipelineStateDesc>(source.pipeline);
                desc.rootSignature = *root.try_value();
                (slot.value->usesMeshShader ? desc.meshShader : desc.vertexShader) = *primary.try_value();
                if (source.pixel)
                {
                    auto pixel = compile(*source.pixel);
                    if (!pixel.has_value())
                    {
                        return Result<PipelineStateHandle>::failure(*pixel.try_error());
                    }
                    desc.pixelShader = *pixel.try_value();
                }
                if (source.amplification)
                {
                    auto amplification = compile(*source.amplification);
                    if (!amplification.has_value())
                    {
                        return Result<PipelineStateHandle>::failure(*amplification.try_error());
                    }
                    desc.amplificationShader = *amplification.try_value();
                }
                return candidate->create_graphics_pipeline(std::move(desc));
            };
            auto pipeline = build();
            if (!pipeline.has_value())
            {
                return reloadResult::failure(*pipeline.try_error());
            }
            replacements[index] = registry.pipelines[pipeline.try_value()->index].value;
            ++count;
        }
        // 記録済み Command が保持する旧 Record はそのまま残し、公開済み Slot の世代番号は維持する
        watch.success = true;
        m_state->shaders.swap(shaders);
        m_state->pipelineCache.swap(registry.pipelineCache);
        for (std::size_t index = 0; index < replacements.size(); ++index)
        {
            m_state->pipelines[index].value.swap(replacements[index]);
        }
        return reloadResult::success(count);
    }
    catch (const std::bad_alloc &)
    {
        return reloadResult::failure({ErrorCategory::PlatformFailure, "DX12PipelineManager.reload.allocation"});
    }
}

/// @brief 依存 PSO の共有参照を維持したまま Root Handle を失効させる
Result<void> DX12PipelineManager::retire(RootSignatureHandle a_handle)
{
    std::lock_guard lock(m_state->mutex);
    return retire_record(m_state->roots, a_handle, m_state->id);
}
/// @brief 生成済み PSO を変更せず Shader Blob を回収する
Result<void> DX12PipelineManager::retire(ShaderBlobHandle a_handle)
{
    std::lock_guard lock(m_state->mutex);
    return retire_record(m_state->shaders, a_handle, m_state->id);
}
/// @brief 記録済み Command の参照を維持したまま PSO Handle を失効させる
Result<void> DX12PipelineManager::retire(PipelineStateHandle a_handle)
{
    std::lock_guard lock(m_state->mutex);
    return retire_record(m_state->pipelines, a_handle, m_state->id);
}

/// @brief PSO と Root の実体を Command の保持領域へ移してから Native Binding を記録する
Result<DX12GraphicsBindings> DX12PipelineManager::bind_graphics(DX12GpuCommandContext &a_command,
                                                               PipelineStateHandle a_handle,
                                                               ID3D12DescriptorHeap *a_resourceHeap,
                                                               const DX12SamplerBinding *a_sampler)
{
    using formatsResult = Result<DX12GraphicsBindings>;
    auto record = m_state->find_pipeline(a_handle);
    if (!record || record->isCompute || a_command.type() != QueueType::Graphics ||
        a_command.state() != CommandState::Recording || a_command.m_device.Get() != device() ||
        record->root->desc.isDirectResourceHeapIndexingEnabled != (a_resourceHeap != nullptr))
    {
        return formatsResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.bind_graphics"});
    }
    if (a_resourceHeap)
    {
        const auto descriptor = a_resourceHeap->GetDesc();
        Microsoft::WRL::ComPtr<ID3D12Device> heapDevice;
        if (descriptor.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
            (descriptor.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0 ||
            FAILED(a_resourceHeap->GetDevice(IID_PPV_ARGS(&heapDevice))) || heapDevice.Get() != device())
        {
            return formatsResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.bind_graphics.heap"});
        }
    }
    // 直接 Indexing の Root 設定後に Heap を交換しないよう、両方を先に検証する
    if (a_sampler)
    {
        const auto desc = a_sampler->heap.GetDesc();
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        if (!a_resourceHeap || desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
            (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0 || a_sampler->index >= desc.NumDescriptors ||
            FAILED(a_sampler->heap.GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device() ||
            a_sampler->rootParameter >= 64 ||
            !validate_root_parameter(a_handle, a_sampler->rootParameter, RootParameterType::SamplerTable).has_value())
        {
            return formatsResult::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.bind_graphics.sampler"});
        }
    }
    // Command の GPU 利用終了まで Pipeline Record を保持する
    auto retained = a_command.retain(record);
    if (!retained.has_value())
    {
        return formatsResult::failure(*retained.try_error());
    }
    // Graphics PSO と Root Signature を同じ CommandList に設定する
    auto *list = a_command.command_list();
    if (a_resourceHeap)
    {
        // Root が ResourceDescriptorHeap を参照する場合は、Root より先に Heap を設定する
        ID3D12DescriptorHeap *heaps[] = {a_resourceHeap, a_sampler ? &a_sampler->heap : nullptr};
        list->SetDescriptorHeaps(a_sampler ? 2 : 1, heaps);
    }
    list->SetGraphicsRootSignature(record->root->native.Get());
    if (a_sampler)
    {
        auto handle = a_sampler->heap.GetGPUDescriptorHandleForHeapStart();
        const auto stride = device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        handle.ptr += static_cast<UINT64>(a_sampler->index) * stride;
        list->SetGraphicsRootDescriptorTable(a_sampler->rootParameter, handle);
    }
    list->SetPipelineState(record->native.Get());
    if (!record->usesMeshShader)
    {
        list->IASetPrimitiveTopology(record->topology == PrimitiveTopology::Triangle ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
                                     : record->topology == PrimitiveTopology::Line   ? D3D_PRIMITIVE_TOPOLOGY_LINELIST
                                                                                     : D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    }
    return formatsResult::success({record->renderTargetFormats, record->inputSlots});
}

/// @brief Compute Root と PSO を Graphics または Compute List に記録する
Result<void> DX12PipelineManager::bind_compute(DX12GpuCommandContext &a_command, PipelineStateHandle a_handle)
{
    auto record = m_state->find_pipeline(a_handle);
    if (!record || !record->isCompute || a_command.type() == QueueType::Copy ||
        a_command.state() != CommandState::Recording || a_command.m_device.Get() != device())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.bind_compute"});
    }
    // Compute Pipeline も提出完了まで Command に所有を預ける
    auto retained = a_command.retain(record);
    if (!retained.has_value())
    {
        return retained;
    }
    a_command.command_list()->SetComputeRootSignature(record->root->native.Get());
    a_command.command_list()->SetPipelineState(record->native.Get());
    return Result<void>::success();
}

/// @brief 範囲外や SRV 以外の Root Table へ Texture を Bind させない
Result<void> DX12PipelineManager::validate_texture_binding(PipelineStateHandle a_handle,
                                                           std::uint32_t a_rootParameter) const
{
    auto record = m_state->find_pipeline(a_handle);
    if (!record || a_rootParameter >= record->root->desc.parameters.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.texture.parameter"});
    }
    const auto &parameter = record->root->desc.parameters[a_rootParameter];
    if (parameter.type != RootParameterType::SrvTable || parameter.count != 1 ||
        (record->isCompute && parameter.visibility != ShaderVisibility::All))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.texture.table"});
    }
    return Result<void>::success();
}
/// @brief 型と個数が一致した Root Parameter だけを Binding に使う
Result<ShaderVisibility> DX12PipelineManager::validate_root_parameter(PipelineStateHandle a_handle,
                                                                      std::uint32_t a_rootParameter,
                                                                      RootParameterType a_type,
                                                                      std::size_t a_count) const
{
    auto record = m_state->find_pipeline(a_handle);
    if (!record || a_rootParameter >= record->root->desc.parameters.size())
    {
        return Result<ShaderVisibility>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.root.index"});
    }
    const auto &parameter = record->root->desc.parameters[a_rootParameter];
    if (parameter.type != a_type || parameter.count != a_count)
    {
        return Result<ShaderVisibility>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.root.binding"});
    }
    return Result<ShaderVisibility>::success(parameter.visibility);
}

/// @brief 設定を確認できた Root Parameter だけを使って GPU 実行する
Result<void> DX12PipelineManager::validate_bindings(PipelineStateHandle a_handle,
                                                    std::uint64_t a_boundParameters,
                                                    std::optional<ShaderStage> a_executionStage) const
{
    auto record = m_state->find_pipeline(a_handle);
    if (!record)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12PipelineManager.bindings.handle"});
    }
    const auto stage = record->isCompute ? ShaderStage::Compute
        : record->usesMeshShader ? ShaderStage::Mesh : ShaderStage::Vertex;
    if (a_executionStage && stage != *a_executionStage)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12PipelineManager.bindings.stage"});
    }
    const auto count = record->root->desc.parameters.size();
    const auto required = count == 64 ? (std::numeric_limits<std::uint64_t>::max)()
                                      : (std::uint64_t{1} << count) - 1u;
    if (((a_boundParameters | record->unusedParameters) & required) != required)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12PipelineManager.bindings.unbound"});
    }
    return Result<void>::success();
}

/// @brief Native Command と Manager の生成 Device を照合する
ID3D12Device *DX12PipelineManager::device() const noexcept
{
    return m_state ? m_state->device.Get() : nullptr;
}

/// @brief 同時生成中でも一貫した状態を返す
PipelineCacheStats DX12PipelineManager::cache_stats() const
{
    std::lock_guard lock(m_state->mutex);
    auto snapshot = m_state->stats;
    if (m_state->compiler)
    {
        const auto &cache = m_state->compiler->cache();
        snapshot.shaderMemoryHits = cache.memoryHits;
        snapshot.shaderDiskHits = cache.fileHits;
        snapshot.shaderCompilations = cache.compilations;
        snapshot.shaderCompileNanoseconds = cache.compileNanoseconds;
    }
    const auto &disk = m_state->diskCache.statistics();
    snapshot.diskHits = disk.hits;
    snapshot.diskMisses = disk.misses;
    snapshot.diskRejected = disk.rejected;
    snapshot.diskLoadFailures = disk.loadFailures;
    snapshot.diskSaveFailures = disk.saveFailures;
    snapshot.creationNanoseconds = disk.creationNanoseconds;
    return snapshot;
}
} // namespace cue::dx12
