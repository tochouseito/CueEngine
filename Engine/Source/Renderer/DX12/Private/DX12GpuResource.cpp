#include <DX12/DX12GpuResource.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>

#include <Platform/Diagnostics.h>
#include <Profiler/TransferTrace.h>

namespace cue::dx12
{
namespace
{
/// @brief HRESULT を Native Code を持つ Error に変換する
Error resource_error(const char *a_operation, HRESULT a_result)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_result)};
}

} // namespace

/// @brief RHI の画素形式を Native 形式へ変換する
DXGI_FORMAT native_texture_format(GpuTextureFormat a_format) noexcept
{
    switch (a_format)
    {
    case GpuTextureFormat::Rgba8Unorm:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case GpuTextureFormat::Bgra8Unorm:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case GpuTextureFormat::Rgba16Float:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case GpuTextureFormat::R32Float:
        return DXGI_FORMAT_R32_FLOAT;
    case GpuTextureFormat::Rg32Uint:
        return DXGI_FORMAT_R32G32_UINT;
    case GpuTextureFormat::D32Float:
        return DXGI_FORMAT_D32_FLOAT;
    case GpuTextureFormat::R8Unorm:
        return DXGI_FORMAT_R8_UNORM;
    case GpuTextureFormat::R8Uint:
        return DXGI_FORMAT_R8_UINT;
    case GpuTextureFormat::R16Float:
        return DXGI_FORMAT_R16_FLOAT;
    case GpuTextureFormat::Rg16Float:
        return DXGI_FORMAT_R16G16_FLOAT;
    case GpuTextureFormat::Rg32Float:
        return DXGI_FORMAT_R32G32_FLOAT;
    case GpuTextureFormat::Rgba32Float:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case GpuTextureFormat::R11G11B10Float:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case GpuTextureFormat::Rgb10A2Unorm:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case GpuTextureFormat::Rgb9E5SharedExp:
        return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    case GpuTextureFormat::Bc6hUnsignedFloat:
        return DXGI_FORMAT_BC6H_UF16;
    case GpuTextureFormat::Bc6hSignedFloat:
        return DXGI_FORMAT_BC6H_SF16;
    case GpuTextureFormat::Bc7Unorm:
        return DXGI_FORMAT_BC7_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

/// @brief DSV の D32 と SRV の R32 を同じ Depth Resource から作れるようにする
DXGI_FORMAT native_resource_format(const GpuTexture2DDesc &a_desc) noexcept
{
    if (a_desc.format == GpuTextureFormat::D32Float && a_desc.isShaderReadable)
    {
        return DXGI_FORMAT_R32_TYPELESS;
    }
    return native_texture_format(a_desc.format);
}

namespace
{
/// @brief 任意の Debug 名を設定し、失敗を診断へ残す
void set_resource_name(ID3D12Resource &a_resource, std::wstring_view a_name, const wchar_t *a_fallback)
{
    const std::wstring name = a_name.empty() ? std::wstring(a_fallback) : std::wstring(a_name);
    const HRESULT result = a_resource.SetName(name.c_str());
    if (FAILED(result))
    {
        report_log_error("DX12GpuResource", resource_error("ID3D12Resource.SetName", result), LogLevel::Warning);
    }
}
} // namespace

/// @brief 同じ COM アドレスを再取得しても以前の検証結果を使わない。枯渇後は常に再検証する
std::uint64_t DX12GpuResource::allocate_generation() noexcept
{
    static std::atomic<std::uint64_t> nextGeneration{1};
    auto generation = nextGeneration.load(std::memory_order_relaxed);
    while (generation != (std::numeric_limits<std::uint64_t>::max)())
    {
        if (nextGeneration.compare_exchange_weak(generation, generation + 1, std::memory_order_relaxed))
        {
            return generation;
        }
    }
    return 0;
}

/// @brief create の内部でのみ未生成状態を構築する
DX12GpuResource::DX12GpuResource(CreateToken, ID3D12Device &a_device) noexcept : m_device(&a_device)
{
}

/// @brief 記録ごとに GetDevice を呼ばず、生成時と同じ Device か確認する
bool DX12GpuResource::belongs_to(const ID3D12Device *a_device) const noexcept
{
    return m_device == a_device;
}

/// @brief Buffer の容量と Heap 用途を検証して Native 定義を返す
Result<D3D12_RESOURCE_DESC> DX12GpuResource::buffer_desc(GpuBufferDesc a_desc)
{
    if (a_desc.byteSize == 0 || (a_desc.memory != GpuMemoryUsage::Default && a_desc.memory != GpuMemoryUsage::Upload &&
                                 a_desc.memory != GpuMemoryUsage::Readback) ||
        (a_desc.isUnorderedAccess && a_desc.memory != GpuMemoryUsage::Default))
    {
        return Result<D3D12_RESOURCE_DESC>::failure({ErrorCategory::InvalidArgument, "DX12GpuResource.buffer_desc"});
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = a_desc.byteSize;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = a_desc.isUnorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return Result<D3D12_RESOURCE_DESC>::success(desc);
}

namespace
{
/// @brief Native と同様に 3D の場合だけ配列数を奥行きとして扱う
Result<D3D12_RESOURCE_DESC> texture_desc(GpuResourceKind a_kind, const GpuTexture2DDesc &a_desc)
{
    const bool isVolume = a_kind == GpuResourceKind::Texture3D;
    const bool isLine = a_kind == GpuResourceKind::Texture1D;
    const std::uint32_t limit = isVolume ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION
                                        : isLine ? D3D12_REQ_TEXTURE1D_U_DIMENSION : D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    const std::uint32_t sliceLimit = isVolume ? limit : isLine ? D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION
                                                              : D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
    const auto extent = (std::max)({a_desc.width, a_desc.height, isVolume ? a_desc.arraySize : 1u});
    if (a_desc.width == 0 || a_desc.height == 0 || a_desc.width > limit || a_desc.height > limit ||
        a_desc.arraySize == 0 || a_desc.arraySize > sliceLimit || (isLine && a_desc.height != 1) ||
        a_desc.mipLevels == 0 || a_desc.mipLevels > std::bit_width(extent) ||
        (is_block_compressed(a_desc.format) && (isVolume || isLine || a_desc.width % 4 != 0 || a_desc.height % 4 != 0)) ||
        (is_sample_only_format(a_desc.format) && (a_desc.isRenderTarget || a_desc.isUnorderedAccess)) ||
        (a_desc.isDepthStencil != (a_desc.format == GpuTextureFormat::D32Float)) ||
        (a_desc.isDepthStencil &&
         (a_desc.isRenderTarget || a_desc.isUnorderedAccess || isVolume || isLine ||
          !std::isfinite(a_desc.clearDepth) || a_desc.clearDepth < 0 || a_desc.clearDepth > 1)) ||
        !is_valid_texture_format(a_desc.format))
    {
        return Result<D3D12_RESOURCE_DESC>::failure({ErrorCategory::InvalidArgument, "DX12GpuResource.texture_desc"});
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = isVolume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                              : isLine ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = a_desc.width;
    desc.Height = a_desc.height;
    desc.DepthOrArraySize = a_desc.arraySize;
    desc.MipLevels = a_desc.mipLevels;
    desc.Format = native_resource_format(a_desc);
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = a_desc.isDepthStencil   ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                 : a_desc.isRenderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                                         : D3D12_RESOURCE_FLAG_NONE;
    if (a_desc.isUnorderedAccess)
    {
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    return Result<D3D12_RESOURCE_DESC>::success(desc);
}
} // namespace

/// @brief 二次元の Placed Resource にも同じ制限と形式変換を用いる
Result<D3D12_RESOURCE_DESC> DX12GpuResource::texture2d_desc(GpuTexture2DDesc a_desc)
{
    return texture_desc(GpuResourceKind::Texture2D, a_desc);
}

/// @brief Buffer の Heap 用途に固定された State で Committed Resource を作る
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_buffer(ID3D12Device &a_device, GpuBufferDesc a_desc,
                                                                        std::wstring_view a_name)
{
    return create_committed_buffer(a_device, a_desc, a_name, false);
}

/// @brief DXR の構築結果は一般 Buffer から遷移できないため作成時に専用 State を指定する
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_acceleration_structure(
    ID3D12Device &a_device, std::uint64_t a_bytes, std::wstring_view a_name)
{
    return create_committed_buffer(a_device, {a_bytes, GpuMemoryUsage::Default, true}, a_name, true);
}

/// @brief Heap 用途と DXR 用途に応じて初期 State を決定する
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_committed_buffer(
    ID3D12Device &a_device, GpuBufferDesc a_desc, std::wstring_view a_name, bool a_forRayTracing)
{
    using ResourceResult = Result<std::unique_ptr<DX12GpuResource>>;
    // 容量と Heap 用途を検証して Native の Buffer 定義へ変換する
    auto descResult = buffer_desc(a_desc);
    if (!descResult.has_value())
    {
        return ResourceResult::failure(*descResult.try_error());
    }

    D3D12_HEAP_PROPERTIES heap{};
    D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON;
    switch (a_desc.memory)
    {
    case GpuMemoryUsage::Default:
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (a_forRayTracing)
        {
            initialState = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
        }
        break;
    case GpuMemoryUsage::Upload:
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
        break;
    case GpuMemoryUsage::Readback:
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        initialState = D3D12_RESOURCE_STATE_COPY_DEST;
        break;
    default:
        return ResourceResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResource.create_buffer"});
    }

    // Native Resource を先に所有先へ収め、途中失敗時にも回収する
    auto resource = std::make_unique<DX12GpuResource>(CreateToken{}, a_device);
    // 専用 Heap と GPU Resource をまとめて生成する
    const HRESULT result = a_device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, descResult.try_value(),
                                                            initialState, nullptr, IID_PPV_ARGS(&resource->m_resource));
    if (FAILED(result))
    {
        return ResourceResult::failure(resource_error("ID3D12Device.CreateCommittedResource.Buffer", result));
    }
    resource->m_kind = GpuResourceKind::Buffer;
    resource->m_memory = a_desc.memory;
    resource->m_bufferSize = a_desc.byteSize;
    set_resource_name(*resource->m_resource.Get(), a_name, L"CueEngine DX12 Buffer");
    return ResourceResult::success(std::move(resource));
}

/// @brief 一次元の配列長を Native の DepthOrArraySize に渡す
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_texture1d(ID3D12Device &a_device,
                                                                         GpuTexture1DDesc a_desc,
                                                                         std::wstring_view a_name)
{
    GpuTexture2DDesc desc{a_desc.width, 1, a_desc.mipLevels, a_desc.format, a_desc.isRenderTarget, true, a_desc.clearColor};
    desc.arraySize = a_desc.arraySize;
    desc.isUnorderedAccess = a_desc.isUnorderedAccess;
    return create_texture(a_device, GpuResourceKind::Texture1D, desc, a_name);
}

/// @brief 奥行きに沿って縮小する Mip を持つ Volume を生成する
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_texture3d(ID3D12Device &a_device,
                                                                         GpuTexture3DDesc a_desc,
                                                                         std::wstring_view a_name)
{
    GpuTexture2DDesc desc{a_desc.width, a_desc.height, a_desc.mipLevels, a_desc.format,
                          a_desc.isRenderTarget, true, a_desc.clearColor};
    desc.arraySize = a_desc.depth;
    desc.isUnorderedAccess = a_desc.isUnorderedAccess;
    return create_texture(a_device, GpuResourceKind::Texture3D, desc, a_name);
}

/// @brief 二次元と配列の Texture を生成する
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_texture2d(ID3D12Device &a_device,
                                                                           GpuTexture2DDesc a_desc,
                                                                           std::wstring_view a_name)
{
    return create_texture(a_device, GpuResourceKind::Texture2D, a_desc, a_name);
}

/// @brief Default Heap に Texture を作り転送前の COMMON State で公開する
Result<std::unique_ptr<DX12GpuResource>> DX12GpuResource::create_texture(
    ID3D12Device &a_device, GpuResourceKind a_kind, const GpuTexture2DDesc &a_desc, std::wstring_view a_name)
{
    using ResourceResult = Result<std::unique_ptr<DX12GpuResource>>;
    // Texture の寸法・Format・用途を Native 定義へ変換する
    auto descResult = texture_desc(a_kind, a_desc);
    if (!descResult.has_value())
    {
        return ResourceResult::failure(*descResult.try_error());
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto resource = std::make_unique<DX12GpuResource>(CreateToken{}, a_device);
    D3D12_CLEAR_VALUE clearValue{};
    clearValue.Format = a_desc.isDepthStencil ? DXGI_FORMAT_D32_FLOAT : descResult.try_value()->Format;
    // RenderTarget の最適化 Clear 値を生成時の定義へ揃える
    for (std::size_t index = 0; index < a_desc.clearColor.size(); ++index)
    {
        clearValue.Color[index] = a_desc.clearColor[index];
    }
    if (a_desc.isDepthStencil)
    {
        clearValue.DepthStencil = {a_desc.clearDepth, 0};
    }
    // 専用 Heap と GPU Resource をまとめて生成する
    const HRESULT result = a_device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, descResult.try_value(), D3D12_RESOURCE_STATE_COMMON,
        (a_desc.isRenderTarget || a_desc.isDepthStencil) ? &clearValue : nullptr, IID_PPV_ARGS(&resource->m_resource));
    if (FAILED(result))
    {
        return ResourceResult::failure(resource_error("ID3D12Device.CreateCommittedResource.Texture", result));
    }
    resource->m_kind = a_kind;
    resource->m_memory = GpuMemoryUsage::Default;
    set_resource_name(*resource->m_resource.Get(), a_name,
                      a_kind == GpuResourceKind::Texture1D ? L"CueEngine DX12 Texture1D"
                      : a_kind == GpuResourceKind::Texture3D ? L"CueEngine DX12 Texture3D"
                                                          : L"CueEngine DX12 Texture2D");
    return ResourceResult::success(std::move(resource));
}

/// @brief 作成時に固定した形状を返す
GpuResourceKind DX12GpuResource::kind() const noexcept
{
    return m_kind;
}

/// @brief 作成時に固定した Heap 用途を返す
GpuMemoryUsage DX12GpuResource::memory_usage() const noexcept
{
    return m_memory;
}

/// @brief Buffer の有効容量を返す
std::uint64_t DX12GpuResource::buffer_size() const noexcept
{
    return m_bufferSize;
}

/// @brief Native Resource を所有権を移さず返す
ID3D12Resource *DX12GpuResource::resource() const noexcept
{
    return m_resource.Get();
}

/// @brief Placed Heap から借りた領域を持つか返す
bool DX12GpuResource::is_placed() const noexcept
{
    return m_placementLifetime != nullptr;
}

/// @brief Placed Resource の Heap を非所有で返す
ID3D12Heap *DX12GpuResource::placement_heap() const noexcept
{
    return m_placementHeap;
}

/// @brief Placed Resource の配置 Offset を返す
std::uint64_t DX12GpuResource::placement_offset() const noexcept
{
    return m_placementOffset;
}

/// @brief 指定した Upload Buffer の範囲だけを Map して書き込む
Result<void> DX12GpuResource::write(std::uint64_t a_offset, std::span<const std::byte> a_data)
{
    // CPU 書込みは Upload Buffer の有効な範囲だけに許す
    if (m_kind != GpuResourceKind::Buffer || m_memory != GpuMemoryUsage::Upload || a_offset > m_bufferSize ||
        a_data.size() > m_bufferSize - a_offset)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResource.write"});
    }
    if (a_data.empty())
    {
        return Result<void>::success();
    }
    void *mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    const HRESULT result = m_resource->Map(0, &noRead, &mapped);
    if (FAILED(result))
    {
        return Result<void>::failure(resource_error("ID3D12Resource.Map.Upload", result));
    }
    std::memcpy(static_cast<std::byte *>(mapped) + a_offset, a_data.data(), a_data.size());
    const D3D12_RANGE written{static_cast<SIZE_T>(a_offset), static_cast<SIZE_T>(a_offset + a_data.size())};
    m_resource->Unmap(0, &written);
    trace_upload_write(a_data.size());
    return Result<void>::success();
}

/// @brief 指定した Readback Buffer の範囲だけを Map して読み出す
Result<void> DX12GpuResource::read(std::uint64_t a_offset, std::span<std::byte> a_data)
{
    // CPU 読取りは Readback Buffer の有効な範囲だけに許す
    if (m_kind != GpuResourceKind::Buffer || m_memory != GpuMemoryUsage::Readback || a_offset > m_bufferSize ||
        a_data.size() > m_bufferSize - a_offset)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResource.read"});
    }
    if (a_data.empty())
    {
        return Result<void>::success();
    }
    void *mapped = nullptr;
    const D3D12_RANGE readRange{static_cast<SIZE_T>(a_offset), static_cast<SIZE_T>(a_offset + a_data.size())};
    const HRESULT result = m_resource->Map(0, &readRange, &mapped);
    if (FAILED(result))
    {
        return Result<void>::failure(resource_error("ID3D12Resource.Map.Readback", result));
    }
    std::memcpy(a_data.data(), static_cast<const std::byte *>(mapped) + a_offset, a_data.size());
    const D3D12_RANGE noWrite{0, 0};
    m_resource->Unmap(0, &noWrite);
    return Result<void>::success();
}
} // namespace cue::dx12
