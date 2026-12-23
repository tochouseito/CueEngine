#include "EffectPanels.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

namespace cue
{
namespace
{
using effectInput = EditorUiState::EffectEditorInput;
using effectNodes = std::vector<EffectEmitterDesc>;

constexpr char k_effectDragType[] = "CUE_EFFECT_NODE";
constexpr auto k_noParent = k_maxEffectEmittersPerAsset;

/// @brief 読み込むだけでは旧形式の値を変えない。構造変更時に空いている ID を一度だけ割り当てる
[[nodiscard]] std::uint32_t free_id(std::span<const EffectEmitterDesc> a_nodes)
{
    std::uint32_t id = 1;
    while (std::ranges::any_of(a_nodes, [&](const auto &a_item) { return a_item.node.id == id; }))
    {
        ++id;
    }
    return id;
}

/// @brief 既存の ID を優先し、未採番のノードを順番に識別する
void number_nodes(effectNodes &a_nodes)
{
    for (std::size_t index = 0; index < a_nodes.size(); ++index)
    {
        if (a_nodes[index].node.id == 0)
        {
            a_nodes[index].node.id = effect_node_id(a_nodes, index);
        }
    }
}

/// @brief 自身または自身の子孫かを、配列の格納順に依存せず調べる
[[nodiscard]] bool belongs_to(std::span<const EffectEmitterDesc> a_nodes, std::uint32_t a_id,
                              std::uint32_t a_ancestor)
{
    for (std::size_t depth = 0; a_id != 0 && depth < a_nodes.size(); ++depth)
    {
        if (a_id == a_ancestor)
        {
            return true;
        }
        const auto it = std::ranges::find_if(a_nodes, [&](const auto &a_item) { return a_item.node.id == a_id; });
        if (it == a_nodes.end())
        {
            return false;
        }
        a_id = it->node.parentId;
    }
    return false;
}

/// @brief 根を先頭にして親子関係を含めて複写する。根の旧親は貼付時に置き換える
[[nodiscard]] effectNodes copy_branch(const effectNodes &a_nodes, std::size_t a_index)
{
    effectNodes result{a_nodes[a_index]};
    const auto root = result.front().node.id;
    for (const auto &item : a_nodes)
    {
        if (item.node.id != root && belongs_to(a_nodes, item.node.id, root))
        {
            result.push_back(item);
        }
    }
    return result;
}

/// @brief 複製途中に予算が尽きないよう、子を含む全体を先に検査する
[[nodiscard]] bool can_insert(const effectNodes &a_nodes, const effectNodes &a_branch)
{
    return !a_branch.empty() && a_nodes.size() + a_branch.size() <= k_maxEffectEmittersPerAsset &&
           effect_particle_count(a_nodes) + effect_particle_count(a_branch) <= k_maxEffectParticlesPerAsset;
}

/// @brief 削除した ID の再利用で別の粒子から意図せず発生しないように解除する
void clear_event_source(EffectAdvancedSettings &a_settings)
{
    a_settings.eventSource = 0;
    a_settings.trigger = EffectTrigger::None;
}

/// @brief コピー元の子の参照を、新しく生成した親へ付け替える
void insert_branch(effectInput &a_input, effectNodes a_branch, std::uint32_t a_parent)
{
    auto &nodes = a_input.preview.emitters;
    if (!can_insert(nodes, a_branch))
    {
        return;
    }
    number_nodes(nodes);
    std::array<std::uint32_t, k_maxEffectEmittersPerAsset> oldIds{};
    for (std::size_t index = 0; index < a_branch.size(); ++index)
    {
        oldIds[index] = a_branch[index].node.id;
    }
    const auto first = nodes.size();
    nodes.reserve(first + a_branch.size());
    for (auto &item : a_branch)
    {
        item.node.id = free_id(nodes);
        nodes.push_back(std::move(item));
    }
    // 親と発生元は別の枝を参照できる。複製範囲の外へ向く発生元のみ元の参照を残す
    const auto remap = [&](std::uint32_t a_id)
    {
        if (a_id != 0)
        {
            const auto it = std::ranges::find(oldIds, a_id);
            if (it != oldIds.end())
            {
                return nodes[first + static_cast<std::size_t>(it - oldIds.begin())].node.id;
            }
        }
        return a_id;
    };
    for (std::size_t index = first; index < nodes.size(); ++index)
    {
        auto &item = nodes[index];
        item.node.parentId = index == first ? a_parent : remap(item.node.parentId);
        auto &source = item.advanced.eventSource;
        if (source != 0 && std::ranges::find(oldIds, source) == oldIds.end() &&
            std::ranges::none_of(std::span(nodes).first(first), [source](const auto &a_item)
            {
                return a_item.node.id == source && a_item.node.kind == EffectNodeKind::Emitter;
            }))
        {
            clear_event_source(item.advanced);
        }
        else
        {
            source = remap(source);
        }
    }
    a_input.selectedEmitter = first;
}

/// @brief 削除判定中に元の配列順が変わらないよう、対象 ID を先に確定する
void remove_branch(effectInput &a_input, const effectNodes &a_branch)
{
    auto &preview = a_input.preview;
    auto &nodes = preview.emitters;
    if (a_branch.empty() || a_branch.size() == nodes.size())
    {
        return;
    }
    const auto removed = [&](std::uint32_t a_id)
    {
        return std::ranges::any_of(a_branch, [&](const auto &a_item) { return a_item.node.id == a_id; });
    };
    std::erase_if(nodes, [&](const auto &a_item) { return removed(a_item.node.id); });
    for (auto &item : nodes)
    {
        if (removed(item.advanced.eventSource))
        {
            clear_event_source(item.advanced);
        }
    }
    for (auto &item : a_input.clipboard)
    {
        const auto source = item.advanced.eventSource;
        if (removed(source) && std::ranges::none_of(a_input.clipboard, [source](const auto &a_entry)
            {
                return a_entry.node.id == source;
            }))
        {
            clear_event_source(item.advanced);
        }
    }
    std::erase_if(preview.hiddenNodes, removed);
    if (removed(preview.soloNode))
    {
        preview.soloNode = 0;
    }
    a_input.selectedEmitter = (std::min)(a_input.selectedEmitter, nodes.size() - 1);
}

/// @brief 選択中のノードの種類に応じて切り替える
[[nodiscard]] std::string_view icon(EffectNodeKind a_kind)
{
    switch (a_kind)
    {
    case EffectNodeKind::Group:
        return editor_icon::k_folder;
    case EffectNodeKind::PointLight:
    case EffectNodeKind::SpotLight:
        return editor_icon::k_light;
    case EffectNodeKind::Audio:
        return editor_icon::k_audio;
    case EffectNodeKind::Effect:
        return editor_icon::k_file;
    default:
        return editor_icon::k_effect;
    }
}

/// @brief 親の移動は描画中の木に適用せず、木の走査が終わった後に一度だけ実行する
struct TreeAction final
{
    enum class Kind
    {
        None, Move, Duplicate, Copy, Paste, Delete
    };
    Kind kind = Kind::None;
    std::size_t source = 0;
    std::size_t parent = k_noParent;
};

/// @brief ドロップ先が自分の子孫の場合は受付せず、親子関係の循環を防ぐ
void drop_node(const effectNodes &a_nodes, std::size_t a_parent, TreeAction &a_action)
{
    const auto *payload = ImGui::GetDragDropPayload();
    if (!payload || !payload->IsDataType(k_effectDragType) || payload->DataSize != static_cast<int>(sizeof(std::size_t)))
    {
        return;
    }
    // ImGui の内部バッファが size_t 境界に整列されることを仮定しない
    std::size_t source = 0;
    std::memcpy(&source, payload->Data, sizeof(source));
    if (source >= a_nodes.size() || source == a_parent ||
        (a_parent != k_noParent && belongs_to(a_nodes, a_nodes[a_parent].node.id, a_nodes[source].node.id)))
    {
        return;
    }
    if (ImGui::BeginDragDropTarget())
    {
        if (const auto *accepted = ImGui::AcceptDragDropPayload(k_effectDragType); accepted && accepted->IsDelivery())
        {
            a_action = {TreeAction::Kind::Move, source, a_parent};
        }
        ImGui::EndDragDropTarget();
    }
}

/// @brief テキスト入力欄とは別の、一時的な Preview 表示切替
void draw_preview_switches(const EditorUiContext &a_context, EditorEffectPreview &a_preview, std::uint32_t a_id)
{
    auto &hidden = a_preview.hiddenNodes;
    const bool isHidden = std::ranges::find(hidden, a_id) != hidden.end();
    bool visible = !isHidden;
    if (ImGui::Checkbox("##Visible", &visible))
    {
        if (visible)
        {
            std::erase(hidden, a_id);
        }
        else
        {
            hidden.push_back(a_id);
        }
    }
    ImGui::SetItemTooltip("%s", a_context.text("Visible in preview", "プレビューに表示"));
    ImGui::SameLine();
    bool solo = a_preview.soloNode == a_id;
    if (ImGui::Checkbox("##Solo", &solo))
    {
        a_preview.soloNode = solo ? a_id : 0;
    }
    ImGui::SetItemTooltip("%s", a_context.text("Solo branch", "この枝だけを表示"));
}

/// @brief Preview の切り替えは読み取り専用時も維持し、構造変更操作だけを抑止する
void draw_children(const EditorUiContext &a_context, effectInput &a_input, std::uint32_t a_parent,
                   TreeAction &a_action)
{
    auto &nodes = a_input.preview.emitters;
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        const auto &item = nodes[index];
        if (item.node.parentId != a_parent)
        {
            continue;
        }
        const auto id = effect_node_id(nodes, index);
        const EditorIdScope row(std::to_string(id).c_str());
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool hasChildren = item.node.id != 0 && std::ranges::any_of(nodes, [&](const auto &a_child)
        {
            return a_child.node.parentId == item.node.id;
        });
        auto flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth |
                     ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_DrawLinesToNodes;
        if (!hasChildren)
        {
            flags |= ImGuiTreeNodeFlags_Leaf;
        }
        if (index == a_input.selectedEmitter)
        {
            flags |= ImGuiTreeNodeFlags_Selected;
        }
        const auto label = editor_icon_label(icon(item.node.kind), item.name);
        if (!item.node.isEnabled)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(ImGuiCol_TextDisabled));
        }
        const bool open = ImGui::TreeNodeEx("##Node", flags, "%s", label.c_str());
        if (!item.node.isEnabled)
        {
            ImGui::PopStyleColor();
        }
        if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
        {
            a_input.selectedEmitter = index;
        }
        ImGui::SetItemTooltip("%s", item.name.c_str());
        if (a_context.canManageAssets)
        {
            if (ImGui::BeginDragDropSource())
            {
                ImGui::SetDragDropPayload(k_effectDragType, &index, sizeof(index));
                ImGui::TextUnformatted(item.name.c_str());
                ImGui::EndDragDropSource();
            }
            drop_node(nodes, index, a_action);
            if (ImGui::BeginPopupContextItem())
            {
                EditorPopupScope popup;
                a_input.selectedEmitter = index;
                const auto branch = copy_branch(nodes, index);
                if (ImGui::MenuItem(a_context.text("Copy branch", "枝をコピー")))
                {
                    a_action = {TreeAction::Kind::Copy, index};
                }
                if (ImGui::MenuItem(a_context.text("Paste as child", "子として貼り付け"), nullptr, false,
                                    can_insert(nodes, a_input.clipboard)))
                {
                    a_action = {TreeAction::Kind::Paste, index, index};
                }
                if (ImGui::MenuItem(a_context.text("Duplicate", "複製"), nullptr, false, can_insert(nodes, branch)))
                {
                    a_action = {TreeAction::Kind::Duplicate, index};
                }
                if (ImGui::MenuItem(a_context.text("Move to Root", "ルートへ移動"), nullptr, false, a_parent != 0))
                {
                    a_action = {TreeAction::Kind::Move, index};
                }
                if (ImGui::MenuItem(a_context.text("Delete branch", "枝を削除"), nullptr, false,
                                    branch.size() < nodes.size()))
                {
                    a_action = {TreeAction::Kind::Delete, index};
                }
            }
        }
        ImGui::TableNextColumn();
        draw_preview_switches(a_context, a_input.preview, id);
        if (open)
        {
            if (hasChildren)
            {
                draw_children(a_context, a_input, item.node.id, a_action);
            }
            ImGui::TableSetColumnIndex(0);
            ImGui::TreePop();
        }
    }
}

