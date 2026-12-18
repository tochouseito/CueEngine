#include <charconv>
#include <cstddef>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/DataTable.h>
#include <Assets/DiffuseIbl.h>
#include <Assets/ModelAsset.h>
#include <Assets/SpecularIbl.h>
#include <Assets/TextureData.h>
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
cue::Result<void> write_cooked_payload(cue::IFileSystem &a_files, const cue::Path &a_path,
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
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "ProjectTool.cook_payload.write"});
        }
        a_payload = a_payload.subspan(*written.try_value());
    }
    auto flushed = file->flush();
    return flushed.has_value() ? file->close() : std::move(flushed);
}

/// @brief 製品の DDS Header に揃え、元の圧縮 Block と Mip をそのまま Cook の作業先に書く
cue::Result<void> cook_dds(cue::IFileSystem &a_files, std::string_view a_source, std::string_view a_output,
                           std::string_view a_colorSpace, bool a_prefilterSpecular)
{
    const auto source = cue::Path::create(a_source);
    const auto output = cue::Path::create(a_output);
    if (!source.has_value() || !source.try_value()->is_absolute() || !cue::is_dds_texture_source(*source.try_value()) ||
        !output.has_value() || !output.try_value()->is_absolute() || !cue::is_dds_texture_source(*output.try_value()) ||
        (a_colorSpace != "sRGB" && a_colorSpace != "Linear"))
    {
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_dds.arguments"});
    }
    const auto bytes = a_files.read_all(*source.try_value(), cue::k_maxDdsSize);
    if (!bytes.has_value())
    {
        return cue::Result<void>::failure(*bytes.try_error());
    }
    const auto colorSpace = a_colorSpace == "sRGB" ? cue::TextureColorSpace::Srgb : cue::TextureColorSpace::Linear;
    if (a_prefilterSpecular)
    {
        const auto decoded = cue::decode_source_texture_dds(*bytes.try_value(), colorSpace);
        if (!decoded.has_value())
        {
            return cue::Result<void>::failure(*decoded.try_error());
        }
        const auto filtered = cue::prefilter_specular_ibl(*decoded.try_value());
        if (!filtered.has_value())
        {
            return cue::Result<void>::failure(*filtered.try_error());
        }
        const auto encoded = cue::encode_texture_dds(*filtered.try_value());
        return encoded.has_value() ? write_cooked_payload(a_files, *output.try_value(), *encoded.try_value())
                                   : cue::Result<void>::failure(*encoded.try_error());
    }
    const auto cooked = cue::cook_source_texture_dds(*bytes.try_value(), colorSpace);
    if (!cooked.has_value())
    {
        return cue::Result<void>::failure(*cooked.try_error());
    }
    return write_cooked_payload(a_files, *output.try_value(), *cooked.try_value());
}

