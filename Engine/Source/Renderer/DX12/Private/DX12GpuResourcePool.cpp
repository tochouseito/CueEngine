#include <DX12/DX12GpuResourcePool.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PlacedResourceAllocator.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12ViewManager.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
namespace
{
std::atomic<std::uint64_t> g_nextResourcePoolId = 1;

/// @brief Pool ごとに再利用しない識別子を発行する
Result<std::uint64_t> next_pool_id()
{
    // 異なる Pool の Handle を混同しない識別子を割り当てる
    std::uint64_t id = g_nextResourcePoolId.load(std::memory_order_relaxed);
    while (id != (std::numeric_limits<std::uint64_t>::max)() &&
           !g_nextResourcePoolId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
    {
    }
    if (id == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<std::uint64_t>::failure({ErrorCategory::Fatal, "DX12GpuResourcePool.id_exhausted"});
    }
    return Result<std::uint64_t>::success(id);
}

/// @brief 名前は登録時だけ所有し、検索時は一時文字列を確保しない
struct FrameNameLess final
{
    using is_transparent = void;
    using lookupKey = std::pair<std::uint32_t, std::string_view>;

    /// @brief 名前の一致は同じ Frame 枠の中だけで判定する
    [[nodiscard]] bool operator()(lookupKey a_left, lookupKey a_right) const noexcept
    {
        return a_left < a_right;
    }
};

/// @brief Pool の Mutex 内で非所有 Handle と Slot からの逆引きを一緒に管理する
template <class Handle>
class FrameNames final
{
    using nameIndex = std::map<std::pair<std::uint32_t, std::string>, Handle, FrameNameLess>;

  public:
    using registration = std::optional<typename nameIndex::iterator>;

    /// @brief 重複や確保失敗では既存の登録を変更しない
    [[nodiscard]] Result<void> add(registration &a_registration, Handle a_handle, std::string_view a_name,
                                   std::uint32_t a_frameIndex)
    {
        if (a_name.empty() || a_name.find('\0') != std::string_view::npos)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.name.invalid"});
        }
        if (a_registration || m_index.contains(FrameNameLess::lookupKey{a_frameIndex, a_name}))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.name.duplicate"});
        }
        try
        {
            a_registration = m_index.emplace(std::make_pair(a_frameIndex, std::string(a_name)), a_handle).first;
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12GpuResourcePool.name.allocation"});
        }
    }

    /// @brief 枠を循環させず、指定された組だけを取得する
    [[nodiscard]] Result<Handle> find(std::string_view a_name, std::uint32_t a_frameIndex) const
    {
        const auto entry = m_index.find(FrameNameLess::lookupKey{a_frameIndex, a_name});
        if (entry == m_index.end())
        {
            return Result<Handle>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.name.missing"});
        }
        return Result<Handle>::success(entry->second);
    }

    /// @brief View の返却または Resource の退役が確定した時点で名前を再利用可能にする
    void remove(registration &a_registration)
    {
        if (a_registration)
        {
            m_index.erase(*a_registration);
            a_registration.reset();
        }
    }

  private:
    nameIndex m_index;
};
} // namespace

/// @brief Pool 破棄後も Lease と GPU Completion の寿命を維持する
struct DX12GpuResourcePool::State final
{
    struct PendingUse final
    {
        GpuResourceAccess access;
        std::shared_ptr<ICommandCompletion> completion;
    };

    struct View final
    {
        std::uint64_t id;
        DX12ViewHandle native;
        FrameNames<GpuViewHandle>::registration name;
    };

    struct Slot final
    {
        std::unique_ptr<DX12GpuResource> resource;
        std::vector<PendingUse> pending;
        std::vector<View> views;
        std::uint64_t generation = 1;
        std::size_t activeReaders = 0;
        bool hasActiveWriter = false;
        bool isRetired = false;
        // Color の Texture2D は Native 形式だけでは RHI の SRV 許可を復元できない
        bool isShaderReadable = true;
        FrameNames<GpuResourceHandle>::registration name;

        /// @brief 所有 Resource の検証後も Slot の再利用や同一 Heap 内での種別の取り違えを拒否する
        [[nodiscard]] auto find_view(GpuViewHandle a_view)
        {
            return std::find_if(views.begin(), views.end(), [&](const View &a_entry)
                                { return a_entry.id == a_view.viewId && a_entry.native.type == a_view.type; });
        }
    };

