#include <Scene/AnimationControllerFormat.h>

#include <charconv>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

#include <Foundation/TextParser.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>

namespace cue
{
namespace
{
constexpr std::string_view k_header = "cueanimcontroller/1,";

/// @brief パラメーターと遷移条件に共通の形式を使い、変換途中の値を公開しない
class Reader final
{
  public:
    /// @brief 単体ファイルと埋め込み定義の両方で同じ入力範囲を借用する
    explicit Reader(std::string_view a_text) : m_text(a_text)
    {
    }

    /// @brief コレクションの境界を読んでから要素を復元する。参照の整合は全体の復元後に検証する
    bool read(AnimationController &a_result)
    {
        if (!m_text.starts_with(k_header))
        {
            return false;
        }
        m_text.remove_prefix(k_header.size());
        const auto id = token();
        if (!is_valid_uuid_text(id))
        {
            return false;
        }
        a_result.id = id;
        if (!name(a_result.name) || !number(a_result.entry) || !count(a_result.parameters, k_maxAnimationParameters))
        {
            return false;
        }
        for (auto &parameter : a_result.parameters)
        {
            std::uint8_t kind = 0;
            if (!name(parameter.name) || !number(kind) || !number(parameter.initial))
            {
                return false;
            }
            parameter.kind = static_cast<AnimationParameterKind>(kind);
        }
        if (!count(a_result.states, k_maxAnimationStates))
        {
            return false;
        }
        for (auto &state : a_result.states)
        {
            if (!name(state.name) || !number(state.clip) || !number(state.speed) || !flag(state.isLooping) ||
                !number(state.xParameter) || !number(state.yParameter) || !count(state.points, k_maxAnimationBlendPoints))
            {
                return false;
            }
            for (auto &point : state.points)
            {
                if (!number(point.clip) || !number(point.x) || !number(point.y))
                {
                    return false;
                }
            }
        }
        if (!count(a_result.transitions, k_maxAnimationTransitions))
        {
            return false;
        }
        for (auto &edge : a_result.transitions)
        {
            if (!number(edge.from) || !number(edge.to) || !number(edge.seconds) || !number(edge.priority) ||
                !flag(edge.canInterrupt) || !number(edge.exitTime) || !count(edge.conditions, k_maxAnimationConditions))
            {
                return false;
            }
            for (auto &condition : edge.conditions)
            {
                std::uint8_t comparison = 0;
                if (!number(condition.parameter) || !number(comparison) || !number(condition.value))
                {
                    return false;
                }
                condition.comparison = static_cast<AnimationComparison>(comparison);
            }
        }
        return m_done;
    }

  private:
    /// @brief 末尾に余分な値や区切りがあれば、未消費の入力として扱う
    std::string_view token()
    {
        const auto end = m_text.find(',');
        const auto value = m_text.substr(0, end);
        m_done = end == std::string_view::npos;
        m_text.remove_prefix(m_done ? m_text.size() : end + 1);
        return value;
    }

    /// @brief 名前はバイト長で区切り、空白やコンマ、等号を含む名前も変換せずに保持する
    bool name(std::string &a_name)
    {
        const auto separator = m_text.find(':');
        std::size_t length = 0;
        if (separator == std::string_view::npos || !text::parse_number(m_text.substr(0, separator), length))
        {
            return false;
        }
        m_text.remove_prefix(separator + 1);
        if (length >= m_text.size() || m_text[length] != ',')
        {
            return false;
        }
        a_name = m_text.substr(0, length);
        m_text.remove_prefix(length + 1);
        return true;
    }

    /// @brief Locale の小数点や型の縮小に依存しない
    template <typename T>
    bool number(T &a_value)
    {
        return text::parse_number(token(), a_value);
    }

    /// @brief 許可しない値を true として復元しない
    bool flag(bool &a_value)
    {
        const auto field = token();
        a_value = field == "1";
        return a_value || field == "0";
    }

    /// @brief ファイル内の個数から過大なメモリを確保しない
    template <typename T>
    bool count(std::vector<T> &a_values, std::size_t a_maximum)
    {
        std::size_t size = 0;
        if (!number(size) || size > a_maximum)
        {
            return false;
        }
        a_values.resize(size);
        return true;
    }

    std::string_view m_text;
    bool m_done = false;
};
} // namespace

Result<AnimationController> parse_animation_controller(std::string_view a_text)
{
    using R = Result<AnimationController>;
    try
    {
        if (a_text.size() > k_maxAnimationControllerBytes || !is_valid_utf8_text(a_text))
        {
            return R::failure({ErrorCategory::InvalidArgument, "AnimationController.text"});
        }
        text::Lines lines(a_text);
        const auto line = lines.next();
        AnimationController controller;
        if (!line || lines.next() || !Reader(line->text).read(controller) || !is_valid_animation_controller(controller))
        {
            return R::failure({ErrorCategory::InvalidArgument, "AnimationController.definition"});
        }
        return R::success(std::move(controller));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "AnimationController.allocation"});
    }
}

Result<std::string> serialize_animation_controller(const AnimationController &a_controller)
{
    using R = Result<std::string>;
    try
    {
        if (!is_valid_animation_controller(a_controller))
        {
            return R::failure({ErrorCategory::InvalidArgument, "AnimationController.definition"});
        }
        std::string output(k_header);
        output += a_controller.id;
        const auto number = [&](auto a_value)
        {
            // double の最短往復表記を含めた数値だけを格納する
            char buffer[64];
            const auto end = std::to_chars(buffer, buffer + sizeof(buffer), a_value).ptr;
            output += ',';
            output.append(buffer, end);
        };
        const auto name = [&](const std::string &a_name)
        {
            number(a_name.size());
            output += ':';
            output += a_name;
        };
        name(a_controller.name);
        number(a_controller.entry);
        number(a_controller.parameters.size());
        for (const auto &parameter : a_controller.parameters)
        {
            name(parameter.name);
            number(static_cast<std::uint8_t>(parameter.kind));
            number(parameter.initial);
        }
        number(a_controller.states.size());
        for (const auto &state : a_controller.states)
        {
            name(state.name);
            number(state.clip);
            number(state.speed);
            number(state.isLooping ? 1 : 0);
            number(state.xParameter);
            number(state.yParameter);
            number(state.points.size());
            for (const auto &point : state.points)
            {
                number(point.clip);
                number(point.x);
                number(point.y);
            }
        }
        number(a_controller.transitions.size());
        for (const auto &edge : a_controller.transitions)
        {
            number(edge.from);
            number(edge.to);
            number(edge.seconds);
            number(edge.priority);
            number(edge.canInterrupt ? 1 : 0);
            number(edge.exitTime);
            number(edge.conditions.size());
            for (const auto &condition : edge.conditions)
            {
                number(condition.parameter);
                number(static_cast<std::uint8_t>(condition.comparison));
                number(condition.value);
            }
        }
        if (output.size() > k_maxAnimationControllerBytes || !is_valid_utf8_text(output))
        {
            return R::failure({ErrorCategory::InvalidArgument, "AnimationController.text"});
        }
        return R::success(std::move(output));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "AnimationController.allocation"});
    }
}
} // namespace cue
