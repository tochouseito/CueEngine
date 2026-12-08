#include <cstdio>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/DataTable.h>
#include <EngineInstallation/EngineInstallation.h>
#include <Foundation/Uuid.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Foundation/Windows/Uuid.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Project/Project.h>
#include <ProjectTools/ProjectCreator.h>

namespace
{
/// @brief 文字列を JSON の所有値へ変換し、診断や表示名から Protocol 行を追加させない
std::string quoted(std::string_view a_text)
{
    std::string text = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (const auto character : a_text)
    {
        const auto byte = static_cast<unsigned char>(character);
        if (character == '"' || character == '\\')
        {
            text += '\\';
            text += character;
        }
        else if (byte < 32)
        {
            text += "\\u00";
            text += hex[byte >> 4];
            text += hex[byte & 15];
        }
        else
            text += character;
    }
    return text + '"';
}

/// @brief 成功・失敗とも同じ Schema の UTF-8 JSON を一度だけ stdout へ返す
void respond(bool a_success, const cue::ProjectCreation &a_created, std::string_view a_message)
{
    const auto json = "{\"schemaVersion\":1,\"success\":" + std::string(a_success ? "true" : "false") +
                      ",\"projectFile\":" + quoted(a_created.projectFile.utf8()) +
                      ",\"projectId\":" + quoted(a_created.projectId) + ",\"name\":" + quoted(a_created.name) +
                      ",\"engineVersion\":" + quoted(a_created.engineVersion) + ",\"message\":" + quoted(a_message) +
                      "}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
}

/// @brief 専用の Cook 出力を新規作成し、別の処理が先に作成した File を上書きしない
cue::Result<void> write_table_payload(cue::IFileSystem &a_files, const cue::Path &a_path,
                                      std::span<const std::byte> a_payload)
{
    auto output = a_files.open(a_path, {cue::FileAccess::Write, cue::FileCreation::CreateNew, false});
    if (!output.has_value())
    {
        return cue::Result<void>::failure(*output.try_error());
    }
    auto file = output.take_value();
    while (!a_payload.empty())
    {
        const auto written = file->write(a_payload);
        if (!written.has_value())
        {
            return cue::Result<void>::failure(*written.try_error());
        }
        if (*written.try_value() == 0 || *written.try_value() > a_payload.size())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "ProjectTool.cook_tables.write"});
        }
        a_payload = a_payload.subspan(*written.try_value());
    }
    auto flushed = file->flush();
    return flushed.has_value() ? file->close() : std::move(flushed);
}

/// @brief 呼出側が確保した空の作業 Directory へ検証済み Table Payload だけを書き出す
cue::Result<std::vector<std::string>> cook_tables(cue::IFileSystem &a_files,
                                               const std::map<std::string, std::string> &a_arguments)
{
    using CookResult = cue::Result<std::vector<std::string>>;
    const auto content = a_arguments.find("--content");
    const auto output = a_arguments.find("--output");
    if (a_arguments.size() != 2 || content == a_arguments.end() || output == a_arguments.end())
    {
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_tables.arguments"});
    }
    auto root = cue::Path::create(content->second);
    auto destination = cue::Path::create(output->second);
    if (!root.has_value() || !root.try_value()->is_absolute() ||
        !destination.has_value() || !destination.try_value()->is_absolute())
    {
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_tables.absolute_path"});
    }

    // 途中の Junction や Symlink も検出し、既存の作業結果・素材を上書きさせない
    for (auto directory = *destination.try_value();;)
    {
        const auto info = a_files.stat(directory);
        if (!info.has_value())
        {
            return CookResult::failure(*info.try_error());
        }
        if (!*info.try_value() || info.try_value()->value().type != cue::FileType::Directory)
        {
            return CookResult::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_tables.directory"});
        }
        auto parent = directory.parent();
        if (parent.utf8() == directory.utf8())
        {
            break;
        }
        directory = std::move(parent);
    }
    const auto existing = a_files.list_directory(*destination.try_value());
    if (!existing.has_value())
    {
        return CookResult::failure(*existing.try_error());
    }
    if (!existing.try_value()->empty())
    {
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_tables.output_not_empty"});
    }

    auto tables = cue::cook_data_tables(a_files, *root.try_value());
    if (!tables.has_value())
    {
        return CookResult::failure(*tables.try_error());
    }
    std::vector<std::string> ids;
    ids.reserve(tables.try_value()->size());
    for (auto &table : *tables.try_value())
    {
        if (!cue::is_valid_uuid_text(table.assetId) || table.payload.empty())
        {
            return CookResult::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_tables.payload"});
        }
        const auto path = destination.try_value()->join(table.assetId + ".tablebin");
        if (!path.has_value())
        {
            return CookResult::failure(*path.try_error());
        }
        const auto written = write_table_payload(a_files, *path.try_value(), table.payload);
        if (!written.has_value())
        {
            return CookResult::failure(*written.try_error());
        }
        ids.push_back(std::move(table.assetId));
    }
    return CookResult::success(std::move(ids));
}

/// @brief 全 Payload の書き込み成功後、作業 Directory から読める ID を一度だけ stdout へ返す
void respond_tables(const std::vector<std::string> &a_ids)
{
    std::string json = "{\"schemaVersion\":1,\"success\":true,\"tables\":[";
    for (const auto &id : a_ids)
    {
        if (json.back() != '[')
        {
            json += ',';
        }
        json += quoted(id);
    }
    json += "]}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
}

