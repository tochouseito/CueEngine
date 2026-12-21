#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <SceneRender/SceneRenderer.h>

namespace cue::dx12
{
/// @brief 物理解像度を固定したまま、左上から使用する有効画素と投影を View ごとに共有する
struct SceneViewSample final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    math::float4x4 viewProjection{};
    math::float4x4 projection{};
    math::float4x4 stableViewProjection{};
    math::float2 jitter{};
    math::float2 jitterDeltaUv{};
    SceneDisplay display = SceneDisplay::Lit;
    bool hasMotion = false;
    bool canReproject = false;
};

/// @brief Graph 再作成で消える前回の提出情報。可視順や GPU 枠の番号を物体の識別には使わない
struct SceneHistory final
{
    struct Object final
    {
        math::float4x4 world;
        std::string mesh;
        std::optional<std::uint32_t> part;
    };
    std::array<SceneViewSample, 2> views{};
    std::vector<Object> objects;
    std::unordered_map<std::string, std::size_t> indices;
    ScenePostProcess settings;
    SceneLightingMode lighting{};
    SceneMeshMode mesh{};
    SceneGeometryMode geometry{};
    std::uint64_t number = 0;

    /// @brief 非連続 Frame、投影の急変、表示や解像度の変更時は現在のサンプルから再開する
    void begin_view(std::size_t a_index, const SceneHistory &a_previous, const SceneRenderViews &a_views,
                    const RenderCameraData &a_camera, const math::float4x4 &a_projection, bool a_post)
    {
        auto &current = views[a_index];
        current.projection = a_projection;
        current.viewProjection = a_camera.view * a_projection;
        // 視点が原点から遠いとき、サンプルの微小なずれが平行移動項で増幅されるのを避ける
        auto stable = a_projection;
        stable.values[2][0] += current.jitter.x;
        stable.values[2][1] += current.jitter.y;
        current.stableViewProjection = a_camera.view * stable;
        current.hasMotion = a_post && (current.display == SceneDisplay::Motion ||
                             (current.display == SceneDisplay::Lit && settings.needs_motion()));
        const auto &last = a_previous.views[a_index];
        if (!current.hasMotion || !last.hasMotion || a_views.resetHistory || number != a_previous.number + 1 ||
            current.width != last.width || current.height != last.height || current.display != last.display ||
            settings != a_previous.settings || lighting != a_previous.lighting || mesh != a_previous.mesh ||
            geometry != a_previous.geometry)
        {
            return;
        }
        for (std::size_t i = 0; i < 4; ++i)
        {
            for (std::size_t j = 0; j < 4; ++j)
            {
                const float delta = current.stableViewProjection.values[i][j] - last.stableViewProjection.values[i][j];
                if (std::abs(delta) >= 1.0f)
                {
                    return;
                }
            }
        }
        current.jitterDeltaUv = {(current.jitter.x - last.jitter.x) * 0.5f,
                                 (last.jitter.y - current.jitter.y) * 0.5f};
        current.canReproject = true;
    }

    /// @brief 同一 ID が複数ある場合はどちらの履歴も使わず、別の個体への誤対応を避ける
    void capture(const SceneRenderSnapshot &a_scene)
    {
        objects.reserve(a_scene.objects.size());
        indices.reserve(a_scene.objectIds.size());
        for (std::size_t i = 0; i < a_scene.objects.size(); ++i)
        {
            const auto &object = a_scene.objects[i];
            objects.push_back({object.world, object.meshId, object.modelMeshIndex});
            if (i < a_scene.objectIds.size() && !a_scene.objectIds[i].empty())
            {
                auto [entry, inserted] = indices.try_emplace(a_scene.objectIds[i], i);
                if (!inserted)
                {
                    entry->second = a_scene.objects.size();
                }
            }
        }
    }

    /// @brief ID なしの手動 Snapshot では静止した同じ形状にだけカメラの動きを許可する
    [[nodiscard]] const Object *previous_object(const SceneHistory &a_previous, const SceneRenderSnapshot &a_scene,
                                                std::size_t a_index) const
    {
        const auto &object = objects[a_index];
        auto index = a_index;
        if (!a_scene.objectIds.empty())
        {
            if (a_index >= a_scene.objectIds.size())
            {
                return nullptr;
            }
            const auto &id = a_scene.objectIds[a_index];
            const auto now = indices.find(id);
            const auto last = a_previous.indices.find(id);
            if (now == indices.end() || now->second != a_index || last == a_previous.indices.end())
            {
                return nullptr;
            }
            index = last->second;
        }
        else if (!a_previous.indices.empty() || index >= a_previous.objects.size() ||
                 a_previous.objects[index].world != object.world)
        {
            return nullptr;
        }
        if (index >= a_previous.objects.size())
        {
            return nullptr;
        }
        const auto &last = a_previous.objects[index];
        return last.mesh == object.mesh && last.part == object.part ? &last : nullptr;
    }
};
} // namespace cue::dx12
