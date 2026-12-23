#include <DX12/DX12ViewManager.h>

#include <algorithm>
#include <memory>
#include <new>
#include <utility>

#include <wrl/client.h>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12RenderDevice.h>

namespace cue::dx12
{
/// @brief Backend 停止後も未返却の Lease が利用する Native Device を保持する
DX12ViewManager::DX12ViewManager(CreateToken, DX12RenderDevice &a_device, DX12DescriptorAllocator &a_rtv,
                                 DX12DescriptorAllocator &a_srv, DX12DescriptorAllocator *a_dsv) noexcept
    : m_device(a_device.device()), m_rtv(a_rtv), m_srv(a_srv), m_dsv(a_dsv)
{
}

/// @brief Heap の用途と所属 Device が揃った場合だけ Manager を公開する
Result<std::unique_ptr<DX12ViewManager>> DX12ViewManager::create(DX12RenderDevice &a_device,
                                                                 DX12DescriptorAllocator &a_rtv,
                                                                 DX12DescriptorAllocator &a_srv,
                                                                 DX12DescriptorAllocator *a_dsv,
                                                                 DX12DescriptorAllocator *a_cpuViews)
{
    using ManagerResult = Result<std::unique_ptr<DX12ViewManager>>;
    Microsoft::WRL::ComPtr<ID3D12Device> rtvDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> srvDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> dsvDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> cpuDevice;
    if (!a_device.device() || !a_rtv.heap() || !a_srv.heap() || a_rtv.type() != D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
        a_srv.type() != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !a_srv.is_shader_visible() ||
        FAILED(a_rtv.heap()->GetDevice(IID_PPV_ARGS(&rtvDevice))) ||
        FAILED(a_srv.heap()->GetDevice(IID_PPV_ARGS(&srvDevice))) || rtvDevice.Get() != a_device.device() ||
        srvDevice.Get() != a_device.device() ||
        (a_cpuViews && (!a_cpuViews->heap() || a_cpuViews->type() != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                        a_cpuViews->is_shader_visible() ||
                        FAILED(a_cpuViews->heap()->GetDevice(IID_PPV_ARGS(&cpuDevice))) ||
                        cpuDevice.Get() != a_device.device())) ||
        (a_dsv && (!a_dsv->heap() || a_dsv->type() != D3D12_DESCRIPTOR_HEAP_TYPE_DSV || a_dsv->is_shader_visible() ||
                   FAILED(a_dsv->heap()->GetDevice(IID_PPV_ARGS(&dsvDevice))) || dsvDevice.Get() != a_device.device())))
    {
        return ManagerResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.create"});
    }
    try
    {
        auto manager = std::make_unique<DX12ViewManager>(CreateToken{}, a_device, a_rtv, a_srv, a_dsv);
        const auto capacity = a_srv.heap()->GetDesc().NumDescriptors;
        manager->m_shaderSlots.resize(capacity);
        if (!a_cpuViews)
        {
            auto cpu = DX12DescriptorAllocator::create(*a_device.device(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                                       capacity);
            if (!cpu.has_value())
            {
                return ManagerResult::failure(*cpu.try_error());
            }
            manager->m_ownedCpuViews = cpu.take_value();
            a_cpuViews = manager->m_ownedCpuViews.get();
        }
        manager->m_cpuViews = a_cpuViews;
        return ManagerResult::success(std::move(manager));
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
    case DX12ViewType::ConstantBuffer:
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
    if (!allocator(a_type) || a_type == DX12ViewType::ConstantBuffer || !device() ||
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
    const DX12ViewHandle handle{result.take_value(), a_type};
    if (target == &m_srv)
    {
        // 両方の確保が成功してから公開する。CPU 側の枯渇時に可視 Slot を消費しない
        DX12DescriptorHandle cpuUav{};
        if (a_type == DX12ViewType::UnorderedAccess)
        {
            auto cpu = m_cpuViews->allocate();
            if (!cpu.has_value())
            {
                auto rollback = m_srv.release(handle.descriptor);
                return Result<DX12ViewHandle>::failure(rollback.has_value() ? *cpu.try_error() : *rollback.try_error());
            }
            cpuUav = cpu.take_value();
        }
        std::lock_guard lock(m_shaderMutex);
        m_shaderSlots[handle.descriptor.index] = {handle, cpuUav};
    }
    return Result<DX12ViewHandle>::success(handle);
}

/// @brief 同一の View を Clear と Shader の両方で使う。可視 Heap からの読み戻しは行わない
Result<void> DX12ViewManager::write_uav(DX12ViewHandle a_handle, ID3D12Resource &a_resource,
                                        const D3D12_UNORDERED_ACCESS_VIEW_DESC &a_desc,
                                        D3D12_CPU_DESCRIPTOR_HANDLE a_cpu)
{
    auto visible = m_srv.cpu_handle(a_handle.descriptor);
    if (!visible.has_value())
    {
        return Result<void>::failure(*visible.try_error());
    }
    // 同じ Slot の更新と返却は呼出側で直列化されている
    device()->CreateUnorderedAccessView(&a_resource, nullptr, &a_desc, a_cpu);
    device()->CopyDescriptorsSimple(1, *visible.try_value(), a_cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    std::lock_guard lock(m_shaderMutex);
    m_shaderSlots[a_handle.descriptor.index].uavFormat = a_desc.Format;
    return Result<void>::success();
}

/// @brief Byte 範囲から Shader が参照する要素範囲を求め、検証完了後に View を確保する
Result<DX12ViewHandle> DX12ViewManager::create_buffer_view(DX12GpuResource &a_resource, GpuBufferViewDesc a_desc)
{
    using viewResult = Result<DX12ViewHandle>;
    const bool isCbv = a_desc.type == GpuViewType::ConstantBuffer;
    const bool isSrv = a_desc.type == GpuViewType::ShaderResource;
    const bool isUav = a_desc.type == GpuViewType::UnorderedAccess;
    auto *buffer = a_resource.resource();
    if ((!isCbv && !isSrv && !isUav) || !buffer || a_resource.kind() != GpuResourceKind::Buffer ||
        a_resource.memory_usage() == GpuMemoryUsage::Readback)
    {
        return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.resource"});
    }
    // 加算が桁あふれする範囲を許さず、末尾の暗黙の Padding も参照しない
    const auto native = buffer->GetDesc();
    if (a_desc.byteSize == 0 || a_desc.byteOffset > native.Width ||
        a_desc.byteSize > native.Width - a_desc.byteOffset ||
        (isSrv && (native.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) ||
        (isUav && (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0))
    {
        return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.range_or_access"});
    }

    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    if (isCbv)
    {
        constexpr auto k_alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        constexpr auto k_maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 4 * sizeof(float);
        if (a_desc.format != GpuBufferViewFormat::Constant || a_desc.structureStride != 0 ||
            a_desc.byteOffset % k_alignment != 0 || a_desc.byteSize % k_alignment != 0 || a_desc.byteSize > k_maxBytes)
        {
            return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.cbv"});
        }
        cbv.BufferLocation = buffer->GetGPUVirtualAddress() + a_desc.byteOffset;
        cbv.SizeInBytes = static_cast<UINT>(a_desc.byteSize);
    }
    else
    {
        // Raw は 32 bit 単位、Structured は明示した Stride、型付きは Format の要素単位で指定する
        const bool isRaw = a_desc.format == GpuBufferViewFormat::Raw;
        const bool isStructured = a_desc.format == GpuBufferViewFormat::Structured;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        switch (a_desc.format)
        {
        case GpuBufferViewFormat::Raw:
            format = DXGI_FORMAT_R32_TYPELESS;
            break;
        case GpuBufferViewFormat::Structured:
            break;
        case GpuBufferViewFormat::R32Uint:
            format = DXGI_FORMAT_R32_UINT;
            break;
        case GpuBufferViewFormat::R32Sint:
            format = DXGI_FORMAT_R32_SINT;
            break;
        case GpuBufferViewFormat::R32Float:
            format = DXGI_FORMAT_R32_FLOAT;
            break;
        default:
            return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.format"});
        }
        if (isStructured != (a_desc.structureStride != 0) || a_desc.structureStride % 4 != 0 ||
            a_desc.structureStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
            (isRaw && a_desc.byteOffset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT != 0))
        {
            return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.stride"});
        }
        const auto stride = isStructured ? a_desc.structureStride : sizeof(std::uint32_t);
        const auto first = a_desc.byteOffset / stride;
        const auto count = a_desc.byteSize / stride;
        if (a_desc.byteOffset % stride != 0 || a_desc.byteSize % stride != 0 ||
            count > (1ull << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP))
        {
            return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.elements"});
        }
        if (!isRaw && !isStructured)
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
            if (FAILED(device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
                (support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0 ||
                (isSrv && (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) == 0) ||
                (isUav && ((support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0 ||
                           (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0)))
            {
                return viewResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.buffer.typed_format"});
            }
        }
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer = {first, static_cast<UINT>(count), a_desc.structureStride,
                      isRaw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE};
        uav.Format = format;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer = {first, static_cast<UINT>(count), a_desc.structureStride, 0,
                      isRaw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE};
    }

    auto slot = reserve(a_desc.type);
    if (!slot.has_value())
    {
        return slot;
    }
    auto cpu = cpu_handle(*slot.try_value());
    if (!cpu.has_value())
    {
        auto rollback = release(*slot.try_value());
        return viewResult::failure(rollback.has_value() ? *cpu.try_error() : *rollback.try_error());
    }
    if (isCbv)
    {
        device()->CreateConstantBufferView(&cbv, *cpu.try_value());
    }
    else if (isSrv)
    {
        device()->CreateShaderResourceView(buffer, &srv, *cpu.try_value());
    }
    else
    {
        auto written = write_uav(*slot.try_value(), *buffer, uav, *cpu.try_value());
        if (!written.has_value())
        {
            auto rollback = release(*slot.try_value());
            return viewResult::failure(rollback.has_value() ? *written.try_error() : *rollback.try_error());
        }
    }
    return slot;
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
        return write_uav(a_handle, a_resource, native, *cpu.try_value());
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

/// @brief Slot が現在の Manager から発行された同一用途の Handle か照合する
bool DX12ViewManager::matches_locked(DX12ViewHandle a_handle) const noexcept
{
    const auto &descriptor = a_handle.descriptor;
    if (!descriptor.is_valid() || descriptor.index >= m_shaderSlots.size())
    {
        return false;
    }
    const auto &current = m_shaderSlots[descriptor.index].view;
    return current.type == a_handle.type && current.descriptor.allocatorId == descriptor.allocatorId &&
           current.descriptor.generation == descriptor.generation;
}

/// @brief 同一の Shader Slot から記録用の Handle と UAV の型をまとめて取得する
Result<DX12ViewBinding> DX12ViewManager::borrow_binding(DX12ViewHandle a_handle) const
{
    using bindingResult = Result<DX12ViewBinding>;
    if (allocator(a_handle.type) != &m_srv)
    {
        auto cpu = cpu_handle(a_handle);
        return cpu.has_value() ? bindingResult::success({cpu.take_value()}) : bindingResult::failure(*cpu.try_error());
    }
    std::lock_guard lock(m_shaderMutex);
    if (!matches_locked(a_handle))
    {
        return bindingResult::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.borrow_binding.handle"});
    }
    const auto &slot = m_shaderSlots[a_handle.descriptor.index];
    auto cpu = slot.cpuUav.is_valid() ? m_cpuViews->cpu_handle(slot.cpuUav) : m_srv.cpu_handle(a_handle.descriptor);
    auto gpu = m_srv.gpu_handle(a_handle.descriptor);
    if (!cpu.has_value() || !gpu.has_value())
    {
        return bindingResult::failure(cpu.has_value() ? *gpu.try_error() : *cpu.try_error());
    }
    return bindingResult::success({cpu.take_value(), gpu.take_value(), srv_heap(), slot.uavFormat});
}

/// @brief GPU が使い終えた可視 Slot と対になる非可視 Slot をまとめて返す
Result<void> DX12ViewManager::release(DX12ViewHandle a_handle)
{
    auto *target = allocator(a_handle.type);
    if (target != &m_srv)
    {
        return target ? target->release(a_handle.descriptor)
                      : Result<void>::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.release.type"});
    }
    std::lock_guard lock(m_shaderMutex);
    if (!matches_locked(a_handle))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12ViewManager.release.handle"});
    }
    auto &slot = m_shaderSlots[a_handle.descriptor.index];
    if (slot.cpuUav.is_valid())
    {
        auto released = m_cpuViews->release(slot.cpuUav);
        if (!released.has_value())
        {
            return released;
        }
    }
    auto released = m_srv.release(a_handle.descriptor);
    if (released.has_value())
    {
        slot = {};
    }
    return released;
}

/// @brief UAV だけは Clear 用の非可視 Descriptor を返す
Result<D3D12_CPU_DESCRIPTOR_HANDLE> DX12ViewManager::cpu_handle(DX12ViewHandle a_handle) const
{
    auto *target = allocator(a_handle.type);
    if (target == &m_srv)
    {
        std::lock_guard lock(m_shaderMutex);
        if (!matches_locked(a_handle))
        {
            return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
                {ErrorCategory::InvalidArgument, "DX12ViewManager.cpu.handle"});
        }
        if (a_handle.type == DX12ViewType::UnorderedAccess)
        {
            return m_cpuViews->cpu_handle(m_shaderSlots[a_handle.descriptor.index].cpuUav);
        }
        return m_srv.cpu_handle(a_handle.descriptor);
    }
    return target ? target->cpu_handle(a_handle.descriptor)
                  : Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
                        {ErrorCategory::InvalidArgument, "DX12ViewManager.cpu.type"});
}

/// @brief 場所と世代が一致する Shader 用 View だけに GPU Handle を返す
Result<D3D12_GPU_DESCRIPTOR_HANDLE> DX12ViewManager::gpu_handle(DX12ViewHandle a_handle) const
{
    std::lock_guard lock(m_shaderMutex);
    return matches_locked(a_handle)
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
    return m_device.Get();
}
} // namespace cue::dx12
