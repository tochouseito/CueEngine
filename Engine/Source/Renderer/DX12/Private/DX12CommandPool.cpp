#include <DX12/DX12CommandPool.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <Windows.h>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12GpuResourcePool.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>
#include <Profiler/TimingTrace.h>

namespace cue::dx12
{
namespace
{
constexpr std::size_t k_typeCount = 3;
constexpr std::size_t k_maxContextsPerType = 32;

/// @brief Queue 種類を固定配列の位置へ変換する
std::optional<std::size_t> type_index(QueueType a_type)
{
    switch (a_type)
    {
    case QueueType::Graphics:
        return 0;
    case QueueType::Compute:
        return 1;
    case QueueType::Copy:
        return 2;
    }
    return std::nullopt;
}

/// @brief RHI の種類を D3D12 Command List の種類へ対応させる
D3D12_COMMAND_LIST_TYPE command_list_type(QueueType a_type)
{
    switch (a_type)
    {
    case QueueType::Graphics:
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    case QueueType::Compute:
        return D3D12_COMMAND_LIST_TYPE_COMPUTE;
    case QueueType::Copy:
        return D3D12_COMMAND_LIST_TYPE_COPY;
    }
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

/// @brief Native の失敗値と操作名を共通 Error に保持する
Error command_error(const char* a_operation, HRESULT a_result)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_result)};
}

/// @brief Device Lost の Sentinel を完了値として扱わない
bool is_fence_complete(ID3D12Fence* a_fence, std::uint64_t a_value) noexcept
{
    if (!a_fence || a_value == 0)
    {
        return false;
    }
    const std::uint64_t completed = a_fence->GetCompletedValue();
    return completed != (std::numeric_limits<std::uint64_t>::max)() && completed >= a_value;
}

/// @brief Fence を非待機で確認し、Device Lost を Native 診断値付きの Error として返す
Result<bool> fence_status(ID3D12Fence& a_fence, ID3D12Device& a_device, std::uint64_t a_value)
{
    const auto completed = a_fence.GetCompletedValue();
    if (completed == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<bool>::failure(command_error("DX12CommandCompletion.status.device",
                                                   a_device.GetDeviceRemovedReason()));
    }
    return Result<bool>::success(a_value != 0 && completed >= a_value);
}

/// @brief Queue の Lease に依存せず、保持した Fence の完了を待つ
Result<void> wait_for_fence(ID3D12Fence* a_fence, ID3D12Device* a_device, std::uint64_t a_value)
{
    if (!a_fence || !a_device || a_value == 0)
    {
        return Result<void>::failure({ErrorCategory::Fatal, "DX12CommandCompletion.wait.fence"});
    }
    auto status = fence_status(*a_fence, *a_device, a_value);
    if (!status.has_value())
    {
        return Result<void>::failure(std::move(*status.try_error()));
    }
    if (*status.try_value())
    {
        return Result<void>::success();
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "CreateEventW",
                                      static_cast<std::int64_t>(GetLastError())});
    }
    // Fence が指定値に達したときの通知先 Event を登録する
    const HRESULT result = a_fence->SetEventOnCompletion(a_value, event);
    if (FAILED(result))
    {
        CloseHandle(event);
        return Result<void>::failure(command_error("ID3D12Fence.SetEventOnCompletion", result));
    }
    // 診断の間隔を過ぎても GPU に提出済みの資源を返却しない。Device Lost だけは別の失敗として返す
    constexpr DWORD k_progressIntervalMs = 5000;
    DWORD waitResult = WAIT_TIMEOUT;
    bool reported = false;
    while (waitResult == WAIT_TIMEOUT)
    {
        waitResult = WaitForSingleObject(event, k_progressIntervalMs);
        if (waitResult != WAIT_TIMEOUT)
        {
            break;
        }
        status = fence_status(*a_fence, *a_device, a_value);
        if (!status.has_value())
        {
            CloseHandle(event);
            return Result<void>::failure(std::move(*status.try_error()));
        }
        if (*status.try_value())
        {
            waitResult = WAIT_OBJECT_0;
            break;
        }
        if (!reported)
        {
            char message[240]{};
            std::snprintf(message, sizeof(message), "GPU の完了を待っています。Fence=%p 目標=%llu 現在=%llu",
                          static_cast<void *>(a_fence), static_cast<unsigned long long>(a_value),
                          static_cast<unsigned long long>(a_fence->GetCompletedValue()));
            report_log("DX12CommandCompletion", message, LogLevel::Warning);
            reported = true;
        }
    }
    const DWORD waitError = waitResult == WAIT_OBJECT_0 ? ERROR_SUCCESS : GetLastError();
    CloseHandle(event);
    if (waitResult != WAIT_OBJECT_0)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "WaitForSingleObject",
                                      static_cast<std::int64_t>(waitError)});
    }
    status = fence_status(*a_fence, *a_device, a_value);
    if (!status.has_value())
    {
        return Result<void>::failure(std::move(*status.try_error()));
    }
    if (!*status.try_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12CommandCompletion.wait.incomplete"});
    }
    return Result<void>::success();
}
} // namespace

/// @brief 提出元 Queue の Fence を値とともに保持し、Queue の寿命から独立させる
class DX12CommandCompletion final : public ICommandCompletion
{
public:
    /// @brief GPU 提出前に完了 Token の所有資源を確保する
    DX12CommandCompletion(Microsoft::WRL::ComPtr<ID3D12Device> a_device,
                          Microsoft::WRL::ComPtr<ID3D12Fence> a_fence, QueueType a_type) noexcept
        : m_device(std::move(a_device)), m_fence(std::move(a_fence)), m_type(a_type)
    {
    }

