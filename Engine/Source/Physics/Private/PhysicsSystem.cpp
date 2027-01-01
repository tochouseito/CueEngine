#include <Physics/PhysicsSystem.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

// Jolt の公開 Header は基本型と Build 設定を最初に展開する必要がある
// clang-format off
#include <Jolt/Jolt.h>
// clang-format on

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include <Profiler/CpuZone.h>

#include <Assets/BuiltinMesh.h>
#include <Assets/ColliderGeometry.h>
#include <Assets/ResourceManager.h>
#include <Math/Transform.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace cue
{
namespace
{
constexpr JPH::ObjectLayer k_staticLayer = 0;
constexpr JPH::ObjectLayer k_movingLayer = 1;
constexpr JPH::ObjectLayer k_triggerLayer = 2;
constexpr JPH::ObjectLayer k_planarLayerOffset = 3;
constexpr JPH::uint k_layerCount = 2 * k_planarLayerOffset;
constexpr JPH::uint k_tempBytes = 4 * 1024 * 1024;
constexpr float k_minPlanarRotationLength = 1.0e-4f;
constexpr float k_castSkin = 1.0e-3f;

/// @brief XY 専用 Body と 3D Body を分離し、同じ空間の Moving だけを接触候補にする
[[nodiscard]] bool can_collide(JPH::ObjectLayer a_left, JPH::ObjectLayer a_right)
{
    return a_left / k_planarLayerOffset == a_right / k_planarLayerOffset &&
           (a_left % k_planarLayerOffset == k_movingLayer || a_right % k_planarLayerOffset == k_movingLayer);
}

/// @brief 物理 ObjectLayer を候補検索用の Layer に対応付ける
class BroadPhase final : public JPH::BroadPhaseLayerInterface
{
  public:
    /// @brief Static・Moving・Trigger の検索空間を個別に用意する
    [[nodiscard]] JPH::uint GetNumBroadPhaseLayers() const override
    {
        return k_layerCount;
    }

    /// @brief 物理 Body の Layer と同じ順序で BroadPhase Layer を割り当てる
    [[nodiscard]] JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer a_layer) const override
    {
        return JPH::BroadPhaseLayer(static_cast<JPH::BroadPhaseLayer::Type>(a_layer));
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    /// @brief 物理プロファイルの候補分類を識別できる名前で返す
    [[nodiscard]] const char *GetBroadPhaseLayerName(JPH::BroadPhaseLayer a_layer) const override
    {
        constexpr std::array names{"Static", "Moving", "Trigger", "Static2D", "Moving2D", "Trigger2D"};
        return names[static_cast<JPH::BroadPhaseLayer::Type>(a_layer)];
    }
#endif
};

/// @brief 物理反応が必要なペアと Moving が入る Trigger を候補に残す
class PairFilter final : public JPH::ObjectLayerPairFilter
{
  public:
    /// @brief Static・Trigger 同士を除き、Moving と組む Body を調べる
    [[nodiscard]] bool ShouldCollide(JPH::ObjectLayer a_left, JPH::ObjectLayer a_right) const override
    {
        return can_collide(a_left, a_right);
    }
};

/// @brief BroadPhase でも Body ペアと同じ条件を適用する
class BroadPhaseFilter final : public JPH::ObjectVsBroadPhaseLayerFilter
{
  public:
    /// @brief Static と Trigger の候補は Moving からだけ参照する
    [[nodiscard]] bool ShouldCollide(JPH::ObjectLayer a_layer, JPH::BroadPhaseLayer a_other) const override
    {
        return can_collide(a_layer, static_cast<JPH::BroadPhaseLayer::Type>(a_other));
    }
};

/// @brief Jolt が Process 内で共有する型登録を最初と最後の物理 World で管理する
struct Registry final
{
    std::mutex mutex;
    std::unique_ptr<JPH::Factory> factory;
    std::size_t users = 0;
};

/// @brief Physics の内部だけで Jolt の登録状態を共有する
[[nodiscard]] Registry &registry()
{
    static Registry state;
    return state;
}

/// @brief 登録を保持する World の数を管理し、Body と Job の破棄後に登録を解放する
class Registration final
{
  public:
    /// @brief 型登録を所有しない状態で初期化する
    Registration() = default;

    /// @brief 最後の物理 World の場合に Jolt の型登録を解放する
    ~Registration()
    {
        if (!m_acquired)
        {
            return;
        }
        auto &state = registry();
        const std::lock_guard lock(state.mutex);
        if (--state.users == 0)
        {
            JPH::UnregisterTypes();
            JPH::Factory::sInstance = nullptr;
            state.factory.reset();
        }
    }

    Registration(const Registration &) = delete;
    Registration &operator=(const Registration &) = delete;
    /// @brief 初期化が完了した型登録の寿命を物理 World に移す
    Registration(Registration &&a_other) noexcept : m_acquired(std::exchange(a_other.m_acquired, false))
    {
    }

    /// @brief 最初の World が allocator と Factory を構築する
    [[nodiscard]] Result<void> acquire()
    {
        auto &state = registry();
        const std::lock_guard lock(state.mutex);
        if (state.users == 0)
        {
            if (JPH::Factory::sInstance != nullptr)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Physics.Jolt.factory_in_use"});
            }
            JPH::RegisterDefaultAllocator();
            state.factory = std::make_unique<JPH::Factory>();
            JPH::Factory::sInstance = state.factory.get();
            try
            {
                JPH::RegisterTypes();
            }
            catch (...)
            {
                // 初期化途中の失敗で次の World が Factory を確保できなくなるのを防ぐ
                JPH::UnregisterTypes();
                JPH::Factory::sInstance = nullptr;
                state.factory.reset();
                return Result<void>::failure({ErrorCategory::Fatal, "Physics.Jolt.register_types"});
            }
        }
        ++state.users;
        m_acquired = true;
        return Result<void>::success();
    }

  private:
    bool m_acquired = false;
};

/// @brief 同じ Slot の別世代を別の物理 Entity として扱う
[[nodiscard]] auto entity_key(const EntityHandle &a_entity)
{
    return std::tie(a_entity.world, a_entity.index, a_entity.generation);
}

/// @brief Entity のアドレスに依存せず、複数の Scene を一定の順序で比較する
struct EntityLess final
{
    /// @brief World と世代を含めて Entity を比較する
    [[nodiscard]] bool operator()(const EntityHandle &a_left, const EntityHandle &a_right) const
    {
        return entity_key(a_left) < entity_key(a_right);
    }
};

/// @brief World 側へ通知するため物理 Body から所有情報を切り離したペア
struct ContactPair final
{
    EntityHandle first;
    EntityHandle second;
    bool isTrigger = false;

    /// @brief Body の並び・接触点数に関係なく Entity ペアを比較する
    [[nodiscard]] bool operator==(const ContactPair &) const = default;

    /// @brief Jolt の Worker 完了順に依存しない通知順へ揃える
    [[nodiscard]] bool operator<(const ContactPair &a_other) const
    {
        return std::tuple{entity_key(first), entity_key(second), isTrigger} <
               std::tuple{entity_key(a_other.first), entity_key(a_other.second), a_other.isTrigger};
    }
};

/// @brief Runtime の Quaternion を Jolt の演算に渡す
[[nodiscard]] JPH::Quat to_jolt(const math::floatQuaternion &a_rotation)
{
    return {a_rotation.x, a_rotation.y, a_rotation.z, a_rotation.w};
}

/// @brief Runtime の Vector を Jolt の演算に渡す
[[nodiscard]] JPH::Vec3 to_jolt(const math::float3 &a_vector)
{
    return {a_vector.x, a_vector.y, a_vector.z};
}

/// @brief Jolt の位置を Runtime の Vector に戻す
[[nodiscard]] math::float3 from_jolt(JPH::RVec3Arg a_vector)
{
    return {static_cast<float>(a_vector.GetX()), static_cast<float>(a_vector.GetY()),
            static_cast<float>(a_vector.GetZ())};
}

/// @brief Jolt が確定した姿勢を Runtime の Quaternion に戻す
[[nodiscard]] math::floatQuaternion from_jolt(JPH::QuatArg a_rotation)
{
    return {a_rotation.GetX(), a_rotation.GetY(), a_rotation.GetZ(), a_rotation.GetW()};
}

/// @brief 物理 Shape へ反映した Component の値。変更時は Body を作り直す
struct BodySettings final
{
    ColliderShape shape = ColliderShape::Box;
    math::float3 halfExtents{};
    float radius = 0.0f;
    float halfHeight = 0.0f;
    float mass = 1.0f;
    RigidBodyMotion motion = RigidBodyMotion::Static;
    bool useGravity = false;
    bool isTrigger = false;
    bool continuousTrigger = false;
    std::uint32_t triggerLayers = ~std::uint32_t{0};
    std::uint8_t layer = 0;
    std::optional<std::uint32_t> modelMeshIndex;
    std::shared_ptr<const ModelResource> model;
    std::array<JPH::Vec3, 3> meshBasis{};

    /// @brief World 行列の回転丸めだけで Body を再生成しないよう寸法を比較する
    [[nodiscard]] bool matches(const BodySettings &a_other) const
    {
        const auto same = [](float a_left, float a_right)
        {
            const float scale = (std::max)(std::abs(a_left), std::abs(a_right));
            return std::abs(a_left - a_right) <= scale * 1.0e-5f;
        };
        if (shape != a_other.shape || motion != a_other.motion || mass != a_other.mass ||
            useGravity != a_other.useGravity || isTrigger != a_other.isTrigger)
        {
            return false;
        }
        if (shape == ColliderShape::Box || shape == ColliderShape::Box2D)
        {
            return same(halfExtents.x, a_other.halfExtents.x) && same(halfExtents.y, a_other.halfExtents.y) &&
                   same(halfExtents.z, a_other.halfExtents.z);
        }
        if (shape == ColliderShape::Mesh)
        {
            return model == a_other.model && modelMeshIndex == a_other.modelMeshIndex &&
                   meshBasis[0].IsClose(a_other.meshBasis[0]) && meshBasis[1].IsClose(a_other.meshBasis[1]) &&
                   meshBasis[2].IsClose(a_other.meshBasis[2]);
        }
        return same(radius, a_other.radius) && (shape == ColliderShape::Sphere || same(halfHeight, a_other.halfHeight));
    }
};

/// @brief Entity ごとに Jolt Body と、その作成時の設定を保持する
struct BodyRecord final
{
    EntityHandle entity;
    JPH::BodyID id;
    BodySettings settings;
    std::uint64_t tick = 0;
};

/// @brief Jolt Worker が報告した接触を物理ステップ終了まで蓄える
class ContactCollector final : public JPH::ContactListener
{
  public:
    /// @brief 前のステップの記録を取り出した後に次の記録を準備する
    void begin()
    {
        m_pairs.clear();
        m_failed = false;
    }

    /// @brief 初めて検出された接触を記録する
    void OnContactAdded(const JPH::Body &a_first, const JPH::Body &a_second, const JPH::ContactManifold &,
                        JPH::ContactSettings &) override
    {
        record(a_first, a_second);
    }

    /// @brief 継続して検出された接触を同じ形式で記録する
    void OnContactPersisted(const JPH::Body &a_first, const JPH::Body &a_second, const JPH::ContactManifold &,
                            JPH::ContactSettings &) override
    {
        record(a_first, a_second);
    }

    /// @brief Jolt::Update の終了後にだけ記録を借用する
    [[nodiscard]] std::vector<ContactPair> &pairs() noexcept
    {
        return m_pairs;
    }

    /// @brief Worker 内で起きた確保失敗を Owner Thread へ返す
    [[nodiscard]] bool failed() const noexcept
    {
        return m_failed;
    }

  private:
    /// @brief 生存中の BodyRecord から EntityHandle だけを複製する
    void record(const JPH::Body &a_first, const JPH::Body &a_second)
    {
        // BodyRecord は map の Node が所有する。Update 中は Node の追加・削除を行わない
        const auto &first = *reinterpret_cast<const BodyRecord *>(a_first.GetUserData());
        const auto &second = *reinterpret_cast<const BodyRecord *>(a_second.GetUserData());
        ContactPair pair{first.entity, second.entity, a_first.IsSensor() || a_second.IsSensor()};
        if (EntityLess{}(pair.second, pair.first))
        {
            std::swap(pair.first, pair.second);
        }
        const std::lock_guard lock(m_mutex);
        try
        {
            m_pairs.push_back(pair);
        }
        catch (...)
        {
            m_failed = true;
        }
    }

    std::mutex m_mutex;
    std::vector<ContactPair> m_pairs;
    bool m_failed = false;
};

/// @brief 自分自身と Trigger を Kinematic の移動制限から外す
class QueryFilter final : public JPH::BodyFilter
{
  public:
    /// @brief ShapeCast で無視する自身の Body を受け取る
    explicit QueryFilter(const JPH::BodyID &a_self, bool a_includesTriggers = false,
                         std::optional<bool> a_isPlanar = {}, World *a_world = nullptr,
                         std::uint32_t a_layers = ~std::uint32_t{0})
        : m_self(a_self), m_isPlanar(a_isPlanar), m_includesTriggers(a_includesTriggers),
          m_world(a_world), m_layers(a_layers)
    {
    }

    /// @brief Lock する前に自身を除外する
    [[nodiscard]] bool ShouldCollide(const JPH::BodyID &a_body) const override
    {
        return a_body != m_self;
    }

    /// @brief Trigger は壁に相当する反応を起こさない
    [[nodiscard]] bool ShouldCollideLocked(const JPH::Body &a_body) const override
    {
        if ((!m_includesTriggers && a_body.IsSensor()) ||
            (m_isPlanar && *m_isPlanar != (a_body.GetObjectLayer() >= k_planarLayerOffset)))
        {
            return false;
        }
        if (!m_world)
        {
            return true;
        }
        // Script が同じ Tick 内で無効化・破棄した Entity を確定済み Body から除く
        const auto *record = reinterpret_cast<const BodyRecord *>(a_body.GetUserData());
        const auto active = m_world->is_active(record->entity);
        if (!active.has_value() || !*active.try_value())
        {
            return false;
        }
        const auto collider = m_world->get_component<const ColliderComponent>(record->entity);
        if (!collider.has_value())
        {
            return false;
        }
        const auto &value = **collider.try_value();
        return value.is_active() && value.layer < k_physicsLayerCount &&
               (m_layers & (std::uint32_t{1} << value.layer)) != 0;
    }

  private:
    JPH::BodyID m_self;
    std::optional<bool> m_isPlanar;
    bool m_includesTriggers;
    World *m_world;
    std::uint32_t m_layers;
};

/// @brief 同じ Mesh の複数三角形が重なっても、Body ごとに 1 件だけ保持する
class OverlapBodies final : public JPH::CollideShapeCollector
{
  public:
    /// @brief 接触の幾何情報を保持せず、Body の識別子だけを抽出する
    void AddHit(const JPH::CollideShapeResult &a_hit) override
    {
        bodies.insert(a_hit.mBodyID2);
    }

    std::set<JPH::BodyID> bodies;
};

/// @brief 移動を妨げる接触だけから最初のヒットを選ぶ
class BlockingCast final : public JPH::CastShapeCollector
{
  public:
    /// @brief 床などに平行な移動を接触方向の比較で通す
    explicit BlockingCast(JPH::Vec3Arg a_displacement) : m_displacement(a_displacement)
    {
    }

    /// @brief 接触面から離れる場合や、面に沿う候補を除外する
    void AddHit(const JPH::ShapeCastResult &a_hit) override
    {
        const auto axis = a_hit.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero());
        const float newFraction = (std::max)(0.0f, a_hit.mFraction);
        if (m_displacement.Dot(axis) <= 1.0e-6f || newFraction >= fraction)
        {
            return;
        }
        fraction = newFraction;
        body = a_hit.mBodyID2;
        normal = -axis;
        UpdateEarlyOutFraction(fraction);
    }

    float fraction = 1.0f;
    JPH::BodyID body;
    JPH::Vec3 normal = JPH::Vec3::sZero();

  private:
    JPH::Vec3 m_displacement;
};

