#include <SceneRuntime/TimelinePlayer.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

namespace
{
using namespace cue;

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition);                                               \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief 開始点と終端、異なる Track と同じ Track の同位置に単発と区間を置く
SceneTimeline definition()
{
    SceneTimeline timeline;
    timeline.length = 1;
    timeline.tracks.resize(2);
    timeline.tracks[0].events = {{"a", "Start", TimelineEventKind::Audio, 0},
                                 {"b", "Enemy", TimelineEventKind::SpawnPrefab, 0.5},
                                 {"c", "Camera", TimelineEventKind::Camera, 0.5, 0.5},
                                 {"d", "End", TimelineEventKind::Signal, 1}};
    timeline.tracks[1].events = {{"e", "Effect", TimelineEventKind::Effect, 0, 0.5},
                                 {"f", "Arrival", TimelineEventKind::Signal, 0.5}};
    return timeline;
}

/// @brief 位置と発火数だけでなく、区間の開始・終了を含めた全出力の順序を照合する
int check_partition(double a_speed)
{
    auto created = TimelinePlayer::create(definition());
    CHECK(created.has_value());
    auto player = created.take_value();
    CHECK(player.play(true, a_speed).has_value());
    CHECK(player.advance(3.5).has_value());
    const std::vector<TimelineChange> expected(player.changes().begin(), player.changes().end());
    CHECK(player.position() == 0.5 && player.active_count() == 1);
    CHECK(expected.size() == (a_speed > 0 ? 28 : 13));
    if (a_speed > 0)
    {
        CHECK(expected[0].event == 1 && expected[1].event == 2 && expected[2].track == 1 && expected[3].event == 1);
        CHECK(expected[4].action == TimelineAction::Leave && expected[5].position == 1 && expected[6].position == 0);
    }
    else
    {
        CHECK(std::ranges::none_of(
            expected, [](const auto &a_change)
            { return a_change.action == TimelineAction::Trigger || a_change.action == TimelineAction::Enter; }));
    }
    player.stop();
    CHECK(player.play(true, a_speed).has_value());
    std::vector<TimelineChange> actual;
    for (int tick = 0; tick < 35; ++tick)
    {
        CHECK(player.advance(0.1).has_value());
        actual.insert(actual.end(), player.changes().begin(), player.changes().end());
    }
    CHECK(actual == expected && player.active_count() == 1);
    return 0;
}

/// @brief シークと逆再生による区間の復元では Audio と SpawnPrefab の単発を出力しない
int check_control()
{
    auto created = TimelinePlayer::create(definition());
    CHECK(created.has_value());
    auto player = created.take_value();
    CHECK(player.advance(1).has_value() && player.changes().empty());
    CHECK(player.play().has_value() && player.changes().size() == 2 && player.active_count() == 1);
    CHECK(player.changes()[0].action == TimelineAction::Trigger && player.changes()[1].action == TimelineAction::Enter);
    CHECK(player.play().has_value() && player.changes().empty());
    CHECK(player.advance(0.25).has_value() && player.changes().empty());
    player.pause();
    CHECK(player.advance(2).has_value() && player.position() == 0.25 && player.changes().empty());
    player.resume();
    CHECK(player.set_speed(2).has_value());
    CHECK(player.advance(0.125).has_value() && player.position() == 0.5 && player.changes().size() == 4);
    player.pause();
    player.resume();
    CHECK(player.advance(0).has_value() && player.changes().empty());
    CHECK(player.set_speed(0).has_value() && player.advance(10).has_value() && player.position() == 0.5);
    CHECK(player.set_speed(-1).has_value() && player.advance(0.25).has_value());
    CHECK(player.changes().size() == 2 && player.changes()[0].action == TimelineAction::Leave &&
          player.changes()[1].action == TimelineAction::Restore && player.active_count() == 1);
    CHECK(player.seek(1).has_value() && player.changes().size() == 1 && player.active_count() == 0);
    CHECK(player.seek(0.5).has_value() && player.changes().size() == 1 && player.active_count() == 1);
    CHECK(player.changes().front().action == TimelineAction::Restore && player.changes().front().track == 0);
    CHECK(player.advance(0.5).has_value() && player.state() == TimelineState::Finished && player.position() == 0);
    player.stop();
    CHECK(player.changes().size() == 1 && player.changes()[0].action == TimelineAction::Leave);
    player.stop();
    player.resume();
    CHECK(player.changes().empty() && player.state() == TimelineState::Stopped && player.active_count() == 0);
    CHECK(player.seek(0).has_value() && player.state() == TimelineState::Paused);
    CHECK(player.changes().size() == 1 && player.changes().front().action == TimelineAction::Restore);
    CHECK(player.play().has_value() && player.changes().empty());
    CHECK(player.advance(100).has_value() && player.changes().size() == 6 && player.active_count() == 0);
    CHECK(player.position() == 1 && player.state() == TimelineState::Finished);
    CHECK(player.advance(1).has_value() && player.changes().empty());
    CHECK(player.play().has_value() && player.changes().size() == 2);
    return 0;
}

