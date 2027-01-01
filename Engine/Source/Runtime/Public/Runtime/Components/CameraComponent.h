#pragma once

#include <optional>

#include <Assets/CameraRail.h>
#include <ECS/ECSManager.h>
#include <Math/Projection.h>
#include <Runtime/CameraView.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
/// @brief Scene 実体ごとの再生状態。世代付き参照を保持し、別の Scene や再生成した Entity に乗り換えない
struct CameraRailPlayback final
{
    CameraRailSettings settings{};
    EntityHandle spline{};
    std::optional<EntityHandle> lookAt;
    double elapsedSeconds = 0;
    math::floatQuaternion pathRotation{};
    math::floatQuaternion aimRotation{};
    bool initialized = false;
};

/// @brief 透視投影と任意の経路再生状態を所有する。Window / 描画先 / GPU Resource を持たない
/// Owner Thread で利用する。借用参照は Component の移動・削除・構造変更まで有効
class CameraComponent final : public ecs::IComponentTag
{
  public:
    /// @brief 有効な既定透視投影を持つ Camera を作る
    CameraComponent() = default;

    /// @brief 経路の設定を置き換え、再生位置と前回姿勢を初期化する
    [[nodiscard]] Result<void> set_rail(CameraRailSettings a_settings, EntityHandle a_spline,
                                        std::optional<EntityHandle> a_lookAt = {})
    {
        if (!a_settings.is_valid())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "CameraComponent.rail"});
        }
        m_rail = CameraRailPlayback{a_settings, a_spline, a_lookAt};
        return Result<void>::success();
    }

    /// @brief Math で設定を検証してから置き換える。失敗時は旧設定を保持する
    [[nodiscard]] Result<void> set_projection(CameraProjection a_projection)
    {
        auto validated =
            math::perspective_rh_zo(a_projection.verticalFovRadians, 1.0f, a_projection.nearClip, a_projection.farClip);
        if (!validated.has_value())
            return Result<void>::failure(*validated.try_error());
        m_projection = a_projection;
        return Result<void>::success();
    }

    /// @brief Component が所有する投影設定を読み取り専用で借用する
    [[nodiscard]] const CameraProjection &projection() const noexcept
    {
        return m_projection;
    }

    /// @brief 表示先から渡された Aspect 比で Projection を計算する。Aspect は Component に保存しない
    [[nodiscard]] Result<math::float4x4> projection_matrix(float a_aspect) const
    {
        return math::perspective_rh_zo(m_projection.verticalFovRadians, a_aspect, m_projection.nearClip,
                                       m_projection.farClip);
    }

  private:
    friend class CameraRailSystem;
    friend class ObjectPool;
    std::optional<CameraRailPlayback> m_rail;
    CameraProjection m_projection{};
};
} // namespace cue