/// @brief 次の Step に反映するワールド姿勢と親の階層位置
struct Pose final
{
    math::float4x4 matrix = math::float4x4::identity();
    math::floatQuaternion rotation{};
    std::size_t depth = 0;
    bool hasMovingAncestor = false;
    bool hasMovingBodyInHierarchy = false;
};

using poseMap = std::map<EntityHandle, Pose, EntityLess>;

/// @brief Script 更新直後の Local を使い、親から順に現在の World 姿勢を計算する
[[nodiscard]] Result<Pose> resolve_pose(World &a_world, EntityHandle a_entity, poseMap &a_poses)
{
    struct Ancestor final
    {
        EntityHandle entity;
        math::floatTransform local;
    };
    std::vector<Ancestor> path;
    Pose pose;
    for (auto entity = std::optional{a_entity}; entity;)
    {
        if (auto cached = a_poses.find(*entity); cached != a_poses.end())
        {
            pose = cached->second;
            break;
        }
        auto transform = a_world.get_component<const TransformComponent>(*entity);
        if (!transform.has_value())
        {
            return Result<Pose>::failure(*transform.try_error());
        }
        path.push_back({*entity, (*transform.try_value())->local()});
        auto parent = a_world.parent(*entity);
        if (!parent.has_value())
        {
            return Result<Pose>::failure(*parent.try_error());
        }
        entity = parent.take_value();
    }
    for (auto it = path.rbegin(); it != path.rend(); ++it)
    {
        auto matrix = it->local.to_matrix();
        if (!matrix.has_value())
        {
            return Result<Pose>::failure(*matrix.try_error());
        }
        auto rotation = math::normalize(it->local.rotation);
        if (!rotation.has_value())
        {
            return Result<Pose>::failure(*rotation.try_error());
        }
        pose.matrix = *matrix.try_value() * pose.matrix;
        pose.rotation = pose.rotation * *rotation.try_value();
        ++pose.depth;
        pose.hasMovingAncestor = pose.hasMovingBodyInHierarchy;
        if (!pose.hasMovingBodyInHierarchy)
        {
            auto body = a_world.find_component<const RigidBodyComponent>(it->entity);
            if (!body.has_value())
            {
                return Result<Pose>::failure(*body.try_error());
            }
            const auto *value = *body.try_value();
            pose.hasMovingBodyInHierarchy = value && value->is_active() && value->motion != RigidBodyMotion::Static;
        }
        a_poses.emplace(it->entity, pose);
    }
    return Result<Pose>::success(pose);
}