    /// @brief 未確認の GPU 作業を待ち、失敗時は未完了 Resource の解放を防ぐ
    ~State()
    {
        for (Slot& slot : slots)
        {
            // 未完了の GPU 利用を待ってから Slot の資源を破棄する
            for (PendingUse& use : slot.pending)
            {
                if (is_device_removed(device.Get()))
                {
                    break;
                }
                auto result = use.completion->wait();
                if (!result.has_value() && !is_device_removed(device.Get()))
                {
                    report_log_error("DX12GpuResourcePool", *result.try_error(), LogLevel::Fatal);
                    std::terminate();
                }
            }
        }
        auto released = release_all_views_locked();
        if (!released.has_value())
        {
            report_log_error("DX12GpuResourcePool", *released.try_error(), LogLevel::Error);
        }
    }

    /// @brief 通常停止と最後の Lease の破棄で、全 GPU 完了後に Resource より先に View を返す
    [[nodiscard]] Result<void> release_all_views_locked()
    {
        for (auto &slot : slots)
        {
            while (!slot.views.empty())
            {
                auto result = manager->release(slot.views.back().native);
                if (!result.has_value())
                {
                    return result;
                }
                viewNames.remove(slot.views.back().name);
                slot.views.pop_back();
            }
        }
        return Result<void>::success();
    }

    /// @brief Handle の Pool、世代、貸出状態を Mutex 保持中に確認する
    [[nodiscard]] bool is_current_locked(GpuResourceHandle a_handle) const noexcept
    {
        return a_handle.is_valid() && a_handle.poolId == poolId && a_handle.index < slots.size() &&
               slots[a_handle.index].resource && !slots[a_handle.index].isRetired &&
               slots[a_handle.index].generation == a_handle.generation;
    }

    /// @brief 完了が確認できた GPU 参照だけを外し、未完了と確認失敗の参照を保持する
    [[nodiscard]] static Result<void> collect_completed_uses_locked(Slot& a_slot)
    {
        std::optional<Error> firstError;
        bool hasException = false;
        // 走査中に例外を外へ出すと、移動済みの要素が pending に残るため Predicate 内で捕捉する
        std::erase_if(a_slot.pending, [&](const PendingUse& a_use) noexcept
        {
            try
            {
                auto status = a_use.completion->completion_status();
                if (const auto* isComplete = status.try_value())
                {
                    return *isComplete;
                }
                if (!firstError)
                {
                    firstError.emplace(std::move(*status.try_error()));
                }
            }
            catch (...)
            {
                hasException = true;
            }
            return false;
        });
        if (firstError)
        {
            return Result<void>::failure(std::move(*firstError));
        }
        if (hasException)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GpuResourcePool.completion.exception"});
        }
        return Result<void>::success();
    }

    /// @brief 残る利用がない退役 Slot を回収する。空き Slot 配列の容量は登録時に確保済み
    [[nodiscard]] bool release_retired_slot_locked(std::uint32_t a_index) noexcept
    {
        Slot& slot = slots[a_index];
        if (!slot.resource || !slot.isRetired || slot.activeReaders != 0 || slot.hasActiveWriter || !slot.pending.empty())
        {
            return false;
        }
        slot.resource.reset();
        if (slot.generation != (std::numeric_limits<std::uint64_t>::max)())
        {
            freeSlots.push_back(a_index);
        }
        return true;
    }

    std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::shared_ptr<DX12ViewManager> manager;
    std::uint64_t nextViewId = 1;
    FrameNames<GpuResourceHandle> resourceNames;
    FrameNames<GpuViewHandle> viewNames;
    std::vector<Slot> slots;
    std::vector<std::uint32_t> freeSlots;
    std::uint64_t poolId = 0;
    bool isClosed = false;
};

/// @brief 借用期間に Resource を保持し、提出済み Completion を Slot へ登録する
class DX12GpuResourcePool::Lease final : public IGpuResourceLease
{
    friend class DX12GpuResourcePool;

public:
    /// @brief Pool の共有状態と借用中 Resource を保持する
    Lease(std::shared_ptr<State> a_state, std::uint32_t a_index, DX12GpuResource* a_resource,
          GpuResourceAccess a_access) noexcept
        : m_state(std::move(a_state)), m_index(a_index), m_resource(a_resource), m_access(a_access)
    {
    }