/// @brief 小数の区間と周回端を同時に越える場合、逆方向の微小な差分でも一周ずれない
int check_rounding()
{
    SceneTimeline timeline;
    timeline.length = 1;
    timeline.tracks.resize(1);
    timeline.tracks[0].events = {{"a", "Signal", TimelineEventKind::Signal, 0.3}};
    auto created = TimelinePlayer::create(timeline);
    CHECK(created.has_value());
    auto player = created.take_value();
    CHECK(player.play(true).has_value() && player.advance(2.3).has_value());
    CHECK(player.changes().size() == 3 && player.position() == 0.3);
    timeline.length = 0.1;
    timeline.tracks[0].events[0].start = 0;
    created = TimelinePlayer::create(timeline);
    CHECK(created.has_value());
    player = created.take_value();
    CHECK(player.play(true).has_value() && player.advance(0.3).has_value());
    CHECK(player.changes().size() == 3 && player.position() == 0);

    created = TimelinePlayer::create(definition());
    CHECK(created.has_value());
    player = created.take_value();
    CHECK(player.play(true, -1).has_value() && player.advance(1e-16).has_value());
    CHECK(player.position() > 0.99 && player.changes().size() <= 1);
    player.stop();
    CHECK(player.play(false, -1).has_value() && player.advance(1).has_value());
    CHECK(player.state() == TimelineState::Finished && player.active_count() == 1);
    CHECK(player.play().has_value() && player.changes().size() == 3);
    CHECK(player.changes()[0].action == TimelineAction::Leave && player.active_count() == 1);
    return 0;
}

/// @brief 16 ms 刻み、60 Hz、十進小数の更新で内部境界への到達と周回の列を比較する
int check_ticks()
{
    for (const double length : {0.1, 0.3, 1.0, 3.0})
    {
        auto timeline = definition();
        timeline.length = length;
        timeline.tracks[0].events[1].start = length * 0.3;
        timeline.tracks[0].events[2].start = length * 0.2;
        timeline.tracks[0].events[2].duration = length * 0.8;
        timeline.tracks[0].events[3].start = length;
        timeline.tracks[1].events[0].duration = length * 0.3;
        timeline.tracks[1].events[1].start = length * 0.75;
        auto created = TimelinePlayer::create(timeline);
        CHECK(created.has_value());
        auto player = created.take_value();
        for (const double speed : {1.0, -1.0, 2.0, -2.0})
        {
            for (const double delta : {0.016, 1.0 / 60, 0.01})
            {
                for (const int ticks : {30, 90, 120, 300})
                {
                    player.stop();
                    CHECK(player.play(true, speed).has_value());
                    CHECK(player.advance(delta * ticks).has_value());
                    const std::vector<TimelineChange> expected(player.changes().begin(), player.changes().end());
                    const auto active = player.active_count();
                    player.stop();
                    CHECK(player.play(true, speed).has_value());
                    std::vector<TimelineChange> actual;
                    for (int tick = 0; tick < ticks; ++tick)
                    {
                        CHECK(player.advance(delta).has_value());
                        actual.insert(actual.end(), player.changes().begin(), player.changes().end());
                    }
                    if (actual != expected || player.active_count() != active)
                    {
                        std::fprintf(stderr, "length=%g speed=%g delta=%g ticks=%d expected=%zu actual=%zu\n", length,
                                     speed, delta, ticks, expected.size(), actual.size());
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

/// @brief マーカーは作成時に解決し、失敗した操作で位置・発火履歴・倍率を破壊しない
int check_distance()
{
    SceneTimeline route;
    route.clock = TimelineClock::Distance;
    route.length = 10;
    route.tracks.resize(1);
    route.tracks[0].events = {{"a", "Sound", TimelineEventKind::Audio, 0.25, 0, "入口"}};
    CHECK(!TimelinePlayer::create(route).has_value());
    SplineMotion motion;
    motion.markers = {{"入口", 3}};
    auto created = TimelinePlayer::create(route, &motion);
    CHECK(created.has_value());
    motion.markers.clear();
    auto player = created.take_value();
    CHECK(player.play(true).has_value() && player.advance(23.25).has_value());
    CHECK(player.changes().size() == 3 && player.changes().front().position == 3.25);
    CHECK(!player.seek(-1).has_value() && !player.seek(10.1).has_value());
    CHECK(!player.advance(-1).has_value() && !player.advance(1e30).has_value());
    CHECK(!player.set_speed(std::numeric_limits<double>::quiet_NaN()).has_value());
    CHECK(!player.play(false, std::numeric_limits<double>::infinity()).has_value());
    CHECK(player.changes().size() == 3 && player.position() == 3.25 && player.speed() == 1 && player.loop());
    CHECK(player.set_speed(-1).has_value() && player.advance(30).has_value() && player.changes().empty());
    return 0;
}
} // namespace

/// @brief 固定 Tick と長いフレームで同じ境界を通ることを確認する
int main()
{
    CHECK(check_partition(1) == 0);
    CHECK(check_partition(-1) == 0);
    CHECK(check_control() == 0);
    CHECK(check_rounding() == 0);
    CHECK(check_ticks() == 0);
    CHECK(check_distance() == 0);
    return 0;
}
