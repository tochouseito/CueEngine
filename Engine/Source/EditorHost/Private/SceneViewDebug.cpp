#include "SceneViewDebug.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <new>
#include <utility>
#include <vector>

#include <Assets/BuiltinMesh.h>
#include <Assets/MeshData.h>
#include <Math/Projection.h>
#include <Math/Scalar.h>

namespace cue
{
namespace
{
constexpr math::float4 k_xColor{0.94f, 0.25f, 0.24f, 1};
constexpr math::float4 k_yColor{0.30f, 0.82f, 0.34f, 1};
constexpr math::float4 k_zColor{0.28f, 0.55f, 1.0f, 1};
constexpr math::float4 k_selectionColor{1.0f, 0.62f, 0.17f, 1};
constexpr math::float4 k_boundsColor{0.35f, 0.82f, 1.0f, 1};
constexpr math::float4 k_cameraColor{0.45f, 0.79f, 1.0f, 1};
constexpr math::float4 k_directionalLightColor{0.96f, 0.74f, 0.27f, 0.9f};
constexpr math::float4 k_selectedDirectionalLightColor{1.0f, 0.93f, 0.50f, 1.0f};
constexpr math::float4 k_colliderColor{0.55f, 1.0f, 0.21f, 1};
constexpr math::float4 k_triggerColor{1.0f, 0.38f, 0.85f, 1};
constexpr math::float3 k_cubeMin{-0.5f, -0.5f, -0.5f};
constexpr math::float3 k_cubeMax{0.5f, 0.5f, 0.5f};
constexpr std::array<std::pair<std::size_t, std::size_t>, 12> k_boxEdges = {{
    {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
}};
constexpr std::size_t k_frustumLineCount = k_boxEdges.size() + 4;
constexpr std::size_t k_directionalLightLineCount = 5;
constexpr std::size_t k_spotLightRingSegments = 16;
constexpr std::size_t k_spotLightSpokes = 4;
constexpr std::size_t k_spotLightLineCount = 1 + k_spotLightRingSegments * 2 + k_spotLightSpokes;
constexpr float k_cameraPreviewDepth = 5.0f;

/// @brief 異常な Overlay 値だけを除き、Scene の描画入力を無効にしない
void add_line(std::vector<SceneDebugLine> &a_lines, math::float3 a_start, math::float3 a_end, math::float4 a_color)
{
    if (math::is_finite(a_start) && math::is_finite(a_end))
    {
        a_lines.push_back({a_start, a_end, a_color});
    }
}

/// @brief 画面の手前で不足しないよう、編集 Camera を中心に必要な固定数の目盛りを作る
void add_grid(std::vector<SceneDebugLine> &a_lines, const math::float3 &a_camera)
{
    constexpr int k_extent = 50;
    constexpr int k_majorStep = 10;
    constexpr math::float4 k_minorColor{0.23f, 0.26f, 0.29f, 0.55f};
    constexpr math::float4 k_majorColor{0.38f, 0.42f, 0.47f, 0.75f};
    const float centerX = std::floor(a_camera.x / k_majorStep) * k_majorStep;
    const float centerZ = std::floor(a_camera.z / k_majorStep) * k_majorStep;
    for (int offset = -k_extent; offset <= k_extent; ++offset)
    {
        const float x = centerX + static_cast<float>(offset);
        const float z = centerZ + static_cast<float>(offset);
        const auto color = offset % k_majorStep == 0 ? k_majorColor : k_minorColor;
        add_line(a_lines, {centerX - k_extent, 0, z}, {centerX + k_extent, 0, z}, z == 0 ? k_xColor : color);
        add_line(a_lines, {x, 0, centerZ - k_extent}, {x, 0, centerZ + k_extent}, x == 0 ? k_zColor : color);
    }
    add_line(a_lines, {}, {0, 3, 0}, k_yColor);
}

/// @brief 行列の平行移動を、Camera と同じワールド空間の位置として取得する
[[nodiscard]] math::float3 position_of(const math::float4x4 &a_matrix) noexcept
{
    return {a_matrix.values[3][0], a_matrix.values[3][1], a_matrix.values[3][2]};
}

/// @brief 非均一 Scale があっても、軸の長さを視点との距離に合わせて正規化する
void add_axes(std::vector<SceneDebugLine> &a_lines, const EditorSceneViewSelection &a_selected,
              const math::float3 &a_camera)
{
    const auto origin = position_of(a_selected.world);
    const float length = std::clamp(math::length(origin - a_camera) * 0.13f, 0.25f, 5.0f);
    constexpr std::array directions = {math::float3{1, 0, 0}, math::float3{0, 1, 0}, math::float3{0, 0, 1}};
    constexpr std::array colors = {k_xColor, k_yColor, k_zColor};
    for (std::size_t index = 0; index < directions.size(); ++index)
    {
        auto axis = math::rotate(a_selected.worldRotation, directions[index]);
        if (const auto *value = axis.try_value())
        {
            add_line(a_lines, origin, origin + *value * length, colors[index]);
        }
    }
}

/// @brief 8 頂点の Local 箱を変換し、境界や視錐台を共通の 12 本の線で描く
void add_box(std::vector<SceneDebugLine> &a_lines, const std::array<math::float3, 8> &a_local,
             const math::float4x4 &a_world, math::float4 a_color)
{
    std::array<math::float3, 8> world;
    for (std::size_t index = 0; index < world.size(); ++index)
    {
        auto point = math::transform_point(a_local[index], a_world);
        if (!point.has_value())
        {
            return;
        }
        world[index] = point.take_value();
    }
    for (const auto &[start, end] : k_boxEdges)
    {
        add_line(a_lines, world[start], world[end], a_color);
    }
}

/// @brief Near と Far の枠をつなぎ、Near の四隅を原点まで伸ばして Camera の向きを示す
void add_frustum(std::vector<SceneDebugLine> &a_lines, const EditorSceneViewCameraMarker &a_marker,
                 math::float4 a_color)
{
    if (!a_marker.frustumCorners)
    {
        return;
    }
    const auto &corners = *a_marker.frustumCorners;
    for (const auto &[start, end] : k_boxEdges)
    {
        add_line(a_lines, corners[start], corners[end], a_color);
    }
    for (const auto &corner : std::span{corners}.first<4>())
    {
        add_line(a_lines, a_marker.position, corner, a_color);
    }
}

/// @brief 親子同期後の回転から照射方向を示し、拡縮が矢印の方向や形に混ざらないようにする
void add_directional_light_arrow(std::vector<SceneDebugLine> &a_lines, const EditorSceneViewSelection &a_light,
                                 const math::float3 &a_camera, math::float4 a_color)
{
    const auto rotation = math::rotation_matrix(a_light.worldRotation);
    if (!rotation.has_value())
    {
        return;
    }
    const auto &axes = rotation.try_value()->values;
    const auto origin = position_of(a_light.world);
    const float length = std::clamp(math::length(origin - a_camera) * 0.20f, 0.5f, 10.0f);
    // Runtime と同じ Local -Z を、光が進む向きとして使う
    const math::float3 direction{-axes[2][0], -axes[2][1], -axes[2][2]};
    const auto tip = origin + direction * length;
    const auto headBase = tip - direction * (length * 0.27f);
    add_line(a_lines, origin, tip, a_color);
    // 二つの面へ先端の羽を置き、横から見ても矢印の向きが分かるようにする
    for (const auto &axis : std::span{axes}.first<2>())
    {
        const auto wing = math::float3{axis[0], axis[1], axis[2]} * (length * 0.13f);
        add_line(a_lines, headBase + wing, tip, a_color);
        add_line(a_lines, headBase - wing, tip, a_color);
    }
}

/// @brief 内角と外角の輪を光が届く距離に置き、姿勢だけを Transform から取得する
void add_spot_light_cone(std::vector<SceneDebugLine> &a_lines, const EditorSceneViewSelection &a_selection,
                         const SceneSpotLightDescriptor &a_light, math::float4 a_color)
{
    const auto rotation = math::rotation_matrix(a_selection.worldRotation);
    if (!rotation.has_value())
    {
        return;
    }
    const auto &axes = rotation.try_value()->values;
    const auto origin = position_of(a_selection.world);
    const math::float3 right{axes[0][0], axes[0][1], axes[0][2]};
    const math::float3 up{axes[1][0], axes[1][1], axes[1][2]};
    // Runtime の距離減衰は先端までの直線距離を使うため、軸長は各輪で range * cos(半角) とする
    const math::float3 direction{-axes[2][0], -axes[2][1], -axes[2][2]};
    add_line(a_lines, origin, origin + direction * a_light.range, a_color);
    const auto drawRing = [&](float a_angleDegrees, math::float4 a_ringColor, bool a_showSpokes)
    {
        const auto angle = math::degrees_to_radians(a_angleDegrees);
        const auto center = origin + direction * (a_light.range * std::cos(angle));
        const auto radius = a_light.range * std::sin(angle);
        auto previous = center + right * radius;
        for (std::size_t segment = 1; segment <= k_spotLightRingSegments; ++segment)
        {
            const auto phase = 2.0f * math::k_pi<float> * static_cast<float>(segment) / k_spotLightRingSegments;
            const auto point = center + (right * std::cos(phase) + up * std::sin(phase)) * radius;
            add_line(a_lines, previous, point, a_ringColor);
            if (a_showSpokes && segment % (k_spotLightRingSegments / k_spotLightSpokes) == 0)
            {
                add_line(a_lines, origin, point, a_ringColor);
            }
            previous = point;
        }
    };
    drawRing(a_light.outerAngleDegrees, a_color, true);
    if (a_light.innerAngleDegrees > 0.0f)
    {
        auto innerColor = a_color;
        innerColor.w *= 0.65f;
        drawRing(a_light.innerAngleDegrees, innerColor, false);
    }
}

/// @brief Camera と光源のガイドを同じ World 姿勢と線数の予算で扱う
[[nodiscard]] std::size_t guide_line_count(const SceneObjectDescriptor &a_object) noexcept
{
    return (a_object.camera ? k_frustumLineCount : 0) + (a_object.directionalLight ? k_directionalLightLineCount : 0) +
           (a_object.spotLight ? k_spotLightLineCount : 0);
}

/// @brief 選択中はガイドの色を強め、他の Object と区別する
void add_object_guides(std::vector<SceneDebugLine> &a_lines, const SceneViewDebugObject &a_object, float a_aspect,
                       const math::float3 &a_camera, bool a_isSelected)
{
    if (a_object.object->camera)
    {
        add_frustum(a_lines, scene_view_camera_marker(a_object, a_aspect),
                    a_isSelected ? k_selectionColor : k_cameraColor);
    }
    if (a_object.object->directionalLight)
    {
        add_directional_light_arrow(a_lines, a_object.selection, a_camera,
                                    a_isSelected ? k_selectedDirectionalLightColor : k_directionalLightColor);
    }
    if (a_object.object->spotLight)
    {
        add_spot_light_cone(a_lines, a_object.selection, *a_object.object->spotLight,
                            a_isSelected ? k_selectedDirectionalLightColor : k_directionalLightColor);
    }
}

/// @brief 描画登録済みの Local 範囲を姿勢のある箱として描く
void add_bounds(std::vector<SceneDebugLine> &a_lines, const SceneViewDebugObject &a_selected,
                std::span<const SceneViewMeshBounds> a_bounds)
{
    const auto &reference = *a_selected.object->mesh;
    const auto &id = reference.assetId;
    const auto found = std::ranges::find(a_bounds, id, &SceneViewMeshBounds::assetId);
    if (found == a_bounds.end() && id != k_cubeMeshId)
    {
        return;
    }
    auto low = found != a_bounds.end() ? found->minimum : k_cubeMin;
    auto high = found != a_bounds.end() ? found->maximum : k_cubeMax;
    if (reference.modelMeshIndex)
    {
        if (found == a_bounds.end() || *reference.modelMeshIndex >= found->modelMeshes.size())
        {
            return;
        }
        const auto &range = found->modelMeshes[*reference.modelMeshIndex];
        if (range.indexCount == 0)
        {
            return;
        }
        low = range.minimum;
        high = range.maximum;
    }
    add_box(a_lines, {{{low.x, low.y, low.z}, {high.x, low.y, low.z}, {high.x, high.y, low.z}, {low.x, high.y, low.z},
                       {low.x, low.y, high.z}, {high.x, low.y, high.z}, {high.x, high.y, high.z}, {low.x, high.y, high.z}}},
            a_selected.selection.world, k_boundsColor);
}

/// @brief 物理形状の円弧を同じ World 空間の線分として描く
void add_collider_arc(std::vector<SceneDebugLine> &a_lines, math::float3 a_center, math::float3 a_x,
                      math::float3 a_y, float a_angle, math::float4 a_color)
{
    constexpr int k_segments = 24;
    auto previous = a_center + a_x;
    for (int index = 1; index <= k_segments; ++index)
    {
        const float radians = a_angle * static_cast<float>(index) / k_segments;
        const auto point = a_center + a_x * std::cos(radians) + a_y * std::sin(radians);
        add_line(a_lines, previous, point, a_color);
        previous = point;
    }
}

/// @brief 選択 Collider を描く。メッシュ境界用の表示とは色と形状を分ける
void add_collider(std::vector<SceneDebugLine> &a_lines, const SceneViewDebugObject &a_selected)
{
    const auto &collider = *a_selected.object->collider;
    const auto &selection = a_selected.selection;
    const auto centerResult = math::transform_point(collider.offset, selection.world);
    if (!centerResult.has_value())
    {
        return;
    }
    const auto center = *centerResult.try_value();
    const auto color = collider.isTrigger ? k_triggerColor : k_colliderColor;
    // Jolt と同じく、平行移動を除いた各軸の長さを寸法へ反映する
    const auto axis_scale = [&](std::size_t a_axis)
    {
        const auto &row = selection.world.values[a_axis];
        return math::length(math::float3{row[0], row[1], row[2]});
    };
    const float scaleX = axis_scale(0);
    const float scaleY = axis_scale(1);
    const float scaleZ = axis_scale(2);
    if (collider.shape == SceneColliderShape::Mesh)
    {
        // Mesh Collider の範囲は、選択 Mesh の Bounds 表示と重複する
        return;
    }
    if (collider.shape == SceneColliderShape::Box || collider.shape == SceneColliderShape::Box2D)
    {
        const float x = collider.halfExtents.x * scaleX;
        const float y = collider.halfExtents.y * scaleY;
        const float z = collider.halfExtents.z * scaleZ;
        const auto matrix = math::floatTransform{center, selection.worldRotation, {1, 1, 1}}.to_matrix();
        if (matrix.has_value())
        {
            add_box(a_lines, {{{-x, -y, -z}, {x, -y, -z}, {x, y, -z}, {-x, y, -z},
                               {-x, -y, z}, {x, -y, z}, {x, y, z}, {-x, y, z}}}, *matrix.try_value(), color);
        }
        return;
    }

    const auto xDirection = math::rotate(selection.worldRotation, math::float3{1, 0, 0});
    const auto yDirection = math::rotate(selection.worldRotation, math::float3{0, 1, 0});
    const auto zDirection = math::rotate(selection.worldRotation, math::float3{0, 0, 1});
    if (!xDirection.has_value() || !yDirection.has_value() || !zDirection.has_value())
    {
        return;
    }
    const bool isSphere = collider.shape == SceneColliderShape::Sphere;
    const float radius = collider.radius * (isSphere ? (std::max)({scaleX, scaleY, scaleZ}) : (std::max)(scaleX, scaleZ));
    const auto x = *xDirection.try_value() * radius;
    const auto y = *yDirection.try_value() * radius;
    const auto z = *zDirection.try_value() * radius;
    constexpr float k_fullCircle = 2.0f * math::k_pi<float>;
    if (isSphere)
    {
        add_collider_arc(a_lines, center, x, z, k_fullCircle, color);
        add_collider_arc(a_lines, center, x, y, k_fullCircle, color);
        add_collider_arc(a_lines, center, z, y, k_fullCircle, color);
        return;
    }
    const auto top = center + *yDirection.try_value() * (collider.halfHeight * scaleY);
    const auto bottom = center - *yDirection.try_value() * (collider.halfHeight * scaleY);
    add_collider_arc(a_lines, top, x, z, k_fullCircle, color);
    add_collider_arc(a_lines, bottom, x, z, k_fullCircle, color);
    add_collider_arc(a_lines, top, x, y, math::k_pi<float>, color);
    add_collider_arc(a_lines, top, z, y, math::k_pi<float>, color);
    add_collider_arc(a_lines, bottom, x, -y, math::k_pi<float>, color);
    add_collider_arc(a_lines, bottom, z, -y, math::k_pi<float>, color);
    for (const auto axis : std::array{x, -x, z, -z})
    {
        add_line(a_lines, top + axis, bottom + axis, color);
    }
}

/// @brief Near から Far までを [0, 1] で表す。Local へ変換しても同じ比率で手前の面を比較する
struct PickRay final
{
    math::double3 origin;
    math::double3 direction;
};

/// @brief 描画の行列値を保ったまま、逆変換と交差判定を倍精度で行う
[[nodiscard]] math::double4x4 to_double(const math::float4x4 &a_matrix) noexcept
{
    math::double4x4 result;
    for (std::size_t row = 0; row < 4; ++row)
    {
        std::ranges::copy(a_matrix.values[row], result.values[row].begin());
    }
    return result;
}

/// @brief 透視投影と View の基底を個別に逆変換し、Near から Far までの World Ray を作る
[[nodiscard]] std::optional<PickRay> make_pick_ray(const EditorSceneViewCamera &a_camera, math::float2 a_ndc)
{
    // ViewProjection をまとめて逆行列にすると、Camera の移動量に応じて残差が増えやすい
    const auto inverseProjection = math::inverse(to_double(a_camera.projection));
    auto viewBasis = to_double(a_camera.view);
    const auto translation = viewBasis.values[3];
    viewBasis.values[3] = {0, 0, 0, 1};
    const auto inverseViewBasis = math::inverse(viewBasis);
    if (!inverseProjection.has_value() || !inverseViewBasis.has_value())
    {
        return std::nullopt;
    }
    // D3D の Clip Depth [0, 1] を Camera 空間へ戻し、最後に View の平行移動を取り消す
    const auto nearPoint = math::transform_point(math::double3{a_ndc.x, a_ndc.y, 0}, *inverseProjection.try_value());
    const auto farPoint = math::transform_point(math::double3{a_ndc.x, a_ndc.y, 1}, *inverseProjection.try_value());
    if (!nearPoint.has_value() || !farPoint.has_value())
    {
        return std::nullopt;
    }
    const auto origin = math::transform_direction(
        *nearPoint.try_value() - math::double3{translation[0], translation[1], translation[2]},
        *inverseViewBasis.try_value());
    const auto direction = math::transform_direction(*farPoint.try_value() - *nearPoint.try_value(),
                                                     *inverseViewBasis.try_value());
    if (!origin.has_value() || !direction.has_value())
    {
        return std::nullopt;
    }
    return PickRay{*origin.try_value(), *direction.try_value()};
}

/// @brief Local Bounds と交差する距離の範囲を軸ごとに狭め、手前に当たらない Mesh を除く
[[nodiscard]] bool intersects_bounds(const PickRay &a_ray, math::float3 a_minimum, math::float3 a_maximum,
                                     double a_limit) noexcept
{
    double entry = 0;
    double exit = a_limit;
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        const double origin = a_ray.origin[axis];
        const double direction = a_ray.direction[axis];
        if (direction == 0)
        {
            if (origin < a_minimum[axis] || origin > a_maximum[axis])
            {
                return false;
            }
            continue;
        }
        const double first = (a_minimum[axis] - origin) / direction;
        const double second = (a_maximum[axis] - origin) / direction;
        entry = (std::max)(entry, (std::min)(first, second));
        exit = (std::min)(exit, (std::max)(first, second));
        if (entry > exit)
        {
            return false;
        }
    }
    return true;
}

/// @brief Möller–Trumbore で最前面の三角形を探す。鏡映を含めて描画と同じ表面だけを選択する
template <class Index>
[[nodiscard]] double closest_triangle(const PickRay &a_ray, std::span<const math::float3> a_positions,
                                      std::span<const Index> a_indices, double a_winding, double a_limit,
                                      math::double3 &a_normal) noexcept
{
    double closest = a_limit;
    const auto vertex = [&](std::size_t a_index)
    {
        const auto value = a_positions[a_indices[a_index]];
        return math::double3{value.x, value.y, value.z};
    };
    for (std::size_t index = 0; index < a_indices.size(); index += 3)
    {
        const auto start = vertex(index);
        const auto edge1 = vertex(index + 1) - start;
        const auto edge2 = vertex(index + 2) - start;
        const auto perpendicular = math::cross(a_ray.direction, edge2);
        const double determinant = math::dot(edge1, perpendicular);
        if (determinant * a_winding <= 0)
        {
            continue;
        }
        const auto offset = a_ray.origin - start;
        const double u = math::dot(offset, perpendicular) / determinant;
        if (u < 0 || u > 1)
        {
            continue;
        }
        const auto otherPerpendicular = math::cross(offset, edge1);
        const double v = math::dot(a_ray.direction, otherPerpendicular) / determinant;
        if (v < 0 || u + v > 1)
        {
            continue;
        }
        const double distance = math::dot(edge2, otherPerpendicular) / determinant;
        if (distance >= 0 && distance <= 1 && distance < closest)
        {
            closest = distance;
            a_normal = math::cross(edge1, edge2) * a_winding;
        }
    }
    return closest;
}
} // namespace

std::optional<SceneViewDebugObject> scene_view_debug_object(
    const SceneDescriptor &a_scene, std::span<const std::optional<std::size_t>> a_parents, std::size_t a_index)
{
    // 選択と Camera の祖先だけを辿り、表示する Snapshot の Local を Runtime と同じ順で合成する
    if (!a_parents.empty() && a_parents.size() != a_scene.objects.size())
    {
        return std::nullopt;
    }
    std::vector<std::size_t> chain;
    try
    {
        auto index = std::optional{a_index};
        while (index)
        {
            if (*index >= a_scene.objects.size() || chain.size() == a_scene.objects.size())
            {
                return std::nullopt;
            }
            chain.push_back(*index);
            index = a_parents.empty() ? std::nullopt : a_parents[*index];
        }
    }
    catch (const std::bad_alloc &)
    {
        return std::nullopt;
    }
    math::float4x4 world;
    math::float4x4 parentWorld;
    math::floatQuaternion rotation;
    for (auto index = chain.rbegin(); index != chain.rend(); ++index)
    {
        const auto &local = a_scene.objects[*index].transform;
        if (!local)
        {
            return std::nullopt;
        }
        auto matrix = local->to_matrix();
        auto orientation = math::normalize(rotation * local->rotation);
        if (!matrix.has_value() || !orientation.has_value())
        {
            return std::nullopt;
        }
        parentWorld = world;
        world = *matrix.try_value() * parentWorld;
        rotation = orientation.take_value();
        if (!math::is_finite(world))
        {
            return std::nullopt;
        }
    }
    const auto &object = a_scene.objects[a_index];
    return SceneViewDebugObject{{object.objectId, world, parentWorld, *object.transform, rotation}, &object};
}

std::optional<SceneViewDebugObject> scene_view_selected_object(
    const SceneDescriptor &a_scene, std::span<const std::optional<std::size_t>> a_parents, std::string_view a_id)
{
    const auto object = std::ranges::find(a_scene.objects, a_id, &SceneObjectDescriptor::objectId);
    if (object == a_scene.objects.end())
    {
        return std::nullopt;
    }
    return scene_view_debug_object(a_scene, a_parents, static_cast<std::size_t>(object - a_scene.objects.begin()));
}

EditorSceneViewCameraMarker scene_view_camera_marker(const SceneViewDebugObject &a_camera, float a_aspect)
{
    const auto &selection = a_camera.selection;
    EditorSceneViewCameraMarker marker{position_of(selection.world), selection.objectId};
    const auto &camera = *a_camera.object->camera;
    const auto pose = math::floatTransform{marker.position, selection.worldRotation};
    const auto world = pose.to_matrix();
    if (!world.has_value())
    {
        return marker;
    }
    // FOV と Near は Camera の値を使う。Far が遠いときは表示用の奥行きだけを短くする
    const float depth = (std::min)(camera.farClip, (std::max)(k_cameraPreviewDepth, camera.nearClip * 2.0f));
    const float slope = std::tan(camera.verticalFovRadians * 0.5f);
    const float nearY = slope * camera.nearClip;
    const float nearX = nearY * a_aspect;
    const float farY = slope * depth;
    const float farX = farY * a_aspect;
    const float nearZ = -camera.nearClip;
    const float farZ = -depth;
    std::array<math::float3, 8> corners{{
        {-nearX, -nearY, nearZ}, {nearX, -nearY, nearZ}, {nearX, nearY, nearZ}, {-nearX, nearY, nearZ},
        {-farX, -farY, farZ}, {farX, -farY, farZ}, {farX, farY, farZ}, {-farX, farY, farZ},
    }};
    for (auto &corner : corners)
    {
        const auto point = math::transform_point(corner, *world.try_value());
        if (!point.has_value())
        {
            return marker;
        }
        corner = *point.try_value();
    }
    marker.frustumCorners = corners;
    return marker;
}

std::vector<SceneViewMeshBounds> collect_scene_view_bounds(std::span<const SceneMeshDesc> a_meshes)
{
    std::vector<SceneViewMeshBounds> bounds;
    bounds.reserve(a_meshes.size());
    for (const auto &mesh : a_meshes)
    {
        if (!mesh.mesh || mesh.mesh->positions().empty())
        {
            continue;
        }
        // 各 ModelMesh の連続した頂点範囲を使い、Page 全体を Node ごとに走査しない
        const auto boundsOf = [](std::span<const math::float3> a_positions)
        {
            auto low = a_positions.front();
            auto high = low;
            for (const auto &point : a_positions)
            {
                low = {(std::min)(low.x, point.x), (std::min)(low.y, point.y), (std::min)(low.z, point.z)};
                high = {(std::max)(high.x, point.x), (std::max)(high.y, point.y), (std::max)(high.z, point.z)};
            }
            return std::pair{low, high};
        };
        const auto positions = mesh.mesh->positions();
        const auto [low, high] = boundsOf(positions);
        auto &record = bounds.emplace_back(mesh.assetId, low, high, mesh.mesh);
        record.modelMeshes.reserve(mesh.modelMeshes.size());
        for (const auto &range : mesh.modelMeshes)
        {
            if (range.firstSection >= mesh.sections.size() || range.sectionCount == 0 ||
                range.sectionCount > mesh.sections.size() - range.firstSection || range.firstVertex >= positions.size() ||
                range.vertexCount == 0 || range.vertexCount > positions.size() - range.firstVertex)
            {
                record.modelMeshes.emplace_back();
                continue;
            }
            const auto &first = mesh.sections[range.firstSection];
            const auto &last = mesh.sections[range.firstSection + range.sectionCount - 1];
            const auto [rangeLow, rangeHigh] = boundsOf(positions.subspan(range.firstVertex, range.vertexCount));
            record.modelMeshes.push_back({rangeLow, rangeHigh, first.firstIndex,
                                          last.firstIndex + last.indexCount - first.firstIndex});
        }
    }
    return bounds;
}

std::optional<EditorSceneViewCamera> scene_view_debug_camera(const math::floatTransform &a_pose, float a_aspect)
{
    auto view = math::view_from_transform(a_pose);
    const RenderCameraData defaults;
    auto projection = math::perspective_rh_zo(defaults.verticalFovRadians, a_aspect, defaults.nearClip, defaults.farClip);
    if (!view.has_value() || !projection.has_value())
    {
        return std::nullopt;
    }
    return EditorSceneViewCamera{view.take_value(), projection.take_value()};
}

std::optional<EditorSceneViewSurface> scene_pick_surface(const EditorSceneViewCamera &a_camera,
                                                        const ScenePickQuery &a_query)
{
    const auto projection = math::inverse(to_double(a_camera.projection));
    const auto view = math::inverse(to_double(a_camera.view));
    if (!projection.has_value() || !view.has_value() || !a_query.objectIndex ||
        !math::is_finite(a_query.depthGradient))
    {
        return std::nullopt;
    }
    // 同じ面上の隣接点を透視除算で復元し、画素の Y 反転を戻した NDC の向きで外積を取る
    const auto inverse = *projection.try_value() * *view.try_value();
    const math::double3 pixel{a_query.pixelCenter.x, a_query.pixelCenter.y, a_query.depth};
    const auto point = math::transform_point(pixel, inverse);
    constexpr double k_step = 1.0e-6;
    const auto right = math::transform_point(pixel + math::double3{1, 0, a_query.depthGradient.x} * k_step, inverse);
    const auto up = math::transform_point(pixel + math::double3{0, 1, a_query.depthGradient.y} * k_step, inverse);
    if (!point.has_value() || !right.has_value() || !up.has_value())
    {
        return std::nullopt;
    }
    const auto &p = *point.try_value();
    const auto unit = math::normalize(math::cross((*right.try_value() - p) * (1.0 / k_step),
                                                  (*up.try_value() - p) * (1.0 / k_step)));
    if (const auto *n = unit.try_value())
    {
        return EditorSceneViewSurface{
            {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)},
            {static_cast<float>(n->x), static_cast<float>(n->y), static_cast<float>(n->z)}};
    }
    return std::nullopt;
}