    /// @brief 借用を返し、破棄予約済み Slot の回収を試みる
    ~Lease() override
    {
        std::lock_guard lock(m_state->mutex);
        State::Slot& slot = m_state->slots[m_index];
        if (m_access == GpuResourceAccess::Read)
        {
            --slot.activeReaders;
        }
        else
        {
            slot.hasActiveWriter = false;
        }
        try
        {
            auto collected = State::collect_completed_uses_locked(slot);
            if (collected.has_value())
            {
                static_cast<void>(m_state->release_retired_slot_locked(m_index));
            }
        }
        catch (...)
        {
            // 返却は失敗を返せない。診断の確保にも失敗した場合は Slot を明示回収まで保持する
        }
    }

    /// @brief 借用中の Resource を非所有で返す
    [[nodiscard]] IGpuResource* resource() const noexcept override
    {
        return m_resource;
    }

    /// @brief GPU 提出の完了点を一度だけ記録し、未完了なら後続の競合 Access を拒否する
    [[nodiscard]] Result<void> mark_submitted(std::shared_ptr<ICommandCompletion> a_completion) override
    {
        if (!a_completion || m_isSubmitted)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourceLease.mark_submitted"});
        }
        std::lock_guard lock(m_state->mutex);
        State::Slot& slot = m_state->slots[m_index];
        // acquire 時に active な Lease 数まで容量を確保済みなので提出後に再配置しない
        slot.pending.push_back({m_access, std::move(a_completion)});
        m_isSubmitted = true;
        return Result<void>::success();
    }

private:
    std::shared_ptr<State> m_state;
    std::uint32_t m_index;
    DX12GpuResource* m_resource;
    GpuResourceAccess m_access;
    bool m_isSubmitted = false;
};

/// @brief create の内部でのみ空の Pool を構築する
DX12GpuResourcePool::DX12GpuResourcePool(CreateToken) noexcept
{
}

/// @brief Device の参照と Pool 固有 ID を持つ共有状態を作る
Result<std::unique_ptr<DX12GpuResourcePool>> DX12GpuResourcePool::create(
    DX12RenderDevice& a_device, std::shared_ptr<DX12ViewManager> a_views)
{
    using PoolResult = Result<std::unique_ptr<DX12GpuResourcePool>>;
    if (!a_device.device() || (a_views && a_views->device() != a_device.device()))
    {
        return PoolResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.create.device"});
    }
    auto idResult = next_pool_id();
    if (!idResult.has_value())
    {
        return PoolResult::failure(*idResult.try_error());
    }
    try
    {
        auto pool = std::make_unique<DX12GpuResourcePool>(CreateToken{});
        pool->m_state = std::make_shared<State>();
        pool->m_state->device = a_device.device();
        pool->m_state->manager = std::move(a_views);
        pool->m_state->poolId = idResult.take_value();
        // 一時資源と Alias 用の Placed Heap 管理を Pool に接続する
        auto allocatorResult = DX12PlacedResourceAllocator::create(a_device);
        if (!allocatorResult.has_value())
        {
            return PoolResult::failure(*allocatorResult.try_error());
        }
        pool->m_placedAllocator = allocatorResult.take_value();
        return PoolResult::success(std::move(pool));
    }
    catch (const std::bad_alloc&)
    {
        return PoolResult::failure({ErrorCategory::PlatformFailure, "DX12GpuResourcePool.create.allocation"});
    }
}

/// @brief Pool 停止を試み、返却待ち Lease があれば共有状態を維持する
DX12GpuResourcePool::~DX12GpuResourcePool()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("DX12GpuResourcePool.shutdown", *result.try_error(), LogLevel::Error);
    }
}

/// @brief Buffer を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_buffer(GpuBufferDesc a_desc)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_buffer.closed"});
        }
    }
    try
    {
        // 通常 Buffer を生成し、成功した実体だけを Slot へ登録する
        auto resourceResult = DX12GpuResource::create_buffer(*m_state->device.Get(), a_desc);
        if (!resourceResult.has_value())
        {
            return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
        }
        return insert_resource(resourceResult.take_value());
    }
    catch (const std::bad_alloc&)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::PlatformFailure,
                                                   "DX12GpuResourcePool.create_buffer.allocation"});
    }
}

