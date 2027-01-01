#include <Scene/PrefabUpdate.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Foundation/StableId.h>
#include <Scene/Prefab.h>

namespace cue
{
namespace
{
using object = SceneObjectDescriptor;
using prefab_edit::generateId;
using generateElement = std::function<Result<std::string>(std::string_view, std::string_view)>;
using prefab_edit::map_references;
using prefab_edit::objectIds;

/// @brief 原本に対して変更していない値だけを引き継ぐ。同じ項目を両方で編集した場合は配置を優先する
template <typename T> void inherit(T &a_local, const T &a_base, const T &a_next)
{
    if (a_local == a_base)
    {
        a_local = a_next;
    }
}

/// @brief 単独の項目を編集したために同じ Component の別の値まで固定しない
template <typename T, typename... Fields>
void inherit_fields(T &a_local, const T &a_base, const T &a_next, Fields... a_fields)
{
    (inherit(a_local.*a_fields, a_base.*a_fields, a_next.*a_fields), ...);
}

/// @brief 同じ枠への独立した追加や、片側の削除と他方の編集はどちらも捨てない
template <typename T, typename Fields>
void merge_component(std::string &a_conflict, std::string_view a_name, std::optional<T> &a_local,
                     const std::optional<T> &a_base, const std::optional<T> &a_next, const Fields &a_fields)
{
    if (a_local == a_base)
    {
        a_local = a_next;
    }
    else if (a_next != a_base && a_local != a_next)
    {
        if (a_local && a_base && a_next)
        {
            a_fields([&](std::string_view, auto a_member)
                     { inherit((*a_local).*a_member, (*a_base).*a_member, (*a_next).*a_member); });
        }
        else if (a_conflict.empty())
        {
            a_conflict = a_name;
        }
    }
}

/// @brief 追加と削除は永続 ID で比較する。ローカルで並べ替えたリストは順序を保持する
template <typename T, typename Merge>
std::string merge_items(std::vector<T> &a_local, const std::vector<T> &a_base, const std::vector<T> &a_next,
                        std::string T::*a_key, const Merge &a_merge)
{
    if (a_local == a_base)
    {
        a_local = a_next;
        return {};
    }
    if (a_next == a_base || a_local == a_next)
    {
        return {};
    }
    const bool followsOrder = std::ranges::equal(a_local, a_base, {}, a_key, a_key);
    for (const auto &base : a_base)
    {
        const auto &id = base.*a_key;
        auto local = std::ranges::find(a_local, id, a_key);
        const auto next = std::ranges::find(a_next, id, a_key);
        if (local == a_local.end())
        {
            if (next != a_next.end() && *next != base)
            {
                return id;
            }
        }
        else if (next == a_next.end())
        {
            if (*local != base)
            {
                return id;
            }
            a_local.erase(local);
        }
        else if (auto conflict = a_merge(*local, base, *next); !conflict.empty())
        {
            return id + "." + conflict;
        }
    }
    for (const auto &next : a_next)
    {
        const auto &id = next.*a_key;
        if (std::ranges::find(a_base, id, a_key) != a_base.end())
        {
            continue;
        }
        const auto local = std::ranges::find(a_local, id, a_key);
        if (local == a_local.end())
        {
            a_local.push_back(next);
        }
        else if (*local != next)
        {
            return id;
        }
    }
    if (followsOrder)
    {
        for (std::size_t i = 0; i < a_next.size(); ++i)
        {
            auto row = std::ranges::find(a_local, a_next[i].*a_key, a_key);
            std::iter_swap(a_local.begin() + i, row);
        }
    }
    return {};
}

/// @brief Script の型や Property の型が変更されたときに旧型の編集値を流用しない
std::string merge_script(ScriptDescriptor &a_local, const ScriptDescriptor &a_base, const ScriptDescriptor &a_next)
{
    if (a_local == a_base)
    {
        a_local = a_next;
        return {};
    }
    if (a_next == a_base || a_next == a_local)
    {
        return {};
    }
    if (a_base.typeId != a_local.typeId || a_base.typeId != a_next.typeId)
    {
        return "type";
    }
    inherit_fields(a_local, a_base, a_next, &ScriptDescriptor::isEnabled, &ScriptDescriptor::schemaVersion);
    return merge_items(a_local.properties, a_base.properties, a_next.properties, &ScriptPropertyValue::propertyId,
                       [](auto &a_value, const auto &a_old, const auto &a_new) -> std::string
                       {
                           if (a_value != a_old && a_new != a_old && a_value.kind != a_new.kind)
                           {
                               return "type";
                           }
                           inherit(a_value, a_old, a_new);
                           return {};
                       });
}

/// @brief 削除対象に編集が残っていないかを調べる。比較する両側の ID は同じ空間に揃えておく
bool same_definition(const object &a_left, const object &a_right)
{
    return a_left.name == a_right.name && a_left.isActive == a_right.isActive &&
           a_left.parentObjectId == a_right.parentObjectId &&
           a_left.transform->position == a_right.transform->position &&
           a_left.transform->rotation == a_right.transform->rotation &&
           a_left.transform->scale == a_right.transform->scale && a_left.camera == a_right.camera &&
           a_left.mesh == a_right.mesh && a_left.scripts == a_right.scripts && a_left.material == a_right.material &&
           a_left.materialSlotOverrides == a_right.materialSlotOverrides && a_left.collider == a_right.collider &&
           a_left.rigidBody == a_right.rigidBody && a_left.pointLight == a_right.pointLight &&
           a_left.directionalLight == a_right.directionalLight && a_left.spotLight == a_right.spotLight &&
           a_left.audioSource == a_right.audioSource && a_left.effect == a_right.effect &&
           a_left.line == a_right.line && a_left.gameUi == a_right.gameUi && a_left.navigation == a_right.navigation &&
           a_left.spline == a_right.spline;
}

/// @brief 通常配置ではルートの姿勢を保護し、継承元の場合はルートも項目ごとの更新対象にする
std::string merge_object(object &a_local, const object &a_base, const object &a_next, bool a_isBase)
{
    inherit_fields(a_local, a_base, a_next, &object::name, &object::isActive, &object::parentObjectId);
    if (a_isBase || a_base.parentObjectId)
    {
        using transform = math::floatTransform;
        inherit_fields(*a_local.transform, *a_base.transform, *a_next.transform, &transform::position,
                       &transform::rotation, &transform::scale);
    }
    std::string conflict;
    // 同じ Controller を別に読み込んだ場合も内容で判定する
    if (a_local.mesh && a_base.mesh && a_next.mesh)
    {
        const auto &base = a_base.mesh->controller;
        const auto &local = a_local.mesh->controller;
        if (local == base || (local && base && *local == *base))
        {
            a_local.mesh->controller = a_next.mesh->controller;
        }
    }
    prefab_edit::visit_components(
        [&](std::string_view a_name, auto a_slot, const auto &a_fields)
        { merge_component(conflict, a_name, a_local.*a_slot, a_base.*a_slot, a_next.*a_slot, a_fields); });
    if (!conflict.empty())
    {
        return conflict;
    }
    const auto slot = merge_items(a_local.materialSlotOverrides, a_base.materialSlotOverrides,
                                  a_next.materialSlotOverrides, &SceneMaterialSlotOverride::slotId,
                                  [](auto &a_slot, const auto &a_old, const auto &a_new)
                                  {
                                      inherit(a_slot, a_old, a_new);
                                      return std::string{};
                                  });
    if (!slot.empty())
    {
        return "MaterialSlot." + slot;
    }
    const auto script =
        merge_items(a_local.scripts, a_base.scripts, a_next.scripts, &ScriptDescriptor::instanceId, merge_script);
    return script.empty() ? std::string{} : "Script." + script;
}

} // namespace

/// @brief 元の ID を配置先へ変換する。対応しない参照は別の配置に偶然一致しないよう印を付ける
void prefab_edit::map_references(object &a_object, const objectIds &a_ids)
{
    const auto remap = [&](std::string &a_id)
    {
        if (a_id.empty())
        {
            return;
        }
        const auto target = a_ids.find(a_id);
        a_id = target == a_ids.end() ? "missing:" + a_id : target->second;
    };
    if (a_object.parentObjectId)
    {
        remap(*a_object.parentObjectId);
    }
    if (a_object.camera && a_object.camera->rail)
    {
        remap(a_object.camera->rail->splineId);
        remap(a_object.camera->rail->lookAtId);
    }
    for (auto &script : a_object.scripts)
    {
        for (auto &property : script.properties)
        {
            if (property.kind == ScriptPropertyKind::Object)
            {
                remap(property.text);
            }
        }
    }
}

namespace
{

/// @brief 配置時の割り当て ID を再使用し、原本に追加された Script にだけ新しい ID を発行する
Result<void> match_scripts(object &a_base, object &a_next, PrefabObjectLink &a_link, const generateElement &a_generate)
{
    std::vector<PrefabScriptLink> links;
    for (auto &script : a_next.scripts)
    {
        const auto found = std::ranges::find(a_link.scripts, script.instanceId, &PrefabScriptLink::sourceId);
        if (found != a_link.scripts.end())
        {
            links.push_back(*found);
        }
        else
        {
            // Script の ID は Object 内で一意。同じ割り当て ID を持つ別の子とは区別する
            auto id = a_generate(a_link.placementId, a_link.sourceObjectId + ":" + script.instanceId);
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            links.push_back({script.instanceId, id.take_value()});
        }
        script.instanceId = links.back().placedId;
    }
    if (a_link.scripts.size() != a_base.scripts.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.update.script_mapping:" + a_base.name});
    }
    for (auto &script : a_base.scripts)
    {
        const auto found = std::ranges::find(a_link.scripts, script.instanceId, &PrefabScriptLink::sourceId);
        if (found == a_link.scripts.end())
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "Prefab.update.script_mapping:" + a_base.name});
        }
        script.instanceId = found->placedId;
    }
    a_link.scripts = std::move(links);
    return Result<void>::success();
}

