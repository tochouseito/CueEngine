#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

#include <Foundation/GameInput.h>
#include <Foundation/GamePointer.h>
#include <Math/Projection.h>
#include <ScriptPlay/PlayClient.h>

namespace cue::tests
{
/// @brief 画面比ごとに、レール、ブレンド、シェイク中の描画値を収集する
struct AimCoverage final
{
    /// @brief 一つのカメラ演出中に確認した入力と標的の状態
    struct Phase final
    {
        bool center = false;
        bool edge = false;
        bool visible = false;
        bool occluded = false;
        bool offscreen = false;
    };

    std::array<Phase, 3> phases{};
    bool railLeft = false;
    bool railRight = false;
    bool hitTarget = false;
    bool hitBackstop = false;
    float maxHitError = 0;
    float maxLockError = 0;

    /// @brief 入力と物理の投影位置を比較し、ロック枠は描画に渡る行列から独立に検算する
    [[nodiscard]] bool observe(const PlayViewSnapshot &a_view, float a_aspect)
    {
        const auto &scene = a_view.render;
        if (!scene.camera || scene.gameUi.size() != 1 || scene.objects.size() != 3)
        {
            return false;
        }
        const auto &camera = *scene.camera;
        const auto &text = scene.gameUi.front().text;
        const auto &shapes = scene.gameUiShapes;
        const auto marker = std::ranges::find(shapes, 10u, &GameUiShape::layer);
        const auto point = std::ranges::find(shapes, 21u, &GameUiShape::layer);
        const auto cross = std::ranges::find(shapes, 20u, &GameUiShape::layer);
        // 標的は緑の Cube。描画列の順番に依存せず World の平行移動を取り出す
        const auto target =
            std::ranges::find_if(scene.objects, [](const auto &a_object)
                                 { return a_object.baseColorOverride && (*a_object.baseColorOverride)[1] > 0.8f; });
        auto projection = math::perspective_rh_zo(camera.verticalFovRadians, a_aspect, camera.nearClip, camera.farClip);
        if (target == scene.objects.end() || !projection.has_value())
        {
            return false;
        }
        const auto &origin = target->world.values[3];
        const auto ndc =
            math::transform_point(math::float3{origin[0], origin[1], origin[2]}, camera.view * projection.take_value());
        if (!ndc.has_value())
        {
            return false;
        }
        const float x = (1 + ndc.try_value()->x) * 0.5f;
        const float y = (1 - ndc.try_value()->y) * 0.5f;
        const bool visible = text.ends_with("Visible");
        if ((marker != shapes.end()) != visible || (visible && (x < -1e-5f || x > 1.00001f)) ||
            (text.ends_with("Offscreen") && x > 0.001f && x < 0.999f) ||
            (text.ends_with("Occluded") && std::abs(x - 0.5f) > 0.2f))
        {
            return false;
        }
        if (visible)
        {
            const auto &r = marker->geometry;
            maxLockError =
                (std::max)({maxLockError, std::abs(r[0] + r[2] * 0.5f - x), std::abs(r[1] + r[3] * 0.5f - y)});
            if (marker->kind != GameUiShapeKind::Outline || maxLockError > 1e-5f)
            {
                return false;
            }
        }
        if (text.find("Outside") != std::string::npos)
        {
            return point == shapes.end() && cross == shapes.end();
        }
        if (cross == shapes.end() || point == shapes.end() || point->kind != GameUiShapeKind::Rect ||
            std::ranges::count(shapes, 20u, &GameUiShape::layer) != 2)
        {
            return false;
        }

        // IPC は中間フレームを省略できるため、白い十字の中心をこの Tick で実際に使われた入力とする
        const auto &line = cross->geometry;
        const float pointer = (line[0] + line[2]) * 0.5f;
        const bool center = std::abs(pointer - 0.5f) < 1e-5f;
        for (const auto &shape : shapes)
        {
            const auto &g = shape.geometry;
            if (shape.layer == 20 &&
                (shape.kind != GameUiShapeKind::Line || std::abs((g[0] + g[2]) * 0.5f - pointer) > 1e-5f ||
                 std::abs((g[1] + g[3]) * 0.5f - 0.5f) > 1e-5f))
            {
                return false;
            }
        }
        const auto &r = point->geometry;
        maxHitError =
            (std::max)({maxHitError, std::abs(r[0] + r[2] * 0.5f - pointer), std::abs(r[1] + r[3] * 0.5f - 0.5f)});
        const bool targetHit = text.find("Target") != std::string::npos;
        const bool backstopHit = text.find("Backstop") != std::string::npos;
        if (maxHitError > 1e-5f || (!center && std::abs(pointer - 0.9f) > 1e-5f) ||
            center != (text.find("Cover") != std::string::npos) || (!center && !targetHit && !backstopHit) ||
            (targetHit && std::abs(x - pointer) > 0.18f))
        {
            return false;
        }
        hitTarget |= targetHit;
        hitBackstop |= backstopHit;
        if (text.starts_with("Rail"))
        {
            railLeft |= camera.view.values[3][0] > 0.1f;
            railRight |= camera.view.values[3][0] < -0.1f;
        }

        // 切替直後の端点だけで合格させず、実際に補間・回転が掛かった Tick を要求する
        const bool blend = camera.verticalFovRadians > 0.905f && camera.verticalFovRadians < 1.045f;
        const bool shake = std::abs(camera.view.values[0][1]) > 1e-5f;
        if (text.starts_with("Rail") || (text.starts_with("Blend") && blend) || (text.starts_with("Shake") && shake))
        {
            auto &phase = phases[text.starts_with("Rail") ? 0 : text.starts_with("Blend") ? 1 : 2];
            phase.center |= center;
            phase.edge |= !center;
            phase.visible |= visible;
            phase.occluded |= text.ends_with("Occluded");
            phase.offscreen |= text.ends_with("Offscreen");
        }
        return true;
    }