/// @brief 検証済みの世代だけを名前から参照可能にする
Result<void> DX12GpuResourcePool::register_resource_name(GpuResourceHandle a_handle, std::string_view a_name,
                                                         std::uint32_t a_frameIndex)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_handle))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.name.resource"});
    }
    return m_state->resourceNames.add(m_state->slots[a_handle.index].name, a_handle, a_name, a_frameIndex);
}

/// @brief 名前による検索では Lease を取得せず、退役時に登録を外す
Result<GpuResourceHandle> DX12GpuResourcePool::find_resource(std::string_view a_name, std::uint32_t a_frameIndex) const
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.name.closed"});
    }
    return m_state->resourceNames.find(a_name, a_frameIndex);
}

/// @brief Resource の世代、View の種別と ID をすべて確認して登録する
Result<void> DX12GpuResourcePool::register_view_name(GpuViewHandle a_handle, std::string_view a_name,
                                                     std::uint32_t a_frameIndex)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_handle.resource))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.name.owner"});
    }
    auto &slot = m_state->slots[a_handle.resource.index];
    const auto entry = slot.find_view(a_handle);
    if (entry == slot.views.end())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.name.view"});
    }
    return m_state->viewNames.add(entry->name, a_handle, a_name, a_frameIndex);
}

/// @brief Resource と同名でも View の索引から独立して検索する
Result<GpuViewHandle> DX12GpuResourcePool::find_view(std::string_view a_name, std::uint32_t a_frameIndex) const
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed)
    {
        return Result<GpuViewHandle>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.name.closed"});
    }
    return m_state->viewNames.find(a_name, a_frameIndex);
}

/// @brief 検証と登録の間に世代が変わらないよう、Resource の Mutex 内で View を生成する
template <class Factory>
Result<GpuViewHandle> DX12GpuResourcePool::create_view(GpuResourceHandle a_resource, Factory a_factory)
{
    using viewResult = Result<GpuViewHandle>;
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->manager || m_state->nextViewId == 0)
    {
        return viewResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.create_view.unavailable"});
    }
    if (!m_state->is_current_locked(a_resource))
    {
        return viewResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.create_view.owner"});
    }
    auto &slot = m_state->slots[a_resource.index];
    try
    {
        // Native View の生成後には登録用の確保を行わず、失敗しても Slot を漏らさない
        slot.views.reserve(slot.views.size() + 1);
        auto created = a_factory(*m_state->manager, slot);
        if (!created.has_value())
        {
            return viewResult::failure(*created.try_error());
        }
        const auto native = created.take_value();
        const auto id = m_state->nextViewId++;
        slot.views.push_back({id, native, {}});
        return viewResult::success({a_resource, native.type, id});
    }
    catch (const std::bad_alloc &)
    {
        return viewResult::failure({ErrorCategory::PlatformFailure, "DX12GpuResourcePool.create_view.allocation"});
    }
}

/// @brief Buffer の範囲検証と Native Descriptor の生成を Manager に委ねる
Result<GpuViewHandle> DX12GpuResourcePool::create_buffer_view(GpuResourceHandle a_resource, GpuBufferViewDesc a_desc)
{
    return create_view(a_resource, [&](DX12ViewManager &a_manager, const State::Slot &a_owner)
                       { return a_manager.create_buffer_view(*a_owner.resource, a_desc); });
}

/// @brief FrameGraph と同じ Texture の範囲検証と Descriptor 生成を使う
Result<GpuViewHandle> DX12GpuResourcePool::create_texture_view(GpuResourceHandle a_resource, GpuViewType a_type,
                                                               GpuTextureRange a_range)
{
    return create_view(a_resource,
                       [&](DX12ViewManager &a_manager, const State::Slot &a_owner)
                       {
                           if (a_type == GpuViewType::ShaderResource && !a_owner.isShaderReadable)
                           {
                               return Result<DX12ViewHandle>::failure(
                                   {ErrorCategory::InvalidArgument, "DX12GpuResourcePool.texture.srv"});
                           }
                           return a_manager.create_view(*a_owner.resource->resource(), a_type,
                                                        {DXGI_FORMAT_UNKNOWN, a_range.firstMip, a_range.mipCount,
                                                         a_range.firstSlice, a_range.sliceCount});
                       });
}

