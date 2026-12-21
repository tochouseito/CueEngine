#pragma once

#include <cstddef>
#include <cstdint>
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

/// @brief 同じ Scene Snapshot から Camera と選択対象のガイドを作るための借用値
struct SceneViewDebugScene final
{
    const SceneDescriptor *scene = nullptr;
    std::span<const std::optional<std::size_t>> parents;
    std::string_view selectedObjectId;
    std::span<const std::string> secondarySelection{};
};

/// @brief 描画登録済み Geometry の Local Bounds と、クリック判定で使う読み取り専用の CPU Geometry
struct SceneViewMeshRange final
{
    math::float3 minimum;
    math::float3 maximum;
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = 0;
};

/// @brief 全ページと個々の ModelMesh の選択データを同じ CPU Geometry に結び付ける
struct SceneViewMeshBounds final
{
    std::string assetId;
    math::float3 minimum;
    math::float3 maximum;
    std::shared_ptr<const MeshData> mesh;
    std::vector<SceneViewMeshRange> modelMeshes;
};

/// @brief Scene と同じ親順序から、非均一 Scale と独立した回転を含む表示用の姿勢を作る
[[nodiscard]] std::optional<SceneViewDebugObject> scene_view_debug_object(
    const SceneDescriptor &a_scene, std::span<const std::optional<std::size_t>> a_parents, std::size_t a_index);

/// @brief 選択 ID の現在の姿勢を取得する。編集正本と Play の表示値の双方に利用する
[[nodiscard]] std::optional<SceneViewDebugObject> scene_view_selected_object(
    const SceneDescriptor &a_scene, std::span<const std::optional<std::size_t>> a_parents, std::string_view a_id);

/// @brief Camera Component を持つ Object から、表示とクリックが共有する視錐台の頂点を求める
[[nodiscard]] EditorSceneViewCameraMarker scene_view_camera_marker(const SceneViewDebugObject &a_camera,
                                                                    float a_aspect);

/// @brief Asset 登録時の CPU Geometry から Bounds を一度だけ計算する
[[nodiscard]] std::vector<SceneViewMeshBounds> collect_scene_view_bounds(std::span<const SceneMeshDesc> a_meshes);

/// @brief 編集 Camera の描画と ImGui の座標変換で同じ行列を使う
[[nodiscard]] std::optional<EditorSceneViewCamera> scene_view_debug_camera(const math::floatTransform &a_pose,
                                                                        float a_aspect);

/// @brief GPU の深度と画面勾配をクリック時の Camera で World 座標と面法線へ戻す
[[nodiscard]] std::optional<EditorSceneViewSurface> scene_pick_surface(
    const EditorSceneViewCamera &a_camera, const ScenePickQuery &a_query);

/// @brief Mesh に当たらない場合は Camera 候補を使う。nullopt は無効な描画入力
/// a_surface は Mesh の実際の三角形に当たった場合だけ設定し、背景やガイドでは空に戻す
[[nodiscard]] std::optional<std::string_view> pick_scene_view_object(
    const SceneRenderSnapshot &a_frame, const EditorSceneViewCamera &a_camera, math::float2 a_ndc,
    std::span<const SceneViewMeshBounds> a_bounds, std::string_view a_cameraFallbackId = {},
    std::optional<EditorSceneViewSurface> *a_surface = nullptr);

/// @brief 選択中の描画 Object、またはモデル親の唯一のスキン付き子孫を同じ Snapshot 内で特定する
[[nodiscard]] std::optional<std::size_t> find_scene_view_bone_object(const SceneRenderSnapshot &a_frame,
    const SceneViewDebugScene &a_scene, std::span<const SceneViewMeshBounds> a_bounds);

/// @brief 床、Camera の視錐台、光源の照射方向・範囲、選択 Object のガイドを同じ Frame へ加える
[[nodiscard]] Result<void> build_scene_view_debug(SceneRenderViews &a_views, const SceneRenderSnapshot &a_frame,
                                                 const SceneViewDebugScene &a_scene,
                                                 std::span<const SceneViewMeshBounds> a_bounds,
                                                 const math::float3 &a_cameraPosition, float a_aspect);
} // namespace cue
