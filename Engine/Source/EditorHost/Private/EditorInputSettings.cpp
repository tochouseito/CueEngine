#include "EditorInputSettings.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>

#include <imgui.h>

#include <Project/Project.h>

namespace cue
{
namespace
{
/// @brief 同じ物理入力が一つの Action の中で重複しないように候補を絞る
bool uses_control(const InputActionDefinition &a_action, const inputActionControl &a_control)
{
    return std::ranges::any_of(a_action.bindings,
                               [&](const auto &a_binding) { return a_binding.control == a_control; });
}

/// @brief 入力名を種類が分かる表記で表示し、別の割当が使っている入力を選択不可にする
bool draw_control_picker(const InputActionDefinition &a_action, InputActionBinding &a_binding)
{
    bool changed = false;
    const auto name = std::string(input_control_name(a_binding.control));
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##Control", name.c_str()))
    {
        for (const auto &choice : input_control_choices())
        {
            const bool isSelected = choice.control == a_binding.control;
            const bool isDisabled = !isSelected && uses_control(a_action, choice.control);
            const auto label = std::string(choice.name);
            if (ImGui::Selectable(label.c_str(), isSelected, isDisabled ? ImGuiSelectableFlags_Disabled : 0))
            {
                a_binding.control = choice.control;
                changed = true;
            }
            if (isSelected)
            {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

/// @brief 既定名を未使用の名前から選び、編集中の既存 Action と衝突させない
std::string next_action_name(const inputSettings &a_actions)
{
    for (std::size_t suffix = 1; suffix <= a_actions.size(); ++suffix)
    {
        const auto name = "Action" + std::to_string(suffix);
        if (std::ranges::none_of(a_actions, [&](const auto &a_action) { return a_action.name == name; }))
        {
            return name;
        }
    }
    return "Action" + std::to_string(a_actions.size() + 1);
}

/// @brief 一つの Action の割当を描画し、削除と追加を反復後に反映する
bool draw_bindings(InputActionDefinition &a_action, EditorLanguage a_language)
{
    bool changed = false;
    auto removeIndex = a_action.bindings.size();
    for (std::size_t index = 0; index < a_action.bindings.size(); ++index)
    {
        auto &binding = a_action.bindings[index];
        ImGui::PushID(static_cast<int>(index));
        changed |= draw_control_picker(a_action, binding);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(135.0f);
        std::array<float, 2> contribution{binding.contribution.x, binding.contribution.y};
        if (ImGui::DragFloat2(editor_text(a_language, "XY weight###Contribution", "XY 係数###Contribution"),
                              contribution.data(), 0.05f, -1.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
        {
            binding.contribution = {contribution[0], contribution[1]};
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(editor_text(a_language, "Remove###RemoveBinding", "削除###RemoveBinding")))
        {
            removeIndex = index;
        }
        ImGui::PopID();
    }
    if (removeIndex < a_action.bindings.size())
    {
        a_action.bindings.erase(a_action.bindings.begin() + static_cast<std::ptrdiff_t>(removeIndex));
        changed = true;
    }

    ImGui::BeginDisabled(a_action.bindings.size() >= k_maxInputBindingsPerAction);
    if (ImGui::BeginCombo("##AddBinding", editor_text(a_language, "Add binding", "割り当てを追加")))
    {
        for (const auto &choice : input_control_choices())
        {
            const auto label = std::string(choice.name);
            const auto flags = uses_control(a_action, choice.control) ? ImGuiSelectableFlags_Disabled : 0;
            if (ImGui::Selectable(label.c_str(), false, flags))
            {
                a_action.bindings.push_back({choice.control});
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    return changed;
}
} // namespace

Result<void> EditorInputSettings::save(IFileSystem &a_files, const Project &a_project)
{
    if (!m_isDirty)
    {
        return Result<void>::success();
    }
    const auto file = a_project.content_directory().join(k_inputSettingsFile);
    auto saved = file.has_value() ? save_input_settings(a_files, *file.try_value(), m_draft)
                                  : Result<void>::failure(*file.try_error());
    m_wasSaved = saved.has_value();
    if (m_wasSaved)
    {
        m_error.clear();
        m_isDirty = false;
    }
    else
    {
        m_error = saved.try_error()->operation;
    }
    return saved;
}

void EditorInputSettings::draw(IFileSystem &a_files, const Project &a_project, EditorLanguage a_language, bool a_canEdit)
{
    const auto text = [a_language](const char *a_english, const char *a_japanese)
    { return editor_text(a_language, a_english, a_japanese); };
    const auto file = a_project.content_directory().join(k_inputSettingsFile);
    if (!file.has_value())
    {
        ImGui::TextWrapped("%s", file.try_error()->operation.c_str());
        return;
    }
    const auto &path = *file.try_value();

    ImGui::BeginDisabled(!a_canEdit);
    const bool reload = ImGui::Button(m_isDirty ? text("Discard draft###Reload", "編集を破棄###Reload")
                                                : text("Reload###Reload", "再読み込み###Reload"));
    if (!m_hasLoaded || reload)
    {
        auto loaded = load_input_settings(a_files, path);
        m_hasLoaded = true;
        m_canEditDraft = loaded.has_value();
        m_wasSaved = false;
        if (m_canEditDraft)
        {
            m_draft = loaded.take_value();
            m_error.clear();
            m_isDirty = false;
        }
        else
        {
            m_error = loaded.try_error()->operation;
        }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!m_canEditDraft || !m_isDirty);
    if (ImGui::Button(text("Save###SaveInputSettings", "保存###SaveInputSettings")))
    {
        // 失敗の診断は save が保持し、Tab の同じ Frame で表示する
        static_cast<void>(save(a_files, a_project));
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!m_canEditDraft);
    ImGui::BeginDisabled(m_draft.size() >= k_maxInputActions);
    if (ImGui::Button(text("Add action###AddAction", "操作を追加###AddAction")))
    {
        m_draft.push_back({next_action_name(m_draft), {}});
        m_isDirty = true;
    }
    ImGui::EndDisabled();

    if (!m_error.empty())
    {
        ImGui::TextWrapped("%s: %s", text("Input settings error", "入力設定エラー"), m_error.c_str());
    }
    else if (m_isDirty)
    {
        ImGui::TextUnformatted(text("Unsaved changes", "未保存の変更"));
    }
    else if (m_wasSaved)
    {
        ImGui::TextUnformatted(text("Saved. Applies the next time the game starts.",
                                    "保存しました。次回のゲーム起動時に反映します。"));
    }

    auto removeIndex = m_draft.size();
    if (ImGui::BeginChild("InputActions", {0.0f, 0.0f}, ImGuiChildFlags_Borders))
    {
        for (std::size_t index = 0; index < m_draft.size(); ++index)
        {
            ImGui::PushID(static_cast<int>(index));
            auto &action = m_draft[index];
            if (ImGui::TreeNodeEx("InputAction", ImGuiTreeNodeFlags_DefaultOpen, "%s", action.name.c_str()))
            {
                std::array<char, 256> name{};
                std::copy_n(action.name.begin(), (std::min)(action.name.size(), name.size() - 1), name.begin());
                ImGui::SetNextItemWidth(160.0f);
                if (ImGui::InputText(text("Name###ActionName", "操作名###ActionName"), name.data(), name.size()))
                {
                    action.name = name.data();
                    m_isDirty = true;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(text("Remove action###RemoveAction", "操作を削除###RemoveAction")))
                {
                    removeIndex = index;
                }
                m_isDirty |= draw_bindings(action, a_language);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (removeIndex < m_draft.size())
    {
        m_draft.erase(m_draft.begin() + static_cast<std::ptrdiff_t>(removeIndex));
        m_isDirty = true;
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
}
} // namespace cue
