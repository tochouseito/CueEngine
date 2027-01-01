#include <SceneRuntime/SceneInstantiation.h>

#include <algorithm>
#include <memory>
#include <new>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Runtime/Components/AudioSourceComponent.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/DirectionalLightComponent.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/GameUiComponent.h>
#include <Runtime/Components/NavigationComponent.h>
#include <Runtime/Components/MaterialComponent.h>
#include <Runtime/Components/LineRendererComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/PointLightComponent.h>
#include <Runtime/Components/ScriptComponent.h>
#include <Runtime/Components/SplineComponent.h>
#include <Runtime/Components/SpotLightComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Prefab.h>
#include <SceneRuntime/PrefabInstantiation.h>

namespace cue
{
namespace
{
static_assert(static_cast<unsigned>(SceneColliderShape::Box) == static_cast<unsigned>(ColliderShape::Box) &&
              static_cast<unsigned>(SceneColliderShape::Sphere) == static_cast<unsigned>(ColliderShape::Sphere) &&
              static_cast<unsigned>(SceneColliderShape::Capsule) == static_cast<unsigned>(ColliderShape::Capsule) &&
              static_cast<unsigned>(SceneColliderShape::Mesh) == static_cast<unsigned>(ColliderShape::Mesh) &&
              static_cast<unsigned>(SceneColliderShape::Box2D) == static_cast<unsigned>(ColliderShape::Box2D));
static_assert(static_cast<unsigned>(SceneRigidBodyMotion::Static) == static_cast<unsigned>(RigidBodyMotion::Static) &&
              static_cast<unsigned>(SceneRigidBodyMotion::Kinematic) ==
                  static_cast<unsigned>(RigidBodyMotion::Kinematic) &&
              static_cast<unsigned>(SceneRigidBodyMotion::Dynamic) == static_cast<unsigned>(RigidBodyMotion::Dynamic));

/// @brief 実体化を中断した際、健康な World の作りかけ Instance を回収する
class InstanceRollback final
{
  public:
    /// @brief 呼出中だけ World を借用する
    InstanceRollback(World &a_world, SceneInstanceHandle a_instance) : m_world(a_world), m_instance(a_instance)
    {
    }
    /// @brief 終端失敗の World は外部へ公開できないため、呼出側による World 停止へ委ねる
    ~InstanceRollback()
    {
        if (m_released)
            return;
        try
        {
            auto alive = m_world.is_alive(m_instance);
            if (alive.has_value() && *alive.try_value())
            {
                auto removed = m_world.destroy_scene_instance(m_instance);
                (void)removed;
            }
        }
        catch (...)
        {
        }
    }
    /// @brief 全 Object の生成が完了した Instance を公開する
    void release() noexcept
    {
        m_released = true;
    }

