#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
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
#include <Foundation/JsonString.h>
#include <Foundation/Uuid.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Project/InputSettings.h>
#include <RenderData/ScenePostProcessFormat.h>
#include <Scene/NestedPrefab.h>
#include <Scene/Prefab.h>
#include <Scene/Scene.h>

#include "AssetIndex.h"

namespace
{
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
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "AssetCooker.cook_payload.write"});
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
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_dds.arguments"});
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
        return cookResult::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_diffuse_ibl.source"});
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
                return cookResult::failure({cue::ErrorCategory::InvalidState, "AssetCooker.cook_diffuse_ibl.format"});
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
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_tables.arguments"});
    }
    auto root = cue::Path::create(content->second);
    auto destination = cue::Path::create(output->second);
    if (!root.has_value() || !root.try_value()->is_absolute() ||
        !destination.has_value() || !destination.try_value()->is_absolute())
    {
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_tables.absolute_path"});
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
            return CookResult::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_tables.directory"});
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
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_tables.output_not_empty"});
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
            return CookResult::failure({cue::ErrorCategory::InvalidArgument, "AssetCooker.cook_tables.payload"});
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
        json += cue::quote_json_string(id);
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
        json += "{\"kind\":" + std::to_string(a_kind) + ",\"id\":" + cue::quote_json_string(a_id) +
                ",\"source\":" + cue::quote_json_string(a_path.utf8());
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
        // 画像やコードの生文字列はデータから取り込まず、検証済みの演算からだけ生成する
        if (cue::material_asset_format_version(material) >= 7u)
        {
            auto generated = cue::generate_material_hlsl(material.surface.graph);
            if (!generated.has_value())
            {
                return cue::Result<void>::failure(*generated.try_error());
            }
            json += ",\"materialHlsl\":" + cue::quote_json_string(*generated.try_value());
        }
        json += ",\"textureId\":" + cue::quote_json_string(material.baseColorTexture.value_or("")) +
                ",\"metallicRoughnessTextureId\":" + cue::quote_json_string(material.metallicRoughnessTexture.value_or("")) +
                ",\"normalTextureId\":" + cue::quote_json_string(material.surface.normalTexture.value_or("")) +
                ",\"emissiveTextureId\":" + cue::quote_json_string(material.surface.emissiveTexture.value_or("")) +
                ",\"occlusionTextureId\":" + cue::quote_json_string(material.surface.occlusionTexture.value_or("")) +
                ",\"anisotropyTextureId\":" + cue::quote_json_string(material.surface.anisotropyTexture.value_or("")) +
                ",\"coatNormalTextureId\":" + cue::quote_json_string(material.surface.coatNormalTexture.value_or("")) +
                ",\"formatVersion\":" + std::to_string(cue::material_asset_format_version(material)) +
                ",\"definition\":" + cue::quote_json_string(cue::serialize_material_asset(material)) + '}';
    }
    for (const auto &effect : a_catalog.effects())
    {
        append(9, effect.assetId, effect.source);
        // 子 Effect は参照先の単位で収録する。Texture だけを平坦化すると再生時の定義が失われる
        const auto references = [&](std::string_view a_key, cue::AssetKind a_kind)
        {
            json += ',' + cue::quote_json_string(a_key) + ":[";
            for (const auto id : cue::effect_reference_asset_ids(effect, a_kind))
            {
                if (json.back() != '[')
                {
                    json += ',';
                }
                json += cue::quote_json_string(id);
            }
            json += ']';
        };
        references("textureIds", cue::AssetKind::Texture);
        references("modelIds", cue::AssetKind::Model);
        references("materialIds", cue::AssetKind::Material);
        references("audioIds", cue::AssetKind::Audio);
        references("effectIds", cue::AssetKind::Effect);
        json += ",\"definition\":" + cue::quote_json_string(cue::serialize_effect_asset(effect)) + '}';
    }
    for (const auto &model : a_catalog.models())
    {
        const auto header = cue::read_model_asset_header(a_files, model.source, true);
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
                {cue::ErrorCategory::InvalidState, "AssetCooker.model_changed:" + model.assetId});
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
        json += ",\"clipCount\":" + std::to_string(value.clipCount);
        json += ",\"formatVersion\":" + std::to_string(value.formatVersion) +
                ",\"fileSize\":" + std::to_string(value.fileSize) + ",\"materialIds\":[";
        for (const auto id : materialIds)
        {
            if (json.back() != '[')
            {
                json += ',';
            }
            json += cue::quote_json_string(id);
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
    // 収録予定の表示でテーブル定義のバイナリ形式を再解釈せず、検証済みの名前表参照を渡す
    json += "],\"tableSources\":[";
    for (const auto &table : a_catalog.tables())
    {
        if (json.back() != '[')
        {
            json += ',';
        }
        json += "{\"id\":" + cue::quote_json_string(table.assetId) +
                ",\"source\":" + cue::quote_json_string(table.definition.utf8()) +
                ",\"namesId\":" + cue::quote_json_string(table.namesAssetId) + "}";
    }
    json += "]}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
    return cue::Result<void>::success();
}

