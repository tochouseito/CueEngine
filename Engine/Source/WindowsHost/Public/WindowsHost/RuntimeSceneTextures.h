#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <SceneRender/SceneRenderer.h>

namespace cue
{
class ResourceManager;

/// @brief 追加 Scene が保持する画像を借用し、描画世代に必要な所有参照を返す
using sceneSpriteResolver = std::function<std::shared_ptr<const TextureResource>(std::string_view)>;

/// @brief Object の Texture 上書きを、Copy 完了済みの Material ID として採用する
/// 製品と Play の描画準備を行う Owner Thread で直列に使う。Renderer と Material は呼出中だけ借用する
class RuntimeSceneTextures final
{
    /// @brief 元の Base Color を維持し、同じ Material と Texture の組合せを描画で共有する
    struct Material final
    {
        std::string baseId;
        std::shared_ptr<const TextureResource> texture;

        /// @brief 描画へ公開済みの Texture 世代と同じか判定する
        bool operator==(const Material &) const = default;
    };
    using materials = std::map<std::string, Material, std::less<>>;

  public:
    /// @brief Scene の描画世代を入れ替え、以前の Texture 上書きを次の Frame で組み直す
    /// 既存の非同期転送が残る間は旧世代を保ち、呼出側が次の更新境界で再試行する
    [[nodiscard]] Result<void> replace_scene_assets(ISceneRenderer &a_renderer, std::span<const SceneMeshDesc> a_meshes,
                                                    std::span<const SceneMaterialDesc> a_materials, bool a_isUnloading);
    /// @brief 既存の Texture 上書きの完了を確認してから Scene の非同期準備を始める
    [[nodiscard]] Result<void> begin_scene_assets(ISceneRenderer &a_renderer, std::span<const SceneMeshDesc> a_meshes,
                                                 std::span<const SceneMaterialDesc> a_materials, JobSystem *a_jobs);
    /// @brief CPU 準備と Copy の完了を照会し、非同期で確定した予算超過も記録する
    [[nodiscard]] Result<bool> poll_scene_assets(ISceneRenderer &a_renderer);
    /// @brief World 実体化後に準備済み世代を採用し、次 Frame で Texture 上書きを見直す
    [[nodiscard]] Result<void> commit_scene_assets(ISceneRenderer &a_renderer);
    /// @brief 描画中の上書きを維持し、候補の Copy 完了は後続 Frame で回収する
    void cancel_scene_assets(ISceneRenderer &a_renderer) noexcept;
    /// @brief Fence を待たず更新し、この Frame で上書きを採用した Object があるか返す
    /// 完了前の Object は元の Material を使用し、既に提出した Frame は旧世代を保持する
    /// Sprite の解決先は呼出中だけ借用する。失敗した Snapshot は公開しない
    [[nodiscard]] Result<bool> prepare_frame(ISceneRenderer &a_renderer, std::span<const SceneMaterialDesc> a_base,
                                             SceneRenderSnapshot &a_snapshot, JobSystem *a_jobs,
                                             ResourceManager *a_resources = nullptr,
                                             const sceneSpriteResolver &a_resolveSprite = {});
    /// @brief Scene の登録と、状態が変化した Texture 上書きで発生した予算超過回数を返す
    [[nodiscard]] std::uint64_t budget_rejections() const noexcept { return m_budgetRejections; }

  private:
    /// @brief Texture 上書きが完了していれば採用し、次の更新を開始できることを返す
    [[nodiscard]] Result<bool> poll_override(ISceneRenderer &a_renderer);
    /// @brief 描画候補を起動時の Material へ重ね、Copy Queue での更新を開始する
    [[nodiscard]] Result<void> begin_update(ISceneRenderer &a_renderer, std::span<const SceneMaterialDesc> a_base,
                                            const materials &a_desired, JobSystem *a_jobs);
    materials m_active;
    std::optional<materials> m_pending;
    // 登録世代が替わるまで超過した組合せを CPU 資源の所有なしで照合する
    std::vector<std::string> m_rejectedIds;
    // 同じ欠落画像を表示し続ける間は再読込も警告も繰り返さない
    std::set<std::string, std::less<>> m_missingUiImages;
    std::uint64_t m_budgetRejections = 0;
    bool m_isScenePreparing = false;
    bool m_isSceneDiscarding = false;
    bool m_willRetryScene = false;
};
} // namespace cue
