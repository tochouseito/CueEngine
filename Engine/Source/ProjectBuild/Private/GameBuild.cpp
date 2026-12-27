#include <ProjectBuild/GameBuild.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "ArtifactDigest.h"

#include <EditorIde/ScriptSource.h>
#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>
#include <Project/Project.h>

namespace cue
{
namespace
{
constexpr std::string_view k_manifestName = "GameModule.cuebuild";
constexpr std::string_view k_notBuilt = "GameBuild.not_built:";
constexpr std::string_view k_scriptsRequired = "GameBuild.build_scripts_required:";
constexpr std::array<std::string_view, 12> k_keys{
    "formatVersion", "projectId",    "gameTarget",          "configuration",
    "platform",      "architecture", "abiVersion",          "module",
    "staticLibrary", "moduleSha256", "staticLibrarySha256", "scriptInputsSha256"};

/// @brief Manifest の区切りだけを除去し、値へ引用符や Escape を持ち込まない
std::string_view trim(std::string_view a_text) noexcept
{
    const auto first = a_text.find_first_not_of(" \t\r");
    return first == std::string_view::npos ? std::string_view{}
                                           : a_text.substr(first, a_text.find_last_not_of(" \t\r") - first + 1);
}
/// @brief Manifest / File の不一致を Editor が表示・再試行できる Error にする
Error invalid(std::string a_operation)
{
    return {ErrorCategory::InvalidArgument, "GameBuild." + std::move(a_operation)};
}
/// @brief 固定の成果物 Root 以下を歩き、Link の先にある別 Project 成果物を選ばない
Result<void> validate_file(IFileSystem &a_files, const Path &a_root, const Path &a_file)
{
    auto prefix = a_root.utf8();
    if (!prefix.ends_with('/'))
    {
        prefix += '/';
    }
    if (!a_file.utf8().starts_with(prefix))
    {
        return Result<void>::failure(invalid("artifact_outside_project"));
    }
    const std::string_view text = a_file.utf8();
    for (std::size_t offset = prefix.size();;)
    {
        const auto separator = text.find('/', offset);
        const auto part = separator == std::string_view::npos ? text : text.substr(0, separator);
        auto path = Path::create(part);
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        auto info = a_files.stat(*path.try_value());
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        if (!*info.try_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, std::string(k_notBuilt) + a_file.utf8()});
        }
        const auto expected = separator == std::string_view::npos ? FileType::Regular : FileType::Directory;
        if ((**info.try_value()).type != expected)
        {
            return Result<void>::failure(invalid("artifact_kind:" + path.try_value()->utf8()));
        }
        if (separator == std::string_view::npos)
        {
            return Result<void>::success();
        }
        offset = separator + 1;
    }
}

/// @brief 登録表の原文と登録順の C# から、Configure 時と同じ固定長 Hash 列を組み立てる
Result<std::string> script_inputs_digest(IFileSystem &a_files, const Project &a_project)
{
    using DigestResult = Result<std::string>;
    auto catalog = load_script_source_map(a_files, a_project);
    if (!catalog.has_value())
    {
        return DigestResult::failure(*catalog.try_error());
    }
    if (catalog.try_value()->version != 2)
    {
        return DigestResult::failure(invalid("source_map_version"));
    }
    auto mapHash = detail::text_digest(catalog.try_value()->text);
    if (!mapHash.has_value())
    {
        return DigestResult::failure(*mapHash.try_error());
    }
    auto inputs = mapHash.take_value();
    for (const auto &entry : catalog.try_value()->entries)
    {
        auto valid = validate_file(a_files, a_project.source_directory(), entry.source);
        if (!valid.has_value())
        {
            return DigestResult::failure(*valid.try_error());
        }
        auto sourceHash = detail::artifact_digest(a_files, entry.source);
        if (!sourceHash.has_value())
        {
            return DigestResult::failure(*sourceHash.try_error());
        }
        inputs += *sourceHash.try_value();
    }
    return detail::text_digest(inputs);
}

