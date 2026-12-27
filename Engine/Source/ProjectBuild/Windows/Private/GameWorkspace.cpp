#include "GameWorkspace.h"

#include <cstddef>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <EditorIde/ScriptSource.h>
#include <Foundation/JsonString.h>
#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>
#include <Project/Project.h>

namespace cue::detail
{
namespace
{
constexpr std::string_view k_vendor = "cueengine.dev/Workspace/1.0";
constexpr std::size_t k_maxWorkspaceBytes = 64 * 1024;

/// @brief 未作成の出力も含め、既存の親が通常 Directory であることを確認する
Result<void> validate_parent_directories(IFileSystem &a_files, const Path &a_path)
{
    if (!a_path.is_absolute())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.absolute_path"});
    }
    auto current = a_path;
    for (;;)
    {
        auto info = a_files.stat(current);
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        if (*info.try_value() && (**info.try_value()).type != FileType::Directory)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.directory_kind"});
        }
        const auto parent = current.parent();
        if (parent.utf8() == current.utf8())
        {
            return Result<void>::success();
        }
        current = parent;
    }
}

/// @brief Preset の Macro として Path を再解釈する入力を受け付けない
bool is_preset_path(const Path &a_path)
{
    const auto &text = a_path.utf8();
    return a_path.is_absolute() && text.find("${") == std::string::npos && text.find("$env{") == std::string::npos &&
           text.find("$penv{") == std::string::npos;
}

/// @brief 固定名の通常 File だけを有界取得し、Link と不正 UTF-8 を持ち込まない
Result<std::string> read_text(IFileSystem &a_files, const Path &a_path)
{
    auto valid = validate_parent_directories(a_files, a_path.parent());
    if (!valid.has_value())
    {
        return Result<std::string>::failure(*valid.try_error());
    }
    auto info = a_files.stat(a_path);
    if (!info.has_value())
    {
        return Result<std::string>::failure(*info.try_error());
    }
    if (!*info.try_value() || (**info.try_value()).type != FileType::Regular)
    {
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.file_kind"});
    }
    auto bytes = a_files.read_all(a_path, k_maxWorkspaceBytes);
    if (!bytes.has_value())
    {
        return Result<std::string>::failure(*bytes.try_error());
    }
    const auto &data = *bytes.try_value();
    std::string text(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size());
    if (!is_valid_utf8_text(text))
    {
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.utf8"});
    }
    return Result<std::string>::success(std::move(text));
}

/// @brief 新規保存先を先に予約し、既存 File を競合で置換しない
Result<void> write_new(IFileSystem &a_files, const Path &a_path, std::string_view a_text, bool &a_created)
{
    auto opened = a_files.open(a_path, {FileAccess::Write, FileCreation::CreateNew});
    if (!opened.has_value())
    {
        return Result<void>::failure(*opened.try_error());
    }
    a_created = true;
    auto file = opened.take_value();
    auto remaining = std::as_bytes(std::span(a_text.data(), a_text.size()));
    while (!remaining.empty())
    {
        auto written = file->write(remaining);
        if (!written.has_value())
        {
            return Result<void>::failure(*written.try_error());
        }
        if (*written.try_value() == 0 || *written.try_value() > remaining.size())
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GameWorkspace.short_write"});
        }
        remaining = remaining.subspan(*written.try_value());
    }
    auto flushed = file->flush();
    if (!flushed.has_value())
    {
        return flushed;
    }
    return file->close();
}