std::optional<std::string_view> pick_scene_view_object(const SceneRenderSnapshot &a_frame,
                                                       const EditorSceneViewCamera &a_camera, math::float2 a_ndc,
                                                       std::span<const SceneViewMeshBounds> a_bounds,
                                                       std::string_view a_cameraFallbackId,
                                                       std::optional<EditorSceneViewSurface> *a_surface)
{
    if (a_surface)
    {
        a_surface->reset();
    }
    if (a_frame.objects.size() != a_frame.objectIds.size() || !math::is_finite(a_ndc) ||
        std::abs(a_ndc.x) > 1 || std::abs(a_ndc.y) > 1)
    {
        return std::nullopt;
    }
    const auto worldRay = make_pick_ray(a_camera, a_ndc);
    if (!worldRay)
    {
        return std::nullopt;
    }
    std::string_view selected = a_cameraFallbackId;
    double closest = std::numeric_limits<double>::infinity();
    for (std::size_t index = 0; index < a_frame.objects.size(); ++index)
    {
        const auto &object = a_frame.objects[index];
        const MeshData *mesh = nullptr;
        const SceneViewMeshRange *range = nullptr;
        auto minimum = k_cubeMin;
        auto maximum = k_cubeMax;
        if (object.meshId == k_cubeMeshId && !object.modelMeshIndex)
        {
            // Renderer と同じ組み込み Geometry を使用する
            static const auto cube = create_cube_mesh();
            mesh = cube.try_value();
        }
        else
        {
            const auto found = std::ranges::find(a_bounds, object.meshId, &SceneViewMeshBounds::assetId);
            if (found != a_bounds.end())
            {
                mesh = found->mesh.get();
                minimum = found->minimum;
                maximum = found->maximum;
                if (object.modelMeshIndex)
                {
                    if (*object.modelMeshIndex >= found->modelMeshes.size())
                    {
                        continue;
                    }
                    range = &found->modelMeshes[*object.modelMeshIndex];
                    if (range->indexCount == 0)
                    {
                        continue;
                    }
                    minimum = range->minimum;
                    maximum = range->maximum;
                }
            }
        }
        if (!mesh || a_frame.objectIds[index].empty())
        {
            continue;
        }

        // 合成済み World 行列を使い、親の非均一 Scale による変形と負 Scale の表裏反転を含める
        auto basis = to_double(object.world);
        const auto translation = basis.values[3];
        basis.values[3] = {0, 0, 0, 1};
        const auto inverseBasis = math::inverse(basis);
        if (!inverseBasis.has_value())
        {
            continue;
        }
        const auto origin = math::transform_point(
            worldRay->origin - math::double3{translation[0], translation[1], translation[2]}, *inverseBasis.try_value());
        const auto direction = math::transform_direction(worldRay->direction, *inverseBasis.try_value());
        if (!origin.has_value() || !direction.has_value())
        {
            continue;
        }
        const PickRay localRay{*origin.try_value(), *direction.try_value()};
        if (!intersects_bounds(localRay, minimum, maximum, (std::min)(closest, 1.0)))
        {
            continue;
        }
        const auto &x = basis.values[0];
        const auto &y = basis.values[1];
        const auto &z = basis.values[2];
        const double winding = math::dot(math::cross(math::double3{x[0], x[1], x[2]},
                                                     math::double3{y[0], y[1], y[2]}),
                                         math::double3{z[0], z[1], z[2]}) < 0 ? -1 : 1;
        const std::uint32_t firstIndex = range ? range->firstIndex : 0u;
        const std::uint32_t indexCount = range ? range->indexCount : mesh->index_count();
        if (firstIndex > mesh->index_count() || indexCount > mesh->index_count() - firstIndex)
        {
            continue;
        }
        math::double3 localNormal{};
        const double hit = mesh->index_format() == MeshIndexFormat::Uint16
            ? closest_triangle(localRay, mesh->positions(), mesh->indices16().subspan(firstIndex, indexCount), winding,
                               closest, localNormal)
            : closest_triangle(localRay, mesh->positions(), mesh->indices32().subspan(firstIndex, indexCount), winding,
                               closest, localNormal);
        if (hit < closest)
        {
            closest = hit;
            selected = a_frame.objectIds[index];
            if (!a_surface)
            {
                continue;
            }
            // 法線は逆転置で戻し、親の非均一 Scale や負 Scale でも三角形の向きと一致させる
            a_surface->reset();
            const auto worldNormal = math::transform_direction(localNormal, math::transpose(*inverseBasis.try_value()));
            if (const auto *normal = worldNormal.try_value())
            {
                const auto unit = math::normalize(*normal);
                if (const auto *n = unit.try_value())
                {
                    const auto p = worldRay->origin + worldRay->direction * hit;
                    *a_surface = EditorSceneViewSurface{
                        {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)},
                        {static_cast<float>(n->x), static_cast<float>(n->y), static_cast<float>(n->z)}};
                }
            }
        }
    }
    return selected;
}

