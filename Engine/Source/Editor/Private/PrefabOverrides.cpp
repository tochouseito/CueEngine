#include <Editor/PrefabOverrides.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Editor/EditorApplication.h>
#include <Foundation/ScopedFlag.h>
#include <Scene/NestedPrefab.h>
#include <Scene/PrefabUpdate.h>

namespace cue
{
namespace
{
using object = SceneObjectDescriptor;
using prefab_edit::objectIds;
using objectList = std::vector<object>;
using stringSet = std::unordered_set<std::string>;

/// @brief 原本も配置先の ID 空間に直す。削除済みの要素には保存できない一時キーを割り当てる
struct Placement final
{
    std::string id;
    std::shared_ptr<const PrefabRevision> revision;
    bool isVariantBase = false;
    SceneDescriptor source;
    objectList local;
    objectIds toScene;
    stringSet members;
};

/// @brief 同じ配置とその配下に追加した通常の子を集める。他の配置の境界では探索を止める
Result<Placement> collect(const SceneDescriptor &a_scene, const object &a_selected)
{
    using result = Result<Placement>;
    Placement data;
    data.id = a_selected.prefabLink->placementId;
    data.isVariantBase = a_scene.prefabBasePlacementId == data.id;
    data.revision = a_selected.prefabLink->baseline;
    auto parsed = Prefab::parse(data.revision->text());
    if (!parsed.has_value())
    {
        return result::failure(*parsed.try_error());
    }
    data.source = parsed.try_value()->objects().descriptor();
    std::unordered_map<std::string, const PrefabObjectLink *> links;
    std::unordered_multimap<std::string, const object *> children;
    std::vector<std::string> pending;
    for (const auto &item : a_scene.objects)
    {
        if (item.prefabLink && item.prefabLink->placementId == data.id)
        {
            links.emplace(item.prefabLink->sourceObjectId, &*item.prefabLink);
            data.toScene.emplace(item.prefabLink->sourceObjectId, item.objectId);
            pending.push_back(item.objectId);
        }
        else if (!item.prefabLink && !item.prefabSourceId && item.parentObjectId)
        {
            children.emplace(*item.parentObjectId, &item);
        }
    }
    for (std::size_t i = 0; i < pending.size(); ++i)
    {
        const auto [begin, end] = children.equal_range(pending[i]);
        for (auto it = begin; it != end; ++it)
        {
            pending.push_back(it->second->objectId);
        }
    }
    data.members.insert(pending.begin(), pending.end());
    for (const auto &item : a_scene.objects)
    {
        if (data.members.contains(item.objectId))
        {
            data.local.push_back(item);
        }
    }

    for (auto &item : data.source.objects)
    {
        const auto found = links.find(item.objectId);
        auto &link = item.prefabLink.emplace();
        if (found == links.end())
        {
            link.placementId = data.id;
            link.prefabId = data.source.sceneId;
            link.sourceObjectId = item.objectId;
            link.components = prefab_component_kinds(item);
            link.baseline = data.revision;
            data.toScene.emplace(item.objectId, "@" + item.objectId);
            for (const auto &script : item.scripts)
            {
                link.scripts.push_back({script.instanceId, "@" + script.instanceId});
            }
        }
        else
        {
            link = *found->second;
            links.erase(found);
        }
        if (link.scripts.size() != item.scripts.size())
        {
            return result::failure({ErrorCategory::InvalidArgument, "Prefab.override.script_mapping"});
        }
        for (auto &script : item.scripts)
        {
            const auto mapped = std::ranges::find(link.scripts, script.instanceId, &PrefabScriptLink::sourceId);
            if (mapped == link.scripts.end())
            {
                return result::failure({ErrorCategory::InvalidArgument, "Prefab.override.script_mapping"});
            }
            script.instanceId = mapped->placedId;
        }
        item.objectId = data.toScene.at(item.objectId);
    }
    if (!links.empty())
    {
        return result::failure({ErrorCategory::InvalidArgument, "Prefab.override.object_mapping"});
    }
    for (auto &item : data.source.objects)
    {
        prefab_edit::map_references(item, data.toScene);
    }
    return result::success(std::move(data));
}

/// @brief 表示用数値は保存値の差が消えない桁数で作る
template <typename T> std::string number(T a_value)
{
    std::array<char, 64> text{};
    const auto end = std::to_chars(text.data(), text.data() + text.size(), a_value);
    return std::string(text.data(), end.ptr);
}

/// @brief 複合データは正規化済みの保存欄を確認できるようにする。比較・編集には型付きの値を使う
std::string component_text(std::string_view a_text, const std::string &a_id, std::string a_prefix)
{
    const auto start = a_text.find("[object " + a_id + "]");
    if (start == std::string_view::npos)
    {
        return "-";
    }
    a_text.remove_prefix(start);
    a_text = a_text.substr(0, a_text.find("\n[object "));
    if (a_prefix == "GameUi")
    {
        a_prefix = "ui";
    }
    else if (a_prefix == "AudioSource")
    {
        a_prefix = "audio";
    }
    else if (!a_prefix.empty() && a_prefix[0] >= 'A' && a_prefix[0] <= 'Z')
    {
        a_prefix[0] += 'a' - 'A';
    }
    a_prefix += '.';
    std::string result;
    while (!a_text.empty())
    {
        const auto end = a_text.find('\n');
        const auto line = a_text.substr(0, end);
        if (line.starts_with(a_prefix))
        {
            if (!result.empty())
            {
                result += " / ";
            }
            result += line.substr(a_prefix.size());
        }
        a_text = end == std::string_view::npos ? std::string_view{} : a_text.substr(end + 1);
    }
    return result.empty() ? "-" : result;
}

/// @brief Script の文字列・参照はエンコード前の値を表示する
std::string script_value(const ScriptPropertyValue &a_property)
{
    switch (a_property.kind)
    {
    case ScriptPropertyKind::Number:
        return number(a_property.number);
    case ScriptPropertyKind::Boolean:
        return a_property.boolean ? "true" : "false";
    case ScriptPropertyKind::Vector2:
    case ScriptPropertyKind::Vector3:
    case ScriptPropertyKind::Vector4:
    {
        const auto size = a_property.kind == ScriptPropertyKind::Vector2
                              ? 2u
                              : (a_property.kind == ScriptPropertyKind::Vector3 ? 3u : 4u);
        std::string text;
        for (unsigned i = 0; i < size; ++i)
        {
            text += (i ? ", " : "") + number(a_property.vector[i]);
        }
        return text;
    }
    default:
        return a_property.text;
    }
}

/// @brief 差分の列挙と選択項目への反映で同じ判定・順序を使う。UI に参照や操作関数を残さない
struct Comparison final
{
    const PrefabEdit *edit{};
    PrefabOverrides *summary{};
    std::string_view baseText;
    std::string_view localText;
    const object *owner{};
    std::size_t count{};
    bool changed = false;

