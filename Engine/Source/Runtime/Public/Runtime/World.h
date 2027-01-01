#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <ranges>
#include <ratio>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <ECS/ECSManager.h>
#include <Foundation/Result.h>
#include <Foundation/ScopedFlag.h>
#include <Math/Transform.h>
#include <Runtime/CameraView.h>
#include <Runtime/WorldHandle.h>
#include <Runtime/WorldSystem.h>

namespace cue
{
/// @brief const 指定で読み取り借用できる Component 型
template <typename T>
concept WorldComponent = !std::is_volatile_v<T> && ecs::ComponentType<std::remove_const_t<T>>;

class World;
class CameraComponent;
class JobSystem;
class MemoryAllocator;
class TransformComponent;
namespace detail
{
class WorldQuerySystemBase;
struct WorldQueryTimingAccess;
}
template <WorldComponent... T> class WorldQuerySystem;

/// @brief World を借用せずに構造変更を記録する。1 バッファには同時に 1 Thread だけがアクセスする
/// Worker 終了後に Owner Thread へ渡す。Handle は非所有、生成に使う文字列はバッファが所有する
class WorldCommandBuffer final
{
  public:
    /// @brief 空のコマンドバッファを作る
    WorldCommandBuffer() = default;
    /// @brief コマンドの所有権を移す。記録と移動は並行させない
    WorldCommandBuffer(WorldCommandBuffer &&) noexcept = default;
    /// @brief 旧コマンドを破棄して新しいコマンドの所有権を移す
    WorldCommandBuffer &operator=(WorldCommandBuffer &&) noexcept = default;
    WorldCommandBuffer(const WorldCommandBuffer &) = delete;
    WorldCommandBuffer &operator=(const WorldCommandBuffer &) = delete;

    /// @brief Entity と既定値の Component 群の生成を記録する。Handle は確定後に Object ID から取得する
    template <ecs::ComponentType... T>
    [[nodiscard]] Result<void> create_entity(SceneInstanceHandle a_instance, std::string_view a_objectId,
                                             std::string_view a_name);
    /// @brief Entity の破棄を記録する。Handle は確定までは非公開化しない
    [[nodiscard]] Result<void> destroy_entity(EntityHandle a_entity);
    /// @brief Component の追加を記録する。確定時に既定値で初期化する
    template <ecs::ComponentType T> [[nodiscard]] Result<void> add_component(EntityHandle a_entity);
    /// @brief Component の削除を記録する。Multi 型は対象 Entity の全要素を削除する
    template <ecs::ComponentType T> [[nodiscard]] Result<void> remove_component(EntityHandle a_entity);

  private:
    friend class World;
    using componentOperation = Result<void> (*)(World &, EntityHandle);
    struct InitialComponent final
    {
        std::size_t (*type)();
        componentOperation add;
    };
    struct CreateEntity final
    {
        SceneInstanceHandle instance;
        std::string objectId;
        std::string name;
        std::vector<InitialComponent> components;
    };
    struct DestroyEntity final
    {
        EntityHandle entity;
    };
    struct DestroyInstance final
    {
        SceneInstanceHandle instance;
    };
    struct ChangeComponent final
    {
        EntityHandle entity;
        componentOperation apply;
    };
    using command = std::variant<CreateEntity, DestroyEntity, DestroyInstance, ChangeComponent>;

    /// @brief 末尾へ所有コマンドを置く。確保失敗時はそれまでの予約を保持する
    [[nodiscard]] Result<void> record(command a_command);
    /// @brief 確定中だけ呼ばれる Component 追加を既存 API に委譲する
    template <ecs::ComponentType T> [[nodiscard]] static Result<void> apply_add(World &a_world, EntityHandle a_entity);
    /// @brief 確定中だけ呼ばれる Component 削除を既存 API に委譲する
    template <ecs::ComponentType T> [[nodiscard]] static Result<void> apply_remove(World &a_world,
                                                                                EntityHandle a_entity);

    std::vector<command> m_commands;
};

/// @brief ECS・Instance・世代付き Entity を所有する実行空間。生成 Thread を Owner とする
/// 全操作と破棄を Owner Thread で直列化する。Initialize / Update / Shutdown の再入は禁止
/// Handle は非所有。借用 Component / Span は同じ Pool の構造変更・確定・World 破棄で失効する
/// 例外・System / Deferred Callback の失敗は終端失敗。shutdown で回収し、新しい World を作る
class World final
{
  public:
    /// @brief create だけが生成できる構築 Key。make_unique による一意所有を維持する
    class ConstructionKey final
    {
      public:
        /// @brief Factory から Constructor へ Key を移す
        ConstructionKey(ConstructionKey &&) = default;

