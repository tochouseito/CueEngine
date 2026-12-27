#include <Script/ModuleEntry.h>
#include <Script/Require.h>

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
        if (camera.has_value())
        {
            auto selected = camera.try_value()->set_main_camera();
            if (!selected.has_value())
            {
                throw *selected.try_error();
            }
        }
        const cue::math::floatTransform initial = transform;
        m_spawn = initial.position;
    }

    /// @brief WASD で移動し、Space の押下で初期位置へ戻す。回転は既存の設定に従う
    void update() override
    {
        const auto keys = cue::script::require(input());
        if (keys.was_pressed(cue::GameKey::Space))
        {
            auto pose = transform.get();
            pose.position = m_spawn;
            transform.set(pose);
        }
        else
        {
            const auto x = static_cast<float>(keys.is_down(cue::GameKey::D)) - keys.is_down(cue::GameKey::A);
            const auto y = static_cast<float>(keys.is_down(cue::GameKey::W)) - keys.is_down(cue::GameKey::S);
            if (x != 0 || y != 0)
            {
                const auto directionScale = (x != 0 && y != 0) ? 0.70710678f : 1.0f;
                const auto step = 1.5f * directionScale * delta_time_seconds();
                transform.translate(x * step, y * step);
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

// 既存 Scene が参照する型 ID と項目 ID を使う
CUE_BEGIN_SCRIPT_PROPERTIES(RotateCubeBehaviour, "sample.RotateCube", "Rotate Cube", 2)
    CUE_PROPERTY("speed", m_speedDegreesPerSecond, 90.0f, "Rotation speed (degrees/sec)", {-36000.0, 36000.0});
    CUE_PROPERTY("isRotating", m_isRotating, true, "Rotate");
    CUE_PROPERTY("reverse", m_isReversed, false, "Reverse");
CUE_END_SCRIPT_PROPERTIES()

} // namespace

// 共通 Module 入口から呼ぶ、この Script の型登録を定義する
CUE_DEFINE_SCRIPT(RotateCubeBehaviour, RotateCubeBehaviour::registration())
