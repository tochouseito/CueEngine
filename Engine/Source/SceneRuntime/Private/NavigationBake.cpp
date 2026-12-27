#include <SceneRuntime/NavigationBake.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Assets/BuiltinMesh.h>
#include <Assets/ModelAsset.h>
#include <Assets/ResourceManager.h>
#include <Math/Scalar.h>
#include <Scene/Scene.h>

namespace cue
{
namespace
{
using triangleResult = Result<std::shared_ptr<const NavigationTriangles>>;
using geometryResult = Result<std::vector<NavigationGeometry>>;

/// @brief Model 全体の頂点番号を選択区画内の番号に詰め直す。16／32 ビットを同じ規則で検証する
triangleResult copy_triangles(const MeshData &a_mesh, const ModelMesh *a_section)
{
    const auto positions = a_mesh.positions();
    const auto first = a_section ? a_section->firstVertex : 0u;
    const auto count = a_section ? a_section->vertexCount : positions.size();
    if (a_mesh.skin() || !count || first > positions.size() || count > positions.size() - first ||
        (a_section && a_section->submeshes.empty()))
    {
        return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.static_geometry"});
    }
    try
    {
        auto triangles = std::make_shared<NavigationTriangles>();
        const auto vertices = positions.subspan(first, count);
        triangles->positions.assign(vertices.begin(), vertices.end());
        const auto narrow = a_mesh.indices16();
        const auto wide = a_mesh.indices32();
        const auto append = [&](std::uint32_t a_begin, std::uint32_t a_count)
        {
            const auto total = a_mesh.index_count();
            if (a_count == 0 || a_count % 3 != 0 || a_begin % 3 != 0 || a_begin > total || a_count > total - a_begin)
            {
                return false;
            }
            for (std::uint32_t i = 0; i < a_count; ++i)
            {
                const auto index = narrow.empty() ? wide[a_begin + i] : narrow[a_begin + i];
                if (index < first || index - first >= count)
                {
                    return false;
                }
                triangles->indices.push_back(index - first);
            }
            return true;
        };
        if (a_section)
        {
            for (const auto &range : a_section->submeshes)
            {
                if (!append(range.firstIndex, range.indexCount))
                {
                    return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.section_indices"});
                }
            }
        }
        else if (!append(0, a_mesh.index_count()))
        {
            return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.model_indices"});
        }
        return triangleResult::success(std::move(triangles));
    }
    catch (const std::bad_alloc &)
    {
        return triangleResult::failure({ErrorCategory::PlatformFailure, "Navigation.triangles_allocation"});
    }
}

/// @brief 親を先に解決してから Local × Parent の順で連結する。Runtime と同じ演算順で Bake を照合する
class SceneTransforms final
{
  public:
    /// @brief 参照は生成処理に限定し、同一の親階層を何度も探索しない
    explicit SceneTransforms(const SceneDescriptor &a_scene) : m_objects(a_scene.objects), m_world(m_objects.size())
    {
        for (std::size_t i = 0; i < m_objects.size(); ++i)
        {
            m_indices.emplace(m_objects[i].objectId, i);
        }
    }

    /// @brief 親の欠落・循環や行列の破損では部分的な結果を公開しない
    std::optional<math::float4x4> resolve(std::size_t a_index)
    {
        m_chain.clear();
        auto cursor = a_index;
        math::float4x4 world;
        while (!m_world[cursor])
        {
            if (m_chain.size() >= m_objects.size())
            {
                return {};
            }
            m_chain.push_back(cursor);
            const auto &id = m_objects[cursor].parentObjectId;
            if (!id)
            {
                break;
            }
            const auto parent = m_indices.find(*id);
            if (parent == m_indices.end())
            {
                return {};
            }
            cursor = parent->second;
        }
        if (m_world[cursor])
        {
            world = *m_world[cursor];
        }
        while (!m_chain.empty())
        {
            const auto index = m_chain.back();
            m_chain.pop_back();
            const auto &object = m_objects[index];
            auto local = object.transform.value_or(math::floatTransform{}).to_matrix();
            if (!local.has_value())
            {
                return {};
            }
            world = object.parentObjectId ? *local.try_value() * world : *local.try_value();
            if (!math::is_finite(world))
            {
                return {};
            }
            m_world[index] = world;
        }
        return world;
    }

  private:
    std::span<const SceneObjectDescriptor> m_objects;
    std::unordered_map<std::string_view, std::size_t> m_indices;
    std::vector<std::optional<math::float4x4>> m_world;
    std::vector<std::size_t> m_chain;
};

/// @brief 一つの Bake 中は同じ Model を一度だけ読み、同じ区画の三角形を共有する
class SceneModels final
{
  public:
    /// @brief 照会関数は生成中だけ借用する
    explicit SceneModels(const navigationModelLookup &a_lookup) : m_lookup(a_lookup)
    {
    }

