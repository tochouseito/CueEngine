#pragma once

#include <memory>
#include <span>
#include <vector>

#include <Foundation/Result.h>
#include <RHI/GpuResourcePool.h>

namespace cue::dx12
{
class DX12RenderDevice;
class DX12GpuResource;
class DX12PlacedResourceAllocator;

/// @brief DX12 Resource の Slot と GPU 完了点を共有状態で所有する
///
/// 生成、借用、回収、停止は複数 Thread から呼べる。Lease と Native Resource の利用は呼出側で同期する
class DX12GpuResourcePool final : public IGpuResourcePool
{
    struct CreateToken final
    {
    };

    struct State;
    class Lease;

public:
    /// @brief create の内部でのみ未生成状態を構築する
    explicit DX12GpuResourcePool(CreateToken) noexcept;

    /// @brief Device を保持する空の Pool を作る
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResourcePool>> create(DX12RenderDevice& a_device);

    /// @brief 未停止の Pool を停止し、残る Lease に Resource の寿命を引き継ぐ
    ~DX12GpuResourcePool() override;

    DX12GpuResourcePool(const DX12GpuResourcePool&) = delete;
    DX12GpuResourcePool& operator=(const DX12GpuResourcePool&) = delete;

    /// @brief Buffer を生成し、失敗時は Slot 状態を変更しない
    [[nodiscard]] Result<GpuResourceHandle> create_buffer(GpuBufferDesc a_desc) override;

    /// @brief 一次元 Texture を生成し、失敗時は Slot 状態を変更しない
    [[nodiscard]] Result<GpuResourceHandle> create_texture1d(GpuTexture1DDesc a_desc) override;

    /// @brief 三次元 Texture を生成し、失敗時は Slot 状態を変更しない
    [[nodiscard]] Result<GpuResourceHandle> create_texture3d(GpuTexture3DDesc a_desc) override;

    /// @brief Texture を生成し、失敗時は Slot 状態を変更しない
    [[nodiscard]] Result<GpuResourceHandle> create_texture2d(GpuTexture2DDesc a_desc) override;

    /// @brief Default Buffer を Placed Heap の占有領域に生成する
    [[nodiscard]] Result<GpuResourceHandle> create_transient_buffer(GpuBufferDesc a_desc) override;

    /// @brief Texture を Placed Heap の占有領域に生成する
    [[nodiscard]] Result<GpuResourceHandle> create_transient_texture2d(GpuTexture2DDesc a_desc) override;

    /// @brief 非重複寿命の Buffer 群を同じ Heap 領域へ配置する
    [[nodiscard]] Result<std::vector<GpuResourceHandle>> create_alias_buffers(
        std::span<const GpuBufferDesc> a_descs) override;

    /// @brief 非重複寿命の Texture 群を同じ Heap 領域へ配置する
    [[nodiscard]] Result<std::vector<GpuResourceHandle>> create_alias_texture2ds(
        std::span<const GpuTexture2DDesc> a_descs) override;

    /// @brief 現世代の Resource を競合しない Access で借りる
    [[nodiscard]] Result<gpuResourceLease> acquire(GpuResourceHandle a_handle, GpuResourceAccess a_access) override;

    /// @brief 世代と競合する GPU 完了点を非待機で検証する。取得まで Pool 操作を直列化する
    [[nodiscard]] Result<bool> can_acquire(GpuResourceHandle a_handle, GpuResourceAccess a_access) const override;

    /// @brief active CPU Lease は拒否し、競合する GPU 利用の完了後に世代を再検証して借用する
    [[nodiscard]] Result<gpuResourceLease> acquire_wait(GpuResourceHandle a_handle,
                                                       GpuResourceAccess a_access) override;

    /// @brief 古い Handle を拒否し、有効な Resource の破棄を予約する
    [[nodiscard]] Result<void> retire(GpuResourceHandle a_handle) override;

    /// @brief GPU 完了済みの破棄予約を解放する
    [[nodiscard]] Result<std::size_t> collect() override;

    /// @brief 未返却 Lease がなければ全 Completion を待って Resource を解放する
    [[nodiscard]] Result<void> shutdown() override;

private:
    /// @brief 次元に依存しない生成前の停止確認と生成後の登録を行う
    template <class Factory> [[nodiscard]] Result<GpuResourceHandle> create_texture(Factory a_factory);

    /// @brief 生成済み Resource を空き Slot に収めて Handle を作る
    [[nodiscard]] Result<GpuResourceHandle> insert_resource(std::unique_ptr<DX12GpuResource> a_resource);

    /// @brief Group の登録途中で失敗した場合は挿入済み Handle を退役させる
    [[nodiscard]] Result<std::vector<GpuResourceHandle>> insert_resources(
        std::vector<std::unique_ptr<DX12GpuResource>> a_resources);

    std::shared_ptr<State> m_state;
    std::unique_ptr<DX12PlacedResourceAllocator> m_placedAllocator;
};
} // namespace cue::dx12
