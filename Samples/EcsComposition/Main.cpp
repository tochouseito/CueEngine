#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <numbers>
#include <string>

#include <ECS/ECSManager.h>
#include <Foundation/Result.h>
#include <Math/Quaternion.h>
#include <Math/Vector3.h>
#include <Math/VectorOperations.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Runtime/WorldSystem.h>
#include <Script/Abi.h>
#include <Script/Behaviour.h>
#include <Script/ModuleEntry.h>
#include <ScriptData/ScriptData.h>
#include <ScriptRuntime/ScriptModule.h>
#include <ScriptRuntime/ScriptSystem.h>

namespace
{
using cue::EntityHandle;
using cue::Result;
using cue::TransformComponent;
using cue::World;
using cue::WorldCommandBuffer;
using cue::WorldQuerySystem;
using cue::WorldSystemPhase;
using cue::WorldUpdateContext;
using cue::math::float3;
using cue::math::floatQuaternion;

constexpr std::size_t k_entityCount = 512;
constexpr unsigned k_move = 1;
constexpr unsigned k_spin = 2;
constexpr unsigned k_scale = 4;
constexpr char k_scriptType[] = "sample.HeightFromMotion";
constexpr auto k_step = std::chrono::milliseconds{500};

struct Move final : cue::ecs::IComponentTag
{
    float speed = 4.0f;
};

struct Spin final : cue::ecs::IComponentTag
{
    float radiansPerSecond = std::numbers::pi_v<float>;
};

struct Scale final : cue::ecs::IComponentTag
{
    float unitsPerSecond = 2.0f;
};

class MoveSystem final : public WorldQuerySystem<TransformComponent, const Move>
{
  public:
    /// @brief 移動は Tick 開始時の姿勢を基準にするため、回転より先に行う
    MoveSystem() : WorldQuerySystem({.id = "sample.Move", .phase = WorldSystemPhase::PreUpdate})
    {
    }

  private:
    /// @brief Local X 方向の移動量を、現在の姿勢で Scene の座標軸へ変換する
    Result<void> update_entity(EntityHandle, const WorldUpdateContext &a_context, WorldCommandBuffer &,
                               TransformComponent &a_transform, const Move &a_move) const override
    {
        auto local = a_transform.local();
        const auto seconds = std::chrono::duration<float>(a_context.deltaTime).count();
        const auto displacement = cue::math::rotate(local.rotation, float3{a_move.speed * seconds, 0.0f, 0.0f});
        if (const auto *error = displacement.try_error())
        {
            return Result<void>::failure(*error);
        }
        local.position = local.position + *displacement.try_value();
        return a_transform.set_local(local);
    }
};

class SpinSystem final : public WorldQuerySystem<TransformComponent, const Spin>
{
  public:
    /// @brief Move と同じ Transform へ書くので、登録順に頼らず依存を宣言する
    SpinSystem()
        : WorldQuerySystem({.id = "sample.Spin", .phase = WorldSystemPhase::PreUpdate, .after = {"sample.Move"}})
    {
    }

  private:
    /// @brief 今回の Tick の回転を合成し、次の移動に使える姿勢にする
    Result<void> update_entity(EntityHandle, const WorldUpdateContext &a_context, WorldCommandBuffer &,
                               TransformComponent &a_transform, const Spin &a_spin) const override
    {
        auto local = a_transform.local();
        const auto seconds = std::chrono::duration<float>(a_context.deltaTime).count();
        const auto rotation =
            cue::math::rotation_axis_angle(float3{0.0f, 1.0f, 0.0f}, a_spin.radiansPerSecond * seconds);
        if (const auto *error = rotation.try_error())
        {
            return Result<void>::failure(*error);
        }
        local.rotation = *rotation.try_value() * local.rotation;
        return a_transform.set_local(local);
    }
};

class ScaleSystem final : public WorldQuerySystem<TransformComponent, const Scale>
{
  public:
    /// @brief Transform を更新する最後の Query とし、標準 Update の Script に値を渡す
    ScaleSystem()
        : WorldQuerySystem({.id = "sample.Scale", .phase = WorldSystemPhase::PreUpdate, .after = {"sample.Spin"}})
    {
    }

