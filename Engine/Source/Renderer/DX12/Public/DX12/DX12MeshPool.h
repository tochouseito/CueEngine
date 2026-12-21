#pragma once

#include <cstdint>
#include <memory>

#include <RHI/MeshPool.h>

namespace cue::dx12
{
class DX12RenderDevice;
struct DX12PreparedMeshUpload;

/// @brief 属性別 Committed Buffer を Page 単位で所有し、Copy Queue で静的 Mesh を転送する
/// 生成元 Device / CommandPool / QueuePool は shutdown まで呼出側が生存させる
/// 空き領域があっても CPU / GPU 読取り中の Page は更新せず、別 Page を使う
class DX12MeshPool final : public IMeshPool
{
    struct State;
    struct Lease;
    struct CreateToken final
    {
    };

  public:
    /// @brief Factory 内でのみ空の Pool を構築する
    explicit DX12MeshPool(CreateToken) noexcept;
    /// @brief Page 容量を検証し、まだ GPU Buffer を確保しない Pool を作る
    [[nodiscard]] static Result<std::unique_ptr<DX12MeshPool>> create(DX12RenderDevice &a_device,
                                                                      ICommandPool &a_commands, IQueuePool &a_queues,
                                                                      const MeshPoolConfig &a_config = {});
    /// @brief 停止を試み、残る Lease に GPU 完了までの所有を引き継ぐ
    ~DX12MeshPool() override;
    /// @brief 不変 Geometry を転送し、完了確認前の Handle を返す
    [[nodiscard]] Result<MeshHandle> upload(const MeshUploadView &a_mesh) override;
    /// @brief 描画に公開済みの Page を避け、同じ未公開世代の転送先を再利用する
    [[nodiscard]] Result<MeshHandle> upload_unpublished(const MeshUploadView &a_mesh);
    /// @brief 準備済みの転送元を所有し、公開済み Page を避けて Copy Queue に提出する
    [[nodiscard]] Result<MeshHandle> upload_unpublished(DX12PreparedMeshUpload a_upload);
    /// @brief Scene の公開時に、以後の非同期転送が既存の描画を止めないよう Page を保護する
    void publish_upload_pages();
    /// @brief Fence による公開可否を確認する
    [[nodiscard]] Result<MeshStatus> status(MeshHandle a_handle) override;
    /// @brief 指定 Mesh と同 Page の転送完了を明示的に待つ
    [[nodiscard]] Result<void> wait_ready(MeshHandle a_handle) override;
    /// @brief Ready の Mesh と Page を読み取り借用する
    [[nodiscard]] Result<meshLease> acquire(MeshHandle a_handle) override;
    /// @brief 新規の Handle 利用を止める
    [[nodiscard]] Result<void> retire(MeshHandle a_handle) override;
    /// @brief 完了済み転送と退役 Mesh の領域を回収する
    [[nodiscard]] Result<std::size_t> collect() override;
    /// @brief 完了済みの退役 Mesh を回収する。退役待ちがなければ走査しない
    [[nodiscard]] Result<std::size_t> collect_retired();
    /// @brief 稼働中に Pool へ戻した Mesh 領域の累計を返す
    [[nodiscard]] std::uint64_t reclaimed_range_count() const;
    /// @brief 入口を閉じ、借用がなければ全 GPU 参照を待って解放する
    [[nodiscard]] Result<void> shutdown() override;

  private:
    /// @brief 呼出側で転送元を準備してから、Page の確定と Copy を行う
    [[nodiscard]] Result<MeshHandle> upload(const MeshUploadView &a_mesh, bool a_preservePublishedPages);
    /// @brief Copy 提出が成功するまで Mesh の範囲と Handle を公開しない
    [[nodiscard]] Result<MeshHandle> submit_upload(DX12PreparedMeshUpload a_upload, bool a_preservePublishedPages);
    /// @brief 毎 Frame の退役確認と明示的な回収で同じ寿命判定を使う
    [[nodiscard]] Result<std::size_t> collect_pending(bool a_retiredOnly);

    std::shared_ptr<State> m_state;
};
} // namespace cue::dx12