/// @brief 提出前の Lease と所有者を照合し、同じ Lease の完了点で View も保護する
Result<DX12ViewBinding> DX12GpuResourcePool::borrow_view(const IGpuResourceLease &a_lease, GpuViewHandle a_view) const
{
    using bindingResult = Result<DX12ViewBinding>;
    const auto *lease = dynamic_cast<const Lease *>(&a_lease);
    std::lock_guard lock(m_state->mutex);
    if (!lease || lease->m_state != m_state || lease->m_index != a_view.resource.index || lease->m_isSubmitted ||
        m_state->isClosed || !m_state->is_current_locked(a_view.resource))
    {
        return bindingResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.borrow_view.lease"});
    }
    auto &slot = m_state->slots[a_view.resource.index];
    const auto entry = slot.find_view(a_view);
    const bool isReadOnly = a_view.type == GpuViewType::ShaderResource || a_view.type == GpuViewType::ConstantBuffer;
    if (entry == slot.views.end() || (!isReadOnly && lease->m_access != GpuResourceAccess::Write))
    {
        return bindingResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.borrow_view.access"});
    }
    return m_state->manager->borrow_binding(entry->native);
}

/// @brief 未提出の借用と提出済みの全 Queue の完了を確認するまで Descriptor を再利用しない
Result<void> DX12GpuResourcePool::release_view(GpuViewHandle a_view)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_view.resource))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.release_view.owner"});
    }
    auto &slot = m_state->slots[a_view.resource.index];
    const auto entry = slot.find_view(a_view);
    if (entry == slot.views.end())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.release_view.handle"});
    }
    auto collected = State::collect_completed_uses_locked(slot);
    if (!collected.has_value())
    {
        return collected;
    }
    if (slot.activeReaders != 0 || slot.hasActiveWriter || !slot.pending.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.release_view.busy"});
    }
    auto released = m_state->manager->release(entry->native);
    if (released.has_value())
    {
        m_state->viewNames.remove(entry->name);
        slot.views.erase(entry);
    }
    return released;
}

/// @brief 一次元 Texture を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture1d(GpuTexture1DDesc a_desc)
{
    return create_texture([&](ID3D12Device &a_device) { return DX12GpuResource::create_texture1d(a_device, a_desc); });
}

/// @brief 三次元 Texture を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture3d(GpuTexture3DDesc a_desc)
{
    return create_texture([&](ID3D12Device &a_device) { return DX12GpuResource::create_texture3d(a_device, a_desc); });
}

/// @brief 二次元 Texture を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture2d(GpuTexture2DDesc a_desc)
{
    return create_texture([&](ID3D12Device &a_device) { return DX12GpuResource::create_texture2d(a_device, a_desc); },
                          a_desc.isShaderReadable);
}

/// @brief Native 生成中は Lock を放し、登録時に停止状態を再検証する
template <class Factory>
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture(Factory a_factory, bool a_isShaderReadable)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_texture.closed"});
        }
    }
    try
    {
        // Texture の生成と所有登録を一つの成功結果へまとめる
        auto resourceResult = a_factory(*m_state->device.Get());
        if (!resourceResult.has_value())
        {
            return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
        }
        return insert_resource(resourceResult.take_value(), a_isShaderReadable);
    }
    catch (const std::bad_alloc&)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::PlatformFailure,
                                                   "DX12GpuResourcePool.create_texture.allocation"});
    }
}

/// @brief FrameGraph 用 Default Buffer を Placed Heap に作る
Result<GpuResourceHandle> DX12GpuResourcePool::create_transient_buffer(GpuBufferDesc a_desc)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_transient_buffer.closed"});
        }
    }
    // 一時 Buffer の実体を共通 Heap の空き領域へ配置する
    auto resourceResult = m_placedAllocator->create_buffer(a_desc);
    if (!resourceResult.has_value())
    {
        return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
    }
    return insert_resource(resourceResult.take_value());
}

/// @brief FrameGraph 用 Texture を Placed Heap に作る
Result<GpuResourceHandle> DX12GpuResourcePool::create_transient_texture2d(GpuTexture2DDesc a_desc)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_transient_texture2d.closed"});
        }
    }
    auto resourceResult = m_placedAllocator->create_texture2d(a_desc);
    if (!resourceResult.has_value())
    {
        return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
    }
    return insert_resource(resourceResult.take_value(), a_desc.isShaderReadable);
}

