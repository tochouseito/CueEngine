#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <Assets/SplineMotion.h>
#include <ECS/ECSManager.h>
#include <Foundation/Result.h>
#include <Math/Matrix4x4.h>
#include <Math/Spline.h>
#include <Math/Vector3.h>

namespace cue
{
class TransformComponent;

using math::SplineControlPoint;
using math::SplineInterpolation;

/// @brief 評価した位置と進行方向の単位接線。方向が定まらない場合だけ接線はゼロになる
struct SplineSample final
{
    math::float3 position{};
    math::float3 tangent{};
};

/// @brief 経路上の距離に対応する区間番号と区間内の補間値。経路の編集後は取得し直す
struct SplineParameter final
{
    std::size_t segment{};
    float t{};
};

/// @brief 前回から今回までの移動範囲。周回数はこの時間内に終点を越えて始点に戻った回数
struct SplineTravel final
{
    SplineSample sample{};
    double startDistance{};
    double distance{};
    double length{};
    double duration{};
    std::uint64_t loops{};
    bool isFinished{};

    /// @brief 開始点を除き到達点を含めて数える。重複通知を避け、始点は周回した瞬間だけ数える
    [[nodiscard]] std::uint64_t crossings(double a_distance) const noexcept;
};

/// @brief 経路の形状を所有する。カメラや移動する Entity ごとの進行状態は保持しない
/// World の Owner Thread で操作し、評価中に制御点や Transform を変更しない
class SplineComponent final : public ecs::IComponentTag
{
  public:
    /// @brief 制御点を持たない状態で作成する。設定するまで評価は失敗する
    SplineComponent() = default;

    /// @brief 2 点以上の経路を置き換える。閉路の先頭点は末尾に複製しない。失敗時は旧経路を保持する
    [[nodiscard]] Result<void> set_points(std::vector<SplineControlPoint> a_points, bool a_isClosed = false,
                                          SplineMotion a_motion = {});

    /// @brief 形状と同じ寿命の再生設定を借用する
    [[nodiscard]] const SplineMotion &motion() const noexcept
    {
        return m_motion;
    }

    /// @brief 区間速度を含む時間表から開始距離に対応する秒数を求める。ループ時のみ周回する
    [[nodiscard]] Result<double> time_at_distance(double a_distance,
                                                 const TransformComponent *a_transform = nullptr) const;

    /// @brief 経路上の累積再生秒数を指定して進める。停止中は両時刻を同じ値にする
    /// 時刻は 0 以上かつ昇順。速度、距離マーカーは length と同じ空間で扱う
    [[nodiscard]] Result<SplineTravel> travel(double a_fromSeconds, double a_toSeconds,
                                              const TransformComponent *a_transform = nullptr) const;

    /// @brief 次の設定成功、Component の移動・破棄または Pool の構造変更まで制御点を借用する
    [[nodiscard]] std::span<const SplineControlPoint> points() const noexcept
    {
        return m_points;
    }

    /// @brief 末尾から先頭へ戻る区間を持つか返す
    [[nodiscard]] bool is_closed() const noexcept
    {
        return m_isClosed;
    }

    /// @brief 評価できる区間数を返す。未設定なら 0 となる
    [[nodiscard]] std::size_t segment_count() const noexcept
    {
        return m_points.size() < 2 ? 0 : m_points.size() - (m_isClosed ? 0 : 1);
    }

    /// @brief 0 始まりの区間と区間内の t [0, 1] から位置・接線を値で返す。範囲外は拒否する
    /// 省略時は Local 空間。同じ Entity の Transform を渡すと最後の World 同期時点の親子行列を使う
    /// Transform は呼び出し中だけ借用する。評価は経路の長さに依存せず、進行状態を変更しない
    [[nodiscard]] Result<SplineSample> evaluate(std::size_t a_segment, float a_t,
                                                const TransformComponent *a_transform = nullptr) const;

    /// @brief 経路の全長を返す。閉路は末尾から先頭までを含む。未設定は失敗し、全点が静止する経路は 0
    /// 距離 API は Owner Thread で使用する。呼び出し中だけ借用する Transform を省略すると Local 単位、
    /// 指定すると最後に同期した親子行列に基づく World 単位になる。初回と形状変更後に距離表を構築する
    [[nodiscard]] Result<double> length(const TransformComponent *a_transform = nullptr) const;

    /// @brief 始点からの距離を区間と補間値に変換する。開路は両端に制限し、閉路は負の距離も周回する
    /// 距離が非有限なら失敗する。区間境界では次の区間を優先し、全長 0 なら始点を返す
    [[nodiscard]] Result<SplineParameter> parameter_at_distance(double a_distance,
                                                                const TransformComponent *a_transform = nullptr) const;

    /// @brief length と同じ空間の距離で位置と単位接線を取得する。距離の増減によらず接線は経路の順方向
    [[nodiscard]] Result<SplineSample> evaluate_distance(double a_distance,
                                                         const TransformComponent *a_transform = nullptr) const;

  private:
    /// @brief 距離表の一区間。両端の傾きは区間内の距離と時間をそれぞれ [0, 1] に換算した値
    struct DistanceInterval final
    {
        double endDistance;
        double endSeconds;
        std::size_t segment;
        float startT;
        float endT;
        float startSlope;
        float endSlope;
    };
    using distanceTable = std::vector<DistanceInterval>;

    /// @brief 指定空間の距離表を次の再構築まで借用する。生成失敗時に不完全な表を公開しない
    [[nodiscard]] Result<const distanceTable *> distance_table(const TransformComponent *a_transform) const;

    std::vector<SplineControlPoint> m_points;
    SplineMotion m_motion;
    bool m_isClosed = false;
    mutable distanceTable m_localDistances;
    mutable distanceTable m_worldDistances;
    mutable math::float4x4 m_worldLinear;
};
} // namespace cue
