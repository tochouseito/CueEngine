#include <ProjectBuild/GameAppSettings.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>
#include <Project/Project.h>

namespace cue
{
namespace
{
// CueGameProject.cmake と共有する形式。UTF-8 の本文は Generator Expression として評価しない
constexpr std::string_view k_fileName = "AppBuildSettings.cueappsettings";
constexpr std::string_view k_versionKey = "formatVersion=";
constexpr std::string_view k_titleKey = "windowTitle=";
constexpr std::string_view k_executableKey = "executableName=";
constexpr std::string_view k_gpuTextureBudgetKey = "streamingGpuTextureMiB=";
constexpr std::string_view k_lightingModeKey = "lightingMode=";
constexpr std::string_view k_screenEdgeLodKey = "useScreenEdgeLod=";
constexpr std::string_view k_billboardLodKey = "useBillboardLod=";
constexpr std::string_view k_vignetteKey = "vignette=";
constexpr std::size_t k_maxFileBytes = 1024;

/// @brief 行単位の設定で往復でき、起動設定の読み取りで前後が欠落しない文字列に限定する
bool valid_text(std::string_view a_text, std::size_t a_limit) noexcept
{
    return a_text.size() <= a_limit && !a_text.starts_with(' ') && !a_text.ends_with(' ') &&
           is_valid_utf8_text(a_text) &&
           std::none_of(a_text.begin(), a_text.end(), [](unsigned char a_byte) { return a_byte < 32 || a_byte == 127; });
}

/// @brief 拡張子付きでも Windows に Device とみなされる先頭要素を拒否する
bool is_device_name(std::string_view a_name)
{
    auto base = a_name.substr(0, a_name.find('.'));
    base = base.substr(0, base.find_last_not_of(' ') + 1);
    std::string lower(base);
    std::ranges::transform(lower, lower.begin(), [](char a_character)
    {
        return a_character >= 'A' && a_character <= 'Z' ? static_cast<char>(a_character + ('a' - 'A'))
                                                       : a_character;
    });
    if (lower == "con" || lower == "prn" || lower == "aux" || lower == "nul")
    {
        return true;
    }
    if (!lower.starts_with("com") && !lower.starts_with("lpt"))
    {
        return false;
    }
    const auto number = std::string_view(lower).substr(3);
    return (number.size() == 1 && number.front() >= '1' && number.front() <= '9') ||
           number == "¹" || number == "²" || number == "³";
}

/// @brief 固定順の設定を改行まで読み込む。Git による CRLF 変換も受け付ける
std::optional<std::string_view> read_line(std::string_view &a_text, std::string_view a_prefix) noexcept
{
    const auto end = a_text.find('\n');
    if (end == std::string_view::npos)
    {
        return {};
    }
    auto line = a_text.substr(0, end);
    a_text.remove_prefix(end + 1);
    if (line.ends_with('\r'))
    {
        line.remove_suffix(1);
    }
    return line.starts_with(a_prefix) ? std::optional{line.substr(a_prefix.size())} : std::nullopt;
}
} // namespace

Result<void> validate_game_app_settings(const GameAppSettings &a_settings)
{
    if (!valid_text(a_settings.windowTitle, k_maxGameAppWindowTitleBytes))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameAppSettings.window_title"});
    }
    const auto &name = a_settings.executableName;
    if (!valid_text(name, k_maxGameAppExecutableNameBytes) || name.ends_with('.') ||
        name.find_first_of("<>:\"/\\|?*;$%[]") != std::string::npos || is_device_name(name))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameAppSettings.executable_name"});
    }
    if (a_settings.gpuTextureBudgetMiB > k_maxGameAppGpuTextureMiB)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameAppSettings.gpu_texture_budget"});
    }
    if (scene_lighting_mode_token(a_settings.lightingMode).empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameAppSettings.lighting_mode"});
    }
    return Result<void>::success();
}

