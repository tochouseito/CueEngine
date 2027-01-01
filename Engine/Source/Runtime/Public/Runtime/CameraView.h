#pragma once

#include <Math/Projection.h>

namespace cue
{
/// @brief Camera の投影設定。位置・回転は同じ Entity の TransformComponent が所有する
struct CameraProjection final
{
    float verticalFovRadians = math::degrees_to_radians(60.0f);
    float nearClip = 0.1f;
    float farClip = 1000.0f;
};

/// @brief 描画・照準・音声で共有する評価済みの視点。Component への参照や表示先の Aspect は持たない
struct CameraView final
{
    math::floatTransform pose{};
    CameraProjection projection{};
};

/// @brief カメラのローカル軸ごとの振幅。回転は度、減衰は残り時間の割合に掛ける指数
struct CameraShakeSettings final
{
    math::float3 translation{};
    math::float3 rotationDegrees{};
    double frequencyHz = 1;
    double durationSeconds = 1;
    double decay = 1;
};
} // namespace cue