/// @brief 構造変更の対象になった旧形式だけを採番し、元からある ID は保持する
void apply_tree_action(effectInput &a_input, const TreeAction &a_action)
{
    using treeOperation = TreeAction::Kind;
    auto &nodes = a_input.preview.emitters;
    if (a_action.kind == treeOperation::None || a_action.source >= nodes.size())
    {
        return;
    }
    a_input.selectedEmitter = a_action.source;
    if (a_action.kind == treeOperation::Copy)
    {
        a_input.clipboard = copy_branch(nodes, a_action.source);
        return;
    }
    if (a_action.kind == treeOperation::Duplicate)
    {
        insert_branch(a_input, copy_branch(nodes, a_action.source), nodes[a_action.source].node.parentId);
        return;
    }
    if (a_action.kind == treeOperation::Move && a_action.parent == k_noParent && !nodes[a_action.source].node.parentId)
    {
        return;
    }
    number_nodes(nodes);
    const auto parentId = a_action.parent == k_noParent ? 0u : nodes[a_action.parent].node.id;
    if (a_action.kind == treeOperation::Delete)
    {
        remove_branch(a_input, copy_branch(nodes, a_action.source));
    }
    else if (a_action.kind == treeOperation::Paste)
    {
        insert_branch(a_input, a_input.clipboard, parentId);
    }
    else if (a_action.kind == treeOperation::Move)
    {
        nodes[a_action.source].node.parentId = parentId;
    }
}