    /// @brief 成功した提出に対応する Fence 値を記録する
    void set_value(std::uint64_t a_value) noexcept
    {
        m_value = a_value;
    }

    /// @brief 提出に使用した Queue の種類を返す
    [[nodiscard]] QueueType type() const noexcept override
    {
        return m_type;
    }

    /// @brief Token が共有所有する Fence の Timeline を識別する
    [[nodiscard]] std::uint64_t queue_identity() const noexcept override
    {
        return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(m_fence.Get()));
    }

    /// @brief Command 提出と同時に発行した完了点を追加 Signal なしで参照する
    [[nodiscard]] std::uint64_t fence_value() const noexcept override
    {
        return m_value;
    }

    /// @brief Token が保持する Fence の完了状況を非待機で返す
    [[nodiscard]] Result<bool> completion_status() const override
    {
        return fence_status(*m_fence.Get(), *m_device.Get(), m_value);
    }

    /// @brief この Token が保持する Fence の完了を待つ
    [[nodiscard]] Result<void> wait() override
    {
        return wait_for_fence(m_fence.Get(), m_device.Get(), m_value);
    }

private:
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
    std::uint64_t m_value = 0;
    QueueType m_type;
};

/// @brief create の内部でだけ未完成の Context を構築する
DX12GpuCommandContext::DX12GpuCommandContext(CreateToken) noexcept
{
}

/// @brief Allocator と List を同じ種類で作り、途中失敗を外へ公開しない
Result<std::unique_ptr<DX12GpuCommandContext>> DX12GpuCommandContext::create(ID3D12Device& a_device,
                                                                              QueueType a_type,
                                                                              std::uint32_t a_index)
{
    using ContextResult = Result<std::unique_ptr<DX12GpuCommandContext>>;
    if (!type_index(a_type))
    {
        return ContextResult::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.create.type"});
    }

    // Allocator と CommandList の所有先を部分生成状態から用意する
    auto context = std::make_unique<DX12GpuCommandContext>(CreateToken{});
    context->m_device = &a_device;
    context->m_type = a_type;
    const D3D12_COMMAND_LIST_TYPE nativeType = command_list_type(a_type);
    // GPU 完了まで記録領域を保持する Command Allocator を生成する
    const HRESULT allocatorResult = a_device.CreateCommandAllocator(nativeType, IID_PPV_ARGS(&context->m_allocator));
    if (FAILED(allocatorResult))
    {
        return ContextResult::failure(command_error("ID3D12Device.CreateCommandAllocator", allocatorResult));
    }
    // Queue 種類に対応する CommandList を生成する
    const HRESULT listResult = a_device.CreateCommandList(0, nativeType, context->m_allocator.Get(), nullptr,
                                                           IID_PPV_ARGS(&context->m_list));
    if (FAILED(listResult))
    {
        return ContextResult::failure(command_error("ID3D12Device.CreateCommandList", listResult));
    }

    // 対応 Driver でのみ拡張 List を借りる。旧 OS や非対応 Adapter では従来の Barrier を維持する
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
    if (a_type == QueueType::Graphics &&
        SUCCEEDED(a_device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof(options))) &&
        options.EnhancedBarriersSupported)
    {
        if (FAILED(context->m_list.As(&context->m_barrierList)))
        {
            context->m_barrierList.Reset();
        }
    }

    // 同種類の Context を Debug Layer と PIX 上で識別できるようにする
    const wchar_t* typeName = a_type == QueueType::Graphics ? L"Graphics" :
                              a_type == QueueType::Compute ? L"Compute" : L"Copy";
    std::wstring namePrefix = L"CueEngine DX12 ";
    namePrefix += typeName;
    namePrefix += L" Command ";
    namePrefix += std::to_wstring(a_index);
    const std::wstring allocatorName = namePrefix + L" Allocator";
    const HRESULT allocatorNameResult = context->m_allocator->SetName(allocatorName.c_str());
    if (FAILED(allocatorNameResult))
    {
        report_log_error("DX12GpuCommandContext", command_error("ID3D12CommandAllocator.SetName", allocatorNameResult),
                     LogLevel::Warning);
    }
    const std::wstring listName = namePrefix + L" List";
    const HRESULT listNameResult = context->m_list->SetName(listName.c_str());
    if (FAILED(listNameResult))
    {
        report_log_error("DX12GpuCommandContext", command_error("ID3D12GraphicsCommandList.SetName", listNameResult),
                     LogLevel::Warning);
    }
    return ContextResult::success(std::move(context));
}

/// @brief List が作成された Queue 種類を返す
QueueType DX12GpuCommandContext::type() const noexcept
{
    return m_type;
}

/// @brief 呼出側が記録・提出の順序を確認できる状態を返す
CommandState DX12GpuCommandContext::state() const noexcept
{
    return m_state;
}