/// @brief Cook 済み DDS から Scene に収録する線形 RGB の SH 係数列を作る
cue::Result<std::string> cook_diffuse_ibl(cue::IFileSystem &a_files, std::string_view a_source)
{
    using cookResult = cue::Result<std::string>;
    const auto source = cue::Path::create(a_source);
    if (!source.has_value() || !source.try_value()->is_absolute() || !cue::is_dds_texture_source(*source.try_value()))
    {
        return cookResult::failure({cue::ErrorCategory::InvalidArgument, "ProjectTool.cook_diffuse_ibl.source"});
    }
    const auto bytes = a_files.read_all(*source.try_value(), cue::k_maxDdsSize);
    if (!bytes.has_value())
    {
        return cookResult::failure(*bytes.try_error());
    }
    const auto texture = cue::decode_texture_dds(*bytes.try_value());
    if (!texture.has_value())
    {
        return cookResult::failure(*texture.try_error());
    }
    const auto coefficients = cue::project_diffuse_ibl(*texture.try_value());
    if (!coefficients.has_value())
    {
        return cookResult::failure(*coefficients.try_error());
    }
    std::string text;
    for (const auto &coefficient : *coefficients.try_value())
    {
        const float rgb[]{coefficient.x, coefficient.y, coefficient.z};
        for (const auto value : rgb)
        {
            if (!text.empty())
            {
                text += ',';
            }
            char digits[32];
            const auto written = std::to_chars(digits, digits + sizeof(digits), value);
            if (written.ec != std::errc{})
            {
                return cookResult::failure({cue::ErrorCategory::InvalidState, "ProjectTool.cook_diffuse_ibl.format"});
            }
            text.append(digits, written.ptr);
        }
    }
    return cookResult::success(std::move(text));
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
        const auto written = write_cooked_payload(a_files, *path.try_value(), table.payload);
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

/// @brief Cook は検証済み描画 Asset のみを受け取り、Editor と同じ規則で参照を解釈する
cue::Result<void> respond_render_assets(cue::IFileSystem &a_files, const cue::AssetCatalog &a_catalog)
{
    std::string json = "{\"schemaVersion\":3,\"success\":true,\"assets\":[";
    const auto append = [&](unsigned int a_kind, std::string_view a_id, const cue::Path &a_path)
    {
        if (json.back() != '[')
        {
            json += ',';
        }
        json += "{\"kind\":" + std::to_string(a_kind) + ",\"id\":" + quoted(a_id) +
                ",\"source\":" + quoted(a_path.utf8());
    };
    for (const auto &texture : a_catalog.textures())
    {
        append(1, texture.assetId, texture.source);
        json += ",\"colorSpace\":";
        json += texture.colorSpace == cue::TextureColorSpace::Srgb ? "\"sRGB\"" : "\"Linear\"";
        json += ",\"includeInPackage\":";
        json += texture.isPackageRequested ? "true}" : "false}";
    }
    for (const auto &material : a_catalog.materials())
    {
        append(2, material.assetId, material.source);
        json += ",\"textureId\":" + quoted(material.baseColorTexture.value_or("")) +
                ",\"metallicRoughnessTextureId\":" + quoted(material.metallicRoughnessTexture.value_or("")) +
                ",\"formatVersion\":" + std::to_string(cue::material_asset_format_version(material)) +
                ",\"definition\":" + quoted(cue::serialize_material_asset(material)) + '}';
    }
    for (const auto &effect : a_catalog.effects())
    {
        append(9, effect.assetId, effect.source);
        json += ",\"textureIds\":[";
        for (const auto textureId : cue::effect_texture_asset_ids(effect))
        {
            if (json.back() != '[')
            {
                json += ',';
            }
            json += quoted(textureId);
        }
        json += "],\"definition\":" + quoted(cue::serialize_effect_asset(effect)) + '}';
    }
    for (const auto &model : a_catalog.models())
    {
        const auto header = cue::read_model_asset_header(a_files, model.source);
        if (!header.has_value())
        {
            return cue::Result<void>::failure(*header.try_error());
        }
        const auto &value = *header.try_value();
        if (value.asset.assetId != model.assetId || value.asset.materialAssetId != model.materialAssetId ||
            value.asset.meshes != model.meshes || value.asset.materialSlots != model.materialSlots ||
            value.asset.lodLevels != model.lodLevels || value.asset.isSkinned != model.isSkinned)
        {
            return cue::Result<void>::failure(
                {cue::ErrorCategory::InvalidState, "ProjectTool.model_changed:" + model.assetId});
        }
        std::set<std::string_view> materialIds;
        if (model.materialAssetId)
        {
            materialIds.insert(*model.materialAssetId);
        }
        for (const auto &slot : model.materialSlots)
        {
            if (slot.materialAssetId)
            {
                materialIds.insert(*slot.materialAssetId);
            }
        }
        append(3, model.assetId, model.source);
        json += ",\"formatVersion\":" + std::to_string(value.formatVersion) +
                ",\"fileSize\":" + std::to_string(value.fileSize) + ",\"materialIds\":[";
        for (const auto id : materialIds)
        {
            if (json.back() != '[')
            {
                json += ',';
            }
            json += quoted(id);
        }
        // Pack 生成時に索引の依存と一致する、Geometry を除いた Header を渡す
        json += "],\"header\":\"";
        constexpr char hex[] = "0123456789ABCDEF";
        for (const auto byte : value.bytes)
        {
            const auto number = std::to_integer<unsigned int>(byte);
            json += hex[number >> 4];
            json += hex[number & 15];
        }
        json += "\"}";
    }
    json += "]}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
    return cue::Result<void>::success();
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
        if (command == L"catalog-render-assets" && values.size() == 1 && values.contains("--content"))
        {
            const auto path = cue::Path::create(values.at("--content"));
            if (!path.has_value() || !path.try_value()->is_absolute())
            {
                respond(false, {}, "ProjectTool.absolute_content");
                return 1;
            }
            auto catalog = cue::AssetCatalog::load(*files, *path.try_value());
            if (!catalog.has_value())
            {
                respond(false, {}, catalog.try_error()->operation);
                return 1;
            }
            const auto rendered = respond_render_assets(*files, *catalog.try_value());
            if (!rendered.has_value())
            {
                respond(false, {}, rendered.try_error()->operation);
                return 1;
            }
            return 0;
        }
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
        if (command == L"cook-dds" && values.contains("--source") && values.contains("--output") &&
            values.contains("--color-space"))
        {
            const bool prefilter = values.contains("--specular-ibl") && values.at("--specular-ibl") == "true";
            if (values.size() != (prefilter ? 4u : 3u))
            {
                respond(false, {}, "ProjectTool.cook_dds.arguments");
                return 1;
            }
            const auto cooked = cook_dds(*files, values.at("--source"), values.at("--output"),
                                         values.at("--color-space"), prefilter);
            respond(cooked.has_value(), {}, cooked.has_value() ? "Cooked DDS" : cooked.try_error()->operation);
            return cooked.has_value() ? 0 : 1;
        }
        if (command == L"cook-diffuse-ibl" && values.size() == 1 && values.contains("--source"))
        {
            const auto coefficients = cook_diffuse_ibl(*files, values.at("--source"));
            respond(coefficients.has_value(), {}, coefficients.has_value() ? *coefficients.try_value()
                                                                            : coefficients.try_error()->operation);
            return coefficients.has_value() ? 0 : 1;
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
