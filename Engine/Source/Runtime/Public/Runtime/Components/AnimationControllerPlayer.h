#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <RenderData/AnimationController.h>

namespace cue
{
/// @brief Object ごとに入力と遷移を分離する。共有定義は configure 時に検証し、実行中は変更しない
class AnimationControllerPlayer final
{
  public:
    /// @brief 検証済みの定義を共有し、初期値を実体へ複写する。所有 Component と同じ Thread で扱う
    explicit AnimationControllerPlayer(std::shared_ptr<const AnimationController> a_definition)
        : m_definition(std::move(a_definition)), m_index(m_definition->entry)
    {
        m_values.reserve(m_definition->parameters.size());
        for (const auto &parameter : m_definition->parameters)
        {
            m_values.push_back(convert(parameter.kind, parameter.initial));
        }
    }

    /// @brief 現在の状態番号を返す
    [[nodiscard]] std::uint16_t index() const noexcept
    {
        return m_index;
    }

    /// @brief 呼出側が選んだ状態を定義の寿命内だけ借りる
    [[nodiscard]] const AnimationControllerState &state(std::uint16_t a_index) const noexcept
    {
        return m_definition->states[a_index];
    }

    /// @brief 範囲外の Index では値を返さない
    [[nodiscard]] std::optional<double> parameter(std::size_t a_index) const noexcept
    {
        return a_index < m_values.size() ? std::optional{m_values[a_index]} : std::nullopt;
    }

    /// @brief 型と名前が一致する場合だけ次の状態判定に反映する
    [[nodiscard]] bool set_parameter(std::string_view a_name, AnimationParameterKind a_kind, double a_value) noexcept
    {
        const auto &parameters = m_definition->parameters;
        const auto found = std::ranges::find(parameters, a_name, &AnimationParameter::name);
        if (found == parameters.end() || found->kind != a_kind || !is_valid_animation_parameter(a_kind, a_value))
        {
            return false;
        }
        const auto index = static_cast<std::size_t>(found - parameters.begin());
        const auto &active = state(m_index);
        const auto value = convert(a_kind, a_value);
        if ((index == active.xParameter || index == active.yParameter) && m_values[index] != value)
        {
            m_dirty = true;
        }
        m_values[index] = value;
        return true;
    }

    /// @brief 時刻条件のある状態だけ再生時間を必要とする
    [[nodiscard]] bool needs_duration() const noexcept
    {
        return std::ranges::any_of(m_definition->transitions, [this](const AnimationTransition &a_edge)
        {
            return a_edge.from == m_index && a_edge.exitTime > 0.0f;
        });
    }

    /// @brief 現在の遷移が割込み可能な場合に限り、同等以上の優先度の候補を定義順で判定する
    [[nodiscard]] const AnimationTransition *select(double a_position, std::optional<float> a_duration,
                                                    bool a_inTransition) const noexcept
    {
        if (a_inTransition && !m_interruptible)
        {
            return nullptr;
        }
        const AnimationTransition *best = nullptr;
        for (const auto &edge : m_definition->transitions)
        {
            if (edge.from != m_index || (a_inTransition && edge.priority < m_priority) ||
                (best && edge.priority <= best->priority))
            {
                continue;
            }
            if (edge.exitTime > 0.0f &&
                (!a_duration || !(*a_duration > 0.0f) || a_position < edge.exitTime * *a_duration))
            {
                continue;
            }
            if (std::ranges::all_of(edge.conditions, [this](const auto &a_test) { return matches(a_test); }))
            {
                best = &edge;
            }
        }
        return best;
    }

    /// @brief 遷移と姿勢生成の両方が成功してから、その遷移に使った Trigger だけを消費する
    void commit(const AnimationTransition *a_edge) noexcept
    {
        m_dirty = false;
        if (a_edge)
        {
            for (const auto &test : a_edge->conditions)
            {
                if (m_definition->parameters[test.parameter].kind == AnimationParameterKind::Trigger)
                {
                    m_values[test.parameter] = 0.0;
                }
            }
            m_index = a_edge->to;
            m_priority = a_edge->priority;
            m_interruptible = a_edge->canInterrupt;
        }
    }