      private:
        friend class World;
        /// @brief 外部から World 識別子を指定して構築させない
        ConstructionKey() = default;
    };
    /// @brief Factory が発行した識別子と Owner を固定し、World と ECS の CPU 確保を所有する
    explicit World(ConstructionKey, std::uint64_t a_id, std::unique_ptr<MemoryAllocator> a_allocator);
    /// @brief Process 内で再利用しない World 識別子を確保し、Owner Thread に空の World を作る
    [[nodiscard]] static Result<std::unique_ptr<World>> create();
    /// @brief 指定した Allocator の所有権を引き継ぐ。管理バッファと ECS が同じ上限を共有する
    /// World の停止時に新規確保を止め、World の破棄まで Allocator の寿命を保つ
    [[nodiscard]] static Result<std::unique_ptr<World>> create(std::unique_ptr<MemoryAllocator> a_allocator);
    /// @brief 未停止なら Owner Thread で System を停止し、全所有値を破棄する
    ~World();
    World(const World &) = delete;
    World &operator=(const World &) = delete;
    World(World &&) = delete;
    World &operator=(World &&) = delete;

    /// @brief Scene の識別文字列を所有する独立 Instance を作る。同じ Scene ID の複数生成を許可する
    /// File は読まない。System / Query 中の呼出しは拒否するため defer で予約する
    [[nodiscard]] Result<SceneInstanceHandle> create_scene_instance(std::string_view a_sceneId);
    /// @brief Instance の全 Entity を破棄する。更新・Query 中は非公開化して削除を予約する
    [[nodiscard]] Result<void> destroy_scene_instance(SceneInstanceHandle a_instance);
    /// @brief Instance 内で一意の Object ID と名前を所有する Entity を作る。名前の重複は許可する
    /// 管理バッファの確保失敗では Entity を公開しない。Owner Thread の直接呼出しは再試行できる
    [[nodiscard]] Result<EntityHandle> create_entity(SceneInstanceHandle a_instance, std::string_view a_objectId,
                                                     std::string_view a_name);
    /// @brief Entity を削除する。更新・Query 中は Handle を検索から外し、実体の破棄を予約する
    [[nodiscard]] Result<void> destroy_entity(EntityHandle a_entity);
    /// @brief Instance 内の永続 Object ID から Entity を検索する。戻り値は非所有
    [[nodiscard]] Result<EntityHandle> find_by_id(SceneInstanceHandle a_instance, std::string_view a_objectId) const;
    /// @brief Instance 内の名前を完全一致で検索する。欠損・複数一致は失敗とする
    [[nodiscard]] Result<EntityHandle> find_by_name(SceneInstanceHandle a_instance, std::string_view a_name) const;
    /// @brief 生存 Entity の Instance 内 ID を借用する。Owner Thread 専用で、次の構造変更まで有効
    [[nodiscard]] Result<std::string_view> object_id(EntityHandle a_entity) const;
    /// @brief Instance の生存 Entity の Handle を所有配列へ複写する。配列は後の生存を保証しない
    [[nodiscard]] Result<std::vector<EntityHandle>> entities(SceneInstanceHandle a_instance) const;
    /// @brief Owner Thread の構造確定後、非 Active も含む未破棄 Entity の有無を走査せず返す
    [[nodiscard]] Result<bool> has_entities(SceneInstanceHandle a_instance) const;
    /// @brief 非 Active を含む全生存 Entity を所有配列へ複写する。System の寿命追跡に使う
    [[nodiscard]] Result<std::vector<EntityHandle>> entities() const;
    /// @brief 世代を検証して Entity の実行対象状態を返す。Component 自身の状態は含めない
    [[nodiscard]] Result<bool> is_active(EntityHandle a_entity) const;
    /// @brief 生存中の Entity が属する Scene Instance の世代付き Handle を返す
    [[nodiscard]] Result<SceneInstanceHandle> scene_instance(EntityHandle a_entity) const;
    /// @brief 同じ Instance 内で親を変更する。空 Handle はルート。既存の Local は維持する
    /// Owner Thread 専用。更新・Query 中は変更を予約し、構造確定後の World 同期で行列を反映する
    [[nodiscard]] Result<void> set_parent(EntityHandle a_child, EntityHandle a_parent);
    /// @brief 生存する親の非所有 Handle を返す。ルートでは空
    [[nodiscard]] Result<std::optional<EntityHandle>> parent(EntityHandle a_child) const;
    /// @brief 同じ更新内で編集した祖先の Local も含め、同期キャッシュを書き換えずに位置と回転を求める
    [[nodiscard]] Result<math::floatTransform> current_world_pose(EntityHandle a_entity);
    /// @brief Owner Thread 上で World 識別・世代・生存を検証する
    [[nodiscard]] Result<bool> is_alive(EntityHandle a_entity) const;
    /// @brief Owner Thread 上で、今回の更新に未処理の返却がある場合だけ後続の呼び出し先を再検査する
    [[nodiscard]] bool has_pending_pool_returns() const noexcept { return m_hasPoolReturns; }
    /// @brief Owner Thread で、返却直前の世代を通常の削除と区別する。再貸出後は false
    [[nodiscard]] bool was_returned(EntityHandle a_entity) const noexcept;
    /// @brief 貸出単位で停止を通知する。通常 Entity は停止元なし。Owner Thread からのみ取得する
    /// 停止 Callback は借用を保持せず、World へ再入しない。非同期結果を渡す前にも世代を照合する
    [[nodiscard]] Result<std::stop_token> pool_stop_token(EntityHandle a_entity);
    /// @brief Instance の World 識別・世代・生存を検証する
    [[nodiscard]] Result<bool> is_alive(SceneInstanceHandle a_instance) const;
    /// @brief 構造変更せず Entity の実行対象状態を変更する
    [[nodiscard]] Result<void> set_active(EntityHandle a_entity, bool a_active);
    /// @brief Owner Thread で Script や Timeline が表示 Camera を選ぶ。割り込み時は現在の視点から開始する
    /// 0 秒または初回は即時、空 Handle は解除。不正な対象・秒数では進行中の遷移を維持する
    [[nodiscard]] Result<void> set_main_camera(EntityHandle a_entity, double a_blendSeconds = 0);
    /// @brief Owner Thread で一時的な Camera を重ねる。成功時だけ元の補間と揺れを退避し、解除用 ID を返す
    [[nodiscard]] Result<std::uint64_t> push_camera_override(EntityHandle a_entity, double a_blendSeconds);
    /// @brief 指定した層だけを解除する。明示的な Camera 再選択後は古い ID で上書きしない
    [[nodiscard]] Result<void> release_camera_override(std::uint64_t a_id);
    /// @brief 明示選択した有効な Camera を返す。破棄や無効化の後は別の Camera を自動選択しない
    [[nodiscard]] Result<std::optional<EntityHandle>> main_camera();
    /// @brief Owner Thread で補間と揺れを反映した視点を値で取得する。時間は Tick だけで進む
    [[nodiscard]] Result<std::optional<CameraView>> main_camera_view();
    /// @brief Owner Thread でブレンドまでの姿勢を取得する。割り込みの始点と音声には視覚用の揺れを含めない
    [[nodiscard]] Result<std::optional<CameraView>> main_camera_base();
    /// @brief Owner Thread でメインカメラに揺れを加える。World 内で一意な再生 ID を返し、未選択時は 0
    /// 設定は値で保持し、再選択・解除で失効する。不正な指定では再生中の揺れを変えない
    [[nodiscard]] Result<std::int32_t> play_camera_shake(const CameraShakeSettings &a_settings);
    /// @brief Owner Thread で指定した揺れを即時停止する。ID 省略で全停止、終了済み ID は無視する
    [[nodiscard]] Result<void> stop_camera_shake(std::optional<std::int32_t> a_id = std::nullopt);

