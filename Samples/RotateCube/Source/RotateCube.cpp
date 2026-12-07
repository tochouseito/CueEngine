#include <cmath>

#include <Script/ModuleEntry.h>

namespace
{
/// @brief ECS の Transform を取得して回転する、Game Module 側の Behaviour
class RotateCubeBehaviour final : public cue::Behaviour
{
  public:
    /// @brief 保存済み Scene と同じ ID を使い、設定とメンバーを結び付ける
    [[nodiscard]] static cue::ScriptRegistration registration();

    /// @brief Space で戻る位置を、Scene から読み込んだ値で覚える
    void start() override
    {
        // Scene の読込は Main Camera を選ばないため、このゲームが使用する Camera を明示する
        auto camera = find_by_name("Camera");
        if (!camera.has_value())
        {
            throw *camera.try_error();
        }
        auto selected = camera.try_value()->set_main_camera();
        if (!selected.has_value())
        {
            throw *selected.try_error();
        }
        auto initial = transform.get();
        if (!initial.has_value())
        {
            throw *initial.try_error();
        }
        m_spawn = initial.try_value()->position;
    }

    /// @brief WASD で移動し、Space の押下で初期位置へ戻す。回転は既存の設定に従う
    void update() override
    {
        auto state = input();
        if (!state.has_value())
        {
            throw *state.try_error();
        }
        const auto &keys = *state.try_value();
        if (keys.was_pressed(cue::GameKey::Space))
        {
            auto pose = transform.get();
            if (!pose.has_value())
            {
                throw *pose.try_error();
            }
            pose.try_value()->position = m_spawn;
            auto reset = transform.set(*pose.try_value());
            if (!reset.has_value())
            {
                throw *reset.try_error();
            }
        }
        else
        {
            const auto x = static_cast<float>(keys.is_down(cue::GameKey::D)) - keys.is_down(cue::GameKey::A);
            const auto y = static_cast<float>(keys.is_down(cue::GameKey::W)) - keys.is_down(cue::GameKey::S);
            if (x != 0 || y != 0)
            {
                const auto directionScale = (x != 0 && y != 0) ? 0.70710678f : 1.0f;
                const auto step = 1.5f * directionScale * delta_time_seconds();
                auto moved = transform.translate(x * step, y * step);
                if (!moved.has_value())
                {
                    throw *moved.try_error();
                }
            }
        }
        if (m_isRotating)
        {
            const auto speed = m_isReversed ? -m_speedDegreesPerSecond : m_speedDegreesPerSecond;
            transform.rotate.y += speed * delta_time_seconds();
        }
    }

  private:
    cue::math::float3 m_spawn;
    float m_speedDegreesPerSecond = 0;
    bool m_isRotating = false;
    bool m_isReversed = false;
};

cue::ScriptRegistration RotateCubeBehaviour::registration()
{
    return cue::make_script_registration<RotateCubeBehaviour>(
        "sample.RotateCube", "Rotate Cube", 2,
        {cue::bind_script_property("speed", "Rotation speed (degrees/sec)", &RotateCubeBehaviour::m_speedDegreesPerSecond,
                                   90.0f, [](double a_speed) { return std::abs(a_speed) <= 36000.0; }),
         cue::bind_script_property("isRotating", "Rotate", &RotateCubeBehaviour::m_isRotating, true),
         cue::bind_script_property("reverse", "Reverse", &RotateCubeBehaviour::m_isReversed, false)});
}

} // namespace

// 共通 Module 入口から呼ぶ、この Script の型登録を定義する
CUE_DEFINE_SCRIPT(RotateCubeBehaviour, RotateCubeBehaviour::registration())