using indices = std::unordered_map<std::string, std::size_t>;

/// @brief 照合前後の配列順と無関係に元の Object を引く
indices index_objects(const SceneDescriptor &a_scene)
{
    indices result;
    for (std::size_t i = 0; i < a_scene.objects.size(); ++i)
    {
        result.emplace(a_scene.objects[i].objectId, i);
    }
    return result;
}

/// @brief 競合した配置と項目を特定できる診断を Host に返す
Result<void> conflict(const object &a_item, const std::string &a_reason)
{
    return Result<void>::failure({ErrorCategory::InvalidState,
                                  "Prefab.update.conflict: " + a_item.name + " (" + a_item.objectId + ") " + a_reason});
}

/// @brief 配置単位で同じ変換表を使い、親より先に現れる子や前方参照も解決する
Result<void> update_placement(SceneDescriptor &a_scene, const indices &a_placed, const SceneDescriptor &a_base,
                              const SceneDescriptor &a_source, const indices &a_next,
                              const std::shared_ptr<const PrefabRevision> &a_revision,
                              const generateElement &a_generate, std::unordered_set<std::string> &a_removed,
                              std::size_t &a_available)
{
    const auto &sample = a_scene.objects[a_placed.begin()->second];
    const auto placementId = sample.prefabLink->placementId;
    const auto previous = index_objects(a_base);
    objectIds ids;
    for (const auto &[id, index] : a_placed)
    {
        const auto &item = a_scene.objects[index];
        if (!previous.contains(id))
        {
            return conflict(item, "source mapping");
        }
        ids.emplace(id, item.objectId);
    }
    for (const auto &item : a_source.objects)
    {
        if (!previous.contains(item.objectId))
        {
            // 追加する子には最低でも Object 行と配置情報が必要。大量展開の前に保存不能な場合を除く
            constexpr auto k_fields = std::string_view("\n[object ]\nname=\nactive=true\nprefab.link=|||transform\n");
            const auto minimum = k_fields.size() + item.name.size() + placementId.size() + a_source.sceneId.size() +
                                 2 * item.objectId.size();
            if (minimum > a_available)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.update.scene_size_limit"});
            }
            a_available -= minimum;
            auto id = a_generate(placementId, item.objectId);
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            ids.emplace(item.objectId, id.take_value());
        }
    }

    for (const auto &original : a_base.objects)
    {
        const auto current = a_placed.find(original.objectId);
        const auto incoming = a_next.find(original.objectId);
        if (current == a_placed.end())
        {
            // 配置側で消した子は復活させない。削除と更新が重なった場合は利用者に委ねる
            if (incoming != a_next.end() && !same_definition(original, a_source.objects[incoming->second]))
            {
                return conflict(sample, "deleted locally: " + original.name + " (" + original.objectId + ")");
            }
            continue;
        }
        auto &local = a_scene.objects[current->second];
        auto &link = *local.prefabLink;
        auto base = original;
        auto next = incoming == a_next.end() ? object{} : a_source.objects[incoming->second];
        auto matched = match_scripts(base, next, link, a_generate);
        if (!matched.has_value())
        {
            return matched;
        }
        map_references(base, ids);
        if (incoming == a_next.end())
        {
            if (!same_definition(local, base))
            {
                return conflict(local, "deleted in Prefab");
            }
            a_removed.insert(local.objectId);
            continue;
        }
        map_references(next, ids);
        if (auto field = merge_object(local, base, next, placementId == a_scene.prefabBasePlacementId); !field.empty())
        {
            return conflict(local, field);
        }
        link.baseline = a_revision;
        link.components = prefab_component_kinds(next);
        if (next.parentObjectId)
        {
            local.prefabSourceId.reset();
        }
        else
        {
            local.prefabSourceId = link.prefabId;
        }
    }

    // 新規の子は既存 Object の順序を変えず末尾へ追加する。配置ごとに異なる ID を使う
    for (const auto &item : a_source.objects)
    {
        if (previous.contains(item.objectId))
        {
            continue;
        }
        auto added = item;
        added.objectId = ids.at(item.objectId);
        auto &link = added.prefabLink.emplace();
        link.placementId = placementId;
        link.prefabId = a_source.sceneId;
        link.sourceObjectId = item.objectId;
        link.baseline = a_revision;
        link.components = prefab_component_kinds(item);
        if (!item.parentObjectId)
        {
            added.prefabSourceId = a_source.sceneId;
        }
        object empty;
        auto matched = match_scripts(empty, added, link, a_generate);
        if (!matched.has_value())
        {
            return matched;
        }
        map_references(added, ids);
        a_scene.objects.push_back(std::move(added));
    }
    return Result<void>::success();
}

} // namespace

