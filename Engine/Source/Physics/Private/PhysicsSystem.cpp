#include <Physics/PhysicsSystem.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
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
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#if defined(TRACY_ENABLE)
#include <tracy/Tracy.hpp>
#endif

#include <Math/Transform.h>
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
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
constexpr JPH::BroadPhaseLayer k_staticBroadPhase{0};
#endif
constexpr JPH::BroadPhaseLayer k_movingBroadPhase{1};
constexpr JPH::uint k_layerCount = 3;
constexpr JPH::uint k_maxBodies = 16384;
constexpr JPH::uint k_maxBodyPairs = 65536;
constexpr JPH::uint k_maxContacts = 16384;
constexpr JPH::uint k_tempBytes = 4 * 1024 * 1024;
constexpr float k_minDimension = 1.0e-4f;
constexpr float k_castSkin = 1.0e-3f;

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
        if (a_layer == k_staticBroadPhase)
        {
            return "Static";
        }
        if (a_layer == k_movingBroadPhase)
        {
            return "Moving";
        }
        return "Trigger";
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
        return a_left == k_movingLayer || a_right == k_movingLayer;
    }
};

/// @brief BroadPhase でも Body ペアと同じ条件を適用する
class BroadPhaseFilter final : public JPH::ObjectVsBroadPhaseLayerFilter
{
  public:
    /// @brief Static と Trigger の候補は Moving からだけ参照する
    [[nodiscard]] bool ShouldCollide(JPH::ObjectLayer a_layer, JPH::BroadPhaseLayer a_other) const override
    {
        return a_layer == k_movingLayer || a_other == k_movingBroadPhase;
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
        if (shape == ColliderShape::Box)
        {
            return same(halfExtents.x, a_other.halfExtents.x) && same(halfExtents.y, a_other.halfExtents.y) &&
                   same(halfExtents.z, a_other.halfExtents.z);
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
class SolidFilter final : public JPH::BodyFilter
{
  public:
    /// @brief ShapeCast で無視する自身の Body を受け取る
    explicit SolidFilter(const JPH::BodyID &a_self) : m_self(a_self)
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
        return !a_body.IsSensor();
    }

  private:
    JPH::BodyID m_self;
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
};

/// @brief World Transform と Component から Collider の寸法と中心を作る
[[nodiscard]] Result<BodyInput> body_input(EntityHandle a_entity, const Pose &a_pose,
                                           const ColliderComponent &a_collider, const RigidBodyComponent *a_rigidBody)
{
    BodyInput input;
    input.entity = a_entity;
    input.depth = a_pose.depth;
    auto &settings = input.settings;
    settings.shape = a_collider.shape;
    settings.isTrigger = a_collider.isTrigger;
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
    const auto scale = math::float3{std::hypot(m[0][0], m[0][1], m[0][2]), std::hypot(m[1][0], m[1][1], m[1][2]),
                                    std::hypot(m[2][0], m[2][1], m[2][2])};
    settings.halfExtents = {a_collider.halfExtents.x * scale.x, a_collider.halfExtents.y * scale.y,
                            a_collider.halfExtents.z * scale.z};
    const auto radiusScale = settings.shape == ColliderShape::Sphere ? (std::max)({scale.x, scale.y, scale.z})
                                                                     : (std::max)(scale.x, scale.z);
    settings.radius = a_collider.radius * radiusScale;
    settings.halfHeight = a_collider.halfHeight * scale.y;
    auto center = math::transform_point(a_collider.offset, a_pose.matrix);
    if (!center.has_value())
    {
        return Result<BodyInput>::failure(*center.try_error());
    }
    auto rotation = math::normalize(a_pose.rotation);
    if (!rotation.has_value())
    {
        return Result<BodyInput>::failure(*rotation.try_error());
    }
    input.center = JPH::RVec3(to_jolt(*center.try_value()));
    input.rotation = to_jolt(*rotation.try_value());
    const auto origin = JPH::RVec3(m[3][0], m[3][1], m[3][2]);
    // 親の Scale・鏡映を反映した Offset を Body の局所回転に戻す
    input.centerOffset = input.rotation.Conjugated() * JPH::Vec3(input.center - origin);
    return Result<BodyInput>::success(input);
}

/// @brief Jolt の Shape を構築し、寸法不良は Body 作成前に拒否する
[[nodiscard]] Result<JPH::ShapeRefC> create_shape(const BodySettings &a_settings)
{
    using shapeResult = Result<JPH::ShapeRefC>;
    const auto positive = [](float a_value) { return std::isfinite(a_value) && a_value >= k_minDimension; };
    JPH::Shape::ShapeResult created;
    switch (a_settings.shape)
    {
    case ColliderShape::Box:
    {
        const auto &size = a_settings.halfExtents;
        if (!positive(size.x) || !positive(size.y) || !positive(size.z))
        {
            return shapeResult::failure({ErrorCategory::InvalidArgument, "Physics.collider.half_extents"});
        }
        const float radius = (std::min)(0.05f, (std::min)({size.x, size.y, size.z}) * 0.25f);
        created = JPH::BoxShapeSettings(to_jolt(size), radius).Create();
        break;
    }
    case ColliderShape::Sphere:
        if (!positive(a_settings.radius))
        {
            return shapeResult::failure({ErrorCategory::InvalidArgument, "Physics.collider.radius"});
        }
        created = JPH::SphereShapeSettings(a_settings.radius).Create();
        break;
    case ColliderShape::Capsule:
        if (!positive(a_settings.radius) || !positive(a_settings.halfHeight))
        {
            return shapeResult::failure({ErrorCategory::InvalidArgument, "Physics.collider.capsule_size"});
        }
        created = JPH::CapsuleShapeSettings(a_settings.halfHeight, a_settings.radius).Create();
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
    [[nodiscard]] static Result<std::unique_ptr<PhysicsWorld>> create()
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
            const auto threads = std::thread::hardware_concurrency();
            const int jobThreads = threads > 2 ? static_cast<int>((std::min)(2u, threads - 2)) : 0;
            world->jobs.Init(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, jobThreads);
            world->system.Init(k_maxBodies, 0, k_maxBodyPairs, k_maxContacts, world->broadPhase,
                               world->broadPhaseFilter, world->pairFilter);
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
class PhysicsSystem final : public WorldSystem
{
  public:
    /// @brief 接触結果の通知経路を所有する
    explicit PhysicsSystem(std::function<Result<void>(World &, std::span<const CollisionEvent>)> a_dispatch)
        : m_dispatch(std::move(a_dispatch))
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

    /// @brief 確定した時間だけ Jolt World を進め、接触を Owner Thread に返す
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) override;

    /// @brief Script や他の World から Jolt の状態を参照できなくして回収する
    [[nodiscard]] Result<void> shutdown(World &) override;

  private:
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

    std::function<Result<void>(World &, std::span<const CollisionEvent>)> m_dispatch;
    std::map<EntityHandle, BodyRecord, EntityLess> m_bodies;
    std::unique_ptr<PhysicsWorld> m_physics;
    std::vector<BodyInput> m_inputs;
    std::vector<ContactPair> m_previous;
    std::vector<CollisionEvent> m_events;
};

Result<void> PhysicsSystem::update(World &a_world, const WorldUpdateContext &a_context)
{
#if defined(TRACY_ENABLE)
    ZoneScopedN("Physics.Update");
#endif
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
        return Result<void>::success();
    }

    auto initialized = ensure_world();
    if (!initialized.has_value())
    {
        return initialized;
    }
    m_physics->contacts.begin();
    auto synced = sync_bodies(a_context.tick);
    if (!synced.has_value())
    {
        return synced;
    }
    const auto physicsError = [&]
    {
#if defined(TRACY_ENABLE)
        ZoneScopedN("Physics.JoltStep");
#endif
        return m_physics->system.Update(delta, 1, &m_physics->temp, &m_physics->jobs);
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

Result<void> PhysicsSystem::shutdown(World &)
{
    // Jolt が BodyRecord を借用するため、物理 World を先に回収する
    m_physics.reset();
    m_bodies.clear();
    m_inputs.clear();
    m_previous.clear();
    m_events.clear();
    return Result<void>::success();
}

Result<void> PhysicsSystem::collect(World &a_world, std::uint64_t a_tick)
{
    m_inputs.clear();
    poseMap poses;
    return a_world.for_each<const ColliderComponent, const TransformComponent>(
        [&](EntityHandle a_entity, const ColliderComponent &a_collider, const TransformComponent &) -> Result<void>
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
            auto input = body_input(a_entity, *pose.try_value(), a_collider, *body.try_value());
            if (!input.has_value())
            {
                return Result<void>::failure(*input.try_error());
            }
            m_inputs.push_back(input.take_value());
            if (auto existing = m_bodies.find(a_entity); existing != m_bodies.end())
            {
                existing->second.tick = a_tick;
            }
            return Result<void>::success();
        });
}

Result<void> PhysicsSystem::ensure_world()
{
    if (m_physics)
    {
        return Result<void>::success();
    }
    auto world = PhysicsWorld::create();
    if (!world.has_value())
    {
        return Result<void>::failure(*world.try_error());
    }
    m_physics = world.take_value();
    return Result<void>::success();
}

Result<void> PhysicsSystem::sync_bodies(std::uint64_t a_tick)
{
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
        const auto layer = input.settings.isTrigger             ? k_triggerLayer
                           : motion == JPH::EMotionType::Static ? k_staticLayer
                                                                : k_movingLayer;
        JPH::BodyCreationSettings settings(shape.try_value()->GetPtr(), input.center, input.rotation, motion, layer);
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

JPH::RVec3 PhysicsSystem::kinematic_target(const BodyInput &a_input, const BodyRecord &a_body)
{
    const auto &bodies = m_physics->system.GetBodyInterface();
    auto position = bodies.GetPosition(a_body.id);
    auto remaining = JPH::Vec3(a_input.center - position);
    const auto shape = bodies.GetShape(a_body.id);
    const SolidFilter filter(a_body.id);
    JPH::ShapeCastSettings castSettings;
    castSettings.mUseShrunkenShapeAndConvexRadius = true;
    constexpr std::size_t k_maxSlides = 3;
    for (std::size_t slide = 0; slide < k_maxSlides && !remaining.IsNearZero(); ++slide)
    {
        const auto transform = JPH::RMat44::sRotationTranslation(a_input.rotation, position);
        const auto cast = JPH::RShapeCast::sFromWorldTransform(shape.GetPtr(), JPH::Vec3::sOne(), transform, remaining);
        BlockingCast closest(remaining);
        m_physics->system.GetNarrowPhaseQuery().CastShape(cast, castSettings, position, closest, {}, {}, filter);
        if (closest.fraction == 1.0f)
        {
            return position + remaining;
        }

        // Sweep で止めた直後は面に到達していない場合も、接触を開始として記録する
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
        const float approach = -remaining.Dot(closest.normal);
        const float fraction = (std::max)(0.0f, closest.fraction - k_castSkin / approach);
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
        const auto position = from_jolt(center - rotation * input.centerOffset);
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

Result<std::unique_ptr<WorldSystem>> create_physics_system(
    std::function<Result<void>(World &, std::span<const CollisionEvent>)> a_dispatch)
{
    using systemResult = Result<std::unique_ptr<WorldSystem>>;
    try
    {
        return systemResult::success(std::make_unique<PhysicsSystem>(std::move(a_dispatch)));
    }
    catch (...)
    {
        return systemResult::failure({ErrorCategory::Fatal, "Physics.create_system"});
    }
}
} // namespace cue
