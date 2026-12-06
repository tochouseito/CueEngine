#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <EditorUi/EditorUi.h>
#include <Math/Vector2.h>
#include <Scene/Scene.h>
#include <SceneRender/SceneRenderer.h>

namespace cue
{
/// @brief Scene View の一時的な Object 表示値。文字列の借用は次の Document 変更まで
struct SceneViewDebugObject final
{
    EditorSceneViewSelection selection;
    const SceneObjectDescriptor *object = nullptr;
};

/// @brief 描画登録済み Geometry の Local Bounds と、クリック判定で使う読み取り専用の CPU Geometry
struct SceneViewMeshBounds final
{
    std::string assetId;
    math::float3 minimum;
    math::float3 maximum;
    std::shared_ptr<const MeshData> mesh;
};

/// @brief Scene と同じ親順序から、非均一 Scale と独立した回転を含む表示用の姿勢を作る
[[nodiscard]] std::optional<SceneViewDebugObject> scene_view_debug_object(
    const SceneDescriptor &a_scene, std::span<const std::optional<std::size_t>> a_parents, std::size_t a_index);

/// @brief 選択 ID の現在の姿勢を取得する。編集正本と Play の表示値の双方に利用する
[[nodiscard]] std::optional<SceneViewDebugObject> scene_view_selected_object(
    const SceneDescriptor &a_scene, std::span<const std::optional<std::size_t>> a_parents, std::string_view a_id);

/// @brief Asset 登録時の CPU Geometry から Bounds を一度だけ計算する
[[nodiscard]] std::vector<SceneViewMeshBounds> collect_scene_view_bounds(std::span<const SceneMeshDesc> a_meshes);

/// @brief 編集 Camera の描画と ImGui の座標変換で同じ行列を使う
[[nodiscard]] std::optional<EditorSceneViewCamera> scene_view_debug_camera(const math::floatTransform &a_pose,
                                                                        float a_aspect);

/// @brief クリック位置の手前に見える Mesh の ID を返す。空の ID は背景、nullopt は無効な描画入力
[[nodiscard]] std::optional<std::string_view> pick_scene_view_object(
    const SceneRenderSnapshot &a_frame, const EditorSceneViewCamera &a_camera, math::float2 a_ndc,
    std::span<const SceneViewMeshBounds> a_bounds);

/// @brief 編集 Camera の近傍に床と軸を描き、選択 Object のガイドと輪郭対象を同じ Frame へ加える
[[nodiscard]] Result<void> build_scene_view_debug(SceneRenderViews &a_views, const SceneRenderSnapshot &a_frame,
                                                 const std::optional<SceneViewDebugObject> &a_selected,
                                                 std::span<const SceneViewMeshBounds> a_bounds,
                                                 const math::float3 &a_cameraPosition, float a_aspect);
} // namespace cue