    /// @brief Component を追加する。単一型の再追加は既存値、Multi 型は新要素を返す
    /// System / Query 中は拒否するため defer を使う。失敗例外後は World を停止する
    template <ecs::ComponentType T> [[nodiscard]] Result<T *> add_component(EntityHandle a_entity)
    {
        auto access = check_structure();
        if (!access.has_value())
        {
            return Result<T *>::failure(*access.try_error());
        }
        if (!live(a_entity))
        {
            return Result<T *>::failure(invalid_handle("World.add_component"));
        }
        try
        {
            auto permission = check_component_access(ecs::ComponentID<T>(), true);
            if (!permission.has_value())
            {
                return Result<T *>::failure(*permission.try_error());
            }
            ScopedFlag mutation(m_isMutating);
            return Result<T *>::success(m_ecs->add_component<T>(m_entityStorage->slots[a_entity.index].entity));
        }
        catch (const Error &a_error)
        {
            record_failure(a_error);
            return Result<T *>::failure(a_error);
        }
        catch (...)
        {
            return fail_exception<T *>("World.add_component.exception");
        }
    }
    /// @brief Handle と型を検証し Component を借用する。Multi 型では先頭要素を返す
    template <WorldComponent T> [[nodiscard]] Result<T *> get_component(EntityHandle a_entity)
    {
        auto result = find_component<T>(a_entity);
        if (result.has_value() && !*result.try_value())
        {
            return Result<T *>::failure({ErrorCategory::InvalidArgument, "World.component_missing"});
        }
        return result;
    }
    /// @brief Owner Thread で任意 Component を調べる。const 型は読み取り、欠損時は成功の nullptr を返す
    template <WorldComponent T> [[nodiscard]] Result<T *> find_component(EntityHandle a_entity)
    {
        auto access = check_access();
        if (!access.has_value())
        {
            return Result<T *>::failure(*access.try_error());
        }
        if (!live(a_entity))
        {
            return Result<T *>::failure(invalid_handle("World.get_component"));
        }
        try
        {
            using componentType = std::remove_const_t<T>;
            auto permission = check_component_access(ecs::ComponentID<componentType>(), !std::is_const_v<T>);
            if (!permission.has_value())
            {
                return Result<T *>::failure(*permission.try_error());
            }
            auto *component = m_ecs->get_component<componentType>(m_entityStorage->slots[a_entity.index].entity);
            return Result<T *>::success(component);
        }
        catch (...)
        {
            return fail_exception<T *>("World.get_component.exception");
        }
    }
    /// @brief Multi 型の実体配列を借用する。構造変更後に Span を保持しない
    template <WorldComponent T>
        requires ecs::IsMultiComponent<std::remove_const_t<T>>::value
    [[nodiscard]] Result<std::span<T>> get_components(EntityHandle a_entity)
    {
        auto component = get_component<T>(a_entity);
        if (!component.has_value())
        {
            return Result<std::span<T>>::failure(*component.try_error());
        }
        auto *storage = m_ecs->get_all_components<std::remove_const_t<T>>(m_entityStorage->slots[a_entity.index].entity);
        return Result<std::span<T>>::success(std::span<T>(*storage));
    }
    /// @brief Component を削除する。Multi 型は全要素、更新・Query 中は確定境界へ予約する
    template <ecs::ComponentType T> [[nodiscard]] Result<void> remove_component(EntityHandle a_entity)
    {
        auto access = check_access();
        if (!access.has_value())
        {
            return access;
        }
        if (!live(a_entity))
        {
            return Result<void>::failure(invalid_handle("World.remove_component"));
        }
        try
        {
            const bool willDefer = must_defer();
            if (!willDefer || m_componentAccess)
            {
                auto permission = check_component_access(ecs::ComponentID<T>(), true);
                if (!permission.has_value())
                {
                    return permission;
                }
            }
            if (willDefer)
            {
                return enqueue(WorldCommandBuffer::command{
                    WorldCommandBuffer::ChangeComponent{a_entity, WorldCommandBuffer::apply_remove<T>}});
            }
            auto structure = check_structure();
            if (!structure.has_value())
            {
                return structure;
            }
            ScopedFlag mutation(m_isMutating);
            if constexpr (ecs::IsMultiComponent<T>::value)
            {
                m_ecs->remove_all_components<T>(m_entityStorage->slots[a_entity.index].entity);
            }
            else
            {
                m_ecs->remove_component<T>(m_entityStorage->slots[a_entity.index].entity);
            }
            if constexpr (std::is_same_v<T, CameraComponent> || std::is_same_v<T, TransformComponent>)
            {
                if (m_mainCamera.target == a_entity)
                {
                    m_mainCamera = {};
                }
            }
            return Result<void>::success();
        }
        catch (...)
        {
            return fail_exception<void>("World.remove_component.exception");
        }
    }