/// @brief Close に失敗した List は Reset せず使用不能にする
Result<void> DX12GpuCommandContext::close()
{
    if (m_state != CommandState::Recording)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuCommandContext.close.state"});
    }
    const HRESULT result = m_list->Close();
    if (FAILED(result))
    {
        m_state = CommandState::Failed;
        m_isFatalFailure = true;
        // Close の失敗を Context に保持し、壊れた記録状態の再利用を防ぐ
        auto error = command_error("ID3D12GraphicsCommandList.Close", result);
        // 記録内容の不正は Slot の再生成では直せないため、呼出側の処理は止める
        error.category = ErrorCategory::Fatal;
        return Result<void>::failure(std::move(error));
    }
    m_state = CommandState::Closed;
    return Result<void>::success();
}

/// @brief 記録中の Lease にだけ Native List を渡す
ID3D12GraphicsCommandList* DX12GpuCommandContext::command_list() const noexcept
{
    return m_state == CommandState::Recording ? m_list.Get() : nullptr;
}

namespace
{
/// @brief Texture の使用状態を GPU の同期範囲、アクセスと配置に分離する
struct TextureAccess final
{
    D3D12_BARRIER_SYNC sync;
    D3D12_BARRIER_ACCESS access;
    D3D12_BARRIER_LAYOUT layout;
};

/// @brief 共通経路で扱う単一 Plane の用途に限定し、旧 API の場合にも同じ制限を適用する
bool resolve_texture_access(const D3D12_RESOURCE_DESC &a_desc, D3D12_RESOURCE_STATES a_state, TextureAccess &a_out)
{
    if (a_state == (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
        a_state == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE || a_state == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
    {
        a_out = {D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
                 D3D12_BARRIER_LAYOUT_SHADER_RESOURCE};
        return (a_desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 && a_desc.Format != DXGI_FORMAT_D32_FLOAT;
    }
    switch (a_state)
    {
    case D3D12_RESOURCE_STATE_COMMON:
        a_out = {D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_LAYOUT_COMMON};
        return true;
    case D3D12_RESOURCE_STATE_COPY_DEST:
        a_out = {D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_LAYOUT_COPY_DEST};
        return true;
    case D3D12_RESOURCE_STATE_COPY_SOURCE:
        a_out = {D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE};
        return true;
    case D3D12_RESOURCE_STATE_RENDER_TARGET:
        a_out = {D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET,
                 D3D12_BARRIER_LAYOUT_RENDER_TARGET};
        return (a_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS:
        a_out = {D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW,
                 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS};
        return (a_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    case D3D12_RESOURCE_STATE_DEPTH_WRITE:
        a_out = {D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE,
                 D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE};
        return (a_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    case D3D12_RESOURCE_STATE_DEPTH_READ:
        a_out = {D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ,
                 D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ};
        return (a_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    default:
        return false;
    }
}
} // namespace

/// @brief 拡張 List の取得成功時だけ Enhanced Barrier を利用する
bool DX12GpuCommandContext::has_enhanced_barriers() const noexcept
{
    return m_barrierList.Get() != nullptr;
}

namespace
{
/// @brief 個数 0 は末尾まで展開し、範囲外の開始位置や桁あふれを拒否する
bool resolve_texture_range(const D3D12_RESOURCE_DESC &a_desc, GpuTextureRange &a_range)
{
    const auto slices = a_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : a_desc.DepthOrArraySize;
    if (a_range.firstMip >= a_desc.MipLevels || a_range.mipCount > a_desc.MipLevels - a_range.firstMip ||
        a_range.firstSlice >= slices || a_range.sliceCount > slices - a_range.firstSlice)
    {
        return false;
    }
    if (a_range.mipCount == 0)
    {
        a_range.mipCount = a_desc.MipLevels - a_range.firstMip;
    }
    if (a_range.sliceCount == 0)
    {
        a_range.sliceCount = slices - a_range.firstSlice;
    }
    return true;
}
} // namespace

/// @brief 一つの遷移で同じ Subresource の開始状態を重複して指定しない
Result<void> DX12GpuCommandContext::transition_texture_ranges(const DX12GpuResource &a_texture,
                                                             D3D12_RESOURCE_STATES a_before,
                                                             D3D12_RESOURCE_STATES a_after,
                                                             std::span<const GpuTextureRange> a_ranges,
                                                             DX12BarrierMode a_mode)
{
    if (a_ranges.empty() || !a_texture.resource() || a_texture.kind() == GpuResourceKind::Buffer)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.ranges"});
    }
    const auto desc = a_texture.resource()->GetDesc();
    for (std::size_t i = 0; i < a_ranges.size(); ++i)
    {
        auto current = a_ranges[i];
        if (!resolve_texture_range(desc, current))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.ranges.bounds"});
        }
        for (auto earlier : a_ranges.first(i))
        {
            resolve_texture_range(desc, earlier);
            if (current.firstMip < earlier.firstMip + earlier.mipCount &&
                earlier.firstMip < current.firstMip + current.mipCount &&
                current.firstSlice < earlier.firstSlice + earlier.sliceCount &&
                earlier.firstSlice < current.firstSlice + current.sliceCount)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.ranges.overlap"});
            }
        }
    }
    for (const auto range : a_ranges)
    {
        auto result = transition_texture(a_texture, a_before, a_after, range, a_mode);
        if (!result.has_value())
        {
            return result;
        }
    }
    return Result<void>::success();
}

/// @brief 1D 配列、2D 配列、3D の奥行きと圧縮形式の行数を Device が返す配置に合わせる
Result<void> DX12GpuCommandContext::copy_texture_buffer(const DX12GpuResource &a_texture,
                                                       const DX12GpuResource &a_buffer, std::uint32_t a_mip,
                                                       std::uint32_t a_slice, std::uint64_t a_offset)
{
    auto *list = command_list();
    if (!list || !a_texture.belongs_to(m_device.Get()) || !a_buffer.belongs_to(m_device.Get()) ||
        a_texture.kind() == GpuResourceKind::Buffer || a_buffer.kind() != GpuResourceKind::Buffer ||
        (a_buffer.memory_usage() != GpuMemoryUsage::Upload && a_buffer.memory_usage() != GpuMemoryUsage::Readback) ||
        a_offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0 || a_offset >= a_buffer.buffer_size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.texture_copy"});
    }
    const auto desc = a_texture.resource()->GetDesc();
    GpuTextureRange range{a_mip, 1, a_slice, 1};
    if (!resolve_texture_range(desc, range))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.texture_copy.range"});
    }
    D3D12_TEXTURE_COPY_LOCATION image{};
    image.pResource = a_texture.resource();
    image.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    image.SubresourceIndex = a_mip + a_slice * desc.MipLevels;
    D3D12_TEXTURE_COPY_LOCATION buffer{};
    buffer.pResource = a_buffer.resource();
    buffer.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    UINT64 bytes = 0;
    m_device->GetCopyableFootprints(&desc, image.SubresourceIndex, 1, 0, &buffer.PlacedFootprint, nullptr, nullptr, &bytes);
    if (bytes == 0 || bytes > a_buffer.buffer_size() - a_offset)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.texture_copy.capacity"});
    }
    buffer.PlacedFootprint.Offset = a_offset;
    const bool isUpload = a_buffer.memory_usage() == GpuMemoryUsage::Upload;
    list->CopyTextureRegion(isUpload ? &image : &buffer, 0, 0, 0, isUpload ? &buffer : &image, nullptr);
    return Result<void>::success();
}

/// @brief 範囲を検証した後、拡張 API では範囲単位、従来 API では Subresource ごとに記録する
Result<void> DX12GpuCommandContext::transition_texture(const DX12GpuResource &a_texture,
                                                       D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after,
                                                       GpuTextureRange a_range, DX12BarrierMode a_mode)
{
    if (!command_list() || m_type != QueueType::Graphics)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuCommandContext.transition_texture.list"});
    }
    auto *resource = a_texture.resource();
    Microsoft::WRL::ComPtr<ID3D12Device> owner;
    if (!resource || a_texture.kind() == GpuResourceKind::Buffer || a_before == a_after ||
        (a_mode != DX12BarrierMode::Automatic && a_mode != DX12BarrierMode::Legacy) ||
        FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != m_device.Get())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.transition_texture"});
    }