/// @brief 確定前の Entity 側入力。Jolt の Body ID と独立に収集する
struct BodyInput final
{
    EntityHandle entity;
    BodySettings settings;
    JPH::RVec3 center;
    JPH::Quat rotation;
    JPH::Vec3 centerOffset;
    std::size_t depth = 0;
    float planarVisualDepth = 0.0f;
};

/// @brief 検証済みの World 寸法と剛体設定を Jolt の入力に変換する
[[nodiscard]] Result<BodyInput> body_input(EntityHandle a_entity, const Pose &a_pose,
                                           const ColliderComponent &a_collider, const ColliderGeometry &a_geometry,
                                           const RigidBodyComponent *a_rigidBody)
{
    BodyInput input;
    input.entity = a_entity;
    input.depth = a_pose.depth;
    auto &settings = input.settings;
    settings.shape = a_collider.shape;
    settings.isTrigger = a_collider.isTrigger;
    settings.continuousTrigger = a_collider.continuousTrigger;
    settings.layer = a_collider.layer;
    settings.triggerLayers = a_collider.triggerLayers;
    if (a_rigidBody && a_rigidBody->is_active())
    {
        settings.motion = a_rigidBody->motion;
        settings.mass = a_rigidBody->mass;
        settings.useGravity = a_rigidBody->useGravity;
    }
    if (settings.motion != RigidBodyMotion::Static && settings.motion != RigidBodyMotion::Kinematic &&
        settings.motion != RigidBodyMotion::Dynamic)
    {
        return Result<BodyInput>::failure({ErrorCategory::InvalidArgument, "Physics.body.motion"});
    }
    if (settings.motion == RigidBodyMotion::Dynamic && (!std::isfinite(settings.mass) || settings.mass <= 0.0f))
    {
        return Result<BodyInput>::failure({ErrorCategory::InvalidArgument, "Physics.body.mass"});
    }

    const auto &m = a_pose.matrix.values;
    settings.halfExtents = a_geometry.halfExtents;
    settings.radius = a_geometry.radius;
    settings.halfHeight = a_geometry.halfHeight;
    auto rotation = math::normalize(a_pose.rotation);
    if (!rotation.has_value())
    {
        return Result<BodyInput>::failure(*rotation.try_error());
    }
    input.center = JPH::RVec3(to_jolt(a_geometry.center));
    input.rotation = to_jolt(*rotation.try_value());
    const auto origin = JPH::RVec3(m[3][0], m[3][1], m[3][2]);
    if (settings.shape == ColliderShape::Box2D)
    {
        const auto z = input.rotation.GetZ();
        const auto w = input.rotation.GetW();
        const auto length = std::hypot(z, w);
        input.rotation = length > k_minPlanarRotationLength ? JPH::Quat(0, 0, z / length, w / length)
                                                            : JPH::Quat::sIdentity();
    }
    if (settings.shape == ColliderShape::Mesh)
    {
        if (settings.isTrigger || settings.motion != RigidBodyMotion::Static)
        {
            return Result<BodyInput>::failure({ErrorCategory::InvalidArgument, "Physics.mesh_collider.motion"});
        }
        for (std::size_t axis = 0; axis < settings.meshBasis.size(); ++axis)
        {
            settings.meshBasis[axis] = input.rotation.Conjugated() * JPH::Vec3(m[axis][0], m[axis][1], m[axis][2]);
        }
    }
    // 親の Scale・鏡映を反映した Offset を Body の局所回転に戻す
    input.centerOffset = input.rotation.Conjugated() * JPH::Vec3(input.center - origin);
    if (settings.shape == ColliderShape::Box2D)
    {
        // 表示上の奥行きに関係なく、Box2D は全て同じ XY 平面で衝突させる
        input.planarVisualDepth = m[3][2];
        input.center.SetZ(0);
        input.centerOffset.SetZ(0);
    }
    return Result<BodyInput>::success(input);
}

/// @brief Model の指定部分から静的三角形 Collider を作る。反転した Transform では面の外向きを保つ
[[nodiscard]] JPH::Shape::ShapeResult create_mesh_shape(const BodySettings &a_settings)
{
    const auto &mesh = *a_settings.model->mesh;
    const auto positions = mesh.positions();
    const auto &basis = a_settings.meshBasis;
    const bool isMirrored = basis[0].Cross(basis[1]).Dot(basis[2]) < 0.0f;
    const auto *section = a_settings.modelMeshIndex ? &a_settings.model->asset.meshes[*a_settings.modelMeshIndex] : nullptr;
    const auto firstVertex = section ? section->firstVertex : 0u;
    const auto vertexCount = section ? section->vertexCount : positions.size();
    JPH::VertexList vertices;
    vertices.reserve(vertexCount);
    for (const auto &position : positions.subspan(firstVertex, vertexCount))
    {
        JPH::Float3 vertex;
        (basis[0] * position.x + basis[1] * position.y + basis[2] * position.z).StoreFloat3(&vertex);
        vertices.push_back(vertex);
    }

    JPH::IndexedTriangleList triangles;
    const auto append = [&](std::uint32_t a_first, std::uint32_t a_count)
    {
        const auto narrow = mesh.indices16();
        const auto wide = mesh.indices32();
        const auto index = [&](std::uint32_t a_offset) -> std::uint32_t
        {
            return (narrow.empty() ? wide[a_offset] : narrow[a_offset]) - firstVertex;
        };
        for (std::uint32_t offset = a_first; offset < a_first + a_count; offset += 3)
        {
            triangles.emplace_back(index(offset), index(offset + (isMirrored ? 2u : 1u)),
                                   index(offset + (isMirrored ? 1u : 2u)), 0u);
        }
    };
    if (section)
    {
        for (const auto &submesh : section->submeshes)
        {
            append(submesh.firstIndex, submesh.indexCount);
        }
    }
    else
    {
        append(0, mesh.index_count());
    }
    return JPH::MeshShapeSettings(std::move(vertices), std::move(triangles)).Create();
}

/// @brief 検証済みの World 寸法から Jolt の Shape を構築する
[[nodiscard]] Result<JPH::ShapeRefC> create_shape(const BodySettings &a_settings)
{
    using shapeResult = Result<JPH::ShapeRefC>;
    JPH::Shape::ShapeResult created;
    switch (a_settings.shape)
    {
    case ColliderShape::Box:
    case ColliderShape::Box2D:
    {
        const auto &size = a_settings.halfExtents;
        const float radius = (std::min)(0.05f, (std::min)({size.x, size.y, size.z}) * 0.25f);
        created = JPH::BoxShapeSettings(to_jolt(size), radius).Create();
        break;
    }
    case ColliderShape::Sphere:
        created = JPH::SphereShapeSettings(a_settings.radius).Create();
        break;
    case ColliderShape::Capsule:
        created = JPH::CapsuleShapeSettings(a_settings.halfHeight, a_settings.radius).Create();
        break;
    case ColliderShape::Mesh:
        created = create_mesh_shape(a_settings);
        break;
    default:
        return shapeResult::failure({ErrorCategory::InvalidArgument, "Physics.collider.shape"});
    }
    if (!created.IsValid())
    {
        return shapeResult::failure({ErrorCategory::InvalidArgument, "Physics.Jolt.shape"});
    }
    return shapeResult::success(JPH::ShapeRefC(created.Get().GetPtr()));
}

/// @brief Static の Trigger は移動 Body の睡眠に依存しないセンサーとして動かす
[[nodiscard]] JPH::EMotionType motion_type(const BodySettings &a_settings)
{
    if (a_settings.motion == RigidBodyMotion::Dynamic)
    {
        return JPH::EMotionType::Dynamic;
    }
    if (a_settings.isTrigger || a_settings.motion == RigidBodyMotion::Kinematic)
    {
        return JPH::EMotionType::Kinematic;
    }
    return JPH::EMotionType::Static;
}