    /// @brief 各段階で両方のポインター位置と三種類のロック状態を受け取るまで待つ
    [[nodiscard]] bool complete() const
    {
        return railLeft && railRight && hitTarget && hitBackstop &&
               std::ranges::all_of(phases,
                                   [](const Phase &a_phase)
                                   {
                                       return a_phase.center && a_phase.edge && a_phase.visible && a_phase.occluded &&
                                              a_phase.offscreen;
                                   });
    }
};

/// @brief 同じ Play 中に縦横比を変え、余白で照準と命中点だけが消えることも調べる
[[nodiscard]] inline int check_camera_aim(PlayClient &a_client, const auto &a_wait)
{
    if (!a_wait([&] { return a_client.state() == PlayState::Running; }))
    {
        return __LINE__;
    }
    for (const auto &ratio : {std::array{16u, 9u}, std::array{4u, 3u}})
    {
        const DisplaySettings display{1280, 720, 60, DisplayMode::Windowed, 0, 0, ratio[0], ratio[1]};
        const float aspect = static_cast<float>(ratio[0]) / static_cast<float>(ratio[1]);
        const std::array<float, 4> area{(1280 - 720 * aspect) / 2, 0, 720 * aspect, 720};
        GameInputState input;
        input.set_captured(true);
        const auto send = [&](float a_x)
        {
            if (const auto p = game_pointer(a_x, 360, area))
            {
                input.set_pointer((*p)[0], (*p)[1]);
            }
            else
            {
                input.clear_pointer();
            }
            return a_client.submit_input(input.take_frame()).has_value();
        };
        if (!a_client.submit_display(display).has_value() || !send(640))
        {
            return __LINE__;
        }
        AimCoverage coverage;
        std::uint64_t tick = 0;
        bool ok = true;
        bool edge = false;
        const bool finished = a_wait(
            [&]
            {
                const auto *view = a_client.view_snapshot();
                if (!view || view->display.aspectWidth != ratio[0] || view->tick <= tick || view->render.gameUi.empty())
                {
                    return false;
                }
                tick = view->tick;
                ok = coverage.observe(*view, aspect);
                if (!ok || coverage.complete())
                {
                    return true;
                }
                // 標的が右端を通過する間も中心入力だけに偏らないように交互に送る
                const bool next = (tick / 13) % 2 != 0;
                if (next != edge)
                {
                    edge = next;
                    ok = send(edge ? area[0] + area[2] * 0.9f : 640);
                }
                return !ok;
            });
        std::printf("Aim %u:%u tick=%llu hit=%.8f lock=%.8f target=%d backstop=%d\n", ratio[0], ratio[1],
                    static_cast<unsigned long long>(tick), coverage.maxHitError, coverage.maxLockError,
                    coverage.hitTarget, coverage.hitBackstop);
        if (!finished || !ok || !coverage.complete() || !send(area[0] - 1) ||
            !a_wait(
                [&]
                {
                    const auto *view = a_client.view_snapshot();
                    return view && view->tick > tick && !view->render.gameUi.empty() &&
                           (view->render.gameUi.front().text.find("Outside") != std::string::npos) &&
                           coverage.observe(*view, aspect);
                }))
        {
            if (const auto *view = a_client.view_snapshot(); view && !view->render.gameUi.empty())
            {
                std::fprintf(stderr, "Aim failed at %s, shapes=%zu\n", view->render.gameUi.front().text.c_str(),
                             view->render.gameUiShapes.size());
            }
            return __LINE__;
        }
    }
    return 0;
}
} // namespace cue::tests