    const auto desc = resource->GetDesc();
    const auto slices = a_texture.kind() == GpuResourceKind::Texture3D ? 1u : desc.DepthOrArraySize;
    TextureAccess before{};
    TextureAccess after{};
    if (!resolve_texture_range(desc, a_range) ||
        !resolve_texture_access(desc, a_before, before) || !resolve_texture_access(desc, a_after, after))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.transition_texture.range"});
    }
    if (a_mode == DX12BarrierMode::Automatic && has_enhanced_barriers())
    {
        D3D12_TEXTURE_BARRIER barrier{};
        barrier.SyncBefore = before.sync;
        barrier.SyncAfter = after.sync;
        barrier.AccessBefore = before.access;
        barrier.AccessAfter = after.access;
        barrier.LayoutBefore = before.layout;
        barrier.LayoutAfter = after.layout;
        barrier.pResource = resource;
        barrier.Subresources = {a_range.firstMip, a_range.mipCount, a_range.firstSlice, a_range.sliceCount, 0, 1};
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &barrier;
        m_barrierList->Barrier(1, &group);
        return Result<void>::success();
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a_before, a_after};
    if (a_range.mipCount == desc.MipLevels && a_range.sliceCount == slices)
    {
        m_list->ResourceBarrier(1, &barrier);
        return Result<void>::success();
    }
    // 範囲指定をまとめて記録し、配列長に比例した CPU 側の動的確保を避ける
    std::array<D3D12_RESOURCE_BARRIER, 32> batch{};
    UINT count = 0;
    for (UINT slice = a_range.firstSlice; slice < a_range.firstSlice + a_range.sliceCount; ++slice)
    {
        for (UINT mip = a_range.firstMip; mip < a_range.firstMip + a_range.mipCount; ++mip)
        {
            barrier.Transition.Subresource = mip + slice * desc.MipLevels;
            batch[count++] = barrier;
            if (count == batch.size())
            {
                m_list->ResourceBarrier(count, batch.data());
                count = 0;
            }
        }
    }
    if (count > 0)
    {
        m_list->ResourceBarrier(count, batch.data());
    }
    return Result<void>::success();
}

