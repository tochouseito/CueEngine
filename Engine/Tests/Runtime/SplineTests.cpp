#include <Runtime/Components/SplineComponent.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>

#include <Math/Quaternion.h>
#include <Math/Scalar.h>
#include <Math/VectorOperations.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace
{
using cue::SplineComponent;
using cue::SplineControlPoint;
using cue::SplineInterpolation;
using cue::SplineParameter;
using cue::SplineSample;
using cue::TransformComponent;
using cue::math::float3;

#define CUE_SPLINE_CHECK(...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Spline test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                       \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief 回転と正規化の丸めを許容して、位置と接線の各成分を比較する
bool matches(const cue::Result<cue::SplineSample> &a_result, float3 a_position, float3 a_tangent)
{
    constexpr float k_tolerance = 1.0e-5f;
    const auto *sample = a_result.try_value();
    return sample && cue::math::nearly_equal(sample->position, a_position, k_tolerance) &&
           cue::math::nearly_equal(sample->tangent, a_tangent, k_tolerance);
}

/// @brief 開路と閉路で同じ点を使い、閉じる区間だけが増えることを確かめる
bool check_segments()
{
    SplineComponent spline;
    const SplineControlPoint a{};
    const SplineControlPoint b{{3, 0, 0}};
    const SplineControlPoint c{{3, 4, 0}};
    CUE_SPLINE_CHECK(spline.set_points({a, b, c}).has_value());
    CUE_SPLINE_CHECK(!spline.is_closed() && spline.segment_count() == 2);
    CUE_SPLINE_CHECK(matches(spline.evaluate(0, 0), a.position, {1, 0, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate(0, 0.5f), {1.5f, 0, 0}, {1, 0, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate(0, 1), b.position, {1, 0, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate(1, 0), b.position, {0, 1, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate(1, 1), c.position, {0, 1, 0}));
    CUE_SPLINE_CHECK(!spline.evaluate(2, 0).has_value());

    CUE_SPLINE_CHECK(spline.set_points({a, b, c}, true).has_value());
    CUE_SPLINE_CHECK(spline.is_closed() && spline.segment_count() == 3 && spline.points().size() == 3);
    constexpr float3 k_returnDirection{-0.6f, -0.8f, 0};
    CUE_SPLINE_CHECK(matches(spline.evaluate(2, 0), c.position, k_returnDirection));
    CUE_SPLINE_CHECK(matches(spline.evaluate(2, 0.5f), {1.5f, 2, 0}, k_returnDirection));
    CUE_SPLINE_CHECK(matches(spline.evaluate(2, 1), a.position, k_returnDirection));
    CUE_SPLINE_CHECK(!spline.evaluate(3, 0).has_value());
    return true;
}

/// @brief 同一の弧を Hermite と Bézier で指定し、非対称な時刻でも接線の向きと長さを検証する
bool check_curves()
{
    SplineComponent spline;
    for (auto mode : {SplineInterpolation::Hermite, SplineInterpolation::Bezier})
    {
        const float handle = mode == SplineInterpolation::Hermite ? 12.0f : 4.0f;
        const SplineControlPoint start{{}, {0, 4, 0}, {0, handle, 0}, mode};
        const SplineControlPoint end{{4, 0, 0}, {0, -handle, 0}, {0, -4, 0}, SplineInterpolation::Bezier};
        CUE_SPLINE_CHECK(spline.set_points({start, end}, true).has_value());
        CUE_SPLINE_CHECK(matches(spline.evaluate(0, 0), start.position, {0, 1, 0}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(0, 0.25f), {0.625f, 2.25f, 0}, {0.6f, 0.8f, 0}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(0, 0.5f), {2, 3, 0}, {1, 0, 0}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(0, 1), end.position, {0, -1, 0}));
        // 復路は常に Bézier。先頭点の入射接線と末尾点の出射接線を使う
        CUE_SPLINE_CHECK(matches(spline.evaluate(1, 0), end.position, {0, -1, 0}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(1, 0.5f), {2, -3, 0}, {-1, 0, 0}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(1, 1), start.position, {0, 1, 0}));
    }
    return true;
}

/// @brief 無効入力で旧経路が壊れず、全点が重なる閉路でも有限値で戻ることを確認する
bool check_degenerate_paths()
{
    SplineComponent spline;
    CUE_SPLINE_CHECK(spline.segment_count() == 0 && !spline.evaluate(0, 0).has_value());
    CUE_SPLINE_CHECK(!spline.set_points({}).has_value());
    const SplineControlPoint point{{1, 2, 3}};
    CUE_SPLINE_CHECK(spline.set_points({point, point}, true).has_value());
    CUE_SPLINE_CHECK(!spline.set_points({point}).has_value());
    auto invalid = point;
    invalid.position.x = std::numeric_limits<float>::infinity();
    CUE_SPLINE_CHECK(!spline.set_points({point, invalid}).has_value());
    invalid = point;
    invalid.inTangent.y = std::numeric_limits<float>::quiet_NaN();
    CUE_SPLINE_CHECK(!spline.set_points({invalid, point}).has_value());
    invalid = point;
    invalid.interpolation = static_cast<SplineInterpolation>(255);
    CUE_SPLINE_CHECK(!spline.set_points({invalid, point}).has_value());
    CUE_SPLINE_CHECK(spline.is_closed() && spline.segment_count() == 2);
    CUE_SPLINE_CHECK(!spline.evaluate(0, -0.1f).has_value() && !spline.evaluate(0, 1.1f).has_value());
    CUE_SPLINE_CHECK(!spline.evaluate(0, std::numeric_limits<float>::quiet_NaN()).has_value());
    CUE_SPLINE_CHECK(!spline.evaluate(std::numeric_limits<std::size_t>::max(), 0).has_value());
    CUE_SPLINE_CHECK(matches(spline.evaluate(1, 0.5f), point.position, {}));

    // 一方の端点だけが静止している場合は、その区間内の進行方向を使う
    for (auto mode : {SplineInterpolation::Hermite, SplineInterpolation::Bezier})
    {
        const SplineControlPoint start{{}, {}, {}, mode};
        CUE_SPLINE_CHECK(spline.set_points({start, start, {{0, 0, 2}}}).has_value());
        CUE_SPLINE_CHECK(matches(spline.evaluate(0, 0.5f), {}, {}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(1, 0), {}, {0, 0, 1}));
        CUE_SPLINE_CHECK(matches(spline.evaluate(1, 1), {0, 0, 2}, {0, 0, 1}));
    }
    return true;
}

/// @brief 等時間に等距離だけ進め、2 点の直線距離ではなく解析式で得た弧長の差と照合する
template <typename F>
bool check_speed(const char *a_name, const SplineComponent &a_spline, double a_referenceLength, F a_referenceDistance)
{
    // 試験経路の全長・累積距離・1 ステップの絶対誤差は、いずれも 0.0001 単位以内とする
    constexpr double k_maxError = 1.0e-4;
    constexpr int k_steps = 256;
    const auto length = a_spline.length();
    CUE_SPLINE_CHECK(length.has_value());
    const double lengthError = std::abs(*length.try_value() - a_referenceLength);
    const double step = a_referenceLength / k_steps;
    const int count = a_spline.is_closed() ? k_steps * 3 : k_steps;
    double previous = 0;
    double maxStepError = 0;
    double maxDistanceError = 0;
    for (int i = 0; i <= count; ++i)
    {
        const double requested = i * step;
        const auto parameter = a_spline.parameter_at_distance(requested);
        const auto sample = a_spline.evaluate_distance(requested);
        CUE_SPLINE_CHECK(parameter.has_value() && sample.has_value());
        const auto &value = *sample.try_value();
        const auto &location = *parameter.try_value();
        CUE_SPLINE_CHECK(matches(a_spline.evaluate(location.segment, location.t), value.position, value.tangent));
        CUE_SPLINE_CHECK(cue::math::nearly_equal(cue::math::length(value.tangent), 1.0f));
        double actual = a_referenceDistance(location, value);
        CUE_SPLINE_CHECK(std::isfinite(actual));
        if (a_spline.is_closed())
        {
            // 継ぎ目が丸めで前周の終点側に入っても、周回をまたいだ移動量として比較する
            actual += std::round((requested - actual) / a_referenceLength) * a_referenceLength;
        }
        maxDistanceError = std::max(maxDistanceError, std::abs(actual - requested));
        if (i > 0)
        {
            maxStepError = std::max(maxStepError, std::abs(actual - previous - step));
        }
        previous = actual;
    }
    std::printf("%s steps=%d length=%.10f lengthError=%.9g distanceError=%.9g stepError=%.9g\n", a_name, count,
                *length.try_value(), lengthError, maxDistanceError, maxStepError);
    CUE_SPLINE_CHECK(lengthError <= k_maxError && maxDistanceError <= k_maxError && maxStepError <= k_maxError);
    return true;
}

/// @brief x=t、y=48t(1-t) の急カーブで速さ sqrt(1 + (48-96t)^2) を積分する
double hairpin_distance(double a_t)
{
    const auto primitive = [](double a_x) { return a_x * std::hypot(1.0, a_x) + std::asinh(a_x); };
    return (primitive(48.0) - primitive(48.0 - 96.0 * a_t)) / 192.0;
}

/// @brief 長さの異なる直線、急カーブ、閉じた 2 区間の曲線で等速移動を検証する
bool check_distances()
{
    SplineComponent spline;
    CUE_SPLINE_CHECK(!spline.length().has_value() && !spline.evaluate_distance(0).has_value());
    const SplineControlPoint first{{-2, 0, 0}};
    const SplineControlPoint shortEnd{{-1.75f, 0, 0}};
    CUE_SPLINE_CHECK(spline.set_points({first, shortEnd, shortEnd, {{18, 0, 0}}}).has_value());
    CUE_SPLINE_CHECK(check_speed("Line", spline, 20.0, [](SplineParameter, const SplineSample &a_sample)
                                 { return static_cast<double>(a_sample.position.x) + 2.0; }));
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(-2), first.position, {1, 0, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(21), {18, 0, 0}, {1, 0, 0}));
    auto boundary = spline.parameter_at_distance(0.25);
    CUE_SPLINE_CHECK(boundary.has_value() && boundary.try_value()->segment == 2 && boundary.try_value()->t == 0);
    CUE_SPLINE_CHECK(!spline.evaluate_distance(std::numeric_limits<double>::infinity()).has_value());
    CUE_SPLINE_CHECK(!spline.evaluate_distance(std::numeric_limits<double>::quiet_NaN()).has_value());

    // 同じ直線上に全ハンドルを置いても、距離の比と補間値が一致しない例
    const SplineControlPoint stationary{{}, {}, {}, SplineInterpolation::Bezier};
    CUE_SPLINE_CHECK(spline.set_points({stationary, {{8, 0, 0}}}).has_value());
    CUE_SPLINE_CHECK(check_speed("StraightBezier", spline, 8.0,
                                 [](SplineParameter, const SplineSample &a_sample) { return a_sample.position.x; }));

    // 始点と終点が同じ位置でも、ハンドルで折り返す区間には往復分の長さがある
    const SplineControlPoint turn{{}, {}, {4, 0, 0}, SplineInterpolation::Bezier};
    CUE_SPLINE_CHECK(spline.set_points({turn, {{}, {-4, 0, 0}}}).has_value());
    const auto roundTrip = spline.length();
    CUE_SPLINE_CHECK(roundTrip.has_value() && *roundTrip.try_value() == 6.0);
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(1.5), {1.5f, 0, 0}, {1, 0, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(4.5), {1.5f, 0, 0}, {-1, 0, 0}));

    const SplineControlPoint start{{}, {}, {1, 48, 0}, SplineInterpolation::Hermite};
    const SplineControlPoint end{{1, 0, 0}, {1, -48, 0}};
    CUE_SPLINE_CHECK(spline.set_points({start, end}).has_value());
    CUE_SPLINE_CHECK(check_speed("Hairpin", spline, hairpin_distance(1.0),
                                 [](SplineParameter, const SplineSample &a_sample)
                                 { return hairpin_distance(a_sample.position.x); }));
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(hairpin_distance(0.5)), {0.5f, 12, 0}, {1, 0, 0}));

    // 各弧の速さは 12(1-2t+2t²)。異なる補間方法でも継ぎ目を同じ速度で通過する
    const SplineControlPoint left{{}, {0, 4, 0}, {0, 12, 0}, SplineInterpolation::Hermite};
    const SplineControlPoint right{{4, 0, 0}, {0, -12, 0}, {0, -4, 0}, SplineInterpolation::Bezier};
    CUE_SPLINE_CHECK(spline.set_points({left, right}, true).has_value());
    CUE_SPLINE_CHECK(check_speed("Loop", spline, 16.0,
                                 [](SplineParameter a_parameter, const SplineSample &)
                                 {
                                     const double t = a_parameter.t;
                                     return 8.0 * a_parameter.segment + t * (12.0 - 12.0 * t + 8.0 * t * t);
                                 }));
    const auto loop = spline.length();
    CUE_SPLINE_CHECK(loop.has_value());
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(*loop.try_value()), {}, {0, 1, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(-4), {2, -3, 0}, {-1, 0, 0}));
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(36), {2, 3, 0}, {1, 0, 0}));
    CUE_SPLINE_CHECK(!spline.set_points({left}).has_value());
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(-4), {2, -3, 0}, {-1, 0, 0}));
    CUE_SPLINE_CHECK(spline.set_points({first, first}, true).has_value());
    const auto zero = spline.length();
    CUE_SPLINE_CHECK(zero.has_value() && *zero.try_value() == 0.0);
    CUE_SPLINE_CHECK(matches(spline.evaluate_distance(-42), first.position, {}));
    return true;
}

