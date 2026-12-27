#include "EffectPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

namespace cue
{
namespace
{
/// @brief Preview と編集欄の Window ID を Asset や表示言語の変更から分離する
const char *effect_editor_title(const EditorUiContext &a_context) noexcept
{
    return a_context.text("Effect Editor###EffectEditor", "エフェクトエディタ###EffectEditor");
}

/// @brief Catalog が更新された後も借用 Pointer を保持せず、毎 Frame 永続 ID から解決する
const EffectAsset *find_effect(const EditorUiContext &a_context, std::string_view a_id)
{
    const auto found = std::ranges::find(a_context.effects, a_id, &EffectAsset::assetId);
    return found == a_context.effects.end() ? nullptr : &*found;
}

/// @brief 新しい Asset を下書きに移し、前の Asset とは独立した時刻からプレビューする
void replace_effect_draft(EditorUiState::EffectEditorInput &a_input, const EffectAsset &a_effect)
{
    const auto settings = a_input.preview.settings;
    const auto resetLayout = a_input.needsLayout;
    const auto nextPlayback = a_input.preview.playbackKey + 1;
    a_input = {};
    a_input.preview.playbackKey = nextPlayback;
    a_input.preview.settings = settings;
    a_input.needsLayout = resetLayout;
    a_input.assetId = a_effect.assetId;
    a_input.source = a_effect.source;
    a_input.preview.emitters = a_effect.emitters;
    a_input.savedEmitters = a_effect.emitters;
    a_input.isOpen = true;
    a_input.history.push_back({a_effect.emitters, 0});
}

/// @brief 放出方式ごとに有効な値を編集し、放出数と粒子寿命を独立させる
void draw_emitter_playback(const EditorUiContext &a_context, EffectEmitterDesc &a_emitter)
{
    auto &playback = a_emitter.playback;
    if (ImGui::RadioButton(a_context.text("Burst###EffectBurst", "単発###EffectBurst"), playback.emissionRate == 0))
    {
        playback.emissionRate = 0;
        if (!playback.isLooping)
        {
            playback.emissionDuration = 0.0f;
        }
    }
    ImGui::SameLine();
    if (ImGui::RadioButton(a_context.text("Continuous###EffectContinuous", "連続###EffectContinuous"),
                           playback.emissionRate != 0) && playback.emissionRate == 0)
    {
        playback.emissionRate = a_emitter.count;
        if (playback.emissionDuration == 0.0f)
        {
            playback.emissionDuration = a_emitter.lifetime;
        }
    }
    draw_inspector_field_label(a_context.text("Start Delay", "開始遅延"));
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::DragFloat("##EffectStartDelay", &playback.startDelay, 0.01f, 0.0f, k_maxEffectPlaybackTime, "%.2f s",
                     ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::Checkbox(a_context.text("Loop###EffectLoop", "ループ###EffectLoop"), &playback.isLooping) &&
        playback.emissionRate == 0)
    {
        playback.emissionDuration = playback.isLooping ? (std::max)(a_emitter.lifetime, k_minEffectLoopPeriod) : 0.0f;
    }
    if (playback.emissionRate != 0)
    {
        auto rate = static_cast<int>(playback.emissionRate);
        draw_inspector_field_label(a_context.text("Particles per second", "1秒あたりの放出数"));
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::DragInt("##EffectEmissionRate", &rate, 1.0f, 1, static_cast<int>(k_maxEffectEmissionRate), "%d",
                           ImGuiSliderFlags_AlwaysClamp))
        {
            playback.emissionRate = static_cast<std::uint32_t>(rate);
        }
    }
    if (playback.emissionRate != 0 || playback.isLooping)
    {
        const float minimum = playback.emissionRate != 0 ? 1.0f / static_cast<float>(playback.emissionRate)
                                                         : k_minEffectLoopPeriod;
        playback.emissionDuration = (std::max)(minimum, playback.emissionDuration);
        draw_inspector_field_label(playback.emissionRate != 0 ? a_context.text("Emission Duration", "放出時間")
                                                               : a_context.text("Loop Interval", "ループ間隔"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectEmissionDuration", &playback.emissionDuration, 0.01f, minimum,
                         k_maxEffectPlaybackTime, "%.3f s", ImGuiSliderFlags_AlwaysClamp);
    }
}

/// @brief 画像上で始めた右 Drag だけを Preview Camera に渡し、Scene Camera と入力を共有しない
void draw_preview_orbit(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    const auto &io = ImGui::GetIO();
    auto &preview = a_input.preview;
    const bool isHovered = ImGui::IsItemHovered();
    if (isHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
    {
        a_input.isOrbiting = true;
    }
    a_input.isOrbiting &= ImGui::IsMouseDown(ImGuiMouseButton_Right);
    if (a_input.isOrbiting)
    {
        constexpr float k_radiansPerPixel = 0.008f;
        constexpr float k_maxPitch = 1.3f;
        constexpr float k_fullTurn = 6.2831853f;
        preview.orbitYawRadians = std::remainder(preview.orbitYawRadians - io.MouseDelta.x * k_radiansPerPixel,
                                                k_fullTurn);
        preview.orbitPitchRadians = std::clamp(preview.orbitPitchRadians + io.MouseDelta.y * k_radiansPerPixel,
                                               -k_maxPitch, k_maxPitch);
    }
    if (isHovered && io.MouseWheel != 0.0f)
    {
        constexpr float k_zoomPerStep = 0.86f;
        preview.orbitDistanceScale = std::clamp(preview.orbitDistanceScale * std::pow(k_zoomPerStep, io.MouseWheel),
                                               0.25f, 4.0f);
    }
    if (!a_input.isOrbiting && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::SetTooltip("%s", a_context.text("Right-drag to orbit. Scroll to zoom.",
                                              "右ドラッグで回転、ホイールで拡大・縮小。"));
    }
}

/// @brief 子の相対姿勢と継承設定を一緒に編集する
void draw_node_transform(const EditorUiContext &a_context, EffectNodeSettings &a_node)
{
    if (!ImGui::CollapsingHeader(a_context.text("Transform###EffectTransform", "トランスフォーム###EffectTransform")))
    {
        return;
    }
    const auto axis = [](const char *a_label, const char *a_id, std::array<float, 3> &a_value, float a_step,
                         float a_minimum, float a_maximum)
    {
        draw_inspector_field_label(a_label);
        ImGui::SetNextItemWidth(-1);
        ImGui::DragFloat3(a_id, a_value.data(), a_step, a_minimum, a_maximum, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    };
    axis(a_context.text("Position", "位置"), "##Position", a_node.position, 0.01f, -1e6f, 1e6f);
    axis(a_context.text("Rotation (deg)", "回転 (度)"), "##Rotation", a_node.rotation, 0.5f, -1e6f, 1e6f);
    axis(a_context.text("Scale", "拡縮"), "##Scale", a_node.scale, 0.01f, 0.001f, 1000.0f);
    ImGui::Checkbox(a_context.text("Inherit position", "位置を継承"), &a_node.inheritPosition);
    ImGui::Checkbox(a_context.text("Inherit rotation", "回転を継承"), &a_node.inheritRotation);
    ImGui::Checkbox(a_context.text("Inherit scale", "拡縮を継承"), &a_node.inheritScale);
}

/// @brief 粒子がないノードは発生数を持たず、親基準の開始時刻と固有の出力を持つ
void draw_auxiliary_node(const EditorUiContext &a_context, EditorUiState &a_state, EffectEmitterDesc &a_item)
{
    auto &node = a_item.node;
    auto &playback = a_item.playback;
    const auto field = [](const char *a_label, const char *a_id, float &a_value, float a_min, float a_max)
    {
        draw_inspector_field_label(a_label);
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat(a_id, &a_value, 0.01f, a_min, a_max, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    };
    field(a_context.text("Start delay", "開始遅延"), "##Start", playback.startDelay, 0.0f, k_maxEffectPlaybackTime);
    if (node.kind == EffectNodeKind::Group)
    {
        return;
    }
    field(a_context.text("Lifetime", "寿命"), "##Lifetime", a_item.lifetime, 0.01f, k_maxEffectLifetime);
    if (ImGui::Checkbox(a_context.text("Loop", "ループ"), &playback.isLooping))
    {
        playback.emissionDuration = playback.isLooping ? a_item.lifetime : 0.0f;
    }
    if (node.kind == EffectNodeKind::Effect)
    {
        draw_inspector_field_label(a_context.text("Effect", "エフェクト"));
        if (draw_effect_reference(a_context, a_state, node.assetId, a_context.canManageAssets) &&
            node.assetId == a_state.effectEditor.assetId)
        {
            node.assetId.clear();
        }
        if (node.assetId.empty())
        {
            ImGui::TextWrapped("%s", a_context.text("Select another effect.", "別のエフェクトを指定してください"));
        }
        return;
    }
    if (node.kind == EffectNodeKind::Audio)
    {
        draw_inspector_field_label(a_context.text("Audio clip", "音声クリップ"));
        ScriptPropertyValue clip{"effectAudio", ScriptPropertyKind::Asset, 0, false, node.assetId};
        if (draw_inspector_reference("##EffectAudio", a_context.text("None", "なし"), clip, ScriptAssetKind::Audio,
                                     {}, a_context, a_state, a_context.canManageAssets))
        {
            node.assetId = std::move(clip.text);
        }
        field(a_context.text("Volume", "音量"), "##Volume", node.intensity, 0.0f, 1.0f);
        if (node.assetId.empty())
        {
            ImGui::TextWrapped("%s", a_context.text("Select an audio clip.", "音声クリップを指定してください"));
        }
        return;
    }
    const bool spot = node.kind == EffectNodeKind::SpotLight;
    ImGui::SeparatorText(spot ? a_context.text("Spot light", "スポットライト") : a_context.text("Point light", "点光源"));
    draw_inspector_field_label(a_context.text("Light color", "光の色"));
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::ColorEdit3("##LightColor", a_item.color.data(), ImGuiColorEditFlags_Float);
    field(a_context.text("Intensity", "強度"), "##Intensity", node.intensity, 0.0f, 100000.0f);
    field(a_context.text("Range (m)", "範囲 (m)"), "##Range", node.range, 0.001f, 100000.0f);
    if (spot)
    {
        field(a_context.text("Half angle", "半角 (度)"), "##Angle", node.coneAngle, 1.0f, 89.0f);
    }
    ImGui::Checkbox(a_context.text("Cast shadows", "影を落とす"), &node.castsShadow);
    draw_effect_modules(a_context, a_item);
}

/// @brief Node の変更を保存前から同じ GPU Preview へ渡せる形に保持する
void draw_emitter_settings(const EditorUiContext &a_context, EditorUiState &a_state)
{
    auto &input = a_state.effectEditor;
    auto &emitters = input.preview.emitters;
    auto &emitter = emitters[input.selectedEmitter];
    const auto id = std::to_string(input.selectedEmitter);
    const EditorIdScope selected(id.c_str());
    const EditorDisabledScope disabled(!a_context.canManageAssets);
    std::array<char, k_maxEffectEmitterNameBytes + 1> name{};
    emitter.name.copy(name.data(), name.size() - 1);
    draw_inspector_field_label(a_context.text("Name", "名前"));
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputText("##EffectEmitterName", name.data(), name.size()))
    {
        emitter.name.assign(name.data());
    }
    ImGui::Checkbox(a_context.text("Enabled###EffectEnabled", "有効###EffectEnabled"), &emitter.node.isEnabled);
    draw_node_transform(a_context, emitter.node);
    if (emitter.node.kind != EffectNodeKind::Emitter)
    {
        draw_auxiliary_node(a_context, a_state, emitter);
        return;
    }
    if (ImGui::CollapsingHeader(a_context.text("Spawn###EffectSpawn", "生成###EffectSpawn"),
                                ImGuiTreeNodeFlags_DefaultOpen))
    {
        auto count = static_cast<int>(emitter.count);
        draw_inspector_field_label(emitter.playback.emissionRate != 0 ? a_context.text("Live Particle Limit", "同時粒子数上限")
                                                                     : a_context.text("Particle Count", "発生数"));
        ImGui::SetNextItemWidth(-1.0f);
        const auto available = k_maxEffectParticlesPerAsset - (effect_particle_count(emitters) - emitter.count);
        const auto limit = (std::min)(k_maxEffectParticleCount, available);
        if (ImGui::DragInt("##EffectCount", &count, 1.0f, 1, static_cast<int>(limit), "%d",
                           ImGuiSliderFlags_AlwaysClamp))
        {
            emitter.count = static_cast<std::uint32_t>(count);
        }
        draw_inspector_field_label(a_context.text("Lifetime", "寿命"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectLifetime", &emitter.lifetime, 0.01f, 0.01f, k_maxEffectLifetime, "%.2f s",
                         ImGuiSliderFlags_AlwaysClamp);
    }
    if (ImGui::CollapsingHeader(a_context.text("Playback###EffectPlayback", "再生設定###EffectPlayback")))
    {
        draw_emitter_playback(a_context, emitter);
    }
    if (ImGui::CollapsingHeader(a_context.text("Motion###EffectMotion", "動き###EffectMotion")))
    {
        draw_inspector_field_label(a_context.text("Initial Speed", "初速"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectSpeed", &emitter.speed, 0.05f, 0.0f, k_maxEffectSpeed, "%.2f m/s",
                         ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Drag", "抵抗"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectDrag", &emitter.motion.drag, 0.05f, 0.0f, k_maxEffectDrag, "%.2f",
                         ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Noise", "ノイズ"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectNoise", &emitter.motion.noise, 0.05f, 0.0f, k_maxEffectNoise, "%.2f m",
                         ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Origin Attraction", "原点への吸引"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectAttractor", &emitter.motion.attractor, 0.05f, 0.0f, k_maxEffectAttractor, "%.2f",
                         ImGuiSliderFlags_AlwaysClamp);
    }
    if (ImGui::CollapsingHeader(a_context.text("Rendering###EffectSpriteSettings", "描画###EffectSpriteSettings"),
                                ImGuiTreeNodeFlags_DefaultOpen))
    {
        draw_inspector_field_label(a_context.text("Shape", "形状"));
        constexpr std::array modes{EffectRenderMode::Sprite, EffectRenderMode::Mesh, EffectRenderMode::Trail,
                                   EffectRenderMode::Ribbon, EffectRenderMode::Beam, EffectRenderMode::Ring};
        const std::array labels{a_context.text("Sprite", "スプライト"), a_context.text("Mesh", "メッシュ"),
                                a_context.text("Trail", "トレイル"), a_context.text("Ribbon", "リボン"),
                                a_context.text("Beam", "ビーム"), a_context.text("Ring", "リング")};
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##EffectRenderMode", labels[static_cast<std::size_t>(emitter.renderMode)]))
        {
            for (std::size_t index = 0; index < modes.size(); ++index)
            {
                if (ImGui::Selectable(labels[index], emitter.renderMode == modes[index]))
                {
                    emitter.renderMode = modes[index];
                }
            }
            ImGui::EndCombo();
        }
        draw_inspector_field_label(emitter.renderMode == EffectRenderMode::Beam ?
                                   a_context.text("Width", "幅") : a_context.text("Size", "サイズ"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectSize", &emitter.size, 0.01f, 0.01f, k_maxEffectSize, "%.2f m",
                         ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Color", "色"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::ColorEdit4("##EffectColor", emitter.color.data(), ImGuiColorEditFlags_Float);
        // 他の Inspector と同じ参照選択・解除・ドラッグ操作を使い、未指定時の描画も欄に示す
        const auto reference = [&](const char *a_label, const char *a_id, const char *a_empty,
                                   ScriptAssetKind a_kind, std::optional<std::string> &a_assetId)
        {
            draw_inspector_field_label(a_label);
            ScriptPropertyValue value{a_id, ScriptPropertyKind::Asset, 0, false, a_assetId.value_or(std::string{})};
            if (draw_inspector_reference(a_id, a_empty, value, a_kind, {}, a_context, a_state, a_context.canManageAssets))
            {
                a_assetId = value.text.empty() ? std::nullopt : std::optional<std::string>{std::move(value.text)};
            }
        };
        if (emitter.renderMode == EffectRenderMode::Mesh)
        {
            reference(a_context.text("Model", "モデル"), "##EffectModel", a_context.text("Tetrahedron", "四面体"),
                      ScriptAssetKind::Model, emitter.modelAssetId);
        }
        reference(a_context.text("Material", "マテリアル"), "##EffectMaterial", a_context.text("Default", "既定"),
                  ScriptAssetKind::Material, emitter.materialAssetId);
        reference(a_context.text("Texture override", "テクスチャ上書き"), "##EffectSpriteTexture",
                  a_context.text("Default", "既定"), ScriptAssetKind::Texture, emitter.textureAssetId);
        draw_inspector_field_label(a_context.text("Blend", "ブレンド"));
        const auto *additive = a_context.text("Additive", "加算");
        const auto *alpha = a_context.text("Alpha", "アルファ合成");
        const bool isAlpha = emitter.blendMode == EffectBlendMode::Alpha;
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##EffectBlendMode", isAlpha ? alpha : additive))
        {
            if (ImGui::Selectable(additive, !isAlpha))
            {
                emitter.blendMode = EffectBlendMode::Additive;
            }
            if (ImGui::Selectable(alpha, isAlpha))
            {
                emitter.blendMode = EffectBlendMode::Alpha;
            }
            ImGui::EndCombo();
        }
    }
    draw_effect_modules(a_context, emitter);
    draw_effect_advanced(a_context, input);
}

using effectInput = EditorUiState::EffectEditorInput;

/// @brief 同名入力を一つの操作にまとめ、上書きの解除時は各モジュール固有の既定値に戻す
void draw_parameter_preview(const EditorUiContext &a_context, EditorEffectPreview &a_preview)
{
    auto &overrides = a_preview.parameters;
    std::vector<std::string_view> displayed;
    const auto resolve = [&](std::string_view a_id) -> Result<std::span<const EffectEmitterDesc>>
    {
        const auto *child = find_effect(a_context, a_id);
        if (!child)
        {
            return Result<std::span<const EffectEmitterDesc>>::failure(
                {ErrorCategory::InvalidArgument, "Effect.missing_child:" + std::string(a_id)});
        }
        return Result<std::span<const EffectEmitterDesc>>::success(child->emitters);
    };
    const auto visited = visit_effect_inputs(a_preview.emitters, resolve, [&](const EffectModule &a_module)
    {
        if (std::ranges::find(displayed, a_module.parameter) != displayed.end())
        {
            return;
        }
        displayed.push_back(a_module.parameter);
        EditorIdScope id(a_module.parameter.c_str());
        const auto found = std::ranges::find(overrides, a_module.parameter, &std::pair<std::string, float>::first);
        const bool active = found != overrides.end();
        float value = active ? found->second : a_module.value;
        ImGui::TextUnformatted(a_module.parameter.c_str());
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (ImGui::DragFloat("##Value", &value, 0.01f, -1.0e6f, 1.0e6f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
        {
            if (active)
            {
                found->second = value;
            }
            else
            {
                overrides.emplace_back(a_module.parameter, value);
            }
        }
        if (active)
        {
            ImGui::SameLine();
            if (ImGui::SmallButton(a_context.text("Reset", "解除")))
            {
                overrides.erase(found);
            }
        }
    });
    if (!visited.has_value())
    {
        ImGui::TextWrapped("%s", visited.try_error()->operation.c_str());
        return;
    }
    // 改名や接続変更で使われなくなった値は、Undo に備えてユーザーが解除するまで保持する
    std::erase_if(overrides, [&](const auto &a_override)
    {
        if (std::ranges::find(displayed, a_override.first) != displayed.end())
        {
            return false;
        }
        EditorIdScope id(a_override.first.c_str());
        ImGui::TextWrapped("%s %s", a_context.text("Unused input", "未使用の入力"), a_override.first.c_str());
        ImGui::SameLine();
        return ImGui::SmallButton(a_context.text("Reset", "解除"));
    });
    if (displayed.empty())
    {
        ImGui::TextDisabled("%s", a_context.text("No named input", "名前付きの入力がありません"));
    }
}

/// @brief 表示設定は個々の Effect に保存せず、同じ作業中は次の Asset でも引き継ぐ
void draw_environment(const EditorUiContext &a_context, effectInput &a_input)
{
    auto &preview = a_input.preview;
    auto &settings = preview.settings;
    const std::array modes{a_context.text("Grid floor", "グリッド床"), a_context.text("Floor", "床"),
                           a_context.text("Grid", "グリッド"), a_context.text("None", "なし")};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
    if (ImGui::BeginCombo("##FloorMode", modes[settings.floorMode]))
    {
        for (std::uint32_t index = 0; index < modes.size(); ++index)
        {
            if (ImGui::Selectable(modes[index], settings.floorMode == index))
            {
                settings.floorMode = index;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Environment###EffectEnvironment", "環境###EffectEnvironment")))
    {
        ImGui::OpenPopup("PreviewOptions");
    }
    if (ImGui::BeginPopup("PreviewOptions"))
    {
        EditorPopupScope popup;
        ImGui::ColorEdit3(a_context.text("Background", "背景"), settings.background.data());
        ImGui::ColorEdit3(a_context.text("Floor color", "床の色"), settings.floorColor.data());
        ImGui::DragFloat(a_context.text("Grid spacing", "グリッド間隔"), &settings.gridSpacing, 0.01f, 0.01f, 100.0f,
                         "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Ambient", "環境光"), &settings.ambient, 0.0f, 4.0f, "%.2f",
                           ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat("Bloom", &settings.bloom, 0.0f, 5.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::InputScalar(a_context.text("Random seed", "乱数シード"), ImGuiDataType_U32, &preview.seed);
        ImGui::Checkbox(a_context.text("Preview sound", "音声を試聴"), &preview.playAudio);
        if (ImGui::TreeNode(a_context.text("Script parameters", "スクリプト入力")))
        {
            draw_parameter_preview(a_context, preview);
            ImGui::TreePop();
        }
        if (ImGui::Button(a_context.text("Reset environment", "環境を初期化")))
        {
            settings = {.bloom = 0.6f};
            preview.seed = 0;
            preview.playAudio = false;
            preview.parameters.clear();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Frame", "カメラを戻す")))
    {
        preview.orbitPitchRadians = preview.orbitYawRadians = 0.0f;
        preview.orbitDistanceScale = 1.0f;
    }
    const auto count = std::ranges::count_if(preview.emitters, [](const auto &a_item)
    {
        return a_item.node.kind == EffectNodeKind::Emitter;
    });
    ImGui::SameLine();
    ImGui::TextDisabled(a_context.text("%d emitters  |  %u particle slots", "発生器 %d  |  粒子枠 %u"),
                        static_cast<int>(count), effect_particle_count(preview.emitters));
    if (a_context.effectTextureId)
    {
        const float aspect = a_context.effectTextureAspectRatio > 0.0f ? a_context.effectTextureAspectRatio :
                             (std::max)(a_context.displayWidth, 1.0f) / (std::max)(a_context.displayHeight, 1.0f);
        a_input.isVisible = draw_editor_view_image(a_context.effectTextureId, aspect);
        if (a_input.isVisible)
        {
            draw_preview_orbit(a_context, a_input);
        }
    }
    else
    {
        a_input.isVisible = true;
        ImGui::TextUnformatted(a_context.text("Preparing preview", "プレビューを準備中"));
    }
}

/// @brief Draft の変化だけを履歴に残し、Drag 操作中は最新の状態で一件を更新する
void record_edit(effectInput &a_input)
{
    auto &history = a_input.history;
    const auto active = ImGui::GetActiveID();
    if (history[a_input.revision].nodes != a_input.preview.emitters)
    {
        // 古い設定で生まれた粒子や衝突履歴を編集後の状態に引き継がない
        ++a_input.preview.playbackKey;
        const bool merge = active != 0 && a_input.activeEdit == active;
        if (merge)
        {
            history[a_input.revision].nodes = a_input.preview.emitters;
        }
        else
        {
            constexpr std::size_t k_maxRevisions = 64;
            history.resize(a_input.revision + 1);
            history.push_back({a_input.preview.emitters, a_input.selectedEmitter});
            if (history.size() > k_maxRevisions)
            {
                history.erase(history.begin());
            }
            a_input.revision = history.size() - 1;
        }
        a_input.activeEdit = active;
    }
    if (active != a_input.activeEdit)
    {
        a_input.activeEdit = 0;
    }
    history[a_input.revision].selected = a_input.selectedEmitter;
}

/// @brief 復元した木にないノードへの Solo 指定が残り、全体が消えるのを防ぐ
void restore_revision(effectInput &a_input, std::size_t a_index)
{
    const auto &revision = a_input.history[a_index];
    a_input.preview.emitters = revision.nodes;
    ++a_input.preview.playbackKey;
    a_input.selectedEmitter = revision.selected;
    a_input.revision = a_index;
    a_input.activeEdit = 0;
    a_input.preview.hiddenNodes.clear();
    a_input.preview.soloNode = 0;
}

/// @brief 保存対象は編集中の値だけに限定し、Preview と Scene の履歴を分ける
void draw_effect_toolbar(const EditorUiContext &a_context, effectInput &a_input, const EffectAsset &a_effect,
                         std::vector<EditorAction> &a_actions)
{
    const auto &io = ImGui::GetIO();
    const bool shortcut = a_input.hasEditorFocus && io.KeyCtrl && !io.KeyShift && !io.WantTextInput &&
                          !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    const auto &draft = a_input.preview.emitters;
    const bool pending = draft != a_effect.emitters;
    const auto valid = validate_effect_emitters(draft);
    {
        const bool canSave = a_context.canManageAssets && pending && valid.has_value();
        const EditorDisabledScope disabled(!canSave);
        if (ImGui::Button(a_context.text("Save###EffectSave", "保存###EffectSave")) ||
            (canSave && shortcut && ImGui::IsKeyPressed(ImGuiKey_S, false)))
        {
            emit_editor_action(a_actions, EditorActionKind::SaveEffect);
            a_actions.back().assetPath = a_effect.source;
            a_actions.back().effectAsset = EffectAsset{a_effect.assetId, a_effect.source, draft};
        }
    }
    ImGui::SameLine();
    {
        const bool canUndo = a_context.canManageAssets && a_input.revision > 0;
        const EditorDisabledScope disabled(!canUndo);
        if (ImGui::Button(a_context.text("Undo###EffectUndo", "元に戻す###EffectUndo")) ||
            (canUndo && shortcut && ImGui::IsKeyPressed(ImGuiKey_Z, false)))
        {
            restore_revision(a_input, a_input.revision - 1);
        }
    }
    ImGui::SameLine();
    {
        const bool canRedo = a_context.canManageAssets && a_input.revision + 1 < a_input.history.size();
        const EditorDisabledScope disabled(!canRedo);
        if (ImGui::Button(a_context.text("Redo###EffectRedo", "やり直す###EffectRedo")) ||
            (canRedo && shortcut && ImGui::IsKeyPressed(ImGuiKey_Y, false)))
        {
            restore_revision(a_input, a_input.revision + 1);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Reset layout", "配置をリセット")))
    {
        a_input.needsLayout = true;
    }
    ImGui::SameLine();
    ImGui::Text("%s%s", a_effect.source.filename().c_str(), pending ? " *" : "");
    if (pending)
    {
        ImGui::SetItemTooltip("%s", a_context.text("Save before switching branches. Drafts are not auto-recovered.",
                                                   "自動復旧の対象外です。ブランチ切替前に保存してください"));
    }
    if (!valid.has_value())
    {
        ImGui::SameLine();
        ImGui::TextColored({1, 0.65f, 0.22f, 1}, "%s  %s", a_context.text("Cannot save", "保存不可"),
                           valid.try_error()->operation.c_str());
    }
}

/// @brief Scene の Dock と干渉しない専用 Dock に Preview、Timeline、設定、階層を初期配置する
void draw_workspace(const EditorUiContext &a_context, EditorUiState &a_state)
{
    auto &input = a_state.effectEditor;
    const std::array titles{
        a_context.text("Preview###EffectPreview", "プレビュー###EffectPreview"),
        a_context.text("Timeline###EffectTimeline", "タイムライン###EffectTimeline"),
        a_context.text("Inspector###EffectSettings", "インスペクター###EffectSettings"),
        a_context.text("Hierarchy###EffectNodes", "ヒエラルキー###EffectNodes")};
    const auto id = ImGui::GetID("EffectWorkspace");
    const bool docking = (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DockingEnable) != 0;
    const auto area = ImGui::GetContentRegionAvail();
    if (area.x <= 0.0f || area.y <= 0.0f)
    {
        return;
    }
    ImGuiWindowClass windowClass;
    windowClass.ClassId = id;
    windowClass.DockingAllowUnclassed = false;
    if (docking)
    {
        const auto *node = ImGui::DockBuilderGetNode(id);
        if (input.needsLayout || !node)
        {
            ImGui::DockBuilderRemoveNode(id);
            ImGui::DockBuilderAddNode(id, ImGuiDockNodeFlags_DockSpace);
            ImGui::DockBuilderSetNodeSize(id, area);
            ImGuiID preview = id;
            ImGuiID settings = ImGui::DockBuilderSplitNode(preview, ImGuiDir_Right, 0.35f, nullptr, &preview);
            const auto timeline = ImGui::DockBuilderSplitNode(preview, ImGuiDir_Down, 0.30f, nullptr, &preview);
            const auto nodes = ImGui::DockBuilderSplitNode(settings, ImGuiDir_Down, 0.35f, nullptr, &settings);
            ImGui::DockBuilderDockWindow(titles[0], preview);
            ImGui::DockBuilderDockWindow(titles[1], timeline);
            ImGui::DockBuilderDockWindow(titles[2], settings);
            ImGui::DockBuilderDockWindow(titles[3], nodes);
            ImGui::DockBuilderFinish(id);
            input.needsLayout = false;
        }
        ImGui::DockSpace(id, {}, ImGuiDockNodeFlags_None, &windowClass);
    }
    for (std::size_t index = 0; index < titles.size(); ++index)
    {
        if (docking)
        {
            ImGui::SetNextWindowClass(&windowClass);
        }
        else
        {
            const auto origin = ImGui::GetCursorScreenPos();
            set_initial_panel(origin.x + (index >= 2 ? 0.62f * area.x : 0),
                              origin.y + (index % 2 == 1 ? 0.64f * area.y : 0),
                              area.x * (index >= 2 ? 0.38f : 0.62f), area.y * (index % 2 == 1 ? 0.36f : 0.64f));
        }
        PanelScope panel(titles[index], ImGuiWindowFlags_NoCollapse);
        input.hasEditorFocus |= ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
        if (!panel.is_visible())
        {
            continue;
        }
        switch (index)
        {
        case 0:
            draw_environment(a_context, input);
            break;
        case 1:
            draw_effect_timeline(a_context, input);
            break;
        case 2:
            if (!input.preview.emitters.empty())
            {
                draw_emitter_settings(a_context, a_state);
            }
            break;
        case 3:
            draw_effect_hierarchy(a_context, input);
            break;
        }
    }
}

/// @brief 別の Effect を選んだときだけ、現在の未保存入力を破棄するか決める
void draw_effect_switch(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    if (a_input.requestedAssetId.empty())
    {
        return;
    }
    const auto *title = a_context.text("Unsaved Effect###UnsavedEffect", "未保存のエフェクト###UnsavedEffect");
    if (!ImGui::IsPopupOpen(title))
    {
        ImGui::OpenPopup(title);
    }
    if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        EditorPopupScope popup;
        ImGui::TextUnformatted(a_context.text("Discard the current effect edits?", "エフェクトの編集を破棄しますか？"));
        if (ImGui::Button(a_context.text("Discard and Open", "破棄して開く")))
        {
            const auto *effect = find_effect(a_context, a_input.requestedAssetId);
            if (effect)
            {
                replace_effect_draft(a_input, *effect);
            }
            a_input.requestedAssetId.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(a_context.text("Keep Editing", "編集を続ける")))
        {
            a_input.requestedAssetId.clear();
            ImGui::CloseCurrentPopup();
        }
    }
}
} // namespace

bool draw_editor_view_image(std::uint64_t a_textureId, float a_aspectRatio)
{
    const auto available = ImGui::GetContentRegionAvail();
    if (available.x <= 0.0f || available.y <= 0.0f || a_aspectRatio <= 0.0f || !std::isfinite(a_aspectRatio))
    {
        return false;
    }
    ImVec2 size{available.x, available.x / a_aspectRatio};
    if (size.y > available.y)
    {
        size = {available.y * a_aspectRatio, available.y};
    }
    const auto cursor = ImGui::GetCursorPos();
    ImGui::SetCursorPos({cursor.x + (available.x - size.x) * 0.5f, cursor.y + (available.y - size.y) * 0.5f});
    ImGui::Image(ImTextureRef(static_cast<ImTextureID>(a_textureId)), size);
    return ImGui::IsItemVisible();
}

void begin_effect_edit(const EditorUiContext &a_context, EditorUiState &a_state, const EffectAsset &a_effect)
{
    auto &input = a_state.effectEditor;
    if (input.assetId != a_effect.assetId)
    {
        if (input.preview.emitters != input.savedEmitters)
        {
            input.requestedAssetId = a_effect.assetId;
        }
        else
        {
            replace_effect_draft(input, a_effect);
        }
    }
    input.isOpen = true;
    ImGui::SetWindowFocus(effect_editor_title(a_context));
}

void draw_effect_editor(const EditorUiContext &a_context, EditorUiState &a_state,
                        std::vector<EditorAction> &a_actions)
{
    auto &input = a_state.effectEditor;
    if (!input.isOpen)
    {
        input.hasEditorFocus = false;
        return;
    }
    const auto *effect = find_effect(a_context, input.assetId);
    if (!effect)
    {
        // 再取り込み中も、未保存の入力は明示的に破棄されるまで残す
        if (input.preview.emitters == input.savedEmitters)
        {
            input = {};
        }
        else
        {
            draw_effect_switch(a_context, input);
        }
        return;
    }
    input.source = effect->source;
    // 保存に失敗した入力は残す。保存済み設定だけが更新された場合は Catalog の新世代に追従する
    auto &draft = input.preview.emitters;
    if (effect->emitters != input.savedEmitters && (draft == input.savedEmitters || draft == effect->emitters))
    {
        draft = effect->emitters;
        input.savedEmitters = effect->emitters;
        input.history = {{draft, 0}};
        input.revision = 0;
        input.activeEdit = 0;
        input.preview.soloNode = 0;
        input.preview.hiddenNodes.clear();
        input.selectedEmitter = draft.empty() ? 0 : (std::min)(input.selectedEmitter, draft.size() - 1);
    }
    const auto *viewport = ImGui::GetMainViewport();
    set_initial_panel(viewport->WorkPos.x + a_context.displayWidth * 0.07f, editor_panel_top() + 18.0f,
                      a_context.displayWidth * 0.86f, a_context.displayHeight * 0.79f);
    PanelScope panel(effect_editor_title(a_context), ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse,
                     &input.isOpen);
    if (!panel.is_visible() || !input.isOpen)
    {
        input.hasEditorFocus = false;
        return;
    }
    // 同じ Frame の Focus を使い、切り離した Dock Panel でも Scene と履歴操作を共有しない
    const auto *focused = ImGui::GetCurrentContext()->NavWindow;
    input.hasEditorFocus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows | ImGuiFocusedFlags_DockHierarchy) ||
        (focused && focused->RootWindow->WindowClass.ClassId == ImGui::GetID("EffectWorkspace"));
    draw_effect_toolbar(a_context, input, *effect, a_actions);
    advance_effect_preview(input);
    draw_workspace(a_context, a_state);
    record_edit(input);
    // 再生ボタンや停止、Seek を受けた当フレームにも同じ時刻の値を渡す
    input.preview.isPlaying = input.isPlaying;
    const auto timeline = effect_timeline(draft);
    input.preview.hasParticles = input.hasStarted && validate_effect_emitters(draft).has_value() &&
        (timeline.hasLoop || input.preview.ageSeconds < timeline.end);
    draw_effect_switch(a_context, input);
}

bool draw_effect_reference(const EditorUiContext &a_context, EditorUiState &a_state, std::string &a_assetId,
                           bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const auto *current = find_effect(a_context, a_assetId);
    const auto *empty = a_context.text("None", "なし");
    const auto label = current ? current->source.filename() : a_assetId.empty() ? std::string(empty) : a_assetId;
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##EffectAsset", label.c_str()))
    {
        struct ComboScope final
        {
            /// @brief 選択の早期 Return でも Combo を閉じる
            ~ComboScope() { ImGui::EndCombo(); }
        } combo;
        if (ImGui::IsWindowAppearing())
        {
            a_state.referenceSearch.fill(0);
        }
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##EffectSearch", a_context.text("Search by name", "名前で検索"),
                                 a_state.referenceSearch.data(), a_state.referenceSearch.size());
        if (ImGui::Selectable(empty, a_assetId.empty()) && !a_assetId.empty())
        {
            a_assetId.clear();
            return true;
        }
        const std::string_view query(a_state.referenceSearch.data());
        for (const auto &effect : a_context.effects)
        {
            const auto filename = effect.source.filename();
            if (!matches_editor_name(filename, query))
            {
                continue;
            }
            const EditorIdScope id(effect.assetId.c_str());
            if (ImGui::Selectable(filename.c_str(), effect.assetId == a_assetId) && effect.assetId != a_assetId)
            {
                a_assetId = effect.assetId;
                return true;
            }
        }
    }

    const auto *payload = ImGui::GetDragDropPayload();
    if (!a_canEdit || !payload || payload->DataSize <= 0 || !payload->IsDataType(k_assetReferenceDragType))
    {
        return false;
    }
    const std::string_view path(static_cast<const char *>(payload->Data), static_cast<std::size_t>(payload->DataSize));
    const auto effect = std::ranges::find(a_context.effects, path,
        [](const EffectAsset &a_value) -> std::string_view { return a_value.source.utf8(); });
    if (effect == a_context.effects.end() || !ImGui::BeginDragDropTarget())
    {
        return false;
    }
    const auto *accepted = ImGui::AcceptDragDropPayload(k_assetReferenceDragType);
    const bool delivered = accepted && accepted->IsDelivery();
    ImGui::EndDragDropTarget();
    if (delivered && effect->assetId != a_assetId)
    {
        a_assetId = effect->assetId;
        return true;
    }
    return false;
}
} // namespace cue