/// @brief 同一の UAV を指す CPU / GPU Descriptor を使い、独立したクリア区間を記録する
template <class Value>
Result<void> DX12GpuCommandContext::clear_uav(const DX12GpuResourcePool &a_pool, const IGpuResourceLease &a_lease,
                                              GpuViewHandle a_view, const std::array<Value, 4> &a_values)
{
    auto *list = command_list();
    if (!list || (m_type != QueueType::Graphics && m_type != QueueType::Compute))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuCommandContext.clear_uav.list"});
    }
    if (a_view.type != GpuViewType::UnorderedAccess)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.clear_uav.type"});
    }
    auto borrowed = a_pool.borrow_view(a_lease, a_view);
    if (!borrowed.has_value())
    {
        return Result<void>::failure(*borrowed.try_error());
    }
    auto binding = borrowed.take_value();
    auto *native = static_cast<DX12GpuResource *>(a_lease.resource())->resource();
    Microsoft::WRL::ComPtr<ID3D12Device> owner;
    if (FAILED(native->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != m_device.Get())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.clear_uav.device"});
    }

    // Structured は UNKNOWN、Raw は R32_TYPELESS。これらは整数の Clear を使う
    const auto format = binding.uavFormat;
    const bool isInteger = format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_R32_TYPELESS ||
                           format == DXGI_FORMAT_R32_UINT || format == DXGI_FORMAT_R32_SINT ||
                           format == DXGI_FORMAT_R8_UINT || format == DXGI_FORMAT_R32G32_UINT;
    if (isInteger != std::is_same_v<Value, std::uint32_t>)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandContext.clear_uav.format"});
    }

    // 前後の遷移で UAV 書き込みを区切る。クリア対象の Mip・Slice や Byte 範囲は View が決める
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {native, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &barrier);
    list->SetDescriptorHeaps(1, &binding.heap);
    if constexpr (std::is_same_v<Value, float>)
    {
        list->ClearUnorderedAccessViewFloat(binding.gpu, binding.cpu, native, a_values.data(), 0, nullptr);
    }
    else
    {
        list->ClearUnorderedAccessViewUint(binding.gpu, binding.cpu, native, a_values.data(), 0, nullptr);
    }
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    return Result<void>::success();
}

/// @brief 整数のビット列を変更せずに Clear へ渡す
Result<void> DX12GpuCommandContext::clear_uav_uint(const DX12GpuResourcePool &a_pool, const IGpuResourceLease &a_lease,
                                                   GpuViewHandle a_view, const std::array<std::uint32_t, 4> &a_values)
{
    return clear_uav(a_pool, a_lease, a_view, a_values);
}

/// @brief Float / 正規化形式の Clear を記録する
Result<void> DX12GpuCommandContext::clear_uav_float(const DX12GpuResourcePool &a_pool, const IGpuResourceLease &a_lease,
                                                    GpuViewHandle a_view, const std::array<float, 4> &a_values)
{
    return clear_uav(a_pool, a_lease, a_view, a_values);
}

/// @brief Native Binding 前に寿命を確保し、確保失敗時は List を変更しない
Result<void> DX12GpuCommandContext::retain(std::shared_ptr<const void> a_reference)
{
    if (m_state != CommandState::Recording || !a_reference)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuCommandContext.retain"});
    }
    if (std::find(m_references.begin(), m_references.end(), a_reference) != m_references.end())
    {
        return Result<void>::success();
    }
    try
    {
        m_references.push_back(std::move(a_reference));
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure(
            {ErrorCategory::PlatformFailure, "DX12GpuCommandContext.retain.allocation"});
    }
}

/// @brief 未提出または Fence 完了済みの Allocator だけを Reset する
Result<void> DX12GpuCommandContext::reset_for_recording()
{
    if (m_state != CommandState::Closed && m_state != CommandState::Submitted)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuCommandContext.reset.state"});
    }
    const HRESULT allocatorResult = m_allocator->Reset();
    if (FAILED(allocatorResult))
    {
        m_state = CommandState::Failed;
        return Result<void>::failure(command_error("ID3D12CommandAllocator.Reset", allocatorResult));
    }
    const HRESULT listResult = m_list->Reset(m_allocator.Get(), nullptr);
    if (FAILED(listResult))
    {
        m_state = CommandState::Failed;
        return Result<void>::failure(command_error("ID3D12GraphicsCommandList.Reset", listResult));
    }
    // Pool が未提出または Fence 完了を確認し、List の Reset も成功した後だけ旧 Pipeline を返す
    m_references.clear();
    m_fenceValue = 0;
    m_submissionFence.Reset();
    m_isFatalFailure = false;
    m_state = CommandState::Recording;
    return Result<void>::success();
}

/// @brief Pool と Lease の間で Command Slot を共有する
struct DX12CommandPool::State
{
    // 最後の Lease が提出済み Context の完了を確認するまで Descriptor Heap を保持する
    std::shared_ptr<const void> gpuLifetime;
    struct Slot
    {
        std::unique_ptr<DX12GpuCommandContext> context;
        bool isBorrowed = false;
        std::uint64_t submissionOrder = 0;
    };

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::array<std::vector<Slot>, k_typeCount> slots{};
    std::mutex mutex;
    bool isStopping = false;
    bool isFatal = false;
    bool hasUnknownSubmission = false;
    bool hasWaitedIdle = false;
    std::uint64_t nextSubmissionOrder = 1;

    /// @brief 最後の Lease が消えた後も GPU 作業を完了させてから Slot を破棄する
    ~State()
    {
        if (!hasWaitedIdle)
        {
            auto result = wait_idle();
            if (!result.has_value())
            {
                report_log_error("DX12CommandPool.State", *result.try_error(),
                             hasUnknownSubmission ? LogLevel::Fatal : LogLevel::Error);
                // 完了を証明できない Allocator を破棄する前に停止する
                if (has_pending_gpu_work() && !is_device_removed(device.Get()))
                {
                    std::terminate();
                }
            }
        }
    }

