#include <charconv>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/ModelAsset.h>
#include <EngineInstallation/EngineInstallation.h>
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

/// @brief 距離:比率[:none|exact|position] の昇順リストを Editor と同じ保存 API で更新する
cue::Result<void> save_model_lod(cue::IFileSystem &a_files, std::string_view a_content, std::string_view a_source,
                                 std::string_view a_levels)
{
    using R = cue::Result<void>;
    const auto content = cue::Path::create(a_content);
    const auto source = cue::Path::create(a_source);
    if (!content.has_value() || !source.has_value())
    {
        return R::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.model_lod_paths"});
    }
    std::vector<cue::ModelLodLevel> levels;
    if (a_levels != "auto")
    {
        const auto read_number = [](std::string_view a_text, float &a_number)
        {
            const auto *end = a_text.data() + a_text.size();
            const auto parsed = std::from_chars(a_text.data(), end, a_number);
            return parsed.ec == std::errc{} && parsed.ptr == end;
        };
        while (!a_levels.empty())
        {
            const auto comma = a_levels.find(',');
            const auto levelText = a_levels.substr(0, comma);
            const auto separator = levelText.find(':');
            if (levels.size() >= cue::k_maxModelLodLevels || separator == std::string_view::npos ||
                (comma != std::string_view::npos && comma + 1 == a_levels.size()))
            {
                return R::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.model_lod_levels"});
            }
            const auto options = levelText.substr(separator + 1);
            const auto weldSeparator = options.find(':');
            cue::ModelLodLevel level;
            if (!read_number(levelText.substr(0, separator), level.switchDistanceMeters) ||
                !read_number(options.substr(0, weldSeparator), level.triangleRatio))
            {
                return R::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.model_lod_levels"});
            }
            if (weldSeparator != std::string_view::npos)
            {
                const auto weldMode = options.substr(weldSeparator + 1);
                if (weldMode == "none")
                {
                    level.vertexWeld = cue::ModelLodVertexWeld::None;
                }
                else if (weldMode == "position")
                {
                    level.vertexWeld = cue::ModelLodVertexWeld::PositionOnly;
                }
                else if (weldMode != "exact")
                {
                    return R::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.model_lod_weld_mode"});
                }
            }
            levels.push_back(level);
            a_levels.remove_prefix(levelText.size() + (comma == std::string_view::npos ? 0u : 1u));
        }
    }
    return cue::set_model_lod_levels(a_files, *content.try_value(), *source.try_value(), levels);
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
        if (command == L"set-model-lod" && values.size() == 3 && values.contains("--content") &&
            values.contains("--source") && values.contains("--levels"))
        {
            const auto saved = save_model_lod(*files, values.at("--content"), values.at("--source"),
                                              values.at("--levels"));
            respond(saved.has_value(), {}, saved.has_value() ? "Saved model LOD" : saved.try_error()->operation);
            return saved.has_value() ? 0 : 1;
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
