#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>
#include <RHI/Command.h>
#include <RHI/GpuResource.h>

namespace cue
{
/// @brief Pool と Slot の世代を識別する非所有 Handle
struct GpuResourceHandle final
{
    // Pool 内で資源を所有する Slot の位置
    std::uint32_t index = 0;
    // 同じ Slot に再生成された別資源を区別する世代
    std::uint64_t generation = 0;
    // 異なる Pool の Handle の混用を拒否する識別子
    std::uint64_t poolId = 0;

    /// @brief 初期値のままの Handle か判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return generation != 0 && poolId != 0;
    }
};

/// @brief 所有 Resource の世代と Pool 内で再利用しない View ID を組にした非所有 Handle
struct GpuViewHandle final
{
    GpuResourceHandle resource;
    GpuViewType type = GpuViewType::ShaderResource;
    std::uint64_t viewId = 0;

    /// @brief 初期値を除外する。現在も有効かは Pool が検証する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return resource.is_valid() && viewId != 0;
    }
};

/// @brief Resource の GPU 利用中に要求する共有方法
enum class GpuResourceAccess
{
    Read,
    Write,
};

/// @brief Pool の Resource を短期間借用し、GPU 提出の完了点を登録する契約
///
/// Lease は呼出側が所有する。同じ Lease の操作は直列化し、最後の GPU 提出後に破棄する
class IGpuResourceLease
{
public:
    /// @brief 借用を返却し、登録済み GPU 作業が終わるまで Resource を Pool に残す
    virtual ~IGpuResourceLease() = default;

    IGpuResourceLease(const IGpuResourceLease&) = delete;
    IGpuResourceLease& operator=(const IGpuResourceLease&) = delete;

    /// @brief Lease の生存中だけ Resource を非所有で返す
    [[nodiscard]] virtual IGpuResource* resource() const noexcept = 0;

    /// @brief 提出済み GPU 作業の完了点を一度だけ登録する
    ///
    /// 同一提出が複数 Resource を使う場合は Completion を共有する
    /// 登録成功まで Lease を返却しない。失敗時は借用状態を維持する
    [[nodiscard]] virtual Result<void> mark_submitted(std::shared_ptr<ICommandCompletion> a_completion) = 0;

protected:
    /// @brief Backend 固有の借用経路だけが基底契約を構築する
    IGpuResourceLease() = default;
};

/// @brief Pool の共有状態を保持し、破棄時に借用を自動返却する
using gpuResourceLease = std::unique_ptr<IGpuResourceLease>;

/// @brief Resource の所有、世代付き参照、GPU 完了後の破棄を管理する契約
///
/// Pool は Backend が所有する。公開操作は直列化され、取得した Lease は Pool 停止後も Resource を維持する
class IGpuResourcePool
{
public:
    /// @brief 派生 Pool を基底 Pointer から安全に破棄する
    virtual ~IGpuResourcePool() = default;

    IGpuResourcePool(const IGpuResourcePool&) = delete;
    IGpuResourcePool& operator=(const IGpuResourcePool&) = delete;

    /// @brief Resource を名前と Frame 枠で登録する。単体は枠 0、同じ Handle や同じ名前と枠の重複は禁止する
    [[nodiscard]] virtual Result<void> register_resource_name(GpuResourceHandle a_handle, std::string_view a_name,
                                                              std::uint32_t a_frameIndex = 0) = 0;

    /// @brief 未退役の Handle を取得する。利用時は acquire で改めて世代と GPU 完了を確認する
    [[nodiscard]] virtual Result<GpuResourceHandle> find_resource(std::string_view a_name,
                                                                  std::uint32_t a_frameIndex = 0) const = 0;

    /// @brief View を Resource とは独立した名前と Frame 枠で登録し、返却成功時に登録を外す
    [[nodiscard]] virtual Result<void> register_view_name(GpuViewHandle a_handle, std::string_view a_name,
                                                          std::uint32_t a_frameIndex = 0) = 0;

    /// @brief 指定した枠の View だけを返す。別の枠には代替しない
    [[nodiscard]] virtual Result<GpuViewHandle> find_view(std::string_view a_name,
                                                          std::uint32_t a_frameIndex = 0) const = 0;

    /// @brief Buffer を一意所有し、その世代付き Handle を返す
    [[nodiscard]] virtual Result<GpuResourceHandle> create_buffer(GpuBufferDesc a_desc) = 0;

    /// @brief 所有 Buffer の範囲と用途を検証し、成功時だけ CBV / SRV / UAV を公開する
    [[nodiscard]] virtual Result<GpuViewHandle> create_buffer_view(GpuResourceHandle a_resource,
                                                                  GpuBufferViewDesc a_desc) = 0;

    /// @brief Texture の形式を引き継いで View を作る。書き込み用の省略 Mip 数は 1 とする
    [[nodiscard]] virtual Result<GpuViewHandle> create_texture_view(GpuResourceHandle a_resource, GpuViewType a_type,
                                                                   GpuTextureRange a_range = {}) = 0;

