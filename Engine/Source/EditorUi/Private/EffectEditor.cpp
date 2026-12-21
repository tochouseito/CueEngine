#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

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
    a_input = {};
    a_input.assetId = a_effect.assetId;
    a_input.source = a_effect.source;
    a_input.preview.emitters = a_effect.emitters;
    a_input.savedEmitters = a_effect.emitters;
    a_input.isOpen = true;
}

/// @brief Panel の描画が例外で中断されても Child Window を対応させる
class EffectChild final
{
  public:
    /// @brief 固定の区画を取り、Clip された区画の内容を省けるようにする
    EffectChild(const char *a_id, ImVec2 a_size) : m_isVisible(ImGui::BeginChild(a_id, a_size, ImGuiChildFlags_Borders))
    {
    }

    /// @brief BeginChild の結果によらず Window Stack を戻す
    ~EffectChild()
    {
        ImGui::EndChild();
    }

    /// @brief 親 Panel 内で区画を描けるか返す
    [[nodiscard]] bool is_visible() const noexcept { return m_isVisible; }

  private:
    bool m_isVisible;
};

/// @brief すべての Emitter を同じ時刻から評価する範囲を保持する
struct EffectTimeline final
{
    float end = 0.0f;
    bool hasLoop = false;
};

/// @brief 最長の放出または残存区間までを初期表示範囲にする
[[nodiscard]] EffectTimeline effect_timeline(std::span<const EffectEmitterDesc> a_emitters) noexcept
{
    EffectTimeline timeline;
    for (const auto &emitter : a_emitters)
    {
        timeline.end = (std::max)(timeline.end, effect_playback_end(emitter.playback, emitter.lifetime));
        timeline.hasLoop |= emitter.playback.isLooping;
    }
    return timeline;
}

