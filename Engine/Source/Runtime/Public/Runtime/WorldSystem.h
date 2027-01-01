#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include <ECS/ECSManager.h>
#include <Foundation/Result.h>

namespace cue
{
class World;

/// @brief World の更新入力。時間の計測・FPS 待機は呼出側が行う
struct WorldUpdateContext final
{
    std::chrono::nanoseconds deltaTime{};
    std::uint64_t tick = 0;
};

/// @brief 1 Tick 内の実行順。各フェーズの構造変更は従来どおり World の確定境界で反映する
enum class WorldSystemPhase
{
    PreUpdate,
    Update,
    PostUpdate
};

/// @brief System が借用する Component 型を宣言する。書き込み権限は読み取りも含む
/// World 経由の借用・追加・削除に適用する。Entity 単位の構造変更は World の確定規則に従う
struct WorldSystemAccess final
{
    std::vector<std::size_t> reads;
    std::vector<std::size_t> writes;

    /// @brief 型の列を登録時に検証できる Component ID の列へ変換する
    template <ecs::ComponentType... T> [[nodiscard]] static std::vector<std::size_t> types()
    {
        return {ecs::ComponentID<std::remove_cv_t<T>>()...};
    }
};

/// @brief World が登録時に所有する System の実行契約。ID は同じ World 内で一意とする
/// 空の ID は他の System から参照できない。access が未指定の System は従来の直列アクセス権を持つ
/// access に空の値を指定した場合は、いずれの Component も借用できない
/// 初期化と更新はフェーズおよび前後関係に従い、停止は初期化を開始した順序の逆順で行う
struct WorldSystemDesc final
{
    std::string id;
    WorldSystemPhase phase = WorldSystemPhase::Update;
    std::vector<std::string> before;
    std::vector<std::string> after;
    std::optional<WorldSystemAccess> access;
};

/// @brief World が一意所有する System。Callback は World の Owner Thread で直列に実行する
/// World の借用は Callback 中だけ有効。構造追加は defer を使い、値の変更は直接行える
/// Callback の失敗後は World を再更新せず shutdown する。部分初期化の回収も shutdown が担う
class WorldSystem
{
  public:
    /// @brief 所有する派生 System を破棄する
    virtual ~WorldSystem() = default;
    /// @brief 登録時に一度だけ実行契約を返す。借用権限は Lifecycle Callback とそこから予約した Command に適用する
    [[nodiscard]] virtual WorldSystemDesc describe() const
    {
        return {};
    }
    /// @brief 更新前に一度だけ初期化する
    [[nodiscard]] virtual Result<void> initialize(World &)
    {
        return Result<void>::success();
    }
    /// @brief 時間入力を使って World の状態を更新する
    [[nodiscard]] virtual Result<void> update(World &, const WorldUpdateContext &) = 0;
    /// @brief 返却をまとめて確定する際、World::was_returned に該当する旧世代の外部状態を回収する
    /// Owner Thread で借用終了後に呼ばれる。構造変更と再入は禁止。失敗時は World を停止する
    [[nodiscard]] virtual Result<void> on_pool_returns(World &)
    {
        return Result<void>::success();
    }
    /// @brief 初期化を開始した System を逆順に回収する。失敗しても再呼出しは行わない
    [[nodiscard]] virtual Result<void> shutdown(World &)
    {
        return Result<void>::success();
    }
};
} // namespace cue