    /// @brief Apply のみ原本側にコピーする
    bool applying() const
    {
        return edit && edit->operation == PrefabOperation::Apply;
    }

    /// @brief 配置姿勢は通常の一括操作から除外し、明示的な単項目 Revert だけ許可する
    bool select(const std::string &a_field, const std::string &a_before, const std::string &a_after,
                bool a_pose = false)
    {
        const auto index = count++;
        if (summary)
        {
            summary->items.push_back({owner->objectId, owner->name, a_field, a_before, a_after, a_pose});
        }
        if (!edit || (edit->item && *edit->item != index) || (a_pose && (applying() || !edit->item)))
        {
            return false;
        }
        changed = true;
        return true;
    }

    /// @brief 複合型以外は Inspector に使える値に変換する
    template <typename T> std::string value(const T &a_value, const std::string &a_path, bool a_source) const
    {
        if constexpr (std::is_same_v<T, std::string>)
        {
            return a_value;
        }
        else if constexpr (std::is_same_v<T, bool>)
        {
            return a_value ? "true" : "false";
        }
        else if constexpr (std::is_arithmetic_v<T>)
        {
            return number(a_value);
        }
        else if constexpr (std::is_enum_v<T>)
        {
            return number(static_cast<std::underlying_type_t<T>>(a_value));
        }
        else if constexpr (std::is_same_v<T, ScriptPropertyValue>)
        {
            return script_value(a_value);
        }
        else if constexpr (requires {
                               a_value.x;
                               a_value.y;
                               a_value.z;
                           })
        {
            auto text = number(a_value.x) + ", " + number(a_value.y) + ", " + number(a_value.z);
            if constexpr (requires { a_value.w; })
            {
                text += ", " + number(a_value.w);
            }
            return text;
        }
        else if constexpr (std::is_same_v<T, std::array<float, 2>>)
        {
            return number(a_value[0]) + ", " + number(a_value[1]);
        }
        else if constexpr (requires { a_value.has_value(); })
        {
            return a_value ? value(*a_value, a_path, a_source) : "-";
        }
        else
        {
            return component_text(a_source ? baseText : localText,
                                  a_source ? owner->prefabLink->sourceObjectId : owner->objectId,
                                  a_path.substr(0, a_path.find('.')));
        }
    }

