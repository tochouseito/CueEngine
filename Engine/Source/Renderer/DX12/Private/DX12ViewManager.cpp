#include <DX12/DX12ViewManager.h>

#include <algorithm>
#include <memory>
#include <new>
#include <utility>

#include <wrl/client.h>

#include <DX12/DX12RenderDevice.h>

namespace cue::dx12
{
/// @brief Native Device と Heap は Owner の管理下で借用する
DX12ViewManager::DX12ViewManager(CreateToken, DX12RenderDevice &a_device, DX12DescriptorAllocator &a_rtv,
                                 DX12DescriptorAllocator &a_srv, DX12DescriptorAllocator *a_dsv) noexcept
    : m_device(a_device), m_rtv(a_rtv), m_srv(a_srv), m_dsv(a_dsv)
{
}

/// @brief Heap の用途と所属 Device が揃った場合だけ Manager を公開する
Result<std::unique_ptr<DX12ViewManager>> DX12ViewManager::create(DX12RenderDevice &a_device,
                                                                 DX12DescriptorAllocator &a_rtv,
                                                                 DX12DescriptorAllocator &a_srv,
                                                                 DX12DescriptorAllocator *a_dsv)
{
    using ManagerResult = Result<std::unique_ptr<DX12ViewManager>>;
    Microsoft::WRL::ComPtr<ID3D12Device> rtvDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> srvDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> dsvDevice;
    if (!a_device.device() || !a_rtv.heap() || !a_srv.heap() || a_rtv.type() != D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
        a_srv.type() != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !a_srv.is_shader_visible() ||
        FAILED(a_rtv.heap()->GetDevice(IID_PPV_ARGS(&rtvDevice))) ||
        FAILED(a_srv.heap()->GetDevice(IID_PPV_ARGS(&srvDevice))) || rtvDevice.Get() != a_device.device() ||
        srvDevice.Get() != a_device.device() ||
        (a_dsv && (!a_dsv->heap() || a_dsv->type() != D3D12_DESCRIPTOR_HEAP_TYPE_DSV || a_dsv->is_shader_visible() ||
                   FAILED(a_dsv->heap()->GetDevice(IID_PPV_ARGS(&dsvDevice))) || dsvDevice.Get() != a_device.device())))
    {
        return ManagerResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.create"});
    }
    try
    {
        return ManagerResult::success(std::make_unique<DX12ViewManager>(CreateToken{}, a_device, a_rtv, a_srv, a_dsv));
    }
    catch (const std::bad_alloc &)
    {
        return ManagerResult::failure({ErrorCategory::PlatformFailure, "DX12ViewManager.create.allocation"});
    }
}

/// @brief 用途に対応する Heap だけを選ぶ
DX12DescriptorAllocator *DX12ViewManager::allocator(DX12ViewType a_type) const noexcept
{
    switch (a_type)
    {
    case DX12ViewType::RenderTarget:
        return &m_rtv;
    case DX12ViewType::ShaderResource:
    case DX12ViewType::UnorderedAccess:
        return &m_srv;
    case DX12ViewType::DepthStencil:
        return m_dsv;
    }
    return nullptr;
}

/// @brief Native API 呼出前に Resource と View の全前提を検証する
Result<DX12TextureViewDesc> DX12ViewManager::resolve_desc(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                          DX12TextureViewDesc a_desc) const
{
    using DescResult = Result<DX12TextureViewDesc>;
    // Resource 自体の Format と用途を View の要求へ照合する
    const auto native = a_resource.GetDesc();
    Microsoft::WRL::ComPtr<ID3D12Device> resourceDevice;
    const bool isVolume = native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (!allocator(a_type) || !device() ||
        (!isVolume && native.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         native.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
        native.SampleDesc.Count != 1 || native.MipLevels == 0 ||
        a_desc.firstMip >= native.MipLevels || FAILED(a_resource.GetDevice(IID_PPV_ARGS(&resourceDevice))) ||
        resourceDevice.Get() != device() ||
        (a_type == DX12ViewType::RenderTarget && (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) ||
        (a_type == DX12ViewType::ShaderResource && (native.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) ||
        (a_type == DX12ViewType::UnorderedAccess && (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) ||
        (a_type == DX12ViewType::DepthStencil && (native.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                                                (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0)))
    {
        return DescResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture.resource"});
    }
    auto viewFormat = native.Format;
    if (native.Format == DXGI_FORMAT_R32_TYPELESS &&
        (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0)
    {
        // 同じ Depth Resource を DSV と Shader 読み取り用の SRV で型付けする
        viewFormat = a_type == DX12ViewType::DepthStencil ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    }
    if (a_desc.format == DXGI_FORMAT_UNKNOWN)
    {
        a_desc.format = viewFormat;
    }
    if (a_desc.mipCount == 0)
    {
        a_desc.mipCount = a_type != DX12ViewType::ShaderResource ? 1 : native.MipLevels - a_desc.firstMip;
    }
    // Volume の SRV は奥行きを部分指定できない。RTV と UAV は Mip ごとの W 範囲を許可する
    const bool isVolumeSrv = isVolume && a_type == DX12ViewType::ShaderResource;
    const std::uint32_t slices =
        isVolume ? (std::max)(1u, static_cast<std::uint32_t>(native.DepthOrArraySize) >> a_desc.firstMip)
                 : native.DepthOrArraySize;
    if (a_desc.firstSlice >= slices || a_desc.sliceCount > slices - a_desc.firstSlice ||
        (isVolumeSrv && (a_desc.firstSlice != 0 || a_desc.sliceCount != 0)) ||
        a_desc.format != viewFormat || a_desc.mipCount > native.MipLevels - a_desc.firstMip ||
        (a_type != DX12ViewType::ShaderResource && a_desc.mipCount != 1))
    {
        return DescResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture.range"});
    }
    if (a_desc.sliceCount == 0)
    {
        a_desc.sliceCount = slices - a_desc.firstSlice;
    }
    // DSV は Depth 形式に限定する
    if (a_type == DX12ViewType::DepthStencil)
    {
        return a_desc.format == DXGI_FORMAT_D32_FLOAT
                   ? DescResult::success(a_desc)
                   : DescResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture.depth_format"});
    }
    // UAV は作成 API が失敗を返さないため、Typed Store の可否を先に判定する
    if (a_type == DX12ViewType::UnorderedAccess)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        support.Format = a_desc.format;
        if (FAILED(device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0 ||
            (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0)
        {
            return DescResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture.uav_format"});
        }
    }
    // Color Texture の型付き Format を受け付ける
    switch (a_desc.format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_UNORM:
        return DescResult::success(a_desc);
    default:
        return DescResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture.format"});
    }
}

/// @brief Resource の Binding が決まるまで Native Descriptor を書き込まない
Result<DX12ViewHandle> DX12ViewManager::reserve(DX12ViewType a_type)
{
    // View の種類に対応する Descriptor Allocator を選ぶ
    auto *target = allocator(a_type);
    if (!target)
    {
        return Result<DX12ViewHandle>::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.reserve.type"});
    }
    auto result = target->allocate();
    if (!result.has_value())
    {
        return Result<DX12ViewHandle>::failure(*result.try_error());
    }
    return Result<DX12ViewHandle>::success({result.take_value(), a_type});
}

/// @brief RenderTarget 用 Slot を生成する
Result<DX12ViewHandle> DX12ViewManager::create_rtv(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc)
{
    return create_view(a_resource, DX12ViewType::RenderTarget, a_desc);
}

/// @brief ShaderRead 用 Slot を生成する
Result<DX12ViewHandle> DX12ViewManager::create_srv(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc)
{
    return create_view(a_resource, DX12ViewType::ShaderResource, a_desc);
}

/// @brief Shader 書き込み用 Slot を生成する
Result<DX12ViewHandle> DX12ViewManager::create_uav(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc)
{
    return create_view(a_resource, DX12ViewType::UnorderedAccess, a_desc);
}

/// @brief DepthStencil 用 Slot を生成する
Result<DX12ViewHandle> DX12ViewManager::create_dsv(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc)
{
    return create_view(a_resource, DX12ViewType::DepthStencil, a_desc);
}

/// @brief 検証と Slot 確保が完了した場合だけ View を公開する
Result<DX12ViewHandle> DX12ViewManager::create_view(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                    DX12TextureViewDesc a_desc)
{
    auto validation = validate_texture(a_resource, a_type, a_desc);
    if (!validation.has_value())
    {
        return Result<DX12ViewHandle>::failure(*validation.try_error());
    }
    // 形状の検証後にだけ Descriptor Slot を確保する
    auto result = reserve(a_type);
    if (!result.has_value())
    {
        return result;
    }
    const auto handle = result.take_value();
    // 予約した Slot に Native View の内容を書き込む
    auto write = write_texture(handle, a_resource, a_desc);
    if (!write.has_value())
    {
        // View 書込み失敗時は確保した Slot を返却する
        auto rollback = release(handle);
        return Result<DX12ViewHandle>::failure(rollback.has_value() ? *write.try_error() : *rollback.try_error());
    }
    return Result<DX12ViewHandle>::success(handle);
}

/// @brief Descriptor を書き込まず生成前の一括検証にも使う
Result<void> DX12ViewManager::validate_texture2d(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                 DX12TextureViewDesc a_desc) const
{
    const auto desc = a_resource.GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture2d.dimension"});
    }
    return validate_texture(a_resource, a_type, a_desc);
}

/// @brief Descriptor の書き込み前に対象次元に応じた範囲を検証する
Result<void> DX12ViewManager::validate_texture(ID3D12Resource &a_resource, DX12ViewType a_type,
                                               DX12TextureViewDesc a_desc) const
{
    auto result = resolve_desc(a_resource, a_type, a_desc);
    return result.has_value() ? Result<void>::success() : Result<void>::failure(*result.try_error());
}

/// @brief 世代と Resource を検証してから対象 Slot だけを書き換える
Result<void> DX12ViewManager::write_texture2d(DX12ViewHandle a_handle, ID3D12Resource &a_resource,
                                              DX12TextureViewDesc a_desc)
{
    const auto desc = a_resource.GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.texture2d.dimension"});
    }
    return write_texture(a_handle, a_resource, a_desc);
}

/// @brief 配列の一部を参照するときも Shader から見た次元は配列のままとする
Result<void> DX12ViewManager::write_texture(DX12ViewHandle a_handle, ID3D12Resource &a_resource,
                                            DX12TextureViewDesc a_desc)
{
    auto result = resolve_desc(a_resource, a_handle.type, a_desc);
    if (!result.has_value())
    {
        return Result<void>::failure(*result.try_error());
    }
    // 世代が有効な Slot の CPU Handle を取得する
    auto cpu = cpu_handle(a_handle);
    if (!cpu.has_value())
    {
        return Result<void>::failure(*cpu.try_error());
    }
    // Resource 本体の形状で次元を決める。切り出した Slice 数で次元を縮小しない
    const auto desc = result.take_value();
    const auto shape = a_resource.GetDesc();
    const bool isLine = shape.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    const bool isVolume = shape.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const bool isArray = !isVolume && shape.DepthOrArraySize > 1;
    if (a_handle.type == DX12ViewType::RenderTarget)
    {
        D3D12_RENDER_TARGET_VIEW_DESC native{};
        native.Format = desc.format;
        if (isVolume)
        {
            native.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
            native.Texture3D = {desc.firstMip, desc.firstSlice, desc.sliceCount};
        }
        else if (isLine && isArray)
        {
            native.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
            native.Texture1DArray = {desc.firstMip, desc.firstSlice, desc.sliceCount};
        }
        else if (isLine)
        {
            native.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
            native.Texture1D.MipSlice = desc.firstMip;
        }
        else if (isArray)
        {
            native.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            native.Texture2DArray = {desc.firstMip, desc.firstSlice, desc.sliceCount, 0};
        }
        else
        {
            native.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            native.Texture2D.MipSlice = desc.firstMip;
        }
        device()->CreateRenderTargetView(&a_resource, &native, *cpu.try_value());
    }
    else if (a_handle.type == DX12ViewType::DepthStencil)
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC native{};
        native.Format = desc.format;
        if (isArray)
        {
            native.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            native.Texture2DArray = {desc.firstMip, desc.firstSlice, desc.sliceCount};
        }
        else
        {
            native.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            native.Texture2D.MipSlice = desc.firstMip;
        }
        device()->CreateDepthStencilView(&a_resource, &native, *cpu.try_value());
    }
    else if (a_handle.type == DX12ViewType::UnorderedAccess)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC native{};
        native.Format = desc.format;
        if (isVolume)
        {
            native.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            native.Texture3D = {desc.firstMip, desc.firstSlice, desc.sliceCount};
        }
        else if (isLine && isArray)
        {
            native.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            native.Texture1DArray = {desc.firstMip, desc.firstSlice, desc.sliceCount};
        }
        else if (isLine)
        {
            native.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            native.Texture1D.MipSlice = desc.firstMip;
        }
        else if (isArray)
        {
            native.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            native.Texture2DArray = {desc.firstMip, desc.firstSlice, desc.sliceCount, 0};
        }
        else
        {
            native.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            native.Texture2D.MipSlice = desc.firstMip;
        }
        device()->CreateUnorderedAccessView(&a_resource, nullptr, &native, *cpu.try_value());
    }
    else
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC native{};
        native.Format = desc.format;
        native.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (isVolume)
        {
            native.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            native.Texture3D = {desc.firstMip, desc.mipCount, 0.0f};
        }
        else if (isLine && isArray)
        {
            native.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            native.Texture1DArray = {desc.firstMip, desc.mipCount, desc.firstSlice, desc.sliceCount, 0.0f};
        }
        else if (isLine)
        {
            native.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            native.Texture1D = {desc.firstMip, desc.mipCount, 0.0f};
        }
        else if (isArray)
        {
            native.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            native.Texture2DArray = {desc.firstMip, desc.mipCount, desc.firstSlice, desc.sliceCount, 0, 0.0f};
        }
        else
        {
            native.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            native.Texture2D = {desc.firstMip, desc.mipCount, 0, 0.0f};
        }
        device()->CreateShaderResourceView(&a_resource, &native, *cpu.try_value());
    }
    return Result<void>::success();
}

/// @brief GPU 完了の確認は呼出側が行い、Slot の所属と世代を検証して返す
Result<void> DX12ViewManager::release(DX12ViewHandle a_handle)
{
    auto *target = allocator(a_handle.type);
    return target ? target->release(a_handle.descriptor)
                  : Result<void>::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.release.type"});
}

/// @brief View の用途に対応する CPU Handle を検証して返す
Result<D3D12_CPU_DESCRIPTOR_HANDLE> DX12ViewManager::cpu_handle(DX12ViewHandle a_handle) const
{
    auto *target = allocator(a_handle.type);
    return target ? target->cpu_handle(a_handle.descriptor)
                  : Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
                        {ErrorCategory::InvalidArgument, "DX12ViewManager.cpu.type"});
}

/// @brief RTV には GPU Handle を公開しない
Result<D3D12_GPU_DESCRIPTOR_HANDLE> DX12ViewManager::gpu_handle(DX12ViewHandle a_handle) const
{
    return a_handle.type == DX12ViewType::ShaderResource || a_handle.type == DX12ViewType::UnorderedAccess
               ? m_srv.gpu_handle(a_handle.descriptor)
               : Result<D3D12_GPU_DESCRIPTOR_HANDLE>::failure(
                     {ErrorCategory::InvalidArgument, "DX12ViewManager.gpu.type"});
}

/// @brief Slot の生成と同じ Shader 可視 Heap を貸す
ID3D12DescriptorHeap *DX12ViewManager::srv_heap() const noexcept
{
    return m_srv.heap();
}

/// @brief Manager の生成基盤を Context の検証に使う
ID3D12Device *DX12ViewManager::device() const noexcept
{
    return m_device.device();
}
} // namespace cue::dx12