    /// @brief Active な単一 Component 群を借用し、各 Entity を World Slot 順に一度ずつ処理する
    /// Callback は Result<void>(EntityHandle, T&...)。参照は Callback 中だけ有効、構造変更は defer を使う
    /// const T は読み取り、T は書き込み権限を要求する。宣言済み System の権限は走査前に検証する
    template <WorldComponent... T, typename F>
        requires(sizeof...(T) > 0 && (!ecs::IsMultiComponent<std::remove_const_t<T>>::value && ...) &&
                 std::is_invocable_r_v<Result<void>, F &, EntityHandle, T &...>)
    [[nodiscard]] Result<void> for_each(F &&a_callback)
    {
        return for_each_impl<true, T...>(std::forward<F>(a_callback));
    }

    /// @brief Owner の寿命照合用に、無効な Entity と Component も含めて Slot 順に列挙する
    /// 借用期間と権限は for_each と同じ。削除予約済みの Entity は常に除外する
    template <WorldComponent T, typename F>
        requires(!ecs::IsMultiComponent<std::remove_const_t<T>>::value &&
                 std::is_invocable_r_v<Result<void>, F &, EntityHandle, const T &>)
    [[nodiscard]] Result<void> for_each_present(F &&a_callback)
    {
        return for_each_impl<true, const T>(std::forward<F>(a_callback), true);
    }

  private:
    friend struct detail::WorldQueryTimingAccess;