/// @brief 追加先が Group ならその子、ほかは選択中ノードの兄弟として挿入する
void add_node(effectInput &a_input, EffectNodeKind a_kind, std::string_view a_name,
              EffectRenderMode a_mode = EffectRenderMode::Sprite)
{
    auto &nodes = a_input.preview.emitters;
    EffectEmitterDesc item;
    item.node.kind = a_kind;
    item.name = a_name;
    item.renderMode = a_mode;
    if (a_mode == EffectRenderMode::Beam || a_mode == EffectRenderMode::Ring)
    {
        item.count = 1;
        item.speed = 0.0f;
        item.particles.endOpacity = 1.0f;
        item.particles.jitter = 0.0f;
        item.particles.gravity = 0.0f;
        item.color = {0.20f, 0.80f, 1.0f, 1.0f};
    }
    if (a_kind == EffectNodeKind::Emitter)
    {
        item.count = (std::min)(item.count, k_maxEffectParticlesPerAsset - effect_particle_count(nodes));
    }
    number_nodes(nodes);
    const auto &selected = nodes[a_input.selectedEmitter].node;
    insert_branch(a_input, {item}, selected.kind == EffectNodeKind::Group ? selected.id : selected.parentId);
}

/// @brief 一つの Menu から発生器・Light・参照を追加し、粒子数が上限でも非粒子ノードを選べるようにする
void draw_add_menu(const EditorUiContext &a_context, effectInput &a_input)
{
    if (!ImGui::BeginPopup("EffectNodeTypes"))
    {
        return;
    }
    EditorPopupScope popup;
    const auto add = [&](const char *a_label, EffectNodeKind a_kind, const char *a_name,
                         EffectRenderMode a_mode = EffectRenderMode::Sprite)
    {
        const bool hasRoom = a_kind != EffectNodeKind::Emitter ||
                             effect_particle_count(a_input.preview.emitters) < k_maxEffectParticlesPerAsset;
        if (ImGui::MenuItem(a_label, nullptr, false, hasRoom))
        {
            add_node(a_input, a_kind, a_name, a_mode);
        }
    };
    add(a_context.text("Group###EffectAddGroup", "グループ###EffectAddGroup"), EffectNodeKind::Group, "Group");
    ImGui::Separator();
    add(a_context.text("Emitter###EffectAddEmitter", "エミッター###EffectAddEmitter"), EffectNodeKind::Emitter,
        "Sprite Emitter");
    add(a_context.text("Beam###EffectAddBeam", "ビーム###EffectAddBeam"), EffectNodeKind::Emitter, "Beam",
        EffectRenderMode::Beam);
    add(a_context.text("Ring", "リング"), EffectNodeKind::Emitter, "Ring", EffectRenderMode::Ring);
    ImGui::Separator();
    add(a_context.text("Point light", "点光源"), EffectNodeKind::PointLight, "Point Light");
    add(a_context.text("Spot light", "スポットライト"), EffectNodeKind::SpotLight, "Spot Light");
    add(a_context.text("Audio", "音声"), EffectNodeKind::Audio, "Audio");
    add(a_context.text("Nested effect", "子エフェクト"), EffectNodeKind::Effect, "Effect");
}
} // namespace

