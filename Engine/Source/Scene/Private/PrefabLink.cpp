#include "PrefabLinkFormat.h"

#include <algorithm>
#include <array>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Foundation/Uuid.h>
#include <Scene/Prefab.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
namespace
{
struct ComponentSlot final
{
    PrefabComponentKind kind;
    std::string_view name;
    bool (*present)(const SceneObjectDescriptor &);
};

/// @brief Component の保存名称と配置元の有無を同じ表で管理する
template <auto Member> bool present(const SceneObjectDescriptor &a_object)
{
    return (a_object.*Member).has_value();
}

using object = SceneObjectDescriptor;
using kind = PrefabComponentKind;
constexpr std::array k_slots{
    ComponentSlot{kind::Transform, "transform", present<&object::transform>},
    ComponentSlot{kind::Camera, "camera", present<&object::camera>},
    ComponentSlot{kind::Mesh, "mesh", present<&object::mesh>},
    ComponentSlot{kind::Material, "material", present<&object::material>},
    ComponentSlot{kind::Collider, "collider", present<&object::collider>},
    ComponentSlot{kind::RigidBody, "rigidBody", present<&object::rigidBody>},
    ComponentSlot{kind::PointLight, "pointLight", present<&object::pointLight>},
    ComponentSlot{kind::DirectionalLight, "directionalLight", present<&object::directionalLight>},
    ComponentSlot{kind::SpotLight, "spotLight", present<&object::spotLight>},
    ComponentSlot{kind::AudioSource, "audioSource", present<&object::audioSource>},
    ComponentSlot{kind::Effect, "effect", present<&object::effect>},
    ComponentSlot{kind::LineRenderer, "line", present<&object::line>},
    ComponentSlot{kind::GameUi, "gameUi", present<&object::gameUi>},
    ComponentSlot{kind::Navigation, "navigation", present<&object::navigation>},
    ComponentSlot{kind::Spline, "spline", present<&object::spline>},
};

/// @brief 空列を詰めずに先頭の列を切り出す
std::string_view take_field(std::string_view &a_value)
{
    const auto end = a_value.find('|');
    const auto field = a_value.substr(0, end);
    a_value = end == std::string_view::npos ? std::string_view{} : a_value.substr(end + 1);
    return field;
}

/// @brief 元の Component と Script の対応は配置時点で固定し、後の削除や並べ替えでは変更しない
bool valid_slots(const PrefabObjectLink &a_link)
{
    if (a_link.components.size() > k_slots.size() || a_link.scripts.size() > k_maxScriptsPerObject ||
        std::ranges::find(a_link.components, kind::Transform) == a_link.components.end())
    {
        return false;
    }
    for (auto it = a_link.components.begin(); it != a_link.components.end(); ++it)
    {
        if (std::ranges::find(k_slots, *it, &ComponentSlot::kind) == k_slots.end() ||
            std::find(a_link.components.begin(), it, *it) != it)
        {
            return false;
        }
    }
    // 同じ instanceId が別の Object に存在してもよい。型や配列順では照合しない
    for (auto it = a_link.scripts.begin(); it != a_link.scripts.end(); ++it)
    {
        if (!is_valid_uuid_text(it->sourceId) || !is_valid_uuid_text(it->placedId) || it->sourceId == it->placedId ||
            it->placedId == a_link.placementId ||
            std::ranges::find(a_link.scripts.begin(), it, it->sourceId, &PrefabScriptLink::sourceId) != it ||
            std::ranges::find(a_link.scripts.begin(), it, it->placedId, &PrefabScriptLink::placedId) != it)
        {
            return false;
        }
    }
    return true;
}
} // namespace

PrefabRevision::PrefabRevision(std::string a_id, std::string a_text) : m_id(std::move(a_id)), m_text(std::move(a_text))
{
}