    /// @brief 同じ選別・更新処理で走査方式だけを切り替え、全 Slot 走査との比較にも使う
    template <bool UseIndex, WorldComponent... T, typename F>
    [[nodiscard]] Result<void> for_each_impl(F &&a_callback, bool a_includeInactive = false)
    {
        auto access = check_access();
        if (!access.has_value())
        {
            return access;
        }
        try
        {
            const std::array types{ecs::ComponentID<std::remove_const_t<T>>()...};
            constexpr std::array writes{!std::is_const_v<T>...};
            ecs::Archetype required;
            for (std::size_t index = 0; index < types.size(); ++index)
            {
                if (types[index] >= required.size())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "World.component_type_capacity"});
                }
                if (m_componentAccess)
                {
                    auto permission = check_component_access(types[index], writes[index]);
                    if (!permission.has_value())
                    {
                        return permission;
                    }
                }
                required.set(types[index]);
            }
            ScopedFlag iteration(m_isIterating);
            const auto scan = [&](const auto &a_slots) -> Result<void>
            {
                for (const auto index : a_slots)
                {
                    // 前の Callback が後続 Entity の有効状態や削除予約を変えられる
                    const auto &entry = m_entityStorage->slots[index];
                    if (entry.state != SlotState::Live || (!a_includeInactive && !m_ecs->is_entity_active(entry.entity)))
                    {
                        continue;
                    }
                    const auto components =
                        std::tuple<T *...>{m_ecs->get_component<std::remove_const_t<T>>(entry.entity)...};
                    const bool matches = std::apply([a_includeInactive](auto *...a_values)
                    {
                        return ((a_values && (a_includeInactive || a_values->is_active())) && ...);
                    }, components);
                    if (!matches)
                    {
                        continue;
                    }
                    auto result =
                        std::apply([&](auto *...a_values)
                                   { return std::invoke(a_callback, entity_handle(index), *a_values...); }, components);
                    if (!result.has_value())
                    {
                        record_failure(*result.try_error());
                        return result;
                    }
                    if (m_lifecycle == Lifecycle::Failed && m_phase != Phase::Stopping)
                    {
                        return Result<void>::failure(*m_failure);
                    }
                }
                return Result<void>::success();
            };
            if constexpr (UseIndex)
            {
                if (const auto slots = query_slots(required))
                {
                    return scan(*slots);
                }
            }
            return scan(std::views::iota(std::size_t{0}, m_entityStorage->slots.size()));
        }
        catch (...)
        {
            return fail_exception<void>("World.for_each.exception");
        }
    }

  public:
    /// @brief System と宣言を所有する。初期化前だけ登録可能、依存のない同一フェーズでは優先度と登録順を使う
    [[nodiscard]] Result<void> add_system(std::unique_ptr<WorldSystem> a_system, std::int32_t a_priority = 0);
    /// @brief 所有する Command を次の確定境界で実行する。捕捉先は実行または World 破棄まで生存させる
    /// 生成・追加は Command 内で行う。1 回の確定で最大 4096 Command、超過・Callback 失敗は終端失敗
    [[nodiscard]] Result<void> defer(std::function<Result<void>(World &)> a_command);
    /// @brief Owner Thread で、バッファの並び順、各バッファ内の記録順で確定待ちへ移す
    /// 成功時は各バッファを空にし、失敗時は保持する。同じ World の失効 Entity を対象とする変更は無処理
    /// 別 World の Handle と無効な生成先は確定時にエラーになる。型付き変更も呼出元 System の権限を使う
    [[nodiscard]] Result<void> defer_commands(std::span<WorldCommandBuffer> a_buffers);
    /// @brief 単一バッファを Owner Thread で確定待ちへ移す
    [[nodiscard]] Result<void> defer_commands(WorldCommandBuffer &a_buffer);
    /// @brief 初期 Entity と System を準備して一度だけ実行可能にする。失敗時は shutdown で回収する
    [[nodiscard]] Result<void> initialize();
    /// @brief System 実行後に構造変更と Transform を確定する。負の DeltaTime と再入は拒否する
    [[nodiscard]] Result<void> update(std::chrono::nanoseconds a_deltaTime);
    /// @brief 並列に対応した Query System を JobSystem で実行する。Worker が 0 なら直列で実行する
    /// JobSystem は呼出中だけ借用する。Job の外の Owner Thread で呼び、全 Job を回収してから構造を確定する
    [[nodiscard]] Result<void> update(std::chrono::nanoseconds a_deltaTime, JobSystem &a_jobs);
    /// @brief Owner Thread の System 更新中に Local を World へ反映する。接触通知など後続の読み取りに使う
    /// 遅延コマンドを確定せず、Component を走査している間は呼び出せない
    [[nodiscard]] Result<void> refresh_world_transforms();
    /// @brief 初期化を開始した System を逆順で停止し、失敗があっても全所有値を回収する
    /// Owner Thread から複数回呼べる。最初の実行失敗または停止失敗を返す
    [[nodiscard]] Result<void> shutdown();

  private:
    friend class ObjectPool;
    friend class detail::WorldQuerySystemBase;
    template <WorldComponent... T> friend class WorldQuerySystem;

    enum class SlotState
    {
        Free,
        Live,
        Parked,
        Retiring,
        Exhausted
    };
    enum class Lifecycle
    {
        Created,
        Running,
        Failed,
        Stopped
    };
    enum class Phase
    {
        Idle,
        Initializing,
        Updating,
        Committing,
        Stopping
    };
    struct EntitySlot final
    {
        std::uint64_t generation = 1;
        SlotState state = SlotState::Free;
        ecs::Entity entity{};
        SceneInstanceHandle instance{};
        std::string objectId;
        std::string name;
        EntityHandle parent{};
        std::size_t transformSource = k_invalidSlot;
        bool isWorldChanged = false;
    };
    struct EntityStorage final
    {
        /// @brief World の管理配列を同じ予算に接続する
        explicit EntityStorage(std::pmr::memory_resource *a_resource)
            : slots(a_resource), entityToSlot(a_resource), hierarchyOrder(a_resource)
        {
        }

        std::pmr::vector<EntitySlot> slots;
        // ECS ID と World Slot の対応を生存期間だけ保持する
        std::pmr::vector<std::size_t> entityToSlot;
        std::pmr::vector<std::size_t> hierarchyOrder;
        std::size_t parentCount = 0;
        bool isHierarchyDirty = false;
    };
    struct InstanceSlot final
    {
        std::uint64_t generation = 1;
        SlotState state = SlotState::Free;
        std::string sceneId;
        std::size_t entityCount = 0;
        // 貸出中も所属 Entity の追加・破棄は許さず、個体単位の所有権を維持する
        bool isPooled = false;
        std::size_t poolSlot = 0;
        // 音声など、取り消し可能な非同期処理を使った世代だけに確保する
        std::stop_source stop{std::nostopstate};
    };
    class SystemAdapter;
    class SystemAccessScope;
    struct QueryWork final
    {
        std::size_t count = 0;
        std::function<Result<void>(std::size_t, std::size_t, const WorldUpdateContext &, WorldCommandBuffer &,
                                   std::stop_token)> run;
    };
    struct ComponentAccess final
    {
        ecs::Archetype reads;
        ecs::Archetype writes;
    };
    using deferredOperation = std::variant<std::function<Result<void>(World &)>, WorldCommandBuffer::command>;
    struct DeferredCommand final
    {
        deferredOperation operation;
        const ComponentAccess *access = nullptr;
    };

    /// @brief Thread と生存状態を検証する。停止 Callback 中は読取を許可する
    [[nodiscard]] Result<void> check_access() const;
    /// @brief 型 ID の範囲と、現在の System の借用権限を確認する
    [[nodiscard]] Result<void> check_component_access(std::size_t a_type, bool a_isWrite) const;
    /// @brief 借用走査・Lifecycle Callback・再入中の直接構造変更を拒否する
    [[nodiscard]] Result<void> check_structure() const;
    /// @brief 更新または Query によって実体の変更を遅延すべきか返す
    [[nodiscard]] bool must_defer() const noexcept;
    /// @brief Entity の World / 世代 / Instance / 生存を検証する。Owner Thread 専用
    [[nodiscard]] bool live(EntityHandle a_entity) const noexcept;
    /// @brief Instance の World / 世代 / 生存を検証する。Owner Thread 専用
    [[nodiscard]] bool live(SceneInstanceHandle a_instance) const noexcept;
    /// @brief 生存中の Entity を全体または指定した Scene から Slot 順に集める
    [[nodiscard]] Result<std::vector<EntityHandle>> collect_entities(std::optional<SceneInstanceHandle> a_instance) const;
    /// @brief Entity が有効な表示 Camera かを検証する。Component の読取権限違反も伝播する
    [[nodiscard]] Result<bool> can_be_main_camera(EntityHandle a_entity);
    /// @brief Slot の現在世代を非所有 Handle にする
    [[nodiscard]] EntityHandle entity_handle(std::size_t a_index) const noexcept;
    /// @brief 疎な Query の候補 Slot を昇順で返す。密な場合や一時領域の確保失敗時は全走査を選ぶ
    [[nodiscard]] std::optional<std::vector<std::size_t>> query_slots(const ecs::Archetype &a_required) const;
    /// @brief 同じ Instance の公開 Entity を検索する
    [[nodiscard]] Result<EntityHandle> find(SceneInstanceHandle a_instance, std::string_view a_key,
                                            bool a_byName) const;
    /// @brief 世代を照合して物理 Entity を破棄する。削除済みの予約は無処理とする
    void erase_entity(EntityHandle a_entity);
    /// @brief Instance に残る Entity を破棄して世代を進める
    void erase_instance(SceneInstanceHandle a_instance);
    /// @brief 返却された全個体について System の後処理を再貸出より前に一括実行する
    [[nodiscard]] Result<void> flush_pool_returns();
    /// @brief Lifecycle Callback の前に依存を検証し、ECS へ一意の実行順位を渡す
    [[nodiscard]] Result<void> schedule_systems();
    /// @brief 確定した直列順の連続区間から、同時に実行できる Query System をまとめる
    void group_query_systems();
    /// @brief Owner が取得した参照を範囲へ分け、全 Job の回収後にコマンドを規定順へ結合する
    [[nodiscard]] Result<void> run_query_group(std::span<SystemAdapter *const> a_systems, JobSystem &a_jobs);
    /// @brief 更新の共通処理。JobSystem を指定された呼び出しにだけ並列経路を適用する
    [[nodiscard]] Result<void> update_impl(std::chrono::nanoseconds a_deltaTime, JobSystem *a_jobs);
    /// @brief Thread と World の状態を確認し、呼び出し元の権限とともに末尾へコマンドを移す
    [[nodiscard]] Result<void> enqueue(deferredOperation a_operation);
    /// @brief 型付きコマンドを Owner Thread の確定境界で実行する
    [[nodiscard]] Result<void> apply_command(const WorldCommandBuffer::command &a_command);
    /// @brief 追加された予約も含めて上限内で実行し、Transform を同期する
    [[nodiscard]] Result<void> commit();
    /// @brief Scene の全生存 Transform の Dirty 行列を同期する
    [[nodiscard]] Result<void> synchronize_transforms();
    /// @brief 親を子より前に同期できる順に生存 Slot を並べ直す
    void rebuild_hierarchy_order();
    /// @brief 最初の終端失敗を保持する。Owner Thread 専用
    void record_failure(Error a_error);
    /// @brief 無効 Handle の失敗を構築する
    [[nodiscard]] static Error invalid_handle(const char *a_operation);
    /// @brief 予期しない例外を終端失敗へ変換する。部分更新の再試行は許可しない
    template <typename T> [[nodiscard]] Result<T> fail_exception(const char *a_operation)
    {
        record_failure({ErrorCategory::Fatal, a_operation});
        return Result<T>::failure(*m_failure);
    }

    const std::uint64_t m_id;
    const std::thread::id m_owner;
    std::unique_ptr<MemoryAllocator> m_allocator;
    std::optional<EntityStorage> m_entityStorage;
    std::unique_ptr<ecs::ECSManager> m_ecs;
    static constexpr auto k_invalidSlot = (std::numeric_limits<std::size_t>::max)();
    std::vector<InstanceSlot> m_instances;
    // 初めてプールを作る時だけ確保する。World 停止後にプールから逆参照させない
    struct PoolLifetime final
    {
    };
    std::shared_ptr<PoolLifetime> m_poolLifetime;
    bool m_hasPoolReturns = false;
    bool m_isFlushingReturns = false;
    std::vector<SystemAdapter *> m_systems;
    std::vector<DeferredCommand> m_commands;
    struct CameraShake final
    {
        CameraShakeSettings settings;
        std::int32_t id = 0;
        // Tick ごとの秒換算で終了が 1 Tick 遅れないよう、経過時間をナノ秒のまま加算する
        std::chrono::duration<double, std::nano> elapsed{};

        /// @brief 終了判定と位相の評価に同じ経過秒数を返す
        [[nodiscard]] double elapsed_seconds() const noexcept
        {
            return std::chrono::duration<double>(elapsed).count();
        }
    };
    // 始点は所有値、終点だけが世代付き参照。選択解除と同時に遷移と揺れを破棄する
    struct MainCameraState final
    {
        EntityHandle target{};
        CameraView source{};
        double duration = 0;
        double elapsed = 0;
        std::vector<CameraShake> shakes;
    };
    MainCameraState m_mainCamera{};
    struct CameraOverride final
    {
        std::uint64_t id;
        MainCameraState previous;
    };
    std::vector<CameraOverride> m_cameraOverrides;
    std::uint64_t m_lastCameraOverride = 0;
    /// @brief 検証とブレンドの始点評価に成功してから選択を確定する
    [[nodiscard]] Result<void> select_camera(EntityHandle a_entity, double a_blendSeconds, bool a_temporary);
    std::int32_t m_lastCameraShakeId = 0;
    const ComponentAccess *m_componentAccess = nullptr;
    JobSystem *m_updateJobs = nullptr;
    Lifecycle m_lifecycle = Lifecycle::Created;
    Phase m_phase = Phase::Idle;
    bool m_isIterating = false;
    bool m_isMutating = false;
    WorldUpdateContext m_context{};
    std::optional<Error> m_failure;
};