/// @brief 他の配置やローカル追加の子、Timeline が削除対象を参照している場合も全体を取り消す
Result<void> prefab_edit::check_references(const SceneDescriptor &a_scene,
                                           const std::unordered_set<std::string> &a_removed,
                                           const std::string &a_prefabId)
{
    const auto objects = index_objects(a_scene);
    for (const auto &item : a_scene.objects)
    {
        const auto broken = [&](const std::string &a_id)
        {
            return !a_id.empty() &&
                   (a_removed.contains(a_id) ||
                    (item.prefabLink && item.prefabLink->prefabId == a_prefabId && !objects.contains(a_id)));
        };
        if (item.parentObjectId && broken(*item.parentObjectId))
        {
            return conflict(item, "missing parent: " + *item.parentObjectId);
        }
        if (item.camera && item.camera->rail &&
            (broken(item.camera->rail->splineId) || broken(item.camera->rail->lookAtId)))
        {
            return conflict(item, "missing camera rail target");
        }
        for (const auto &script : item.scripts)
        {
            for (const auto &property : script.properties)
            {
                if (property.kind == ScriptPropertyKind::Object && broken(property.text))
                {
                    return conflict(item, "missing target: " + script.typeId + "." + property.propertyId + " " +
                                              property.text);
                }
            }
        }
    }
    for (const auto &timeline : a_scene.timelines)
    {
        if (a_removed.contains(timeline.splineId) ||
            std::ranges::any_of(timeline.tracks,
                                [&](const auto &a_track) { return a_removed.contains(a_track.targetId); }))
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidState, "Prefab.update.missing_timeline_target:" + timeline.name});
        }
    }
    return Result<void>::success();
}

