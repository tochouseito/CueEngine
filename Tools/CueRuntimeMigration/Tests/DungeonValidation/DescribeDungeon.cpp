#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <Foundation/Windows/UtfConversion.h>
#include <Scene/Prefab.h>
#include <ScriptRuntime/Windows/WindowsGameModule.h>

namespace
{
/// @brief 保存形式を往復し、型、値、添付順、Prefab 参照が保たれて実登録に解決することを確認する
bool check_objects(const cue::Scene &a_before, const cue::Scene &a_after, const cue::RuntimeGameModule &a_module)
{
    const auto &scene = a_before.descriptor();
    const auto &after = a_after.descriptor();
    if (scene.sceneId != after.sceneId || scene.objects.size() != after.objects.size())
    {
        return false;
    }
    for (std::size_t index = 0; index < scene.objects.size(); ++index)
    {
        const auto &object = scene.objects[index];
        const auto &restored = after.objects[index];
        if (object.objectId != restored.objectId || object.scripts != restored.scripts ||
            object.prefabSourceId != restored.prefabSourceId)
        {
            return false;
        }
        for (const auto &script : object.scripts)
        {
            const auto &types = a_module.types();
            const auto type = std::ranges::find(types, script.typeId, &cue::ScriptTypeDescriptor::typeId);
            if (type == types.end() || script.schemaVersion != type->schemaVersion ||
                !cue::validate_script_binding(script, *type).has_value())
            {
                std::fprintf(stderr, "Invalid type in %s: %s\n", object.name.c_str(), script.typeId.c_str());
                return false;
            }
            for (const auto &setting : script.properties)
            {
                const auto *property = type->find_property(setting.propertyId);
                if (!property || !cue::script_property_accepts(*property, setting))
                {
                    std::fprintf(stderr, "Rejected %s.%s\n", script.typeId.c_str(), setting.propertyId.c_str());
                    return false;
                }
            }
            std::printf("script\t%s\t%s\t%s\t%s\t%zu\n", scene.sceneId.c_str(), object.objectId.c_str(),
                        script.instanceId.c_str(), script.typeId.c_str(), script.properties.size());
        }
    }
    return true;
}

/// @brief 元のファイルを上書きせず、現在の Engine の保存・再読込処理をメモリ上で実行する
template <typename T, typename GetScene>
bool round_trip(const std::string &a_text, const cue::RuntimeGameModule &a_module, GetScene a_scene)
{
    auto original = T::parse(a_text);
    if (!original.has_value())
    {
        std::fprintf(stderr, "Parse failed: %s\n", original.try_error()->operation.c_str());
        return false;
    }
    const auto serialized = original.try_value()->serialize();
    if (!serialized.has_value())
    {
        return false;
    }
    auto loaded = T::parse(*serialized.try_value());
    return loaded.has_value() && check_objects(a_scene(*original.try_value()), a_scene(*loaded.try_value()), a_module);
}

/// @brief Scene と Prefab で共通の Object 検証を利用する
bool check_document(const std::filesystem::path &a_file, const cue::RuntimeGameModule &a_module)
{
    const auto size = std::filesystem::file_size(a_file);
    if (size == 0 || size > cue::Scene::k_maxFileBytes)
    {
        return false;
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream input(a_file, std::ios::binary);
    if (!input.read(text.data(), static_cast<std::streamsize>(size)))
    {
        return false;
    }
    if (a_file.extension() == ".cueprefab")
    {
        return round_trip<cue::Prefab>(text, a_module, [](const cue::Prefab &a_prefab) -> const cue::Scene &
                                       { return a_prefab.objects(); });
    }
    return round_trip<cue::Scene>(text, a_module,
                                  [](const cue::Scene &a_scene) -> const cue::Scene & { return a_scene; });
}
} // namespace

/// @brief Development の実 DLL を Play と同じ Loader に通し、検証する永続情報を出力する
int wmain(int a_count, wchar_t **a_arguments)
{
    if (a_count < 3)
    {
        return 1;
    }
    auto input = cue::utf16_to_utf8(a_arguments[1]);
    if (!input.has_value())
    {
        return 1;
    }
    auto path = cue::Path::create(*input.try_value());
    if (!path.has_value())
    {
        return 1;
    }
    auto loaded = cue::load_windows_game_module(*path.try_value(), cue::ScriptConfiguration::Development);
    if (const auto *error = loaded.try_error())
    {
        std::fprintf(stderr, "Module validation failed: %s\n", error->operation.c_str());
        return 1;
    }
    const auto module = loaded.take_value();
    std::printf("abi\t%u\n", module->api().abiVersion);
    const auto &types = module->types();
    for (std::size_t index = 0; index < types.size(); ++index)
    {
        const auto &type = types[index];
        // 型ごとの生成と返却を確認する。開始・更新は実際の World がある App 側で行う
        const auto &api = module->api();
        CueScriptInstance instance{};
        if (api.create(api.context, static_cast<std::uint32_t>(index), &instance).code != 0 ||
            api.destroy(api.context, instance).code != 0)
        {
            std::fprintf(stderr, "Instance check failed: %s\n", type.typeId.c_str());
            return 1;
        }
        std::printf("type\t%s\t%u\n", type.typeId.c_str(), type.schemaVersion);
        for (const auto &property : type.properties)
        {
            const auto tag = cue::script_property_format(property.kind).tag;
            std::printf("field\t%s\t%s\t%.*s\t%u\t%d", type.typeId.c_str(), property.propertyId.c_str(),
                        static_cast<int>(tag.size()), tag.data(), static_cast<unsigned>(property.assetKind),
                        property.can_edit() ? 1 : 0);
            // 未設定項目の初期値も照合する。文字列中の改行やタブは列区切りに混ぜない
            std::printf("\t%.17g\t%d\t", property.defaultNumber, property.defaultBoolean ? 1 : 0);
            for (const unsigned char byte : property.defaultText)
            {
                std::printf("%02x", static_cast<unsigned>(byte));
            }
            for (const float component : property.defaultVector)
            {
                std::printf("\t%.9g", static_cast<double>(component));
            }
            for (const auto &option : property.options)
            {
                std::printf("\t%s", option.id.c_str());
            }
            std::putchar('\n');
        }
    }
    for (int index = 2; index < a_count; ++index)
    {
        if (!check_document(a_arguments[index], *module))
        {
            std::fprintf(stderr, "Document check failed: %ls\n", a_arguments[index]);
            return 1;
        }
    }
    return 0;
}
