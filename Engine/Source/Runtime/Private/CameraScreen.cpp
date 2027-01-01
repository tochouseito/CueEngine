#include <Runtime/CameraScreen.h>

#include <cmath>
#include <limits>

#include <Math/Projection.h>
#include <Runtime/World.h>

namespace cue
{
Result<CameraScreen> CameraScreen::from_main_camera(World &a_world, float a_aspect)
{
    auto selected = a_world.main_camera_view();
    if (!selected.has_value())
    {
        return Result<CameraScreen>::failure(*selected.try_error());
    }
    CameraScreen result;
    const auto view = selected.take_value();
    if (!view)
    {
        return Result<CameraScreen>::success(result);
    }

    // カメラと投影は描画と同じ設定を使う。視点移動を含む ViewProjection の一括逆変換を避ける
    const auto &settings = view->projection;
    auto projection = math::perspective_rh_zo(settings.verticalFovRadians, a_aspect, settings.nearClip, settings.farClip);
    if (!projection.has_value())
    {
        return Result<CameraScreen>::failure(*projection.try_error());
    }
    auto transform = view->pose;
    result.m_origin = transform.position;
    transform.position = {};
    auto rotation = math::view_from_transform(transform);
    if (!rotation.has_value())
    {
        return Result<CameraScreen>::failure(*rotation.try_error());
    }
    result.m_viewRotation = rotation.take_value();
    result.m_projectionScale = {projection.try_value()->values[0][0], projection.try_value()->values[1][1]};
    result.m_nearClip = settings.nearClip;
    result.m_farClip = settings.farClip;
    result.m_isValid = true;
    return Result<CameraScreen>::success(result);
}

CameraRay CameraScreen::screen_point_to_ray(math::float2 a_position) const
{
    if (!m_isValid || !math::is_finite(a_position))
    {
        return {};
    }
    // 正規化画面座標を NDC に戻し、View の前方 -Z にある深度 1 の平面を通す
    const math::float3 local{(2.0f * a_position.x - 1.0f) / m_projectionScale.x,
                             (1.0f - 2.0f * a_position.y) / m_projectionScale.y, -1.0f};
    auto world = math::transform_direction(local, math::transpose(m_viewRotation));
    if (!world.has_value())
    {
        return {};
    }
    auto unit = math::normalize(world.take_value());
    if (!unit.has_value())
    {
        return {};
    }
    return {m_origin, unit.take_value(), true};
}

CameraScreenPoint CameraScreen::world_to_screen_point(math::float3 a_position) const
{
    if (!m_isValid || !math::is_finite(a_position))
    {
        return {};
    }
    // 遠方でも先に視点との差を取り、回転後の小さい値に平行移動を加算しない
    auto local = math::transform_direction(a_position - m_origin, m_viewRotation);
    if (!local.has_value())
    {
        return {};
    }
    const auto point = local.take_value();
    const float depth = -point.z;
    if (depth <= 0)
    {
        return {{}, depth};
    }
    const math::float2 screen{0.5f * (1.0f + point.x / depth * m_projectionScale.x),
                              0.5f * (1.0f - point.y / depth * m_projectionScale.y)};
    if (!math::is_finite(screen))
    {
        return {};
    }
    // 四隅をレイから投影し直したときの丸め誤差だけ判定に許し、座標自体は維持する
    constexpr float k_edgeTolerance = 8.0f * std::numeric_limits<float>::epsilon();
    const bool inside = depth >= m_nearClip && depth <= m_farClip && screen.x >= -k_edgeTolerance &&
                        screen.x <= 1.0f + k_edgeTolerance && screen.y >= -k_edgeTolerance &&
                        screen.y <= 1.0f + k_edgeTolerance;
    return {screen, depth, true, inside};
}
} // namespace cue