/// @brief 両方のビルド完了後に公開された内容だけを厳密に読む
Result<std::array<std::string, k_keys.size()>> parse_manifest(std::string_view a_text)
{
    using ParseResult = Result<std::array<std::string, k_keys.size()>>;
    if (a_text.empty() || a_text.size() > 4096 || !is_valid_utf8_text(a_text))
    {
        return ParseResult::failure(invalid("manifest_text"));
    }
    std::array<std::string, k_keys.size()> values{};
    for (std::size_t offset = 0; offset < a_text.size();)
    {
        const auto newline = a_text.find('\n', offset);
        const auto end = newline == std::string_view::npos ? a_text.size() : newline;
        const auto line = trim(a_text.substr(offset, end - offset));
        offset = end == a_text.size() ? end : end + 1;
        if (line.empty())
        {
            continue;
        }
        const auto separator = line.find('=');
        if (separator == std::string_view::npos)
        {
            return ParseResult::failure(invalid("manifest_syntax"));
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        const auto found = std::find(k_keys.begin(), k_keys.end(), key);
        if (found == k_keys.end() || value.empty())
        {
            return ParseResult::failure(invalid("manifest_key:" + std::string(key)));
        }
        const auto index = static_cast<std::size_t>(found - k_keys.begin());
        if (!values[index].empty())
        {
            return ParseResult::failure(invalid("manifest_duplicate:" + std::string(key)));
        }
        values[index] = value;
    }
    if (values[0] == "1")
    {
        return ParseResult::failure({ErrorCategory::InvalidState, std::string(k_scriptsRequired) + "legacy_manifest"});
    }
    if (std::any_of(values.begin(), values.end(), [](const auto &a_value) { return a_value.empty(); }))
    {
        return ParseResult::failure(invalid("manifest_missing_key"));
    }
    for (const auto index : {9u, 10u, 11u})
        if (values[index].size() != 64 ||
            !std::all_of(values[index].begin(), values[index].end(), [](unsigned char a_char)
                         { return (a_char >= '0' && a_char <= '9') || (a_char >= 'a' && a_char <= 'f'); }))
            return ParseResult::failure(invalid("manifest_hash"));
    return ParseResult::success(std::move(values));
}

} // namespace

Result<std::string> game_script_inputs(IFileSystem &a_files, const Project &a_project)
{
    try
    {
        return script_inputs_digest(a_files, a_project);
    }
    catch (...)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "GameBuild.script_inputs_exception"});
    }
}

std::vector<GameScriptDiagnostic> game_script_diagnostics(IFileSystem &a_files, const Project &a_project,
                                                          std::string_view a_log)
{
    std::vector<GameScriptDiagnostic> diagnostics;
    auto catalog = load_script_source_map(a_files, a_project);
    if (!catalog.has_value())
        return diagnostics;
    // MSBuild の接頭辞は許すが、相対 Path や名前だけの一致で外部ファイルを開かない
    while (!a_log.empty() && diagnostics.size() < 16)
    {
        const auto end = a_log.find_first_of("\r\n");
        std::string text(a_log.substr(0, end));
        a_log.remove_prefix(end == std::string_view::npos ? a_log.size() : end + 1);
        const auto position = text.find("): error ");
        if (position == std::string::npos || !is_valid_utf8_text(text))
            continue;
        std::replace(text.begin(), text.begin() + position, '\\', '/');
        const auto opening = text.rfind(".cs(", position);
        if (opening == std::string::npos || opening + 4 >= position)
            continue;
        std::uint32_t line = 0;
        const auto *limit = text.data() + position;
        auto parsed = std::from_chars(text.data() + opening + 4, limit, line);
        if (parsed.ec != std::errc{} || !line || line > 0x7fffffffU || parsed.ptr == limit || *parsed.ptr != ',')
            continue;
        std::uint32_t column = 0;
        parsed = std::from_chars(parsed.ptr + 1, limit, column);
        if (parsed.ec != std::errc{} || !column || parsed.ptr != limit)
            continue;
        const auto source = std::string_view(text).substr(0, opening + 3);
        for (const auto &entry : catalog.try_value()->entries)
        {
            if (!source.ends_with(entry.source.utf8()))
                continue;
            const auto offset = source.size() - entry.source.utf8().size();
            if (offset != 0 && source[offset - 1] != ' ' && source[offset - 1] != '\t' && source[offset - 1] != '>')
                continue;
            auto message = text.substr(opening + 3);
            if (std::ranges::none_of(diagnostics, [&](const auto &a_item)
                                     { return a_item.typeId == entry.typeId && a_item.message == message; }))
                diagnostics.push_back({entry.typeId, line, std::move(message)});
            break;
        }
    }
    return diagnostics;
}

bool is_game_script_build_required(const Error &a_error) noexcept
{
    return a_error.operation.starts_with(k_scriptsRequired);
}

bool is_game_build_manifest_missing(const Error &a_error) noexcept
{
    // 診断に含む要求先のファイル名で区別し、検証後にファイルの有無を再問い合わせしない。
    const std::string_view operation = a_error.operation;
    const auto separator = operation.find_last_of('/');
    return a_error.category == ErrorCategory::InvalidState && operation.starts_with(k_notBuilt) &&
           separator != std::string_view::npos && operation.substr(separator + 1) == k_manifestName;
}

Result<Path> game_build_directory(const Project &a_project, const GameBuildTarget &a_target)
{
    auto valid = validate_game_build_target(a_target);
    if (!valid.has_value())
    {
        return Result<Path>::failure(*valid.try_error());
    }
    if (!a_project.descriptor().gameTarget)
    {
        return Result<Path>::failure(invalid("configuration_or_target"));
    }
    return a_project.root().join("Build/" + a_target.platform + '/' + a_target.architecture + '/' +
                                 std::string(game_build_configuration_name(a_target.configuration)));
}

