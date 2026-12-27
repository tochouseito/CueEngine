#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <stop_token>

#include <Navigation/Navigation.h>

namespace
{
/// @brief 直進路を塞ぐ箱を避けた後、通路を横断する壁を配置して経路再評価を検査する
int verify_navigation()
{
    std::array<cue::NavigationGeometry, 2> room{};
    room[0].settings.halfExtents = {12.0f, 0.1f, 5.0f};
    room[0].world.values[3][1] = -0.1f;
    room[1].settings.role = cue::NavigationRole::Obstacle;
    room[1].settings.halfExtents = {1.0f, 1.0f, 1.0f};
    cue::NavigationSettings profile;
    profile.role = cue::NavigationRole::Agent;
    auto result = cue::Navigation::build(room, profile);
    if (!result.has_value())
    {
        std::fprintf(stderr, "NavMesh build failed\n");
        return 1;
    }
    auto mesh = result.take_value();
    const cue::math::float3 start{-8, 0, 0};
    const cue::math::float3 end{8, 0, 0};
    const auto route = mesh->route(start, end);
    if (mesh->edges().empty() || route.size() < 3 || !mesh->route(start, {30, 0, 0}).empty())
    {
        return 2;
    }

    std::array<cue::NavigationActor, 1> agents{
        cue::NavigationActor{start, end, 3.5f, cue::NavigationStatus::Pending}};
    auto &actor = agents.front();
    float offset = 0;
    for (int frame = 0; frame < 600 && actor.status != cue::NavigationStatus::Arrived; ++frame)
    {
        if (!mesh->update(agents, 1.0f / 60).has_value() || actor.status == cue::NavigationStatus::Unreachable)
        {
            return 3;
        }
        if (std::abs(actor.position.x) <= 1.0f && std::abs(actor.position.z) < 1.0f)
        {
            return 4;
        }
        offset = (std::max)(offset, std::abs(actor.position.z));
    }
    if (actor.status != cue::NavigationStatus::Arrived || actor.position.x < 7.8f || offset < 1)
    {
        return 5;
    }
    // 水平面だけを許可した場合にも平らな床を歩行でき、2 体が互いに独立して動く
    auto flat = profile;
    flat.maxSlope = 0;
    auto level = cue::Navigation::build(room, flat);
    std::array<cue::NavigationActor, 2> crowd{{
        {{-8, 0, 2}, {8, 0, 2}, 3.5f, cue::NavigationStatus::Pending},
        {{8, 0, -2}, {-8, 0, -2}, 3.5f, cue::NavigationStatus::Pending}}};
    if (!level.has_value())
    {
        return 9;
    }
    for (int step = 0; step < 420; ++step)
    {
        if (!(*level.try_value())->update(crowd, 1.0f / 60).has_value())
        {
            return 10;
        }
    }
    if (crowd[0].status != cue::NavigationStatus::Arrived || crowd[1].status != cue::NavigationStatus::Arrived)
    {
        return 11;
    }

    // 逆方向の要求を受理し、通路を完全に遮断したら部分経路で壁まで進めてしまわない
    actor.destination = start;
    actor.status = cue::NavigationStatus::Pending;
    if (!mesh->update(agents, 1.0f / 60).has_value() || actor.status != cue::NavigationStatus::Moving)
    {
        return 6;
    }
    room[1].settings.halfExtents.z = 6;
    auto blocked = cue::Navigation::build(room, profile);
    const auto before = actor.position;
    if (!blocked.has_value() || !(*blocked.try_value())->route(end, start).empty() ||
        !(*blocked.try_value())->update(agents, 1.0f / 60).has_value() ||
        actor.status != cue::NavigationStatus::Unreachable || actor.position != before)
    {
        return 7;
    }
    if (cue::Navigation::build({}, profile).has_value())
    {
        return 8;
    }
    std::printf("Navigation: %zu corners, detour %.2f m, arrived, blocked, unreachable\n", route.size(), offset);
    return 0;
}
/// @brief 保存済みタイル・差分更新・取消で、実行中の経路が勝手に変化しないことを確認する
int verify_tiles()
{
    cue::NavigationSettings profile;
    profile.role = cue::NavigationRole::Agent;
    std::array<cue::NavigationGeometry, 2> inputs{};
    inputs[0].settings.halfExtents = {33.0f, 0.1f, 3.0f};
    inputs[0].world.values[3][1] = -0.1f;
    inputs[1].settings.role = cue::NavigationRole::Obstacle;
    inputs[1].settings.source = cue::NavigationSource::Collider;
    inputs[1].settings.halfExtents = {0.5f, 1.0f, 4.0f};
    inputs[1].settings.isEnabled = false;
    const cue::math::float3 start{-20, 0, 0};
    const cue::math::float3 end{20, 0, 0};
    auto baked = cue::Navigation::bake(inputs, profile);
    auto full = cue::Navigation::build(inputs, profile);
    if (!baked.has_value() || !full.has_value() || (*full.try_value())->rebuilt_tiles() < 3)
    {
        return 20;
    }
    const auto &text = *baked.try_value();
    auto saved = cue::Navigation::from_bake(text, inputs, profile);
    if (!saved.has_value() || (*saved.try_value())->rebuilt_tiles() != 0 ||
        (*saved.try_value())->route(start, end).empty() ||
        (*full.try_value())->route(start, end) != (*saved.try_value())->route(start, end) ||
        cue::Navigation::from_bake(text.substr(0, text.size() - 1), inputs, profile).has_value())
    {
        return 21;
    }
    auto old = saved.take_value();
    auto same = cue::Navigation::rebuild(old->snapshot(), inputs);
    if (!same.has_value() || (*same.try_value())->rebuilt_tiles() != 0 || (*same.try_value())->route(start, end).empty())
    {
        return 22;
    }
    inputs[1].settings.isEnabled = true;
    std::stop_source cancel;
    cancel.request_stop();
    if (cue::Navigation::from_bake(text, inputs, profile).has_value() ||
        cue::Navigation::rebuild(old->snapshot(), inputs, cancel.get_token()).has_value())
    {
        return 23;
    }
    auto blocked = cue::Navigation::rebuild(old->snapshot(), inputs);
    if (!blocked.has_value() || (*blocked.try_value())->rebuilt_tiles() == 0 ||
        (*blocked.try_value())->rebuilt_tiles() >= (*full.try_value())->rebuilt_tiles() ||
        !(*blocked.try_value())->route(start, end).empty() || old->route(start, end).empty())
    {
        return 24;
    }
    inputs[1].settings.isEnabled = false;
    auto restored = cue::Navigation::rebuild((*blocked.try_value())->snapshot(), inputs);
    if (!restored.has_value() || (*restored.try_value())->route(start, end).empty())
    {
        return 25;
    }
    std::printf("Navigation tiles: %zu bytes, %zu/%zu rebuilt, previous route preserved\n", text.size(),
                (*blocked.try_value())->rebuilt_tiles(), (*full.try_value())->rebuilt_tiles());
    return 0;
}

/// @brief 高さ格子と静的モデルが同じ三角形経路で動作し、鏡映後も表向きを保つ
int verify_triangles()
{
    std::array<float, 9> heights{0, 0, 0, 0.2f, 0.2f, 0.2f, 0.4f, 0.4f, 0.4f};
    auto grid = cue::make_navigation_terrain(3, 3, 4.0f, heights);
    if (!grid.has_value() || (*grid.try_value())->indices.size() != 24 ||
        cue::make_navigation_terrain(3, 2, 4.0f, heights).has_value())
    {
        return 30;
    }
    cue::NavigationSettings profile;
    std::array<cue::NavigationGeometry, 1> inputs{};
    inputs[0].settings.source = cue::NavigationSource::Terrain;
    inputs[0].triangles = grid.take_value();
    auto mesh = cue::Navigation::build(inputs, profile);
    if (!mesh.has_value() || (*mesh.try_value())->route({1, 0, 1}, {7, 0.4f, 7}).empty())
    {
        return 31;
    }
    inputs[0].settings.source = cue::NavigationSource::StaticMesh;
    inputs[0].world.values[0][0] = -1;
    auto mirrored = cue::Navigation::build(inputs, profile);
    if (!mirrored.has_value() || (*mirrored.try_value())->route({-1, 0, 1}, {-7, 0.4f, 7}).empty())
    {
        return 32;
    }
    inputs[0].triangles.reset();
    return cue::Navigation::build(inputs, profile).has_value() ? 33 : 0;
}

/// @brief 離れた二つの足場が、指定した方向と開閉状態の通りにつながる
int verify_links()
{
    std::array<cue::NavigationGeometry, 3> inputs{};
    inputs[0].settings.halfExtents = {2, 0.1f, 2};
    inputs[0].world.values[3][1] = -0.1f;
    inputs[1] = inputs[0];
    inputs[0].world.values[3][0] = -3;
    inputs[1].world.values[3][0] = 3;
    inputs[2].world.values[3][0] = -2;
    auto &link = inputs[2].settings;
    link.role = cue::NavigationRole::Link;
    link.radius = 0.5f;
    link.destination = {2, 0, 0};
    const cue::math::float3 start{-3, 0, 0};
    const cue::math::float3 end{3, 0, 0};
    auto open = cue::Navigation::build(inputs, {});
    if (!open.has_value() || (*open.try_value())->route(start, end).size() < 4 ||
        (*open.try_value())->route(end, start).empty())
    {
        return 40;
    }
    link.bidirectional = false;
    link.linkKind = cue::NavigationLinkKind::Ladder;
    auto oneWay = cue::Navigation::rebuild((*open.try_value())->snapshot(), inputs);
    if (!oneWay.has_value() || (*oneWay.try_value())->route(start, end).empty() ||
        !(*oneWay.try_value())->route(end, start).empty())
    {
        return 41;
    }
    link.isEnabled = false;
    link.linkKind = cue::NavigationLinkKind::Door;
    auto closed = cue::Navigation::rebuild((*oneWay.try_value())->snapshot(), inputs);
    if (!closed.has_value() || !(*closed.try_value())->route(start, end).empty())
    {
        return 42;
    }
    return 0;
}
} // namespace

/// @brief GPU や Window を必要としない経路探索・追従の試験
int main()
{
    for (auto test : {verify_navigation, verify_tiles, verify_triangles, verify_links})
    {
        if (const auto result = test())
        {
            std::fprintf(stderr, "Navigation test failed: %d\n", result);
            return result;
        }
    }
    return 0;
}