namespace detail
{
/// @brief World が Owner 上で呼び出し、型付き Query を Job 用の範囲に変換する内部契約
class WorldQuerySystemBase : public WorldSystem
{
    friend class cue::World;

  private:
    /// @brief 有効な Component の借用を集める。Job からはこの関数を呼ばない
    [[nodiscard]] virtual Result<World::QueryWork> prepare_query(World &a_world) const = 0;
};
} // namespace detail

/// @brief 1 Entity ごとに独立した Query System。T は書き込み、const T は読み取りを表す
/// 更新では割り当てられた Component と専用バッファだけを借用する。外部の可変状態は共有しない
/// initialize / shutdown は Owner Thread で実行する。構造変更コマンド用の追加権限は宣言で指定できる
template <WorldComponent... T> class WorldQuerySystem : public detail::WorldQuerySystemBase
{
    static_assert(sizeof...(T) > 0 && (!ecs::IsMultiComponent<std::remove_const_t<T>>::value && ...));

  public:
    /// @brief 実行順と追加の Component 権限を所有する。Query の権限は T から導出する
    explicit WorldQuerySystem(WorldSystemDesc a_desc = {}) : m_desc(std::move(a_desc))
    {
    }

    /// @brief Query から導出した権限を、登録時に World へ渡す
    [[nodiscard]] WorldSystemDesc describe() const final
    {
        auto desc = m_desc;
        if (!desc.access)
        {
            desc.access.emplace();
        }
        ((std::is_const_v<T> ? desc.access->reads : desc.access->writes)
             .push_back(ecs::ComponentID<std::remove_const_t<T>>()), ...);
        return desc;
    }

    /// @brief 直列更新では従来の Query で同じ Callback を呼び、構造変更を確定境界へ移す
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) final
    {
        WorldCommandBuffer commands;
        auto updated = a_world.for_each<T...>([&](EntityHandle a_entity, T &...a_components)
            { return update_entity(a_entity, a_context, commands, a_components...); });
        return updated.has_value() ? a_world.defer_commands(commands) : std::move(updated);
    }

  protected:
    /// @brief この Entity に割り当てられた参照だけを操作する。引数の参照は Callback の間だけ有効
    /// 他の Entity の構造変更は a_commands に記録する。World API や Job の待機を行わない
    [[nodiscard]] virtual Result<void> update_entity(EntityHandle a_entity, const WorldUpdateContext &a_context,
                                                     WorldCommandBuffer &a_commands, T &...a_components) const = 0;

  private:
    struct Row final
    {
        EntityHandle entity;
        std::tuple<T *...> components;
    };

    /// @brief Owner が従来のスロット順で借用を集める。Worker には結果の範囲だけが渡る
    [[nodiscard]] Result<World::QueryWork> prepare_query(World &a_world) const final
    {
        using workResult = Result<World::QueryWork>;
        std::vector<Row> rows;
        auto collected = a_world.for_each<T...>([&](EntityHandle a_entity, T &...a_components)
            {
                rows.push_back({a_entity, {std::addressof(a_components)...}});
                return Result<void>::success();
            });
        if (!collected.has_value())
        {
            return workResult::failure(*collected.try_error());
        }
        const auto count = rows.size();
        return workResult::success({count,
            [this, rows = std::move(rows)](std::size_t a_first, std::size_t a_end, const WorldUpdateContext &a_context,
                                           WorldCommandBuffer &a_commands, std::stop_token a_stop) -> Result<void>
            {
                for (auto index = a_first; index < a_end; ++index)
                {
                    if (a_stop.stop_requested())
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "World.query_job_stopped"});
                    }
                    const auto &row = rows[index];
                    auto result = std::apply([&](T *...a_components)
                        { return update_entity(row.entity, a_context, a_commands, *a_components...); }, row.components);
                    if (!result.has_value())
                    {
                        return result;
                    }
                }
                return Result<void>::success();
            }});
    }

    const WorldSystemDesc m_desc;
};