Result<Path> game_build_directory(const Project &a_project, GameBuildConfiguration a_configuration)
{
    auto native = current_native_game_build_target();
    if (!native.has_value())
    {
        return Result<Path>::failure(*native.try_error());
    }
    native.try_value()->configuration = a_configuration;
    return game_build_directory(a_project, *native.try_value());
}

Result<GameBuildArtifacts> load_game_build_artifacts(IFileSystem &a_files, const Project &a_project,
                                                     const GameBuildTarget &a_target)
{
    using ArtifactResult = Result<GameBuildArtifacts>;
    try
    {
        auto directory = game_build_directory(a_project, a_target);
        if (!directory.has_value())
        {
            return ArtifactResult::failure(*directory.try_error());
        }
        auto manifest = directory.try_value()->join(k_manifestName);
        if (!manifest.has_value())
        {
            return ArtifactResult::failure(*manifest.try_error());
        }
        auto valid = validate_file(a_files, a_project.root(), *manifest.try_value());
        if (!valid.has_value())
        {
            return ArtifactResult::failure(*valid.try_error());
        }
        auto bytes = a_files.read_all(*manifest.try_value(), 4096);
        if (!bytes.has_value())
        {
            return ArtifactResult::failure(*bytes.try_error());
        }
        const auto &data = *bytes.try_value();
        auto parsed = parse_manifest(
            std::string_view(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()));
        if (!parsed.has_value())
        {
            return ArtifactResult::failure(*parsed.try_error());
        }
        const auto &values = *parsed.try_value();
        const auto &target = *a_project.descriptor().gameTarget;
        const auto &platform = *find_game_build_platform(a_target.platform);
        if (values[0] != "2" || values[1] != a_project.descriptor().projectId || values[2] != target ||
            values[3] != game_build_configuration_name(a_target.configuration) || values[4] != a_target.platform ||
            values[5] != a_target.architecture || values[6] != "1")
            return ArtifactResult::failure(invalid("manifest_identity"));
        if (values[7] != "Runtime/" + target + std::string(platform.moduleSuffix) ||
            values[8] != "Libraries/" + target + "Static" + std::string(platform.staticLibrarySuffix))
            return ArtifactResult::failure(invalid("manifest_artifact_path"));
        auto module = directory.try_value()->join(values[7]);
        auto library = directory.try_value()->join(values[8]);
        if (!module.has_value() || !library.has_value())
        {
            return ArtifactResult::failure(invalid("manifest_artifact_path"));
        }
        for (const auto *file : {module.try_value(), library.try_value()})
        {
            valid = validate_file(a_files, a_project.root(), *file);
            if (!valid.has_value())
            {
                return ArtifactResult::failure(*valid.try_error());
            }
        }
        auto moduleHash = detail::artifact_digest(a_files, *module.try_value());
        auto libraryHash = detail::artifact_digest(a_files, *library.try_value());
        if (!moduleHash.has_value() || !libraryHash.has_value())
            return ArtifactResult::failure(!moduleHash.has_value() ? *moduleHash.try_error()
                                                                   : *libraryHash.try_error());
        if (*moduleHash.try_value() != values[9] || *libraryHash.try_value() != values[10])
        {
            return ArtifactResult::failure(invalid("artifact_hash_mismatch"));
        }
        auto inputs = script_inputs_digest(a_files, a_project);
        if (!inputs.has_value())
        {
            auto error = *inputs.try_error();
            error.operation.insert(0, k_scriptsRequired);
            return ArtifactResult::failure(std::move(error));
        }
        if (*inputs.try_value() != values[11])
        {
            return ArtifactResult::failure({ErrorCategory::InvalidState, std::string(k_scriptsRequired) + "changed"});
        }
        // 検証中の再 Publish とも照合する。返却後の Build は Play 起動前の再検証で扱う
        auto latest = a_files.read_all(*manifest.try_value(), 4096);
        if (!latest.has_value())
        {
            return ArtifactResult::failure(*latest.try_error());
        }
        if (*latest.try_value() != data)
        {
            return ArtifactResult::failure(invalid("manifest_changed"));
        }
        return ArtifactResult::success({directory.take_value(), manifest.take_value(), module.take_value(),
                                        library.take_value(), target, a_target.configuration, a_target});
    }
    catch (...)
    {
        return ArtifactResult::failure({ErrorCategory::PlatformFailure, "GameBuild.load.exception"});
    }
}

Result<GameBuildArtifacts> load_game_build_artifacts(IFileSystem &a_files, const Project &a_project,
                                                     GameBuildConfiguration a_configuration)
{
    auto native = current_native_game_build_target();
    if (!native.has_value())
    {
        return Result<GameBuildArtifacts>::failure(*native.try_error());
    }
    native.try_value()->configuration = a_configuration;
    return load_game_build_artifacts(a_files, a_project, *native.try_value());
}
} // namespace cue