/// @brief Jolt の依存物を World 側の物理状態より長く所有する
struct PhysicsWorld final
{
    /// @brief Jolt の割り当てを行う前に型登録を保持する
    explicit PhysicsWorld(Registration a_registration) : registration(std::move(a_registration))
    {
    }

    Registration registration;
    BroadPhase broadPhase;
    BroadPhaseFilter broadPhaseFilter;
    PairFilter pairFilter;
    ContactCollector contacts;
    JPH::JobSystemThreadPool jobs;
    JPH::TempAllocatorImplWithMallocFallback temp{k_tempBytes};
    JPH::PhysicsSystem system;

    /// @brief Factory 登録が有効な間だけ Jolt World を作る
    [[nodiscard]] static Result<std::unique_ptr<PhysicsWorld>> create(const PhysicsSettings &a_settings)
    {
        using worldResult = Result<std::unique_ptr<PhysicsWorld>>;
        try
        {
            // Jolt の Member は生成時にも Allocator を使うため、登録を先に済ませる
            Registration registered;
            auto acquired = registered.acquire();
            if (!acquired.has_value())
            {
                return worldResult::failure(*acquired.try_error());
            }
            auto world = std::make_unique<PhysicsWorld>(std::move(registered));
            const int jobThreads = static_cast<int>(a_settings.maxWorkers);
            world->jobs.Init(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, jobThreads);
            world->system.Init(a_settings.maxBodies, 0, a_settings.maxBodyPairs, a_settings.maxContacts,
                               world->broadPhase, world->broadPhaseFilter, world->pairFilter);
            world->system.SetContactListener(&world->contacts);
            return worldResult::success(std::move(world));
        }
        catch (...)
        {
            return worldResult::failure({ErrorCategory::Fatal, "Physics.Jolt.initialize"});
        }
    }
};

/// @brief CueEngine の World と Jolt の Body を 1 Tick 単位で同期する
class PhysicsSystem final : public PhysicsSimulation
{
  public:
    /// @brief 接触結果の通知経路を所有する
    explicit PhysicsSystem(std::function<Result<void>(World &, std::span<const CollisionEvent>)> a_dispatch,
                           ResourceManager *a_assets, PhysicsSettings a_settings)
        : m_dispatch(std::move(a_dispatch)), m_assets(a_assets), m_settings(a_settings)
    {
    }

    /// @brief Script の移動要求が揃った後に物理を進める
    [[nodiscard]] WorldSystemDesc describe() const override
    {
        WorldSystemDesc description;
        description.id = "cue.physics";
        description.phase = WorldSystemPhase::PostUpdate;
        return description;
    }

    /// @brief Script の start による移動前の中心を、最初の物理更新まで保持する
    [[nodiscard]] Result<void> initialize(World &a_world) override;
    /// @brief 確定した時間だけ Jolt World を進め、接触を Owner Thread に返す
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) override;
    /// @brief 返却した物体の速度・予約した力・接触履歴を通知完了後に取り除く
    [[nodiscard]] Result<void> on_pool_returns(World &a_world) override;

    /// @brief Script や他の World から Jolt の状態を参照できなくして回収する
    [[nodiscard]] Result<void> shutdown(World &) override;
    /// @brief World の物理姿勢で最も近い接触を選ぶ
    [[nodiscard]] Result<std::optional<PhysicsRayHit>> raycast(World &a_world, const PhysicsRay &a_ray) override;
    /// @brief 初期接触を含む Shape Cast の最初のヒットを返す
    [[nodiscard]] Result<std::optional<PhysicsRayHit>> cast_shape(World &a_world, const PhysicsShapeCast &a_cast) override;
    /// @brief 規定の Layer Mask に該当する Box 内の Entity を返す
    [[nodiscard]] Result<std::vector<EntityHandle>> overlap_box(World &a_world,
                                                               const PhysicsBoxOverlap &a_overlap) override;
    /// @brief この Tick の物理計算へ力を集める
    [[nodiscard]] Result<void> add_force(World &a_world, EntityHandle a_entity, math::float3 a_force) override;
    /// @brief この Tick の物理計算へ力積を集める
    [[nodiscard]] Result<void> add_impulse(World &a_world, EntityHandle a_entity, math::float3 a_impulse) override;

  private:
    /// @brief 同期済みの親子姿勢と Collider の Offset から初回 Sweep の始点を確定する
    [[nodiscard]] Result<void> remember_center(EntityHandle a_entity, const ColliderComponent &a_collider,
                                               const TransformComponent &a_transform);
    /// @brief 初回のクエリを Script の start から呼べるよう Body を準備する
    [[nodiscard]] Result<void> prepare_query(World &a_world);
    /// @brief Entity の現在設定を集め、失効した Collider を識別する
    [[nodiscard]] Result<void> collect(World &a_world, std::uint64_t a_tick);
    /// @brief Jolt の型登録と物理 World を最初の Collider が必要になった時に作る
    [[nodiscard]] Result<void> ensure_world();
    /// @brief Component の変更を現在の物理 Body へ反映する
    [[nodiscard]] Result<void> sync_bodies(std::uint64_t a_tick);
    /// @brief 物理反応が必要な Body の移動を Jolt の ShapeCast で制限する
    [[nodiscard]] JPH::RVec3 kinematic_target(const BodyInput &a_input, const BodyRecord &a_body);
    /// @brief 別 Thread の Jolt 更新が完了した後、移動結果を Local に戻す
    [[nodiscard]] Result<void> publish(World &a_world);
    /// @brief 更新前後のペア差分をスクリプトへ渡す
    [[nodiscard]] Result<void> dispatch(World &a_world);
    /// @brief 描画 Mesh と同じ永続参照を、衝突形状が必要になった時だけ解決する
    [[nodiscard]] Result<void> resolve_mesh(World &a_world, BodyInput &a_input);
    /// @brief 作成前の Dynamic Body も含めて次の物理境界まで力を保持する
    [[nodiscard]] Result<void> enqueue_force(World &a_world, EntityHandle a_entity, math::float3 a_value,
                                             bool a_isImpulse);
    /// @brief Collider の構造を確定した後、生存している動的剛体へ予約した力を適用する
    void apply_pending_forces();

    std::function<Result<void>(World &, std::span<const CollisionEvent>)> m_dispatch;
    ResourceManager *m_assets;
    PhysicsSettings m_settings;
    struct Force final
    {
        EntityHandle entity;
        math::float3 value;
        bool isImpulse;
    };
    std::vector<Force> m_forces;
    bool m_isStopped = false;
    std::map<EntityHandle, math::float3, EntityLess> m_initialCenters;
    std::map<EntityHandle, BodyRecord, EntityLess> m_bodies;
    std::unique_ptr<PhysicsWorld> m_physics;
    std::vector<BodyInput> m_inputs;
    /// @brief 移動の各区間について壁で止まる手前までを検査する
    void sweep_triggers(const BodyRecord &a_body, JPH::RVec3Arg a_start, JPH::Vec3Arg a_delta, JPH::QuatArg a_rotation);
    bool m_hasSweeps = false;
    std::vector<ContactPair> m_crossings;
    std::vector<ContactPair> m_previous;
    std::vector<CollisionEvent> m_events;
};

Result<void> PhysicsSystem::remember_center(EntityHandle a_entity, const ColliderComponent &a_collider,
                                            const TransformComponent &a_transform)
{
    if (a_collider.isTrigger || m_initialCenters.contains(a_entity))
    {
        return Result<void>::success();
    }
    auto center = math::transform_point(a_collider.offset, a_transform.world_matrix());
    if (!center.has_value())
    {
        return Result<void>::failure(*center.try_error());
    }
    m_initialCenters.emplace(a_entity, center.take_value());
    return Result<void>::success();
}

Result<void> PhysicsSystem::initialize(World &a_world)
{
    // start 内の問い合わせですでに Body を登録した場合は、その位置を使う
    if (m_physics)
    {
        return Result<void>::success();
    }
    return a_world.for_each<const RigidBodyComponent, const ColliderComponent, const TransformComponent>(
        [&](EntityHandle a_entity, const RigidBodyComponent &a_body, const ColliderComponent &a_collider,
            const TransformComponent &a_transform)
        {
            return a_body.motion == RigidBodyMotion::Kinematic ? remember_center(a_entity, a_collider, a_transform)
                                                               : Result<void>::success();
        });
}

