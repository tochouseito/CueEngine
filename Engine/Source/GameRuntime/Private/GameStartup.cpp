#include <GameRuntime/GameStartup.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <limits>
#include <string>
#include <utility>

#include <Assets/AssetPack.h>
#include <Foundation/DisplaySettingsFormat.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Platform/FileSystem.h>
#include <Project/InputSettings.h>
#include <RenderData/ScenePostProcessFormat.h>

namespace cue
{
namespace
{
constexpr std::size_t k_maxConfigBytes = 64 * 1024;
constexpr std::array<std::string_view, 23> k_configKeys{
    "formatVersion", "projectId",    "gameTarget",  "applicationName", "platform",     "architecture",
    "configuration", "windowTitle", "windowWidth", "windowHeight", "targetFramesPerSecond",
    "startupScene", "startupSceneAssetId", "streamingMaxQueued", "streamingCpuCacheMiB", "streamingGpuTextureMiB",
    "lightingMode", "useScreenEdgeLod", "useBillboardLod", "vignette", "postProcess", "display", "sceneResources"};
constexpr std::size_t k_mib = 1024 * 1024;
constexpr std::array<std::string_view, 7> k_packageKeys{
    "formatVersion", "projectId", "gameTarget", "applicationName", "platform", "architecture", "configuration"};

/// @brief 構文と配布状態の失敗を呼出側が報告できる分類へ揃える
Error invalid(const char *a_operation)
{
    return {ErrorCategory::InvalidArgument, a_operation};
}
/// @brief 行末と区切りの空白だけを除去する。値内部の引用符や Escape は解釈しない
std::string_view trim(std::string_view a_value) noexcept
{
    const auto first = a_value.find_first_not_of(" \t\r");
    return first == std::string_view::npos ? std::string_view{}
                                           : a_value.substr(first, a_value.find_last_not_of(" \t\r") - first + 1);
}
/// @brief Runtime の識別子を Path / Command として扱わず、移植可能な単一 token として保持する
bool valid_identifier(std::string_view a_value) noexcept
{
    return !a_value.empty() && a_value.size() <= 128 &&
           std::all_of(a_value.begin(), a_value.end(),
                       [](unsigned char a_char)
                       {
                           return (a_char >= 'A' && a_char <= 'Z') || (a_char >= 'a' && a_char <= 'z') ||
                                  (a_char >= '0' && a_char <= '9') || a_char == '_' || a_char == '-';
                       });
}
/// @brief Key を所有値へ読み、末尾の版別 Key 以外はすべて必須とする
template <std::size_t Count>
Result<std::array<std::string, Count>> parse_values(std::string_view a_text,
                                                    const std::array<std::string_view, Count> &a_keys,
                                                    std::size_t a_requiredCount = Count)
{
    using ParseResult = Result<std::array<std::string, Count>>;
    if (a_text.empty() || a_text.size() > k_maxConfigBytes || !is_valid_utf8_text(a_text))
    {
        return ParseResult::failure(invalid("GameStartup.text"));
    }
    if (a_text.starts_with("\xef\xbb\xbf"))
        a_text.remove_prefix(3);
    std::array<std::string, Count> values{};
    for (std::size_t offset = 0; offset < a_text.size();)
    {
        const auto newline = a_text.find('\n', offset);
        const auto end = newline == std::string_view::npos ? a_text.size() : newline;
        const auto line = trim(a_text.substr(offset, end - offset));
        offset = end == a_text.size() ? end : end + 1;
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        const auto separator = line.find('=');
        if (separator == std::string_view::npos)
        {
            return ParseResult::failure(invalid("GameStartup.syntax"));
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        const auto found = std::find(a_keys.begin(), a_keys.end(), key);
        if (found == a_keys.end() || value.empty())
        {
            return ParseResult::failure(invalid("GameStartup.unknown_or_empty_key"));
        }
        const auto index = static_cast<std::size_t>(found - a_keys.begin());
        if (!values[index].empty())
        {
            return ParseResult::failure(invalid("GameStartup.duplicate_key"));
        }
        values[index] = value;
    }
    if (std::any_of(values.begin(), values.begin() + a_requiredCount,
                    [](const auto &a_value) { return a_value.empty(); }))
        return ParseResult::failure(invalid("GameStartup.missing_key"));
    return ParseResult::success(std::move(values));
}
/// @brief 数値を Locale に依存せず読み、余剰文字と表現範囲外を拒否する
Result<std::uint32_t> parse_number(std::string_view a_text, std::uint32_t a_limit, bool a_allowZero)
{
    std::uint32_t value = 0;
    const auto parsed = std::from_chars(a_text.data(), a_text.data() + a_text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != a_text.data() + a_text.size() || value > a_limit ||
        (!a_allowZero && value == 0))
        return Result<std::uint32_t>::failure(invalid("GameStartup.number"));
    return Result<std::uint32_t>::success(value);
}
/// @brief 完成 Marker・設定・収録データの親も含め、Package 内の Link 参照を拒否する
Result<void> validate_file(IFileSystem &a_files, const Path &a_root, const Path &a_file,
                           const char *a_incomplete = "GameStartup.incomplete_package")
{
    std::string prefix = a_root.utf8();
    if (!prefix.ends_with('/'))
    {
        prefix += '/';
    }
    if (!a_file.utf8().starts_with(prefix))
    {
        return Result<void>::failure(invalid("GameStartup.path_outside_package"));
    }
    const std::string_view text(a_file.utf8());
    for (std::size_t offset = prefix.size();;)
    {
        const auto separator = text.find('/', offset);
        auto path = Path::create(separator == std::string_view::npos ? text : text.substr(0, separator));
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        auto info = a_files.stat(*path.try_value());
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        const auto expected = separator == std::string_view::npos ? FileType::Regular : FileType::Directory;
        if (!*info.try_value() || (**info.try_value()).type != expected)
        {
            return Result<void>::failure(invalid(a_incomplete));
        }
        if (separator == std::string_view::npos)
        {
            return Result<void>::success();
        }
        offset = separator + 1;
    }
}
/// @brief 検証済みの小さい File だけを読み、借用 Buffer を所有文字列へ複写する
Result<std::string> read_text(IFileSystem &a_files, const Path &a_root, const Path &a_file)
{
    auto valid = validate_file(a_files, a_root, a_file);
    if (!valid.has_value())
    {
        return Result<std::string>::failure(*valid.try_error());
    }
    auto bytes = a_files.read_all(a_file, k_maxConfigBytes);
    if (!bytes.has_value())
    {
        return Result<std::string>::failure(*bytes.try_error());
    }
    const auto &data = *bytes.try_value();
    return Result<std::string>::success(
        std::string(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()));
}
} // namespace

Result<GameStartupConfig> parse_game_startup(std::string_view a_text)
{
    try
    {
        auto parsed = parse_values(a_text, k_configKeys, 11);
        if (!parsed.has_value())
        {
            return Result<GameStartupConfig>::failure(*parsed.try_error());
        }
        const auto &values = *parsed.try_value();
        const bool isLegacy = values[0] == "1";
        if ((!isLegacy && values[0] != "2") || !is_valid_uuid_text(values[1]))
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.version_or_identity"));
        }
        for (const auto index : {2u, 3u, 4u, 5u})
            if (!valid_identifier(values[index]))
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.identifier"));
            }
        if (values[6] != "Debug" && values[6] != "Development" && values[6] != "Release")
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.configuration"));
        }
        // 同じ設定で Path と Asset ID の両方を指定すると、起動 Scene が曖昧になる
        Path scenePath;
        if (isLegacy)
        {
            auto scene = Path::create(values[11]);
            if (!values[12].empty() || !scene.has_value() || scene.try_value()->is_absolute() ||
                !scene.try_value()->utf8().starts_with("Content/") || scene.try_value()->extension() != ".cuescene" ||
                values[11].find(':') != std::string::npos)
                return Result<GameStartupConfig>::failure(invalid("GameStartup.scene_path"));
            scenePath = scene.take_value();
        }
        else if (!values[11].empty() || !is_valid_uuid_text(values[12]))
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.scene_asset_id"));
        }
        if (values[7].size() > 256 || std::any_of(values[7].begin(), values[7].end(),
                                                  [](unsigned char a_char) { return a_char < 32 || a_char == 127; }))
            return Result<GameStartupConfig>::failure(invalid("GameStartup.window_title"));
        auto width = parse_number(values[8], 16384, false);
        auto height = parse_number(values[9], 16384, false);
        auto fps = parse_number(values[10], 10000, true);
        if (!width.has_value() || !height.has_value() || !fps.has_value())
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.window_or_fps"));
        }
        GameStartupConfig config{values[1], values[2], values[3], values[4], values[5], values[6],
                                 std::move(scenePath), values[7], *width.try_value(), *height.try_value(),
                                 *fps.try_value(), values[12]};
        config.display = {config.windowWidth, config.windowHeight, config.targetFramesPerSecond};
        if (!values[21].empty())
        {
            const auto display = parse_display_settings(values[21]);
            if (!display || display->width != config.windowWidth || display->height != config.windowHeight ||
                display->maxFps != config.targetFramesPerSecond)
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.display"));
            }
            config.display = *display;
        }
        // 旧設定は既定値を使い、0 MiB は保持を無効にする明示指定として扱う
        if (!values[13].empty())
        {
            const auto queued = parse_number(values[13], 4096, false);
            if (!queued.has_value())
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.streamingMaxQueued"));
            }
            config.streamingMaxQueued = *queued.try_value();
        }
        if (!values[14].empty())
        {
            constexpr auto k_maxCpuMiB = static_cast<std::uint32_t>(
                (std::min)((std::numeric_limits<std::size_t>::max)() / k_mib, std::size_t{65536}));
            const auto cpu = parse_number(values[14], k_maxCpuMiB, true);
            if (!cpu.has_value())
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.streamingCpuCacheMiB"));
            }
            config.streamingCpuCacheBytes = k_mib * *cpu.try_value();
        }
        if (!values[15].empty())
        {
            const auto gpu = parse_number(values[15], 65536, true);
            if (!gpu.has_value())
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.streamingGpuTextureMiB"));
            }
            config.streamingGpuTextureBytes = static_cast<std::uint64_t>(k_mib) * *gpu.try_value();
        }
        if (!values[16].empty())
        {
            const auto mode = parse_scene_lighting_mode(values[16]);
            if (!mode)
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.lighting_mode"));
            }
            config.lightingMode = *mode;
        }
        const auto &screenEdge = values[17];
        const auto &billboard = values[18];
        const auto &vignette = values[19];
        if ((!screenEdge.empty() && screenEdge != "true" && screenEdge != "false") ||
            (!billboard.empty() && billboard != "true" && billboard != "false"))
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.lod_options"));
        }
        config.useScreenEdgeLod = screenEdge == "true";
        config.useBillboardLod = billboard == "true";
        if (!vignette.empty() && vignette != "true" && vignette != "false")
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.vignette"));
        }
        config.isVignetteEnabled = vignette == "true";
        if (!values[20].empty())
        {
            const auto settings = parse_scene_post_process(values[20]);
            if (!settings)
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.post_process"));
            }
            config.postProcess = *settings;
        }
        if (!values[22].empty())
        {
            const auto resources = parse_scene_resources(values[22]);
            if (!resources)
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.scene_resources"));
            }
            config.sceneResources = *resources;
        }
        return Result<GameStartupConfig>::success(std::move(config));
    }
    catch (...)
    {
        return Result<GameStartupConfig>::failure({ErrorCategory::PlatformFailure, "GameStartup.parse.exception"});
    }
}