  private:
    World &m_world;
    SceneInstanceHandle m_instance;
    bool m_released = false;
};
/// @brief 検証済み Object を生成し、親参照も解決してから Instance を返す
Result<SceneInstanceHandle> instantiate_objects(const Scene &a_scene, World &a_world, bool a_attachScripts = false)
{
    try
    {
        const auto &descriptor = a_scene.descriptor();
        const auto parents = a_scene.parents();
        // 型容量の検証は Instance を生成する前に行い、非対応を途中で発見しない
        bool needsAudio = false;
        bool needsCamera = false;
        bool needsMesh = false;
        bool needsMaterial = false;
        bool needsCollider = false;
        bool needsRigidBody = false;
        bool needsPointLight = false;
        bool needsDirectionalLight = false;
        bool needsSpotLight = false;
        bool needsEffect = false;
        bool needsLines = false;
        bool needsGameUi = false;
        bool needsNavigation = false;
        bool needsSpline = false;
        bool needsScripts = false;
        for (const auto &object : descriptor.objects)
        {
            needsAudio = needsAudio || object.audioSource.has_value();
            needsCamera = needsCamera || object.camera.has_value();
            needsMesh = needsMesh || object.mesh.has_value();
            needsMaterial = needsMaterial || object.material.has_value() || !object.materialSlotOverrides.empty();
            needsCollider = needsCollider || object.collider.has_value();
            needsRigidBody = needsRigidBody || object.rigidBody.has_value();
            needsPointLight = needsPointLight || object.pointLight.has_value();
            needsDirectionalLight = needsDirectionalLight || object.directionalLight.has_value();
            needsSpotLight = needsSpotLight || object.spotLight.has_value();
            needsEffect = needsEffect || object.effect.has_value();
            needsLines = needsLines || object.line.has_value();
            needsGameUi = needsGameUi || object.gameUi.has_value();
            needsNavigation = needsNavigation || object.navigation.has_value();
            needsSpline = needsSpline || object.spline.has_value();
            needsScripts = needsScripts || (a_attachScripts && !object.scripts.empty());
        }
        if ((!descriptor.objects.empty() && ecs::ComponentID<TransformComponent>() >= 256) ||
            (needsAudio && ecs::ComponentID<AudioSourceComponent>() >= 256) ||
            (needsCamera && ecs::ComponentID<CameraComponent>() >= 256) ||
            (needsMesh && ecs::ComponentID<MeshRendererComponent>() >= 256) ||
            (needsMaterial && ecs::ComponentID<MaterialComponent>() >= 256) ||
            (needsCollider && ecs::ComponentID<ColliderComponent>() >= 256) ||
            (needsRigidBody && ecs::ComponentID<RigidBodyComponent>() >= 256) ||
            (needsPointLight && ecs::ComponentID<PointLightComponent>() >= 256) ||
            (needsDirectionalLight && ecs::ComponentID<DirectionalLightComponent>() >= 256) ||
            (needsSpotLight && ecs::ComponentID<SpotLightComponent>() >= 256) ||
            (needsEffect && ecs::ComponentID<EffectComponent>() >= 256) ||
            (needsLines && ecs::ComponentID<LineRendererComponent>() >= 256) ||
            (needsNavigation && ecs::ComponentID<NavigationComponent>() >= 256) ||
            (needsSpline && ecs::ComponentID<SplineComponent>() >= 256) ||
            (needsScripts && ecs::ComponentID<ScriptComponent>() >= 256) ||
            (needsGameUi && ecs::ComponentID<GameUiComponent>() >= 256))
            return Result<SceneInstanceHandle>::failure(
                {ErrorCategory::InvalidArgument, "SceneInstantiation.component_capacity"});
        std::vector<EntityHandle> handles;
        if (!parents.empty())
        {
            handles.reserve(descriptor.objects.size());
        }
        auto instance = a_world.create_scene_instance(descriptor.sceneId);
        if (!instance.has_value())
            return instance;
        InstanceRollback rollback(a_world, *instance.try_value());
        for (const auto &object : descriptor.objects)
        {
            auto entity = a_world.create_entity(*instance.try_value(), object.objectId, object.name);
            if (!entity.has_value())
                return Result<SceneInstanceHandle>::failure(*entity.try_error());
            if (!parents.empty())
            {
                handles.push_back(*entity.try_value());
            }
            // プールでは外部へ公開する前に Script 設定も初期値へ含める。実行は最初の貸出まで待つ
            if (a_attachScripts && !object.scripts.empty())
            {
                auto attached = ScriptComponent::attach(a_world, *entity.try_value(), object.scripts);
                if (!attached.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*attached.try_error());
                }
            }
            // Scene と Prefab の検証時に補完済みの Transform を全 Object に生成する
            auto transform = a_world.add_component<TransformComponent>(*entity.try_value());
            if (!transform.has_value())
            {
                return Result<SceneInstanceHandle>::failure(*transform.try_error());
            }
            auto local = (*transform.try_value())->set_local(*object.transform);
            if (!local.has_value())
            {
                return Result<SceneInstanceHandle>::failure(*local.try_error());
            }
            if (object.camera)
            {
                auto component = a_world.add_component<CameraComponent>(*entity.try_value());
                if (!component.has_value())
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                const auto &camera = *object.camera;
                auto assigned = (*component.try_value())
                                    ->set_projection({camera.verticalFovRadians, camera.nearClip, camera.farClip});
                if (!assigned.has_value())
                    return Result<SceneInstanceHandle>::failure(*assigned.try_error());
            }
            if (object.mesh)
            {
                auto component = a_world.add_component<MeshRendererComponent>(*entity.try_value());
                if (!component.has_value())
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                auto assigned = (*component.try_value())->set_mesh_id(object.mesh->assetId, object.mesh->modelMeshIndex);
                if (!assigned.has_value())
                    return Result<SceneInstanceHandle>::failure(*assigned.try_error());
                if (!object.mesh->animationMarkers.empty())
                {
                    auto assignedMarkers = (*component.try_value())->set_animation_markers(object.mesh->animationMarkers);
                    if (!assignedMarkers.has_value())
                    {
                        return Result<SceneInstanceHandle>::failure(*assignedMarkers.try_error());
                    }
                }
                if (object.mesh->controller)
                {
                    // Controller は読み取り専用で共有し、進行時刻と条件値は各 Component に分ける
                    auto configured = (*component.try_value())->configure_controller(
                        object.mesh->controller, object.mesh->animation ? object.mesh->animation->layers : nullptr,
                        object.mesh->animation ? object.mesh->animation->rig : nullptr);
                    if (!configured.has_value())
                    {
                        return Result<SceneInstanceHandle>::failure(*configured.try_error());
                    }
                }
                else if (object.mesh->locomotion)
                {
                    auto configured = (*component.try_value())->configure_locomotion(
                        *object.mesh->locomotion, object.mesh->animation ? object.mesh->animation->layers : nullptr,
                        object.mesh->animation ? object.mesh->animation->rig : nullptr);
                    if (!configured.has_value())
                    {
                        return Result<SceneInstanceHandle>::failure(*configured.try_error());
                    }
                }
                else if (object.mesh->animation)
                {
                    auto configured = (*component.try_value())->set_animation(*object.mesh->animation);
                    if (!configured.has_value())
                    {
                        return Result<SceneInstanceHandle>::failure(*configured.try_error());
                    }
                }
            }
            if (object.material || !object.materialSlotOverrides.empty())
            {
                auto component = a_world.add_component<MaterialComponent>(*entity.try_value());
                if (!component.has_value())
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                auto &value = **component.try_value();
                if (object.material)
                {
                    value.isDecal = object.material->isDecal;
                    const auto assigned = value.set_material_id(object.material->assetId);
                    if (!assigned.has_value())
                    {
                        return Result<SceneInstanceHandle>::failure(*assigned.try_error());
                    }
                }
                for (const auto &slot : object.materialSlotOverrides)
                {
                    const auto assigned = value.set_slot_override(slot.slotId, slot.materialAssetId);
                    if (!assigned.has_value())
                    {
                        return Result<SceneInstanceHandle>::failure(*assigned.try_error());
                    }
                }
            }
            if (const auto &collider = object.collider)
            {
                auto component = a_world.add_component<ColliderComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.shape = static_cast<ColliderShape>(collider->shape);
                value.halfExtents = collider->halfExtents;
                value.offset = collider->offset;
                value.radius = collider->radius;
                value.halfHeight = collider->halfHeight;
                value.isTrigger = collider->isTrigger;
                value.layer = collider->layer;
                value.continuousTrigger = collider->continuousTrigger;
                value.triggerLayers = collider->triggerLayers;
            }
            if (const auto &rigidBody = object.rigidBody)
            {
                auto component = a_world.add_component<RigidBodyComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.motion = static_cast<RigidBodyMotion>(rigidBody->motion);
                value.mass = rigidBody->mass;
                value.useGravity = rigidBody->useGravity;
            }
            if (const auto &pointLight = object.pointLight)
            {
                auto component = a_world.add_component<PointLightComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.color = pointLight->color;
                value.intensity = pointLight->intensity;
                value.range = pointLight->range;
                value.castsShadow = pointLight->castsShadow;
            }
            if (const auto &directionalLight = object.directionalLight)
            {
                auto component = a_world.add_component<DirectionalLightComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.color = directionalLight->color;
                value.intensity = directionalLight->intensity;
                value.castsShadow = directionalLight->castsShadow;
            }
            if (const auto &spotLight = object.spotLight)
            {
                auto component = a_world.add_component<SpotLightComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.color = spotLight->color;
                value.intensity = spotLight->intensity;
                value.range = spotLight->range;
                value.innerAngleDegrees = spotLight->innerAngleDegrees;
                value.outerAngleDegrees = spotLight->outerAngleDegrees;
                value.castsShadow = spotLight->castsShadow;
            }
            if (const auto &source = object.audioSource)
            {
                auto component = a_world.add_component<AudioSourceComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.clipId = source->clipAssetId;
                value.settings = source->settings;
                value.gain = source->volume;
                value.isPlaying = source->playOnStart;
                value.isLooping = source->isLooping;
            }
            if (const auto &effect = object.effect)
            {
                auto component = a_world.add_component<EffectComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &value = **component.try_value();
                value.effectAssetId = effect->effectAssetId;
                value.playOnStart = effect->playOnStart;
                // 永続 Object ID から同じ粒子群の方向を再生成し、Frame 間で乱数系列を変えない
                constexpr std::uint32_t k_prime = 16777619u;
                std::uint32_t seed = 2166136261u;
                for (const auto ch : object.objectId)
                {
                    seed = (seed ^ static_cast<unsigned char>(ch)) * k_prime;
                }
                value.seed = seed;
            }
            if (const auto &line = object.line)
            {
                auto component = a_world.add_component<LineRendererComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                (*component.try_value())->local = *line;
            }
            if (const auto &spline = object.spline)
            {
                // 同じ Prefab でも配置先の親や Scale が異なるため、経路と距離表を実体ごとに所有する
                auto component = a_world.add_component<SplineComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto assigned = component.take_value()->set_points(spline->points, spline->isClosed, spline->motion);
                if (!assigned.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*assigned.try_error());
                }
            }
            if (const auto &navigation = object.navigation)
            {
                auto component = a_world.add_component<NavigationComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                auto &active = **component.try_value();
                active.settings = *navigation;
                active.destination = navigation->destination;
                if (navigation->role == NavigationRole::Agent && navigation->moveOnStart)
                {
                    active.status = NavigationStatus::Pending;
                }
            }
            if (const auto &element = object.gameUi)
            {
                auto component = a_world.add_component<GameUiComponent>(*entity.try_value());
                if (!component.has_value())
                {
                    return Result<SceneInstanceHandle>::failure(*component.try_error());
                }
                (*component.try_value())->element = *element;
                (*component.try_value())->value = element->initialValue;
            }
            auto active = a_world.set_active(*entity.try_value(), object.isActive);
            if (!active.has_value())
                return Result<SceneInstanceHandle>::failure(*active.try_error());
        }
        // 親が定義順で後方でも、生成済みのこの Instance 内の Handle に結び付けられる
        for (std::size_t index = 0; index < parents.size(); ++index)
        {
            if (!parents[index])
            {
                continue;
            }
            auto linked = a_world.set_parent(handles[index], handles[*parents[index]]);
            if (!linked.has_value())
            {
                return Result<SceneInstanceHandle>::failure(*linked.try_error());
            }
        }
        // 前方参照も同じ Scene 実体内で解決する。削除済みの注視先は未指定と区別して姿勢を保つ
        for (const auto &object : descriptor.objects)
        {
            if (!object.camera || !object.camera->rail)
            {
                continue;
            }
            const auto &rail = *object.camera->rail;
            auto entity = a_world.find_by_id(*instance.try_value(), object.objectId);
            if (!entity.has_value())
            {
                return Result<SceneInstanceHandle>::failure(*entity.try_error());
            }
            auto camera = a_world.get_component<CameraComponent>(entity.take_value());
            if (!camera.has_value())
            {
                return Result<SceneInstanceHandle>::failure(*camera.try_error());
            }
            const auto resolve = [&](const std::string &a_id)
            {
                auto reference = a_world.find_by_id(*instance.try_value(), a_id);
                return reference.has_value() ? reference.take_value() : EntityHandle{};
            };
            std::optional<EntityHandle> target;
            if (!rail.lookAtId.empty())
            {
                target = resolve(rail.lookAtId);
            }
            auto assigned = camera.take_value()->set_rail(rail.settings, resolve(rail.splineId), target);
            if (!assigned.has_value())
            {
                return Result<SceneInstanceHandle>::failure(*assigned.try_error());
            }
        }
        rollback.release();
        return instance;
    }
    catch (...)
    {
        return Result<SceneInstanceHandle>::failure({ErrorCategory::Fatal, "SceneInstantiation.exception"});
    }
}