Result<std::shared_ptr<const PrefabRevision>> Prefab::capture_revision() const
{
    using result = Result<std::shared_ptr<const PrefabRevision>>;
    // 内部のリンクは親 Prefab のファイルだけに保持し、配置先の基準値に再帰的に複製しない
    if (has_nested())
    {
        auto flat = Prefab::create(objects().descriptor());
        return flat.has_value() ? flat.try_value()->capture_revision() : result::failure(*flat.try_error());
    }
    auto text = serialize();
    if (!text.has_value())
    {
        return result::failure(*text.try_error());
    }
    try
    {
        return result::success(
            std::make_shared<const PrefabRevision>(PrefabRevision(objects().descriptor().sceneId, text.take_value())));
    }
    catch (const std::bad_alloc &)
    {
        return result::failure({ErrorCategory::PlatformFailure, "Prefab.revision.allocation"});
    }
}

bool PrefabObjectLink::operator==(const PrefabObjectLink &a_other) const
{
    return placementId == a_other.placementId && prefabId == a_other.prefabId &&
           sourceObjectId == a_other.sourceObjectId && components == a_other.components && scripts == a_other.scripts &&
           (baseline == a_other.baseline ||
            (baseline && a_other.baseline && baseline->text() == a_other.baseline->text()));
}

std::vector<PrefabComponentKind> prefab_component_kinds(const SceneObjectDescriptor &a_object)
{
    std::vector<PrefabComponentKind> result;
    for (const auto &slot : k_slots)
    {
        if (slot.present(a_object))
        {
            result.push_back(slot.kind);
        }
    }
    return result;
}

Result<void> read_prefab_link(std::optional<PrefabObjectLink> &a_link, std::string_view a_key, std::string_view a_value)
{
    if (a_value.empty() || a_value.ends_with('|'))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_link.fields"});
    }
    if (a_key == "prefab.link" && !a_link)
    {
        auto &link = a_link.emplace();
        link.placementId = take_field(a_value);
        link.prefabId = take_field(a_value);
        link.sourceObjectId = take_field(a_value);
        while (!a_value.empty())
        {
            const auto field = take_field(a_value);
            const auto slot = std::ranges::find(k_slots, field, &ComponentSlot::name);
            if (slot == k_slots.end() || link.components.size() == k_slots.size())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_link.component"});
            }
            link.components.push_back(slot->kind);
        }
        return Result<void>::success();
    }
    if (a_key == "prefab.script" && a_link && a_link->scripts.size() < k_maxScriptsPerObject)
    {
        const auto source = take_field(a_value);
        a_link->scripts.push_back({std::string(source), std::string(a_value)});
        return Result<void>::success();
    }
    return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_link.order"});
}

Result<void> read_prefab_baseline(prefabBaselines &a_bases, std::string_view a_value)
{
    auto placements = take_field(a_value);
    if (placements.empty() || placements.ends_with(',') || a_value.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_baseline.fields"});
    }
    // 改行とエスケープ文字だけを展開する。原本のキーを Scene の依存先として読ませない
    std::string text;
    text.reserve(a_value.size());
    for (std::size_t i = 0; i < a_value.size(); ++i)
    {
        if (a_value[i] != '\\')
        {
            text += a_value[i];
            continue;
        }
        if (++i == a_value.size() || (a_value[i] != 'n' && a_value[i] != '\\'))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_baseline.escape"});
        }
        text += a_value[i] == 'n' ? '\n' : '\\';
    }
    // Prefab の読込では基準値の入れ子を許さない
    const auto original = Prefab::parse_snapshot(text);
    if (!original.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_baseline.source"});
    }
    auto revision = original.try_value()->capture_revision();
    if (!revision.has_value())
    {
        return Result<void>::failure(*revision.try_error());
    }
    const PrefabBaseline baseline{revision.take_value()};
    while (!placements.empty())
    {
        const auto end = placements.find(',');
        const auto id = placements.substr(0, end);
        if (!is_valid_uuid_text(id) || !a_bases.emplace(id, baseline).second)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_baseline.placement"});
        }
        placements = end == std::string_view::npos ? std::string_view{} : placements.substr(end + 1);
    }
    return Result<void>::success();
}