    /// @brief 所有 Resource の借用中、GPU 利用中、完了確認失敗時は View を維持して返却を拒否する
    /// 利用者は記録中に所有 Resource を借り、提出後に同じ Lease へ完了点を登録する
    [[nodiscard]] virtual Result<void> release_view(GpuViewHandle a_view) = 0;

    /// @brief 一次元 Texture とその配列を転送完了後も世代付き Handle で管理する
    [[nodiscard]] virtual Result<GpuResourceHandle> create_texture1d(GpuTexture1DDesc a_desc) = 0;

    /// @brief Volume を専用の世代付き Handle で管理する
    [[nodiscard]] virtual Result<GpuResourceHandle> create_texture3d(GpuTexture3DDesc a_desc) = 0;

    /// @brief Default Heap の Texture を一意所有し、その Handle を返す
    [[nodiscard]] virtual Result<GpuResourceHandle> create_texture2d(GpuTexture2DDesc a_desc) = 0;

    /// @brief FrameGraph 用 Buffer を Placed Heap に重複なしで配置する
    ///
    /// Default 用途だけを受け付ける。常駐 Buffer は create_buffer を使う
    [[nodiscard]] virtual Result<GpuResourceHandle> create_transient_buffer(GpuBufferDesc a_desc) = 0;

    /// @brief FrameGraph 用 Texture を Placed Heap に重複なしで配置する
    ///
    /// 使用期間の共有と Aliasing Barrier は後続の FrameGraph が決める
    [[nodiscard]] virtual Result<GpuResourceHandle> create_transient_texture2d(GpuTexture2DDesc a_desc) = 0;

    /// @brief 非重複の使用期間を持つ Buffer 群を同じ Placed 領域に作る
    ///
    /// 呼出側が使用順と Aliasing Barrier を管理する。失敗時は一つも公開しない
    [[nodiscard]] virtual Result<std::vector<GpuResourceHandle>> create_alias_buffers(
        std::span<const GpuBufferDesc> a_descs) = 0;

    /// @brief 非重複の使用期間を持つ Texture 群を同じ Placed 領域に作る
    ///
    /// 呼出側が使用順と Aliasing Barrier を管理する。失敗時は一つも公開しない
    [[nodiscard]] virtual Result<std::vector<GpuResourceHandle>> create_alias_texture2ds(
        std::span<const GpuTexture2DDesc> a_descs) = 0;

    /// @brief GPU の読み取り共有または書き込み排他の Lease を借りる
    ///
    /// 競合中は待たずに InvalidState を返す。CPU 記録と GPU State 遷移は呼出側が管理する
    [[nodiscard]] virtual Result<gpuResourceLease> acquire(GpuResourceHandle a_handle,
                                                            GpuResourceAccess a_access) = 0;

    /// @brief CPU / GPU の競合を待たずに確認する。予約は行わず、取得までの操作を呼出側が直列化する
    /// 未対応 Pool は失敗を返し、Main が知らない GPU 待機へ進むことを防ぐ
    [[nodiscard]] virtual Result<bool> can_acquire(GpuResourceHandle, GpuResourceAccess) const
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "GpuResourcePool.can_acquire.unsupported"});
    }

    /// @brief GPU 利用との競合だけを完了待機し、Default の更新と Upload の CPU 上書きを安全にする
    ///
    /// CPU の active Lease 競合は待たずに拒否する。待機中の退役・停止・世代変更は再検証する
    /// Queue 依存や Resource State 遷移は呼出側が管理する。未対応実装は従来の非待機借用を使う
    [[nodiscard]] virtual Result<gpuResourceLease> acquire_wait(GpuResourceHandle a_handle,
                                                               GpuResourceAccess a_access)
    {
        return acquire(a_handle, a_access);
    }

    /// @brief 成功時に Handle を無効化し、全 Lease と GPU 利用の完了後に実体を破棄する
    /// View が残る場合や完了確認に失敗した場合は Handle を維持し、GPU 参照を保持する
    [[nodiscard]] virtual Result<void> retire(GpuResourceHandle a_handle) = 0;

    /// @brief 完了済み GPU 作業と破棄予約を非待機で回収し、解放した Resource 数を返す
    /// 完了確認の Error があっても安全に解放できる Slot を回収し、最初の Error を返す
    [[nodiscard]] virtual Result<std::size_t> collect() = 0;

    /// @brief 新規操作を止め、借用がなければ全 GPU 作業の完了後に Resource を破棄する
    ///
    /// 借用中なら InvalidState を返し、Lease 側へ寿命を引き継ぐ。再呼出し可能
    [[nodiscard]] virtual Result<void> shutdown() = 0;

protected:
    /// @brief 具体 Pool の生成経路だけが基底契約を構築する
    IGpuResourcePool() = default;
};
} // namespace cue