/// @brief 同じ Placed 領域の Buffer 群を失敗時にまとめて Rollback する
Result<std::vector<GpuResourceHandle>> DX12GpuResourcePool::create_alias_buffers(
    std::span<const GpuBufferDesc> a_descs)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<std::vector<GpuResourceHandle>>::failure(
                {ErrorCategory::InvalidState, "DX12GpuResourcePool.create_alias_buffers.closed"});
        }
    }
    // 使用期間を共有する Buffer 群を一括生成する
    auto result = m_placedAllocator->create_alias_buffers(a_descs);
    if (!result.has_value())
    {
        return Result<std::vector<GpuResourceHandle>>::failure(*result.try_error());
    }
    return insert_resources(result.take_value());
}

/// @brief 同じ Placed 領域の Texture 群を失敗時にまとめて Rollback する
Result<std::vector<GpuResourceHandle>> DX12GpuResourcePool::create_alias_texture2ds(
    std::span<const GpuTexture2DDesc> a_descs)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<std::vector<GpuResourceHandle>>::failure(
                {ErrorCategory::InvalidState, "DX12GpuResourcePool.create_alias_texture2ds.closed"});
        }
    }
    // 使用期間を共有する Texture 群を一括生成する
    auto result = m_placedAllocator->create_alias_texture2ds(a_descs);
    if (!result.has_value())
    {
        return Result<std::vector<GpuResourceHandle>>::failure(*result.try_error());
    }
    return insert_resources(result.take_value(), a_descs);
}

/// @brief 世代を検証し、GPU 利用と CPU 記録の競合を防ぐ Lease を貸す
Result<gpuResourceLease> DX12GpuResourcePool::acquire(GpuResourceHandle a_handle, GpuResourceAccess a_access)
{
    using LeaseResult = Result<gpuResourceLease>;
    if (a_access != GpuResourceAccess::Read && a_access != GpuResourceAccess::Write)
    {
        return LeaseResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.acquire.access"});
    }
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed)
    {
        return LeaseResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.closed"});
    }
    if (!m_state->is_current_locked(a_handle))
    {
        return LeaseResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.acquire.handle"});
    }
    State::Slot& slot = m_state->slots[a_handle.index];
    auto collected = State::collect_completed_uses_locked(slot);
    if (!collected.has_value())
    {
        return LeaseResult::failure(std::move(*collected.try_error()));
    }
    if (slot.hasActiveWriter || (a_access == GpuResourceAccess::Write && slot.activeReaders != 0))
    {
        return LeaseResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.active_conflict"});
    }
    // CPU 借用に加えて、未完了の GPU 読み書きとの競合を確認する
    for (const State::PendingUse& use : slot.pending)
    {
        if (a_access == GpuResourceAccess::Write || use.access == GpuResourceAccess::Write)
        {
            return LeaseResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.gpu_conflict"});
        }
    }

    try
    {
        // 同時借用の全員が提出後に一件ずつ追加できる容量を、提出前に確保する
        slot.pending.reserve(slot.pending.size() + slot.activeReaders + (slot.hasActiveWriter ? 1 : 0) + 1);
        // Lease が生存する間は Slot の資源と共有状態を保持する
        auto lease = std::make_unique<Lease>(m_state, a_handle.index, slot.resource.get(), a_access);
        if (a_access == GpuResourceAccess::Read)
        {
            ++slot.activeReaders;
        }
        else
        {
            slot.hasActiveWriter = true;
        }
        return LeaseResult::success(std::move(lease));
    }
    catch (const std::bad_alloc&)
    {
        return LeaseResult::failure({ErrorCategory::PlatformFailure, "DX12GpuResourcePool.acquire.allocation"});
    }
}

/// @brief Lease を取得せず CPU 競合と提出済み GPU 参照の完了状態を調べる
Result<bool> DX12GpuResourcePool::can_acquire(GpuResourceHandle a_handle, GpuResourceAccess a_access) const
{
    if (a_access != GpuResourceAccess::Read && a_access != GpuResourceAccess::Write)
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.can_acquire.access"});
    }
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_handle))
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.can_acquire.handle"});
    }
    const auto &slot = m_state->slots[a_handle.index];
    bool isAvailable = !slot.hasActiveWriter && (a_access != GpuResourceAccess::Write || slot.activeReaders == 0);
    for (const auto &use : slot.pending)
    {
        // 完了点を非待機で確認し、今すぐ借用可能かだけを返す
        auto status = use.completion->completion_status();
        if (!status.has_value())
        {
            return Result<bool>::failure(*status.try_error());
        }
        if (!*status.try_value() && (a_access == GpuResourceAccess::Write || use.access == GpuResourceAccess::Write))
        {
            isAvailable = false;
        }
    }
    return Result<bool>::success(isAvailable);
}

