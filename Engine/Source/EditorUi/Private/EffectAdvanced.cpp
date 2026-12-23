#include "EffectPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include <imgui.h>

#include <Assets/EffectAsset.h>
#include <RenderData/EffectParticleSettings.h>

namespace cue
{
namespace
{
/// @brief テキスト入力の非有限値も除外し、同じ欄での連続ドラッグを一つの履歴にまとめる
void scalar_field(const char *a_label, float &a_value, float a_min, float a_max, float a_step = 0.01f)
{
    const EditorIdScope id(a_label);
    draw_inspector_field_label(a_label);
    ImGui::SetNextItemWidth(-1);
    auto value = a_value;
    if (ImGui::DragFloat("##Scalar", &value, a_step, a_min, a_max, "%.3f", ImGuiSliderFlags_AlwaysClamp) &&
        std::isfinite(value))
    {
        a_value = std::clamp(value, a_min, a_max);
    }
}

/// @brief GPU に渡す個数は符号付きの入力欄で範囲を確定してから代入する
void count_field(const char *a_label, std::uint32_t &a_value, int a_min, int a_max)
{
    const EditorIdScope id(a_label);
    draw_inspector_field_label(a_label);
    ImGui::SetNextItemWidth(-1);
    auto value = static_cast<int>(a_value);
    if (ImGui::DragInt("##Count", &value, 1, a_min, a_max, "%d", ImGuiSliderFlags_AlwaysClamp))
    {
        a_value = static_cast<std::uint32_t>(std::clamp(value, a_min, a_max));
    }
}

/// @brief ID が未採番の旧ファイルでも、選択中のノードに戻る発生経路は選択させない
bool can_trigger(std::span<const EffectEmitterDesc> a_nodes, std::size_t a_source, std::size_t a_target)
{
    for (std::size_t depth = 0; depth < a_nodes.size(); ++depth)
    {
        if (a_source == a_target || a_nodes[a_source].node.kind != EffectNodeKind::Emitter)
        {
            return false;
        }
        const auto next = a_nodes[a_source].advanced.eventSource;
        if (next == 0)
        {
            return true;
        }
        const auto source =
            std::ranges::find_if(a_nodes, [next](const auto &a_item) { return a_item.node.id == next; });
        if (source == a_nodes.end())
        {
            return false;
        }
        a_source = static_cast<std::size_t>(source - a_nodes.begin());
    }
    return false;
}

/// @brief 同名の発生元を識別できるよう、永続 ID を添えて表示する
std::string source_label(const EffectEmitterDesc &a_source, std::uint32_t a_id)
{
    return "#" + std::to_string(a_id) + "  " + a_source.name;
}

/// @brief 発生元とタイミングを対で変更し、発生元のない中間状態を保存履歴に残さない
void draw_events(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    auto &nodes = a_input.preview.emitters;
    auto &target = nodes[a_input.selectedEmitter];
    auto &settings = target.advanced;
    const auto *independent = a_context.text("Independent", "自身の再生設定");
    std::string preview = independent;
    for (const auto &item : nodes)
    {
        if (settings.eventSource != 0 && item.node.id == settings.eventSource)
        {
            preview = source_label(item, settings.eventSource);
            break;
        }
    }
    draw_inspector_field_label(a_context.text("Event source", "発生元"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##EffectEventSource", preview.c_str()))
    {
        if (ImGui::Selectable(independent, settings.eventSource == 0))
        {
            settings.eventSource = 0;
            settings.trigger = EffectTrigger::None;
        }
        for (std::size_t index = 0; index < nodes.size(); ++index)
        {
            if (!can_trigger(nodes, index, a_input.selectedEmitter))
            {
                continue;
            }
            auto &source = nodes[index];
            const auto id = effect_node_id(nodes, index);
            if (ImGui::Selectable(source_label(source, id).c_str(), settings.eventSource == id))
            {
                // 参照を作った時点で対象を採番し、表示順を変えても同じ Emitter へ解決する
                source.node.id = id;
                target.node.id = effect_node_id(nodes, a_input.selectedEmitter);
                settings.eventSource = id;
                if (settings.trigger == EffectTrigger::None)
                {
                    settings.trigger = EffectTrigger::Spawn;
                }
            }
        }
        ImGui::EndCombo();
    }
    if (settings.trigger == EffectTrigger::None)
    {
        return;
    }
    const std::array labels{independent, a_context.text("Spawn", "生成時"), a_context.text("Death", "消滅時"),
                            a_context.text("Collision", "衝突時")};
    draw_inspector_field_label(a_context.text("Trigger", "発生条件"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##EffectTrigger", labels[static_cast<std::size_t>(settings.trigger)]))
    {
        for (std::size_t index = 1; index < labels.size(); ++index)
        {
            const auto trigger = static_cast<EffectTrigger>(index);
            if (ImGui::Selectable(labels[index], settings.trigger == trigger))
            {
                settings.trigger = trigger;
            }
        }
        ImGui::EndCombo();
    }
    count_field(a_context.text("Per event", "発生ごとの粒子数"), settings.childCount, 1, k_maxEffectChildCount);
    if (settings.trigger == EffectTrigger::Collision)
    {
        const auto source =
            std::ranges::find_if(nodes, [&](const auto &a_item) { return a_item.node.id == settings.eventSource; });
        if (source != nodes.end() && !source->advanced.depthCollision)
        {
            ImGui::TextWrapped("%s",
                               a_context.text("Enable depth collision on the source to emit on impact.",
                                              "衝突時に発生させるには、発生元の「深度との衝突」を有効にします。"));
        }
    }
}

/// @brief 形状ごとに有効な項目だけを表示し、描画方式を戻した場合に編集値を復元する
void draw_shape(const EditorUiContext &a_context, EffectEmitterDesc &a_item)
{
    const auto mode = a_item.renderMode;
    const bool beam = mode == EffectRenderMode::Beam;
    if (!beam && mode != EffectRenderMode::Trail && mode != EffectRenderMode::Ribbon)
    {
        return;
    }
    if (!ImGui::CollapsingHeader(a_context.text("Path###EffectPath", "軌跡とビーム###EffectPath")))
    {
        return;
    }
    auto &settings = a_item.advanced;
    count_field(a_context.text("Segments", "分割数"), settings.segments, 1, k_maxEffectSegments);
    scalar_field(a_context.text("End width scale", "終端の幅倍率"), settings.endWidth, 0, 100);
    if (beam)
    {
        scalar_field(a_context.text("Beam noise", "振幅"), settings.beamNoise, 0, 100);
        scalar_field(a_context.text("Frequency", "周波数"), settings.beamFrequency, 0, 100);
    }
    else
    {
        scalar_field(a_context.text("Duration (s)", "軌跡の長さ (秒)"), settings.trailSeconds, 0.001f, 60);
    }
}

/// @brief LOD の区間を必ず正に保ち、距離の制限を単独でも使用できるようにする
void draw_budget(const EditorUiContext &a_context, EffectAdvancedSettings &a_settings)
{
    bool lod = a_settings.lodEnd > 0;
    if (ImGui::Checkbox(a_context.text("Distance LOD", "距離 LOD"), &lod))
    {
        a_settings.lodStart = 0;
        a_settings.lodEnd = lod ? 100.0f : 0.0f;
    }
    if (lod)
    {
        scalar_field(a_context.text("LOD start (m)", "LOD 開始 (m)"), a_settings.lodStart, 0,
                     std::nextafter(a_settings.lodEnd, 0.0f), 0.1f);
        scalar_field(a_context.text("LOD end (m)", "LOD 終了 (m)"), a_settings.lodEnd,
                     std::nextafter(a_settings.lodStart, k_maxEffectDistance), k_maxEffectDistance, 0.1f);
    }
    scalar_field(a_context.text("Max distance (m)", "表示距離 (m)"), a_settings.maxDistance, 0, k_maxEffectDistance,
                 0.1f);
    ImGui::SetItemTooltip("%s", a_context.text("0 disables distance culling", "0 で距離制限なし"));
    scalar_field(a_context.text("Bounds radius (m)", "境界球半径 (m)"), a_settings.boundsRadius, 0, k_maxEffectDistance,
                 0.1f);
    ImGui::SetItemTooltip("%s", a_context.text("Include the entire path. 0 disables frustum culling.",
                                               "軌跡全体が収まる半径にします。0 で視錐台判定なし。"));
    count_field(a_context.text("Priority", "優先度"), a_settings.priority, 0, k_maxEffectPriority);
    ImGui::SetItemTooltip("%s", a_context.text("Higher values get particles first.",
                                               "上限に達したときは数値が大きい発生元を優先します。"));
}
} // namespace

void draw_effect_advanced(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    const EditorIdScope id("EffectAdvanced");
    auto &emitter = a_input.preview.emitters[a_input.selectedEmitter];
    auto &settings = emitter.advanced;
    ImGui::SeparatorText(a_context.text("Particle options", "粒子の詳細設定"));
    if (ImGui::CollapsingHeader(a_context.text("Simulation###Simulation", "シミュレーション###Simulation")))
    {
        ImGui::Checkbox(a_context.text("World space", "ワールド空間"), &settings.worldSpace);
        ImGui::SetItemTooltip("%s", a_context.text("Particles stay in world space after emission",
                                                   "発生済みの粒子は発生元の移動に追従しません"));
        ImGui::Checkbox(a_context.text("Depth collision", "深度との衝突"), &settings.depthCollision);
        scalar_field(a_context.text("Restitution", "反発係数"), settings.restitution, 0, 1);
        draw_events(a_context, a_input);
    }
    if (ImGui::CollapsingHeader(a_context.text("Texture atlas###Atlas", "テクスチャアトラス###Atlas")))
    {
        count_field(a_context.text("Columns", "列数"), settings.columns, 1, k_maxEffectAtlasSide);
        count_field(a_context.text("Rows", "行数"), settings.rows, 1, k_maxEffectAtlasSide);
        scalar_field(a_context.text("Frames/s", "再生速度 (FPS)"), settings.fps, 0, 1000, 0.1f);
        ImGui::Checkbox(a_context.text("Loop atlas", "繰り返す"), &settings.loopAtlas);
    }
    draw_shape(a_context, emitter);
    if (ImGui::CollapsingHeader(a_context.text("Surface###Surface", "表面と合成###Surface")))
    {
        scalar_field(a_context.text("Soft distance (m)", "交差のぼかし (m)"), settings.softDistance, 0, 1000);
        scalar_field(a_context.text("Distortion", "歪み"), settings.distortion, 0, 1);
        scalar_field(a_context.text("Lighting", "ライティング"), settings.lighting, 0, 1);
    }
    if (ImGui::CollapsingHeader(a_context.text("Distance & priority###Budget", "距離と優先度###Budget")))
    {
        draw_budget(a_context, settings);
    }
}
} // namespace cue