/// @brief 既知の Flag を一度ずつ読み、Path も Shell を介さない個別引数として受け取る
cue::Result<std::map<std::string, std::string>> read_arguments(int a_count, wchar_t **a_arguments)
{
    if (a_count < 4 || a_count > 14 || a_count % 2 != 0)
        return cue::Result<std::map<std::string, std::string>>::failure(
            {cue::ErrorCategory::InvalidArgument, "ProjectTool.arguments"});
    std::map<std::string, std::string> values;
    for (int index = 2; index < a_count; index += 2)
    {
        auto flag = cue::utf16_to_utf8(a_arguments[index]);
        auto value = cue::utf16_to_utf8(a_arguments[index + 1]);
        if (!flag.has_value() || !value.has_value() || value.try_value()->empty() || values.contains(*flag.try_value()))
            return cue::Result<std::map<std::string, std::string>>::failure(
                {cue::ErrorCategory::InvalidArgument, "ProjectTool.arguments"});
        values.emplace(flag.take_value(), value.take_value());
    }
    return cue::Result<std::map<std::string, std::string>>::success(std::move(values));
}
} // namespace

/// @brief Project 操作を独立 Process で実行し、例外も一つの JSON 失敗応答へ変換する
int wmain(int a_count, wchar_t **a_arguments)
{
    try
    {
        auto arguments = read_arguments(a_count, a_arguments);
        if (!arguments.has_value())
        {
            respond(false, {}, arguments.try_error()->operation);
            return 1;
        }
        auto createdFiles = cue::create_windows_file_system();
        if (!createdFiles.has_value())
        {
            respond(false, {}, createdFiles.try_error()->operation);
            return 1;
        }
        auto files = createdFiles.take_value();
        // 配布用 Bin/Tools では欠損 Descriptor を開発 Path で補完せず、同じ配置解決と Lease を使う
        auto developmentTemplates = cue::Path::create(CUE_PROJECT_TEMPLATES);
        auto installation = developmentTemplates.has_value()
                                ? cue::resolve_engine_installation(*files, developmentTemplates.try_value()->parent())
                                : cue::Result<cue::EngineInstallation>::failure(*developmentTemplates.try_error());
        if (!installation.has_value())
        {
            respond(false, {}, installation.try_error()->operation);
            return 1;
        }
        auto lease = cue::acquire_engine_use_lease(*files, *installation.try_value());
        if (!lease.has_value())
        {
            respond(false, {}, lease.try_error()->operation);
            return 1;
        }
        auto &values = *arguments.try_value();
        const std::wstring_view command(a_arguments[1]);
        if (command == L"cook-tables")
        {
            auto cooked = cook_tables(*files, values);
            if (!cooked.has_value())
            {
                respond(false, {}, cooked.try_error()->operation);
                return 1;
            }
            respond_tables(*cooked.try_value());
            return 0;
        }
        if (command == L"validate" && values.size() == 1 && values.contains("--project"))
        {
            auto path = cue::Path::create(values["--project"]);
            auto project = path.has_value() && path.try_value()->is_absolute()
                               ? cue::Project::load(*files, *path.try_value())
                               : cue::Result<cue::Project>::failure(
                                     {cue::ErrorCategory::InvalidArgument, "ProjectTool.absolute_project"});
            if (!project.has_value())
            {
                respond(false, {}, project.try_error()->operation);
                return 1;
            }
            const auto &descriptor = project.try_value()->descriptor();
            // 一覧登録では別 Engine の指定も所有 Metadata として返す。実行・Build 時の一致検証は別境界で行う
            respond(true,
                    {project.try_value()->file(), descriptor.projectId, descriptor.name,
                     descriptor.engineVersion.value_or("")},
                    "Validated");
            return 0;
        }
        const auto scriptModeArgument = values.find("--script-mode");
        const bool hasExplicitScriptMode = scriptModeArgument != values.end();
        if (command != L"create" || values.size() != (hasExplicitScriptMode ? 6u : 5u) || !values.contains("--directory") ||
            !values.contains("--name") || !values.contains("--application-name") || !values.contains("--template") ||
            !values.contains("--engine-version"))
        {
            respond(false, {}, "ProjectTool.arguments");
            return 1;
        }
        const auto scriptMode = hasExplicitScriptMode ? cue::parse_project_script_mode(scriptModeArgument->second)
                                                       : std::optional{cue::ProjectScriptMode::NativeCpp};
        if (!scriptMode)
        {
            respond(false, {}, "ProjectTool.script_mode");
            return 1;
        }
        auto directory = cue::Path::create(values["--directory"]);
        auto templates = installation.try_value()->root.join("Templates");
        if (!directory.has_value() || !templates.has_value() ||
            values["--engine-version"] != installation.try_value()->version ||
            (values["--template"] != "Empty3D" && values["--template"] != "RotateCube"))
        {
            respond(false, {}, "ProjectTool.create_arguments");
            return 1;
        }
        cue::ProjectCreateDesc descriptor{
            directory.take_value(), values["--name"], values["--application-name"], values["--engine-version"],
            values["--template"] == "RotateCube" ? cue::ProjectTemplate::RotateCube : cue::ProjectTemplate::Empty3D,
            *scriptMode};
        auto result = cue::create_project(*files, *templates.try_value(), descriptor, cue::create_windows_uuid);
        if (!result.has_value())
        {
            respond(false, {}, result.try_error()->operation);
            return 1;
        }
        respond(true, *result.try_value(), "Created");
        return 0;
    }
    catch (...)
    {
        // Allocation 失敗の境界でも追加確保を行わず、Protocol の形だけを保持する
        std::fputs("{\"schemaVersion\":1,\"success\":false,\"projectFile\":\"\",\"projectId\":\"\",\"name\":\"\","
                   "\"engineVersion\":\"\",\"message\":\"ProjectTool.exception\"}\n",
                   stdout);
        std::fflush(stdout);
        return 2;
    }
}