Result<void> PhysicsSystem::update(World &a_world, const WorldUpdateContext &a_context)
{
    CUE_PROFILE_ZONE(zoneUpdate, "Physics.Update");
    const float delta = std::chrono::duration<float>(a_context.deltaTime).count();
    if (delta == 0.0f)
    {
        return Result<void>::success();
    }
    if (!std::isfinite(delta) || delta < 0.0f)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Physics.delta_time"});
    }
    auto inputs = collect(a_world, a_context.tick);
    if (!inputs.has_value())
    {
        return inputs;
    }
    if (!m_physics && m_inputs.empty())
    {
        m_initialCenters.clear();
        m_forces.clear();
        return Result<void>::success();
    }

    auto initialized = ensure_world();
    if (!initialized.has_value())
    {
        return initialized;
    }
    m_crossings.clear();
    m_hasSweeps = m_dispatch && std::ranges::any_of(m_inputs, [](const BodyInput &a_input)
    { return a_input.settings.isTrigger && a_input.settings.continuousTrigger; });
    m_physics->contacts.begin();
    auto synced = sync_bodies(a_context.tick);
    if (!synced.has_value())
    {
        return synced;
    }
    apply_pending_forces();
    const auto physicsError = [&]
    {
        CUE_PROFILE_ZONE(zoneJoltStep, "Physics.JoltStep");
        return m_physics->system.Update(delta, static_cast<int>(m_settings.collisionSteps), &m_physics->temp, &m_physics->jobs);
    }();
    if (physicsError != JPH::EPhysicsUpdateError::None)
    {
        return Result<void>::failure(
            {ErrorCategory::PlatformFailure, "Physics.Jolt.update", static_cast<std::int64_t>(physicsError)});
    }
    if (m_physics->contacts.failed())
    {
        return Result<void>::failure({ErrorCategory::Fatal, "Physics.contact_queue"});
    }

    auto published = publish(a_world);
    if (!published.has_value())
    {
        return published;
    }
    return dispatch(a_world);
}

Result<void> PhysicsSystem::on_pool_returns(World &a_world)
{
    const auto returned = [&](EntityHandle a_entity) { return a_world.was_returned(a_entity); };
    const auto expiredPair = [&](const ContactPair &a_pair)
    { return returned(a_pair.first) || returned(a_pair.second); };
    // 通常の削除で必要な Exit まで消さない。返却した世代だけを次回の差分から外す
    std::erase_if(m_previous, expiredPair);
    std::erase_if(m_crossings, expiredPair);
    std::erase_if(m_forces, [&](const Force &a_force) { return returned(a_force.entity); });
    std::erase_if(m_initialCenters, [&](const auto &a_entry) { return returned(a_entry.first); });
    std::erase_if(m_inputs, [&](const BodyInput &a_input) { return returned(a_input.entity); });
    // コールバックへ渡した m_events の借用はこの境界までに終了している
    m_events.clear();
    if (m_physics)
    {
        auto &bodies = m_physics->system.GetBodyInterface();
        std::erase_if(m_bodies, [&](const auto &a_entry)
        {
            if (!returned(a_entry.first))
            {
                return false;
            }
            bodies.RemoveBody(a_entry.second.id);
            bodies.DestroyBody(a_entry.second.id);
            return true;
        });
    }
    return Result<void>::success();
}

Result<void> PhysicsSystem::shutdown(World &)
{
    // Jolt が BodyRecord を借用するため、物理 World を先に回収する
    m_physics.reset();
    m_initialCenters.clear();
    m_bodies.clear();
    m_inputs.clear();
    m_previous.clear();
    m_events.clear();
    m_forces.clear();
    m_isStopped = true;
    return Result<void>::success();
}

Result<void> PhysicsSystem::prepare_query(World &a_world)
{
    if (m_isStopped)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Physics.query.stopped"});
    }
    if (m_physics)
    {
        return Result<void>::success();
    }
    auto collected = collect(a_world, 0);
    if (!collected.has_value() || m_inputs.empty())
    {
        return collected;
    }
    auto initialized = ensure_world();
    if (!initialized.has_value())
    {
        return initialized;
    }
    return sync_bodies(0);
}

Result<std::optional<PhysicsRayHit>> PhysicsSystem::raycast(World &a_world, const PhysicsRay &a_ray)
{
    using rayResult = Result<std::optional<PhysicsRayHit>>;
    const float length = std::hypot(a_ray.direction.x, a_ray.direction.y, a_ray.direction.z);
    if (!std::isfinite(length) || length <= 0.0f || !std::isfinite(a_ray.distance) || a_ray.distance <= 0.0f ||
        !std::isfinite(a_ray.origin.x) || !std::isfinite(a_ray.origin.y) || !std::isfinite(a_ray.origin.z))
    {
        return rayResult::failure({ErrorCategory::InvalidArgument, "Physics.raycast.ray"});
    }
    auto prepared = prepare_query(a_world);
    if (!prepared.has_value())
    {
        return rayResult::failure(*prepared.try_error());
    }
    if (!m_physics || a_ray.layers == 0)
    {
        return rayResult::success(std::nullopt);
    }
    const JPH::RRayCast ray(JPH::RVec3(to_jolt(a_ray.origin)),
                           (to_jolt(a_ray.direction) / length) * a_ray.distance);
    JPH::RayCastResult hit;
    const auto ignored = m_bodies.find(a_ray.ignored);
    const QueryFilter filter(ignored == m_bodies.end() ? JPH::BodyID{} : ignored->second.id,
                             a_ray.includesTriggers, {}, &a_world, a_ray.layers);
    if (!m_physics->system.GetNarrowPhaseQuery().CastRay(ray, hit, {}, {}, filter))
    {
        return rayResult::success(std::nullopt);
    }
    const JPH::BodyLockRead locked(m_physics->system.GetBodyLockInterface(), hit.mBodyID);
    if (!locked.Succeeded())
    {
        return rayResult::failure({ErrorCategory::InvalidState, "Physics.raycast.body_lock"});
    }
    const auto &body = locked.GetBody();
    const auto &record = *reinterpret_cast<const BodyRecord *>(body.GetUserData());
    const auto position = ray.GetPointOnRay(hit.mFraction);
    const auto normal = body.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, position);
    return rayResult::success(PhysicsRayHit{record.entity, from_jolt(position),
                                            from_jolt(JPH::RVec3(normal)), hit.mFraction * a_ray.distance});
}

Result<std::optional<PhysicsRayHit>> PhysicsSystem::cast_shape(World &a_world, const PhysicsShapeCast &a_cast)
{
    using castResult = Result<std::optional<PhysicsRayHit>>;
    const auto &path = a_cast.path;
    const auto length = std::hypot(path.direction.x, path.direction.y, path.direction.z);
    if (!std::isfinite(length) || length <= 0.0f || !std::isfinite(path.distance) || path.distance <= 0.0f ||
        !std::isfinite(path.origin.x) || !std::isfinite(path.origin.y) || !std::isfinite(path.origin.z) ||
        !std::isfinite(a_cast.radius) || a_cast.radius <= 0.0f ||
        !std::isfinite(a_cast.halfHeight) || a_cast.halfHeight < 0.0f)
    {
        return castResult::failure({ErrorCategory::InvalidArgument, "Physics.cast_shape.arguments"});
    }
    auto prepared = prepare_query(a_world);
    if (!prepared.has_value())
    {
        return castResult::failure(*prepared.try_error());
    }
    if (!m_physics || path.layers == 0)
    {
        return castResult::success(std::nullopt);
    }
    std::optional<JPH::SphereShape> sphere;
    std::optional<JPH::CapsuleShape> capsule;
    const JPH::Shape *shape = a_cast.halfHeight > 0.0f
        ? static_cast<const JPH::Shape *>(&capsule.emplace(a_cast.halfHeight, a_cast.radius))
        : static_cast<const JPH::Shape *>(&sphere.emplace(a_cast.radius));
    const auto ignored = m_bodies.find(path.ignored);
    const QueryFilter filter(ignored == m_bodies.end() ? JPH::BodyID{} : ignored->second.id,
                             path.includesTriggers, {}, &a_world, path.layers);
    const JPH::RVec3 origin(to_jolt(path.origin));
    const auto displacement = (to_jolt(path.direction) / length) * path.distance;
    const auto pose = JPH::RMat44::sTranslation(origin);
    const auto cast = JPH::RShapeCast::sFromWorldTransform(shape, JPH::Vec3::sOne(), pose, displacement);
    JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> closest;
    JPH::ShapeCastSettings settings;
    settings.mReturnDeepestPoint = true;
    m_physics->system.GetNarrowPhaseQuery().CastShape(cast, settings, origin, closest, {}, {}, filter);
    if (!closest.HadHit())
    {
        return castResult::success(std::nullopt);
    }
    const auto &hit = closest.mHit;
    const JPH::BodyLockRead locked(m_physics->system.GetBodyLockInterface(), hit.mBodyID2);
    if (!locked.Succeeded())
    {
        return castResult::failure({ErrorCategory::InvalidState, "Physics.cast_shape.body_lock"});
    }
    const auto &record = *reinterpret_cast<const BodyRecord *>(locked.GetBody().GetUserData());
    const auto normal = -hit.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero());
    return castResult::success(PhysicsRayHit{record.entity, from_jolt(origin + hit.mContactPointOn2),
                                             from_jolt(JPH::RVec3(normal)), hit.mFraction * path.distance});
}

