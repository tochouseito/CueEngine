#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <Foundation/Result.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
class World;

/// @brief 個体数で指定する。待機枠がなければ上限まで一単位ずつ増設し、上限では取得を拒否する
struct ObjectPoolSettings final
{
    std::size_t initialCapacity = 0;
    std::size_t growth = 1;
    std::size_t maxCapacity = 1;

    /// @brief 初期数が上限未満なら増設単位が必要。Instance の索引範囲を超える設定を拒否する
    [[nodiscard]] bool valid() const noexcept;
};

/// @brief 一回の貸出を識別する非所有値。返却時に Instance と所属 Entity の世代がともに失効する
struct ObjectLease final
{
    std::size_t slot = 0;
    SceneInstanceHandle instance{};
};

/// @brief 待機、使用、返却待ちの合計が容量。増設回数は初期生成を除く成功回数
struct ObjectPoolStats final
{
    std::size_t capacity = 0;
    std::size_t available = 0;
    std::size_t inUse = 0;
    std::size_t pending = 0;
    std::uint64_t expansions = 0;
    std::uint64_t exhaustions = 0;
    std::size_t maxCapacity = 0;
};

/// @brief 同じ定義から作った World の Instance を個体単位で所有する
/// World の Owner Thread 専用、再入不可。生成・増設・回収・破棄は構造変更できる境界で行う
/// World の停止時にも全貸出が失効する。Component の借用は返却までに終える
class ObjectPool final
{
  public:
    using factory = std::function<Result<SceneInstanceHandle>(World &)>;

    /// @brief create だけが生成できる構築 Key
    class ConstructionKey final
    {
      public:
        /// @brief Factory から Constructor へ Key を渡す
        ConstructionKey(ConstructionKey &&) = default;

      private:
        friend class ObjectPool;
        /// @brief 未検証の設定で構築させない
        ConstructionKey() = default;
    };
    /// @brief 生成処理と容量設定を所有する。外部からは create で構築する
    explicit ObjectPool(ConstructionKey, World &a_world, ObjectPoolSettings a_settings, factory a_create);
    /// @brief 生成処理を所有し初期容量を確保する。生成処理は新規 Instance の所有権だけを渡す
    /// 初期生成に失敗した場合は作成済みの個体も回収する。Prefab には create_prefab_pool を使う
    [[nodiscard]] static Result<std::unique_ptr<ObjectPool>> create(World &a_world, ObjectPoolSettings a_settings,
                                                                    factory a_create);

    /// @brief すべての個体を World から取り除く。World 停止後は管理情報だけを破棄する
    ~ObjectPool();
    /// @brief 同じ Instance の二重所有を禁止する
    ObjectPool(const ObjectPool &) = delete;
    /// @brief 貸出元の所有権を上書きしない
    ObjectPool &operator=(const ObjectPool &) = delete;

    /// @brief 待機枠を一つ公開する。増設失敗では既存の貸出と件数を維持し、上限では ObjectPool.exhausted を返す
    [[nodiscard]] Result<ObjectLease> acquire();
    /// @brief Owner Thread の更新中にも準備済みの枠だけを渡す。空なら無効な貸出を返し増設を予約する
    [[nodiscard]] Result<ObjectLease> acquire_ready();
    /// @brief 構造変更境界で予約した増設を行う。空きが戻っていれば追加しない
    [[nodiscard]] Result<void> replenish();
    /// @brief 現在の世代を照合し、このプールの貸出中の Instance に限り Slot を返す
    [[nodiscard]] std::optional<ObjectLease> current_lease(SceneInstanceHandle a_instance) const noexcept;
    /// @brief 単一ルートの貸出から、生成時のルートを現在の世代で返す。全 Entity の走査は行わない
    [[nodiscard]] Result<EntityHandle> root(ObjectLease a_lease) const;
    /// @brief このプールで現在使用中の参照だけを World の Instance に解決する
    [[nodiscard]] Result<SceneInstanceHandle> resolve(ObjectLease a_lease) const;
    /// @brief 更新・衝突通知中でも直ちに旧世代を無効にする。借用中の Component は移動しない
    /// 失敗時は貸出状態を変更しない。成功したら旧 Component への書き込みを終える
    [[nodiscard]] Result<void> release(ObjectLease a_lease);
    /// @brief 構造変更境界で外部状態を回収し、全 Component と親参照を復元してから貸出を許可する
    /// 復元の失敗時は部分的な個体を公開せず、World の停止処理で回収する
    [[nodiscard]] Result<void> collect_returns();
    /// @brief Owner Thread で現在の件数を取得する。World 停止後は失敗を返す
    [[nodiscard]] Result<ObjectPoolStats> statistics() const;

  private:
    enum class State
    {
        Available,
        InUse,
        Pending
    };
    struct Member;
    struct Slot;

    /// @brief 所有 World の寿命と利用可能な時点を確認する
    [[nodiscard]] Result<void> check_access(bool a_structural) const;
    /// @brief 全個体を用意できた場合にだけ待機枠へ追加する
    [[nodiscard]] Result<void> grow(std::size_t a_count);
    /// @brief 末尾から指定数まで戻す。生成失敗と全体破棄で共用する
    void discard_after(std::size_t a_size) noexcept;
    /// @brief 全所属 Entity をまとめて公開または退避する
    void set_visible(Slot &a_slot, bool a_visible);
    /// @brief 戻り値が失敗ならどの世代も変更しない
    [[nodiscard]] Result<void> retire(Slot &a_slot);
    /// @brief 生成時の親子とカメラの内部参照を現在の世代へ結び直す
    void bind_references(Slot &a_slot);

    World &m_world;
    std::weak_ptr<void> m_lifetime;
    ObjectPoolSettings m_settings;
    bool m_needsGrowth = false;
    factory m_create;
    std::vector<Slot> m_slots;
    std::vector<std::size_t> m_available;
    std::vector<std::size_t> m_pending;
    std::uint64_t m_expansions = 0;
    std::uint64_t m_exhaustions = 0;
    bool m_isGrowing = false;
};
} // namespace cue