/// @brief Editor と Visual Studio が同じ SDK・構成・生成先を使うローカル Preset を作る
std::string user_presets(const Project &a_project, const Path &a_engineRoot, const Path &a_ideTree,
                         const Path &a_appTree, std::string_view a_platform, std::string_view a_architecture,
                         const Path &a_toolchain, const Path &a_distributionPrefix)
{
    std::string text = "{\n    \"version\": 9,\n    \"vendor\": {\n        " + cue::quote_json_string(k_vendor) +
                       ": {\n            \"projectId\": " + cue::quote_json_string(a_project.descriptor().projectId) +
                       "\n        }\n    },\n    \"configurePresets\": [\n";
    const auto append = [&](std::string_view a_name, const Path &a_tree, bool a_isApp)
    {
        text +=
            "        {\n            \"name\": " + cue::quote_json_string(a_name) +
            ",\n            \"inherits\": \"windows-vs2026\",\n            \"binaryDir\": " + cue::quote_json_string(a_tree.utf8()) +
            ",\n            \"cacheVariables\": {\n                \"CUE_ENGINE_ROOT\": " +
            cue::quote_json_string(a_engineRoot.utf8()) +
            ",\n                \"CUE_GAME_PROJECT\": " + cue::quote_json_string(a_project.file().utf8()) +
            ",\n                \"CUE_GAME_PLATFORM\": " + cue::quote_json_string(a_platform) +
            ",\n                \"CUE_GAME_ARCHITECTURE\": " + cue::quote_json_string(a_architecture) +
             ",\n                \"CUE_GAME_BUILD_APP\": " + (a_isApp ? "true" : "false") +
             ",\n                \"CMAKE_TOOLCHAIN_FILE\": " + cue::quote_json_string(a_toolchain.utf8()) +
             ",\n                \"BUILD_TESTING\": false,\n                \"CUE_BUILD_PERFORMANCE_TOOLS\": false";
        if (!a_distributionPrefix.is_empty())
        {
            text += ",\n                \"CMAKE_PREFIX_PATH\": " + cue::quote_json_string(a_distributionPrefix.utf8()) +
                    ",\n                \"CUE_DISTRIBUTION_BUILD\": true";
        }
        text += "\n            }\n        }";
    };
    append("cue-engine", a_ideTree, false);
    text += ",\n";
    append("cue-app", a_appTree, true);
    text += "\n    ],\n    \"buildPresets\": [\n";
    bool isFirst = true;
    for (const auto *preset : {"cue-engine", "cue-app"})
    {
        for (const auto *configuration : {"Debug", "Development", "Release"})
        {
            if (!isFirst)
            {
                text += ",\n";
            }
            isFirst = false;
            text += "        { \"name\": " + cue::quote_json_string(std::string(preset) + '-' + configuration) +
                    ", \"configurePreset\": " + cue::quote_json_string(preset) + ", \"configuration\": " + cue::quote_json_string(configuration) + " }";
        }
    }
    return text + "\n    ]\n}\n";
}

/// @brief MSBuild の項目式と XML 属性の両方で Path を文字列として扱う
std::string project_path(std::string_view a_text)
{
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char c : a_text)
    {
        if (c == '&')
            result += "&amp;";
        else if (c == '"')
            result += "&quot;";
        else if (c == '<')
            result += "&lt;";
        else if (c == '>')
            result += "&gt;";
        else if (std::string_view("%$@();'*?").find(c) != std::string_view::npos)
        {
            result += '%';
            result += digits[c >> 4];
            result += digits[c & 15];
        }
        else
            result += static_cast<char>(c);
    }
    return result;
}

/// @brief 登録済み Source と同じ SDK の契約だけを Visual Studio の補完用 Project にリンクする
std::string script_project(const Project &a_project, const Path &a_engineRoot, const ScriptSourceMap &a_catalog)
{
    auto text = "<!-- CueEngine IntelliSense " + a_project.descriptor().projectId + " -->\n";
    text += "<Project ToolsVersion=\"Current\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
            "  <PropertyGroup>\n";
    text += "    <ProjectGuid>{" + a_project.descriptor().projectId +
            "}</ProjectGuid>\n"
            "    <TargetFrameworkVersion>v4.8</TargetFrameworkVersion>\n"
            "    <LangVersion>10.0</LangVersion>\n"
            "    <OutputType>Library</OutputType>\n"
            "    <AssemblyName>CueScripts</AssemblyName>\n"
            "    <OutputPath>obj/CueScripts/</OutputPath>\n"
            "  </PropertyGroup>\n"
            "  <ItemGroup>\n"
            "    <Reference Include=\"System\" />\n"
            "    <Reference Include=\"System.Core\" />\n";
    text += "    <Compile Include=\"" + project_path(a_engineRoot.utf8()) +
            "/Engine/Source/CueRuntime/Compiler/Contract*.cs\"><Link>Cue/%(Filename)%(Extension)</Link></Compile>\n";
    for (const auto &entry : a_catalog.entries)
        text += "    <Compile Include=\"" + project_path(entry.source.utf8()) + "\" />\n";
    return text + "  </ItemGroup>\n  <Import Project=\"$(MSBuildToolsPath)/Microsoft.CSharp.targets\" />\n</Project>\n";
}
} // namespace