/// @brief 実際の親子 Entity で平行移動・回転・非均一 Scale を合成し、再同期後も Local 経路を保持する
bool check_world()
{
    auto created = cue::World::create();
    CUE_SPLINE_CHECK(created.has_value());
    auto world = created.take_value();
    auto instance = world->create_scene_instance("SplineTest");
    CUE_SPLINE_CHECK(instance.has_value());
    auto parent = world->create_entity(*instance.try_value(), "parent", "Parent");
    auto child = world->create_entity(*instance.try_value(), "path", "Path");
    CUE_SPLINE_CHECK(parent.has_value() && child.has_value());
    const auto parentId = parent.take_value();
    const auto childId = child.take_value();
    CUE_SPLINE_CHECK(world->add_component<TransformComponent>(parentId).has_value());
    CUE_SPLINE_CHECK(world->add_component<TransformComponent>(childId).has_value());
    CUE_SPLINE_CHECK(world->add_component<SplineComponent>(childId).has_value());
    CUE_SPLINE_CHECK(world->set_parent(childId, parentId).has_value());
    CUE_SPLINE_CHECK(world->initialize().has_value());

    // 構造変更と初期化が完了してから各 Component を借用する
    auto parentTransform = world->get_component<TransformComponent>(parentId);
    auto childTransform = world->get_component<TransformComponent>(childId);
    auto path = world->get_component<SplineComponent>(childId);
    CUE_SPLINE_CHECK(parentTransform.has_value() && childTransform.has_value() && path.has_value());
    auto *root = parentTransform.take_value();
    auto *transform = childTransform.take_value();
    auto *spline = path.take_value();
    auto rotation = cue::math::rotation_axis_angle(float3{0, 0, 1}, cue::math::degrees_to_radians(90.0f));
    CUE_SPLINE_CHECK(rotation.has_value());
    cue::math::floatTransform local{{10, 20, 30}, rotation.take_value(), {3, 4, 2}};
    CUE_SPLINE_CHECK(root->set_local(local).has_value());
    CUE_SPLINE_CHECK(transform->set_local({{1, 2, -1}}).has_value());
    CUE_SPLINE_CHECK(spline->set_points({{}, {{2, 2, 0}}}).has_value());
    CUE_SPLINE_CHECK(world->refresh_world_transforms().has_value());
    CUE_SPLINE_CHECK(matches(spline->evaluate(0, 0.5f, transform), {-2, 26, 28}, {-0.8f, 0.6f, 0}));
    const auto worldLength = spline->length(transform);
    const auto localLength = spline->length();
    CUE_SPLINE_CHECK(worldLength.has_value() && std::abs(*worldLength.try_value() - 10.0) < 1.0e-5);
    CUE_SPLINE_CHECK(localLength.has_value() && std::abs(*localLength.try_value() - std::sqrt(8.0)) < 1.0e-5);
    CUE_SPLINE_CHECK(matches(spline->evaluate_distance(5, transform), {-2, 26, 28}, {-0.8f, 0.6f, 0}));

    local.position.x = 20;
    local.scale.x = -3;
    CUE_SPLINE_CHECK(root->set_local(local).has_value() && world->refresh_world_transforms().has_value());
    CUE_SPLINE_CHECK(matches(spline->evaluate(0, 0.5f, transform), {8, 14, 28}, {-0.8f, -0.6f, 0}));
    // 変更後も距離 5 で同じ割合へ進むとは限らない。2 倍の拡縮後は 1/4 地点になる
    local.scale = {-6, 8, 2};
    CUE_SPLINE_CHECK(root->set_local(local).has_value() && world->refresh_world_transforms().has_value());
    CUE_SPLINE_CHECK(matches(spline->evaluate_distance(5, transform), {0, 11, 28}, {-0.8f, -0.6f, 0}));
    CUE_SPLINE_CHECK(spline->set_points({{}, {{0, 1, 0}}, {{1, 1, 0}}}).has_value());
    CUE_SPLINE_CHECK(matches(spline->evaluate_distance(11, transform), {-4, 11, 28}, {0, -1, 0}));
    CUE_SPLINE_CHECK(matches(spline->evaluate_distance(1.5), {0.5f, 1, 0}, {1, 0, 0}));
    // 親の非均一 Scale で World の x=t、y=48t(1-t) に相当する曲線を作る
    const SplineControlPoint start{{}, {}, {1, 36, 0}, SplineInterpolation::Hermite};
    CUE_SPLINE_CHECK(spline->set_points({start, {{1, 0, 0}, {1, -36, 0}}}).has_value());
    const auto scaled = spline->length(transform);
    CUE_SPLINE_CHECK(scaled.has_value() && std::abs(*scaled.try_value() - 6.0 * hairpin_distance(1.0)) < 1.0e-4);
    CUE_SPLINE_CHECK(
        matches(spline->evaluate_distance(*scaled.try_value() / 2.0, transform), {-68, 11, 28}, {0, -1, 0}));
    CUE_SPLINE_CHECK(spline->set_points({{}, {{0, 1, 0}}, {{1, 1, 0}}}).has_value());
    local.scale = {};
    CUE_SPLINE_CHECK(root->set_local(local).has_value() && world->refresh_world_transforms().has_value());
    CUE_SPLINE_CHECK(matches(spline->evaluate(0, 0.5f, transform), local.position, {}));
    CUE_SPLINE_CHECK(matches(spline->evaluate_distance(5, transform), local.position, {}));
    CUE_SPLINE_CHECK(matches(spline->evaluate_distance(1.5), {0.5f, 1, 0}, {1, 0, 0}));
    CUE_SPLINE_CHECK(world->shutdown().has_value());
    return true;
}
/// @brief 始点からの経過時間だけを時計とし、更新間隔にかかわらず同じ区間と通過数が得られる
bool check_travel()
{
    SplineComponent route;
    const auto advance = [&](double a_from, double a_to)
    {
        auto result = route.travel(a_from, a_to);
        if (!result.has_value())
        {
            std::fprintf(stderr, "Spline travel failed at %.9f to %.9f\n", a_from, a_to);
            return cue::SplineTravel{};
        }
        return result.take_value();
    };
    SplineControlPoint first{}, turn{{3, 0, 0}}, last{{3, 4, 0}};
    first.speed = 6;
    turn.speed = 2;
    last.speed = 5;
    CUE_SPLINE_CHECK(!route.travel(0, 0).has_value());
    CUE_SPLINE_CHECK(route.set_points({first, turn, turn, last}).has_value());
    // 重複点を挟む速度境界は次区間の先頭時刻、終点を超える開始距離は最後の時刻に丸める
    auto boundaryTime = route.time_at_distance(3);
    auto clampedTime = route.time_at_distance(12);
    CUE_SPLINE_CHECK(boundaryTime.has_value() && boundaryTime.take_value() == 0.5);
    CUE_SPLINE_CHECK(clampedTime.has_value() && clampedTime.take_value() == 2.5);
    CUE_SPLINE_CHECK(!route.time_at_distance(std::numeric_limits<double>::infinity()).has_value());
    auto boundary = route.travel(0, 0.5);
    CUE_SPLINE_CHECK(boundary.has_value());
    const auto atTurn = boundary.take_value();
    CUE_SPLINE_CHECK(atTurn.duration == 2.5 && atTurn.distance == 3 && atTurn.sample.position == turn.position &&
                     atTurn.sample.tangent == float3{0, 1, 0} && atTurn.crossings(3) == 1 && atTurn.crossings(0) == 0);
    auto paused = advance(0.5, 0.5);
    CUE_SPLINE_CHECK(paused.distance == 3 && paused.crossings(3) == 0 && !paused.isFinished);
    auto resumed = advance(0.5, 1.5);
    CUE_SPLINE_CHECK(resumed.startDistance == 3 && resumed.distance == 5 && resumed.crossings(3) == 0);
    auto end = advance(0, 20);
    CUE_SPLINE_CHECK(end.isFinished && end.loops == 0 && end.crossings(7) == 1 && end.crossings(8) == 0 &&
                     end.sample.position == last.position && advance(3, 4).crossings(7) == 0);
    CUE_SPLINE_CHECK(!route.travel(-1, 0).has_value() && !route.travel(1, 0).has_value() &&
                     !route.travel(0, std::numeric_limits<double>::infinity()).has_value());
    // 開路の繰り返しと、閉路を一度だけ再生する場合を分けて確認する
    CUE_SPLINE_CHECK(route.set_points({first, turn, last}, false, {true, {{"Corner", 3}}}).has_value());
    auto repeatTime = route.time_at_distance(19);
    auto seamTime = route.time_at_distance(7);
    CUE_SPLINE_CHECK(repeatTime.has_value() && repeatTime.take_value() == 1.5);
    CUE_SPLINE_CHECK(seamTime.has_value() && seamTime.take_value() == 0);
    const auto wrapped = advance(2.0, 8.0);
    CUE_SPLINE_CHECK(wrapped.loops == 3 && wrapped.startDistance == 6 && wrapped.distance == 3 &&
                     wrapped.crossings(3) == 3 && wrapped.crossings(4) == 2 && wrapped.crossings(7) == 3 &&
                     wrapped.crossings(0) == 3 && !wrapped.isFinished);
    for (const int rate : {30, 60, 144})
    {
        std::uint64_t hits = 0, loops = 0;
        for (int i = 1; i <= rate * 8; ++i)
        {
            const auto tick = advance(double(i - 1) / rate, double(i) / rate);
            hits += tick.crossings(3);
            loops += tick.loops;
            if (i == rate * 8)
            {
                CUE_SPLINE_CHECK(tick.sample.position == turn.position && tick.distance == 3 && hits == 4 &&
                                 loops == 3);
                std::printf("Spline %d Hz  8s  distance %.3f  hits %llu  loops %llu\n", rate, tick.distance,
                            static_cast<unsigned long long>(hits), static_cast<unsigned long long>(loops));
            }
        }
    }
    CUE_SPLINE_CHECK(!route.travel(0, std::numeric_limits<double>::max()).has_value());
    CUE_SPLINE_CHECK(route.set_points({first, turn, last}, true).has_value());
    const auto once = advance(0, 5);
    CUE_SPLINE_CHECK(once.duration == 3.5 && once.distance == 12 && once.isFinished && once.loops == 0 &&
                     once.sample.position == first.position && once.sample.tangent.x < 0);
    first.speed = 0;
    CUE_SPLINE_CHECK(!route.set_points({first, turn}).has_value());
    first.speed = std::numeric_limits<float>::quiet_NaN();
    CUE_SPLINE_CHECK(!route.set_points({first, turn}).has_value());
    CUE_SPLINE_CHECK(advance(0, 5).distance == 12);
    first.speed = 10;
    CUE_SPLINE_CHECK(route.set_points({first, {{1, 0, 0}}}, false, {true, {}}).has_value());
    const auto decimal = advance(0, 0.3);
    CUE_SPLINE_CHECK(decimal.loops == 3 && decimal.distance == 0 && decimal.crossings(0) == 3 &&
                     advance(0.3, 0.31).crossings(0) == 0);
    CUE_SPLINE_CHECK(route.set_points({turn, turn}, true, {true, {}}).has_value());
    const auto zero = advance(0, 100);
    CUE_SPLINE_CHECK(zero.isFinished && zero.loops == 0 && zero.crossings(0) == 0 &&
                     zero.sample.position == turn.position);
    return true;
}
} // namespace

/// @brief Spline の形状・異常系・World への組み込みを検証する
int main()
{
    return check_segments() && check_curves() && check_degenerate_paths() && check_distances() && check_world() &&
                   check_travel()
               ? 0
               : 1;
}
