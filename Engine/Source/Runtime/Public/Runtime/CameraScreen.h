#pragma once

#include <Math/Projection.h>
#include <Math/Vector2.h>

namespace cue
{
class World;

/// @brief メインカメラの位置から画面上の一点へ向かう World 空間の単位レイ
struct CameraRay final
{
    math::float3 origin{};
    math::float3 direction{};
    bool isValid = false;
};

/// @brief 左上原点の正規化座標とカメラ前方への符号付き距離。遮蔽判定は含まない
struct CameraScreenPoint final
{
    math::float2 position{};
    float depth = 0;
    bool isValid = false;
    bool isInFrustum = false;
};

/// @brief ゲームの描画領域とメインカメラを組み合わせた取得時点の変換。Editor の視点を参照しない
class CameraScreen final
{
  public:
    /// @brief World の所有スレッドで取得する。カメラ未選択時は両変換が無効値を返す
    [[nodiscard]] static Result<CameraScreen> from_main_camera(World &a_world, float a_aspect);
    /// @brief 画面外も同じ投影面の延長として扱い、境界へ丸めない
    [[nodiscard]] CameraRay screen_point_to_ray(math::float2 a_position) const;
    /// @brief 背後と視点上は座標を公開せず、前方の画面外はクリップ前の位置を返す
    [[nodiscard]] CameraScreenPoint world_to_screen_point(math::float3 a_position) const;

  private:
    math::float3 m_origin{};
    math::float4x4 m_viewRotation{};
    math::float2 m_projectionScale{};
    float m_nearClip = 0;
    float m_farClip = 0;
    bool m_isValid = false;
};
} // namespace cue
