#include <Scene/NestedPrefab.h>

#include <algorithm>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Foundation/TextParser.h>
#include <Platform/FileSystem.h>
#include <Scene/PrefabUpdate.h>

namespace cue
{
namespace
{
using descriptorResult = Result<SceneDescriptor>;
using sceneUpdate = Result<std::optional<Scene>>;
using fileIndex = std::unordered_map<std::string, std::optional<Path>>;

/// @brief ヘッダーだけで検索し、無関係なファイルの本文まで解析しない。重複 ID には候補を選ばない
Result<void> index_files(IFileSystem &a_files, const Path &a_root, std::stop_token a_stop, fileIndex &a_index)
{
    std::vector<Path> pending{a_root};
    while (!pending.empty())
    {
        const auto directory = std::move(pending.back());
        pending.pop_back();
        auto entries = a_files.list_directory(directory);
        if (!entries.has_value())
        {
            return Result<void>::failure(*entries.try_error());
        }
        for (const auto &path : *entries.try_value())
        {
            if (a_stop.stop_requested())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
            }
            if (path.utf8() == directory.utf8() || path.parent().utf8() != directory.utf8())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.nested.outside_root"});
            }
            auto info = a_files.stat(path);
            if (!info.has_value())
            {
                return Result<void>::failure(*info.try_error());
            }
            if (!*info.try_value())
            {
                continue;
            }
            const auto &file = **info.try_value();
            if (file.type == FileType::Directory)
            {
                pending.push_back(path);
                continue;
            }
            if (file.type != FileType::Regular || path.extension() != ".cueprefab")
            {
                continue;
            }
            const auto read = a_files.read_all(path, Scene::k_maxFileBytes);
            if (!read.has_value())
            {
                return Result<void>::failure(*read.try_error());
            }
            const auto &bytes = *read.try_value();
            std::string_view input(bytes.empty() ? "" : reinterpret_cast<const char *>(bytes.data()), bytes.size());
            if (input.starts_with("\xef\xbb\xbf"))
            {
                input.remove_prefix(3);
            }
            text::Lines lines(input);
            while (const auto row = lines.next())
            {
                if (row->text.starts_with('['))
                {
                    break;
                }
                const auto pair = row->key_value();
                if (pair && pair->key == "prefabId")
                {
                    const auto [entry, added] = a_index.try_emplace(std::string(pair->value), path);
                    if (!added)
                    {
                        entry->second.reset();
                    }
                    break;
                }
            }
        }
    }
    return Result<void>::success();
}

/// @brief 明示スタックで依存を後置順に処理する。同じ部品の複数配置は一回の更新で反映する
struct Pending final
{
    SceneDescriptor descriptor;
    std::vector<std::string> children;
    std::size_t index{};

    /// @brief Script の遅延参照と区別し、構成に含まれる配置だけを列挙する
    explicit Pending(SceneDescriptor a_descriptor, bool a_scene = false) : descriptor(std::move(a_descriptor))
    {
        std::unordered_set<std::string> seen;
        for (const auto &item : descriptor.objects)
        {
            if (item.prefabLink && (!a_scene || item.prefabLink->baseline) &&
                seen.insert(item.prefabLink->prefabId).second)
            {
                children.push_back(item.prefabLink->prefabId);
            }
        }
    }
};

/// @brief 参照元から問題のある ID までを示し、配置済みのデータやファイルを変更せずに終了する
descriptorResult dependency_error(const std::vector<Pending> &a_stack, std::string a_operation, std::string_view a_id)
{
    a_operation += ":";
    for (const auto &entry : a_stack)
    {
        a_operation += entry.descriptor.sceneId + " -> ";
    }
    a_operation += a_id;
    return descriptorResult::failure({ErrorCategory::InvalidArgument, std::move(a_operation)});
}