    /// @brief 項目が一致したときだけ候補を書き換える。比較元は変更しない
    template <typename T>
    void field(const std::string &a_path, const T &a_base, const T &a_local, T &a_target, bool a_pose = false)
    {
        if (a_base != a_local && select(a_path, summary ? value(a_base, a_path, true) : "",
                                        summary ? value(a_local, a_path, false) : "", a_pose))
        {
            a_target = applying() ? a_local : a_base;
        }
    }
};

/// @brief Slot・Script・Property の追加と削除を ID で照合し、並べ替えだけでも Script の実行順を反映する
template <typename T, typename Describe, typename Compare>
void compare_list(Comparison &a_diff, const std::string &a_path, const std::vector<T> &a_base,
                  const std::vector<T> &a_local, std::vector<T> &a_target, std::string T::*a_id,
                  const Describe &a_describe, const Compare &a_compare, bool a_ordered = false)
{
    const auto &desired = a_diff.applying() ? a_local : a_base;
    // 単独の追加・復元では、元の並びで直後にある共通要素を探す。未選択の並びは動かさない
    const auto insert = [&](const T &a_value)
    {
        auto next = std::ranges::find(desired, a_value.*a_id, a_id);
        while (next != desired.end() && ++next != desired.end())
        {
            const auto position = std::ranges::find(a_target, (*next).*a_id, a_id);
            if (position != a_target.end())
            {
                a_target.insert(position, a_value);
                return;
            }
        }
        a_target.push_back(a_value);
    };
    std::vector<std::string> before;
    std::vector<std::string> after;
    for (const auto &item : a_base)
    {
        const auto &id = item.*a_id;
        const auto path = a_path + "." + id;
        const auto current = std::ranges::find(a_local, id, a_id);
        if (current != a_local.end())
        {
            before.push_back(id);
            a_compare(path, item, *current, *std::ranges::find(a_target, id, a_id));
        }
        else if (a_diff.select(path, a_describe(item), "-"))
        {
            if (a_diff.applying())
            {
                std::erase_if(a_target, [&](const auto &a_value) { return a_value.*a_id == id; });
            }
            else
            {
                insert(item);
            }
        }
    }
    for (const auto &item : a_local)
    {
        const auto &id = item.*a_id;
        if (std::ranges::find(a_base, id, a_id) != a_base.end())
        {
            after.push_back(id);
        }
        else if (a_diff.select(a_path + "." + id, "-", a_describe(item)))
        {
            if (a_diff.applying())
            {
                insert(item);
            }
            else
            {
                std::erase_if(a_target, [&](const auto &a_value) { return a_value.*a_id == id; });
            }
        }
    }
    const auto list = [](const auto &a_ids)
    {
        std::string text;
        for (const auto &id : a_ids)
        {
            text += (text.empty() ? "" : ", ") + id;
        }
        return text;
    };
    const bool reorder = a_ordered && before != after && a_diff.select(a_path + ".order", list(before), list(after));
    if (a_diff.edit && !a_diff.edit->item)
    {
        a_target = desired;
    }
    else if (reorder)
    {
        // 並べ替えだけが対象なら、片方にしかない Script は現在のスロットを保つ
        const auto &order = a_diff.applying() ? after : before;
        std::size_t index = 0;
        for (auto &item : a_target)
        {
            if (std::ranges::find(order, item.*a_id) != order.end())
            {
                const auto found = std::ranges::find(a_target, order[index++], a_id);
                std::swap(item, *found);
            }
        }
    }
}

/// @brief 基底の姿勢も派生型では継承値として比較し、通常配置のルートだけを保護する
void compare_object(Comparison &a_diff, const object &a_base, const object &a_local, object &a_target,
                    bool a_isVariantBase)
{
    a_diff.field("Name", a_base.name, a_local.name, a_target.name);
    a_diff.field("Active", a_base.isActive, a_local.isActive, a_target.isActive);
    // 子を Scene 直下へ移した直後も、その座標を他の配置に配らない
    const bool root = !a_isVariantBase && (!a_base.parentObjectId || !a_local.parentObjectId);
    if (a_isVariantBase || a_base.parentObjectId)
    {
        a_diff.field("Parent", a_base.parentObjectId, a_local.parentObjectId, a_target.parentObjectId);
    }
    a_diff.field("Transform.position", a_base.transform->position, a_local.transform->position,
                 a_target.transform->position, root);
    a_diff.field("Transform.rotation", a_base.transform->rotation, a_local.transform->rotation,
                 a_target.transform->rotation, root);
    a_diff.field("Transform.scale", a_base.transform->scale, a_local.transform->scale, a_target.transform->scale, root);
    prefab_edit::visit_components(
        [&](std::string_view a_name, auto a_slot, const auto &a_fields)
        {
            const auto &base = a_base.*a_slot;
            const auto &local = a_local.*a_slot;
            auto &target = a_target.*a_slot;
            if (base && local)
            {
                a_fields(
                    [&](std::string_view a_field, auto a_member)
                    {
                        a_diff.field(std::string(a_name) + "." + std::string(a_field), (*base).*a_member,
                                     (*local).*a_member, (*target).*a_member);
                    });
            }
            else if (base || local)
            {
                const std::string name(a_name);
                const auto text = !a_diff.summary ? std::string{}
                                  : base ? component_text(a_diff.baseText, a_base.prefabLink->sourceObjectId, name)
                                         : component_text(a_diff.localText, a_local.objectId, name);
                const auto &value = text == "-" ? name : text;
                if (a_diff.select(name, base ? value : "-", local ? value : "-"))
                {
                    target = a_diff.applying() ? local : base;
                }
            }
        });
    if (a_base.mesh && a_local.mesh)
    {
        const auto &base = a_base.mesh->controller;
        const auto &local = a_local.mesh->controller;
        // 再読込で所有先が変わっても同じ設定なら差分に含めない
        if (!base || !local || *base != *local)
        {
            a_diff.field("Mesh.controller", base, local, a_target.mesh->controller);
        }
    }
    compare_list(
        a_diff, "MaterialSlot", a_base.materialSlotOverrides, a_local.materialSlotOverrides,
        a_target.materialSlotOverrides, &SceneMaterialSlotOverride::slotId, [](const auto &a_slot)
        { return a_slot.materialAssetId; }, [&](const auto &a_path, const auto &a_old, const auto &a_now, auto &a_dest)
        { a_diff.field(a_path, a_old.materialAssetId, a_now.materialAssetId, a_dest.materialAssetId); });
    compare_list(
        a_diff, "Script", a_base.scripts, a_local.scripts, a_target.scripts, &ScriptDescriptor::instanceId,
        [](const auto &a_script) { return a_script.typeId; },
        [&](const auto &a_path, const auto &a_old, const auto &a_now, auto &a_dest)
        {
            if (a_old.typeId != a_now.typeId || a_old.schemaVersion != a_now.schemaVersion)
            {
                if (a_diff.select(a_path, a_old.typeId + " v" + number(a_old.schemaVersion),
                                  a_now.typeId + " v" + number(a_now.schemaVersion)))
                {
                    a_dest = a_diff.applying() ? a_now : a_old;
                }
                return;
            }
            a_diff.field(a_path + ".enabled", a_old.isEnabled, a_now.isEnabled, a_dest.isEnabled);
            compare_list(a_diff, a_path, a_old.properties, a_now.properties, a_dest.properties,
                         &ScriptPropertyValue::propertyId, script_value,
                         [&](const auto &a_key, const auto &a_previous, const auto &a_current, auto &a_targetValue)
                         { a_diff.field(a_key, a_previous, a_current, a_targetValue); });
        },
        true);
}

/// @brief 差分一覧と実行時で同じ保存順をたどる。片側だけの Object は丸ごと扱う
objectList compare(Comparison &a_diff, const Placement &a_data)
{
    objectList result;
    std::unordered_map<std::string, const object *> remaining;
    for (const auto &item : a_data.local)
    {
        remaining.emplace(item.objectId, &item);
    }
    for (const auto &base : a_data.source.objects)
    {
        const auto found = remaining.find(base.objectId);
        if (found == remaining.end())
        {
            a_diff.owner = &base;
            if (a_diff.select("Object.removed", base.name, "-") != a_diff.applying())
            {
                result.push_back(base);
            }
            continue;
        }
        const auto &local = *found->second;
        a_diff.owner = &local;
        auto &target = result.emplace_back(a_diff.applying() ? base : local);
        compare_object(a_diff, base, local, target, a_data.isVariantBase);
        remaining.erase(found);
    }
    for (const auto &item : a_data.local)
    {
        if (remaining.contains(item.objectId))
        {
            a_diff.owner = &item;
            if (a_diff.select("Object.added", "-", item.name) == a_diff.applying())
            {
                result.push_back(item);
            }
        }
    }
    return result;
}

/// @brief 新しい原本の ID を割り当て、選択配置は既存の Object と Script をそのまま対応させる
Result<Prefab> make_source(SceneDescriptor &a_scene, const Placement &a_data, objectList a_values,
                           const prefab_edit::generateId &a_generate)
{
    using result = Result<Prefab>;
    auto source = a_data.source;
    source.objects = std::move(a_values);
    objectIds reverse;
    std::unordered_map<std::string, object *> local;
    for (auto &item : a_scene.objects)
    {
        local.emplace(item.objectId, &item);
    }
    for (auto &item : source.objects)
    {
        const auto placed = item.objectId;
        if (!item.prefabLink)
        {
            auto id = a_generate();
            if (!id.has_value())
            {
                return result::failure(*id.try_error());
            }
            auto &link = item.prefabLink.emplace();
            link.sourceObjectId = id.take_value();
            link.prefabId = source.sceneId;
            link.placementId = a_data.id;
        }
        auto &link = *item.prefabLink;
        link.components = prefab_component_kinds(item);
        item.objectId = link.sourceObjectId;
        reverse.emplace(placed, item.objectId);
        auto oldScripts = std::move(link.scripts);
        link.scripts.clear();
        for (auto &script : item.scripts)
        {
            const auto found = std::ranges::find(oldScripts, script.instanceId, &PrefabScriptLink::placedId);
            if (found != oldScripts.end())
            {
                link.scripts.push_back(*found);
            }
            else
            {
                auto id = a_generate();
                if (!id.has_value())
                {
                    return result::failure(*id.try_error());
                }
                link.scripts.push_back({id.take_value(), script.instanceId});
            }
            script.instanceId = link.scripts.back().sourceId;
        }
        if (const auto found = local.find(placed); found != local.end())
        {
            auto &target = *found->second;
            target.prefabLink = link;
            target.prefabSourceId = item.parentObjectId ? std::nullopt : std::optional{source.sceneId};
        }
    }
    for (auto &item : source.objects)
    {
        prefab_edit::map_references(item, reverse);
    }
    // 配置外への参照や、先に Apply すべき親を検出する。Prefab::create で関連を消す前に検査する
    const auto valid = prefab_edit::check_references(source, {}, source.sceneId);
    if (!valid.has_value())
    {
        return result::failure(*valid.try_error());
    }
    return Prefab::create(std::move(source));
}

/// @brief 削除を取り消す子には新しい Scene ID を割り当て、階層と内部参照をまとめて復元する
Result<void> restore(SceneDescriptor &a_scene, const Placement &a_data, objectList a_values,
                     const prefab_edit::generateId &a_generate, stringSet &a_affected)
{
    objectIds ids;
    for (const auto &item : a_scene.objects)
    {
        ids.emplace(item.objectId, item.objectId);
    }
    stringSet removed = a_data.members;
    for (auto &item : a_values)
    {
        if (removed.erase(item.objectId))
        {
            continue;
        }
        auto id = a_generate();
        if (!id.has_value())
        {
            return Result<void>::failure(*id.try_error());
        }
        ids.emplace(item.objectId, *id.try_value());
        item.objectId = id.take_value();
        a_affected.insert(item.objectId);
        if (!item.parentObjectId)
        {
            item.prefabSourceId = a_data.source.sceneId;
        }
        for (auto &script : item.scripts)
        {
            auto scriptId = a_generate();
            if (!scriptId.has_value())
            {
                return Result<void>::failure(*scriptId.try_error());
            }
            auto &links = item.prefabLink->scripts;
            auto found = std::ranges::find(links, script.instanceId, &PrefabScriptLink::placedId);
            if (found == links.end())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.override.script_mapping"});
            }
            script.instanceId = scriptId.take_value();
            found->placedId = script.instanceId;
        }
    }
    std::unordered_map<std::string, std::size_t> indices;
    std::erase_if(a_scene.objects, [&](const object &a_item) { return removed.contains(a_item.objectId); });
    for (std::size_t i = 0; i < a_scene.objects.size(); ++i)
    {
        indices.emplace(a_scene.objects[i].objectId, i);
    }
    for (auto &item : a_values)
    {
        prefab_edit::map_references(item, ids);
        if (const auto index = indices.find(item.objectId); index != indices.end())
        {
            a_scene.objects[index->second] = std::move(item);
        }
        else
        {
            a_scene.objects.push_back(std::move(item));
        }
    }
    return prefab_edit::check_references(a_scene, removed, a_data.source.sceneId);
}
} // namespace