Result<GameStartupConfig> load_game_startup(IFileSystem &a_files, const Path &a_executableDirectory)
{
    try
    {
        if (!a_executableDirectory.is_absolute())
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.absolute_directory_required"));
        }
        auto marker = a_executableDirectory.join("GamePackage.cuepackage");
        auto startup = a_executableDirectory.join("GameStartup.cueapp");
        if (!marker.has_value() || !startup.has_value())
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.package_path"));
        }
        // コピー中 / 不完全な配置は、起動設定を読む前に完成 Marker の欠損で拒否する
        auto packageText = read_text(a_files, a_executableDirectory, *marker.try_value());
        if (!packageText.has_value())
        {
            return Result<GameStartupConfig>::failure(*packageText.try_error());
        }
        auto package = parse_values(*packageText.try_value(), k_packageKeys);
        if (!package.has_value())
        {
            return Result<GameStartupConfig>::failure(*package.try_error());
        }
        auto configText = read_text(a_files, a_executableDirectory, *startup.try_value());
        if (!configText.has_value())
        {
            return Result<GameStartupConfig>::failure(*configText.try_error());
        }
        auto config = parse_game_startup(*configText.try_value());
        if (!config.has_value())
        {
            return config;
        }
        const auto &value = *config.try_value();
        const std::array<std::string_view, 7> expected{"1",
                                                       value.projectId,
                                                       value.gameTarget,
                                                       value.applicationName,
                                                       value.platform,
                                                       value.architecture,
                                                       value.configuration};
        for (std::size_t index = 0; index < expected.size(); ++index)
            if ((*package.try_value())[index] != expected[index])
            {
                return Result<GameStartupConfig>::failure(invalid("GameStartup.package_identity_mismatch"));
            }
        const bool isPacked = !value.startupSceneAssetId.empty();
        auto content = isPacked ? a_executableDirectory.join(k_gameAssetPack)
                                : a_executableDirectory.join(value.startupScene);
        if (!content.has_value())
        {
            return Result<GameStartupConfig>::failure(*content.try_error());
        }
        auto valid = validate_file(a_files, a_executableDirectory, *content.try_value(),
                                   isPacked ? "GameStartup.asset_pack_missing" : "GameStartup.incomplete_package");
        if (!valid.has_value())
        {
            return Result<GameStartupConfig>::failure(*valid.try_error());
        }
        // 検証中の Marker 変化を拒否する。同一識別の実行中再配布は別途非対応とする
        auto latest = read_text(a_files, a_executableDirectory, *marker.try_value());
        if (!latest.has_value())
        {
            return Result<GameStartupConfig>::failure(*latest.try_error());
        }
        if (*latest.try_value() != *packageText.try_value())
        {
            return Result<GameStartupConfig>::failure(invalid("GameStartup.package_changed"));
        }
        return config;
    }
    catch (...)
    {
        return Result<GameStartupConfig>::failure({ErrorCategory::PlatformFailure, "GameStartup.load.exception"});
    }
}
Result<InputActionMap> load_game_input_actions(IFileSystem &a_files, const Path &a_directory)
{
    auto path = a_directory.join(k_inputSettingsFile);
    if (!path.has_value())
    {
        return Result<InputActionMap>::failure(*path.try_error());
    }
    auto settings = load_input_settings(a_files, *path.try_value());
    if (!settings.has_value())
    {
        return Result<InputActionMap>::failure(*settings.try_error());
    }
    return make_input_action_map(*settings.try_value());
}
} // namespace cue