/// @brief GPU 完了待機を Pool Mutex の外で行い、待機後の世代・停止・CPU 競合を再検証する
Result<gpuResourceLease> DX12GpuResourcePool::acquire_wait(GpuResourceHandle a_handle, GpuResourceAccess a_access)
{
    const auto state = m_state;
    for (;;)
    {
        // まず通常の借用を試し、GPU 競合だけを完了待ちへ切り替える
        auto leaseResult = acquire(a_handle, a_access);
        if (leaseResult.has_value() || leaseResult.try_error()->operation != "DX12GpuResourcePool.acquire.gpu_conflict")
        {
            return leaseResult;
        }
        std::shared_ptr<ICommandCompletion> pending;
        {
            std::lock_guard lock(state->mutex);
            // Resource の Pointer は待機区間へ持ち出さず、Completion の所有権だけを保持する
            if (state->isClosed || !state->is_current_locked(a_handle))
            {
                return Result<gpuResourceLease>::failure(
                    {ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire_wait.unavailable"});
            }
            auto& slot = state->slots[a_handle.index];
            if (slot.hasActiveWriter || (a_access == GpuResourceAccess::Write && slot.activeReaders != 0))
            {
                return Result<gpuResourceLease>::failure(
                    {ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.active_conflict"});
            }
            for (const auto& use : slot.pending)
            {
                if (a_access == GpuResourceAccess::Write || use.access == GpuResourceAccess::Write)
                {
                    pending = use.completion;
                    break;
                }
            }
        }
        if (!pending)
        {
            continue;
        }
        // 競合する GPU 完了点を Lock の外で待つ
        auto waitResult = pending->wait();
        if (!waitResult.has_value())
        {
            return Result<gpuResourceLease>::failure(*waitResult.try_error());
        }
        auto status = pending->completion_status();
        if (!status.has_value())
        {
            return Result<gpuResourceLease>::failure(std::move(*status.try_error()));
        }
        if (!*status.try_value())
        {
            return Result<gpuResourceLease>::failure(
                {ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire_wait.incomplete"});
        }
    }
}

/// @brief Handle を無効化し、借用と GPU 参照の両方が終わるまで実体を保つ
Result<void> DX12GpuResourcePool::retire(GpuResourceHandle a_handle)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_handle))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.retire.handle"});
    }
    State::Slot& slot = m_state->slots[a_handle.index];
    if (!slot.views.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.retire.live_views"});
    }
    // 完了確認が失敗したときに、退役を拒否した Handle の世代を進めない
    auto collected = State::collect_completed_uses_locked(slot);
    if (!collected.has_value())
    {
        return collected;
    }
    m_state->resourceNames.remove(slot.name);
    slot.isRetired = true;
    if (slot.generation < (std::numeric_limits<std::uint64_t>::max)())
    {
        ++slot.generation;
    }
    static_cast<void>(m_state->release_retired_slot_locked(a_handle.index));
    return Result<void>::success();
}

/// @brief 全 Slot の完了済み使用を除き、安全な破棄予約を回収する
Result<std::size_t> DX12GpuResourcePool::collect()
{
    std::lock_guard lock(m_state->mutex);
    std::size_t released = 0;
    std::optional<Error> firstError;
    for (std::size_t index = 0; index < m_state->slots.size(); ++index)
    {
        auto collected = State::collect_completed_uses_locked(m_state->slots[index]);
        if (!collected.has_value())
        {
            if (!firstError)
            {
                firstError.emplace(std::move(*collected.try_error()));
            }
            continue;
        }
        released += m_state->release_retired_slot_locked(static_cast<std::uint32_t>(index)) ? 1 : 0;
    }
    if (firstError)
    {
        return Result<std::size_t>::failure(std::move(*firstError));
    }
    return Result<std::size_t>::success(released);
}

/// @brief 新規利用を止め、GPU 完了を確認した後にすべての Resource を解放する
Result<void> DX12GpuResourcePool::shutdown()
{
    if (!m_state)
    {
        return Result<void>::success();
    }
    std::lock_guard lock(m_state->mutex);
    m_state->isClosed = true;
    // CPU Lease が残る場合は Pool の停止を拒否する
    for (const State::Slot& slot : m_state->slots)
    {
        if (slot.activeReaders != 0 || slot.hasActiveWriter)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.shutdown.active_lease"});
        }
    }
    for (State::Slot& slot : m_state->slots)
    {
        for (State::PendingUse& use : slot.pending)
        {
            // 最後の GPU 利用が終わるまで Native 資源を保持する
            auto result = use.completion->wait();
            if (!result.has_value())
            {
                return result;
            }
        }
    }
    auto released = m_state->release_all_views_locked();
    if (!released.has_value())
    {
        return released;
    }
    for (auto &slot : m_state->slots)
    {
        m_state->resourceNames.remove(slot.name);
    }
    m_state->slots.clear();
    m_state->freeSlots.clear();
    return Result<void>::success();
}

/// @brief 生成した Resource を再利用可能な Slot または新規 Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::insert_resource(std::unique_ptr<DX12GpuResource> a_resource,
                                                              bool a_isShaderReadable)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                   "DX12GpuResourcePool.insert_resource.closed"});
    }
    std::uint32_t index = 0;
    if (!m_state->freeSlots.empty())
    {
        index = m_state->freeSlots.back();
        m_state->freeSlots.pop_back();
    }
    else
    {
        if (m_state->slots.size() >= (std::numeric_limits<std::uint32_t>::max)())
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::Fatal,
                                                       "DX12GpuResourcePool.insert_resource.slot_exhausted"});
        }
        index = static_cast<std::uint32_t>(m_state->slots.size());
        try
        {
            // Lease の破棄中の push_back を無例外に保ち、容量は段階的に増やす
            const std::size_t required = m_state->slots.size() + 1;
            if (m_state->freeSlots.capacity() < required)
            {
                const std::size_t doubled = m_state->freeSlots.capacity() == 0
                                                ? 1
                                                : m_state->freeSlots.capacity() * 2;
                m_state->freeSlots.reserve(doubled > required ? doubled : required);
            }
            m_state->slots.emplace_back();
        }
        catch (const std::bad_alloc&)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::PlatformFailure,
                                                       "DX12GpuResourcePool.insert_resource.allocation"});
        }
    }
    State::Slot& slot = m_state->slots[index];
    slot.resource = std::move(a_resource);
    slot.isRetired = false;
    slot.isShaderReadable = a_isShaderReadable;
    return Result<GpuResourceHandle>::success({index, slot.generation, m_state->poolId});
}

