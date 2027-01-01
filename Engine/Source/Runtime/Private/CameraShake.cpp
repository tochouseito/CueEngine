#include <Runtime/World.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <optional>

#include <Math/Quaternion.h>

namespace cue
{
Result<std::int32_t> World::play_camera_shake(const CameraShakeSettings &a_settings)
{
    using playResult = Result<std::int32_t>;
    // 周期数も事前に検証し、再生中の三角関数に無限大が渡らないようにする
    if (!math::is_finite(a_settings.translation) || !math::is_finite(a_settings.rotationDegrees) ||
        !(a_settings.frequencyHz > 0) || !(a_settings.durationSeconds > 0) ||
        !std::isfinite(a_settings.frequencyHz * a_settings.durationSeconds) || !std::isfinite(a_settings.decay) ||
        a_settings.decay < 0)
    {
        return playResult::failure({ErrorCategory::InvalidArgument, "World.camera_shake.settings"});
    }
    auto camera = main_camera();
    if (!camera.has_value())
    {
        return playResult::failure(*camera.try_error());
    }
    if (!camera.take_value())
    {
        // Scene 切り替え中の被弾通知などは次のカメラへ持ち越さない
        return playResult::success(0);
    }
    if (m_lastCameraShakeId == (std::numeric_limits<std::int32_t>::max)())
    {
        return playResult::failure({ErrorCategory::InvalidState, "World.camera_shake.id_exhausted"});
    }
    try
    {
        // カメラ変更前に発行した ID が別の再生を停止しないよう、World 内で再利用しない
        const auto id = m_lastCameraShakeId + 1;
        m_mainCamera.shakes.push_back({a_settings, id});
        m_lastCameraShakeId = id;
        return playResult::success(id);
    }
    catch (...)
    {
        return fail_exception<std::int32_t>("World.camera_shake.allocate");
    }
}

Result<void> World::stop_camera_shake(std::optional<std::int32_t> a_id)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    const auto matches = [&](const CameraShake &a_shake) { return !a_id || a_shake.id == *a_id; };
    std::erase_if(m_mainCamera.shakes, matches);
    for (auto &entry : m_cameraOverrides)
    {
        std::erase_if(entry.previous.shakes, matches);
    }
    return Result<void>::success();
}

Result<std::optional<CameraView>> World::main_camera_view()
{
    using viewResult = Result<std::optional<CameraView>>;
    auto base = main_camera_base();
    if (!base.has_value() || !*base.try_value() || m_mainCamera.shakes.empty())
    {
        return base;
    }

    // 同じ Tick の描画・照準・マーカーでは同じ位相を使う。読み取りでは再生状態を進めない
    math::float3 offset{};
    math::float3 angles{};
    for (const auto &shake : m_mainCamera.shakes)
    {
        const auto &settings = shake.settings;
        const double elapsed = shake.elapsed_seconds();
        const double cycle = std::fmod(elapsed * settings.frequencyHz, 1.0);
        const double phase = 2.0 * std::numbers::pi * cycle;
        const double envelope = std::pow(1.0 - elapsed / settings.durationSeconds, settings.decay);
        // 直交する軸に位相差を持たせ、複数の揺れをカメラのローカル空間で加算する
        const float x = static_cast<float>(std::cos(phase) * envelope);
        const float y = static_cast<float>(std::sin(phase) * envelope);
        const float z = static_cast<float>(std::cos(phase + std::numbers::pi / 4.0) * envelope);
        const auto sample = [&](math::float3 a_amplitude)
        { return math::float3{a_amplitude.x * x, a_amplitude.y * y, a_amplitude.z * z}; };
        offset = offset + sample(settings.translation);
        angles = angles + sample(settings.rotationDegrees);
    }

    // 合成後に一度だけ回転する。Transform や経路の次回の始点は変更しない
    auto view = base.take_value();
    auto &pose = view->pose;
    auto delta = math::rotate(pose.rotation, offset);
    auto rotation = math::rotation_euler_xyz(angles * math::degrees_to_radians(1.0f));
    if (!delta.has_value() || !rotation.has_value())
    {
        return viewResult::failure(!delta.has_value() ? *delta.try_error() : *rotation.try_error());
    }
    pose.position = pose.position + delta.take_value();
    pose.rotation = pose.rotation * rotation.take_value();
    if (!math::is_finite(pose.position))
    {
        return viewResult::failure({ErrorCategory::InvalidArgument, "World.camera_shake.position"});
    }
    return viewResult::success(view);
}
} // namespace cue