Result<std::vector<EntityHandle>> PhysicsSystem::overlap_box(World &a_world, const PhysicsBoxOverlap &a_overlap)
{
    using overlapResult = Result<std::vector<EntityHandle>>;
    const auto &extent = a_overlap.halfExtents;
    const auto &center = a_overlap.center;
    if (!std::isfinite(extent.x) || !std::isfinite(extent.y) || !std::isfinite(extent.z) ||
        extent.x <= 0.0f || extent.y <= 0.0f || extent.z <= 0.0f ||
        !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z))
    {
        return overlapResult::failure({ErrorCategory::InvalidArgument, "Physics.overlap_box.arguments"});
    }
    auto prepared = prepare_query(a_world);
    if (!prepared.has_value())
    {
        return overlapResult::failure(*prepared.try_error());
    }
    try
    {
        std::vector<EntityHandle> entities;
        if (m_physics && a_overlap.layers != 0)
        {
            const auto ignored = m_bodies.find(a_overlap.ignored);
            const QueryFilter filter(ignored == m_bodies.end() ? JPH::BodyID{} : ignored->second.id,
                                     a_overlap.includesTriggers, {}, &a_world, a_overlap.layers);
            const JPH::RVec3 origin(to_jolt(center));
            const JPH::BoxShape box(to_jolt(extent), 0.0f);
            OverlapBodies collector;
            m_physics->system.GetNarrowPhaseQuery().CollideShape(&box, JPH::Vec3::sOne(),
                JPH::RMat44::sTranslation(origin), {}, origin, collector, {}, {}, filter);
            entities.reserve(collector.bodies.size());
            for (const auto &id : collector.bodies)
            {
                const JPH::BodyLockRead locked(m_physics->system.GetBodyLockInterface(), id);
                if (!locked.Succeeded())
                {
                    return overlapResult::failure({ErrorCategory::InvalidState, "Physics.overlap_box.body_lock"});
                }
                const auto &record = *reinterpret_cast<const BodyRecord *>(locked.GetBody().GetUserData());
                entities.push_back(record.entity);
            }
            std::ranges::sort(entities, EntityLess{});
        }
        return overlapResult::success(std::move(entities));
    }
    catch (const std::bad_alloc &)
    {
        return overlapResult::failure({ErrorCategory::PlatformFailure, "Physics.overlap_box.allocation"});
    }
}

Result<void> PhysicsSystem::add_force(World &a_world, EntityHandle a_entity, math::float3 a_force)
{
    return enqueue_force(a_world, a_entity, a_force, false);
}

Result<void> PhysicsSystem::add_impulse(World &a_world, EntityHandle a_entity, math::float3 a_impulse)
{
    return enqueue_force(a_world, a_entity, a_impulse, true);
}

Result<void> PhysicsSystem::enqueue_force(World &a_world, EntityHandle a_entity, math::float3 a_value,
                                          bool a_isImpulse)
{
    if (!std::isfinite(a_value.x) || !std::isfinite(a_value.y) || !std::isfinite(a_value.z))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Physics.force.value"});
    }
    if (m_isStopped)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Physics.force.stopped"});
    }
    auto body = a_world.find_component<const RigidBodyComponent>(a_entity);
    auto collider = a_world.find_component<const ColliderComponent>(a_entity);
    if (!body.has_value())
    {
        return Result<void>::failure(*body.try_error());
    }
    if (!collider.has_value())
    {
        return Result<void>::failure(*collider.try_error());
    }
    const auto *rigidBody = *body.try_value();
    if (!rigidBody || !rigidBody->is_active() || rigidBody->motion != RigidBodyMotion::Dynamic ||
        !*collider.try_value() || !(*collider.try_value())->is_active())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Physics.force.dynamic_body"});
    }
    m_forces.push_back({a_entity, a_value, a_isImpulse});
    return Result<void>::success();
}

void PhysicsSystem::apply_pending_forces()
{
    auto &bodies = m_physics->system.GetBodyInterface();
    for (const auto &force : m_forces)
    {
        const auto target = m_bodies.find(force.entity);
        if (target == m_bodies.end() || target->second.settings.motion != RigidBodyMotion::Dynamic)
        {
            continue;
        }
        const auto value = to_jolt(force.value);
        if (force.isImpulse)
        {
            bodies.AddImpulse(target->second.id, value);
        }
        else
        {
            bodies.AddForce(target->second.id, value);
        }
    }
    m_forces.clear();
}

Result<void> PhysicsSystem::resolve_mesh(World &a_world, BodyInput &a_input)
{
    auto renderer = a_world.find_component<const MeshRendererComponent>(a_input.entity);
    if (!renderer.has_value())
    {
        return Result<void>::failure(*renderer.try_error());
    }
    const auto *component = *renderer.try_value();
    if (!component)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Physics.mesh_collider.mesh_renderer"});
    }
    const auto meshId = component->mesh_id();
    auto &settings = a_input.settings;
    settings.modelMeshIndex = component->model_mesh_index();
    const auto previous = m_bodies.find(a_input.entity);
    if (previous != m_bodies.end() && previous->second.settings.model &&
        previous->second.settings.model->asset.assetId == meshId)
    {
        settings.model = previous->second.settings.model;
    }
    else if (is_builtin_mesh_id(meshId))
    {
        auto mesh = create_builtin_mesh(meshId);
        if (!mesh.has_value())
        {
            return Result<void>::failure(*mesh.try_error());
        }
        auto model = std::make_shared<ModelResource>();
        model->asset.assetId = meshId;
        model->mesh = std::make_shared<const MeshData>(mesh.take_value());
        settings.model = std::move(model);
    }
    else
    {
        if (!m_assets)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Physics.mesh_collider.assets"});
        }
        auto id = AssetId::parse(meshId, AssetKind::Model);
        if (!id.has_value())
        {
            return Result<void>::failure(*id.try_error());
        }
        auto model = m_assets->load_model(*id.try_value());
        if (!model.has_value())
        {
            return Result<void>::failure(*model.try_error());
        }
        settings.model = model.take_value();
    }
    if (!settings.model->mesh ||
        (settings.modelMeshIndex && *settings.modelMeshIndex >= settings.model->asset.meshes.size()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Physics.mesh_collider.model_mesh"});
    }
    return Result<void>::success();
}

Result<void> PhysicsSystem::collect(World &a_world, std::uint64_t a_tick)
{
    m_inputs.clear();
    poseMap poses;
    return a_world.for_each<const ColliderComponent, const TransformComponent>(
        [&](EntityHandle a_entity, const ColliderComponent &a_collider,
            const TransformComponent &a_transform) -> Result<void>
        {
            auto body = a_world.find_component<const RigidBodyComponent>(a_entity);
            if (!body.has_value())
            {
                return Result<void>::failure(*body.try_error());
            }
            auto pose = resolve_pose(a_world, a_entity, poses);
            if (!pose.has_value())
            {
                return Result<void>::failure(*pose.try_error());
            }
            if (pose.try_value()->hasMovingAncestor)
            {
                // 移動剛体と子 Collider を別 Body にすると親の解決前の位置で接触する
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Physics.collider.moving_parent"});
            }
            // 形状の再利用判定より前に検査し、最小寸法をわずかに下回った変更も拒否する
            const auto geometry = resolve_collider_geometry(a_collider, pose.try_value()->matrix);
            if (!geometry.has_value())
            {
                const auto id = a_world.object_id(a_entity);
                if (!id.has_value())
                {
                    return Result<void>::failure(*id.try_error());
                }
                return Result<void>::failure({ErrorCategory::InvalidArgument,
                    "Physics." + geometry.try_error()->operation + " object=" + std::string(*id.try_value())});
            }
            auto input = body_input(a_entity, *pose.try_value(), a_collider, *geometry.try_value(), *body.try_value());
            if (!input.has_value())
            {
                return Result<void>::failure(*input.try_error());
            }
            if (input.try_value()->settings.shape == ColliderShape::Mesh)
            {
                auto mesh = resolve_mesh(a_world, *input.try_value());
                if (!mesh.has_value())
                {
                    return mesh;
                }
            }
            if (auto existing = m_bodies.find(a_entity); existing != m_bodies.end())
            {
                existing->second.tick = a_tick;
            }
            else if (input.try_value()->settings.motion == RigidBodyMotion::Kinematic)
            {
                // 実行中に追加された Scene や Prefab も、Local は既に移動先を指している
                auto saved = remember_center(a_entity, a_collider, a_transform);
                if (!saved.has_value())
                {
                    return saved;
                }
            }
            m_inputs.push_back(input.take_value());
            return Result<void>::success();
        });
}