/// @brief 元の定義を維持し、生成用の所有値だけに指定された Transform を反映する
Result<Scene> prepare_prefab(const Prefab &a_prefab, std::span<const PrefabTransformOverride> a_overrides)
{
    try
    {
        if (a_overrides.empty())
        {
            return Result<Scene>::success(a_prefab.objects());
        }
        auto descriptor = a_prefab.objects().descriptor();
        std::unordered_set<std::string_view> applied;
        for (const auto &entry : a_overrides)
        {
            const auto object = std::ranges::find(descriptor.objects, entry.objectId, &SceneObjectDescriptor::objectId);
            if (object == descriptor.objects.end() || !applied.insert(entry.objectId).second)
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "PrefabInstantiation.override_object"});
            }
            object->transform = entry.local;
        }
        // Camera の Transform など Object 固有の制約も、生成前に同じ規則で検証する
        return Scene::create(std::move(descriptor));
    }
    catch (const std::bad_alloc &)
    {
        return Result<Scene>::failure({ErrorCategory::PlatformFailure, "PrefabInstantiation.allocation"});
    }
}
} // namespace

Result<SceneInstanceHandle> instantiate_scene(const Scene &a_scene, World &a_world)
{
    return instantiate_objects(a_scene, a_world);
}

Result<SceneInstanceHandle> instantiate_prefab(const Prefab &a_prefab, World &a_world,
                                               std::span<const PrefabTransformOverride> a_overrides)
{
    if (a_overrides.empty())
    {
        return instantiate_objects(a_prefab.objects(), a_world);
    }
    auto prepared = prepare_prefab(a_prefab, a_overrides);
    if (!prepared.has_value())
    {
        return Result<SceneInstanceHandle>::failure(*prepared.try_error());
    }
    return instantiate_objects(*prepared.try_value(), a_world);
}