    /// @brief 地形や Mesh Collider にも同じ描画区画を用いる
    triangleResult resolve(const SceneMeshDescriptor &a_mesh)
    {
        auto &geometry = m_sections[{a_mesh.assetId, a_mesh.modelMeshIndex}];
        if (geometry)
        {
            return triangleResult::success(geometry);
        }
        if (is_builtin_mesh_id(a_mesh.assetId))
        {
            if (a_mesh.modelMeshIndex)
            {
                return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.builtin_section"});
            }
            auto result = navigation_builtin_triangles(a_mesh.assetId);
            if (result.has_value())
            {
                geometry = *result.try_value();
            }
            return result;
        }
        auto &model = m_models[a_mesh.assetId];
        if (!model)
        {
            if (!m_lookup)
            {
                return triangleResult::failure({ErrorCategory::InvalidState, "Navigation.model_lookup"});
            }
            auto loaded = m_lookup(a_mesh.assetId);
            if (!loaded.has_value())
            {
                return triangleResult::failure(*loaded.try_error());
            }
            model = loaded.take_value();
            if (!model || model->asset.assetId != a_mesh.assetId)
            {
                return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.model_id"});
            }
        }
        auto result = navigation_model_triangles(*model, a_mesh.modelMeshIndex);
        if (result.has_value())
        {
            geometry = *result.try_value();
        }
        return result;
    }

  private:
    const navigationModelLookup &m_lookup;
    std::unordered_map<std::string_view, std::shared_ptr<const ModelResource>> m_models;
    std::map<std::pair<std::string_view, std::optional<std::uint32_t>>, std::shared_ptr<const NavigationTriangles>>
        m_sections;
};

/// @brief Box は寸法を直接渡し、球・カプセル・モデルだけを三角形化する
Result<void> resolve_shape(const SceneObjectDescriptor &a_object, SceneModels &a_models, NavigationGeometry &a_shape)
{
    auto &settings = a_shape.settings;
    if (settings.role == NavigationRole::Link || settings.source == NavigationSource::Box)
    {
        return Result<void>::success();
    }
    if (settings.source == NavigationSource::Collider)
    {
        if (!a_object.collider)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Navigation.missing_collider"});
        }
        const auto &collider = *a_object.collider;
        a_shape.world = navigation_collider_matrix(a_shape.world, collider.offset);
        if (collider.shape == SceneColliderShape::Box || collider.shape == SceneColliderShape::Box2D)
        {
            settings.source = NavigationSource::Box;
            settings.halfExtents = collider.halfExtents;
            return Result<void>::success();
        }
        if (collider.shape == SceneColliderShape::Sphere || collider.shape == SceneColliderShape::Capsule)
        {
            auto generated = navigation_sphere_triangles(
                collider.radius, collider.shape == SceneColliderShape::Sphere ? 0 : collider.halfHeight);
            if (!generated.has_value())
            {
                return Result<void>::failure(*generated.try_error());
            }
            a_shape.triangles = generated.take_value();
            return Result<void>::success();
        }
    }
    if (!a_object.mesh)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Navigation.missing_mesh"});
    }
    auto loaded = a_models.resolve(*a_object.mesh);
    if (!loaded.has_value())
    {
        return Result<void>::failure(*loaded.try_error());
    }
    a_shape.triangles = loaded.take_value();
    return Result<void>::success();
}
} // namespace

triangleResult navigation_model_triangles(const ModelResource &a_model, std::optional<std::uint32_t> a_modelMeshIndex)
{
    if (!a_model.mesh || a_model.asset.isSkinned ||
        (a_modelMeshIndex && *a_modelMeshIndex >= a_model.asset.meshes.size()))
    {
        return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.static_model"});
    }
    return copy_triangles(*a_model.mesh, a_modelMeshIndex ? &a_model.asset.meshes[*a_modelMeshIndex] : nullptr);
}

triangleResult navigation_builtin_triangles(std::string_view a_assetId)
{
    auto mesh = create_builtin_mesh(a_assetId);
    if (!mesh.has_value())
    {
        return triangleResult::failure(*mesh.try_error());
    }
    return copy_triangles(*mesh.try_value(), nullptr);
}