Result<void> prepare_game_workspace(IFileSystem &a_files, const Project &a_project, const Path &a_workspace,
                                    const Path &a_engineRoot, const Path &a_ideTree, const Path &a_appTree,
                                    std::string_view a_platform, std::string_view a_architecture, const Path &a_toolchain,
                                    const Path &a_distributionPrefix)
{
    struct PendingFile
    {
        Path path;
        std::string text;
        bool isCreated = false;
    };
    std::vector<PendingFile> pending;
    // この呼出しで新規予約した通常 File だけを回収し、利用者の共有設定には触れない
    const auto fail = [&](Error a_error)
    {
        for (auto item = pending.rbegin(); item != pending.rend(); ++item)
            if (item->isCreated)
            {
                auto removed = a_files.remove(item->path);
                if (!removed.has_value())
                    a_error.operation += ";cleanup:" + removed.try_error()->operation;
            }
        return Result<void>::failure(std::move(a_error));
    };
    try
    {
        if ((a_workspace.utf8() != a_project.root().utf8() && a_workspace.utf8() != a_project.ide_workspace().utf8()) ||
            !is_preset_path(a_project.file()) || !is_preset_path(a_engineRoot) || !is_preset_path(a_ideTree) ||
            !is_preset_path(a_appTree) || (!a_toolchain.is_empty() && !is_preset_path(a_toolchain)) ||
            (!a_distributionPrefix.is_empty() && !is_preset_path(a_distributionPrefix)))
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.preset_path"});
        for (const auto &directory : {a_workspace, a_engineRoot, a_ideTree, a_appTree})
        {
            auto valid = validate_parent_directories(a_files, directory);
            if (!valid.has_value())
            {
                return valid;
            }
        }
        auto userFile = a_workspace.join("CMakeUserPresets.json");
        if (!userFile.has_value())
        {
            return Result<void>::failure(*userFile.try_error());
        }
        auto userInfo = a_files.stat(*userFile.try_value());
        if (!userInfo.has_value())
        {
            return Result<void>::failure(*userInfo.try_error());
        }
        std::optional<std::string> previous;
        if (*userInfo.try_value())
        {
            auto text = read_text(a_files, *userFile.try_value());
            if (!text.has_value())
            {
                return Result<void>::failure(*text.try_error());
            }
            previous = text.take_value();
            if (previous->find(cue::quote_json_string(k_vendor)) == std::string::npos ||
                previous->find("\"projectId\": " + cue::quote_json_string(a_project.descriptor().projectId)) == std::string::npos)
                return Result<void>::failure({ErrorCategory::InvalidState, "GameWorkspace.foreign_user_presets"});
        }
        for (const auto *name : {"CMakeLists.txt", "CMakePresets.json"})
        {
            auto destination = a_workspace.join(name);
            auto source = a_engineRoot.join(std::string("Templates/GameWorkspace/") + name);
            if (!destination.has_value() || !source.has_value())
            {
                return Result<void>::failure(destination.has_value() ? *source.try_error() : *destination.try_error());
            }
            auto info = a_files.stat(*destination.try_value());
            if (!info.has_value())
            {
                return Result<void>::failure(*info.try_error());
            }
            if (*info.try_value())
            {
                if ((**info.try_value()).type != FileType::Regular)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.file_kind"});
                }
                continue;
            }
            auto text = read_text(a_files, *source.try_value());
            if (!text.has_value())
            {
                return Result<void>::failure(*text.try_error());
            }
            pending.push_back({destination.take_value(), text.take_value()});
        }
        auto presets = user_presets(a_project, a_engineRoot, a_ideTree, a_appTree, a_platform, a_architecture,
                                    a_toolchain, a_distributionPrefix);
        if (presets.size() > k_maxWorkspaceBytes)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GameWorkspace.preset_size"});
        }
        if (!previous)
        {
            pending.push_back({*userFile.try_value(), std::move(presets)});
        }
        std::optional<PendingFile> updateProject;
        std::string oldProject;
        if (a_workspace.utf8() == a_project.ide_workspace().utf8())
        {
            auto catalog = load_script_source_map(a_files, a_project);
            if (catalog.has_value() && catalog.try_value()->version == 2)
            {
                auto projectFile = a_workspace.join("CueScripts.csproj");
                if (!projectFile.has_value())
                    return Result<void>::failure(*projectFile.try_error());
                auto info = a_files.stat(*projectFile.try_value());
                if (!info.has_value())
                    return Result<void>::failure(*info.try_error());
                auto contents = script_project(a_project, a_engineRoot, *catalog.try_value());
                if (!*info.try_value())
                    pending.push_back({projectFile.take_value(), std::move(contents)});
                else
                {
                    // 手書きの Project は上書きしない。補完が利用できなくてもゲームの Build は維持する
                    auto old = read_text(a_files, *projectFile.try_value());
                    if (old.has_value() && *old.try_value() != contents &&
                        old.try_value()->starts_with(contents.substr(0, contents.find('\n') + 1)))
                    {
                        oldProject = old.take_value();
                        updateProject = PendingFile{projectFile.take_value(), std::move(contents)};
                    }
                }
            }
        }
        for (auto &item : pending)
        {
            auto written = write_new(a_files, item.path, item.text, item.isCreated);
            if (!written.has_value())
            {
                return fail(*written.try_error());
            }
        }
        if (previous && *previous != presets)
        {
            auto latest = read_text(a_files, *userFile.try_value());
            if (!latest.has_value())
            {
                return fail(*latest.try_error());
            }
            if (*latest.try_value() != *previous)
            {
                return fail({ErrorCategory::InvalidState, "GameWorkspace.user_presets_changed"});
            }
            // 管理するローカル値は原子的に差し替え、失敗時の旧 Preset は FileSystem が保持する
            auto saved =
                a_files.replace_file(*userFile.try_value(), std::as_bytes(std::span(presets.data(), presets.size())));
            if (!saved.has_value())
            {
                return fail(*saved.try_error());
            }
        }
        if (updateProject)
        {
            auto latest = read_text(a_files, updateProject->path);
            if (!latest.has_value() || *latest.try_value() != oldProject)
                return fail({ErrorCategory::InvalidState, "GameWorkspace.script_project_changed"});
            const auto &contents = updateProject->text;
            auto saved =
                a_files.replace_file(updateProject->path, std::as_bytes(std::span(contents.data(), contents.size())));
            if (!saved.has_value())
                return fail(*saved.try_error());
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return fail({ErrorCategory::PlatformFailure, "GameWorkspace.allocation"});
    }
    catch (...)
    {
        return fail({ErrorCategory::PlatformFailure, "GameWorkspace.exception"});
    }
}

