#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <EditorUi/EditorUi.h>
#include <Scene/SceneObjectKey.h>
#include <ScriptPlay/PlayClient.h>

namespace cue
{
/// @brief Play 中だけの選択と Scene 配列を保持する。起動時の編集正本や Undo には書き込まない
struct EditorPlayHierarchy final
{
    std::vector<EditorPlayGroup> groups;
    std::string selection;

    /// @brief 起動または Debug Play 再実行時に前の Session の要求番号と選択を破棄する
    void begin(const SceneDescriptor &a_initial, std::string_view a_selected)
    {
        groups = {{0, a_initial.name, 0, a_initial.objects.size()}};
        selection = a_selected;
    }

    /// @brief 構成が変化した時だけ表示用の親子配列を再構築し、継続する実体の確定済み Property を残す
    void synchronize(const PlayViewSnapshot &a_view, SceneDescriptor &a_scene,
                     std::vector<std::optional<std::size_t>> &a_parents,
                     std::unordered_map<std::string, std::size_t> &a_indices)
    {
        const std::size_t startup = a_view.hasStartupScene ? 1 : 0;
        if (groups.size() == a_view.loadedScenes.size() + startup && (!startup || !groups.front().ticket) &&
            std::equal(a_view.loadedScenes.begin(), a_view.loadedScenes.end(), groups.begin() + startup,
                       [](const auto &a_sceneView, const auto &a_group) { return a_sceneView.ticket == a_group.ticket; }))
        {
            return;
        }
        std::vector<SceneObjectDescriptor> objects;
        std::vector<std::optional<std::size_t>> parents;
        std::vector<EditorPlayGroup> next;
        if (startup && !groups.empty() && !groups.front().ticket)
        {
            next.push_back(groups.front());
            const auto count = next.front().count;
            objects.insert(objects.end(), a_scene.objects.begin(), a_scene.objects.begin() + count);
            parents.assign(count, std::nullopt);
            if (!a_parents.empty())
            {
                std::copy_n(a_parents.begin(), count, parents.begin());
            }
        }
        for (const auto &entry : a_view.loadedScenes)
        {
            const auto &definition = entry.definition->descriptor();
            const auto localParents = entry.definition->parents();
            const auto first = objects.size();
            next.push_back({entry.ticket, definition.name, first, definition.objects.size()});
            for (std::size_t i = 0; i < definition.objects.size(); ++i)
            {
                auto object = definition.objects[i];
                object.objectId = make_scene_object_key(entry.ticket, object.objectId);
                if (object.parentObjectId)
                {
                    object.parentObjectId = make_scene_object_key(entry.ticket, *object.parentObjectId);
                }
                const auto old = a_indices.find(object.objectId);
                if (old != a_indices.end())
                {
                    object.scripts = a_scene.objects[old->second].scripts;
                }
                objects.push_back(std::move(object));
                parents.push_back(!localParents.empty() && localParents[i]
                                      ? std::optional<std::size_t>(first + *localParents[i]) : std::nullopt);
            }
        }
        if (!startup)
        {
            // 空・IBL の所有元は子と同じ要求順。未設定の Scene へ切り替えたら前の環境を破棄する
            const auto *active = a_view.loadedScenes.empty() ? nullptr : &a_view.loadedScenes.front().definition->descriptor();
            a_scene.skybox = active ? active->skybox : std::nullopt;
            a_scene.ambientLight = active ? active->ambientLight : std::nullopt;
        }
        if (!std::ranges::any_of(objects, [&](const auto &a_object) { return a_object.objectId == selection; }))
        {
            selection.clear();
        }
        a_scene.objects = std::move(objects);
        groups = std::move(next);
        a_parents = std::move(parents);
        a_indices.clear();
    }
};
} // namespace cue
