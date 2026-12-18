#include <Project/InputSettings.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <new>
#include <utility>

#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>

namespace cue
{
namespace
{
constexpr std::size_t k_maxInputSettingsBytes = 1024 * 1024;
constexpr std::string_view k_header = "formatVersion=1";
constexpr auto k_keyNames = std::to_array<std::string_view>({
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U",
    "V", "W", "X", "Y", "Z", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "Space", "Enter", "Tab",
    "Escape", "Backspace", "Left", "Right", "Up", "Down", "Insert", "Delete", "Home", "End", "PageUp", "PageDown",
    "LeftShift", "RightShift", "LeftControl", "RightControl", "LeftAlt", "RightAlt", "LeftSuper", "RightSuper",
    "CapsLock", "NumLock", "ScrollLock", "PrintScreen", "Pause", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8",
    "F9", "F10", "F11", "F12", "F13", "F14", "F15", "F16", "F17", "F18", "F19", "F20", "F21", "F22", "F23", "F24",
    "Numpad0", "Numpad1", "Numpad2", "Numpad3", "Numpad4", "Numpad5", "Numpad6", "Numpad7", "Numpad8", "Numpad9",
    "NumpadAdd", "NumpadSubtract", "NumpadMultiply", "NumpadDivide", "NumpadDecimal", "NumpadEnter",
    "Semicolon", "Equal", "Comma", "Minus", "Period", "Slash", "Grave", "LeftBracket", "Backslash", "RightBracket",
    "Apostrophe",
});
constexpr auto k_buttonNames = std::to_array<std::string_view>({"MouseLeft", "MouseRight", "MouseMiddle", "MouseX1",
                                                              "MouseX2"});
constexpr auto k_axisNames = std::to_array<std::string_view>(
    {"MouseDeltaX", "MouseDeltaY", "MouseWheelX", "MouseWheelY"});
constexpr auto k_padNames = std::to_array<std::string_view>({
    "A", "B", "X", "Y", "Up", "Down", "Left", "Right", "L1", "R1", "L3", "R3", "Start", "Back", "L2", "R2",
    "Left Stick X", "Left Stick Y", "Right Stick X", "Right Stick Y", "Left Trigger", "Right Trigger",
});
static_assert(k_keyNames.size() == static_cast<std::size_t>(GameKey::Count));
static_assert(k_buttonNames.size() == static_cast<std::size_t>(GameMouseButton::Count));
static_assert(k_axisNames.size() == static_cast<std::size_t>(GameMouseAxis::Count));
static_assert(k_padNames.size() == static_cast<std::size_t>(GamepadControlCode::Count));

// 設定 File と Editor で安定した名前を共有する。各文字列の保存先は Engine の寿命まで有効
constexpr auto k_gamepadNames = []
{
    std::array<std::array<char, 24>, k_gamepadCount * k_padNames.size()> names{};
    for (std::size_t slot = 0; slot < k_gamepadCount; ++slot)
    {
        for (std::size_t index = 0; index < k_padNames.size(); ++index)
        {
            auto &name = names[slot * k_padNames.size() + index];
            name = {'P', 'a', 'd', static_cast<char>('1' + slot), ' '};
            std::ranges::copy(k_padNames[index], name.begin() + 5);
        }
    }
    return names;
}();

constexpr auto k_controls = []
{
    constexpr auto k_gamepadOffset = k_keyNames.size() + k_buttonNames.size() + k_axisNames.size();
    std::array<InputControlChoice, k_gamepadOffset + k_gamepadNames.size()> choices{};
    for (std::size_t index = 0; index < k_keyNames.size(); ++index)
    {
        choices[index] = {static_cast<GameKey>(index), k_keyNames[index]};
    }
    for (std::size_t index = 0; index < k_buttonNames.size(); ++index)
    {
        choices[k_keyNames.size() + index] = {static_cast<GameMouseButton>(index), k_buttonNames[index]};
    }
    for (std::size_t index = 0; index < k_axisNames.size(); ++index)
    {
        choices[k_keyNames.size() + k_buttonNames.size() + index] = {static_cast<GameMouseAxis>(index),
                                                                    k_axisNames[index]};
    }
    for (std::size_t index = 0; index < k_gamepadNames.size(); ++index)
    {
        const auto slot = static_cast<std::uint8_t>(index / k_padNames.size());
        const auto code = static_cast<GamepadControlCode>(index % k_padNames.size());
        choices[k_gamepadOffset + index] = {GamepadBinding{slot, code}, k_gamepadNames[index].data()};
    }
    return choices;
}();

/// @brief 人が編集できる余白を除く。File の CRLF も同じ規則で扱う
std::string_view trim(std::string_view a_value)
{
    const auto first = a_value.find_first_not_of(" \t\r");
    return first == std::string_view::npos ? std::string_view{}
                                           : a_value.substr(first, a_value.find_last_not_of(" \t\r") - first + 1);
}

/// @brief Action 名を UTF-8 の一行に限定し、設定構文の区切りとの衝突を防ぐ
bool is_valid_name(std::string_view a_name)
{
    return !a_name.empty() && a_name.size() <= 128 && trim(a_name) == a_name && !a_name.starts_with('#') &&
           a_name.find('=') == std::string_view::npos && is_valid_utf8_text(a_name) &&
           std::ranges::none_of(a_name, [](unsigned char a_character) { return a_character < 32 || a_character == 127; });
}

/// @brief OS の Locale に左右されない数値を読み、余分な文字を拒否する
bool parse_number(std::string_view a_text, float &a_value)
{
    a_text = trim(a_text);
    if (a_text.empty())
    {
        return false;
    }
    const auto *end = a_text.data() + a_text.size();
    const auto parsed = std::from_chars(a_text.data(), end, a_value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief 物理入力名と XY 寄与を既存の ActionMap の値へ変換する
Result<InputActionBinding> parse_binding(std::string_view a_text)
{
    const auto first = a_text.find(',');
    const auto second = first == std::string_view::npos ? first : a_text.find(',', first + 1);
    const auto name = trim(a_text.substr(0, first));
    const auto choice = std::ranges::find(k_controls, name, &InputControlChoice::name);
    InputActionBinding binding;
    if (second == std::string_view::npos || choice == k_controls.end() ||
        !parse_number(a_text.substr(first + 1, second - first - 1), binding.contribution.x) ||
        !parse_number(a_text.substr(second + 1), binding.contribution.y))
    {
        return Result<InputActionBinding>::failure({ErrorCategory::InvalidArgument, "InputSettings.binding"});
    }
    binding.control = choice->control;
    return Result<InputActionBinding>::success(binding);
}

/// @brief 保存時の有効な float を丸め直さず、Locale 非依存のテキストへ追加する
void append_number(std::string &a_text, float a_value)
{
    std::array<char, 64> buffer{};
    const auto serialized = std::to_chars(buffer.data(), buffer.data() + buffer.size(), a_value);
    a_text.append(buffer.data(), serialized.ptr);
}

/// @brief 順序を保持して設定を読み、途中の結果は外へ公開しない
Result<inputSettings> parse_settings(std::string_view a_text)
{
    using settingsResult = Result<inputSettings>;
    if (!is_valid_utf8_text(a_text))
    {
        return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.utf8"});
    }
    if (a_text.starts_with("\xef\xbb\xbf"))
    {
        a_text.remove_prefix(3);
    }
    inputSettings settings;
    bool hasVersion = false;
    while (!a_text.empty())
    {
        const auto end = a_text.find('\n');
        const auto line = trim(a_text.substr(0, end));
        a_text.remove_prefix(end == std::string_view::npos ? a_text.size() : end + 1);
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        if (!hasVersion)
        {
            if (line != k_header)
            {
                return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.formatVersion"});
            }
            hasVersion = true;
            continue;
        }
        const auto separator = line.find('=');
        const auto name = trim(line.substr(0, separator));
        if (separator == std::string_view::npos || !is_valid_name(name))
        {
            return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.action"});
        }
        const auto fields = trim(line.substr(separator + 1));
        auto action = std::ranges::find_if(settings, [&](const auto &a_action) { return a_action.name == name; });
        if (action == settings.end())
        {
            if (settings.size() == k_maxInputActions)
            {
                return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.action_limit"});
            }
            settings.push_back({std::string(name), {}});
            action = settings.end() - 1;
        }
        else if (fields.empty() || action->bindings.empty())
        {
            return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.mixed_empty_action"});
        }
        if (fields.empty())
        {
            continue;
        }
        if (action->bindings.size() == k_maxInputBindingsPerAction)
        {
            return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.binding_limit"});
        }
        auto binding = parse_binding(fields);
        if (!binding.has_value())
        {
            return settingsResult::failure(*binding.try_error());
        }
        action->bindings.push_back(binding.take_value());
    }
    if (!hasVersion)
    {
        return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.formatVersion"});
    }
    auto validated = make_input_action_map(settings);
    if (!validated.has_value())
    {
        return settingsResult::failure(*validated.try_error());
    }
    return settingsResult::success(std::move(settings));
}
} // namespace

std::span<const InputControlChoice> input_control_choices() noexcept
{
    return k_controls;
}

std::string_view input_control_name(const inputActionControl &a_control) noexcept
{
    const auto choice = std::ranges::find(k_controls, a_control, &InputControlChoice::control);
    return choice == k_controls.end() ? std::string_view{} : choice->name;
}

Result<InputActionMap> make_input_action_map(const inputSettings &a_settings)
{
    using mapResult = Result<InputActionMap>;
    if (a_settings.size() > k_maxInputActions)
    {
        return mapResult::failure({ErrorCategory::InvalidArgument, "InputSettings.action_limit"});
    }
    InputActionMap map;
    for (std::size_t index = 0; index < a_settings.size(); ++index)
    {
        const auto &action = a_settings[index];
        const auto previous = std::span(a_settings).first(index);
        if (!is_valid_name(action.name) || action.bindings.size() > k_maxInputBindingsPerAction ||
            std::ranges::find(previous, action.name, &InputActionDefinition::name) != previous.end())
        {
            return mapResult::failure({ErrorCategory::InvalidArgument, "InputSettings.action"});
        }
        auto applied = map.set_bindings(action.name, action.bindings);
        if (!applied.has_value())
        {
            return mapResult::failure(*applied.try_error());
        }
    }
    return mapResult::success(std::move(map));
}

Result<inputSettings> load_input_settings(IFileSystem &a_files, const Path &a_file)
{
    using settingsResult = Result<inputSettings>;
    try
    {
        auto status = a_files.stat(a_file);
        if (!status.has_value())
        {
            return settingsResult::failure(*status.try_error());
        }
        const auto &entry = *status.try_value();
        if (!entry)
        {
            return settingsResult::success({});
        }
        if (entry->type != FileType::Regular)
        {
            return settingsResult::failure({ErrorCategory::InvalidArgument, "InputSettings.file_type"});
        }
        auto bytes = a_files.read_all(a_file, k_maxInputSettingsBytes);
        if (!bytes.has_value())
        {
            return settingsResult::failure(*bytes.try_error());
        }
        const auto data = std::as_bytes(std::span(*bytes.try_value()));
        return parse_settings(data.empty() ? std::string_view{}
                                           : std::string_view(reinterpret_cast<const char *>(data.data()), data.size()));
    }
    catch (const std::bad_alloc &)
    {
        return settingsResult::failure({ErrorCategory::PlatformFailure, "InputSettings.allocation"});
    }
}

Result<void> save_input_settings(IFileSystem &a_files, const Path &a_file, const inputSettings &a_settings)
{
    try
    {
        auto validated = make_input_action_map(a_settings);
        if (!validated.has_value())
        {
            return Result<void>::failure(*validated.try_error());
        }
        std::string text(k_header);
        text.push_back('\n');
        for (const auto &action : a_settings)
        {
            if (action.bindings.empty())
            {
                text.append(action.name).append("=\n");
            }
            for (const auto &binding : action.bindings)
            {
                text.append(action.name).append("=").append(input_control_name(binding.control)).append(",");
                append_number(text, binding.contribution.x);
                text.push_back(',');
                append_number(text, binding.contribution.y);
                text.push_back('\n');
            }
        }
        if (text.size() > k_maxInputSettingsBytes)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "InputSettings.size"});
        }
        auto saved = a_files.replace_file(a_file, std::as_bytes(std::span(text)));
        return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "InputSettings.allocation"});
    }
}
} // namespace cue
