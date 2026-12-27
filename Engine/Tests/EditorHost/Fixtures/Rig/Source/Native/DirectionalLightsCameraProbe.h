#pragma once

#include <cstdlib>
#include <fstream>

#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace validation
{
class DirectionalLightsCameraProbe : public cue::Behaviour
{
  public:
    void update() override = 0;

    /// @brief 2 体の動きと壁の位置を比較するため、検証用 Camera を固定する
    void start() override
    {
        game_object_ref().set_main_camera();
    }

    /// @brief 同時に攻撃と歩行を切り替え、接地中の移動を記録する
    void observe()
    {
        const auto tick = update_tick();
        const auto walker = cue::script::require(find_by_name("Walker"));
        const auto shorter = cue::script::require(find_by_name("Shorter"));
        if (tick == 85 || tick == 155)
        {
            const bool attack = tick == 85;
            cue::script::require(walker.play_animation(attack ? 1 : 0, {0,1,0.1f,!attack}));
            cue::script::require(shorter.play_animation(attack ? 3 : 2, {0,1,0.1f,!attack}));
        }
        if (tick % 10 == 0)
        {
            if (const auto* path = std::getenv("CUE_RIG_OBSERVATION"))
            {
                const auto first = cue::script::require(walker.transform());
                const auto second = cue::script::require(shorter.transform());
                std::ofstream(path, std::ios::app) << tick << " " << first.position.x << " " << second.position.x << "\n";
            }
        }
    }
};
} // namespace validation