Result<PrefabOverrides> inspect_prefab_overrides(const SceneDocument &a_document, std::string_view a_objectId)
{
    using result = Result<PrefabOverrides>;
    try
    {
        const auto &scene = a_document.scene().descriptor();
        const auto selected = std::ranges::find(scene.objects, a_objectId, &object::objectId);
        if (selected == scene.objects.end() || !selected->prefabLink)
        {
            return result::failure({ErrorCategory::InvalidArgument, "Prefab.override.selection"});
        }
        const auto &link = *selected->prefabLink;
        PrefabOverrides summary{link.placementId, a_document.revision()};
        stringSet placements;
        for (const auto &item : scene.objects)
        {
            if (item.prefabLink && item.prefabLink->placementId == link.placementId)
            {
                ++summary.linkedObjects;
            }
            if (item.prefabLink && item.prefabLink->baseline && item.prefabLink->prefabId == link.prefabId)
            {
                placements.insert(item.prefabLink->placementId);
            }
        }
        summary.linkedPlacements = placements.size();
        if (link.baseline)
        {
            auto data = collect(scene, *selected);
            if (!data.has_value())
            {
                return result::failure(*data.try_error());
            }
            auto text = a_document.scene().serialize();
            if (!text.has_value())
            {
                return result::failure(*text.try_error());
            }
            Comparison diff{nullptr, &summary, link.baseline->text(), *text.try_value()};
            compare(diff, *data.try_value());
        }
        return result::success(std::move(summary));
    }
    catch (const std::bad_alloc &)
    {
        return result::failure({ErrorCategory::PlatformFailure, "Prefab.override.allocation"});
    }
}