bool is_game_workspace_current(IFileSystem &a_files, const Project &a_project, const Path &a_ideTree,
                               const Path &a_cmake, const Path &a_engineRoot)
{
    const auto cachePath = a_ideTree.join("CMakeCache.txt");
    const auto listPath = a_ideTree.join("CMakeFiles/generate.stamp.list");
    const auto projectTarget = a_ideTree.join("Cue.GameProjectBuild.vcxproj");
    if (!cachePath.has_value() || !listPath.has_value() || !projectTarget.has_value())
    {
        return false;
    }
    const auto cache = read_text(a_files, *cachePath.try_value());
    const auto list = read_text(a_files, *listPath.try_value());
    const auto target = a_files.stat(*projectTarget.try_value());
    if (!cache.has_value() || !list.has_value() || !target.has_value() || !*target.try_value() ||
        (**target.try_value()).type != FileType::Regular)
    {
        return false;
    }
    const auto setting_is = [&](std::string_view a_key, std::string_view a_expected)
    {
        for (const auto &part : std::views::split(std::string_view(*cache.try_value()), '\n'))
        {
            std::string_view line(part.begin(), part.end());
            if (line.ends_with('\r'))
            {
                line.remove_suffix(1);
            }
            if (line.starts_with(a_key) && line.size() > a_key.size() && line[a_key.size()] == ':')
            {
                const auto separator = line.find('=', a_key.size());
                return separator != std::string_view::npos && line.substr(separator + 1) == a_expected;
            }
        }
        return false;
    };
    if (!setting_is("CMAKE_HOME_DIRECTORY", a_project.ide_workspace().utf8()) ||
        !setting_is("CMAKE_COMMAND", a_cmake.utf8()) || !setting_is("CUE_ENGINE_ROOT", a_engineRoot.utf8()) ||
        !setting_is("CUE_GAME_PROJECT", a_project.file().utf8()))
    {
        return false;
    }

    // VS Generator が各 Directory の再生成に使う依存一覧を利用し、欠損時は通常の Configure に戻す
    const auto is_older = [&](const Path &a_file, std::int64_t a_stamp)
    {
        const auto info = a_files.stat(a_file);
        return info.has_value() && *info.try_value() && (**info.try_value()).type == FileType::Regular &&
               (**info.try_value()).modifiedNanoseconds <= a_stamp;
    };
    const auto rootPrefix = a_project.root().utf8() + '/';
    const auto shared = a_project.ide_workspace().join("CMakePresets.json");
    const auto local = a_project.ide_workspace().join("CMakeUserPresets.json");
    if (!shared.has_value() || !local.has_value())
    {
        return false;
    }
    bool hasRootStamp = false;
    for (const auto &part : std::views::split(std::string_view(*list.try_value()), '\n'))
    {
        std::string_view line(part.begin(), part.end());
        if (line.ends_with('\r'))
        {
            line.remove_suffix(1);
        }
        if (line.empty())
        {
            continue;
        }
        const auto stamp = Path::create(line);
        if (!stamp.has_value() || !stamp.try_value()->utf8().starts_with(rootPrefix) ||
            !stamp.try_value()->utf8().ends_with("/CMakeFiles/generate.stamp"))
        {
            return false;
        }
        const auto info = a_files.stat(*stamp.try_value());
        if (!info.has_value() || !*info.try_value() || (**info.try_value()).type != FileType::Regular)
        {
            return false;
        }
        const auto time = (**info.try_value()).modifiedNanoseconds;
        const auto dependencyPath = stamp.try_value()->parent().join("generate.stamp.depend");
        if (time <= 0 || !dependencyPath.has_value() || !is_older(*dependencyPath.try_value(), time) ||
            !is_older(*shared.try_value(), time) || !is_older(*local.try_value(), time) ||
            !is_older(a_project.file(), time) || !is_older(a_cmake, time) || !is_older(*cachePath.try_value(), time))
        {
            return false;
        }
        const auto dependencies = read_text(a_files, *dependencyPath.try_value());
        if (!dependencies.has_value() || dependencies.try_value()->empty())
        {
            return false;
        }
        for (const auto &entry : std::views::split(std::string_view(*dependencies.try_value()), '\n'))
        {
            std::string_view dependency(entry.begin(), entry.end());
            if (dependency.ends_with('\r'))
            {
                dependency.remove_suffix(1);
            }
            if (dependency.empty() || dependency.starts_with('#'))
            {
                continue;
            }
            const auto input = Path::create(dependency);
            if (!input.has_value() || !input.try_value()->is_absolute() || !is_older(*input.try_value(), time))
            {
                return false;
            }
        }
        hasRootStamp |= stamp.try_value()->parent().parent().utf8() == a_ideTree.utf8();
    }
    return hasRootStamp;
}
} // namespace cue::detail