    /// @brief 提出済みの Slot が GPU 作業を残しているか確認する
    [[nodiscard]] bool has_pending_gpu_work() const noexcept
    {
        if (hasUnknownSubmission)
        {
            return true;
        }
        for (const auto& typeSlots : slots)
        {
            // 貸出中の Slot がある間は所有する記録資源を停止しない
            for (const auto& slot : typeSlots)
            {
                if (slot.context->m_state == CommandState::Submitted &&
                    !is_submission_complete(*slot.context))
                {
                    return true;
                }
            }
        }
        return false;
    }

    /// @brief Device Lost の Sentinel を完了値として扱わない
    [[nodiscard]] static bool is_submission_complete(const DX12GpuCommandContext& a_context) noexcept
    {
        return is_fence_complete(a_context.m_submissionFence.Get(), a_context.m_fenceValue);
    }

    /// @brief Queue の Lease に依存せず、Slot が保持する Fence を待つ
    [[nodiscard]] Result<void> wait_for_submission(const DX12GpuCommandContext& a_context) const
    {
        return wait_for_fence(a_context.m_submissionFence.Get(), device.Get(), a_context.m_fenceValue);
    }

    /// @brief 発行済み Command の完了を各 Slot の Fence で確認する
    [[nodiscard]] Result<void> wait_idle()
    {
        if (hasUnknownSubmission)
        {
            return Result<void>::failure({ErrorCategory::Fatal, "DX12CommandPool.wait_idle.unknown_submission"});
        }
        std::optional<Error> firstError;
        for (const auto& typeSlots : slots)
        {
            for (const auto& slot : typeSlots)
            {
                if (slot.context->m_state == CommandState::Submitted)
                {
                    // 提出済み Command の GPU 完了を確認してから所有権を回収する
                    auto waitResult = wait_for_submission(*slot.context);
                    if (!waitResult.has_value() && !firstError)
                    {
                        firstError = *waitResult.try_error();
                    }
                }
            }
        }
        if (firstError)
        {
            return Result<void>::failure(std::move(*firstError));
        }
        hasWaitedIdle = true;
        return Result<void>::success();
    }
};

/// @brief create の内部でだけ空の Pool を構築する
DX12CommandPool::DX12CommandPool(CreateToken) noexcept
{
}

/// @brief 停止を試み、借用中の Context は Lease の破棄まで保持する
DX12CommandPool::~DX12CommandPool()
{
    auto result = shutdown();
    if (!result.has_value() && result.try_error()->category != ErrorCategory::InvalidState)
    {
        report_log_error("DX12CommandPool.shutdown", *result.try_error(), LogLevel::Error);
    }
}

/// @brief Device を保持し、提出先 Queue を固定せず Command Slot を作る
Result<std::unique_ptr<DX12CommandPool>> DX12CommandPool::create(DX12RenderDevice& a_device,
                                                                  std::shared_ptr<const void> a_gpuLifetime)
{
    using PoolResult = Result<std::unique_ptr<DX12CommandPool>>;
    if (!a_device.device())
    {
        return PoolResult::failure({ErrorCategory::InvalidArgument, "DX12CommandPool.create.device"});
    }
    auto pool = std::make_unique<DX12CommandPool>(CreateToken{});
    pool->m_state = std::make_shared<State>();
    pool->m_state->gpuLifetime = std::move(a_gpuLifetime);
    pool->m_state->device = a_device.device();
    return PoolResult::success(std::move(pool));
}