triangleResult navigation_sphere_triangles(float a_radius, float a_halfHeight)
{
    if (!(a_radius > 0 && a_halfHeight >= 0) || !std::isfinite(a_radius + a_halfHeight))
    {
        return triangleResult::failure({ErrorCategory::InvalidArgument, "Navigation.collider_size"});
    }
    try
    {
        auto result = std::make_shared<NavigationTriangles>();
        constexpr std::uint32_t k_sides = 24;
        constexpr std::uint32_t k_capRings = 8;
        // カプセルの赤道を上下二段にし、円柱と半球が同一の頂点を使うようにする
        const auto middle = a_halfHeight > 0 ? 1u : 0u;
        const auto last = k_capRings * 2 + middle;
        for (std::uint32_t ring = 0; ring <= last; ++ring)
        {
            const bool upper = ring > k_capRings;
            const auto level = ring - (upper ? middle : 0);
            const float angle = (float(level) / k_capRings - 1.0f) * math::k_pi<float> * 0.5f;
            const float radius = ring == 0 || ring == last ? 0.0f : std::cos(angle) * a_radius;
            const float y = std::sin(angle) * a_radius + (upper ? a_halfHeight : -a_halfHeight);
            for (std::uint32_t i = 0; i < k_sides; ++i)
            {
                const float azimuth = float(i) * (2.0f * math::k_pi<float> / k_sides);
                result->positions.push_back({radius * std::cos(azimuth), y, radius * std::sin(azimuth)});
                if (ring > 0)
                {
                    const auto a = (ring - 1) * k_sides + i;
                    const auto b = (ring - 1) * k_sides + (i + 1) % k_sides;
                    if (ring != 1)
                    {
                        result->indices.insert(result->indices.end(), {a, a + k_sides, b});
                    }
                    if (ring != last)
                    {
                        result->indices.insert(result->indices.end(), {b, a + k_sides, b + k_sides});
                    }
                }
            }
        }
        return triangleResult::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return triangleResult::failure({ErrorCategory::PlatformFailure, "Navigation.sphere_allocation"});
    }
}

geometryResult collect_navigation_geometry(const SceneDescriptor &a_scene, std::uint32_t a_group,
                                           const navigationModelLookup &a_lookup)
{
    try
    {
        SceneTransforms transforms(a_scene);
        SceneModels models(a_lookup);
        std::vector<NavigationGeometry> geometry;
        for (std::size_t i = 0; i < a_scene.objects.size(); ++i)
        {
            const auto &object = a_scene.objects[i];
            if (!object.isActive || !object.navigation)
            {
                continue;
            }
            const auto &settings = *object.navigation;
            if (settings.role == NavigationRole::Agent || settings.connectionGroup != a_group ||
                (!settings.isEnabled && settings.role != NavigationRole::Link))
            {
                continue;
            }
            const auto world = transforms.resolve(i);
            if (!world || !settings.valid())
            {
                return geometryResult::failure({ErrorCategory::InvalidArgument, "Navigation.invalid_object"});
            }
            auto &shape = geometry.emplace_back(NavigationGeometry{settings, *world});
            auto resolved = resolve_shape(object, models, shape);
            if (!resolved.has_value())
            {
                return geometryResult::failure(*resolved.try_error());
            }
        }
        return geometryResult::success(std::move(geometry));
    }
    catch (const std::bad_alloc &)
    {
        return geometryResult::failure({ErrorCategory::PlatformFailure, "Navigation.scene_allocation"});
    }
}

NavigationSettings navigation_bake_profile(const SceneDescriptor &a_scene,
                                           std::optional<std::uint32_t> a_group) noexcept
{
    NavigationSettings profile;
    profile.role = NavigationRole::Agent;
    profile.connectionGroup = a_group.value_or(0);
    bool hasFloor = false;
    for (const auto &object : a_scene.objects)
    {
        if (!object.isActive || !object.navigation || !object.navigation->isEnabled ||
            (a_group && object.navigation->connectionGroup != *a_group))
        {
            continue;
        }
        if (object.navigation->role == NavigationRole::Agent)
        {
            return *object.navigation;
        }
        if (!hasFloor && object.navigation->role == NavigationRole::Surface)
        {
            profile.connectionGroup = object.navigation->connectionGroup;
            hasFloor = true;
        }
    }
    return profile;
}

Result<std::string> bake_scene_navigation(const SceneDescriptor &a_scene, const navigationModelLookup &a_lookup)
{
    const auto profile = navigation_bake_profile(a_scene);
    auto source = collect_navigation_geometry(a_scene, profile.connectionGroup, a_lookup);
    if (!source.has_value())
    {
        return Result<std::string>::failure(*source.try_error());
    }
    return Navigation::bake(*source.try_value(), profile);
}
} // namespace cue