template <ecs::ComponentType... T>
Result<void> WorldCommandBuffer::create_entity(SceneInstanceHandle a_instance, std::string_view a_objectId,
                                               std::string_view a_name)
{
    try
    {
        // Component ID の採番と World の照合は確定まで遅らせる
        return record(CreateEntity{a_instance, std::string(a_objectId), std::string(a_name),
                                   {InitialComponent{ecs::ComponentID<T>, apply_add<T>}...}});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::Fatal, "WorldCommandBuffer.create_entity.exception"});
    }
}

template <ecs::ComponentType T> Result<void> WorldCommandBuffer::add_component(EntityHandle a_entity)
{
    return record(ChangeComponent{a_entity, apply_add<T>});
}

template <ecs::ComponentType T> Result<void> WorldCommandBuffer::remove_component(EntityHandle a_entity)
{
    return record(ChangeComponent{a_entity, apply_remove<T>});
}

template <ecs::ComponentType T> Result<void> WorldCommandBuffer::apply_add(World &a_world, EntityHandle a_entity)
{
    auto added = a_world.add_component<T>(a_entity);
    return added.has_value() ? Result<void>::success() : Result<void>::failure(*added.try_error());
}

template <ecs::ComponentType T> Result<void> WorldCommandBuffer::apply_remove(World &a_world, EntityHandle a_entity)
{
    return a_world.remove_component<T>(a_entity);
}
} // namespace cue
