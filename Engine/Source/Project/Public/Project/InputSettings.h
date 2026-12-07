#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <Script/InputActionMap.h>

namespace cue
{
class IFileSystem;

inline constexpr std::string_view k_inputSettingsFile = "InputSettings.cueinput";
inline constexpr std::size_t k_maxInputActions = 256;
inline constexpr std::size_t k_maxInputBindingsPerAction = 32;

/// @brief プロジェクトの既定入力を保持する。割当順は Runtime の再割当 Slot と対応する
struct InputActionDefinition final
{
    std::string name;
    std::vector<InputActionBinding> bindings;
};

using inputSettings = std::vector<InputActionDefinition>;

/// @brief 保存形式と Editor に共通の物理入力名を定義する
struct InputControlChoice final
{
    inputActionControl control;
    std::string_view name;
};

/// @brief 対応済みの物理入力を静的な一覧として借用する
[[nodiscard]] std::span<const InputControlChoice> input_control_choices() noexcept;
/// @brief 物理入力の永続名を借りる。未対応の値は空を返す
[[nodiscard]] std::string_view input_control_name(const inputActionControl &a_control) noexcept;

/// @brief 入力設定の全項目を検証して Runtime が所有する Map を返す
[[nodiscard]] Result<InputActionMap> make_input_action_map(const inputSettings &a_settings);
/// @brief UTF-8 の設定を全件読み込む。未作成の場合は空の既定設定を返す
[[nodiscard]] Result<inputSettings> load_input_settings(IFileSystem &a_files, const Path &a_file);
/// @brief 全件検証後に設定を置換し、公開前の失敗では以前の設定を保つ
[[nodiscard]] Result<void> save_input_settings(IFileSystem &a_files, const Path &a_file,
                                               const inputSettings &a_settings);
} // namespace cue
