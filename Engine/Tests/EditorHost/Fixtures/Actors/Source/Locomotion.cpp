#include <string>
#include <cstdlib>
#include <fstream>

#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace
{
class LocomotionTest final : public cue::Behaviour
{
  public:
    /// @brief 固定 Camera で同じ位置から骨格の動きを比較する
    void start() override
    {
        auto camera = cue::script::require(find_by_name("Camera"));
        cue::script::require(camera.set_main_camera());
    }

    void on_animation_event(std::uint32_t a_clip, std::uint32_t a_event) override
    {
        const auto* path = std::getenv("CUE_ANIMATION_OBSERVATION");
        if (path)
        {
            std::ofstream(path, std::ios::app) << "event " << a_clip << " " << a_event << " " << update_tick() << "\n";
        }
    }

    /// @brief World 更新番号で入力速度だけを変え、描画状態の選択は Engine に任せる
    void update() override
    {
        const auto tick = update_tick();
        float speed = 0.0f;
        const char *band = "Idle";
        if (40 <= tick && tick < 110)
        {
            speed = 1.5f;
            band = "Walk";
        }
        else if (110 <= tick && tick < 180)
        {
            speed = 4.0f;
            band = "Run";
        }
        set_animation_speed(speed);
        if (tick == 25 || tick == 75)
        {
            auto other = cue::script::require(find_by_name("Independent"));
            cue::script::require(other.set_animation_playing(tick == 75));
        }
        if (tick == 85)
        {
            play_animation(3, {0,1,0,false});
        }
        if (tick == 271)
        {
            if (const auto* path = std::getenv("CUE_ANIMATION_OBSERVATION"))
            {
                std::ofstream(path, std::ios::app) << "finished " << tick << "\n";
            }
        }
        const auto label = std::string("Requested: ") + band + "    Speed: " +
                           (speed == 1.5f ? "1.5" : speed == 4.0f ? "4.0" : "0.0") +
                           " m/s    Tick: " + std::to_string(tick);
        ui_label({0.04f, 0.06f, 0.70f, 0.075f}, label);
    }
};
} // namespace

CUE_DEFINE_SCRIPT(LocomotionTest, ::cue::make_script_registration<LocomotionTest>(
    {"test.Locomotion", "Locomotion Validation", 1, {}}))
