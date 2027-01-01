#pragma once

#include <cstdint>
#include <string>

#include <Math/Transform.h>
#include <Math/Vector2.h>

namespace cue
{
/// @brief Camera の投影設定を読み取る SDK の所有値
struct ScriptCamera final
{
    float verticalFovRadians;
    float nearClip;
    float farClip;
};

/// @brief カメラ位置と画面上の点へ向かう単位方向。未選択時は無効
struct ScriptCameraRay final
{
    math::float3 origin;
    math::float3 direction;
    bool isValid;
};

/// @brief 描画領域内を 0～1 とする座標とカメラ前方への距離。視錐台内かは別に判定する
struct ScriptScreenPoint final
{
    math::float2 position;
    float depth;
    bool isValid;
    bool isInFrustum;
};

/// @brief Mesh Renderer が参照している Asset ID を複写した SDK の所有値
struct ScriptMeshRenderer final
{
    std::string assetId;
};

/// @brief 取得時点の World 全長と閉路設定。配置元の制御点や距離表は保持しない
struct ScriptSpline final
{
    double length;
    bool isClosed;
};

/// @brief World 空間の経路の位置と進行方向の単位接線
struct ScriptSplineSample final
{
    math::float3 position;
    math::float3 tangent;
};

/// @brief 同じ経路を複数の利用者が個別の時計で進むための評価結果
struct ScriptSplineTravel final
{
    math::float3 position;
    math::float3 tangent;
    double startDistance;
    double distance;
    double length;
    double duration;
    std::uint64_t loops;
    std::uint64_t markerCrossings;
    bool isFinished;
    bool loop;
};
} // namespace cue