/// @brief Group 内の一部だけが Pool に残らないよう Handle をまとめて登録する
Result<std::vector<GpuResourceHandle>> DX12GpuResourcePool::insert_resources(
    std::vector<std::unique_ptr<DX12GpuResource>> a_resources, std::span<const GpuTexture2DDesc> a_textures)
{
    using HandlesResult = Result<std::vector<GpuResourceHandle>>;
    if (!a_textures.empty() && a_textures.size() != a_resources.size())
    {
        return HandlesResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.insert_resources.count"});
    }
    std::vector<GpuResourceHandle> handles;
    try
    {
        handles.reserve(a_resources.size());
    }
    catch (const std::bad_alloc&)
    {
        return HandlesResult::failure({ErrorCategory::PlatformFailure,
                                       "DX12GpuResourcePool.insert_resources.allocation"});
    }
    for (auto& resource : a_resources)
    {
        // 一括生成した実体を順に Handle へ変換する
        const bool isShaderReadable = a_textures.empty() || a_textures[handles.size()].isShaderReadable;
        auto result = insert_resource(std::move(resource), isShaderReadable);
        if (!result.has_value())
        {
            const auto error = *result.try_error();
            // 途中で登録に失敗した場合は、既に登録した分も退役させる
            for (const auto handle : handles)
            {
                auto retireResult = retire(handle);
                if (!retireResult.has_value())
                {
                    return HandlesResult::failure(*retireResult.try_error());
                }
            }
            auto collectResult = collect();
            if (!collectResult.has_value())
            {
                return HandlesResult::failure(*collectResult.try_error());
            }
            return HandlesResult::failure(error);
        }
        handles.push_back(result.take_value());
    }
    return HandlesResult::success(std::move(handles));
}
} // namespace cue::dx12
