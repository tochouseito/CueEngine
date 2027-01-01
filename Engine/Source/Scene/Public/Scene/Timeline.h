#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <Assets/AssetId.h>
#include <Assets/SplineMotion.h>
#include <Foundation/Result.h>

namespace cue
{
/// @brief 同じ Timeline 内の全 Track が共有する単位。秒と World 距離を自動換算しない
enum class TimelineClock : std::uint8_t
{
    Seconds,
    Distance,
};

enum class TimelineEventKind : std::uint8_t
{
    Signal,
    SpawnPrefab,
    Camera,
    Audio,
    Effect,
};

/// @brief 長さ 0 は単発、それ以外は終端を含まない区間
struct TimelineInterval final
{
    double start{};
    double end{};

    /// @brief マーカー解決後の区間を比較する
    [[nodiscard]] bool operator==(const TimelineInterval &) const = default;
};

/// @brief ID は Scene 内で一意。マーカー指定時の start はその位置からの距離
struct TimelineEvent final
{
    std::string id;
    std::string name;
    TimelineEventKind kind = TimelineEventKind::Signal;
    double start{};
    double duration{};
    std::string marker;
    std::string assetId;
    // 0 は通常の生成。同じ Scene 内で Prefab と容量が一致する出現だけがプールを共有する
    std::uint32_t poolCapacity{};
    // 距離基準でもブレンドとシェイクは秒で指定する。振幅 0 は切り替えのみ
    double blendSeconds{};
    float shakeAmplitude{};
    double shakeSeconds = 0.3;
    double shakeHz = 12;
    bool isBgm{};
    bool loopAudio{};
    float gain = 1;

    /// @brief 保存する Asset ID の種類を決める。Object 参照と混同しない
    [[nodiscard]] std::optional<AssetKind> asset_kind() const noexcept;

    /// @brief 再生位置や実行時 Handle を含まない保存値を比較する
    [[nodiscard]] bool operator==(const TimelineEvent &) const = default;
};

/// @brief 対象は同じ Scene 内の Object ID。リストの順序は同じ位置のイベントの順序として保存する
struct TimelineTrack final
{
    std::string id;
    std::string name;
    std::string targetId;
    std::vector<TimelineEvent> events;

    /// @brief 割り当てとイベント順を含めて比較する
    [[nodiscard]] bool operator==(const TimelineTrack &) const = default;
};

/// @brief Scene に埋め込む演出の定義。距離基準でのみ Spline の Object ID を指定する
struct SceneTimeline final
{
    std::string id;
    std::string name;
    TimelineClock clock = TimelineClock::Seconds;
    double length{};
    std::string splineId;
    std::vector<TimelineTrack> tracks;

    /// @brief 自身のイベントと対応する Spline 設定を呼出中だけ借り、マーカーの現在位置で区間を検証する
    /// 秒基準では a_motion は不要。失敗時も定義は変更しない
    [[nodiscard]] Result<TimelineInterval> resolve_interval(const TimelineEvent &a_event,
                                                            const SplineMotion *a_motion = nullptr) const;

    /// @brief 再生時の状態と分離した演出全体を比較する
    [[nodiscard]] bool operator==(const SceneTimeline &) const = default;
};
} // namespace cue
