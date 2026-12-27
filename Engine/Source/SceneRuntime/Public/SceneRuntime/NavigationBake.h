#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>
#include <Navigation/Navigation.h>

namespace cue
{
struct ModelResource;
struct SceneDescriptor;

using navigationModelLookup = std::function<Result<std::shared_ptr<const ModelResource>>(std::string_view)>;

/// @brief 指定部分の全 SubMesh を元の順番で取り出す。入力を呼出中だけ借用し、成功した三角形だけを共有する
[[nodiscard]] Result<std::shared_ptr<const NavigationTriangles>> navigation_model_triangles(
    const ModelResource &a_model, std::optional<std::uint32_t> a_modelMeshIndex = {});

/// @brief 組み込み Mesh も通常の Model と同じ形式に変換する。結果は入力の寿命に依存しない
[[nodiscard]] Result<std::shared_ptr<const NavigationTriangles>> navigation_builtin_triangles(
    std::string_view a_assetId);

/// @brief Sphere と Capsule をローカル三角形に変換する。円柱部分の長さが 0 なら球体として扱う
[[nodiscard]] Result<std::shared_ptr<const NavigationTriangles>> navigation_sphere_triangles(float a_radius,
                                                                                             float a_halfHeight = 0.0f);

/// @brief 物理形状のローカルオフセットを親の回転とスケール込みで適用する
[[nodiscard]] inline math::float4x4 navigation_collider_matrix(const math::float4x4 &a_world,
                                                               math::float3 a_offset) noexcept
{
    math::float4x4 shift;
    shift.values[3] = {a_offset.x, a_offset.y, a_offset.z, 1.0f};
    return shift * a_world;
}

/// @brief 指定グループの有効な形状を親の変換と合わせて収集する。欠落した形状を黙って除外しない
/// Scene と照会関数は呼出中だけ借用し、照会は呼出側の Thread で直列に行う。入力の変更や再入は不可
[[nodiscard]] Result<std::vector<NavigationGeometry>> collect_navigation_geometry(
    const SceneDescriptor &a_scene, std::uint32_t a_group, const navigationModelLookup &a_lookup = {});

/// @brief Scene 順に最初の有効な Agent を選び、指定グループのプレビューと Bake で同じ体格を使う
[[nodiscard]] NavigationSettings navigation_bake_profile(const SceneDescriptor &a_scene,
                                                         std::optional<std::uint32_t> a_group = {}) noexcept;

/// @brief 有効な先頭 Agent の体格とグループで Bake し、Agent がなければ最初の床と既定体格で生成する
/// Scene 編集の Owner Thread で呼び、成功時にのみ所有文字列を返す。呼出中は Scene と照会元を変更しない
[[nodiscard]] Result<std::string> bake_scene_navigation(const SceneDescriptor &a_scene,
                                                        const navigationModelLookup &a_lookup = {});
} // namespace cue