/// @brief 既知の Flag を一度ずつ読み、Path も Shell を介さない個別引数として受け取る
cue::Result<std::map<std::string, std::string>> read_arguments(int a_count, wchar_t **a_arguments)
{
    if (a_count < 4 || a_count > 10 || a_count % 2 != 0)
    {
        return cue::Result<std::map<std::string, std::string>>::failure(
            {cue::ErrorCategory::InvalidArgument, "AssetCooker.arguments"});
    }
    std::map<std::string, std::string> values;
    for (int index = 2; index < a_count; index += 2)
    {
        auto flag = cue::utf16_to_utf8(a_arguments[index]);
        auto value = cue::utf16_to_utf8(a_arguments[index + 1]);
        if (!flag.has_value() || !value.has_value() || value.try_value()->empty() || values.contains(*flag.try_value()))
        {
            return cue::Result<std::map<std::string, std::string>>::failure(
                {cue::ErrorCategory::InvalidArgument, "AssetCooker.arguments"});
        }
        values.emplace(flag.take_value(), value.take_value());
    }
    return cue::Result<std::map<std::string, std::string>>::success(std::move(values));
}

/// @brief 検証に使った本文から Clip 数と Timeline の型付き参照を返し、Cook 側の二重解析を避ける
int respond_scene_metadata(const cue::Scene &a_scene)
{
    std::map<std::string_view, std::uint16_t> maximum;
    for (const auto &object : a_scene.descriptor().objects)
    {
        if (!object.mesh || !object.mesh->controller)
        {
            continue;
        }
        const auto &mesh = *object.mesh;
        auto &last = maximum[mesh.assetId];
        for (const auto &state : mesh.controller->states)
        {
            last = (std::max)(last, state.clip);
            for (const auto &point : state.points)
            {
                last = (std::max)(last, point.clip);
            }
        }
        if (mesh.animation && mesh.animation->layers)
        {
            for (const auto &layer : *mesh.animation->layers)
            {
                last = (std::max)(last, layer.clip);
            }
        }
        for (const auto &marker : mesh.animationMarkers)
        {
            last = (std::max)(last, marker.clip);
        }
    }
    std::string json = "{\"schemaVersion\":1,\"success\":true,\"message\":\"\",\"controllerClips\":[";
    for (const auto &[id, clip] : maximum)
    {
        if (json.back() != '[')
        {
            json += ',';
        }
        json += "{\"id\":" + cue::quote_json_string(id) + ",\"minimum\":" + std::to_string(clip + 1u) + '}';
    }
    json += "],\"timelineAssets\":[";
    for (const auto &timeline : a_scene.descriptor().timelines)
    {
        for (const auto &track : timeline.tracks)
        {
            for (const auto &event : track.events)
            {
                const auto kind = event.asset_kind();
                if (!kind)
                {
                    continue;
                }
                if (json.back() != '[')
                {
                    json += ',';
                }
                const auto tag = *kind == cue::AssetKind::Prefab ? "prefab" :
                                 *kind == cue::AssetKind::Audio ? "audio" : "effect";
                json += "{\"id\":" + cue::quote_json_string(event.assetId) + ",\"kind\":" +
                        cue::quote_json_string(tag) + ",\"event\":" + cue::quote_json_string(event.id) + '}';
            }
        }
    }
    json += "]}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
    return 0;
}

/// @brief 失敗時も stdout の一行で Cook の呼出元へ診断を返す
int respond_status(bool a_isSuccess, std::string_view a_message)
{
    const auto json = "{\"schemaVersion\":1,\"success\":" + std::string(a_isSuccess ? "true" : "false") +
                      ",\"message\":" + cue::quote_json_string(a_message) + "}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
    return a_isSuccess ? 0 : 1;
}
} // namespace

