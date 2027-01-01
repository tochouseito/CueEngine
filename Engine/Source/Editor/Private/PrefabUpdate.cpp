#include <Editor/EditorApplication.h>

#include <algorithm>
#include <new>
#include <utility>

#include <Foundation/ScopedFlag.h>
#include <Scene/NestedPrefab.h>
#include <Scene/PrefabUpdate.h>

namespace cue
{
using object = SceneObjectDescriptor;

Result<void> EditorApplication::update_prefab(IFileSystem &a_files, const Path &a_file, std::string_view a_objectId)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Editor.prefab.update_requires_scene"});
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const auto &original = m_document->m_scene.descriptor();
        const auto selected = std::ranges::find(original.objects, a_objectId, &object::objectId);
        if (selected == original.objects.end() || !selected->prefabLink || !selected->prefabLink->baseline)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.missing_baseline"});
        }
        auto path = validate_file(a_files, a_file, false, true);
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        const auto prefab = load_prefab_source(a_files, *path.try_value());
        if (!prefab.has_value())
        {
            return Result<void>::failure(*prefab.try_error());
        }
        const auto &source = prefab.try_value()->objects().descriptor();
        if (source.sceneId != selected->prefabLink->prefabId)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Prefab.update.conflict:source ID changed"});
        }
        auto revision = prefab.try_value()->capture_revision();
        if (!revision.has_value())
        {
            return Result<void>::failure(*revision.try_error());
        }
        const auto next = revision.take_value();
        auto descriptor = original;
        bool changed = false;
        prefab_edit::generateId generate;
        if (!m_document->is_prefab())
        {
            generate = [this] { return generate_id(); };
        }
        auto result = prefab_edit::propagate(descriptor, source, next, generate, changed);
        if (!result.has_value() || !changed)
        {
            return result;
        }
        return commit_prefab_updates(std::move(descriptor), source.sceneId);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.prefab.update.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.prefab.update.callback"});
    }
}

Result<void> EditorApplication::update_all_prefabs(IFileSystem &a_files)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || (!m_config.contentRoot && !m_document->file()))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Editor.prefab.update_requires_scene"});
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const auto root = m_config.contentRoot ? *m_config.contentRoot : m_document->file()->parent();
        auto updated = resolve_scene_prefabs(a_files, root, m_document->m_scene, true);
        if (!updated.has_value())
        {
            return Result<void>::failure(*updated.try_error());
        }
        if (!*updated.try_value())
        {
            return Result<void>::success();
        }
        return commit_prefab_updates((**updated.try_value()).descriptor(), {});
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.prefab.update.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.prefab.update.callback"});
    }
}

Result<void> EditorApplication::commit_prefab_updates(SceneDescriptor a_descriptor, std::string_view a_sourceId)
{
    const auto &original = m_document->m_scene.descriptor();
    const auto linked = [&](const object &a_item)
    {
        return a_item.prefabLink && a_item.prefabLink->baseline &&
               (a_sourceId.empty() || a_item.prefabLink->prefabId == a_sourceId);
    };

    // 参照と全配置の照合を終えてから一回だけ Preview と履歴を更新する。保存は通常の明示操作に任せる
    SceneDocument::Command command;
    command.kind = SceneDocument::CommandKind::UpdatePrefab;
    command.formatBefore = original.formatVersion;
    command.selectedBefore = m_document->m_selected;
    if (std::ranges::find(a_descriptor.objects, command.selectedBefore, &object::objectId) !=
        a_descriptor.objects.end())
    {
        command.selectedAfter = command.selectedBefore;
    }
    const auto capture = [&](const SceneDescriptor &a_scene, auto &a_objects)
    {
        for (std::size_t i = 0; i < a_scene.objects.size(); ++i)
        {
            if (linked(a_scene.objects[i]))
            {
                a_objects.emplace_back(i, a_scene.objects[i]);
            }
        }
    };
    capture(original, command.structuralObjects);
    capture(a_descriptor, command.updatedObjects);
    return apply_added_objects(std::move(a_descriptor), std::move(command));
}
} // namespace cue