/// @brief 未完了 Context を飛ばし、Allocator を Reset できる Slot だけを貸し出す
Result<commandLease> DX12CommandPool::acquire(QueueType a_type)
{
    const auto typeIndex = type_index(a_type);
    if (!typeIndex)
    {
        return Result<commandLease>::failure({ErrorCategory::InvalidArgument, "DX12CommandPool.acquire.type"});
    }
    auto state = m_state;
    std::unique_lock lock(state->mutex);
    if (state->isStopping || state->isFatal)
    {
        return Result<commandLease>::failure({state->isFatal ? ErrorCategory::Fatal : ErrorCategory::InvalidState,
                                              "DX12CommandPool.acquire.unavailable"});
    }
    auto &slots = state->slots[*typeIndex];
    std::size_t slotIndex = slots.size();
    // 再利用可能な Slot を探し、必要な場合だけ生成または完了待ちへ進む
    for (;;)
    {
        std::optional<std::size_t> oldestPending;
        slotIndex = slots.size();
        for (std::size_t index = 0; index < slots.size(); ++index)
        {
            auto &slot = slots[index];
            if (slot.isBorrowed || slot.context->m_state == CommandState::SubmissionUnknown)
            {
                continue;
            }
            bool shouldRebuild = slot.context->m_state == CommandState::Failed;
            if (shouldRebuild && slot.context->m_isFatalFailure)
            {
                // 不正な記録内容は Slot の再生成では直せない
                state->isFatal = true;
                return Result<commandLease>::failure(
                    {ErrorCategory::Fatal, "DX12CommandPool.acquire.recording_failure"});
            }
            if (!shouldRebuild)
            {
                if (slot.context->m_state == CommandState::Submitted && !State::is_submission_complete(*slot.context))
                {
                    // Device 喪失を確認し、完了待ちを正常終了と混同しない
                    const HRESULT deviceStatus = state->device->GetDeviceRemovedReason();
                    if (FAILED(deviceStatus))
                    {
                        state->isFatal = true;
                        auto error = command_error("ID3D12Device.GetDeviceRemovedReason", deviceStatus);
                        error.category = ErrorCategory::Fatal;
                        return Result<commandLease>::failure(std::move(error));
                    }
                    // Fence 値は Queue ごとに異なるため、Pool 内の提出順で最古を選ぶ
                    if (!oldestPending || slot.submissionOrder < slots[*oldestPending].submissionOrder)
                    {
                        oldestPending = index;
                    }
                    continue;
                }
                // GPU 完了済みの Context を新しい記録用に Reset する
                auto resetResult = slot.context->reset_for_recording();
                if (!resetResult.has_value())
                {
                    // Reset 失敗後も前回の提出完了は確認済みなので、Device が有効なら Slot を再生成する
                    report_log_error("DX12CommandPool.acquire", *resetResult.try_error(), LogLevel::Error);
                    shouldRebuild = true;
                }
            }
            if (shouldRebuild)
            {
                // Device 喪失を確認し、完了待ちを正常終了と混同しない
                const HRESULT deviceStatus = state->device->GetDeviceRemovedReason();
                if (FAILED(deviceStatus))
                {
                    state->isFatal = true;
                    auto error = command_error("ID3D12Device.GetDeviceRemovedReason", deviceStatus);
                    error.category = ErrorCategory::Fatal;
                    return Result<commandLease>::failure(std::move(error));
                }
                // 再利用できない Context を、同じ Queue 種類の新しい実体へ交換する
                auto replacementResult =
                    DX12GpuCommandContext::create(*state->device.Get(), a_type, static_cast<std::uint32_t>(index));
                if (!replacementResult.has_value())
                {
                    // Device 喪失を確認し、完了待ちを正常終了と混同しない
                    const HRESULT deviceStatus = state->device->GetDeviceRemovedReason();
                    if (FAILED(deviceStatus))
                    {
                        state->isFatal = true;
                        auto error = command_error("ID3D12Device.GetDeviceRemovedReason", deviceStatus);
                        error.category = ErrorCategory::Fatal;
                        return Result<commandLease>::failure(std::move(error));
                    }
                    return Result<commandLease>::failure(*replacementResult.try_error());
                }
                slot.context = replacementResult.take_value();
            }
            slotIndex = index;
            break;
        }
        if (slotIndex == slots.size())
        {
            if (slots.size() == k_maxContextsPerType)
            {
                if (!oldestPending)
                {
                    // CPU 借用の返却を待つと同一 Thread が保持する Lease と循環するため待たない
                    return Result<commandLease>::failure(
                        {ErrorCategory::InvalidState, "DX12CommandPool.acquire.capacity.borrowed"});
                }
                const std::size_t pendingIndex = *oldestPending;
                auto &pendingSlot = slots[pendingIndex];
                pendingSlot.isBorrowed = true;
                auto *pendingContext = pendingSlot.context.get();
                // Slot を予約してから Mutex を解放し、他の提出や Lease 返却を GPU 待機で止めない
                lock.unlock();
                // GPU 待機中は Slot の Lock を外し、他の貸出を妨げない
                auto waitResult = state->wait_for_submission(*pendingContext);
                lock.lock();
                slots[pendingIndex].isBorrowed = false;
                if (!waitResult.has_value())
                {
                    state->isFatal = true;
                    auto error = *waitResult.try_error();
                    error.category = ErrorCategory::Fatal;
                    return Result<commandLease>::failure(std::move(error));
                }
                if (state->isStopping || state->isFatal)
                {
                    return Result<commandLease>::failure(
                        {state->isFatal ? ErrorCategory::Fatal : ErrorCategory::InvalidState,
                         "DX12CommandPool.acquire.unavailable"});
                }
                continue;
            }
            // 空き Slot がなければ新しい Command Context を生成する
            auto contextResult =
                DX12GpuCommandContext::create(*state->device.Get(), a_type, static_cast<std::uint32_t>(slots.size()));
            if (!contextResult.has_value())
            {
                // Device 喪失を確認し、完了待ちを正常終了と混同しない
                const HRESULT deviceStatus = state->device->GetDeviceRemovedReason();
                if (FAILED(deviceStatus))
                {
                    state->isFatal = true;
                    auto error = command_error("ID3D12Device.GetDeviceRemovedReason", deviceStatus);
                    error.category = ErrorCategory::Fatal;
                    return Result<commandLease>::failure(std::move(error));
                }
                return Result<commandLease>::failure(*contextResult.try_error());
            }
            slots.push_back({contextResult.take_value(), false});
        }
        break;
    }

    auto &slot = slots[slotIndex];
    commandLease lease(slot.context.get(),
                       [state, typeIndex = *typeIndex, slotIndex](ICommandContext *) mutable
                       {
                           // 未提出の記録を閉じてから返し、Close に失敗した Slot は再利用しない
                           {
                               std::lock_guard leaseLock(state->mutex);
                               auto &returned = state->slots[typeIndex][slotIndex];
                               if (returned.context->m_state == CommandState::Recording)
                               {
                                   // 未提出の貸出を返す際も、開いた CommandList を閉じる
                                   auto closeResult = returned.context->close();
                                   if (!closeResult.has_value())
                                   {
                                       report_log_error("DX12CommandPool.release", *closeResult.try_error(),
                                                    LogLevel::Error);
                                   }
                               }
                               returned.isBorrowed = false;
                           }
                           // reset() 後も Deleter 自体は残るため、共有所有をここで明示的に終える
                           state.reset();
                       });
    slot.isBorrowed = true;
    state->hasWaitedIdle = false;
    return Result<commandLease>::success(std::move(lease));
}

