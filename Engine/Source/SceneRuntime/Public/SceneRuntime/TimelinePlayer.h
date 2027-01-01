#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <Scene/Timeline.h>

namespace cue
{
enum class TimelineState : std::uint8_t
{
    Stopped,
    Playing,
    Paused,
    Finished,
};

enum class TimelineAction : std::uint8_t
{
    Trigger, // 前進時だけ発火する単発
    Enter,
    Leave,
    Restore, // 再生成や発音を伴わない区間状態の復元
};

/// @brief 添字は発行した Player の definition に対応し、Track と Event の保存順を保つ
struct TimelineChange final
{
    double position;
    std::size_t track;
    std::size_t event;
    TimelineAction action;

    /// @brief 時間の分割方法が異なる場合も同じ境界を通過したか照合する
    [[nodiscard]] bool operator==(const TimelineChange &) const = default;
};

/// @brief Scene 実体ごとに定義と境界索引を所有する。更新元の Thread で直列に操作する
/// 操作失敗時は位置、再生状態、直前の出力を維持する。ゲーム固有の副作用は呼出側が処理する
class TimelinePlayer final
{
  public:
    /// @brief 出力領域の予約を含めて所有権を移す
    TimelinePlayer(TimelinePlayer &&) noexcept = default;
    /// @brief 以前の再生状態と出力は移動元の状態で置き換える
    TimelinePlayer &operator=(TimelinePlayer &&) noexcept = default;
    /// @brief 検証済み Scene の定義を複製し、呼出中だけ借りる Spline 設定から境界を確定する
    [[nodiscard]] static Result<TimelinePlayer> create(const SceneTimeline &a_definition,
                                                       const SplineMotion *a_motion = nullptr);
    /// @brief 停止中と完了後は速度の符号に応じて始点または終点から開始する
    [[nodiscard]] Result<void> play(bool a_loop = false, double a_speed = 1);
    /// @brief 一時停止中も有効な区間と位置を維持する
    void pause() noexcept;
    /// @brief 一時停止状態だけを解除し、現在位置の単発を再送しない
    void resume() noexcept;
    /// @brief 有効な区間を終了し、次の開始までは位置 0 のイベントも発火させない
    void stop() noexcept;
    /// @brief 通過イベントを送らず指定位置の状態を復元する。停止中と完了後は一時停止になる
    [[nodiscard]] Result<void> seek(double a_position);
    /// @brief 有限の符号付き倍率を設定する。0 は位置を固定する
    [[nodiscard]] Result<void> set_speed(double a_speed);
    /// @brief 秒または移動距離の非負の差分に倍率を掛け、途中の周回も含む境界を列挙する
    [[nodiscard]] Result<void> advance(double a_delta);
    /// @brief Player の寿命内で定義を借りる。移動後の参照は無効
    [[nodiscard]] const SceneTimeline &definition() const noexcept
    {
        return m_definition;
    }
    /// @brief 直前の操作の出力を次の操作または移動・破棄まで借りる。参照しても消費しない
    [[nodiscard]] std::span<const TimelineChange> changes() const noexcept
    {
        return m_changes;
    }
    /// @brief 有効な区間数を返す。単発は含まない
    [[nodiscard]] std::size_t active_count() const noexcept
    {
        return m_active;
    }
    /// @brief 現在の再生状態を返す
    [[nodiscard]] TimelineState state() const noexcept
    {
        return m_state;
    }
    /// @brief Timeline の単位で再生位置を返す
    [[nodiscard]] double position() const noexcept
    {
        return m_position;
    }
    /// @brief 方向を含む倍率を返す
    [[nodiscard]] double speed() const noexcept
    {
        return m_speed;
    }
    /// @brief 周回再生の設定を返す
    [[nodiscard]] bool loop() const noexcept
    {
        return m_loop;
    }

  private:
    struct Range final
    {
        TimelineInterval interval;
        std::size_t track;
        std::size_t event;
    };

    /// @brief 境界を構築する前の状態は外部へ公開しない
    TimelinePlayer() = default;
    /// @brief 区間を移動先で再評価し、巻き戻し時に単発や通常の開始処理を呼ばない
    void restore(double a_position, bool a_stop) noexcept;
    /// @brief 周回分を含む出力サイズを先に検証し、途中までの結果を残さない
    [[nodiscard]] Result<void> cross(double a_position, double a_wraps, bool a_reverse);

    SceneTimeline m_definition;
    std::vector<Range> m_ranges;
    std::vector<TimelineChange> m_forward;
    std::vector<TimelineChange> m_reverse;
    std::vector<TimelineChange> m_changes;
    std::size_t m_active{};
    double m_position{};
    double m_rounding{};
    double m_positionScale{};
    double m_speed = 1;
    TimelineState m_state = TimelineState::Stopped;
    bool m_loop{};
};
} // namespace cue