    /// @brief 座標変更時だけ寄与率を再計算する。確保失敗時には呼出側が再試行できるよう状態を更新しない
    [[nodiscard]] std::shared_ptr<const AnimationBlendSamples> blend(
        std::uint16_t a_index, const std::shared_ptr<const AnimationBlendSamples> &a_previous) const
    {
        const auto &node = state(a_index);
        if (node.points.empty())
        {
            return {};
        }
        if (a_previous && m_index == a_index && !m_dirty)
        {
            return a_previous;
        }
        const auto x = m_values[node.xParameter];
        const auto y = m_values[node.yParameter];
        // 各点から他の点へ向かう軸へ射影し、最も強く制限する重みを採る。
        // 同一直線上の配置でも隣接する点の間で連続補間でき、入力範囲外では外縁に固定される
        std::array<double, k_maxAnimationBlendPoints> weights{};
        double sum = 0.0;
        for (std::size_t i = 0; i < node.points.size(); ++i)
        {
            const auto &point = node.points[i];
            double weight = 1.0;
            for (const auto &other : node.points)
            {
                if (&point == &other)
                {
                    continue;
                }
                const double dx = static_cast<double>(point.x) - other.x;
                const double dy = static_cast<double>(point.y) - other.y;
                const auto t = ((x - other.x) * dx + (y - other.y) * dy) / (dx * dx + dy * dy);
                if (t <= 0.0)
                {
                    weight = 0.0;
                    break;
                }
                weight = (std::min)(weight, t);
            }
            weights[i] = weight;
            sum += weight;
        }
        auto samples = std::make_shared<AnimationBlendSamples>();
        if (!(sum > 0.0))
        {
            // 非常に大きな座標の桁落ちで射影が全て 0 になった場合も有効な姿勢を維持する
            const auto nearest = std::ranges::min_element(node.points, {}, [x, y](const AnimationBlendPoint &a_point)
            {
                return std::hypot(x - a_point.x, y - a_point.y);
            });
            samples->push_back({nearest->clip, 1.0f});
            return samples;
        }
        samples->reserve(node.points.size());
        for (std::size_t i = 0; i < node.points.size(); ++i)
        {
            const auto weight = static_cast<float>(weights[i] / sum);
            if (weight > 0.0f)
            {
                samples->push_back({node.points[i].clip, weight});
            }
        }
        return samples;
    }

  private:
    /// @brief Float の比較は Script 側の単精度に揃え、Int は 32 bit の全範囲を保つ
    [[nodiscard]] static double convert(AnimationParameterKind a_kind, double a_value) noexcept
    {
        return a_kind == AnimationParameterKind::Float ? static_cast<double>(static_cast<float>(a_value)) : a_value;
    }

    /// @brief 定義の型で等値比較し、しきい値の前後で評価が揺れないようにする
    [[nodiscard]] bool matches(const AnimationCondition &a_test) const noexcept
    {
        const auto value = m_values[a_test.parameter];
        const auto expected = convert(m_definition->parameters[a_test.parameter].kind, a_test.value);
        switch (a_test.comparison)
        {
        case AnimationComparison::Equal:
            return value == expected;
        case AnimationComparison::NotEqual:
            return value != expected;
        case AnimationComparison::Less:
            return value < expected;
        case AnimationComparison::LessEqual:
            return value <= expected;
        case AnimationComparison::Greater:
            return value > expected;
        case AnimationComparison::GreaterEqual:
            return value >= expected;
        }
        return false;
    }

    std::shared_ptr<const AnimationController> m_definition;
    std::vector<double> m_values;
    std::uint16_t m_index = 0;
    std::int32_t m_priority = 0;
    bool m_interruptible = true;
    bool m_dirty = true;
};
} // namespace cue