/// @brief アセットの検証と Cook を独立したホスト Process で実行する
int wmain(int a_count, wchar_t **a_arguments)
{
    try
    {
        auto arguments = read_arguments(a_count, a_arguments);
        if (const auto *error = arguments.try_error())
        {
            return respond_status(false, error->operation);
        }
        auto createdFiles = cue::create_windows_file_system();
        if (const auto *error = createdFiles.try_error())
        {
            return respond_status(false, error->operation);
        }

        auto files = createdFiles.take_value();
        const auto &values = *arguments.try_value();
        const std::wstring_view command(a_arguments[1]);
        if (command == L"index-assets" && values.contains("--input") && values.contains("--output") &&
            values.size() == (values.contains("--pack") ? 3u : 2u))
        {
            const auto indexed = cue::index_assets(values.at("--input"), values.at("--output"),
                                                   values.contains("--pack") ? values.at("--pack") : std::string{});
            return indexed.has_value() ? 0 : respond_status(false, indexed.try_error()->operation);
        }
        if ((command == L"expand-prefab" || command == L"expand-scene") && values.size() == 2 &&
            values.contains("--content") && values.contains("--input"))
        {
            // PowerShell が準備した一時ファイルだけを展開する。制作ファイルは上書きしない
            const auto root = cue::Path::create(values.at("--content"));
            const auto path = cue::Path::create(values.at("--input"));
            if (!root.has_value() || !path.has_value() || !root.try_value()->is_absolute() ||
                !path.try_value()->is_absolute() || path.try_value()->extension() != ".tmp")
            {
                return respond_status(false, "AssetCooker.nested.path");
            }
            const auto bytes = files->read_all(*path.try_value(), cue::Scene::k_maxFileBytes);
            if (!bytes.has_value())
            {
                return respond_status(false, bytes.try_error()->operation);
            }
            const auto &data = *bytes.try_value();
            if (command == L"expand-scene")
            {
                const auto scene =
                    cue::Scene::parse({data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()});
                if (!scene.has_value())
                {
                    return respond_status(false, scene.try_error()->operation);
                }
                const auto updated = cue::resolve_scene_prefabs(*files, *root.try_value(), *scene.try_value());
                if (!updated.has_value())
                {
                    return respond_status(false, updated.try_error()->operation);
                }
                if (!*updated.try_value())
                {
                    return respond_status(true, "");
                }
                const auto serialized = (**updated.try_value()).serialize();
                if (!serialized.has_value())
                {
                    return respond_status(false, serialized.try_error()->operation);
                }
                const auto saved =
                    files->replace_file(*path.try_value(), std::as_bytes(std::span{*serialized.try_value()}));
                return saved.has_value() ? respond_status(true, "")
                                         : respond_status(false, saved.try_error()->operation);
            }
            auto prefab =
                cue::Prefab::parse({data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()});
            if (!prefab.has_value())
            {
                return respond_status(false, prefab.try_error()->operation);
            }
            auto resolved = cue::resolve_nested_prefab(*files, *root.try_value(), prefab.take_value());
            if (!resolved.has_value())
            {
                return respond_status(false, resolved.try_error()->operation);
            }
            auto revision = resolved.try_value()->capture_revision();
            if (!revision.has_value())
            {
                return respond_status(false, revision.try_error()->operation);
            }
            const auto saved =
                files->replace_file(*path.try_value(), std::as_bytes(std::span{(*revision.try_value())->text()}));
            return saved.has_value() ? respond_status(true, "") : respond_status(false, saved.try_error()->operation);
        }
        if (command == L"validate-audio" && values.size() == 1 && values.contains("--input"))
        {
            const auto path = cue::Path::create(values.at("--input"));
            if (!path.has_value() || !path.try_value()->is_absolute())
            {
                return respond_status(false, "AssetCooker.validate_audio.absolute_path");
            }
            const auto valid = cue::validate_audio_definition(*files, *path.try_value());
            return valid.has_value() ? respond_status(true, "") : respond_status(false, valid.try_error()->operation);
        }
        if (command == L"validate-app" && values.contains("--input") &&
            (values.size() == 1 || (values.size() == 2 && values.contains("--post-process"))))
        {
            // 配布前に起動側と同じ規則で検査する。未作成の入力設定は既定の空マップとして扱う
            const auto path = cue::Path::create(values.at("--input"));
            if (!path.has_value() || !path.try_value()->is_absolute())
            {
                return respond_status(false, "AssetCooker.validate_app.absolute_path");
            }
            const auto input = cue::load_input_settings(*files, *path.try_value());
            if (const auto *error = input.try_error())
            {
                return respond_status(false, error->operation);
            }
            if (const auto post = values.find("--post-process");
                post != values.end() && !cue::parse_scene_post_process(post->second))
            {
                return respond_status(false, "GameStartup.post_process");
            }
            return respond_status(true, "");
        }
        if ((command == L"validate-components" || command == L"validate-colliders" ||
             command == L"validate-controllers") && values.size() == 1 &&
            (values.contains("--scene") || values.contains("--prefab")))
        {
            // Pack に収録する本文の複製を読み、親の Scale も含めて Editor と同じ経路で検証する
            const auto path = cue::Path::create(values.begin()->second);
            if (!path.has_value() || !path.try_value()->is_absolute())
            {
                return respond_status(false, "AssetCooker.validate_colliders.absolute_path");
            }
            const auto bytes = files->read_all(*path.try_value(), cue::Scene::k_maxFileBytes);
            if (const auto *error = bytes.try_error())
            {
                return respond_status(false, error->operation);
            }
            const auto &data = *bytes.try_value();
            const std::string_view text(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size());
            if (values.contains("--prefab"))
            {
                const auto prefab = cue::Prefab::parse(text);
                if (prefab.has_value() && command == L"validate-controllers")
                {
                    return respond_scene_metadata(prefab.try_value()->objects());
                }
                return respond_status(prefab.has_value(), prefab.has_value() ? "" : prefab.try_error()->operation);
            }
            const auto scene = cue::Scene::parse(text);
            if (scene.has_value() && (command == L"validate-controllers" || command == L"validate-components"))
            {
                return respond_scene_metadata(*scene.try_value());
            }
            return respond_status(scene.has_value(), scene.has_value() ? "" : scene.try_error()->operation);
        }
        if (command == L"catalog-render-assets" && values.size() == 1 && values.contains("--content"))
        {
            const auto path = cue::Path::create(values.at("--content"));
            if (!path.has_value() || !path.try_value()->is_absolute())
            {
                return respond_status(false, "AssetCooker.absolute_content");
            }
            auto catalog = cue::AssetCatalog::load(*files, *path.try_value());
            if (const auto *error = catalog.try_error())
            {
                return respond_status(false, error->operation);
            }
            const auto rendered = respond_render_assets(*files, *catalog.try_value());
            if (const auto *error = rendered.try_error())
            {
                return respond_status(false, error->operation);
            }
            return 0;
        }
        if (command == L"cook-tables")
        {
            auto tables = cook_tables(*files, values);
            if (const auto *error = tables.try_error())
            {
                return respond_status(false, error->operation);
            }
            respond_tables(*tables.try_value());
            return 0;
        }
        if (command == L"cook-dds" && values.contains("--source") && values.contains("--output") &&
            values.contains("--color-space"))
        {
            const bool prefilter = values.contains("--specular-ibl") && values.at("--specular-ibl") == "true";
            if (values.size() != (prefilter ? 4u : 3u))
            {
                return respond_status(false, "AssetCooker.cook_dds.arguments");
            }
            const auto cooked = cook_dds(*files, values.at("--source"), values.at("--output"),
                                         values.at("--color-space"), prefilter);
            return respond_status(cooked.has_value(), cooked.has_value() ? "Cooked DDS" : cooked.try_error()->operation);
        }
        if (command == L"cook-diffuse-ibl" && values.size() == 1 && values.contains("--source"))
        {
            const auto coefficients = cook_diffuse_ibl(*files, values.at("--source"));
            return respond_status(coefficients.has_value(), coefficients.has_value() ? *coefficients.try_value()
                                                                                      : coefficients.try_error()->operation);
        }
        return respond_status(false, "AssetCooker.arguments");
    }
    catch (...)
    {
        // Allocation 失敗の境界でも追加確保を行わず、Protocol の形だけを保持する
        std::fputs("{\"schemaVersion\":1,\"success\":false,\"message\":\"AssetCooker.exception\"}\n", stdout);
        return 2;
    }
}