/// @brief 共通時刻を操作する。Loop 中は表示範囲だけを広げ、単発の Emitter が再発火するのを避ける
[[nodiscard]] float draw_preview_controls(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input,
                                          const EffectTimeline &a_timeline)
{
    auto &elapsed = a_input.preview.ageSeconds;
    if (a_input.isPlaying)
    {
        const auto delta = ImGui::GetIO().DeltaTime;
        if (std::isfinite(delta) && delta > 0.0f)
        {
            elapsed += delta;
        }
    }
    if (!a_timeline.hasLoop && elapsed >= a_timeline.end)
    {
        elapsed = a_timeline.end;
        a_input.isPlaying = false;
    }
    const auto *playLabel = a_input.isPlaying ? a_context.text("Pause###EffectPlay", "一時停止###EffectPlay")
                                            : a_context.text("Play###EffectPlay", "再生###EffectPlay");
    if (ImGui::Button(playLabel))
    {
        a_input.isPlaying = !a_input.isPlaying;
        if (a_input.isPlaying && !a_timeline.hasLoop && elapsed >= a_timeline.end)
        {
            elapsed = 0.0;
        }
        a_input.hasStarted = true;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Stop###EffectStop", "停止###EffectStop")))
    {
        a_input.isPlaying = false;
        a_input.hasStarted = false;
        elapsed = 0.0;
        a_input.timelineRange = 0.0f;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Restart###EffectRestart", "先頭から再生###EffectRestart")))
    {
        elapsed = 0.0;
        a_input.isPlaying = true;
        a_input.hasStarted = true;
        a_input.timelineRange = 0.0f;
    }
    // Seek 自体ではスケールを縮めず、Drag 中に Playhead の対応位置がずれないようにする
    double range = a_timeline.hasLoop ? (std::max)(a_timeline.end, a_input.timelineRange) : a_timeline.end;
    if (elapsed > range)
    {
        range *= std::exp2(std::ceil(std::log2(elapsed / range)));
    }
    const auto rangeEnd = static_cast<float>(range);
    a_input.timelineRange = rangeEnd;
    ImGui::SetNextItemWidth(-1.0f);
    auto cursor = static_cast<float>(elapsed);
    const bool changed = ImGui::SliderFloat("##EffectTime", &cursor, 0.0f, rangeEnd, "%.3f s",
                                           ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
    if (changed || ImGui::IsItemActivated())
    {
        a_input.isPlaying = false;
        a_input.hasStarted = true;
        if (changed)
        {
            elapsed = cursor;
        }
    }
    return rangeEnd;
}

/// @brief 画像の下に並べる行の高さを、表示中の Font に合わせる
[[nodiscard]] float effect_track_height() noexcept
{
    return ImGui::GetTextLineHeight() + 4.0f;
}

/// @brief Emitter 名の文字を ImGui の識別子として解釈せず、ノードと Timeline のどちらからも選択できる
[[nodiscard]] bool draw_emitter_row(std::string_view a_name, bool a_isSelected, float a_height)
{
    const auto position = ImGui::GetCursorScreenPos();
    const auto padding = ImGui::GetStyle().FramePadding.x;
    const bool selected = ImGui::Selectable("##EffectEmitter", a_isSelected, 0, {0.0f, a_height});
    const auto right = ImGui::GetItemRectMax().x - padding;
    if (ImGui::IsItemVisible() && right > position.x + padding)
    {
        auto *draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(position, {right, position.y + a_height}, true);
        draw->AddText({position.x + padding, position.y}, ImGui::GetColorU32(ImGuiCol_Text),
                      a_name.data(), a_name.data() + a_name.size());
        draw->PopClipRect();
    }
    return selected;
}

/// @brief 各 Emitter の放出区間と粒子が残る区間を、共通の Playhead の下に並べる
void draw_timeline_tracks(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input,
                          float a_rangeEnd)
{
    for (std::size_t index = 0; index < a_input.preview.emitters.size(); ++index)
    {
        const auto &emitter = a_input.preview.emitters[index];
        const auto id = std::to_string(index);
        const EditorIdScope row(id.c_str());
        if (draw_emitter_row(emitter.name, a_input.selectedEmitter == index, effect_track_height()))
        {
            a_input.selectedEmitter = index;
        }
        if (!ImGui::IsItemVisible())
        {
            continue;
        }
        const auto &playback = emitter.playback;
        const auto low = ImGui::GetItemRectMin();
        const auto high = ImGui::GetItemRectMax();
        const auto x_at = [&](double a_time)
        {
            return low.x + (high.x - low.x) * static_cast<float>(std::clamp(a_time / a_rangeEnd, 0.0, 1.0));
        };
        const float start = x_at(playback.startDelay);
        const float end = playback.isLooping ? high.x : x_at(effect_playback_end(playback, emitter.lifetime));
        const float emissionEnd = playback.isLooping && playback.emissionRate != 0
            ? high.x : x_at(playback.startDelay + playback.emissionDuration);
        auto *draw = ImGui::GetWindowDrawList();
        const float barTop = high.y - 3.0f;
        draw->AddRectFilled({start, barTop}, {end, high.y}, ImGui::GetColorU32(ImGuiCol_FrameBgActive));
        draw->AddRectFilled({start, barTop}, {(std::min)(high.x, (std::max)(start + 2.0f, emissionEnd)), high.y},
                            ImGui::GetColorU32(ImGuiCol_SliderGrabActive));
        const auto cursor = x_at(a_input.preview.ageSeconds);
        draw->AddLine({cursor, low.y}, {cursor, high.y}, ImGui::GetColorU32(ImGuiCol_Text, 0.65f));
        if (ImGui::BeginItemTooltip())
        {
            ImGui::TextUnformatted(emitter.name.c_str());
            ImGui::Text(a_context.text("Starts at %.3f s", "開始 %.3f 秒"), playback.startDelay);
            if (playback.isLooping)
            {
                ImGui::TextUnformatted(a_context.text("Loop", "ループ"));
            }
            else
            {
                ImGui::Text(a_context.text("Ends at %.3f s", "終了 %.3f 秒"),
                            effect_playback_end(playback, emitter.lifetime));
            }
            ImGui::EndTooltip();
        }
    }
}

/// @brief 編集後の Asset が共有の Preview Buffer に収まるよう、全 Emitter の予約数を数える
[[nodiscard]] std::uint32_t effect_particle_count(std::span<const EffectEmitterDesc> a_emitters) noexcept
{
    std::uint32_t count = 0;
    for (const auto &emitter : a_emitters)
    {
        count += emitter.count;
    }
    return count;
}

/// @brief 追加・複製・削除後も、設定欄には有効な Emitter の選択を残す
void draw_emitter_nodes(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    auto &emitters = a_input.preview.emitters;
    const bool canAdd = a_context.canManageAssets && emitters.size() < k_maxEffectEmittersPerAsset;
    auto available = k_maxEffectParticlesPerAsset - effect_particle_count(emitters);
    {
        const EditorDisabledScope disabled(!canAdd || available == 0);
        if (ImGui::Button(a_context.text("Add###EffectAddEmitter", "追加###EffectAddEmitter")))
        {
            EffectEmitterDesc emitter;
            emitter.count = (std::min)(emitter.count, available);
            available -= emitter.count;
            emitters.push_back(std::move(emitter));
            a_input.selectedEmitter = emitters.size() - 1;
        }
    }
    ImGui::SameLine();
    {
        const EditorDisabledScope disabled(!canAdd || emitters.empty() ||
            emitters.size() >= k_maxEffectEmittersPerAsset || available < emitters[a_input.selectedEmitter].count);
        if (ImGui::Button(a_context.text("Duplicate###EffectDuplicateEmitter", "複製###EffectDuplicateEmitter")))
        {
            auto copy = emitters[a_input.selectedEmitter];
            emitters.push_back(std::move(copy));
            a_input.selectedEmitter = emitters.size() - 1;
        }
    }
    ImGui::SameLine();
    {
        const EditorDisabledScope disabled(!a_context.canManageAssets || emitters.size() <= 1);
        if (ImGui::Button(a_context.text("Delete###EffectDeleteEmitter", "削除###EffectDeleteEmitter")))
        {
            emitters.erase(emitters.begin() + static_cast<std::ptrdiff_t>(a_input.selectedEmitter));
            a_input.selectedEmitter = (std::min)(a_input.selectedEmitter, emitters.size() - 1);
        }
    }
    for (std::size_t index = 0; index < emitters.size(); ++index)
    {
        const auto id = std::to_string(index);
        const EditorIdScope row(id.c_str());
        if (draw_emitter_row(emitters[index].name, a_input.selectedEmitter == index, ImGui::GetTextLineHeight()))
        {
            a_input.selectedEmitter = index;
        }
    }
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
    std::ranges::copy(emitter.name, name.begin());
    draw_inspector_field_label(a_context.text("Name", "名前"));
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputText("##EffectEmitterName", name.data(), name.size()))
    {
        emitter.name.assign(name.data());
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
    if (ImGui::CollapsingHeader(a_context.text("Motion###EffectMotion", "動き###EffectMotion"),
                                ImGuiTreeNodeFlags_DefaultOpen))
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
                                   EffectRenderMode::Ribbon};
        const std::array labels{a_context.text("Sprite", "スプライト"), a_context.text("Tetrahedron", "四面体"),
                                a_context.text("Trail", "トレイル"), a_context.text("Ribbon", "リボン")};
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
        draw_inspector_field_label(a_context.text("Size", "サイズ"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::DragFloat("##EffectSize", &emitter.size, 0.01f, 0.01f, k_maxEffectSize, "%.2f m",
                         ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Color", "色"));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::ColorEdit4("##EffectColor", emitter.color.data(), ImGuiColorEditFlags_Float);
        draw_inspector_field_label(a_context.text("Texture", "テクスチャ"));
        ScriptPropertyValue texture{"effectTexture", ScriptPropertyKind::Asset, 0, false,
                                    emitter.textureAssetId.value_or(std::string{})};
        if (draw_inspector_reference("##EffectSpriteTexture", a_context.text("None", "なし"), texture,
                                     ScriptAssetKind::Texture, {}, a_context, a_state, a_context.canManageAssets))
        {
            emitter.textureAssetId = texture.text.empty() ? std::nullopt
                : std::optional<std::string>{std::move(texture.text)};
        }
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
        input.selectedEmitter = draft.empty() ? 0 : (std::min)(input.selectedEmitter, draft.size() - 1);
    }
    const auto *viewport = ImGui::GetMainViewport();
    set_initial_panel(viewport->WorkPos.x + a_context.displayWidth * 0.07f, editor_panel_top() + 18.0f,
                      a_context.displayWidth * 0.86f, a_context.displayHeight * 0.79f);
    PanelScope panel(effect_editor_title(a_context), ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse,
                     &input.isOpen);
    if (!panel.is_visible() || !input.isOpen)
    {
        return;
    }
    ImGui::TextUnformatted(effect->source.filename().c_str());
    ImGui::SameLine();
    const bool pendingSave = draft != effect->emitters;
    const bool hasValidDraft = validate_effect_emitters(draft).has_value();
    {
        const EditorDisabledScope disabled(!a_context.canManageAssets || !pendingSave || !hasValidDraft);
        if (ImGui::Button(a_context.text("Save###EffectSave", "保存###EffectSave")))
        {
            emit_editor_action(a_actions, EditorActionKind::SaveEffect);
            a_actions.back().assetPath = effect->source;
            a_actions.back().effectAsset = EffectAsset{effect->assetId, effect->source, draft};
        }
    }
    if (pendingSave)
    {
        ImGui::SameLine();
        ImGui::TextWrapped("%s", a_context.text("Warning: effect drafts are not auto-recovered. Save before switching branches.",
                                                "警告　エフェクトは自動復旧の対象外です。ブランチ切り替え前に保存してください。"));
    }
    if (pendingSave && !hasValidDraft)
    {
        ImGui::TextUnformatted(a_context.text("Invalid emitter values", "エミッターの設定値が無効です"));
    }

    const auto height = ImGui::GetContentRegionAvail().y;
    if (ImGui::BeginTable("EffectWorkspace", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp,
                          {0.0f, height}))
    {
        struct TableScope final
        {
            /// @brief 例外が起きても区画の Table を閉じる
            ~TableScope() { ImGui::EndTable(); }
        } table;
        ImGui::TableSetupColumn("Preview", ImGuiTableColumnFlags_WidthStretch, 0.68f);
        ImGui::TableSetupColumn("Details", ImGuiTableColumnFlags_WidthStretch, 0.32f);
        ImGui::TableNextRow();
        if (ImGui::TableNextColumn())
        {
            const auto &style = ImGui::GetStyle();
            const auto tracksHeight = static_cast<float>((std::min)(draft.size(), std::size_t{4})) *
                (effect_track_height() + style.ItemSpacing.y) + style.WindowPadding.y * 2.0f;
            const auto reserved = ImGui::GetFrameHeightWithSpacing() * 2.0f + tracksHeight + style.ItemSpacing.y;
            const auto imageHeight = (std::max)(1.0f, height - reserved);
            {
                const EffectChild previewView("EffectPreview", {0.0f, imageHeight});
                if (previewView.is_visible())
                {
                    if (a_context.effectTextureId)
                    {
                        const float aspect = a_context.effectTextureAspectRatio > 0.0f
                            ? a_context.effectTextureAspectRatio
                            : (std::max)(a_context.displayWidth, 1.0f) / (std::max)(a_context.displayHeight, 1.0f);
                        input.isVisible = draw_editor_view_image(a_context.effectTextureId, aspect);
                        if (input.isVisible)
                        {
                            draw_preview_orbit(a_context, input);
                        }
                    }
                    else
                    {
                        input.isVisible = true;
                        ImGui::TextUnformatted(a_context.text("Preparing preview", "プレビューを準備中"));
                    }
                }
            }
            if (hasValidDraft)
            {
                const auto range = draw_preview_controls(a_context, input, effect_timeline(draft));
                const EffectChild tracks("EffectTimelineTracks", {0.0f, tracksHeight});
                if (tracks.is_visible())
                {
                    draw_timeline_tracks(a_context, input, range);
                }
            }
        }
        if (ImGui::TableNextColumn())
        {
            const auto settingsHeight = (std::max)(1.0f, height * 0.65f - ImGui::GetStyle().ItemSpacing.y);
            {
                const EffectChild settings("EffectSettings", {0.0f, settingsHeight});
                if (settings.is_visible() && !draft.empty())
                {
                    draw_emitter_settings(a_context, a_state);
                }
            }
            const EffectChild nodes("EffectNodes", {0.0f, (std::max)(1.0f, height * 0.35f)});
            if (nodes.is_visible())
            {
                draw_emitter_nodes(a_context, input);
            }
        }
    }
    input.preview.hasParticles = input.hasStarted && validate_effect_emitters(draft).has_value() &&
        std::ranges::any_of(draft, [&](const EffectEmitterDesc &a_emitter)
        {
            return a_emitter.playback.isLooping ||
                   input.preview.ageSeconds < effect_playback_end(a_emitter.playback, a_emitter.lifetime);
        });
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
