#pragma once

#include "DungeonParticipant.h"

namespace game
{
/// @brief 敵から参照する戦闘データとプレイヤーへの通知をまとめる
class DungeonEnemy : public DungeonParticipant
{
  protected:
    /// @brief 再挑戦に備えて親からの相対姿勢を保存する
    void save_spawn() { m_spawn = transform; }
    /// @brief 敵の初期姿勢を復元する
    void restore_spawn() { transform.set(m_spawn); }
    /// @brief プレイヤーの現在のワールド位置を取得する
    [[nodiscard]] cue::math::float3 target_position(const cue::ScriptObjectRef &a_player)
    {
        return find_object(a_player).world_transform().position;
    }
    /// @brief 敵の現在のワールド位置を取得する
    [[nodiscard]] cue::math::float3 current_position() { return game_object_ref().world_transform().position; }
    /// @brief 同じ一振りの連続ヒットを防ぐ番号を返す
    [[nodiscard]] std::uint32_t strike_sequence() const noexcept { return m_state.attackSequence; }
    /// @brief プレイヤーの攻撃範囲を返す
    [[nodiscard]] float strike_range() const noexcept { return m_state.strikeRange; }
    /// @brief 現在の一振りによるダメージを返す
    [[nodiscard]] int strike_damage() const noexcept { return m_state.strikeDamage; }
    /// @brief 敵の初期 HP を返す
    [[nodiscard]] int enemy_hp() const noexcept { return m_state.enemyHp; }
    /// @brief 敵の攻撃間隔を秒で返す
    [[nodiscard]] float attack_interval() const noexcept { return m_state.enemyAttackInterval; }
    /// @brief 封印扉が開いているか返す
    [[nodiscard]] bool gate_open() const noexcept { return m_state.isGateOpen; }

    /// @brief 一振りごとの衝突音をプレイヤー側で同期する
    void strike_hit(const cue::ScriptObjectRef &a_player)
    {
        with_run(a_player, [](DungeonRun &a_run) { a_run.strike_hit(); });
    }

    /// @brief 番人を倒したことと付与する経験値を通知する
    void guard_defeated(const cue::ScriptObjectRef &a_player, double a_experience)
    {
        const int reward = static_cast<int>(std::clamp(a_experience, 0.0, static_cast<double>(k_maxExperience)));
        with_run(a_player, [reward](DungeonRun &a_run) { a_run.guard_defeated(reward); });
    }

    /// @brief 強攻撃の予告を画面に出す
    void warn_attack(const cue::ScriptObjectRef &a_player)
    {
        with_run(a_player, [](DungeonRun &a_run) { a_run.warn_attack(); });
    }

    /// @brief このフレームに取得した攻撃力をプレイヤーに通知する
    void attack_player(const cue::ScriptObjectRef &a_player)
    {
        with_run(a_player, [this](DungeonRun &a_run) { a_run.take_damage(m_state.enemyAttack); });
    }

  private:
    cue::math::floatTransform m_spawn;
};
} // namespace game