Result<void> bind_prefab_baselines(prefabBaselines &a_bases, SceneDescriptor &a_scene)
{
    for (auto &object : a_scene.objects)
    {
        if (!object.prefabLink)
        {
            continue;
        }
        auto &link = *object.prefabLink;
        const auto found = a_bases.find(link.placementId);
        if (found == a_bases.end())
        {
            continue;
        }
        if (found->second.revision->id() != link.prefabId)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_baseline.mismatch"});
        }
        link.baseline = found->second.revision;
        found->second.isUsed = true;
    }
    if (std::ranges::any_of(a_bases, [](const auto &a_pair) { return !a_pair.second.isUsed; }))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_baseline.unused"});
    }
    return Result<void>::success();
}

void append_prefab_baselines(std::string &a_text, const SceneDescriptor &a_scene)
{
    std::unordered_set<std::string_view> seen;
    std::unordered_map<std::string_view, std::size_t> indices;
    std::vector<std::pair<std::string_view, std::string>> groups;
    for (const auto &object : a_scene.objects)
    {
        const auto &link = object.prefabLink;
        if (!link || !link->baseline || !seen.insert(link->placementId).second)
        {
            continue;
        }
        const auto [index, added] = indices.emplace(link->baseline->text(), groups.size());
        if (added)
        {
            groups.emplace_back(link->baseline->text(), link->placementId);
        }
        else
        {
            groups[index->second].second += ',' + link->placementId;
        }
    }
    for (const auto &[text, placements] : groups)
    {
        a_text += "prefab.baseline=" + placements + '|';
        for (const char c : text)
        {
            if (c == '\n' || c == '\\')
            {
                a_text += '\\';
            }
            a_text += c == '\n' ? 'n' : c;
        }
        a_text += '\n';
    }
}

Result<void> validate_prefab_links(const SceneDescriptor &a_scene)
{
    struct Placement final
    {
        std::string_view prefabId;
        const PrefabRevision *baseline{};
        std::unordered_set<std::string_view> sources;
    };
    std::unordered_map<std::string_view, Placement> placements;
    for (const auto &item : a_scene.objects)
    {
        if (!item.prefabLink)
        {
            continue;
        }
        const auto &link = *item.prefabLink;
        if (!is_valid_uuid_text(link.placementId) || !is_valid_uuid_text(link.prefabId) ||
            !is_valid_uuid_text(link.sourceObjectId) || link.placementId == link.prefabId ||
            link.placementId == link.sourceObjectId || item.objectId == link.sourceObjectId ||
            (item.prefabSourceId && *item.prefabSourceId != link.prefabId) ||
            (link.baseline && link.baseline->id() != link.prefabId) || !valid_slots(link))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_link.identity"});
        }
        // 親変更やルート削除後も残った子の出自は維持する。現在の親子関係から復元しない
        auto &placement = placements[link.placementId];
        if ((!placement.prefabId.empty() &&
             (placement.prefabId != link.prefabId || placement.baseline != link.baseline.get())) ||
            !placement.sources.insert(link.sourceObjectId).second)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_link.conflict"});
        }
        placement.prefabId = link.prefabId;
        placement.baseline = link.baseline.get();
    }
    for (const auto &item : a_scene.objects)
    {
        if (placements.contains(item.objectId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_link.placement_id"});
        }
    }
    return Result<void>::success();
}

void append_prefab_link(std::string &a_text, const PrefabObjectLink &a_link)
{
    a_text += "prefab.link=" + a_link.placementId + "|" + a_link.prefabId + "|" + a_link.sourceObjectId;
    for (const auto component : a_link.components)
    {
        a_text += '|';
        a_text += std::ranges::find(k_slots, component, &ComponentSlot::kind)->name;
    }
    a_text += '\n';
    for (const auto &script : a_link.scripts)
    {
        a_text += "prefab.script=" + script.sourceId + "|" + script.placedId + '\n';
    }
}
} // namespace cue
