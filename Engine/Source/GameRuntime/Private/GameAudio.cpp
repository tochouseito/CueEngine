#include <GameRuntime/GameSession.h>

#include <Math/Quaternion.h>
#include <Runtime/Components/AudioSourceComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace cue
{
namespace
{
/// @brief 親の非一様拡大を除いた姿勢で、Camera と同じローカル -Z を正面とする
[[nodiscard]] AudioPose audio_pose(const math::floatTransform &a_pose)
{
    AudioPose result;
    result.position = {a_pose.position.x, a_pose.position.y, a_pose.position.z};
    const auto front = math::rotate(a_pose.rotation, math::float3{0, 0, -1});
    const auto up = math::rotate(a_pose.rotation, math::float3{0, 1, 0});
    if (front.has_value() && up.has_value())
    {
        const auto &f = *front.try_value();
        const auto &u = *up.try_value();
        result.front = {f.x, f.y, f.z};
        result.up = {u.x, u.y, u.z};
    }
    return result;
}
} // namespace

void GameSession::sync_audio()
{
    if (!m_audio || !m_audio->has_output())
    {
        return;
    }
    auto &frame = m_audioScene;
    std::size_t count = 0;
    frame.listener = {};
    bool hasListener = false;
    bool hasSpatial = false;
    // 追加 Scene と動的 Prefab も World から一括収集する。スロットと文字列の領域は次回も使う
    const auto collected = m_world->for_each<const AudioSourceComponent, const TransformComponent>(
        [&](EntityHandle a_entity, const AudioSourceComponent &a_source, const TransformComponent &a_transform)
        {
            if (a_source.settings.isListener && !hasListener)
            {
                frame.listener = audio_pose(a_transform.world_pose());
                hasListener = true;
            }
            if (!a_source.isPlaying || a_source.clipId.empty())
            {
                return Result<void>::success();
            }
            if (count == frame.emitters.size())
            {
                frame.emitters.emplace_back();
            }
            auto &emitter = frame.emitters[count++];
            emitter.id = {a_entity.world, a_entity.index, a_entity.generation, a_source.playGeneration};
            emitter.clipId = a_source.clipId;
            emitter.settings = a_source.settings;
            emitter.isLooping = a_source.isLooping;
            emitter.gain = a_source.gain;
            emitter.pose = a_source.settings.isSpatial ? audio_pose(a_transform.world_pose()) : AudioPose{};
            hasSpatial |= a_source.settings.isSpatial;
            return Result<void>::success();
        });
    if (!collected.has_value())
    {
        m_scripts->warn(collected.try_error()->operation);
        return;
    }
    frame.emitters.resize(count);
    // 明示 Listener がない場合に限り、ゲーム側が選んだ主 Camera に追従する
    if (!hasListener && hasSpatial)
    {
        // 画面用の短い振動で左右の定位が揺れないよう、追従とブレンドまでを反映する
        auto camera = m_world->main_camera_base();
        if (!camera.has_value())
        {
            m_scripts->warn(camera.try_error()->operation);
        }
        else if (const auto view = camera.take_value())
        {
            frame.listener = audio_pose(view->pose);
        }
    }
    const auto submitted = m_audio->submit_scene(frame);
    if (!submitted.has_value() && !m_warnedAudio)
    {
        m_scripts->warn(submitted.try_error()->operation);
    }
    m_warnedAudio = !submitted.has_value();
}
} // namespace cue