/// @brief 提出と同じ排他区間で Context に Queue の Fence 値を紐づける
Result<commandCompletion> DX12CommandPool::submit(IQueueContext& a_queue, ICommandContext& a_context)
{
    TimingTraceScope traceSubmit("CommandPool.Submit");
    const auto state = m_state;
    TimingTraceScope traceLock("CommandPool.SubmitLock");
    std::lock_guard lock(state->mutex);
    traceLock.finish();
    if (state->isStopping || state->isFatal)
    {
        return Result<commandCompletion>::failure({state->isFatal ? ErrorCategory::Fatal : ErrorCategory::InvalidState,
                                                   "DX12CommandPool.submit.unavailable"});
    }
    auto *queue = dynamic_cast<DX12GpuCommandQueue *>(&a_queue);
    auto* context = dynamic_cast<DX12GpuCommandContext*>(&a_context);
    if (!context || context->m_device.Get() != state->device.Get())
    {
        return Result<commandCompletion>::failure({ErrorCategory::InvalidArgument, "DX12CommandPool.submit.foreign"});
    }
    if (!queue || queue->device() != state->device.Get() || queue->type() != context->m_type)
    {
        return Result<commandCompletion>::failure({ErrorCategory::InvalidArgument, "DX12CommandPool.submit.queue"});
    }
    const auto typeIndex = type_index(context->m_type);
    if (!typeIndex)
    {
        return Result<commandCompletion>::failure({ErrorCategory::InvalidArgument, "DX12CommandPool.submit.type"});
    }
    bool isOwnedAndBorrowed = false;
    for (const auto& slot : state->slots[*typeIndex])
    {
        if (slot.context.get() == context && slot.isBorrowed)
        {
            isOwnedAndBorrowed = true;
            break;
        }
    }
    if (!isOwnedAndBorrowed || context->m_state != CommandState::Closed)
    {
        return Result<commandCompletion>::failure({ErrorCategory::InvalidState, "DX12CommandPool.submit.state"});
    }
    if (state->nextSubmissionOrder == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<commandCompletion>::failure({ErrorCategory::Fatal, "DX12CommandPool.submit.order_exhausted"});
    }
    // ExecuteCommandLists の後に Allocation 失敗を起こさないよう Token を先に生成する
    // 提出前に Completion の所有先を確保し、提出後の確保失敗を避ける
    auto completion = std::make_unique<DX12CommandCompletion>(state->device, queue->completion_fence(),
                                                              context->m_type);
    ID3D12CommandList* lists[] = {context->m_list.Get()};
    bool mayHaveExecuted = false;
    // CommandList の実行と完了通知用 Fence の発行をまとめて行う
    auto result = queue->submit(lists, &mayHaveExecuted);
    if (!result.has_value())
    {
        if (mayHaveExecuted)
        {
            // 提出後に Fence が発行できなければ、Queue を停止して GPU 完了を証明する
            context->m_state = CommandState::SubmissionUnknown;
            state->hasUnknownSubmission = true;
            state->isFatal = true;
            auto error = *result.try_error();
            error.category = ErrorCategory::Fatal;
            // 実行済みの可能性がある失敗では GPU を待って資源を保護する
            auto idleResult = queue->wait_idle();
            if (!idleResult.has_value() && !is_device_removed(state->device.Get()))
            {
                report_log_error("DX12CommandPool.submit", *idleResult.try_error(), LogLevel::Fatal);
                // Queue の Lease と Allocator が生きている間に停止する
                std::terminate();
            }
            state->hasUnknownSubmission = false;
            context->m_state = CommandState::Failed;
            return Result<commandCompletion>::failure(std::move(error));
        }
        else if (result.try_error()->category != ErrorCategory::InvalidArgument)
        {
            // 提出前でも Device 故障や Fence 枯渇は同じ Pool では回復できない
            state->isFatal = true;
            auto error = *result.try_error();
            error.category = ErrorCategory::Fatal;
            return Result<commandCompletion>::failure(std::move(error));
        }
        return Result<commandCompletion>::failure(*result.try_error());
    }
    context->m_submissionFence = queue->completion_fence();
    context->m_fenceValue = *result.try_value();
    context->m_state = CommandState::Submitted;
    // 提出に対応する Fence を Slot に保持し、再利用まで待てるようにする
    for (auto& slot : state->slots[*typeIndex])
    {
        if (slot.context.get() == context)
        {
            slot.submissionOrder = state->nextSubmissionOrder++;
            break;
        }
    }
    state->hasWaitedIdle = false;
    completion->set_value(context->m_fenceValue);
    return Result<commandCompletion>::success(std::move(completion));
}

/// @brief 貸出を止め、返却済み Context の GPU 作業をすべて完了させる
Result<void> DX12CommandPool::shutdown()
{
    const auto state = m_state;
    if (!state)
    {
        return Result<void>::success();
    }
    std::lock_guard lock(state->mutex);
    state->isStopping = true;
    // 貸出が残る停止要求は拒否し、利用側で返却できる状態を保つ
    for (const auto& slots : state->slots)
    {
        for (const auto& slot : slots)
        {
            if (slot.isBorrowed)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "DX12CommandPool.shutdown.borrowed"});
            }
        }
    }
    return state->wait_idle();
}
} // namespace cue::dx12