std::optional<std::size_t> find_scene_view_bone_object(const SceneRenderSnapshot &a_frame,
    const SceneViewDebugScene &a_scene, std::span<const SceneViewMeshBounds> a_bounds)
{
    if (a_scene.selectedObjectId.empty() || a_frame.objectIds.size() != a_frame.objects.size())
    {
        return std::nullopt;
    }
    const auto drawn = std::ranges::find(a_frame.objectIds, a_scene.selectedObjectId);
    if (drawn != a_frame.objectIds.end())
    {
        return static_cast<std::size_t>(drawn - a_frame.objectIds.begin());
    }
    if (!a_scene.scene || a_scene.parents.size() != a_scene.scene->objects.size())
    {
        return std::nullopt;
    }

    const auto &objects = a_scene.scene->objects;
    const auto selected = std::ranges::find(objects, a_scene.selectedObjectId, &SceneObjectDescriptor::objectId);
    if (selected == objects.end())
    {
        return std::nullopt;
    }
    const auto selectedIndex = static_cast<std::size_t>(selected - objects.begin());
    std::optional<std::size_t> result;
    for (std::size_t index = 0; index < a_frame.objects.size(); ++index)
    {
        const auto bounds = std::ranges::find(a_bounds, a_frame.objects[index].meshId, &SceneViewMeshBounds::assetId);
        if (bounds == a_bounds.end() || !bounds->mesh || !bounds->mesh->skin() || a_frame.objectIds[index].empty())
        {
            continue;
        }
        const auto child = std::ranges::find(objects, a_frame.objectIds[index], &SceneObjectDescriptor::objectId);
        if (child == objects.end())
        {
            continue;
        }
        auto parent = a_scene.parents[static_cast<std::size_t>(child - objects.begin())];
        for (std::size_t depth = 0; parent && *parent < objects.size() && depth < objects.size(); ++depth)
        {
            if (*parent == selectedIndex)
            {
                if (result)
                {
                    // 複数の骨格を持つグループでは、表示する子を明示的に選ぶ
                    return std::nullopt;
                }
                result = index;
                break;
            }
            parent = a_scene.parents[*parent];
        }
    }
    return result;
}