Result<GameAppSettings> load_game_app_settings(IFileSystem &a_files, const Project &a_project)
{
    using SettingsResult = Result<GameAppSettings>;
    auto path = a_project.root().join(k_fileName);
    if (!path.has_value())
        return SettingsResult::failure(*path.try_error());
    auto info = a_files.stat(*path.try_value());
    if (!info.has_value())
        return SettingsResult::failure(*info.try_error());
    if (!*info.try_value())
        return SettingsResult::success(GameAppSettings{});
    if ((*info.try_value())->type != FileType::Regular)
        return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.path_type"});
    auto read = a_files.read_all(*path.try_value(), k_maxFileBytes);
    if (!read.has_value())
        return SettingsResult::failure(*read.try_error());
    const auto &bytes = *read.try_value();
    std::string_view text(bytes.empty() ? "" : reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const auto version = read_line(text, k_versionKey);
    const auto title = read_line(text, k_titleKey);
    const auto name = read_line(text, k_executableKey);
    if (!version || !title || !name ||
        (*version != "1" && *version != "2" && *version != "3" && *version != "4" && *version != "5"))
    {
        return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.format"});
    }
    GameAppSettings settings{std::string(*title), std::string(*name)};
    if (*version != "1")
    {
        const auto budget = read_line(text, k_gpuTextureBudgetKey);
        if (!budget || budget->empty() || (budget->size() > 1 && budget->front() == '0'))
        {
            return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.gpu_texture_budget"});
        }
        const auto *begin = budget->data();
        const auto *end = begin + budget->size();
        const auto [parsed, error] = std::from_chars(begin, end, settings.gpuTextureBudgetMiB);
        if (error != std::errc{} || parsed != end)
        {
            return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.gpu_texture_budget"});
        }
    }
    if (*version == "3" || *version == "4" || *version == "5")
    {
        const auto mode = parse_scene_lighting_mode(read_line(text, k_lightingModeKey).value_or(std::string_view{}));
        if (!mode)
        {
            return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.lighting_mode"});
        }
        settings.lightingMode = *mode;
    }
    if (*version == "4" || *version == "5")
    {
        const auto screenEdge = read_line(text, k_screenEdgeLodKey);
        const auto billboard = read_line(text, k_billboardLodKey);
        if ((screenEdge != "true" && screenEdge != "false") || (billboard != "true" && billboard != "false"))
        {
            return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.lod_options"});
        }
        settings.useScreenEdgeLod = screenEdge == "true";
        settings.useBillboardLod = billboard == "true";
    }
    if (*version == "5")
    {
        const auto vignette = read_line(text, k_vignetteKey);
        if (vignette != "true" && vignette != "false")
        {
            return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.vignette"});
        }
        settings.isVignetteEnabled = vignette == "true";
    }
    if (!text.empty())
    {
        return SettingsResult::failure({ErrorCategory::InvalidArgument, "GameAppSettings.format"});
    }
    auto valid = validate_game_app_settings(settings);
    return valid.has_value() ? SettingsResult::success(std::move(settings)) : SettingsResult::failure(*valid.try_error());
}

Result<void> save_game_app_settings(IFileSystem &a_files, const Project &a_project, const GameAppSettings &a_settings)
{
    auto validated = validate_game_app_settings(a_settings);
    if (!validated.has_value())
        return validated;
    auto path = a_project.root().join(k_fileName);
    if (!path.has_value())
        return Result<void>::failure(*path.try_error());
    auto info = a_files.stat(*path.try_value());
    if (!info.has_value())
        return Result<void>::failure(*info.try_error());
    if (*info.try_value() && (*info.try_value())->type != FileType::Regular)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameAppSettings.path_type"});
    // 新しい設定を使わない Project は、既存の設定値に応じて旧 Editor が読める形式で保存する
    const bool hasCustomBudget = a_settings.gpuTextureBudgetMiB != k_defaultGameAppGpuTextureMiB;
    const bool hasCustomLighting = a_settings.lightingMode != SceneLightingMode::Forward;
    const bool writesLodOptions = a_settings.useScreenEdgeLod || a_settings.useBillboardLod ||
                                  a_settings.isVignetteEnabled;
    std::string text(k_versionKey);
    const char *version = hasCustomBudget ? "2" : "1";
    if (hasCustomLighting)
    {
        version = "3";
    }
    if (writesLodOptions)
    {
        version = "4";
    }
    if (a_settings.isVignetteEnabled)
    {
        version = "5";
    }
    text.append(version);
    text.append("\n").append(k_titleKey).append(a_settings.windowTitle);
    text.append("\n").append(k_executableKey).append(a_settings.executableName).append("\n");
    if (hasCustomBudget || hasCustomLighting || writesLodOptions)
    {
        text.append(k_gpuTextureBudgetKey).append(std::to_string(a_settings.gpuTextureBudgetMiB)).append("\n");
    }
    if (hasCustomLighting || writesLodOptions)
    {
        text.append(k_lightingModeKey).append(scene_lighting_mode_token(a_settings.lightingMode)).append("\n");
    }
    if (writesLodOptions)
    {
        text.append(k_screenEdgeLodKey).append(a_settings.useScreenEdgeLod ? "true\n" : "false\n");
        text.append(k_billboardLodKey).append(a_settings.useBillboardLod ? "true\n" : "false\n");
    }
    if (a_settings.isVignetteEnabled)
    {
        text.append(k_vignetteKey).append("true\n");
    }
    auto saved = a_files.replace_file(*path.try_value(), std::as_bytes(std::span(text.data(), text.size())));
    return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
}
} // namespace cue