Result<void> EditorApplication::edit_prefab(IFileSystem &a_files, const Path &a_file, std::string_view a_objectId,
                                            const PrefabEdit &a_edit)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || a_edit.revision != m_document->revision())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Prefab.override.stale"});
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const auto &original = m_document->m_scene.descriptor();
        const auto selected = std::ranges::find(original.objects, a_objectId, &object::objectId);
        if (selected == original.objects.end() || !selected->prefabLink ||
            selected->prefabLink->placementId != a_edit.placementId)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.override.selection"});
        }
        auto descriptor = original;
        const auto &link = *selected->prefabLink;
        // 派生型を編集しているときは差分を戻すだけに限定し、共通の基底を上書きしない
        if (link.placementId == original.prefabBasePlacementId && a_edit.operation != PrefabOperation::Revert)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Prefab.variant.base_protected"});
        }
        const auto same = [&](const object &a_item)
        { return a_item.prefabLink && a_item.prefabLink->placementId == link.placementId; };
        SceneDocument::Command command;
        stringSet affected;
        if (a_edit.operation == PrefabOperation::Unpack && !a_edit.item)
        {
            // 元ファイルが移動済みでも関連だけは解除できる。参照先 ID と親子関係には触れない
            for (auto &item : descriptor.objects)
            {
                if (same(item))
                {
                    affected.insert(item.objectId);
                    item.prefabLink.reset();
                    item.prefabSourceId.reset();
                }
            }
        }
        else
        {
            if (!link.baseline ||
                (a_edit.operation != PrefabOperation::Apply && a_edit.operation != PrefabOperation::Revert))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.override.operation"});
            }
            auto path = validate_file(a_files, a_file, false, true);
            if (!path.has_value())
            {
                return Result<void>::failure(*path.try_error());
            }
            const auto bytes = a_files.read_all(*path.try_value(), Scene::k_maxFileBytes);
            if (!bytes.has_value())
            {
                return Result<void>::failure(*bytes.try_error());
            }
            std::string raw(reinterpret_cast<const char *>(bytes.try_value()->data()), bytes.try_value()->size());
            auto prefab = Prefab::parse(raw);
            if (!prefab.has_value())
            {
                return Result<void>::failure(*prefab.try_error());
            }
            const auto owner = m_document->is_prefab() ? original.sceneId : std::string{};
            auto resolved = resolve_nested_prefab(a_files, m_config.contentRoot.value_or(path.try_value()->parent()),
                                                  prefab.take_value(), owner);
            if (!resolved.has_value())
            {
                return Result<void>::failure(*resolved.try_error());
            }
            auto canonical = resolved.try_value()->capture_revision();
            if (!canonical.has_value() || (*canonical.try_value())->text() != link.baseline->text())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Prefab.override.update_required"});
            }
            const auto placement = collect(original, *selected);
            if (!placement.has_value())
            {
                return Result<void>::failure(*placement.try_error());
            }
            const auto &data = *placement.try_value();
            affected = data.members;
            Comparison diff{&a_edit};
            auto values = compare(diff, data);
            if (!diff.changed)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Prefab.override.no_change"});
            }
            // ID の再利用で削除した要素や別配置の参照が他の Object に結び直されることを防ぐ
            stringSet reserved;
            for (const auto &item : original.objects)
            {
                reserved.insert(item.objectId);
                for (const auto &script : item.scripts)
                {
                    reserved.insert(script.instanceId);
                }
            }
            for (const auto &item : data.source.objects)
            {
                reserved.insert(item.prefabLink->sourceObjectId);
                for (const auto &script : item.prefabLink->scripts)
                {
                    reserved.insert(script.sourceId);
                    reserved.insert(script.placedId);
                }
            }
            const auto generate = [&]
            {
                auto id = generate_id();
                if (id.has_value() && !reserved.insert(*id.try_value()).second)
                {
                    return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.duplicate_id"});
                }
                return id;
            };
            if (diff.applying())
            {
                auto source = make_source(descriptor, data, std::move(values), generate);
                if (!source.has_value())
                {
                    return Result<void>::failure(*source.try_error());
                }
                auto revision = source.try_value()->capture_revision();
                if (!revision.has_value())
                {
                    return Result<void>::failure(*revision.try_error());
                }
                const auto next = revision.take_value();
                for (auto &item : descriptor.objects)
                {
                    if (same(item))
                    {
                        item.prefabLink->baseline = next;
                    }
                }
                // 他の配置は Update と同じ三者比較を通す。競合時は原本も Scene も公開しない
                bool changed = false;
                auto result = prefab_edit::propagate(descriptor, source.try_value()->objects().descriptor(), next,
                                                     generate, changed);
                if (!result.has_value())
                {
                    return result;
                }
                std::string output = next->text();
                if (resolved.try_value()->has_nested())
                {
                    // 配置の差分は直下の原本だけに書く。内側の部品との対応を原本側の ID で戻す
                    auto authored = source.try_value()->objects().descriptor();
                    authored.prefabBasePlacementId = resolved.try_value()->objects().descriptor().prefabBasePlacementId;
                    std::unordered_map<std::string, const object *> links;
                    for (const auto &item : resolved.try_value()->objects().descriptor().objects)
                    {
                        if (item.prefabLink)
                        {
                            links.emplace(item.objectId, &item);
                        }
                    }
                    for (auto &item : authored.objects)
                    {
                        if (const auto found = links.find(item.objectId); found != links.end())
                        {
                            item.prefabSourceId = found->second->prefabSourceId;
                            item.prefabLink = found->second->prefabLink;
                        }
                    }
                    auto nested = prepare_prefab_save(a_files, *path.try_value(), std::move(authored));
                    if (!nested.has_value())
                    {
                        return Result<void>::failure(*nested.try_error());
                    }
                    auto text = nested.try_value()->serialize();
                    if (!text.has_value())
                    {
                        return Result<void>::failure(*text.try_error());
                    }
                    output = text.take_value();
                }
                command.prefabWrite = SceneDocument::PrefabWrite{path.take_value(), std::move(raw), std::move(output)};
            }
            else
            {
                auto restored = restore(descriptor, data, std::move(values), generate, affected);
                if (!restored.has_value())
                {
                    return restored;
                }
            }
        }

        // Undo / Redo は配置に属する要素だけを元の位置へ戻す。選択とファイルの履歴も一組で積む
        command.kind = SceneDocument::CommandKind::UpdatePrefab;
        command.formatBefore = original.formatVersion;
        command.selectedBefore = m_document->m_selected;
        if (std::ranges::find(descriptor.objects, command.selectedBefore, &object::objectId) !=
            descriptor.objects.end())
        {
            command.selectedAfter = command.selectedBefore;
        }
        const auto capture = [&](const SceneDescriptor &a_scene, auto &a_objects)
        {
            for (std::size_t i = 0; i < a_scene.objects.size(); ++i)
            {
                const auto &item = a_scene.objects[i];
                if (affected.contains(item.objectId) ||
                    (a_edit.operation == PrefabOperation::Apply && item.prefabLink && item.prefabLink->baseline &&
                     item.prefabLink->prefabId == link.prefabId))
                {
                    a_objects.emplace_back(i, item);
                }
            }
        };
        capture(original, command.structuralObjects);
        capture(descriptor, command.updatedObjects);
        return apply_added_objects(std::move(descriptor), std::move(command), &a_files);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Prefab.override.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Prefab.override.callback"});
    }
}
} // namespace cue
