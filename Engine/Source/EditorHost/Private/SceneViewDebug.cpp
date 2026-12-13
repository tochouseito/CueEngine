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
constexpr math::float4 k_colliderColor{0.55f, 1.0f, 0.21f, 1};
constexpr math::float4 k_triggerColor{1.0f, 0.38f, 0.85f, 1};
constexpr math::float3 k_cubeMin{-0.5f, -0.5f, -0.5f};
constexpr math::float3 k_cubeMax{0.5f, 0.5f, 0.5f};
constexpr std::array<std::pair<std::size_t, std::size_t>, 12> k_boxEdges = {{
    {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
}};
constexpr std::size_t k_frustumLineCount = k_boxEdges.size() + 4;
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
    if (collider.shape == SceneColliderShape::Box)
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
                                      std::span<const Index> a_indices, double a_winding, double a_limit) noexcept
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

std::optional<std::string_view> pick_scene_view_object(const SceneRenderSnapshot &a_frame,
                                                       const EditorSceneViewCamera &a_camera, math::float2 a_ndc,
                                                       std::span<const SceneViewMeshBounds> a_bounds,
                                                       std::string_view a_cameraFallbackId)
{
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
        const double hit = mesh->index_format() == MeshIndexFormat::Uint16
            ? closest_triangle(localRay, mesh->positions(), mesh->indices16().subspan(firstIndex, indexCount), winding,
                               closest)
            : closest_triangle(localRay, mesh->positions(), mesh->indices32().subspan(firstIndex, indexCount), winding,
                               closest);
        if (hit < closest)
        {
            closest = hit;
            selected = a_frame.objectIds[index];
        }
    }
    return selected;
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
        // Camera が多くても選択中の視錐台を最後に描けるよう、その分の線数を先に確保する
        const bool hasSelectedCamera = selected && selected->object->camera.has_value();
        const auto cameraLineLimit = k_maxSceneDebugLines - (hasSelectedCamera ? k_frustumLineCount : 0);
        for (std::size_t index = 0; index < scene.objects.size(); ++index)
        {
            if (a_views.debugLines.size() + k_frustumLineCount > cameraLineLimit)
            {
                break;
            }
            const auto &object = scene.objects[index];
            if (!object.camera || (selected && selected->object == &object))
            {
                continue;
            }
            const auto camera = scene_view_debug_object(scene, a_scene.parents, index);
            if (camera)
            {
                add_frustum(a_views.debugLines, scene_view_camera_marker(*camera, a_aspect), k_cameraColor);
            }
        }
        if (hasSelectedCamera)
        {
            add_frustum(a_views.debugLines, scene_view_camera_marker(*selected, a_aspect), k_selectionColor);
        }
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorSceneView.debug_lines"});
    }
    return Result<void>::success();
}
} // namespace cue