Result<std::unique_ptr<ObjectPool>> create_prefab_pool(const Prefab &a_prefab, World &a_world,
                                                       ObjectPoolSettings a_settings)
{
    try
    {
        // 増設時に呼出元の Prefab が破棄済みでも、事前生成と同じ定義を参照する
        return ObjectPool::create(a_world, a_settings, [prefab = a_prefab](World &a_target)
        {
            return instantiate_objects(prefab.objects(), a_target, true);
        });
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::unique_ptr<ObjectPool>>::failure({ErrorCategory::PlatformFailure, "PrefabPool.definition"});
    }
}

Result<void> defer_prefab(const Prefab &a_prefab, World &a_world,
                         std::span<const PrefabTransformOverride> a_overrides,
                         std::function<void(SceneInstanceHandle)> a_onCreated)
{
    auto prepared = prepare_prefab(a_prefab, a_overrides);
    if (!prepared.has_value())
    {
        return Result<void>::failure(*prepared.try_error());
    }
    try
    {
        return a_world.defer([objects = prepared.take_value(), onCreated = std::move(a_onCreated)](World &a_runtime) -> Result<void>
        {
            auto instance = instantiate_objects(objects, a_runtime);
            if (!instance.has_value())
            {
                return Result<void>::failure(*instance.try_error());
            }
            if (onCreated)
            {
                onCreated(*instance.try_value());
            }
            return Result<void>::success();
        });
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "PrefabInstantiation.defer_allocation"});
    }
}
} // namespace cue