Result<void> PhysicsSystem::ensure_world()
{
    if (m_physics)
    {
        return Result<void>::success();
    }
    auto world = PhysicsWorld::create(m_settings);
    if (!world.has_value())
    {
        return Result<void>::failure(*world.try_error());
    }
    m_physics = world.take_value();
    return Result<void>::success();
}

Result<void> PhysicsSystem::sync_bodies(std::uint64_t a_tick)
{
    if (m_inputs.size() > m_settings.maxBodies)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Physics.body_capacity",
                                      static_cast<std::int64_t>(m_inputs.size())});
    }
    auto &bodies = m_physics->system.GetBodyInterface();
    for (auto it = m_bodies.begin(); it != m_bodies.end();)
    {
        if (it->second.tick == a_tick)
        {
            ++it;
            continue;
        }
        bodies.RemoveBody(it->second.id);
        bodies.DestroyBody(it->second.id);
        it = m_bodies.erase(it);
    }

    // 既存の壁と今回追加された壁を ShapeCast から等しく参照できるよう先に構築する
    for (const auto &input : m_inputs)
    {
        auto &record = m_bodies.try_emplace(input.entity).first->second;
        // 通知のマスク変更だけでは Body を再作成せず、移動速度や接触を維持する
        record.settings.layer = input.settings.layer;
        record.settings.triggerLayers = input.settings.triggerLayers;
        record.settings.continuousTrigger = input.settings.continuousTrigger;
        if (!record.id.IsInvalid() && record.settings.matches(input.settings))
        {
            continue;
        }
        auto shape = create_shape(input.settings);
        if (!shape.has_value())
        {
            return Result<void>::failure(*shape.try_error());
        }
        const auto motion = motion_type(input.settings);
        auto layer = input.settings.isTrigger             ? k_triggerLayer
                     : motion == JPH::EMotionType::Static ? k_staticLayer
                                                          : k_movingLayer;
        if (input.settings.shape == ColliderShape::Box2D)
        {
            layer = static_cast<JPH::ObjectLayer>(layer + k_planarLayerOffset);
        }
        auto center = input.center;
        if (input.settings.motion == RigidBodyMotion::Kinematic && !input.settings.isTrigger)
        {
            if (!record.id.IsInvalid())
            {
                // Scale 変更などで形状を作り直す場合も、直前の確定位置から移動する
                center = bodies.GetPosition(record.id);
            }
            else if (const auto initial = m_initialCenters.find(input.entity); initial != m_initialCenters.end())
            {
                center = JPH::RVec3(to_jolt(initial->second));
            }
            if (input.settings.shape == ColliderShape::Box2D)
            {
                center.SetZ(0);
            }
        }
        JPH::BodyCreationSettings settings(shape.try_value()->GetPtr(), center, input.rotation, motion, layer);
        if (input.settings.shape == ColliderShape::Box2D)
        {
            settings.mAllowedDOFs = JPH::EAllowedDOFs::Plane2D;
        }
        settings.mIsSensor = input.settings.isTrigger;
        settings.mCollideKinematicVsNonDynamic = motion == JPH::EMotionType::Kinematic;
        // Sleep による接触キャッシュの失効をゲーム側の Exit として扱わない
        settings.mAllowSleeping = false;
        settings.mGravityFactor = input.settings.useGravity ? 1.0f : 0.0f;
        if (motion == JPH::EMotionType::Dynamic)
        {
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = input.settings.mass;
        }
        record.entity = input.entity;
        record.tick = a_tick;
        settings.mUserData = static_cast<JPH::uint64>(reinterpret_cast<std::uintptr_t>(&record));
        JPH::Vec3 velocity = JPH::Vec3::sZero();
        JPH::Vec3 angularVelocity = JPH::Vec3::sZero();
        if (!record.id.IsInvalid())
        {
            if (record.settings.motion == RigidBodyMotion::Dynamic && input.settings.motion == RigidBodyMotion::Dynamic)
            {
                velocity = bodies.GetLinearVelocity(record.id);
                angularVelocity = bodies.GetAngularVelocity(record.id);
            }
            bodies.RemoveBody(record.id);
            bodies.DestroyBody(record.id);
        }
        settings.mLinearVelocity = velocity;
        settings.mAngularVelocity = angularVelocity;
        record.id = bodies.CreateAndAddBody(
            settings, motion == JPH::EMotionType::Static ? JPH::EActivation::DontActivate : JPH::EActivation::Activate);
        if (record.id.IsInvalid())
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Physics.Jolt.create_body"});
        }
        record.settings = input.settings;
    }
    m_initialCenters.clear();

    // 移動可能な Body の Sweep は、今 Tick の Static 姿勢を設定してから行う
    for (const auto &input : m_inputs)
    {
        if (input.settings.motion == RigidBodyMotion::Kinematic && !input.settings.isTrigger)
        {
            continue;
        }
        const auto &record = m_bodies.find(input.entity)->second;
        bodies.SetPositionAndRotationWhenChanged(record.id, input.center, input.rotation,
                                                 JPH::EActivation::DontActivate);
    }
    // 初回の問い合わせでは始点を公開するだけで、移動と接触通知は物理更新に残す
    if (a_tick == 0)
    {
        return Result<void>::success();
    }
    for (const auto &input : m_inputs)
    {
        if (input.settings.motion != RigidBodyMotion::Kinematic || input.settings.isTrigger)
        {
            continue;
        }
        const auto &record = m_bodies.find(input.entity)->second;
        const auto target = kinematic_target(input, record);
        bodies.SetPositionAndRotationWhenChanged(record.id, target, input.rotation, JPH::EActivation::Activate);
    }
    return Result<void>::success();
}

void PhysicsSystem::sweep_triggers(const BodyRecord &a_body, JPH::RVec3Arg a_start, JPH::Vec3Arg a_delta,
                                   JPH::QuatArg a_rotation)
{
    if (!m_hasSweeps || a_delta.IsNearZero() || a_body.settings.isTrigger)
    {
        return;
    }
    const auto &system = m_physics->system;
    const auto shape = system.GetBodyInterface().GetShape(a_body.id);
    const auto transform = JPH::RMat44::sRotationTranslation(a_rotation, a_start);
    const auto cast = JPH::RShapeCast::sFromWorldTransform(shape.GetPtr(), JPH::Vec3::sOne(), transform, a_delta);
    const QueryFilter filter(a_body.id, true, a_body.settings.shape == ColliderShape::Box2D);
    JPH::AllHitCollisionCollector<JPH::CastShapeCollector> hits;
    system.GetNarrowPhaseQuery().CastShape(cast, {}, a_start, hits, {}, {}, filter);
    hits.Sort();
    for (const auto &hit : hits.mHits)
    {
        // 始点の接触は前 Tick のペアが通知を所有する
        if (hit.mFraction <= 0.0f || hit.mFraction >= 1.0f)
        {
            continue;
        }
        const JPH::BodyLockRead lock(system.GetBodyLockInterface(), hit.mBodyID2);
        if (!lock.Succeeded() || !lock.GetBody().IsSensor())
        {
            continue;
        }
        const auto &sensor = *reinterpret_cast<const BodyRecord *>(lock.GetBody().GetUserData());
        if (!sensor.settings.continuousTrigger)
        {
            continue;
        }
        ContactPair pair{a_body.entity, sensor.entity, true};
        if (EntityLess{}(pair.second, pair.first))
        {
            std::swap(pair.first, pair.second);
        }
        m_crossings.push_back(pair);
    }
}