Result<void> prefab_edit::propagate(SceneDescriptor &a_descriptor, const SceneDescriptor &a_source,
                                    const std::shared_ptr<const PrefabRevision> &a_next, const generateId &a_generate,
                                    bool &a_changed)
{
    const auto &original = a_descriptor;
    // 対応が確定している配置だけを対象にする。未読込の Scene は開かず、旧形式も推測しない
    const auto linked = [&](const object &a_item)
    { return a_item.prefabLink && a_item.prefabLink->baseline && a_item.prefabLink->prefabId == a_source.sceneId; };
    std::vector<indices> placements;
    indices groups;
    std::unordered_set<std::string> reserved;
    for (std::size_t i = 0; i < original.objects.size(); ++i)
    {
        const auto &item = original.objects[i];
        reserved.insert(item.objectId);
        for (const auto &script : item.scripts)
        {
            reserved.insert(script.instanceId);
        }
        if (linked(item))
        {
            const auto &link = *item.prefabLink;
            const auto [group, added] = groups.emplace(link.placementId, placements.size());
            if (added)
            {
                placements.emplace_back();
            }
            placements[group->second].emplace(link.sourceObjectId, i);
        }
    }
    // 未保存の入れ子を複数回展開しても、新しい子と Script の対応は配置 ID と原本 ID から再現できる
    const auto generate = [&](std::string_view a_placement, std::string_view a_sourceId)
    {
        auto id = a_generate ? a_generate() : Result<std::string>::success(stable_id(a_placement, a_sourceId));
        if (id.has_value() && !reserved.insert(*id.try_value()).second)
        {
            return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.duplicate_id"});
        }
        return id;
    };

    const auto sourceIds = index_objects(a_source);
    std::unordered_set<std::string> removed;
    std::unordered_map<std::string_view, Prefab> bases;
    a_changed = false;
    auto available = Scene::k_maxFileBytes - a_next->text().size();
    for (const auto &placement : placements)
    {
        const auto &baseline = original.objects[placement.begin()->second].prefabLink->baseline->text();
        if (baseline == a_next->text())
        {
            // 基準値が一致しても対応表は別の保存欄。削除済みの子は要求せず、残る対応だけを検証する
            for (const auto &[id, index] : placement)
            {
                const auto found = sourceIds.find(id);
                const auto &item = original.objects[index];
                if (found == sourceIds.end())
                {
                    return conflict(item, "source mapping");
                }
                const auto &source = a_source.objects[found->second];
                const auto &scripts = item.prefabLink->scripts;
                if (scripts.size() != source.scripts.size() ||
                    std::ranges::any_of(source.scripts,
                                        [&](const auto &a_script)
                                        {
                                            return std::ranges::find(scripts, a_script.instanceId,
                                                                     &PrefabScriptLink::sourceId) == scripts.end();
                                        }))
                {
                    return conflict(item, "script mapping");
                }
            }
            continue;
        }
        auto base = bases.find(baseline);
        if (base == bases.end())
        {
            auto parsed = Prefab::parse_snapshot(baseline);
            if (!parsed.has_value() || parsed.try_value()->objects().descriptor().sceneId != a_source.sceneId)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.invalid_baseline"});
            }
            base = bases.emplace(baseline, parsed.take_value()).first;
        }
        auto result = update_placement(a_descriptor, placement, base->second.objects().descriptor(), a_source,
                                       sourceIds, a_next, generate, removed, available);
        if (!result.has_value())
        {
            return result;
        }
        a_changed = true;
    }
    std::erase_if(a_descriptor.objects, [&](const auto &a_item) { return removed.contains(a_item.objectId); });
    return check_references(a_descriptor, removed, a_source.sceneId);
}

} // namespace cue