void draw_effect_hierarchy(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    auto &nodes = a_input.preview.emitters;
    if (nodes.empty())
    {
        return;
    }
    TreeAction action;
    {
        const EditorDisabledScope disabled(!a_context.canManageAssets || nodes.size() == k_maxEffectEmittersPerAsset);
        if (ImGui::Button(a_context.text("+ Add###EffectAdd", "+ 追加###EffectAdd")))
        {
            ImGui::OpenPopup("EffectNodeTypes");
        }
        draw_add_menu(a_context, a_input);
    }
    ImGui::SameLine();
    const auto selected = a_input.selectedEmitter;
    const auto root = nodes[selected].node.id;
    std::size_t branchSize = 0;
    auto count = effect_particle_count(nodes);
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        if (index == selected || belongs_to(nodes, nodes[index].node.id, root))
        {
            ++branchSize;
            if (nodes[index].node.kind == EffectNodeKind::Emitter)
            {
                count += nodes[index].count;
            }
        }
    }
    {
        const EditorDisabledScope disabled(!a_context.canManageAssets || count > k_maxEffectParticlesPerAsset ||
                                           nodes.size() + branchSize > k_maxEffectEmittersPerAsset);
        if (ImGui::Button(a_context.text("Duplicate###EffectDuplicateEmitter", "複製###EffectDuplicateEmitter")))
        {
            action = {TreeAction::Kind::Duplicate, selected};
        }
    }
    ImGui::SameLine();
    {
        const EditorDisabledScope disabled(!a_context.canManageAssets || branchSize >= nodes.size());
        if (ImGui::Button(a_context.text("Delete###EffectDeleteEmitter", "削除###EffectDeleteEmitter")))
        {
            action = {TreeAction::Kind::Delete, selected};
        }
    }
    if (ImGui::BeginTable("EffectTree", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
    {
        ImGui::TableSetupColumn("Node", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Visible", ImGuiTableColumnFlags_WidthFixed,
                                ImGui::GetFrameHeight() * 2.0f + ImGui::GetStyle().ItemSpacing.x);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool open = ImGui::TreeNodeEx("Root", ImGuiTreeNodeFlags_DefaultOpen |
            ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DrawLinesToNodes);
        if (a_context.canManageAssets)
        {
            drop_node(nodes, k_noParent, action);
            if (ImGui::BeginPopupContextItem())
            {
                EditorPopupScope popup;
                if (ImGui::MenuItem(a_context.text("Paste branch", "枝を貼り付け"), nullptr, false,
                                    can_insert(nodes, a_input.clipboard)))
                {
                    action = {TreeAction::Kind::Paste, selected};
                }
            }
        }
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", a_context.text("V    S", "視   単"));
        if (open)
        {
            draw_children(a_context, a_input, 0, action);
            ImGui::TableSetColumnIndex(0);
            ImGui::TreePop();
        }
        ImGui::EndTable();
    }
    apply_tree_action(a_input, action);
}
} // namespace cue
