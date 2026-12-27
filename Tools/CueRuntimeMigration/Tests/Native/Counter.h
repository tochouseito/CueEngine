#pragma once

#include <cstdint>
#include <string>

#include <Script/Module.h>

namespace migration
{
/// @brief 祖先の保護された const noexcept メソッドも通常の native 呼び出しとして利用する
class CounterBase : public cue::Behaviour
{
  protected:
    /// @brief 1 回の更新に適用する増分
    [[nodiscard]] int increment() const noexcept
    {
        return 2;
    }
};

/// @brief ライフサイクルは C# 側が受け持ち、状態は各インスタンスで独立して保持する
class Counter : public CounterBase
{
  public:
    void start() override = 0;
    int value = 0;
    int hits = 0;
    std::string audioId;

  protected:
    /// @brief 参照を値として保存し、借用したデータへのポインタを残さない
    void configure(const cue::AudioRef &a_sound, cue::ScriptSceneRef, const cue::TableRef<cue::ItemRow> &,
                   cue::TableRef<cue::ItemNameRow>, cue::TableRef<cue::EnemyRow>, int a_initial)
    {
        audioId = a_sound.id;
        value = a_initial;
    }

    /// @brief 更新値を受け取る
    void add(int a_amount) noexcept
    {
        value += a_amount;
    }

    /// @brief C# が選択した衝突コールバック中だけ接触情報を参照する
    void hit(const cue::ScriptCollision &a_event)
    {
        if (a_event.isTrigger)
        {
            ++hits;
        }
    }
};
} // namespace migration
