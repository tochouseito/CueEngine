#include <cstdint>
#include <limits>
#include <stdexcept>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <Foundation/GameInput.h>
#include <Math/Quaternion.h>
#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace
{
/// @brief 親 Editor の生存と停止期限を検証するため、子 Process だけを失敗させる
class FailureBehaviour final : public cue::Behaviour
{
  public:
    /// @brief Test のみが指定する障害の種類を受け取る
    [[nodiscard]] cue::Result<void> set_property(std::string_view a_id,
                                                 const cue::ScriptPropertyValue &a_value) override
    {
        if (a_id != "mode" || a_value.kind != cue::ScriptPropertyKind::Number)
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Failure.property"});
        m_mode = a_value.number;
        return cue::Result<void>::success();
    }
    /// @brief Native Crash 相当の終了と無応答を子 Process に限定して再現する
    void start() override
    {
        if (m_hasStarted || update_tick() != 0 || delta_time().count() != 0)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Failure.start.context"};
        }
        m_hasStarted = true;
        if (m_mode == 51)
        {
            auto object = cue::script::require(self());
            m_room = cue::script::require(object.load_scene(k_roomId));
            (void)cue::script::require(object.load_scene(k_roomId));
        }
        if (m_mode == 13)
        {
            report(0, "開始 100%");
        }
        auto camera = find_by_name("Camera");
        if (camera.has_value())
        {
            auto selected = camera.try_value()->set_main_camera();
            if (!selected.has_value())
            {
                throw *selected.try_error();
            }
        }
        if (m_mode == 1)
            TerminateProcess(GetCurrentProcess(), 0xc0000005);
        if (m_mode == 2)
            Sleep(INFINITE);
        if (m_mode == 9)
        {
            throw cue::Error{cue::ErrorCategory::PlatformFailure, "Failure.start"};
        }
        if (m_mode == 31)
        {
            m_texture = cue::script::require(
                request_asset("7a3a1152-2731-4c41-a283-1357d83f31ed", cue::ScriptAssetKind::Texture));
        }
    }
    /// @brief void の入口の例外も子の異常停止として伝播する
    void update() override
    {
        if (!m_hasStarted || update_tick() <= m_lastTick)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Failure.update.context"};
        }
        m_lastTick = update_tick();
        ++m_ticks;
        if (m_mode == 52 && !m_replaced)
        {
            transform.position.y = 7.0f;
            replace_effect("00555000-5555-4055-a555-000005555001");
            m_replaced = true;
        }
        if (m_mode == 53)
        {
            auto object = cue::script::require(self());
            cue::script::require(object.unload_scene(cue::script::require(object.loaded_scene(m_room))));
            m_room = cue::script::require(object.load_scene(k_roomId));
            m_mode = 51;
        }
        if (m_mode == 54)
        {
            auto object = cue::script::require(self());
            cue::script::require(object.unload_scene(cue::script::require(object.scene_instance())));
            m_mode = 0;
        }
        if (m_mode == 13 && m_ticks == 1)
        {
            report(2, "通知のみ");
        }
        if (m_mode == 14)
        {
            // 停止要求と同時にも大量の通知を発生させ、送信待ちを検証する
            for (unsigned i = 0; i < 256; ++i)
            {
                report(1, "burst");
            }
        }
        if (m_mode == 3)
            throw cue::Error{cue::ErrorCategory::Fatal, "Failure.update"};
        if (m_mode == 8)
            throw std::runtime_error("Failure.fixture_exception");
        if (m_mode == 10)
        {
            // 演算子は例外を投げず、Callback 境界で暗黙の書き込み失敗を Status に変換する
            transform.position.x += std::numeric_limits<float>::infinity();
        }
        if (m_mode == 11)
        {
            // 機器状態を Scale、入力を Position に分け、Play の各設定が同時に反映されるか調べる
            const auto tearing = hardware_status(cue::HardwareFeature::Tearing);
            if (tearing.isRequested && tearing.reason == cue::HardwareReason::Unsupported && !tearing.isEnabled)
            {
                transform.scale.x = 2.0f;
            }
            else if (tearing.isEnabled && tearing.reason == cue::HardwareReason::None)
            {
                transform.scale.x = 3.0f;
            }
            // 親に返る Transform を使い、子の Script が実際の Tick で受け取った入力だけを記録する
            auto received = input();
            if (!received.has_value())
            {
                throw *received.try_error();
            }
            const auto &frame = *received.try_value();
            const int taps = static_cast<int>(frame.was_pressed(cue::GameKey::A)) +
                             10 * static_cast<int>(frame.was_released(cue::GameKey::A));
            const int mouse = static_cast<int>(frame.was_pressed(cue::GameMouseButton::Left)) +
                              10 * static_cast<int>(frame.was_released(cue::GameMouseButton::Left)) +
                              frame.mouseDeltaX + frame.mouseDeltaY +
                              (frame.wheelX + frame.wheelY) / cue::k_inputWheelNotch;
            transform.position.x += static_cast<float>(taps);
            transform.position.y += static_cast<float>(mouse);
            if (frame.is_down(cue::GameKey::D))
            {
                transform.position.z += 1.0f;
            }
            if (m_hadInputCapture && !frame.isCaptured)
            {
                transform.position.z = -1.0f;
            }
            m_hadInputCapture = frame.isCaptured;
        }
        if (m_mode == 12)
        {
            // 先頭と末尾の Pad の軸を同時に返す。Snapshot が Tick を飛ばしても押下・解放を数えられるようにする
            const auto frame = cue::script::require(input());
            const auto &first = frame.gamepads.front();
            const auto flags = first.buttons.front();
            auto pose = transform.get();
            pose.position = {frame.isCaptured ? static_cast<float>(first.isConnected) : -1.0f,
                             first.axes.front(), frame.gamepads.back().axes.back()};
            pose.scale.x = (flags & cue::k_inputDown) ? 2.0f : 1.0f;
            pose.scale.y += (flags & cue::k_inputPressed) ? 1.0f : 0.0f;
            pose.scale.z += (flags & cue::k_inputReleased) ? 1.0f : 0.0f;
            transform.set(pose);
        }
        // 画像の所有権は設定直後に要求から Object へ移る。親からの変更を待って解除する
        if (m_mode == 31 && m_texture.value != 0 &&
            cue::script::require(asset_status(m_texture)) != cue::ScriptAssetStatus::Loading)
        {
            cue::script::require(set_base_color_texture(m_texture));
            cue::script::require(release_asset(m_texture));
            m_texture = {};
        }
        if (m_mode == 32)
        {
            cue::script::require(clear_base_color_texture());
            m_mode = 0;
        }
        // Ready と最初の View の後に障害を起こし、実行中の分離・回復を確認する
        if (m_ticks > 20 && m_mode == 4)
            RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0, nullptr);
        if (m_ticks > 20 && m_mode == 5)
            Sleep(INFINITE);
        if (m_mode == 6 || (m_ticks > 20 && m_mode == 7))
        {
            auto pose = transform.get();
            if (m_mode == 6)
            {
                auto delta = cue::math::rotation_axis_angle(cue::math::float3{0, 1, 0}, delta_time_seconds());
                if (!delta.has_value())
                    throw *delta.try_error();
                auto rotation = cue::math::normalize(*delta.try_value() * pose.rotation);
                if (!rotation.has_value())
                    throw *rotation.try_error();
                pose.rotation = rotation.take_value();
            }
            else
            {
                const auto huge = (std::numeric_limits<float>::max)() * 0.9f;
                pose.scale = {huge, huge, huge};
            }
            transform.set(pose);
        }
    }

    /// @brief 子 Process の通知を公開姿勢へ記録し、同じ実体へだけ届くことを親で確認する
    void on_effect_event(cue::EffectEvent a_reason) override
    {
        if (a_reason == cue::EffectEvent::Replaced)
        {
            transform.position.z += 1.0f;
        }
        if (a_reason == cue::EffectEvent::Completed)
        {
            transform.position.z += 2.0f;
        }
    }

  private:
    static constexpr auto k_roomId = "00222000-2222-4022-a222-000002222000";
    CueScriptSceneRequest m_room{};
    bool m_replaced = false;
    double m_mode = 0;
    std::uint64_t m_ticks = 0;
    std::uint64_t m_lastTick = 0;
    bool m_hasStarted = false;
    bool m_hadInputCapture = false;
    CueScriptAssetRequest m_texture{};
};

} // namespace

// ゲーム Module 全体の登録と接続入口を一つだけ定義する
CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<FailureBehaviour>(
    {"test.Failure", "Failure Fixture", 1, {{"mode", "Mode", cue::ScriptPropertyKind::Number, 0, false}}}))