/// @brief 壁までの区間と、接触後に滑る区間を分けて解決する
JPH::RVec3 PhysicsSystem::kinematic_target(const BodyInput &a_input, const BodyRecord &a_body)
{
    const auto &bodies = m_physics->system.GetBodyInterface();
    auto position = bodies.GetPosition(a_body.id);
    auto remaining = JPH::Vec3(a_input.center - position);
    const auto shape = bodies.GetShape(a_body.id);
    const QueryFilter filter(a_body.id, false, a_input.settings.shape == ColliderShape::Box2D);
    JPH::ShapeCastSettings castSettings;
    castSettings.mUseShrunkenShapeAndConvexRadius = true;
    for (std::size_t slide = 0; slide < m_settings.maxSlides && !remaining.IsNearZero(); ++slide)
    {
        const auto transform = JPH::RMat44::sRotationTranslation(a_input.rotation, position);
        const auto cast = JPH::RShapeCast::sFromWorldTransform(shape.GetPtr(), JPH::Vec3::sOne(), transform, remaining);
        BlockingCast closest(remaining);
        m_physics->system.GetNarrowPhaseQuery().CastShape(cast, castSettings, position, closest, {}, {}, filter);
        if (closest.fraction == 1.0f)
        {
            sweep_triggers(a_body, position, remaining, a_input.rotation);
            return position + remaining;
        }

        // Sweep で止めた直後は面に到達していない場合も、接触を開始として記録する
        const float approach = -remaining.Dot(closest.normal);
        const float fraction = (std::max)(0.0f, closest.fraction - k_castSkin / approach);
        sweep_triggers(a_body, position, remaining * fraction, a_input.rotation);
        const JPH::BodyLockRead hitBody(m_physics->system.GetBodyLockInterface(), closest.body);
        if (hitBody.Succeeded())
        {
            const auto &hit = *reinterpret_cast<const BodyRecord *>(hitBody.GetBody().GetUserData());
            ContactPair pair{a_body.entity, hit.entity, false};
            if (EntityLess{}(pair.second, pair.first))
            {
                std::swap(pair.first, pair.second);
            }
            m_physics->contacts.pairs().push_back(pair);
        }
        // 斜めに進んでも、次の Sweep の開始点を接触面の法線方向へ離す
        position += remaining * fraction;
        remaining *= 1.0f - fraction;
        const float into = (std::min)(remaining.Dot(closest.normal), 0.0f);
        remaining -= closest.normal * into;
    }
    return position;
}

Result<void> PhysicsSystem::publish(World &a_world)
{
    std::ranges::sort(m_inputs, {}, &BodyInput::depth);
    poseMap parents;
    const auto &bodies = m_physics->system.GetBodyInterface();
    for (const auto &input : m_inputs)
    {
        if (input.settings.motion == RigidBodyMotion::Static)
        {
            continue;
        }
        const auto &record = m_bodies.find(input.entity)->second;
        JPH::RVec3 center;
        JPH::Quat rotation;
        bodies.GetPositionAndRotation(record.id, center, rotation);
        if (input.settings.motion == RigidBodyMotion::Dynamic)
        {
            const auto count = m_crossings.size();
            sweep_triggers(record, input.center, JPH::Vec3(center - input.center), rotation);
            if (m_crossings.size() != count)
            {
                // Jolt の離散接触が次の Tick に届く場合も、終点が内部なら今回の Enter として扱う
                OverlapBodies overlaps;
                const auto shape = bodies.GetShape(record.id);
                const QueryFilter filter(record.id, true, input.settings.shape == ColliderShape::Box2D);
                m_physics->system.GetNarrowPhaseQuery().CollideShape(shape.GetPtr(), JPH::Vec3::sOne(),
                    JPH::RMat44::sRotationTranslation(rotation, center), {}, center, overlaps, {}, {}, filter);
                for (auto i = count; i < m_crossings.size(); ++i)
                {
                    const auto &pair = m_crossings[i];
                    const auto other = pair.first == record.entity ? pair.second : pair.first;
                    if (overlaps.bodies.contains(m_bodies.at(other).id))
                    {
                        m_physics->contacts.pairs().push_back(pair);
                    }
                }
            }
        }
        auto position = from_jolt(center - rotation * input.centerOffset);
        if (input.settings.shape == ColliderShape::Box2D)
        {
            position.z = input.planarVisualDepth;
        }
        const auto worldRotation = from_jolt(rotation);
        auto transform = a_world.get_component<TransformComponent>(input.entity);
        if (!transform.has_value())
        {
            return Result<void>::failure(*transform.try_error());
        }
        auto *component = *transform.try_value();
        auto local = component->local();
        auto parent = a_world.parent(input.entity);
        if (!parent.has_value())
        {
            return Result<void>::failure(*parent.try_error());
        }
        if (const auto &handle = *parent.try_value())
        {
            auto pose = resolve_pose(a_world, *handle, parents);
            if (!pose.has_value())
            {
                return Result<void>::failure(*pose.try_error());
            }
            auto inverse = math::inverse(pose.try_value()->matrix);
            if (!inverse.has_value())
            {
                return Result<void>::failure(*inverse.try_error());
            }
            auto point = math::transform_point(position, *inverse.try_value());
            if (!point.has_value())
            {
                return Result<void>::failure(*point.try_error());
            }
            auto parentRotation = math::normalize(pose.try_value()->rotation);
            if (!parentRotation.has_value())
            {
                return Result<void>::failure(*parentRotation.try_error());
            }
            local.position = point.take_value();
            local.rotation = math::conjugate(*parentRotation.try_value()) * worldRotation;
        }
        else
        {
            local.position = position;
            local.rotation = worldRotation;
        }
        if (local.position != component->local().position || local.rotation != component->local().rotation)
        {
            auto updated = component->set_local(local);
            if (!updated.has_value())
            {
                return updated;
            }
        }
    }
    return Result<void>::success();
}

Result<void> PhysicsSystem::dispatch(World &a_world)
{
    if (!m_dispatch)
    {
        return Result<void>::success();
    }
    auto &current = m_physics->contacts.pairs();
    const auto excluded = [&](const ContactPair &a_pair)
    {
        if (!a_pair.isTrigger)
        {
            return false;
        }
        const auto &first = m_bodies.at(a_pair.first).settings;
        const auto &second = m_bodies.at(a_pair.second).settings;
        const auto &sensor = first.isTrigger ? first : second;
        const auto layer = first.isTrigger ? second.layer : first.layer;
        return layer >= k_physicsLayerCount || (sensor.triggerLayers & (std::uint32_t{1} << layer)) == 0;
    };
    std::erase_if(current, excluded);
    std::sort(current.begin(), current.end());
    current.erase(std::unique(current.begin(), current.end()), current.end());
    m_events.clear();
    auto previous = m_previous.begin();
    auto contact = current.begin();
    const auto append = [&](const ContactPair &a_pair, CollisionPhase a_phase)
    { m_events.push_back({a_pair.first, a_pair.second, a_phase, a_pair.isTrigger}); };
    while (previous != m_previous.end() || contact != current.end())
    {
        if (contact == current.end() || (previous != m_previous.end() && *previous < *contact))
        {
            append(*previous++, CollisionPhase::Exit);
        }
        else if (previous == m_previous.end() || *contact < *previous)
        {
            append(*contact++, CollisionPhase::Enter);
        }
        else
        {
            append(*contact++, CollisionPhase::Stay);
            ++previous;
        }
    }
    // 終点と始点のどちらにも残らない通過だけを移動順に通知する。次 Tick の Stay 候補には残さない
    std::set<ContactPair> notified;
    for (const auto &pair : m_crossings)
    {
        if (!excluded(pair) && !std::binary_search(current.begin(), current.end(), pair) &&
            !std::binary_search(m_previous.begin(), m_previous.end(), pair) && notified.insert(pair).second)
        {
            append(pair, CollisionPhase::Enter);
            append(pair, CollisionPhase::Exit);
        }
    }
    m_previous.swap(current);
    if (m_events.empty())
    {
        return Result<void>::success();
    }
    // Local に戻した姿勢を World 行列へ同期し、Callback も今回の物理結果を読み取る
    auto synchronized = a_world.refresh_world_transforms();
    if (!synchronized.has_value())
    {
        return synchronized;
    }
    return m_dispatch(a_world, m_events);
}
} // namespace

Result<std::unique_ptr<PhysicsSimulation>> create_physics_system(
    std::function<Result<void>(World &, std::span<const CollisionEvent>)> a_dispatch, ResourceManager *a_assets,
    PhysicsSettings a_settings)
{
    using systemResult = Result<std::unique_ptr<PhysicsSimulation>>;
    // 容量計算の桁あふれと、誤った設定による過大な反復を初期化前に拒否する
    constexpr std::uint32_t k_maxCapacity = 1u << 20;
    if (!a_settings.maxBodies || a_settings.maxBodies > k_maxCapacity ||
        !a_settings.maxBodyPairs || a_settings.maxBodyPairs > k_maxCapacity ||
        !a_settings.maxContacts || a_settings.maxContacts > k_maxCapacity ||
        !a_settings.collisionSteps || a_settings.collisionSteps > 32 ||
        !a_settings.maxSlides || a_settings.maxSlides > 32)
    {
        return systemResult::failure({ErrorCategory::InvalidArgument, "Physics.settings"});
    }
    const auto threads = std::thread::hardware_concurrency();
    a_settings.maxWorkers = (std::min)(a_settings.maxWorkers, threads > 2 ? threads - 2 : 0u);
    try
    {
        return systemResult::success(std::make_unique<PhysicsSystem>(std::move(a_dispatch), a_assets, a_settings));
    }
    catch (...)
    {
        return systemResult::failure({ErrorCategory::Fatal, "Physics.create_system"});
    }
}
} // namespace cue