Result<void> build_scene_view_debug(SceneRenderViews &a_views, const SceneRenderSnapshot &a_frame,
                                   const SceneViewDebugScene &a_scene,
                                   std::span<const SceneViewMeshBounds> a_bounds, const math::float3 &a_cameraPosition,
                                   float a_aspect)
{
    try
    {
        a_views.debugLines.reserve(240);
        add_grid(a_views.debugLines, a_cameraPosition);
        if (!a_scene.scene)
        {
            return Result<void>::success();
        }
        const auto &scene = *a_scene.scene;
        const auto selected = scene_view_selected_object(scene, a_scene.parents, a_scene.selectedObjectId);
        if (selected)
        {
            add_axes(a_views.debugLines, selected->selection, a_cameraPosition);
            if (selected->object->collider)
            {
                add_collider(a_views.debugLines, *selected);
            }
            if (selected->object->mesh)
            {
                add_bounds(a_views.debugLines, *selected, a_bounds);
                if (selected->object->isActive)
                {
                    const auto drawn = std::ranges::find(a_frame.objectIds, selected->selection.objectId);
                    if (drawn != a_frame.objectIds.end())
                    {
                        a_views.outlinedObject = static_cast<std::size_t>(drawn - a_frame.objectIds.begin());
                    }
                }
            }
        }
        // Object が多くても選択中のガイドを最後に描けるよう、その分の線数を先に確保する
        const auto lineLimit = k_maxSceneDebugLines - (selected ? guide_line_count(*selected->object) : 0);
        for (std::size_t index = 0; index < scene.objects.size(); ++index)
        {
            const auto &object = scene.objects[index];
            const auto others = a_scene.secondarySelection;
            const bool isSecondary = std::binary_search(others.begin(), others.end(), object.objectId);
            if (isSecondary && object.mesh && a_views.debugLines.size() + k_boxEdges.size() <= lineLimit)
            {
                // 輪郭・軸・Gizmo は主選択に限定し、追加選択には Bounds を描いて範囲を示す
                if (const auto member = scene_view_debug_object(scene, a_scene.parents, index))
                {
                    add_bounds(a_views.debugLines, *member, a_bounds);
                }
            }
            const auto lineCount = guide_line_count(object);
            if (lineCount == 0 || a_views.debugLines.size() + lineCount > lineLimit ||
                (selected && selected->object == &object))
            {
                continue;
            }
            if (const auto guide = scene_view_debug_object(scene, a_scene.parents, index))
            {
                add_object_guides(a_views.debugLines, *guide, a_aspect, a_cameraPosition, isSecondary);
            }
        }
        if (selected)
        {
            add_object_guides(a_views.debugLines, *selected, a_aspect, a_cameraPosition, true);
        }
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorSceneView.debug_lines"});
    }
    return Result<void>::success();
}
} // namespace cue