  private:
    /// @brief 各軸を同じ量だけ拡大し、他の System が確定した位置と姿勢を保つ
    Result<void> update_entity(EntityHandle, const WorldUpdateContext &a_context, WorldCommandBuffer &,
                               TransformComponent &a_transform, const Scale &a_scale) const override
    {
        auto local = a_transform.local();
        const auto amount = a_scale.unitsPerSecond * std::chrono::duration<float>(a_context.deltaTime).count();
        local.scale = local.scale + float3{amount, amount, amount};
        return a_transform.set_local(local);
    }
};

class HeightFromMotion final : public cue::Behaviour
{
  public:
    /// @brief 一部の Entity だけ、同じ Tick の X 座標・Scale と自身の経過時間から高さを決める
    void update() override
    {
        const auto x = transform.position.x.get();
        const auto scale = transform.scale.x.get();
        if (const auto *error = x.try_error())
        {
            throw *error;
        }
        if (const auto *error = scale.try_error())
        {
            throw *error;
        }
        // Component の付け外しで再生成されても検出できるように、Behaviour の経過時間を加える
        m_elapsedSeconds += delta_time_seconds();
        transform.position.y = m_elapsedSeconds + *x.try_value() * *scale.try_value();
    }

  private:
    float m_elapsedSeconds = 0.0f;
};

/// @brief Sample を中断する操作名を表示する
template <typename T> bool succeeded(const Result<T> &a_result)
{
    if (const auto *error = a_result.try_error())
    {
        std::fprintf(stderr, "%s\n", error->operation.c_str());
        return false;
    }
    return true;
}

/// @brief 全 8 通りの Component 構成へ配置し、16 体ごとに同一 Behaviour 型の Instance を割り当てる
bool populate(World &a_world, std::array<EntityHandle, k_entityCount> &a_entities)
{
    const auto scene = a_world.create_scene_instance("EcsComposition");
    if (!succeeded(scene))
    {
        return false;
    }
    for (std::size_t index = 0; index < a_entities.size(); ++index)
    {
        const auto name = "Object" + std::to_string(index);
        const auto created = a_world.create_entity(*scene.try_value(), name, name);
        if (!succeeded(created))
        {
            return false;
        }
        const auto entity = *created.try_value();
        a_entities[index] = entity;
        if (!succeeded(a_world.add_component<TransformComponent>(entity)) ||
            ((index & k_move) && !succeeded(a_world.add_component<Move>(entity))) ||
            ((index & k_spin) && !succeeded(a_world.add_component<Spin>(entity))) ||
            ((index & k_scale) && !succeeded(a_world.add_component<Scale>(entity))))
        {
            return false;
        }
        if (index % 16 == 7)
        {
            // 割当 ID は Entity 内で識別する。Instance は ScriptSystem が別々に所有する
            auto scripts = a_world.add_component<cue::ScriptComponent>(entity);
            if (!succeeded(scripts) || !succeeded((*scripts.try_value())->set_scripts(
                                           {{.instanceId = "00000000-0000-4000-8000-000000000001",
                                             .typeId = k_scriptType}})))
            {
                return false;
            }
        }
    }
    return true;
}

/// @brief 既知の 90 度回転と移動量から、付け外しの前後で全 Entity の Transform を照合する
bool verify(World &a_world, const std::array<EntityHandle, k_entityCount> &a_entities, bool a_hasSecondTick)
{
    for (std::size_t index = 0; index < a_entities.size(); ++index)
    {
        const bool movedFirst = (index & k_move) != 0;
        const bool spun = (index & k_spin) != 0;
        const bool scaledFirst = (index & k_scale) != 0;
        const bool movedAgain = a_hasSecondTick && (index == 0 || (movedFirst && index != 7));
        const bool scaledAgain = a_hasSecondTick && (index == 0 || (scaledFirst && index != 7));
        const float x = (movedFirst ? 2.0f : 0.0f) + (movedAgain && !spun ? 2.0f : 0.0f);
        const float z = movedAgain && spun ? -2.0f : 0.0f;
        const float size = 1.0f + static_cast<float>(scaledFirst) + static_cast<float>(scaledAgain);
        const float elapsed = a_hasSecondTick ? 1.0f : 0.5f;
        const float y = index % 16 == 7 ? elapsed + x * size : 0.0f;
        floatQuaternion rotation;
        if (spun)
        {
            // Y へ 90 度を 1 回または 2 回。Quaternion は符号が違っても回転が同じなら許容する
            constexpr float k_halfSqrtTwo = std::numbers::sqrt2_v<float> / 2.0f;
            rotation = a_hasSecondTick ? floatQuaternion{0.0f, 1.0f, 0.0f, 0.0f}
                                       : floatQuaternion{0.0f, k_halfSqrtTwo, 0.0f, k_halfSqrtTwo};
        }
        const auto component = a_world.get_component<const TransformComponent>(a_entities[index]);
        if (!succeeded(component))
        {
            return false;
        }
        const auto &local = (*component.try_value())->local();
        constexpr float k_tolerance = 0.0001f;
        if (!(cue::math::length(local.position - float3{x, y, z}) < k_tolerance &&
              cue::math::length(local.scale - float3{size, size, size}) < k_tolerance &&
              std::abs(std::abs(cue::math::dot(rotation, local.rotation)) - 1.0f) < k_tolerance))
        {
            std::fprintf(stderr, "Unexpected Transform on Entity %zu after tick %u\n", index,
                         a_hasSecondTick ? 2u : 1u);
            return false;
        }
    }
    return true;
}

/// @brief 実 C ABI の ScriptSystem を組み立て、Tick 境界で Entity の挙動を切り替える
bool run(CueScriptGetModuleFunction a_entry)
{
    auto module = cue::RuntimeGameModule::from_static(a_entry);
    auto created = World::create();
    if (!succeeded(module) || !succeeded(created))
    {
        return false;
    }
    auto scripts = cue::ScriptSystem::create(module.take_value());
    auto &world = **created.try_value();
    std::array<EntityHandle, k_entityCount> entities{};
    // 実行順と逆順に登録し、Phase と依存関係で順序が決まることを確認する
    if (!succeeded(scripts) || !populate(world, entities) || !succeeded(world.add_system(scripts.take_value())) ||
        !succeeded(world.add_system(std::make_unique<ScaleSystem>())) ||
        !succeeded(world.add_system(std::make_unique<SpinSystem>())) ||
        !succeeded(world.add_system(std::make_unique<MoveSystem>())))
    {
        return false;
    }
    const bool passed = succeeded(world.initialize()) && succeeded(world.update(k_step)) &&
                        verify(world, entities, false) &&
                        succeeded(world.remove_component<Move>(entities[7])) &&
                        succeeded(world.remove_component<Scale>(entities[7])) &&
                        succeeded(world.add_component<Move>(entities[0])) &&
                        succeeded(world.add_component<Scale>(entities[0])) &&
                        succeeded(world.update(k_step)) && verify(world, entities, true);
    return succeeded(world.shutdown()) && passed;
}
} // namespace

CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<HeightFromMotion>({k_scriptType, "Height from motion", 1, {}}))

/// @brief Editor や GPU を起動せず、サンプルの結果が期待値と一致したかを終了コードで返す
int main()
{
    if (!run(&CueScriptGetModule))
    {
        return 1;
    }
    std::printf("Verified %zu entities, 8 component combinations, and 32 native Behaviours across 2 ticks.\n",
                k_entityCount);
    return 0;
}
