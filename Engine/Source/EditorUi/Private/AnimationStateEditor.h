#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <EditorUi/EditorUi.h>
#include <RenderData/AnimationController.h>
#include <Runtime/Components/MeshRendererComponent.h>

namespace cue
{
/// @brief 移動グラフと共有 Controller の試験再生を行い、World・Scene・ゲームの時計を進めない
class AnimationStateEditor final
{
  public:
    /// @brief 選択した Model のノードを編集する。Play 中は Snapshot の状態だけを表示する
    void draw(const SceneDocument &a_document, const EditorUiContext &a_context, bool &a_visible,
              std::vector<EditorAction> &a_actions);

    /// @brief 非表示の Panel による姿勢の上書きを防ぐ
    [[nodiscard]] bool has_preview() const noexcept { return m_hasPreview; }

    /// @brief 対象の Object ID と Model ID が一致する場合だけ試験姿勢を反映する
    void apply(SceneRenderSnapshot &a_snapshot) const noexcept;

  private:
    /// @brief 共有定義は適用時だけ置き換え、編集中のパラメーター入力は試験用の実体へ送る
    void draw_controller(const SceneDocument &a_document, const SceneObjectDescriptor &a_object,
                         const EditorUiContext &a_context, const AnimationPlaybackFrame *a_live,
                         std::vector<EditorAction> &a_actions);

    MeshRendererComponent m_player;
    std::string m_objectId;
    std::optional<AnimationLocomotion> m_graph;
    std::optional<AnimationPlayback> m_playback;
    std::shared_ptr<const AnimationController> m_source;
    std::shared_ptr<const AnimationController> m_previewController;
    AnimationController m_draft;
    std::size_t m_selected = 0;
    float m_speed = 0.0f;
    bool m_paused = false;
    bool m_hasPreview = false;
};
} // namespace cue