/// @brief Scene と Prefab で同じ依存探索と差分反映を使う。編集中の原本は一切書き換えない
descriptorResult resolve_links(IFileSystem &a_files, const Path &a_root, const SceneDescriptor &a_source,
                               std::string_view a_owner, std::stop_token a_stop, bool a_scene, bool a_allowDetached,
                               bool &a_changed)
{
    const auto &rootId = a_source.sceneId;
    if (a_owner == rootId)
    {
        return dependency_error({}, "Prefab.nested.cycle", rootId);
    }
    fileIndex files;
    auto indexed = index_files(a_files, a_root, a_stop, files);
    if (!indexed.has_value())
    {
        return descriptorResult::failure(*indexed.try_error());
    }
    std::unordered_set<std::string> active{rootId};
    std::unordered_map<std::string, Prefab> finished;
    std::vector<Pending> stack;
    stack.emplace_back(a_source, a_scene);
    while (!stack.empty())
    {
        if (a_stop.stop_requested())
        {
            return descriptorResult::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
        }
        auto &entry = stack.back();
        if (entry.index < entry.children.size())
        {
            const auto &id = entry.children[entry.index++];
            if (id == a_owner || active.contains(id))
            {
                return dependency_error(stack, "Prefab.nested.cycle", id);
            }
            if (finished.contains(id))
            {
                continue;
            }
            const auto found = files.find(id);
            // 原本を含まない旧プロジェクトの Scene 直下だけは、保存済みの配置で起動を許す
            if (found == files.end() && a_allowDetached && stack.size() == 1)
            {
                continue;
            }
            if (found == files.end() || !found->second)
            {
                return dependency_error(stack,
                                        found == files.end() ? "Prefab.nested.missing" : "Prefab.nested.duplicate", id);
            }
            auto child = Prefab::load(a_files, *found->second);
            if (!child.has_value())
            {
                return dependency_error(stack, child.try_error()->operation, id);
            }
            if (child.try_value()->objects().descriptor().sceneId != id)
            {
                return dependency_error(stack, "Prefab.nested.changed", id);
            }
            active.insert(id);
            stack.emplace_back(child.try_value()->objects().descriptor());
            continue;
        }

        // 子の内部リンクは子のファイルに限定し、親には直下の ID 対応と比較用の値だけを残す
        auto &descriptor = entry.descriptor;
        for (const auto &id : entry.children)
        {
            const auto found = finished.find(id);
            if (found == finished.end())
            {
                continue;
            }
            const auto &child = found->second;
            auto revision = child.capture_revision();
            if (!revision.has_value())
            {
                return descriptorResult::failure(*revision.try_error());
            }
            bool changed = false;
            auto update =
                prefab_edit::propagate(descriptor, child.objects().descriptor(), *revision.try_value(), {}, changed);
            if (!update.has_value())
            {
                return descriptorResult::failure(*update.try_error());
            }
            if (stack.size() == 1)
            {
                a_changed |= changed;
            }
        }
        if (stack.size() == 1)
        {
            return descriptorResult::success(std::move(descriptor));
        }
        const auto id = descriptor.sceneId;
        auto resolved = Prefab::compose(std::move(descriptor));
        if (!resolved.has_value())
        {
            return descriptorResult::failure(*resolved.try_error());
        }
        auto flat = Prefab::create(resolved.try_value()->objects().descriptor());
        if (!flat.has_value())
        {
            return descriptorResult::failure(*flat.try_error());
        }
        finished.emplace(id, flat.take_value());
        active.erase(id);
        stack.pop_back();
    }
    return descriptorResult::failure({ErrorCategory::InvalidState, "Prefab.nested.empty"});
}
} // namespace

Result<Prefab> resolve_nested_prefab(IFileSystem &a_files, const Path &a_root, Prefab a_source,
                                     std::string_view a_owner, std::stop_token a_stop)
{
    try
    {
        const auto &source = a_source.objects().descriptor();
        if (!a_source.has_nested() && source.sceneId != a_owner)
        {
            return Result<Prefab>::success(std::move(a_source));
        }
        bool changed = false;
        auto resolved = resolve_links(a_files, a_root, source, a_owner, a_stop, false, false, changed);
        return resolved.has_value() ? Prefab::compose(resolved.take_value())
                                    : Result<Prefab>::failure(*resolved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<Prefab>::failure({ErrorCategory::PlatformFailure, "Prefab.nested.allocation"});
    }
}

Result<std::optional<Scene>> resolve_scene_prefabs(IFileSystem &a_files, const Path &a_root, const Scene &a_scene,
                                                   bool a_requireSources, std::stop_token a_stop)
{
    try
    {
        // 比較元を持たない旧配置は更新できないので、検索も本文の複製も行わない
        const auto &source = a_scene.descriptor();
        if (std::ranges::none_of(source.objects,
                                 [](const auto &a_item) { return a_item.prefabLink && a_item.prefabLink->baseline; }))
        {
            return sceneUpdate::success(std::nullopt);
        }
        bool changed = false;
        auto resolved = resolve_links(a_files, a_root, source, {}, a_stop, true, !a_requireSources, changed);
        if (!resolved.has_value())
        {
            return sceneUpdate::failure(*resolved.try_error());
        }
        if (!changed)
        {
            return sceneUpdate::success(std::nullopt);
        }
        auto scene = Scene::create(resolved.take_value());
        return scene.has_value() ? sceneUpdate::success(scene.take_value()) : sceneUpdate::failure(*scene.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return sceneUpdate::failure({ErrorCategory::PlatformFailure, "Scene.prefab.allocation"});
    }
}
} // namespace cue
