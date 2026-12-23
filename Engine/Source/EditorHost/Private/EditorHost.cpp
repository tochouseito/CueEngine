#include <EditorHost/EditorHost.h>

#include <Profiler/TimingTrace.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <stop_token>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <imgui.h>

#include <Assets/AssetCatalog.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/DiffuseIbl.h>
#include <Assets/EffectAsset.h>
#include <Assets/SpecularIbl.h>
#include <Audio/WindowsAudioSystem.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12PipelineManager.h>
#include <Editor/EditorApplication.h>
#include <EditorHost/ImGuiPass.h>
#include <EditorHost/PerformanceSettingsEditing.h>
#include <EditorIde/ScriptCreation.h>
#include <EditorUi/EditorUi.h>
#include <EngineInstallation/EngineVersion.h>
#include <Foundation/ScopedFlag.h>
#include <Foundation/Windows/Uuid.h>
#include <GameRuntime/EffectAudio.h>
#include <Math/Projection.h>
#include <ModelImport/AnimationRetarget.h>
#include <ModelImport/GlbImporter.h>
#include <ModelImport/ObjImporter.h>
#include <ModelImport/SceneImporter.h>
#include <Platform/Diagnostics.h>
#include <RHI/Backend.h>
#include <RHI/RenderDevice.h>
#include <Platform/Windows/WindowsEnvironment.h>
#include <RenderData/EffectParticleSettings.h>
#include <SceneRender/SceneHardware.h>
#include <SceneRender/SceneRenderer.h>
#include <SceneRender/SceneResolution.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <ScriptPlay/PlayClient.h>
#include <WindowsHost/PanoramaImport.h>
#include <WindowsHost/SceneAssets.h>

#include "EditorAssetBrowser.h"
#include "EditorAssetWorkspace.h"
#include "EditorGameSettings.h"
#include "EditorGitHead.h"
#include "EditorInputSettings.h"
#include "EditorPlayServices.h"
#include "EditorSceneRecovery.h"
#include "EditorScriptController.h"
#include "EditorWindowsServices.h"
#include "SceneViewDebug.h"

namespace cue
{
namespace
{
/// @brief 型の許容範囲と同じ範囲で画面効果を編集し、無効な効果の従属値は保持する
void draw_post_process_controls(EditorLanguage a_language, ScenePostProcess &a_post, bool &a_vignette)
{
    const auto text = [a_language](const char *a_english, const char *a_japanese)
    { return editor_text(a_language, a_english, a_japanese); };
    const auto slider = [](const char *a_label, float &a_value, float a_min, float a_max)
    {
        ImGui::SliderFloat(a_label, &a_value, a_min, a_max, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    };
    if (ImGui::TreeNodeEx(text("Exposure and bloom###PostExposure", "露出とブルーム###PostExposure"),
                          ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::Checkbox(text("Tone mapping###toneMapping", "トーンマッピング###toneMapping"), &a_post.toneMapping);
        ImGui::Checkbox(text("Auto exposure###autoExposure", "自動露出###autoExposure"), &a_post.autoExposure);
        slider(text("Exposure (EV)###exposureEv", "露出補正 (EV)###exposureEv"),
               a_post.exposureEv, -12.0f, 12.0f);
        slider(text("Bloom###bloom", "ブルーム###bloom"),
               a_post.bloom, 0.0f, 4.0f);
        ImGui::BeginDisabled(a_post.bloom == 0.0f);
        slider(text("Bloom threshold###threshold", "輝度の閾値###threshold"),
               a_post.threshold, 0.0f, 64.0f);
        slider(text("Bloom spread###spread", "光の広がり###spread"), a_post.bloomSpread, 0, 1);
        slider(text("Lens dirt###lensDirt", "レンズの汚れ###lensDirt"), a_post.lensDirt, 0, 2);
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx(text("Image quality###PostQuality", "画質###PostQuality"),
                          ImGuiTreeNodeFlags_None))
    {
        slider(text("Render scale###renderScale", "内部解像度の倍率###renderScale"), a_post.renderScale, 0.5f, 1.0f);
        a_post.minimumRenderScale = (std::min)(a_post.minimumRenderScale, a_post.renderScale);
        ImGui::Checkbox(text("Dynamic resolution###dynamicScale", "動的解像度###dynamicScale"), &a_post.dynamicResolution);
        if (a_post.dynamicResolution)
        {
            slider(text("Minimum scale###minScale", "最低倍率###minScale"), a_post.minimumRenderScale, 0.5f,
                   a_post.renderScale);
            slider(text("GPU budget (ms)###gpuBudget", "GPU 予算 (ms)###gpuBudget"), a_post.gpuBudgetMs, 1, 100);
        }
        ImGui::Checkbox(text("Edge smoothing###edgeSmoothing", "輪郭の平滑化###edgeSmoothing"), &a_post.edgeSmoothing);
        ImGui::Checkbox(text("Temporal AA###taa", "時間的アンチエイリアス###taa"), &a_post.temporalSmoothing);
        ImGui::BeginDisabled(!a_post.temporalSmoothing);
        slider(text("History weight###historyWeight", "履歴の重み###historyWeight"), a_post.historyWeight, 0, 0.98f);
        ImGui::EndDisabled();
        slider(text("Sharpen###sharpening", "鮮鋭化###sharpening"),
               a_post.sharpening, 0.0f, 1.0f);
        slider(text("SSAO###ambientOcclusion", "環境遮蔽###ambientOcclusion"),
               a_post.ambientOcclusion, 0.0f, 1.0f);
        slider(text("SSAO radius###aoRadius", "遮蔽の半径###aoRadius"), a_post.occlusionRadius, 0.01f, 10);
        slider(text("Screen reflections###reflections", "スクリーン空間反射###reflections"),
               a_post.reflections, 0.0f, 1.0f);
        ImGui::BeginDisabled(a_post.reflections == 0);
        slider(text("SSR ray length###ssrLength", "反射の探索距離###ssrLength"), a_post.reflectionDistance, 0.1f, 250);
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
    auto &weather = a_post.weather;
    if (ImGui::TreeNodeEx(text("Sky and atmosphere###PostSky", "空と大気###PostSky"),
                          ImGuiTreeNodeFlags_None))
    {
        ImGui::Checkbox(text("Procedural sky###proceduralSky", "空の自動生成###proceduralSky"), &a_post.proceduralSky);
        slider(text("Sun altitude###sunElevation", "太陽高度###sunElevation"),
               a_post.sunElevation, -90.0f, 90.0f);
        ImGui::Checkbox(text("Solar clock###useSolarClock", "時刻で天体を動かす###useSolarClock"),
                        &weather.useSolarClock);
        slider(text("Time of day###solarHour", "時刻###solarHour"), weather.solarHour, 0.0f, 24.0f);
        slider(text("Sun azimuth###sunAzimuth", "太陽方位###sunAzimuth"), weather.sunAzimuth, -180.0f, 180.0f);
        ImGui::Checkbox(text("Light scene with sun and moon###celestialLighting", "太陽と月を光源に追加###celestialLighting"), &weather.celestialLighting);
        slider(text("Sun intensity###sunPower", "太陽の強度###sunPower"), weather.sunPower, 0.0f, 20.0f);
        slider(text("Moon intensity###moonPower", "月の強度###moonPower"), weather.moonPower, 0.0f, 4.0f);
        ImGui::BeginDisabled(!a_post.proceduralSky);
        slider(text("Turbidity###haze", "大気の濁度###haze"), weather.haze, 1.0f, 10.0f);
        slider(text("Ground albedo###groundAlbedo", "地面の反射率###groundAlbedo"), weather.groundAlbedo, 0.0f, 1.0f);
        slider(text("Star brightness###starPower", "星の明るさ###starPower"), weather.starPower, 0.0f, 10.0f);
        slider(text("Star threshold###starCutoff", "星の閾値###starCutoff"), weather.starCutoff, 0.95f, 1.0f);
        slider(text("Cloud cover###cloudCover", "雲量###cloudCover"),
               a_post.cloudCover, 0.0f, 1.0f);
        slider(text("Cloud base###cloudBase", "雲底高度###cloudBase"), weather.cloudBase, 5.0f, 5000.0f);
        slider(text("Cloud depth###cloudDepth", "雲の厚さ###cloudDepth"), weather.cloudDepth, 1.0f, 2000.0f);
        ImGui::EndDisabled();
        slider(text("Height fog###fogDensity", "高さ霧の密度###fogDensity"),
               a_post.fogDensity, 0.0f, 1.0f);
        ImGui::BeginDisabled(a_post.fogDensity == 0.0f);
        slider(text("Height falloff###fogFalloff", "高さ減衰###fogFalloff"),
               a_post.fogFalloff, 0.0f, 4.0f);
        int fogMode = static_cast<int>(weather.fogMode);
        if (ImGui::Combo(text("Fog model###fogMode", "霧の方式###fogMode"), &fogMode,
                         text("Height\0Ray march\0Froxel\0", "高さ霧\0レイマーチ\0フロクセル\0")))
        {
            weather.fogMode = static_cast<std::uint32_t>(fogMode);
        }
        slider(text("Local fog density###localFogDensity", "局所霧の濃度###localFogDensity"), weather.localFogDensity, 0.0f, 10.0f);
        slider(text("Fog center X###fogX", "局所霧の中心 X###fogX"), weather.localFogX, -1000.0f, 1000.0f);
        slider(text("Fog center Y###fogY", "局所霧の中心 Y###fogY"), weather.localFogY, -1000.0f, 1000.0f);
        slider(text("Fog center Z###fogZ", "局所霧の中心 Z###fogZ"), weather.localFogZ, -1000.0f, 1000.0f);
        slider(text("Local fog radius###fogRadius", "局所霧の半径###fogRadius"), weather.localFogRadius, 0.01f, 5000.0f);
        slider(text("Base height###fogBase", "基準高度###fogBase"), weather.fogBase, -1000.0f, 3000.0f);
        slider(text("Start distance###fogStart", "開始距離###fogStart"), weather.fogStart, 0,
               (std::min)(1000.0f, weather.fogEnd - 0.01f));
        slider(text("End distance###fogEnd", "終了距離###fogEnd"), weather.fogEnd,
               (std::max)(1.0f, weather.fogStart + 0.01f), 5000);
        slider(text("Minimum opacity###minimumFog", "最小濃度###minimumFog"), weather.minimumFog, 0.0f, 1.0f);
        float fogColor[] = {weather.fogRed, weather.fogGreen, weather.fogBlue};
        if (ImGui::ColorEdit3(text("Fog color###fogColor", "霧の色###fogColor"), fogColor))
        {
            weather.fogRed = fogColor[0];
            weather.fogGreen = fogColor[1];
            weather.fogBlue = fogColor[2];
        }
        slider(text("Light scattering###scattering", "散乱強度###scattering"), weather.scattering, 0.0f, 5.0f);
        ImGui::EndDisabled();
        slider(text("Lens flare###flare", "レンズフレア###flare"),
               a_post.flare, 0.0f, 2.0f);
        slider(text("Light shafts###lightShafts", "光芒###lightShafts"),
               a_post.lightShafts, 0.0f, 1.0f);
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx(text("Weather and ocean###Weather", "天候と海###Weather")))
    {
        int quality = static_cast<int>(weather.quality);
        if (ImGui::Combo(text("Volume quality###weatherQuality", "雲と霧の品質###weatherQuality"), &quality,
                         text("Low\0Medium\0High\0", "低\0中\0高\0")))
        {
            weather.quality = static_cast<std::uint32_t>(quality);
        }
        slider(text("Wind speed###windSpeed", "風速###windSpeed"), weather.windSpeed, 0.0f, 40.0f);
        slider(text("Wind azimuth###windAzimuth", "風向###windAzimuth"), weather.windAzimuth, -180.0f, 180.0f);
        slider(text("Precipitation###rainfall", "降雨量###rainfall"), weather.rainfall, 0.0f, 1.0f);
        ImGui::BeginDisabled(weather.rainfall == 0);
        slider(text("Wetness###wetness", "濡れ具合###wetness"), weather.wetness, 0.0f, 1.0f);
        slider(text("Splash###splash", "跳ね返り###splash"), weather.splash, 0.0f, 1.0f);
        ImGui::EndDisabled();
        ImGui::Checkbox(text("Ocean###ocean", "海面###ocean"), &weather.ocean);
        ImGui::BeginDisabled(!weather.ocean);
        slider(text("Water level###seaLevel", "海面の高さ###seaLevel"), weather.seaLevel, -1000.0f, 1000.0f);
        slider(text("Wave height###waves", "波の強さ###waves"), weather.waves, 0.0f, 4.0f);
        slider(text("Foam###foam", "白波###foam"), weather.foam, 0.0f, 1.0f);
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx(text("Camera and lens###PostLens", "カメラとレンズ###PostLens"),
                          ImGuiTreeNodeFlags_None))
    {
        slider(text("Blur radius###aperture", "ボケ半径###aperture"),
               a_post.aperture, 0.0f, 24.0f);
        ImGui::BeginDisabled(a_post.aperture == 0.0f);
        ImGui::DragFloat(text("Focus distance###focusDistance", "ピント距離###focusDistance"),
                         &a_post.focusDistance, (std::max)(0.01f, a_post.focusDistance * 0.01f),
                         0.01f, 10000.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        ImGui::EndDisabled();
        slider(text("Motion blur###motionBlur", "モーションブラー###motionBlur"),
               a_post.motionBlur, 0.0f, 2.0f);
        slider(text("Distortion###distortion", "レンズ歪み###distortion"),
               a_post.distortion, -0.4f, 0.4f);
        slider(text("Chromatic aberration###chromaticAberration", "色収差###chromaticAberration"),
               a_post.chromaticAberration, 0.0f, 0.1f);
        slider(text("Lens droplets###rain", "レンズの水滴###rain"),
               a_post.rain, 0.0f, 1.0f);
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx(text("Finishing###PostFinish", "仕上げ###PostFinish"),
                          ImGuiTreeNodeFlags_None))
    {
        ImGui::Checkbox(text("Vignette###SceneVignette", "ヴィネット###SceneVignette"), &a_vignette);
        ImGui::BeginDisabled(!a_vignette);
        slider(text("Vignette amount###vignetteStrength", "ヴィネット強度###vignetteStrength"),
               a_post.vignetteStrength, 0.0f, 1.0f);
        slider(text("Vignette start###vignetteStart", "ヴィネット範囲###vignetteStart"),
               a_post.vignetteStart, 0.0f, 1.99f);
        ImGui::EndDisabled();
        slider(text("Grain###filmGrain", "フィルム粒子###filmGrain"),
               a_post.filmGrain, 0.0f, 1.0f);
        slider(text("Scanlines###scanlines", "走査線###scanlines"),
               a_post.scanlines, 0.0f, 1.0f);
        ImGui::TreePop();
    }
}

/// @brief Snapshot の組立てに必要な保存値を Catalog から借用する
[[nodiscard]] Result<std::span<const EffectEmitterDesc>> resolve_effect_emitters(const AssetCatalog &a_catalog,
                                                                                std::string_view a_assetId)
{
    using emittersResult = Result<std::span<const EffectEmitterDesc>>;
    const auto effect = a_catalog.effect(a_assetId);
    if (!effect.has_value())
    {
        return emittersResult::failure(*effect.try_error());
    }
    return emittersResult::success((**effect.try_value()).emitters);
}

/// @brief Effect Editor の試聴専用。Play の音量・出力・再生時間には干渉しない
class EffectPreviewAudio final
{
  public:
    /// @brief Catalog や FileSystem の破棄・交換の前に、借用中の読み込みを終了する
    void reset()
    {
        m_output.reset();
        m_previous.reset();
        m_failed = false;
        m_warned = false;
        m_unavailable = false;
    }

    /// @brief 表示中かつ明示的に試聴を有効にした Preview の進んだ時間だけを評価する
    void update(const EditorEffectPreview *a_preview, const AssetCatalog *a_catalog, IFileSystem *a_files,
                EditorLanguage a_language, std::string &a_notice)
    {
        if (!a_preview || !a_preview->playAudio || !a_catalog || !a_files)
        {
            reset();
            return;
        }
        if (!a_preview->isPlaying || !a_preview->hasParticles)
        {
            // 停止・Seek 中は発音済みの長い音も止め、再開時の追いかけ再生を防ぐ
            m_output.reset();
            m_previous.reset();
            return;
        }
        if (m_unavailable)
        {
            return;
        }
        if (!m_output)
        {
            auto output = create_windows_audio_system(
                [a_catalog, a_files](std::string_view a_id, std::stop_token a_stop)
                { return a_catalog->read_audio(*a_files, a_id, a_stop); },
                [this](const Error &a_error) { report(a_error); });
            if (output.has_value())
            {
                m_output = output.take_value();
            }
            else
            {
                report(*output.try_error());
            }
        }
        if (!m_output || !m_output->has_output())
        {
            // 出力先がない環境では毎 Frame 再初期化せず、試聴を再度 ON にした時に再試行する
            a_notice = editor_text(a_language, "Warning: no audio output. Enable preview sound again to retry.",
                                   "警告：音声出力がありません。再試行するには試聴を入れ直してください。");
            m_output.reset();
            m_unavailable = true;
            return;
        }

        // 再生途中で試聴を有効にした場合は、現在時刻より前のノードを一斉に鳴らさない
        const auto now = a_preview->ageSeconds;
        const bool wrapped = m_previous && a_preview->audioLoopEnd > a_preview->audioLoopStart;
        const double before = now == 0.0 && !wrapped && m_previous != 0.0 ? -1.0 : m_previous.value_or(now);
        m_previous = now;
        if (wrapped || now > before)
        {
            const EffectAudioStep step{before, now, a_preview->audioLoopStart, a_preview->audioLoopEnd,
                                       a_preview->hiddenNodes, a_preview->soloNode};
            const auto result = emit_effect_audio(a_preview->emitters, step,
                [a_catalog](std::string_view a_id) { return resolve_effect_emitters(*a_catalog, a_id); },
                [this](std::string_view a_id, float a_gain)
                {
                    const auto played = m_output->play(a_id, AudioBus::Sfx, false, a_gain);
                    if (!played.has_value())
                    {
                        report(*played.try_error());
                    }
                });
            if (!result.has_value())
            {
                report(*result.try_error());
            }
        }
        if (!m_warned && m_failed.load())
        {
            a_notice = editor_text(a_language, "Warning: an effect sound could not be played. Check the log.",
                                   "警告：試聴できない音源があります。ログを確認してください。");
            m_warned = true;
        }
    }

  private:
    /// @brief 音声 Thread から UI に触れず、同じ試聴中にログを繰り返さない
    void report(const Error &a_error)
    {
        if (!m_failed.exchange(true))
        {
            report_log_error("EffectPreview", a_error, LogLevel::Warning);
        }
    }

    std::optional<double> m_previous;
    bool m_unavailable = false;
    bool m_warned = false;
    std::atomic<bool> m_failed{false};
    // Worker が参照する診断用の Atomic よりも先に破棄する
    std::unique_ptr<IAudioSystem> m_output;
};

/// @brief モジュールは Content 直下の専用フォルダー内だけで交換し、任意 Path の入力を許さない
[[nodiscard]] Result<Path> module_path(const Path &a_root, std::string_view a_name)
{
    if (a_name.empty() || a_name.size() >= 72 ||
        !std::ranges::all_of(a_name, [](unsigned char a_c)
        {
            return (a_c >= 'a' && a_c <= 'z') || (a_c >= 'A' && a_c <= 'Z') || (a_c >= '0' && a_c <= '9') ||
                   a_c == '_' || a_c == '-' || a_c >= 128;
        }))
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "EffectModule.invalid_name"});
    }
    return a_root.join("EffectModules/" + std::string(a_name) + ".cuefxmodule");
}

/// @brief Assets の選択中 Folder に上書きせず、既定値を持つ Effect を作る
[[nodiscard]] Result<void> create_editor_effect(IFileSystem &a_files, const Path &a_contentRoot,
                                                const Path &a_folder)
{
    for (std::uint32_t suffix = 0; suffix != (std::numeric_limits<std::uint32_t>::max)(); ++suffix)
    {
        const auto fileName = suffix == 0 ? "New Effect.cuefx" : "New Effect(" + std::to_string(suffix) + ").cuefx";
        const auto file = a_folder.join(fileName);
        if (!file.has_value())
        {
            return Result<void>::failure(*file.try_error());
        }
        const auto status = a_files.stat(*file.try_value());
        if (!status.has_value())
        {
            return Result<void>::failure(*status.try_error());
        }
        if (*status.try_value())
        {
            continue;
        }
        auto id = create_windows_uuid();
        if (!id.has_value())
        {
            return Result<void>::failure(*id.try_error());
        }
        const auto created = create_effect_asset(a_files, a_contentRoot, *file.try_value(), *id.try_value());
        return created.has_value() ? Result<void>::success() : Result<void>::failure(*created.try_error());
    }
    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.effect_name_unavailable"});
}

/// @brief Preview・Scene・UI で使う描画資源をまとめ、同じ Asset を一度だけ登録する
[[nodiscard]] SceneEffectReferences scene_effect_references(std::span<const RenderEffectEmitter> a_scene,
                                                           std::span<const RenderEffectEmitter> a_preview,
                                                           std::span<const GameUiWidget> a_gameUi)
{
    SceneEffectReferences ids;
    for (const auto emitters : {a_scene, a_preview})
    {
        for (const auto &emitter : emitters)
        {
            if (emitter.textureAssetId)
            {
                ids.textures.emplace_back(*emitter.textureAssetId);
            }
            if (emitter.modelAssetId)
            {
                ids.models.emplace_back(*emitter.modelAssetId);
            }
            if (emitter.materialAssetId)
            {
                ids.materials.emplace_back(*emitter.materialAssetId);
            }
        }
    }
    for (const auto &widget : a_gameUi)
    {
        if (!widget.textureAssetId.empty())
        {
            ids.textures.emplace_back(widget.textureAssetId);
        }
    }
    for (auto *group : {&ids.textures, &ids.models, &ids.materials})
    {
        std::ranges::sort(*group);
        const auto duplicate = std::ranges::unique(*group);
        group->erase(duplicate.begin(), duplicate.end());
    }
    return ids;
}

/// @brief Editor Texture の予算を起動時の GPU メモリ余力から決める
[[nodiscard]] std::uint64_t editor_texture_budget(IBackend &a_backend)
{
    constexpr std::uint64_t k_fallbackBytes = 384ull * 1024 * 1024;
    const auto *device = a_backend.get_render_device();
    if (!device)
    {
        return k_fallbackBytes;
    }
    const auto budget = device->query_memory_budget(VideoMemorySegment::Local);
    if (!budget.has_value() || budget.try_value()->budgetBytes == 0)
    {
        return k_fallbackBytes;
    }
    const auto &memory = *budget.try_value();
    const auto available = memory.budgetBytes - (std::min)(memory.budgetBytes, memory.currentUsageBytes);
    // Geometry、FrameGraph と旧 GPU Frame が新旧の Scene を参照する間の余力を残す
    return available - available / 4;
}

/// @brief 直近に準備した描画 Asset の ID を保持し、通常 Frame での再読込を避ける
struct RenderAssetIds final
{
    std::set<std::string, std::less<>> meshes;
    std::set<std::string, std::less<>> materials;
    std::set<std::string, std::less<>> effectTextures;

    /// @brief Object の直接 Material と Slot 上書きが登録済みか確認する
    [[nodiscard]] bool contains(const RenderObjectData &a_object) const
    {
        return (a_object.meshId == k_cubeMeshId || meshes.contains(a_object.meshId)) &&
               (!a_object.materialId || materials.contains(*a_object.materialId)) &&
               std::ranges::all_of(a_object.materialSlotOverrides,
                   [&](const auto &a_slot) { return materials.contains(a_slot.materialAssetId); });
    }
};

/// @brief 公開する Asset の ID を先に確保し、準備失敗時も旧描画世代を保つ
[[nodiscard]] RenderAssetIds render_asset_ids(const SceneAssets &a_assets)
{
    RenderAssetIds ids;
    for (const auto &mesh : a_assets.meshes)
    {
        ids.meshes.insert(mesh.assetId);
    }
    for (const auto &material : a_assets.materials)
    {
        ids.materials.insert(material.assetId);
    }
    return ids;
}

/// @brief 再読込済みの直接参照を記録し、失敗した同じ要求は次の操作まで繰り返さない
[[nodiscard]] RenderAssetIds requested_asset_ids(std::span<const RenderObjectData> a_objects,
                                                  std::span<const RenderDecalData> a_decals,
                                                  const SceneEffectReferences &a_effects)
{
    RenderAssetIds ids;
    for (const auto id : a_effects.textures)
    {
        ids.effectTextures.emplace(id);
    }
    for (const auto id : a_effects.models)
    {
        ids.meshes.emplace(id);
    }
    for (const auto id : a_effects.materials)
    {
        ids.materials.emplace(id);
    }
    for (const auto &decal : a_decals)
    {
        ids.materials.insert(decal.materialId);
    }
    for (const auto &object : a_objects)
    {
        ids.meshes.insert(object.meshId);
        if (object.materialId)
        {
            ids.materials.insert(*object.materialId);
        }
        for (const auto &slot : object.materialSlotOverrides)
        {
            ids.materials.insert(slot.materialAssetId);
        }
    }
    return ids;
}

/// @brief Sample がある CPU 区間の平均・p95・最大経過時間を ms で表示する
void show_timing(const char *a_name, const TimingStatistics &a_statistics)
{
    // 標本がある項目だけを時間値として表示する
    if (a_statistics.sampleCount)
    {
        ImGui::Text("%s: avg %.3f / p95 %.3f / max %.3f ms (%zu samples)", a_name,
                    std::chrono::duration<double, std::milli>(a_statistics.averageDuration).count(),
                    std::chrono::duration<double, std::milli>(a_statistics.p95Duration).count(),
                    std::chrono::duration<double, std::milli>(a_statistics.maxDuration).count(),
                    a_statistics.sampleCount);
    }
    else
    {
        ImGui::Text("%s: --", a_name);
    }
}

/// @brief Main が取得した計測 Snapshot を既定 Test Window に表示する
[[nodiscard]] Result<void> build_test_window(const FrameTimingInfo &a_frameTiming, const ImGuiTimingInfo &a_uiTiming,
                                             const MainFrameGraphPerformance &a_graphPerformance,
                                             const InputLatencyInfo &a_inputLatency, const Project *a_project,
                                             const Scene *a_scene, EditorLanguage a_language)
{
    const auto text = [a_language](const char *a_english, const char *a_japanese)
    { return editor_text(a_language, a_english, a_japanese); };
    // 初回の位置と寸法だけ指定し、以後の移動と Layout 保存を妨げない
    ImGui::SetNextWindowPos({32.0f, 32.0f}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({640.0f, 480.0f}, ImGuiCond_FirstUseEver);
    if (ImGui::Begin(text("Test", "診断###Test")))
    {
        ImGui::Text(text("TEST", "診断情報"));
        // Project 設定は Host が所有し、UI へは不変の表示値だけを借用する
        if (a_project)
        {
            ImGui::Text(text("Project: %s", "プロジェクト: %s"), a_project->descriptor().name.c_str());
        }
        if (a_scene)
            ImGui::Text(text("Scene: %s (%zu objects)", "シーン: %s（%zu オブジェクト）"),
                        a_scene->descriptor().name.c_str(), a_scene->descriptor().objects.size());
        // 開始制限後も Render 完了時刻は揺れるため、直近の平均間隔から完了頻度を求める
        // 各 Frame の FPS を平均せず、Sample 数 / 合計経過時間と等価な値を使う
        const auto &intervals = a_frameTiming.frameInterval;
        // 平均 Frame 間隔の逆数から平均 FPS を求める
        const auto interval = std::chrono::duration<double>(intervals.averageDuration).count();
        if (intervals.sampleCount != 0 && interval > 0.0)
        {
            ImGui::Text(
                text("FrameController FPS: %.1f (avg %zu intervals)", "FrameController FPS: %.1f（%zu 区間の平均）"),
                1.0 / interval, intervals.sampleCount);
        }
        else
        {
            // 二つの Render 完了点が揃うまでは FPS を計算せず、起動直後の零除算を避ける
            ImGui::Text("FrameController FPS: --");
        }
        // 平均 FPS と同じ Render 完了間隔の最新 Sample から、瞬間的な揺れを表示する
        const auto lastInterval = std::chrono::duration<double>(intervals.lastDuration).count();
        if (intervals.sampleCount != 0 && lastInterval > 0.0)
        {
            ImGui::Text(text("FrameController FPS (instant): %.1f", "FrameController FPS（瞬間）: %.1f"),
                        1.0 / lastInterval);
        }
        else
        {
            ImGui::Text(text("FrameController FPS (instant): --", "FrameController FPS（瞬間）: --"));
        }
        // GPU 時間と混同しないよう CPU の経過時間であることと集計枠数を表示する
        ImGui::Text(text("CPU timings (last 120 samples)", "CPU 計測（直近 120 件）"));
        show_timing("Main", a_frameTiming.main);
        show_timing("Update", a_frameTiming.update);
        show_timing("Render", a_frameTiming.render);
        ImGui::Text(text("Completed Render frames: %llu", "Render 完了フレーム数: %llu"),
                    static_cast<unsigned long long>(a_frameTiming.render.totalSampleCount));
        // 平均 FPS だけでは見えない Frame Pacing の揺れを実際の完了間隔で確認する
        show_timing(text("Frame interval", "フレーム間隔"), intervals);
        show_timing(text("FPS wait", "FPS 制限の待機"), a_frameTiming.limitWait);
        // 直近 120 回の確認と直近 120 回の待機は別の母集団。件数は系列開始からの累計で比較する
        const auto showWait = [&](const char *a_label, const TimingStatistics &a_checks,
                                  const TimingStatistics &a_waits)
        {
            show_timing(a_label, a_checks);
            ImGui::Indent();
            ImGui::Text(text("Wait path / checks: %llu / %llu", "待機経路 / 確認回数: %llu / %llu"),
                        static_cast<unsigned long long>(a_waits.totalSampleCount),
                        static_cast<unsigned long long>(a_checks.totalSampleCount));
            show_timing(text("Wait only", "待機時のみ"), a_waits);
            ImGui::Unindent();
        };
        showWait(text("Frame permit", "フレーム開始許可"), a_frameTiming.permitWait, a_frameTiming.permitBlocked);
        show_timing(text("Post-Present readiness wait", "Present 後の準備待ち"), a_frameTiming.presentationWait);
        show_timing(text("Cycle interval", "サイクル間隔"), a_frameTiming.cycleInterval);
        show_timing(text("Frame adopted -> Render start", "フレーム採用 → Render 開始"),
                    a_frameTiming.inputToRenderStart);
        show_timing(text("Frame adopted -> CPU Render complete", "フレーム採用 → CPU Render 完了"),
                    a_frameTiming.inputToRenderComplete);
        ImGui::TextUnformatted(text("Input event latency (last 120 reflected events, CPU only)",
                                    "入力遅延（直近 120 件の反映済みイベント、CPU のみ）"));
        ImGui::TextUnformatted(
            text("Origin: Window message dispatch; Present return is not screen display",
                 "計測起点: ウィンドウメッセージの配信。実際の表示には Present 復帰後の時間も含まれます。"));
        show_timing(text("Input -> Frame capture", "入力 → フレーム採取"), a_inputLatency.toFrameCapture);
        show_timing(text("Input -> Render start", "入力 → Render 開始"), a_inputLatency.toRenderStart);
        show_timing(text("Input -> Present call", "入力 → Present 呼び出し"), a_inputLatency.toPresentStart);
        show_timing(text("Input -> Present return", "入力 → Present 復帰"), a_inputLatency.toPresentReturn);
        show_timing(text("Input -> CPU Render complete", "入力 → CPU Render 完了"), a_inputLatency.toCpuComplete);
        ImGui::Text(text("Input observed / reflected / presented: %llu / %llu / %llu",
                         "入力の検出 / 反映 / 提出: %llu / %llu / %llu"),
                    static_cast<unsigned long long>(a_inputLatency.observedEvents),
                    static_cast<unsigned long long>(a_inputLatency.assignedEvents),
                    static_cast<unsigned long long>(a_inputLatency.presentedEvents));
        ImGui::Text(text("Input skipped / invalid: %llu / %llu; last event / frame / present: %llu / %llu / %llu",
                         "スキップ / 無効な入力: %llu / %llu、最新のイベント / フレーム / Present: %llu / %llu / %llu"),
                    static_cast<unsigned long long>(a_inputLatency.skippedEvents),
                    static_cast<unsigned long long>(a_inputLatency.invalidEvents),
                    static_cast<unsigned long long>(a_inputLatency.lastEventId),
                    static_cast<unsigned long long>(a_inputLatency.lastFrame),
                    static_cast<unsigned long long>(a_inputLatency.lastPresent));
        show_timing(text("UI build", "UI 構築"), a_uiTiming.uiBuild);
        show_timing(text("Snapshot copy", "スナップショットのコピー"), a_uiTiming.snapshotCopy);
        show_timing(text("ImGui lock wait", "ImGui ロック待ち"), a_uiTiming.contextWait);
        show_timing(text("ImGui GPU fence (wait only)", "ImGui GPU フェンス（待機時のみ）"), a_uiTiming.gpuWait);
        showWait(text("ImGui ring reuse", "ImGui リング再利用"), a_uiTiming.ringWait, a_uiTiming.ringBlocked);
        show_timing(text("Graph record", "グラフのコマンド記録"), a_graphPerformance.record);
        showWait(text("Graph frame fence wait", "グラフのフレームフェンス待ち"), a_graphPerformance.frameWait,
                 a_graphPerformance.frameBlocked);
        show_timing(text("Present total", "Present 全体"), a_graphPerformance.present);
        show_timing("Present API", a_graphPerformance.presentApi);
        show_timing(text("Presentation statistics", "表示統計の取得"), a_graphPerformance.presentationStatistics);
        show_timing(text("Main admission wait (per check)", "Main の開始待ち（確認単位）"),
                    a_graphPerformance.admissionWait);
        showWait(text("Main GPU wait", "Main の GPU 待ち"), a_graphPerformance.mainGpuWait,
                 a_graphPerformance.mainGpuBlocked);
        showWait(text("Main DXGI wait", "Main の DXGI 待ち"), a_graphPerformance.mainPresentationWait,
                 a_graphPerformance.mainPresentationBlocked);
        showWait(text("Main resource wait", "Main のリソース待ち"), a_graphPerformance.mainResourceWait,
                 a_graphPerformance.mainResourceBlocked);
        showWait(text("GPU queue limit wait", "GPU キュー上限の待機"), a_graphPerformance.gpuQueueWait,
                 a_graphPerformance.gpuQueueBlocked);
        showWait(text("Pre-record readiness wait", "コマンド記録前の準備待ち"),
                 a_graphPerformance.presentationReadyWait, a_graphPerformance.presentationReadyBlocked);
        show_timing(text("Present return interval", "Present 復帰の間隔"), a_graphPerformance.presentInterval);
        show_timing(text("Display interval (DXGI derived)", "表示間隔（DXGI から算出）"),
                    a_graphPerformance.displayInterval);
        ImGui::Text(text("Unfinished GPU frames: %u / peak %u", "GPU 未完了フレーム数: %u / 最大 %u"),
                    a_graphPerformance.unfinishedGpuFrames, a_graphPerformance.peakUnfinishedGpuFrames);
        ImGui::Text(text("DXGI display timing: %s", "DXGI の表示時刻: %s"),
                    !a_graphPerformance.presentation.hasDisplayTiming ? text("unavailable", "取得不可")
                    : a_graphPerformance.presentation.isDisplayTimeEstimated
                        ? text("estimated from refresh", "リフレッシュ間隔から推定")
                        : text("QPC sample", "QPC の計測値"));
        ImGui::Text(text("GPU timings (last 120 completed samples)", "GPU 計測（直近 120 件の完了分）"));
        // GPU 時間は回収済み標本のある Pass だけを表示する
        for (const auto &pass : a_graphPerformance.gpuPasses)
        {
            if (pass.isAvailable)
            {
                show_timing(pass.name.c_str(), pass.statistics);
            }
            else
            {
                ImGui::Text("%s: --", pass.name.c_str());
            }
        }
    }
    ImGui::End();
    return Result<void>::success();
}

/// @brief Graph が Manager を直接所有せず、Editor の所有先から実記録を借用する
class EditorImGuiRenderer final : public IImGuiRenderer
{
  public:
    /// @brief EditorHost 内の安定した所有先を Graph 破棄まで借用する
    explicit EditorImGuiRenderer(const std::unique_ptr<ImGuiManager> &a_manager) noexcept : m_manager(&a_manager)
    {
    }

    /// @brief Graph 記録時に生成済み Manager を検証し、公式 DX12 記録入口へ委譲する
    [[nodiscard]] Result<void> record_draw_data(FrameGraphContext &a_context) override
    {
        return *m_manager ? (*m_manager)->record_draw_data(a_context)
                          : Result<void>::failure({ErrorCategory::InvalidState, "EditorImGuiRenderer.manager"});
    }

    /// @brief 今回の Scene / Game 描画先を各 View の論理参照へ解決して記録する
    [[nodiscard]] Result<void> record_scene_draw_data(FrameGraphContext &a_context,
                                                      FrameGraphResourceHandle a_scene,
                                                      FrameGraphResourceHandle a_game) override
    {
        return *m_manager ? (*m_manager)->record_draw_data(a_context, a_scene, a_game)
                          : Result<void>::failure({ErrorCategory::InvalidState, "EditorImGuiRenderer.manager"});
    }

    /// @brief 三つの View は GPU 枠ごとに独立した UI 用 Descriptor を持つ
    [[nodiscard]] Result<void> record_effect_draw_data(FrameGraphContext &a_context, FrameGraphResourceHandle a_scene,
        FrameGraphResourceHandle a_game, FrameGraphResourceHandle a_effect) override
    {
        return *m_manager ? (*m_manager)->record_draw_data(a_context, a_scene, a_game, a_effect)
                          : Result<void>::failure({ErrorCategory::InvalidState, "EditorImGuiRenderer.manager"});
    }

  private:
    const std::unique_ptr<ImGuiManager> *m_manager;
};

} // namespace

/// @brief Main と Render の境界で一件の Shader 再読込要求とその結果を受け渡す
struct EditorHost::ShaderReload final
{
    enum class State { Idle, Requested, Completed };
    std::atomic<State> state = State::Idle;
    const dx12::DX12ResourceContext *resources = nullptr;
    IFileSystem *files = nullptr;
    std::chrono::steady_clock::time_point nextCheck{};
    std::optional<Result<std::size_t>> result;
};

/// @brief 編集正本と Panel の一時状態を所有し、Native Window は稼働中だけ借用する
struct EditorHost::EditingState final
{
    /// @brief Modal の応答まで所有し、File 選択時の借用を Frame 間へ持ち越さない
    struct PendingChange final
    {
        DocumentChangeKind kind;
        std::optional<Path> file;
        bool shouldSaveProjectEdits = false;
    };
    std::unique_ptr<EditorApplication> application;
    std::unique_ptr<EditorUi> ui;
    Window *window = nullptr;
    std::vector<EditorAction> actions;
    std::optional<EditorSceneViewSurface> lastSurface;
    struct PendingPick final
    {
        std::shared_ptr<ScenePickQuery> query;
        ScenePickRequest input;
        EditorSceneViewCamera camera;
        std::vector<std::string> objectIds;
        std::string sceneId;
        std::uint64_t revision;
        bool isPlay;
    };
    std::optional<PendingPick> pendingPick;
    bool useGpuPicking = true;
    std::string error;
    std::string notice;
    EffectModuleLibrary effectLibrary;
    EditorLanguage language = EditorLanguage::English;
    SceneFrustumCulling frustumCulling = SceneFrustumCulling::Off;
    SceneIndirectBuild indirectBuild = SceneIndirectBuild::Gpu;
    SceneLightingMode lightingMode = SceneLightingMode::Forward;
    SceneDiffuseModel diffuseModel = SceneDiffuseModel::Lambert;
    std::uint32_t effectParticleBudget = k_maxViewEffectParticles;
    bool isVignetteEnabled = false;
    ScenePostProcess postProcess{};
    std::chrono::steady_clock::time_point weatherStart = std::chrono::steady_clock::now();
    SceneResolution resolution;
    std::string lastRenderScene;
    bool lastRenderWasPlay = false;
    SceneShadowSettings shadows{};
    SceneClusterGrid clusterGrid;
    SceneLightList lightList = SceneLightList::CpuClusters;
    SceneMeshMode meshMode = SceneMeshMode::Classic;
    SceneGeometryMode geometryMode = SceneGeometryMode::VertexShader;
    SceneShadingRateSettings shadingRate{};
    SceneTextureFilter textureFilter = SceneTextureFilter::Trilinear;
    SceneRayLighting rayLighting{};
    bool gpuMeshletFrustumCulling = false;
    bool gpuMeshletConeCulling = false;
    bool gpuMeshletOcclusionCulling = false;
    bool gpuMeshletTriangleCulling = false;
    bool useIncrementalUploads = false;
    bool lod = false;
    bool useAuthoredLods = true;
    bool useScreenEdgeLod = false;
    bool useBillboardLod = false;
    bool isLodPreparing = false;
    float lodBias = 0.0f;
    bool useOcclusionCulling = false;
    bool useGpuOcclusionCulling = false;
    SceneHiZBudget hiZBudget{};
    bool useGpuCellOcclusionCulling = false;
    bool useTemporalHiZ = false;
    bool useLogDepthBatches = false;
    float gpuOcclusionCellSize = 8.0f;
    EditorInputSettings inputSettings;
    bool isCloseConfirmed = false;
    bool isDiagnosticsVisible = false;
    std::optional<PendingChange> pendingChange;
    std::vector<std::pair<std::string, std::string>> sceneRecoveries;
    std::string activeRecoverySlot;
    std::optional<std::uint64_t> sceneRecoveryRevision;
    std::chrono::steady_clock::time_point nextSceneRecovery{};
    std::vector<EditorAssetFolder> assetFolders;
    std::vector<EditorAssetTrashEntry> assetTrash;
    std::vector<TextureAsset> textures;
    std::vector<MaterialAsset> materialAssets;
    std::vector<EditorMaterialChoice> materials;
    std::vector<EditorScriptReferenceChoice> scriptReferences;
    std::vector<DataTableAsset> dataTables;
    std::vector<AudioAsset> audioClips;
    std::vector<ModelAsset> models;
    std::vector<SceneViewMeshBounds> meshBounds;
    std::unique_ptr<AssetCatalog> assetCatalog;
    std::shared_ptr<const EditorRetargetData> retarget;
    EffectPreviewAudio previewAudio;
    RenderAssetIds registeredRenderAssets;
    RenderAssetIds requestedRenderAssets;
    std::shared_ptr<const ProjectTextureCache> textureCache;
    std::string skyboxTextureId;
    std::shared_ptr<const TextureResource> skyboxTexture;
    std::optional<diffuseIblCoefficients> skyboxDiffuseIbl;
    bool hasCheckedSkyboxDiffuseIbl = false;
    std::shared_ptr<const TextureResource> skyboxSpecularIbl;
    bool hasCheckedSkyboxSpecularIbl = false;
    std::optional<EditorScriptRemoval> scriptRemoval;
    bool isScriptUsagePreview = false;
    bool needsAssetRefresh = true;
    bool needsRenderAssetRefresh = false;
    bool wasEditorForeground = false;
    std::unique_ptr<PlayClient> play;
    // Play 時点の Scene 設定を保持し、実行中の変更を編集正本へ混ぜない
    std::optional<SceneDescriptor> playScene;
    std::vector<std::optional<std::size_t>> playParents;
    std::unordered_map<std::string, std::size_t> playObjectIndices;
    std::optional<std::uint64_t> appliedViewTick;
    // Editor の Camera だけを上書きし、編集用 / 実行用 World の Camera は変更しない
    std::optional<math::floatTransform> sceneViewCamera;
    GameBuildTarget buildTarget;
    GameAppSettings appSettings;
    bool canSaveAppSettings = true;
    bool previewAppRendering = false;
    GameDisplayPreview gameDisplay;
    // ゲーム音声は Play のプロセスが所有する。停止時に未照会へ戻す
    HardwareManager playHardware;
    DisplaySettings lastPlayDisplay;
    DisplaySettings displayBeforePlay;
    std::string buildStatusText;
    std::unique_ptr<EditorScriptController> scripts;
    std::string scriptStatusText;
    GameBuildConfiguration gameConfiguration = GameBuildConfiguration::Development;
    bool isGameBuildRequired = true;
    std::optional<std::string> gitHead;
    std::chrono::steady_clock::time_point nextGitCheck{};
    bool isGitReloadPending = false;
    std::optional<Path> sceneBeforeCheckout;
    // 構成ごとに実際に Build した HEAD を保持し、同じ出力 Path に残る旧 DLL を拒否する
    std::unordered_map<std::string, std::array<bool, 3>> staleBranchBuilds;
};

/// @brief 準備中の Project の住所を固定し、Controller の借用を commit の前後で維持する
struct EditorHost::PreparedProject final
{
    std::unique_ptr<Project> project;
    std::unique_ptr<EditorApplication> application;
    std::unique_ptr<EditorScriptController> scripts;
    SceneAssets renderAssets;
    RenderAssetIds registeredRenderAssets;
    RenderAssetIds requestedRenderAssets;
    std::vector<SceneViewMeshBounds> meshBounds;
    std::shared_ptr<const ProjectTextureCache> textureCache;
    GameBuildConfiguration gameConfiguration = GameBuildConfiguration::Development;
    std::string settingsError;
    std::optional<std::string> gitHead;
    bool isGitReload = false;
};

/// @brief Editor の表示設定を保持し、下位基盤へ Editor 型を渡さない
EditorHost::EditorHost(EditorHostConfig a_config)
    : m_imguiConfig(std::move(a_config.imgui)),
      m_buildUi(a_config.buildUi ? std::move(a_config.buildUi)
                                 : editorUiCallback{[this]() -> Result<void>
                                                    {
                                                        if (m_editing && !m_editing->isDiagnosticsVisible)
                                                        {
                                                            return Result<void>::success();
                                                        }
                                                        // UI 開始前に取得した同じ計測 Snapshot で FPS と区間を表示する
                                                        return build_test_window(
                                                            m_frameTiming, m_uiTiming, m_graphPerformance,
                                                            m_inputLatency, project(), scene(),
                                                            m_editing ? m_editing->language : EditorLanguage::English);
                                                    }}),
      m_ownerId(std::this_thread::get_id()), m_performancePolicy(a_config.performancePolicy),
      m_project(a_config.project ? std::make_unique<Project>(std::move(*a_config.project)) : nullptr),
      m_scene(std::move(a_config.initialScene)), m_playExecutable(std::move(a_config.playExecutable)),
      m_scriptModule(std::move(a_config.scriptModule)), m_initialGameConfiguration(a_config.gameConfiguration),
      m_gameBuildService(std::move(a_config.gameBuildService)),
      m_gameBuildUnavailableReason(std::move(a_config.gameBuildUnavailableReason)),
      m_ideService(std::move(a_config.ideService)), m_ideUnavailableReason(std::move(a_config.ideUnavailableReason)),
      m_enableProjectOpening(a_config.enableProjectOpening), m_projectDialog(std::move(a_config.projectDialog)),
      m_windows({std::move(a_config.window),
                 frame_config_for_buffering(a_config.frame, a_config.gpu.resourceFrameCount),
                 a_config.presentation,
                 prepare_graph(std::move(a_config.graph)),
                 {[this](Window &a_window) { return initialize_ui(a_window); },
                  {},
                  [this]() { return shutdown_ui(); },
                  [this](IBackend &a_backend, std::uint32_t a_cpuFrames, std::uint32_t a_gpuFrames)
                  {
                      // GPU Backend の生成後に CPU Snapshot の転送枠を用意する
                      if (auto *backend = dynamic_cast<dx12::DX12Backend *>(&a_backend);
                          backend && backend->get_resource_context())
                      {
                          m_shaderReload = std::make_unique<ShaderReload>();
                          m_shaderReload->resources = backend->get_resource_context();
                          m_shaderReload->files = m_windows.file_system();
                          if (const auto *paths = m_windows.storage_paths())
                          {
                              const auto &resources = *m_shaderReload->resources;
                              resources.pipelines.enable_shader_cache(resources.device, paths->shaderCache);
                          }
                      }
                      auto result = m_imgui->initialize_renderer(a_backend, a_gpuFrames);
                      if (!result.has_value())
                      {
                          return result;
                      }
                      if (has_preview() || m_enableProjectOpening)
                      {
                          auto renderer = create_scene_renderer(a_backend, editor_texture_budget(a_backend));
                          if (!renderer.has_value())
                          {
                              return Result<void>::failure(*renderer.try_error());
                          }
                          m_sceneRenderer = renderer.take_value();
                      }
                      return m_imgui->enable_frame_transfer(a_cpuFrames);
                  },
                  [this](std::uint64_t a_frame, std::stop_token a_token) { return build_ui(a_frame, a_token); },
                  [this](std::uint64_t a_frame, std::stop_token a_token, const FrameCallback &a_record)
                  {
                      // 同じ Frame 内で新旧 PSO を混ぜないよう、最初の Pass を記録する前にだけ交換する
                      if (!a_token.stop_requested() && m_shaderReload &&
                          m_shaderReload->state.load(std::memory_order_acquire) == ShaderReload::State::Requested)
                      {
                          auto &request = *m_shaderReload;
                          const auto &resources = *request.resources;
                          request.result.emplace(resources.pipelines.reload_shaders(resources.device, request.files));
                          request.state.store(ShaderReload::State::Completed, std::memory_order_release);
                      }
                      // この Frame の UI が記録されたかを描画 Scope の結果として保持する
                      const auto record = [&]()
                      { return m_imgui->render_frame(a_frame, a_token, a_record, &m_wasInputRendered); };
                      // Main の公開前に取消された Frame は Scene Snapshot の存在を要求しない
                      auto result = m_sceneRenderer && !a_token.stop_requested()
                                        ? m_sceneRenderer->render_frame(a_frame, record)
                                        : record();
                      m_inputRenderFrame = a_frame;
                      return result;
                  },
                  [this](IBackend &a_backend, std::uint32_t a_cpuFrames, std::uint32_t a_gpuFrames)
                  {
                      if (m_sceneRenderer)
                      {
                          auto discarded = m_sceneRenderer->discard_pending();
                          if (!discarded.has_value())
                          {
                              return discarded;
                          }
                      }
                      return m_imgui->reconfigure_renderer(a_backend, a_cpuFrames, a_gpuFrames);
                  },
                  std::move(a_config.simulationUpdate),
                  std::move(a_config.prepareFrame),
                  [this]() { return m_imgui->is_renderer_ready(); },
                  [this](std::vector<InputEventTiming> &a_events) { return m_imgui->take_input_events(a_events); },
                  [this](std::uint64_t a_frame) -> Result<bool>
                  {
                      return a_frame == m_inputRenderFrame
                                 ? Result<bool>::success(m_wasInputRendered)
                                 : Result<bool>::failure({ErrorCategory::InvalidState, "EditorHost.input_frame"});
                  },
                  std::move(a_config.createBackend),
                  [this]() -> Result<bool>
                  {
                      if (!m_editing || m_editing->isCloseConfirmed)
                      {
                          return Result<bool>::success(true);
                      }
                      // Windows Close は一度取り消して Frame を継続し、ImGui の応答後に再要求する
                      auto confirmed = begin_document_change(DocumentChangeKind::Exit);
                      if (!confirmed.has_value())
                      {
                          m_editing->error = confirmed.try_error()->operation;
                          return Result<bool>::success(false);
                      }
                      if (*confirmed.try_value())
                      {
                          clear_owned_scene_recovery();
                      }
                      return confirmed;
                  }},
                 std::move(a_config.storage),
                 std::move(a_config.fileSystem),
                 a_config.logging,
                 a_config.gpu,
                 a_config.performancePolicy,
                 a_config.simulation,
                 a_config.clock})
{
}

/// @brief 下位の所有 Logger を構築 Thread へ借用する
ILogger *EditorHost::logger() const noexcept
{
    return m_windows.logger();
}

const Path *EditorHost::log_file_path() const noexcept
{
    return m_windows.log_file_path();
}

/// @brief 実行資源の停止後も残る共通 Profiler の集計を取得する
Result<ProfilerSnapshot> EditorHost::profiler_snapshot() const
{
    return m_windows.profiler_snapshot();
}

/// @brief Editor の表示を抽象 Pass として下位 Host へ渡し、明示された Pass は優先する
MainFrameGraphConfig EditorHost::prepare_graph(MainFrameGraphConfig a_config)
{
    auto configure = std::move(a_config.configure);
    m_hasSceneView = !a_config.displayPass && !a_config.displayPassFactory;
    // 注入 Pass は従来どおり利用できるよう、呼出側の構成にはその Clear 規則を適用する
    if (m_hasSceneView && !configure)
    {
        a_config.isFinalColorClearEnabled = false;
    }
    const bool clearsPrimary = !a_config.isFinalColorClearEnabled;
    // 初回構築または Resize でドライバーが任意機能を拒否したら、その機能を除いて作り直す
    a_config.recoverBuild = [this, previous = std::move(a_config.recoverBuild)](const Error &a_error)
    {
        return (m_sceneRenderer && m_sceneRenderer->recover_setup_failure(a_error)) ||
               (previous && previous(a_error));
    };
    a_config.configure = [this, configure = std::move(configure), clearsPrimary](
                             FrameGraph &a_graph, FrameGraphResourceHandle a_finalColor) -> Result<void>
    {
        if (configure)
        {
            auto configured = configure(a_graph, a_finalColor);
            if (!configured.has_value())
            {
                return configured;
            }
        }
        if (!m_sceneRenderer)
        {
            return Result<void>::success();
        }
        return m_sceneRenderer->add_passes(a_graph,
            {.hasSecondaryView = m_hasSceneView,
             .shouldClearPrimaryColor = clearsPrimary,
             .enablePrimaryDebug = m_hasSceneView,
             .enableDeferred = true,
             .enableModern = m_sceneRenderer->supports_modern(),
             .enableMeshShader = m_sceneRenderer->supports_mesh_shader(),
             .enableEffectPreview = m_hasSceneView,
             .enablePostProcessing = m_hasSceneView,
             .enableRayLighting = m_hasSceneView && m_sceneRenderer->supports_inline_ray_tracing(),
             .enablePrimaryPicking = m_hasSceneView});
    };
    // 表示 Pass が未指定のときだけ Editor の ImGuiPass を注入する
    if (m_hasSceneView)
    {
        // Resize 後の新しい Graph の描画先を UI の論理 Texture へ接続する
        a_config.displayPassFactory = [this]()
        {
            const bool hasViews = m_sceneRenderer != nullptr;
            return std::make_unique<ImGuiPass>(std::make_unique<EditorImGuiRenderer>(m_imgui), hasViews,
                                               hasViews ? std::string_view(k_secondaryViewColor) : std::string_view{},
                                               hasViews ? std::string_view("EffectPreviewColor") : std::string_view{});
        };
    }
    return a_config;
}

/// @brief WindowsHost と GPU の借用を止めてから UI の所有先を破棄する
EditorHost::~EditorHost()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("CueEditorHost cleanup", *result.try_error(), LogLevel::Error);
    }
}

/// @brief Windows 実行基盤の一度だけの初期化と失敗回収を利用する
Result<void> EditorHost::initialize()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.initialize"});
    }
    if (m_hasInitializeAttempt || m_isClosed || m_isInitializing || m_isStepping)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.initialize"});
    }
    ScopedFlag initializing(m_isInitializing);
    m_hasInitializeAttempt = true;
    if (m_initialGameConfiguration && game_build_configuration_name(*m_initialGameConfiguration).empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.game_configuration"});
    }
    if (m_scene || m_project || m_enableProjectOpening)
    {
        m_editing = std::make_unique<EditingState>();
        // 未選択時は UI の状態だけを持ち、Document / Scene / Preview World を生成しない
        if (m_scene || m_project)
        {
            EditorApplicationConfig config;
            config.generateId = create_windows_uuid;
            if (m_project)
            {
                config.contentRoot = m_project->content_directory();
                if (const auto *file = m_project->startup_scene_file())
                {
                    config.sceneFile = *file;
                }
            }
            auto created = EditorApplication::create(std::move(m_scene), std::move(config));
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            m_editing->application = created.take_value();
        }
        auto ui = EditorUi::create();
        if (!ui.has_value())
        {
            return Result<void>::failure(*ui.try_error());
        }
        m_editing->ui = ui.take_value();
        // Native Target を初期選択にする。未対応環境を Windows として補完しない
        auto target = current_native_game_build_target();
        if (target.has_value())
        {
            m_editing->buildTarget = target.take_value();
        }
        else
        {
            m_editing->buildStatusText = target.try_error()->operation;
        }
        if (!m_gameBuildService)
        {
            m_editing->buildStatusText = m_gameBuildUnavailableReason;
        }
        m_scene.reset();
    }
    auto windows = m_windows.initialize();
    if (!windows.has_value() && m_editing)
    {
        auto stopped = m_editing->application ? m_editing->application->shutdown() : Result<void>::success();
        if (!stopped.has_value())
        {
            report_log_error("CueEditorHost scene cleanup", *stopped.try_error(), LogLevel::Error);
        }
        m_editing.reset();
    }
    if (windows.has_value() && m_editing)
    {
        if (m_initialGameConfiguration)
        {
            m_editing->gameConfiguration = *m_initialGameConfiguration;
        }
        else if (m_project)
        {
            auto saved = load_editor_game_configuration(*m_windows.file_system(), *m_project);
            if (saved.has_value())
            {
                m_editing->gameConfiguration = *saved.try_value();
            }
            else
            {
                m_editing->error = saved.try_error()->operation;
            }
        }
    }
    if (windows.has_value() && m_editing && m_project && m_gameBuildService && m_ideService)
    {
        auto controller = create_script_controller(*m_project);
        if (!controller.has_value())
        {
            return Result<void>::failure(*controller.try_error());
        }
        m_editing->scripts = controller.take_value();
    }
    if (windows.has_value() && m_project)
    {
        reload_game_app_settings();
        auto observed = observe_git_head();
        if (!observed.has_value())
        {
            m_editing->error = observed.try_error()->operation;
        }
        inspect_scene_recovery();
    }
    if (windows.has_value() && m_editing && !m_editing->scripts)
    {
        m_editing->scriptStatusText = m_ideUnavailableReason;
    }
    if (windows.has_value() && m_editing && has_play_configuration())
    {
        // 下位 Host の FileSystem が利用可能になってから検証する。未 Build でも Editor は継続する
        auto prepared = prepare_play();
        if (prepared.has_value())
        {
            prepared = m_editing->play->describe();
        }
        if (!prepared.has_value())
        {
            m_editing->error = prepared.try_error()->operation;
        }
    }
    if (windows.has_value() && m_editing)
    {
        auto workspace = prepare_script_workspace();
        if (!workspace.has_value())
        {
            m_editing->error = workspace.try_error()->operation;
        }
    }
    return windows;
}

const Project *EditorHost::project() const noexcept
{
    return std::this_thread::get_id() == m_ownerId ? m_project.get() : nullptr;
}

bool EditorHost::has_active_project_operations(bool a_allowWorkspaceConfigure) const noexcept
{
    if (m_gameBuildService)
    {
        const auto &status = m_gameBuildService->status();
        const bool isAllowedWorkspace = a_allowWorkspaceConfigure && status.purpose == GameBuildPurpose::IdeProject &&
                                        m_project && status.workspaceDirectory.utf8() == m_project->ide_workspace().utf8();
        if ((status.state == GameBuildState::Configuring && !isAllowedWorkspace) ||
            status.state == GameBuildState::Building || status.isApplicationRunning)
            return true;
    }
    if (m_ideService && m_ideService->status().state == IdeState::Running)
    {
        return true;
    }
    if (m_editing && m_editing->scripts && m_editing->scripts->status().isBusy)
    {
        return true;
    }
    if (m_editing && m_editing->play)
    {
        const auto state = m_editing->play->state();
        return state == PlayState::Describing || state == PlayState::Starting || state == PlayState::Running ||
               state == PlayState::Stopping || state == PlayState::WaitingForDebugger;
    }
    return false;
}

bool EditorHost::can_open_project() const noexcept
{
    return can_begin_project_operation(false);
}

bool EditorHost::can_begin_project_operation(bool a_allowWorkspaceConfigure) const noexcept
{
    return std::this_thread::get_id() == m_ownerId && !m_isClosed && !m_isInitializing && !m_isPreparingProject &&
           m_hasInitializeAttempt && m_editing && m_windows.file_system() && !m_pendingProject &&
           !m_editing->pendingChange && !m_editing->isGitReloadPending &&
           !has_active_project_operations(a_allowWorkspaceConfigure);
}

bool EditorHost::has_pending_project_confirmation() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->pendingChange &&
           m_editing->pendingChange->kind == DocumentChangeKind::OpenProject;
}

Result<void> EditorHost::request_open_project(const Path &a_projectFile)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.project.owner"});
    }
    if (!can_open_project())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.project.busy"});
    }
    return prepare_project_change(a_projectFile, false);
}

Result<void> EditorHost::prepare_project_change(const Path &a_projectFile, bool a_isGitReload)
{
    ScopedFlag preparing(m_isPreparingProject);
    try
    {
        auto &files = *m_windows.file_system();
        auto absolute = files.absolute_path(a_projectFile);
        if (!absolute.has_value())
        {
            return Result<void>::failure(*absolute.try_error());
        }
        auto gitHead = read_editor_git_head(files, absolute.try_value()->parent());
        if ((!gitHead.has_value() && gitHead.try_error()->operation == "EditorGit.index_locked") ||
            (a_isGitReload && (!gitHead.has_value() || *gitHead.try_value() != m_editing->gitHead)))
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorGit.checkout_in_progress"});
        // 候補の設定と Scene を検証する間は旧 Project / World / Undo を変更しない
        auto project = Project::load(files, *absolute.try_value());
        if (!project.has_value())
        {
            return Result<void>::failure(*project.try_error());
        }
        if (project.try_value()->descriptor().engineVersion &&
            *project.try_value()->descriptor().engineVersion != CUE_ENGINE_VERSION)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.project_engine_version"});
        std::optional<Scene> scene;
        EditorApplicationConfig config;
        config.generateId = create_windows_uuid;
        config.contentRoot = project.try_value()->content_directory();
        if (const auto *file = project.try_value()->startup_scene_file())
        {
            auto loaded = Scene::load(files, *file);
            if (!loaded.has_value())
            {
                return Result<void>::failure(*loaded.try_error());
            }
            scene = loaded.take_value();
            config.sceneFile = *file;
        }
        auto application = EditorApplication::create(std::move(scene), std::move(config));
        if (!application.has_value())
        {
            return Result<void>::failure(*application.try_error());
        }
        if (a_isGitReload && m_editing->sceneBeforeCheckout)
        {
            // Scene の削除や Content Root 変更では、先に検証した起動 Scene を使う
            auto opened = (*application.try_value())->open_scene(files, *m_editing->sceneBeforeCheckout);
            if (!opened.has_value() && opened.try_error()->operation != "Editor.scene_file.missing" &&
                opened.try_error()->operation != "Editor.scene_file.outside_content")
            {
                return opened;
            }
        }
        auto prepared = std::make_unique<PreparedProject>();
        if (m_sceneRenderer)
        {
            auto catalog = AssetCatalog::load(files, project.try_value()->content_directory());
            if (!catalog.has_value())
            {
                return Result<void>::failure(*catalog.try_error());
            }
            auto snapshot = (*application.try_value())->preview_snapshot(false, EditorPreviewCamera::FirstActive,
                [&](std::string_view a_id) { return resolve_effect_emitters(*catalog.try_value(), a_id); });
            if (!snapshot.has_value())
            {
                return Result<void>::failure(*snapshot.try_error());
            }
            const std::span<const RenderObjectData> objects = snapshot.try_value()->objects;
            const auto references = scene_effect_references(snapshot.try_value()->effectEmitters, {},
                                                             snapshot.try_value()->gameUi);
            auto assets = load_project_assets(files, *catalog.try_value(), &prepared->textureCache, {}, objects,
                                              references, snapshot.try_value()->decals);
            if (!assets.has_value())
            {
                return Result<void>::failure(*assets.try_error());
            }
            prepared->renderAssets = assets.take_value();
            prepared->registeredRenderAssets = render_asset_ids(prepared->renderAssets);
            prepared->requestedRenderAssets = requested_asset_ids(objects, snapshot.try_value()->decals, references);
            prepared->meshBounds = collect_scene_view_bounds(prepared->renderAssets.meshes);
        }
        prepared->isGitReload = a_isGitReload;
        if (gitHead.has_value())
        {
            prepared->gitHead = gitHead.take_value();
        }
        prepared->project = std::make_unique<Project>(project.take_value());
        prepared->application = application.take_value();
        auto savedConfiguration = load_editor_game_configuration(files, *prepared->project);
        if (savedConfiguration.has_value())
        {
            prepared->gameConfiguration = *savedConfiguration.try_value();
        }
        else
        {
            prepared->settingsError = savedConfiguration.try_error()->operation;
        }
        auto controller = create_script_controller(*prepared->project, false);
        if (!controller.has_value())
        {
            return Result<void>::failure(*controller.try_error());
        }
        prepared->scripts = controller.take_value();
        if (prepared->gitHead)
        {
            auto latest = read_editor_git_head(files, prepared->project->root());
            if (!latest.has_value() || *latest.try_value() != prepared->gitHead)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "EditorGit.checkout_in_progress"});
            }
        }
        if (a_isGitReload)
        {
            m_pendingProject = std::move(prepared);
            m_isProjectChangeConfirmed = true;
            return Result<void>::success();
        }
        // 未保存確認は既存の ImGui Modal を使い、応答まで候補を所有する
        m_pendingProject = std::move(prepared);
        auto confirmed = begin_document_change(DocumentChangeKind::OpenProject);
        if (!confirmed.has_value())
        {
            m_pendingProject.reset();
            return Result<void>::failure(*confirmed.try_error());
        }
        m_isProjectChangeConfirmed = *confirmed.try_value();
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        m_pendingProject.reset();
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorHost.project.allocation"});
    }
}

Result<void> EditorHost::confirm_open_project(ProjectOpenSaveChoice a_choice)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.project.owner"});
    }
    if (!has_pending_project_confirmation() || !m_pendingProject || m_isClosed || m_isPreparingProject)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.project.confirmation"});
    }
    const bool includeProject = m_editing->pendingChange->shouldSaveProjectEdits;
    m_editing->pendingChange.reset();
    m_editing->ui->reset();
    if (a_choice == ProjectOpenSaveChoice::Cancel)
    {
        m_pendingProject.reset();
        return Result<void>::success();
    }
    if (a_choice == ProjectOpenSaveChoice::Save)
    {
        // 同じ Project / Scene の再選択でも、保存前に準備した候補へ巻き戻さない
        // 保存 Dialog の再入を拒否し、成功後に保存済み File から候補を作り直す
        auto previousCandidate = std::move(m_pendingProject);
        {
            ScopedFlag confirming(m_isPreparingProject);
            auto saved = save_document_changes(includeProject);
            if (!saved.has_value() || !*saved.try_value())
            {
                return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
            }
        }
        return request_open_project(previousCandidate->project->file());
    }
    m_isProjectChangeConfirmed = true;
    return Result<void>::success();
}

Result<std::unique_ptr<EditorScriptController>> EditorHost::create_script_controller(const Project &a_project,
                                                                                     bool a_useOverrides)
{
    using controllerResult = Result<std::unique_ptr<EditorScriptController>>;
    if (!m_gameBuildService || !m_ideService)
    {
        return controllerResult::success(nullptr);
    }
    try
    {
        EditorScriptCallbacks callbacks;
        callbacks.configuration = [this]() { return game_configuration(); };
        callbacks.play = [this]() { return m_editing ? m_editing->play.get() : nullptr; };
        callbacks.reload = [this]() -> Result<void>
        {
            record_git_script_build();
            auto prepared = prepare_play();
            return prepared.has_value() ? m_editing->play->describe() : std::move(prepared);
        };
        callbacks.startDebug = [this](const Scene &a_scene) -> Result<void>
        {
            record_git_script_build();
            auto prepared = prepare_play();
            if (!prepared.has_value())
            {
                return prepared;
            }
            auto candidate = a_scene.descriptor();
            const auto parents = a_scene.parents();
            std::vector<std::optional<std::size_t>> playParents(parents.begin(), parents.end());
            m_editing->gameDisplay.scriptRevision = 0;
            m_editing->lastPlayDisplay = m_editing->displayBeforePlay = m_editing->gameDisplay.active;
            auto started = m_editing->play->start_debug(a_scene, m_editing->gameDisplay.active, hardware_status());
            if (started.has_value())
            {
                m_editing->playScene = std::move(candidate);
                m_editing->playParents = std::move(playParents);
            }
            return started;
        };
        auto directory = m_windows.file_system()->executable_directory();
        if (directory.has_value())
        {
            auto executable = directory.try_value()->join("CuePlayHost.exe");
            if (executable.has_value())
            {
                callbacks.playExecutable = executable.take_value();
            }
        }
        if (a_useOverrides && m_playExecutable)
        {
            callbacks.playExecutable = *m_playExecutable;
        }
        return controllerResult::success(std::make_unique<EditorScriptController>(
            a_project, *m_windows.file_system(), *m_gameBuildService, *m_ideService, std::move(callbacks)));
    }
    catch (const std::bad_alloc &)
    {
        return controllerResult::failure({ErrorCategory::PlatformFailure, "EditorHost.project.controller_allocation"});
    }
}

Result<void> EditorHost::apply_project_change()
{
    m_isProjectChangeConfirmed = false;
    // 操作待ちの間に外部の要求が開始した場合も、旧 Project を保全して切替を中止する
    if (!m_pendingProject || has_active_project_operations())
    {
        m_pendingProject.reset();
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.project.busy"});
    }
    if (m_pendingProject->gitHead)
    {
        // 確認待ち中に別ブランチへ移った候補を公開しない
        auto head = read_editor_git_head(*m_windows.file_system(), m_pendingProject->project->root());
        if (!head.has_value() || *head.try_value() != m_pendingProject->gitHead)
        {
            if (m_pendingProject->isGitReload)
            {
                m_editing->isGitReloadPending = true;
            }
            m_pendingProject.reset();
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorGit.checkout_in_progress"});
        }
    }
    if (m_gameBuildService)
    {
        auto reset = m_gameBuildService->reset_project();
        if (!reset.has_value())
        {
            m_pendingProject.reset();
            return reset;
        }
    }
    if (m_sceneRenderer)
    {
        const auto &assets = m_pendingProject->renderAssets;
        auto applied = m_sceneRenderer->set_assets(assets.meshes, assets.materials);
        if (!applied.has_value())
        {
            m_pendingProject.reset();
            return applied;
        }
    }
    // GPU は独立 Snapshot を使用する。Project / World を参照する Controller だけを先に回収する
    auto &editing = *m_editing;
    editing.scripts.reset();
    editing.play.reset();
    editing.playScene.reset();
    editing.playObjectIndices.clear();
    editing.appliedViewTick.reset();
    editing.sceneViewCamera.reset();
    editing.lastSurface.reset();
    m_playExecutable.reset();
    m_scriptModule.reset();
    const bool isGitReload = m_pendingProject->isGitReload;
    clear_owned_scene_recovery();
    editing.gitHead = std::move(m_pendingProject->gitHead);
    editing.sceneBeforeCheckout.reset();
    editing.inputSettings = {};
    m_project = std::move(m_pendingProject->project);
    editing.application = std::move(m_pendingProject->application);
    editing.scripts = std::move(m_pendingProject->scripts);
    editing.gameConfiguration = m_pendingProject->gameConfiguration;
    editing.isGameBuildRequired = true;
    editing.scriptRemoval.reset();
    editing.assetFolders.clear();
    editing.assetTrash.clear();
    editing.materials.clear();
    editing.scriptReferences.clear();
    editing.dataTables.clear();
    editing.audioClips.clear();
    editing.textures.clear();
    editing.materialAssets.clear();
    editing.models.clear();
    editing.meshBounds = std::move(m_pendingProject->meshBounds);
    editing.previewAudio.reset();
    editing.assetCatalog.reset();
    editing.retarget.reset();
    editing.registeredRenderAssets = std::move(m_pendingProject->registeredRenderAssets);
    editing.requestedRenderAssets = std::move(m_pendingProject->requestedRenderAssets);
    editing.textureCache = std::move(m_pendingProject->textureCache);
    editing.needsAssetRefresh = true;
    auto settingsError = std::move(m_pendingProject->settingsError);
    m_pendingProject.reset();
    editing.ui->reset_project();
    editing.actions.clear();
    editing.error = std::move(settingsError);
    reload_game_app_settings();
    editing.notice.clear();
    inspect_scene_recovery();
    if (isGitReload)
        editing.notice =
            editor_text(editing.language, "Project reloaded after Git checkout. Unsaved edits were discarded.",
                        "Git の切り替え後にプロジェクトを再読み込みしました。未保存の編集は破棄されました。");
    editing.buildStatusText.clear();
    editing.scriptStatusText.clear();
    auto target = current_native_game_build_target();
    if (target.has_value())
    {
        editing.buildTarget = target.take_value();
    }
    if (!m_gameBuildService)
    {
        editing.buildStatusText = m_gameBuildUnavailableReason;
    }
    if (!editing.scripts)
    {
        editing.scriptStatusText = m_ideUnavailableReason;
    }
    auto title = set_editor_project_title(*editing.window, m_project->descriptor().name);
    if (!title.has_value())
    {
        editing.error = title.try_error()->operation;
    }
    // 起動時と同じ検証経路で新 Project の型情報を取得する。未 Build でも編集は継続する
    if (has_play_configuration() && !needs_git_script_build())
    {
        auto prepared = prepare_play();
        if (prepared.has_value())
        {
            prepared = editing.play->describe();
        }
        if (!prepared.has_value())
        {
            editing.error = prepared.try_error()->operation;
        }
    }
    // 切替先が公開され、旧 Project の Process と排他が回収された後でだけ開始する
    auto workspace = prepare_script_workspace();
    if (!workspace.has_value())
    {
        editing.error = workspace.try_error()->operation;
    }
    return Result<void>::success();
}

Result<void> EditorHost::observe_git_head()
{
    if (!m_project || !m_editing || !m_windows.file_system())
    {
        return Result<void>::success();
    }
    auto head = read_editor_git_head(*m_windows.file_system(), m_project->root());
    if (!head.has_value())
    {
        return Result<void>::failure(*head.try_error());
    }
    auto &editing = *m_editing;
    if (*head.try_value() && editing.gitHead && *head.try_value() != editing.gitHead)
    {
        editing.isGitReloadPending = true;
        editing.staleBranchBuilds[m_project->file().utf8()].fill(true);
    }
    // Git 管理の開始時は現在のブランチを初回の比較基準にする
    if (*head.try_value())
    {
        editing.gitHead = head.take_value();
    }
    return Result<void>::success();
}

void EditorHost::poll_git_reload()
{
    if (!m_editing || !m_project || m_isClosed)
    {
        return;
    }
    auto &editing = *m_editing;
    const auto now = std::chrono::steady_clock::now();
    if (now < editing.nextGitCheck)
    {
        return;
    }
    editing.nextGitCheck = now + std::chrono::milliseconds(250);
    auto observed = observe_git_head();
    if (!observed.has_value() || !editing.isGitReloadPending)
    {
        return;
    }
    // 切替先の読込に失敗しても、切替元の編集を保存可能な状態へ戻さない
    if (editing.application)
    {
        if (const auto *file = editing.application->document().file())
        {
            editing.sceneBeforeCheckout = *file;
        }
        editing.application.reset();
        editing.pendingChange.reset();
        m_pendingProject.reset();
        m_isProjectChangeConfirmed = false;
        editing.actions.clear();
        editing.ui->reset_project();
        editing.error.clear();
        editing.notice = editor_text(editing.language, "Git checkout detected. Reloading project...",
                                     "Git の切り替えを検出しました。プロジェクトを再読み込み中...");
        auto title = set_editor_project_title(*editing.window, {});
        if (!title.has_value())
        {
            editing.error = title.try_error()->operation;
        }
        if (editing.scripts && editing.scripts->status().isBusy)
        {
            auto cancelled = editing.scripts->cancel();
            if (!cancelled.has_value())
            {
                editing.error = cancelled.try_error()->operation;
            }
        }
        auto stopped = stop_play();
        if (!stopped.has_value())
        {
            editing.error = stopped.try_error()->operation;
        }
        if (m_gameBuildService &&
            (m_gameBuildService->status().state == GameBuildState::Configuring ||
             m_gameBuildService->status().state == GameBuildState::Building))
        {
            auto cancelled = m_gameBuildService->cancel();
            if (!cancelled.has_value())
            {
                editing.error = cancelled.try_error()->operation;
            }
        }
    }
    if (has_active_project_operations())
    {
        if (m_gameBuildService && m_gameBuildService->status().isApplicationRunning)
            editing.notice = editor_text(editing.language, "Close the running game to finish reloading the project.",
                                         "実行中のゲームを閉じると、プロジェクトの再読み込みを再開します。");
        return;
    }
    auto prepared = prepare_project_change(m_project->file(), true);
    if (!prepared.has_value() && prepared.try_error()->operation == "EditorGit.checkout_in_progress")
    {
        return;
    }
    editing.isGitReloadPending = false;
    if (!prepared.has_value())
    {
        editing.notice.clear();
        const auto &operation = prepared.try_error()->operation;
        if (operation == "EditorHost.project_engine_version")
        {
            editing.error = "Engine version changed. Open this project from CueHub.";
        }
        else
        {
            editing.error = "Could not reload project after Git checkout. " + operation;
        }
    }
}

const Scene *EditorHost::scene() const noexcept
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return nullptr;
    }
    if ((m_enableProjectOpening && !m_project) || (m_editing && !m_editing->application))
    {
        return nullptr;
    }
    return m_editing && m_editing->application ? &m_editing->application->document().scene()
                                               : (m_scene ? &*m_scene : nullptr);
}

bool EditorHost::has_preview() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->application &&
           m_editing->application->has_preview();
}
Result<SceneRenderSnapshot> EditorHost::preview_snapshot()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<SceneRenderSnapshot>::failure({ErrorCategory::WrongThread, "EditorHost.preview.owner"});
    }
    if (!m_editing || !m_editing->application)
    {
        return Result<SceneRenderSnapshot>::failure({ErrorCategory::InvalidState, "EditorHost.preview.missing"});
    }
    if (const auto *catalog = m_editing->assetCatalog.get())
    {
        return m_editing->application->preview_snapshot(false, EditorPreviewCamera::FirstActive,
            [&](std::string_view a_id) { return resolve_effect_emitters(*catalog, a_id); });
    }
    return m_editing->application->preview_snapshot();
}
Result<math::floatTransform> EditorHost::read_preview_transform(std::string_view a_objectId) const
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<math::floatTransform>::failure({ErrorCategory::WrongThread, "EditorHost.preview.owner"});
    }
    if (!m_editing || !m_editing->application)
    {
        return Result<math::floatTransform>::failure({ErrorCategory::InvalidState, "EditorHost.preview.missing"});
    }
    return m_editing->application->read_preview_transform(a_objectId);
}

std::optional<SceneInstanceHandle> EditorHost::preview_instance() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->application
               ? m_editing->application->preview_instance()
               : std::optional<SceneInstanceHandle>{};
}

/// @brief 構築 Thread 上で Message と Frame の進行を委譲する
Result<bool> EditorHost::step()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<bool>::failure({ErrorCategory::WrongThread, "EditorHost.step"});
    }
    if (m_isStepping || m_isInitializing)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "EditorHost.step"});
    }
    ScopedFlag stepping(m_isStepping);
    poll_git_reload();
    // Render が止まる最小化中も Pipe を排出し、外部 Build を描画 Frame に依存させない
    poll_game_build();
    poll_play();
    poll_script_operations();
    // 前 Frame の UI / Action 参照が失効した後で新しい編集正本を公開する
    // Render は所有 Snapshot だけを使うため、Window / Renderer / Frame ID を再生成しない
    if (m_isProjectChangeConfirmed)
    {
        auto changed = apply_project_change();
        if (!changed.has_value())
        {
            if (changed.try_error()->category == ErrorCategory::Fatal)
            {
                return Result<bool>::failure(*changed.try_error());
            }
            m_editing->error = changed.try_error()->operation;
        }
    }
    if (m_editing && m_project && !m_editing->isGitReloadPending)
    {
        // IDE などから戻った時だけ外部編集を取り込む。通常 Frame では FileSystem を走査しない
        auto &editing = *m_editing;
        const bool isForeground = editing.window && is_editor_window_foreground(*editing.window);
        editing.needsAssetRefresh |= isForeground && !editing.wasEditorForeground;
        editing.wasEditorForeground = isForeground;
        if (editing.needsAssetRefresh && !editing.scriptRemoval)
        {
            auto refreshed = refresh_editor_assets();
            if (!refreshed.has_value())
            {
                editing.error = refreshed.try_error()->operation;
            }
        }
    }
    poll_scene_recovery();
    auto stepped = m_windows.step();
    if (m_imgui)
    {
        auto *play = m_editing ? m_editing->play.get() : nullptr;
        const bool isRunning = stepped.has_value() && *stepped.try_value() && play &&
                               play->state() == PlayState::Running;
        if (!isRunning)
        {
            m_imgui->set_game_input_captured(false);
        }
        // 最小化などで UI を描かなかった Frame でも、Win32 の Focus 喪失を子に転送する
        auto input = m_imgui->take_game_input();
        if (isRunning)
        {
            // Native の Client 座標を Editor 全体の領域から送らず、Game View の画像領域で求めた値を使う
            const auto pointer = input.isCaptured && m_editing->ui ? m_editing->ui->game_view_pointer() : std::nullopt;
            input.hasPointer = pointer.has_value();
            input.pointerX = pointer ? pointer->x : 0.0f;
            input.pointerY = pointer ? pointer->y : 0.0f;
            const auto press = pointer && input.hasPointerPress
                                   ? m_editing->ui->game_view_pointer_press({input.pointerPressX, input.pointerPressY})
                                   : std::nullopt;
            input.hasPointerPress = press.has_value();
            input.pointerPressX = press ? press->x : 0.0f;
            input.pointerPressY = press ? press->y : 0.0f;
            // プレビューの変更時だけ子プロセスへ送る。ビルド設定には書き戻さない
            const auto &preview = m_editing->gameDisplay.active;
            if (m_editing->lastPlayDisplay != preview)
            {
                auto sent = play->submit_display(preview);
                if (sent.has_value())
                {
                    m_editing->lastPlayDisplay = preview;
                }
                else
                {
                    m_editing->error = sent.try_error()->operation;
                }
            }
            // 前回から変化したときだけ、子側の次の Update に状態を引き渡す
            auto sentHardware = play->submit_hardware(hardware_status());
            if (const auto *error = sentHardware.try_error())
            {
                m_editing->error = error->operation;
            }
            auto queued = play->submit_input(input);
            if (!queued.has_value())
            {
                m_editing->error = queued.try_error()->operation;
            }
        }
    }
    return stepped;
}

/// @brief UI の Context を公開せず、描画 Data と Capture の概要を返す
Result<ImGuiFrameInfo> EditorHost::ui_frame_info() const
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<ImGuiFrameInfo>::failure({ErrorCategory::WrongThread, "EditorHost.ui_frame_info"});
    }
    return m_imgui ? m_imgui->frame_info()
                   : Result<ImGuiFrameInfo>::failure({ErrorCategory::InvalidState, "EditorHost.ui_frame_info"});
}

/// @brief Windows 実行基盤が持つ CPU Frame の Snapshot を返す
Result<FrameProgress> EditorHost::frame_progress() const
{
    return m_windows.frame_progress();
}

/// @brief 下位 Runtime が保持する同期済み CPU 集計を取得する
Result<FrameTimingInfo> EditorHost::frame_timing_info() const
{
    return m_windows.frame_timing_info();
}

/// @brief Editor の所有 Context 内で集計した CPU 時間を公開する
Result<ImGuiTimingInfo> EditorHost::ui_timing_info() const
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<ImGuiTimingInfo>::failure({ErrorCategory::WrongThread, "EditorHost.ui_timing_info"});
    }
    return m_imgui ? m_imgui->timing_info()
                   : Result<ImGuiTimingInfo>::failure({ErrorCategory::InvalidState, "EditorHost.ui_timing_info"});
}

/// @brief UI Callback 中に Render の Graph Lock を待たず、直前の Main Snapshot を複製する
Result<MainFrameGraphPerformance> EditorHost::graph_performance() const
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<MainFrameGraphPerformance>::failure({ErrorCategory::WrongThread, "EditorHost.graph_performance"});
    }
    auto running = m_windows.frame_progress();
    if (!running.has_value())
    {
        return Result<MainFrameGraphPerformance>::failure(*running.try_error());
    }
    try
    {
        return Result<MainFrameGraphPerformance>::success(m_graphPerformance);
    }
    catch (const std::bad_alloc &)
    {
        return Result<MainFrameGraphPerformance>::failure(
            {ErrorCategory::PlatformFailure, "EditorHost.graph_performance.allocation"});
    }
}

/// @brief Owner Thread から転送枠の滞留と回収数を確認する
Result<ImGuiTransferInfo> EditorHost::ui_transfer_info() const
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<ImGuiTransferInfo>::failure({ErrorCategory::WrongThread, "EditorHost.ui_transfer_info"});
    }
    return m_imgui ? m_imgui->transfer_info()
                   : Result<ImGuiTransferInfo>::failure({ErrorCategory::InvalidState, "EditorHost.ui_transfer_info"});
}

/// @brief 所有する Windows 実行基盤の停止と GPU 完了待ちを委譲する
Result<void> EditorHost::shutdown()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.shutdown"});
    }
    if (m_isStepping || m_isInitializing)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.shutdown"});
    }
    m_isClosed = true;
    m_pendingProject.reset();
    m_isProjectChangeConfirmed = false;
    if (m_editing && m_editing->scripts)
    {
        auto cancelled = m_editing->scripts->cancel();
        if (!cancelled.has_value())
        {
            report_log_error("Editor script cleanup", *cancelled.try_error(), LogLevel::Error);
        }
    }
    auto ide = m_ideService ? m_ideService->shutdown() : Result<void>::success();
    // Build の子孫だけを停止する。独立起動した製品は継続し、監視 Handle を解放する
    auto build = m_gameBuildService ? m_gameBuildService->shutdown() : Result<void>::success();
    if (m_editing)
    {
        m_editing->previewAudio.reset();
    }
    auto windows = m_windows.shutdown();
    if (!windows.has_value())
    {
        return windows;
    }
    // Worker と Pass が停止した後で、Main 所有の Preview World を回収する
    if (m_editing)
    {
        auto stopped = m_editing->application ? m_editing->application->shutdown() : Result<void>::success();
        m_editing.reset();
        return !stopped.has_value() ? std::move(stopped) : !build.has_value() ? std::move(build) : std::move(ide);
    }
    return !build.has_value() ? std::move(build) : std::move(ide);
}

/// @brief 下位 Host が追跡した入力到達と UI Frame の対応を所有値で返す
Result<InputLatencyInfo> EditorHost::input_latency_info() const
{
    return m_windows.input_latency_info();
}

/// @brief Window の生成 Thread に UI の Owner を固定する
Result<void> EditorHost::initialize_ui(Window &a_window)
{
    // 下位 Host が所有する FileSystem と保存 Root を借用する
    auto *files = m_windows.file_system();
    const auto *paths = m_windows.storage_paths();
    if (!files || !paths)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.file_system"});
    }
    // 起動時に新規 Scene と保存先だけを受け取った場合も、初回保存前の外部変更を検出する
    if (m_editing && m_editing->application)
    {
        auto &app = *m_editing->application;
        if (app.document().file() && app.document().saved_text().empty())
        {
            auto captured = app.capture_initial_scene_file(*files);
            if (!captured.has_value())
            {
                return captured;
            }
        }
    }
    m_imguiConfig.fileSystem = files;
    m_imguiConfig.clock = m_windows.clock();
    // ImGui の相対設定 Path を Host の保存先へ解決する
    if (!m_imguiConfig.settingsFile.empty())
    {
        auto path = paths->dataRoot.join(m_imguiConfig.settingsFile);
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        m_imguiConfig.settingsFile = path.try_value()->utf8();
    }
    // 共通の時計と Profiler を使って ImGui の所有者を作る
    auto result = ImGuiManager::create(a_window, std::move(m_imguiConfig), m_windows.profiler());
    if (!result.has_value())
    {
        return Result<void>::failure(*result.try_error());
    }
    m_imgui = result.take_value();
    if (m_editing)
    {
        m_editing->window = &a_window;
        // Project を開く前から、前回の Editor 言語で表示する
        auto language = load_editor_language(*files, paths->dataRoot);
        if (language.has_value())
        {
            m_editing->language = language.take_value();
        }
        else
        {
            m_editing->error = language.try_error()->operation;
        }
    }
    return Result<void>::success();
}

/// @brief Message Pump 後に採用された Frame だけ UI を構築して CPU 描画 Data を確定する
Result<void> EditorHost::build_ui(std::uint64_t a_frame, std::stop_token a_stopToken)
{
    TimingTraceScope traceScope("Editor.Build");
    if (a_stopToken.stop_requested())
    {
        return Result<void>::success();
    }
    // Render は Graph Lock から ImGui Context を借りるため、逆順で同時に保持しない
    // 計測 Snapshot を UI 開始前に取得し、Callback 内では所有値だけを表示する
    TimingTraceScope traceStatistics("Editor.Statistics");
    // Lock 取得順を変えず、UI に必要な統計を先に複写する
    auto graphPerformance = m_windows.graph_performance();
    auto frameTiming = m_windows.frame_timing_info();
    auto uiTiming = m_imgui->timing_info();
    auto inputLatency = m_windows.input_latency_info();
    if (!inputLatency.has_value())
    {
        return Result<void>::failure(*inputLatency.try_error());
    }
    m_inputLatency = inputLatency.take_value();
    if (!graphPerformance.has_value() || !frameTiming.has_value() || !uiTiming.has_value())
    {
        return Result<void>::failure(!graphPerformance.has_value() ? *graphPerformance.try_error()
                                     : !frameTiming.has_value()    ? *frameTiming.try_error()
                                                                   : *uiTiming.try_error());
    }
    m_graphPerformance = graphPerformance.take_value();
    m_frameTiming = frameTiming.take_value();
    m_uiTiming = uiTiming.take_value();
    traceStatistics.finish();
    // 開発時の監視は秒単位とし、差し替えは手動再読み込みと同じ Render のフレーム境界で行う
    if (m_editing && m_shaderReload &&
        m_shaderReload->state.load(std::memory_order_acquire) == ShaderReload::State::Idle &&
        std::chrono::steady_clock::now() >= m_shaderReload->nextCheck)
    {
        m_shaderReload->nextCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        if (m_shaderReload->resources->pipelines.shader_sources_changed())
        {
            m_shaderReload->state.store(ShaderReload::State::Requested, std::memory_order_release);
        }
    }
    if (m_editing && m_shaderReload &&
        m_shaderReload->state.load(std::memory_order_acquire) == ShaderReload::State::Completed)
    {
        const auto &result = *m_shaderReload->result;
        if (const auto *count = result.try_value())
        {
            m_editing->notice = std::string(editor_text(m_editing->language, "Shaders reloaded. PSOs ",
                                                        "シェーダー再読込完了。PSO 数 ")) + std::to_string(*count);
        }
        else
        {
            m_editing->notice.clear();
            m_editing->error = result.try_error()->operation;
        }
        m_shaderReload->result.reset();
        m_shaderReload->state.store(ShaderReload::State::Idle, std::memory_order_release);
    }
    EditorViewVisibility viewVisibility;
    math::floatTransform sceneCameraPose{{0, 0, 3}};
    std::optional<EditorSceneViewCamera> sceneViewCamera;
    const auto viewSize = m_editing && m_editing->window ? m_editing->window->client_size() : WindowSize{1280, 720};
    const float viewAspect = static_cast<float>((std::max)(viewSize.width, 1u)) /
                             static_cast<float>((std::max)(viewSize.height, 1u));
    // 子 Process の失敗は編集用 World に伝播させず、ImGui の Lock 外で回収する
    auto built = m_imgui->build_frame(
        [this, &viewVisibility, &sceneCameraPose, &sceneViewCamera, viewAspect]() -> Result<void>
        {
            // Host 独自の UI も Modal 中に変更を要求しないよう無効化する
            ImGui::BeginDisabled(m_editing && m_editing->pendingChange.has_value());
            auto result = m_buildUi();
            ImGui::EndDisabled();
            if (!result.has_value() || !m_editing)
            {
                return result;
            }
            // UI は不変 Document を借り、操作要求だけを所有値として返す
            const auto display = ImGui::GetIO().DisplaySize;
            EditorUiContext context;
            context.language = m_editing->language;
            context.gameDisplay = &m_editing->gameDisplay;
            if (m_project && m_windows.file_system())
            {
                auto &library = m_editing->effectLibrary;
                context.effectLibrary = &library;
                library.save = [this](std::string_view a_name, std::span<const EffectModule> a_modules)
                {
                    auto path = module_path(m_project->content_directory(), a_name);
                    if (!path.has_value())
                    {
                        return Result<void>::failure(*path.try_error());
                    }
                    auto &files = *m_windows.file_system();
                    auto created = files.create_directories(path.try_value()->parent());
                    if (!created.has_value())
                    {
                        return created;
                    }
                    auto saved = save_effect_module_library(files, *path.try_value(), a_modules);
                    m_editing->needsAssetRefresh |= saved.has_value();
                    return saved;
                };
                library.load = [this](std::string_view a_name)
                {
                    using ModuleResult = Result<std::vector<EffectModule>>;
                    auto path = module_path(m_project->content_directory(), a_name);
                    if (!path.has_value())
                    {
                        return ModuleResult::failure(*path.try_error());
                    }
                    auto bytes = m_windows.file_system()->read_all(*path.try_value(), k_maxEffectAssetBytes);
                    if (!bytes.has_value())
                    {
                        return ModuleResult::failure(*bytes.try_error());
                    }
                    const auto &data = *bytes.try_value();
                    std::string_view text(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size());
                    constexpr std::string_view header = "cuefxmodule=1";
                    if (!text.starts_with(header) || text.size() == header.size() ||
                        (text[header.size()] != '\r' && text[header.size()] != '\n'))
                    {
                        return ModuleResult::failure({ErrorCategory::InvalidArgument, "EffectModule.version"});
                    }
                    text.remove_prefix(header.size());
                    while (!text.empty() && (text.front() == '\n' || text.front() == '\r'))
                    {
                        text.remove_prefix(1);
                    }
                    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                    {
                        text.remove_suffix(1);
                    }
                    return parse_effect_modules(text);
                };
            }
            context.drawGraphicsPreferences = [this] { return build_graphics_preferences_ui(); };
            context.drawInputPreferences = [this]
            {
                auto *files = m_windows.file_system();
                if (!m_project || !files)
                {
                    ImGui::TextUnformatted(editor_text(m_editing->language, "Open a project to edit input settings.",
                                                       "入力設定を編集するプロジェクトを開いてください。"));
                    return;
                }
                m_editing->inputSettings.draw(*files, *m_project, m_editing->language,
                                              can_begin_project_operation(true));
            };
            context.sceneTextureId = k_sceneViewTextureId;
            context.hasSceneGBuffer = (m_editing->previewAppRendering ? m_editing->appSettings.lightingMode
                                                                    : m_editing->lightingMode) == SceneLightingMode::Deferred;
            context.usesSceneMeshShader = hardware_status().status(HardwareFeature::MeshShader).isEnabled;
            context.gameTextureId = m_hasSceneView && m_sceneRenderer ? k_gameViewTextureId : 0;
            context.effectTextureId = m_hasSceneView && m_sceneRenderer ? k_effectViewTextureId : 0;
            context.effectTextureAspectRatio = viewAspect;
            context.displayWidth = display.x;
            context.displayHeight = display.y;
            context.errorText = m_editing->error;
            context.noticeText = m_editing->notice;
            if (!m_editing->canSaveAppSettings && context.errorText.empty())
            {
                context.errorText = editor_text(
                    m_editing->language, "App settings changed or could not be read. Reopen the project before saving.",
                    "アプリ設定が変更されたか読めません。上書きを中止しました。プロジェクトを開き直してください。");
            }
            context.isSceneViewEnabled = m_hasSceneView;
            context.isProjectOpen = m_editing->application && (!m_enableProjectOpening || m_project);
            context.canOpenProject = can_open_project();
            context.hasAssetBrowser = m_project && context.isProjectOpen;
            context.canManageAssets = context.hasAssetBrowser && context.canOpenProject;
            context.projectFile = m_project ? std::string_view(m_project->file().utf8()) : std::string_view{};
            context.assetFolders = m_editing->assetFolders;
            if (m_project)
            {
                context.assetContentRoot = m_project->content_directory();
                context.assetTrash = m_editing->assetTrash;
            }
            context.scriptReferences = m_editing->scriptReferences;
            context.dataTables = m_editing->dataTables;
            context.audioClips = m_editing->audioClips;
            context.textures = m_editing->textures;
            context.materialAssets = m_editing->materialAssets;
            if (m_editing->assetCatalog)
            {
                context.effects = m_editing->assetCatalog->effects();
            }
            context.materials = m_editing->materials;
            context.models = m_editing->models;
            context.retarget = m_editing->retarget;
            if (m_editing->application)
            {
                const auto &document = m_editing->application->document();
                const auto &objects = document.scene().descriptor().objects;
                const auto selected =
                    std::ranges::find(objects, document.selected_object_id(), &SceneObjectDescriptor::objectId);
                if (selected != objects.end() && selected->mesh)
                {
                    const auto model = std::ranges::find(m_editing->meshBounds, selected->mesh->assetId,
                                                         &SceneViewMeshBounds::assetId);
                    if (model != m_editing->meshBounds.end() && model->mesh && model->mesh->skin())
                    {
                        context.selectedModelClips = model->mesh->skin()->clips;
                        context.selectedModelJoints = model->mesh->skin()->joints;
                    }
                }
            }
            const auto *removal = m_editing->scriptRemoval ? &*m_editing->scriptRemoval : nullptr;
            EditorScriptRemovalView removalView;
            if (removal)
            {
                removalView = {removal->name, removal->files, removal->uses, removal->requiresSceneSave,
                               !m_editing->isScriptUsagePreview};
                context.scriptRemoval = &removalView;
            }
            context.isSceneViewEnabled = context.isSceneViewEnabled && context.isProjectOpen;
            context.isUnsavedConfirmationRequested = m_editing->pendingChange.has_value();
            context.sceneRecoveries = m_editing->sceneRecoveries;
            context.hasUnsavedSceneChanges = m_editing->application && m_editing->application->document().is_dirty();
            if (m_editing->pendingChange && m_editing->pendingChange->shouldSaveProjectEdits)
            {
                context.hasUnsavedInputChanges = m_editing->inputSettings.is_dirty();
                context.hasUnsavedEffectChanges = m_editing->ui->has_unsaved_effect();
            }
            context.isBuildConfirmationRequested = has_pending_game_build_confirmation();
            context.script.statusText = m_editing->scriptStatusText;
            if (!m_editing->scripts && context.script.statusText.empty())
            {
                context.script.statusText = context.text("IDE service is not configured", "IDE 連携は設定されていません");
            }
            context.script.configuration = m_editing->gameConfiguration;
            context.script.canSelectConfiguration = can_select_game_configuration();
            context.script.canCreate = can_edit_script_sources();
            context.script.isBuildRequired = has_play_configuration() && m_editing->isGameBuildRequired;
            context.build.platforms = supported_game_build_platforms();
            context.build.selectedTarget = m_editing->buildTarget;
            if (m_project && m_editing->application)
            {
                context.build.appSettings = &m_editing->appSettings;
                context.build.defaultWindowTitle = m_project->descriptor().name;
                context.build.defaultExecutableName = m_project->descriptor().applicationName;
                context.build.canEditAppSettings = can_open_project() && m_editing->canSaveAppSettings;
            }
            context.build.statusText = m_editing->buildStatusText;
            if (!m_gameBuildService && context.build.statusText.empty())
                context.build.statusText =
                    context.text("Build service is not configured", "ビルド機能は設定されていません");
            if (m_project && m_project->startup_scene_file())
            {
                context.build.startupScene = m_project->startup_scene_file()->utf8();
            }
            context.isEditingPrefab = m_editing->application && m_editing->application->document().is_prefab();
            context.canPlay = has_play_configuration() && !needs_git_script_build() && !context.isEditingPrefab;
            if (m_editing->play)
            {
                const auto state = m_editing->play->state();
                if (state != PlayState::Failed && state != PlayState::Describing)
                {
                    context.scriptTypes = m_editing->play->types();
                }
                context.isPlaying = state == PlayState::Starting || state == PlayState::Running ||
                                    state == PlayState::Stopping || state == PlayState::WaitingForDebugger;
                context.isPlayBusy = state == PlayState::Describing || state == PlayState::Starting ||
                                     state == PlayState::Stopping || state == PlayState::WaitingForDebugger;
                context.canStop = state == PlayState::Starting || state == PlayState::Running ||
                                  state == PlayState::WaitingForDebugger;
                context.script.isWaitingForDebugger = state == PlayState::WaitingForDebugger;
                context.script.isDebuggerAttached = m_editing->play->is_debugger_attached();
                context.script.processId = m_editing->play->process_id();
                context.playSessionId = m_editing->play->session_id();
                context.playScene = m_editing->playScene ? &*m_editing->playScene : nullptr;
            }
            if (m_editing->sceneViewCamera)
            {
                sceneCameraPose = *m_editing->sceneViewCamera;
            }
            else if (context.isSceneViewEnabled && m_editing->application)
            {
                const auto &objects = m_editing->application->document().scene().descriptor().objects;
                for (const auto &object : objects)
                {
                    if (object.isActive && object.camera && object.transform)
                    {
                        const auto pose = m_editing->application->read_preview_world_pose(object.objectId);
                        if (pose.has_value())
                        {
                            sceneCameraPose = *pose.try_value();
                        }
                        break;
                    }
                }
                // 初回だけ Game Camera を基準にし、以後の Camera 編集が Scene View の操作視点を動かさない
                if (std::abs(sceneCameraPose.position.y) < 0.01f)
                {
                    sceneCameraPose.position.y += 1.5f;
                    const auto setback = math::rotate(sceneCameraPose.rotation, math::float3{0, 0, 2});
                    if (const auto *offset = setback.try_value())
                    {
                        sceneCameraPose.position = sceneCameraPose.position + *offset;
                    }
                    const auto pitch = math::rotation_euler_xyz(math::float3{math::degrees_to_radians(-20.0f), 0, 0});
                    if (const auto *rotation = pitch.try_value())
                    {
                        sceneCameraPose.rotation = sceneCameraPose.rotation * *rotation;
                    }
                }
                m_editing->sceneViewCamera = sceneCameraPose;
            }
            context.sceneViewCamera = m_editing->sceneViewCamera;
            if (m_editing->application)
            {
                context.gameViewCameraId = m_editing->application->game_view_camera_id();
            }
            context.sceneCameraTransform = sceneCameraPose;
            std::vector<EditorSceneViewCameraMarker> cameraMarkers;
            if (context.isSceneViewEnabled && m_editing->application)
            {
                sceneViewCamera = scene_view_debug_camera(sceneCameraPose, viewAspect);
                context.sceneViewDebugCamera = sceneViewCamera;
                context.lastSurface = m_editing->lastSurface;
                const auto &document = m_editing->application->document();
                const auto *scene = context.isPlaying ? context.playScene : &document.scene().descriptor();
                if (scene && context.sceneViewDebugCamera)
                {
                    const auto parents = context.isPlaying
                        ? std::span<const std::optional<std::size_t>>(m_editing->playParents) : document.scene().parents();
                    auto selected = scene_view_selected_object(*scene, parents, document.selected_object_id());
                    if (selected)
                    {
                        context.sceneViewSelection = selected->selection;
                    }
                    for (std::size_t index = 0; index < scene->objects.size(); ++index)
                    {
                        if (scene->objects[index].camera)
                        {
                            const auto camera = scene_view_debug_object(*scene, parents, index);
                            if (camera)
                            {
                                cameraMarkers.push_back(scene_view_camera_marker(*camera, viewAspect));
                            }
                        }
                    }
                    context.sceneViewCameraMarkers = cameraMarkers;
                }
            }
            if (m_gameBuildService)
            {
                const auto &status = m_gameBuildService->status();
                const bool isBuilding =
                    status.state == GameBuildState::Configuring || status.state == GameBuildState::Building;
                context.build.isBuilding = isBuilding;
                context.build.isConfiguringWorkspace = status.state == GameBuildState::Configuring &&
                                                        status.purpose == GameBuildPurpose::IdeProject;
                context.build.canCancel = isBuilding;
                context.build.isApplicationRunning = status.isApplicationRunning;
                context.build.canBuild = m_project && m_editing->canSaveAppSettings && m_project->descriptor().gameTarget &&
                                         m_project->startup_scene_file() && !isBuilding &&
                                         !status.isApplicationRunning && !context.isPlaying && !context.isPlayBusy;
                context.build.canRun = status.state == GameBuildState::Succeeded &&
                                       status.purpose == GameBuildPurpose::App &&
                                       status.target == m_editing->buildTarget &&
                                       status.appSettings == m_editing->appSettings && !status.isApplicationRunning &&
                                       !context.isPlaying && !context.isPlayBusy;
                context.build.logText = status.log;
                context.build.isLogTruncated = status.isLogTruncated;
                context.build.outputDirectory = status.outputDirectory.utf8();
                context.build.exitCode = status.exitCode;
                // Build の完了前に新しい Play / Metadata 子を起動しない
                context.canPlay = context.canPlay && !isBuilding;
            }
            if (m_editing->scripts)
            {
                const bool isBusy = m_editing->scripts->status().isBusy;
                const bool isBuilding =
                    m_gameBuildService && (m_gameBuildService->status().state == GameBuildState::Configuring ||
                                           m_gameBuildService->status().state == GameBuildState::Building);
                context.script.isBusy = isBusy;
                context.script.canOpenIde = !isBusy && !context.build.isApplicationRunning &&
                                            (!isBuilding || m_editing->scripts->can_join_workspace());
                context.script.canEditSource = context.script.canOpenIde;
                context.script.canBuild = context.script.canOpenIde && !context.isPlaying && !context.isPlayBusy;
                context.script.canDebugPlay = context.script.canBuild && !context.isEditingPrefab;
                context.script.canCancel = isBusy;
                context.build.canBuild = context.build.canBuild && !isBusy;
                context.build.canRun = context.build.canRun && !isBusy;
                context.canPlay = context.canPlay && !isBusy;
            }
            auto actions =
                m_editing->ui->draw(m_editing->application ? &m_editing->application->document() : nullptr, context);
            if (!actions.has_value())
            {
                m_imgui->set_game_input_captured(false);
                return Result<void>::failure(*actions.try_error());
            }
            m_imgui->set_game_input_captured(m_editing->window && m_editing->window->is_focused() &&
                                             m_editing->ui->is_game_input_captured());
            viewVisibility = m_editing->ui->view_visibility();
            m_editing->actions = actions.take_value();
            return Result<void>::success();
        });
    if (!built.has_value())
    {
        return built;
    }
    // Panel の借用と ImGui Lock が解放されてから、編集正本と Preview を確定する
    std::optional<ScenePickRequest> scenePick;
    auto applied = apply_editor_actions(scenePick);
    if (!applied.has_value())
    {
        return applied;
    }
    if (m_sceneRenderer)
    {
        SceneRenderSnapshot frameScene;
        SceneRenderViews views;
        // Frame ごとに選択を固定し、Render Thread が後から変更された設定を読まないようにする
        if (m_editing)
        {
            const auto &display = m_editing->gameDisplay.active;
            const auto rect = fit_display(display.width, display.height, display.aspectWidth, display.aspectHeight);
            views.gameWidth = rect.width;
            views.gameHeight = rect.height;
            if (m_editing->previewAppRendering)
            {
                // 両 View に渡すコピーにだけ製品の保存済み設定と既定値を適用する
                const auto &settings = m_editing->appSettings;
                views.lightingMode = settings.lightingMode;
                views.useScreenEdgeLod = settings.useScreenEdgeLod;
                views.useBillboardLod = settings.useBillboardLod;
                views.effectParticleBudget = settings.sceneResources.effectParticleBudget;
                views.isVignetteEnabled = settings.isVignetteEnabled;
                views.postProcess = settings.postProcess;
                views.dynamicScale = m_editing->resolution.update(views.postProcess, m_graphPerformance);
            }
            else
            {
                views.frustumCulling = m_editing->frustumCulling;
                views.indirectBuild = m_editing->indirectBuild;
                views.lightingMode = m_editing->lightingMode;
                views.diffuseModel = m_editing->diffuseModel;
                views.isVignetteEnabled = m_editing->isVignetteEnabled;
                views.postProcess = m_editing->postProcess;
                views.dynamicScale = m_editing->resolution.update(views.postProcess, m_graphPerformance);
                views.clusterGrid = m_editing->clusterGrid;
                views.lightList = m_editing->lightList;
                views.meshMode = m_editing->meshMode;
                views.geometryMode = m_editing->geometryMode;
                views.shadingRate = m_editing->shadingRate;
                views.textureFilter = m_editing->textureFilter;
                views.shadows = m_editing->shadows;
                views.rayLighting = m_editing->rayLighting;
                views.gpuMeshletFrustumCulling = m_editing->gpuMeshletFrustumCulling;
                views.gpuMeshletConeCulling = m_editing->gpuMeshletConeCulling;
                views.gpuMeshletOcclusionCulling = m_editing->gpuMeshletOcclusionCulling;
                views.gpuMeshletTriangleCulling = m_editing->gpuMeshletTriangleCulling;
                views.useIncrementalUploads = m_editing->useIncrementalUploads;
                views.lod = m_editing->lod;
                views.useAuthoredLods = m_editing->useAuthoredLods;
                views.useScreenEdgeLod = m_editing->useScreenEdgeLod;
                views.useBillboardLod = m_editing->useBillboardLod;
                views.effectParticleBudget = m_editing->effectParticleBudget;
                views.lodBias = m_editing->lodBias;
                views.useOcclusionCulling = m_editing->useOcclusionCulling;
                views.useGpuOcclusionCulling = m_editing->useGpuOcclusionCulling;
                views.hiZBudget = m_editing->hiZBudget;
                views.useGpuCellOcclusionCulling = m_editing->useGpuCellOcclusionCulling;
                views.useTemporalHiZ = m_editing->useTemporalHiZ;
                views.useLogDepthBatches = m_editing->useLogDepthBatches;
                views.gpuOcclusionCellSize = m_editing->gpuOcclusionCellSize;
            }
            // 両 View に渡すコピーだけを補正する。非表示の Scene のワイヤー設定は適用しない
            views.isWireframe = viewVisibility.isSceneVisible && viewVisibility.isSceneWireframe;
            apply_scene_hardware(views, hardware_status(false));
        }
        bool hasFrameScene = false;
        if (m_hasSceneView)
        {
            views.isPrimaryVisible = viewVisibility.isSceneVisible;
            views.isSecondaryVisible = viewVisibility.isGameVisible;
        }
        if (m_hasSceneView && m_editing && m_editing->ui)
        {
            const auto *preview = m_editing->ui->effect_preview();
            m_editing->previewAudio.update(preview, m_editing->assetCatalog.get(), m_windows.file_system(),
                                           m_editing->language, m_editing->notice);
            if (preview)
            {
                // Scene のカメラ操作や Play の時間を Effect のプレビューへ持ち込まない
                constexpr float k_defaultDistance = 4.5f;
                constexpr float k_pitchLimit = 1.45f;
                const auto pitch = std::clamp(preview->orbitPitchRadians + math::degrees_to_radians(-15.0f),
                                              -k_pitchLimit, k_pitchLimit);
                auto rotation = math::rotation_euler_xyz(math::float3{pitch, preview->orbitYawRadians, 0.0f});
                if (!rotation.has_value())
                {
                    return Result<void>::failure(*rotation.try_error());
                }
                auto offset = math::rotate(*rotation.try_value(), math::float3{
                    0.0f, 0.0f, k_defaultDistance * preview->orbitDistanceScale});
                if (!offset.has_value())
                {
                    return Result<void>::failure(*offset.try_error());
                }
                const math::floatTransform camera{math::float3{0.0f, 0.7f, 0.0f} + *offset.try_value(),
                                                   rotation.take_value()};
                auto view = math::view_from_transform(camera);
                if (!view.has_value())
                {
                    return Result<void>::failure(*view.try_error());
                }
                views.effectPreviewCamera = RenderCameraData{view.take_value()};
                views.effectPreview = preview->settings;
                if (preview->hasParticles)
                {
                    // 下書きは Scene と同じ評価器を使うが、光源や表示フィルターを共有しない
                    SceneRenderSnapshot sampled;
                    auto remaining = k_maxViewEffectParticles;
                    effectEmitterResolver resolve;
                    if (const auto *catalog = m_editing->assetCatalog.get())
                    {
                        resolve = [catalog](std::string_view a_id) { return resolve_effect_emitters(*catalog, a_id); };
                    }
                    const EffectSampleInput input{{}, preview->ageSeconds, preview->seed, preview->parameters,
                                                  preview->hiddenNodes, preview->soloNode, preview->playbackKey};
                    auto result = append_effect_snapshot(sampled, remaining, preview->emitters, input, resolve);
                    if (!result.has_value())
                    {
                        m_editing->error = result.try_error()->operation;
                    }
                    else
                    {
                        views.effectPreviewEmitters = std::move(sampled.effectEmitters);
                        views.effectPreviewLights = std::move(sampled.pointLights);
                        views.effectPreviewSpotLights = std::move(sampled.spotLights);
                    }
                }
            }
        }
        const auto state = play_state();
        const bool isPlayActive = state == PlayState::Starting || state == PlayState::Running ||
                                  state == PlayState::Stopping || state == PlayState::WaitingForDebugger;
        if (isPlayActive)
        {
            // ゲーム Code を親へ持ち込まず、検証済みの独立値を既存 SceneRenderer に渡す
            if (const auto *view = play_view_snapshot())
            {
                frameScene = view->render;
                views.animationTimeSeconds = frameScene.animationTimeSeconds;
                hasFrameScene = true;
            }
        }
        else if (has_preview())
        {
            // Project 選択後だけ World を同期する。未選択 Frame は Camera / Mesh のない所有値を渡す
            // 編集中は天候だけを進め、スキンやゲームの再生時刻から切り離す
            views.weatherTimeSeconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - m_editing->weatherStart).count();
            const bool includeObjectIds = views.postProcess.needs_motion() ||
                viewVisibility.sceneDisplay == SceneDisplay::Motion || viewVisibility.sceneDisplay == SceneDisplay::EntityId ||
                (viewVisibility.isSceneVisible &&
                (viewVisibility.showSceneGizmos || viewVisibility.showSceneBones || scenePick.has_value() ||
                 m_editing->pendingPick.has_value()));
            const auto camera = m_hasSceneView ? EditorPreviewCamera::GameView : EditorPreviewCamera::FirstActive;
            effectEmitterResolver resolveEffect;
            if (const auto *catalog = m_editing->assetCatalog.get())
            {
                resolveEffect = [catalog](std::string_view a_id) { return resolve_effect_emitters(*catalog, a_id); };
            }
            auto snapshot = m_editing->application->preview_snapshot(includeObjectIds, camera, resolveEffect);
            if (!snapshot.has_value())
            {
                return Result<void>::failure(*snapshot.try_error());
            }
            frameScene = snapshot.take_value();
            hasFrameScene = true;
        }
        if (m_hasSceneView && views.isPrimaryVisible && m_editing)
        {
            // UI と同じ Frame の姿勢を使用し、操作後の Camera は次の Frame に反映する
            auto view = math::view_from_transform(sceneCameraPose);
            if (!view.has_value())
            {
                return Result<void>::failure(*view.try_error());
            }
            views.primaryCamera = RenderCameraData{view.take_value()};
        }
        if (isPlayActive && m_editing && m_editing->window)
        {
            const auto size = m_editing->window->client_size();
            const float aspect = float((std::max)(size.width, 1u)) / float((std::max)(size.height, 1u));
            auto valid = validate_editor_play_view(frameScene, views.gameHeight ? float(views.gameWidth) / views.gameHeight : aspect);
            if (valid.has_value() && views.primaryCamera)
            {
                valid = validate_editor_play_view(frameScene, aspect, &*views.primaryCamera);
            }
            if (!valid.has_value())
            {
                // 有限な入力同士でも積で Overflow する。ゲーム値の異常を Editor の描画失敗へ伝播させない
                m_editing->error = valid.try_error()->operation;
                auto stopped = stop_play();
                if (!stopped.has_value())
                {
                    m_editing->error += ": " + stopped.try_error()->operation;
                }
                frameScene = {};
                hasFrameScene = false;
            }
        }
        // 欠落した制作時の参照を表示しながら、残りの Scene と Inspector の操作を維持する
        if (m_editing)
        {
            if (hasFrameScene || views.effectPreviewCamera)
            {
                const auto references = scene_effect_references(frameScene.effectEmitters, views.effectPreviewEmitters,
                                                                frameScene.gameUi);
                auto refreshed = refresh_render_assets(frameScene.objects, references, frameScene.decals);
                if (!refreshed.has_value())
                {
                    m_editing->error = refreshed.try_error()->operation;
                }
                // 制作中に参照先が消えても、未登録の資源を GPU に渡さず既定の形状・色で編集を維持する
                for (auto *emitters : {&frameScene.effectEmitters, &views.effectPreviewEmitters})
                {
                    for (auto &emitter : *emitters)
                    {
                        if (emitter.modelAssetId &&
                            !m_editing->registeredRenderAssets.meshes.contains(*emitter.modelAssetId))
                        {
                            emitter.modelAssetId.reset();
                        }
                        if (emitter.materialAssetId &&
                            !m_editing->registeredRenderAssets.materials.contains(*emitter.materialAssetId))
                        {
                            emitter.materialAssetId.reset();
                        }
                        if (emitter.textureAssetId &&
                            !m_editing->registeredRenderAssets.materials.contains(*emitter.textureAssetId))
                        {
                            emitter.textureAssetId.reset();
                        }
                    }
                }
            }
            // LOD の CPU 準備と GPU 転送を待つ間は、公開済みの Geometry を描画に使う
            JobSystem *lodJobs = nullptr;
            if (views.lod)
            {
                auto jobs = m_windows.job_system();
                if (jobs.has_value())
                {
                    lodJobs = *jobs.try_value();
                }
                else
                {
                    m_editing->error = jobs.try_error()->operation;
                }
            }
            auto lods = m_sceneRenderer->update_mesh_lods(views.lod && lodJobs != nullptr, lodJobs);
            m_editing->isLodPreparing = lods.has_value() && !*lods.try_value();
            if (!lods.has_value())
            {
                m_editing->error = lods.try_error()->operation;
            }
            const bool hasObjectIds = !frameScene.objectIds.empty();
            std::size_t source = 0;
            std::size_t retained = 0;
            std::erase_if(frameScene.objects, [&](const RenderObjectData &a_object)
            {
                const auto index = source++;
                if (a_object.meshId == k_cubeMeshId ||
                    m_editing->registeredRenderAssets.meshes.contains(a_object.meshId))
                {
                    if (hasObjectIds && retained != index)
                    {
                        frameScene.objectIds[retained] = std::move(frameScene.objectIds[index]);
                    }
                    ++retained;
                    return false;
                }
                // 組み込み形状は Catalog に載らないため、準備時の Error を欠落表示で上書きしない。
                if (!is_builtin_mesh_id(a_object.meshId) &&
                    std::ranges::find(m_editing->models, a_object.meshId, &ModelAsset::assetId) == m_editing->models.end())
                {
                    m_editing->error = "EditorAssets.model_missing:" + a_object.meshId;
                }
                return true;
            });
            if (hasObjectIds)
            {
                frameScene.objectIds.resize(retained);
            }
            std::erase_if(frameScene.decals, [&](const auto &a_decal)
            {
                return !m_editing->registeredRenderAssets.materials.contains(a_decal.materialId);
            });
            for (auto &object : frameScene.objects)
            {
                const auto isMissingMaterial = [&](std::string_view a_id)
                {
                    if (m_editing->registeredRenderAssets.materials.contains(a_id))
                    {
                        return false;
                    }
                    if (std::ranges::find(m_editing->materials, a_id, &EditorMaterialChoice::assetId) ==
                        m_editing->materials.end())
                    {
                        m_editing->error = "EditorAssets.material_missing:" + std::string(a_id);
                    }
                    return true;
                };
                if (object.materialId && isMissingMaterial(*object.materialId))
                {
                    object.materialId.reset();
                }
                std::erase_if(object.materialSlotOverrides, [&](const auto &a_slot)
                {
                    return isMissingMaterial(a_slot.materialAssetId);
                });
            }
        }
        if (m_editing && (!views.primaryCamera || !sceneViewCamera || !hasFrameScene || scenePick ||
                          !m_editing->useGpuPicking || m_editing->pendingChange || m_pendingProject))
        {
            m_editing->pendingPick.reset();
        }
        if (views.primaryCamera && m_editing && m_editing->application)
        {
            views.showShadowAtlas = viewVisibility.showSceneShadowAtlas;
            views.primaryDisplay = viewVisibility.sceneDisplay;
            auto &app = *m_editing->application;
            const auto applyPick = [&](std::string_view a_id, bool a_toggle)
            {
                if (!a_id.empty() || !a_toggle)
                {
                    const auto mode = a_toggle ? EditorSelectionMode::Toggle : EditorSelectionMode::Replace;
                    const auto selection = app.select_object(a_id, mode);
                    if (const auto *error = selection.try_error())
                    {
                        m_editing->error = error->operation;
                    }
                }
            };
            const auto cpuPick = [&](const ScenePickRequest &a_input)
            {
                const auto selected = pick_scene_view_object(frameScene, *sceneViewCamera, a_input.ndc,
                    m_editing->meshBounds, a_input.cameraFallbackId, &m_editing->lastSurface);
                if (selected)
                {
                    applyPick(*selected, a_input.toggleSelection);
                }
            };
            auto &pending = m_editing->pendingPick;
            if (pending)
            {
                // 操作・Scene・視点が変わった場合、古い画素で新しい選択を上書きしない
                if (pending->isPlay != isPlayActive || app.document().is_transform_editing() ||
                    pending->revision != app.document().revision() ||
                    pending->sceneId != app.document().scene().descriptor().sceneId ||
                    pending->camera.view != sceneViewCamera->view || pending->camera.projection != sceneViewCamera->projection)
                {
                    pending.reset();
                }
                else
                {
                    const bool released = pending->query.use_count() == 1;
                    if (pending->query->ready.load(std::memory_order_acquire))
                    {
                        const auto index = pending->query->objectIndex;
                        if (!index || *index < pending->objectIds.size())
                        {
                            const auto &id = index ? pending->objectIds[*index] : pending->input.cameraFallbackId;
                            m_editing->lastSurface = scene_pick_surface(pending->camera, *pending->query);
                            applyPick(id, pending->input.toggleSelection);
                        }
                        pending.reset();
                    }
                    else if (released)
                    {
                        // 非対応の描画方式、または Graph 再構築で GPU が読み戻せなかった場合
                        cpuPick(pending->input);
                        pending.reset();
                    }
                }
            }
            if (scenePick && sceneViewCamera && hasFrameScene && !m_editing->pendingChange && !m_pendingProject &&
                !app.document().is_transform_editing())
            {
                if (m_editing->useGpuPicking && !views.isWireframe && views.primaryDisplay != SceneDisplay::Overdraw &&
                    views.geometryMode != SceneGeometryMode::MeshShader && !frameScene.objects.empty() &&
                    frameScene.objectIds.size() == frameScene.objects.size())
                {
                    views.primaryPick = std::make_shared<ScenePickQuery>();
                    views.primaryPick->ndc = scenePick->ndc;
                    pending.emplace(EditingState::PendingPick{views.primaryPick, std::move(*scenePick),
                        *sceneViewCamera, {}, app.document().scene().descriptor().sceneId, app.document().revision(),
                        isPlayActive});
                }
                else
                {
                    cpuPick(*scenePick);
                }
            }
            if (viewVisibility.showSceneGizmos || viewVisibility.showSceneBones)
            {
                const auto &document = app.document();
                const auto *scene = isPlayActive ? (m_editing->playScene ? &*m_editing->playScene : nullptr)
                                                 : &document.scene().descriptor();
                const auto parents = isPlayActive
                    ? std::span<const std::optional<std::size_t>>(m_editing->playParents) : document.scene().parents();
                const SceneViewDebugScene debugScene{scene, parents, document.selected_object_id(),
                                                     document.secondary_selection()};
                if (viewVisibility.showSceneGizmos)
                {
                    auto debug = build_scene_view_debug(views, frameScene, debugScene, m_editing->meshBounds,
                                                        sceneCameraPose.position, viewAspect);
                    if (!debug.has_value())
                    {
                        return debug;
                    }
                }
                if (viewVisibility.showSceneBones)
                {
                    views.boneDebugObject = find_scene_view_bone_object(frameScene, debugScene, m_editing->meshBounds);
                }
            }
        }
        if (m_editing && m_editing->application && m_editing->assetCatalog)
        {
            auto &editing = *m_editing;
            const auto &descriptor = isPlayActive && editing.playScene
                ? *editing.playScene : editing.application->document().scene().descriptor();
            if (const auto &skybox = descriptor.skybox)
            {
                if (editing.skyboxTextureId != skybox->textureAssetId)
                {
                    // Scene の再読み込みや Undo は同じ選択経路に集め、失敗した ID を毎 Frame 読み直さない
                    auto loaded = load_project_skybox(*m_windows.file_system(), *editing.assetCatalog,
                                                      skybox->textureAssetId);
                    editing.skyboxTextureId = skybox->textureAssetId;
                    editing.skyboxTexture.reset();
                    editing.skyboxDiffuseIbl.reset();
                    editing.hasCheckedSkyboxDiffuseIbl = false;
                    editing.skyboxSpecularIbl.reset();
                    editing.hasCheckedSkyboxSpecularIbl = false;
                    if (loaded.has_value())
                    {
                        editing.skyboxTexture = loaded.take_value();
                    }
                    else
                    {
                        editing.error = loaded.try_error()->operation;
                    }
                }
                views.skybox = editing.skyboxTexture;
                views.skyboxRotationRadians = skybox->rotationRadians;
                views.skyboxIntensity = skybox->intensity;
                if (skybox->isDiffuseIblEnabled && editing.skyboxTexture)
                {
                    if (!editing.hasCheckedSkyboxDiffuseIbl)
                    {
                        auto coefficients = project_diffuse_ibl(editing.skyboxTexture->data);
                        editing.hasCheckedSkyboxDiffuseIbl = true;
                        if (coefficients.has_value())
                        {
                            editing.skyboxDiffuseIbl = coefficients.take_value();
                        }
                        else
                        {
                            editing.error = coefficients.try_error()->operation;
                        }
                    }
                    views.diffuseIbl = editing.skyboxDiffuseIbl;
                    views.diffuseIblIntensity = skybox->diffuseIblIntensity;
                }
                if (skybox->isSpecularIblEnabled && editing.skyboxTexture)
                {
                    if (!editing.hasCheckedSkyboxSpecularIbl)
                    {
                        auto filtered = make_specular_ibl_preview(*editing.skyboxTexture);
                        editing.hasCheckedSkyboxSpecularIbl = true;
                        if (filtered.has_value())
                        {
                            editing.skyboxSpecularIbl = filtered.take_value();
                        }
                        else
                        {
                            editing.error = filtered.try_error()->operation;
                        }
                    }
                    if (editing.skyboxSpecularIbl)
                    {
                        views.skybox = editing.skyboxSpecularIbl;
                        views.hasPrefilteredSkybox = true;
                        views.specularIblIntensity = skybox->specularIblIntensity;
                    }
                }
            }
            else
            {
                editing.skyboxTextureId.clear();
                editing.skyboxTexture.reset();
                editing.skyboxDiffuseIbl.reset();
                editing.hasCheckedSkyboxDiffuseIbl = false;
                editing.skyboxSpecularIbl.reset();
                editing.hasCheckedSkyboxSpecularIbl = false;
            }
        }
        if (m_editing && m_editing->application)
        {
            const auto &id = m_editing->application->document().scene().descriptor().sceneId;
            views.resetHistory = id != m_editing->lastRenderScene || m_editing->lastRenderWasPlay != isPlayActive;
            m_editing->lastRenderScene = id;
            m_editing->lastRenderWasPlay = isPlayActive;
        }
        if (views.primaryPick)
        {
            // 描画順が後から変わってもクリック時の添字を必ず同じ永続 ID へ戻す
            // ID の照合が必要な描画ではクリックした Frame も Snapshot の ID を維持する
            if (views.primaryDisplay == SceneDisplay::EntityId || views.primaryDisplay == SceneDisplay::Motion ||
                views.postProcess.needs_motion())
            {
                m_editing->pendingPick->objectIds = frameScene.objectIds;
            }
            else
            {
                m_editing->pendingPick->objectIds = std::move(frameScene.objectIds);
            }
        }
        auto published = m_sceneRenderer->publish_frame(a_frame, std::move(frameScene), std::move(views));
        if (!published.has_value())
        {
            return published;
        }
    }
    return m_imgui->publish_frame(a_frame, a_stopToken);
}

/// @brief 保存先選択と原子的保存を接続し、取消・公開失敗では終了を許可しない
Result<bool> EditorHost::save_editor_scene(bool a_chooseFile, bool a_confirmed)
{
    if (!m_editing || !m_editing->application)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "EditorHost.save.no_project"});
    }
    if (m_gameBuildService)
    {
        const auto state = m_gameBuildService->status().state;
        if (state == GameBuildState::Configuring || state == GameBuildState::Building)
        {
            return Result<bool>::failure({ErrorCategory::InvalidState, "EditorHost.build.save_locked"});
        }
    }
    auto &editing = *m_editing;
    auto &app = *editing.application;
    if (a_chooseFile && app.document().is_prefab())
    {
        // 新しい Prefab は Hierarchy から作成し、別 File に同じ Asset ID を書かない
        return Result<bool>::failure({ErrorCategory::InvalidState, "EditorHost.prefab.save_as"});
    }
    if (app.document().is_transform_editing())
    {
        auto committed = app.commit_transform_edit();
        if (!committed.has_value())
        {
            return Result<bool>::failure(*committed.try_error());
        }
        editing.ui->reset();
    }
    std::optional<Path> destination;
    const bool needsConfirmation = app.document().needs_overwrite_confirmation();
    const bool useFileDialog = a_chooseFile || !app.document().file() || (needsConfirmation && !a_confirmed);
    if (!useFileDialog)
    {
        destination = *app.document().file();
    }
    else
    {
        auto chosen = choose_scene_file(*editing.window, true, app.document().file(),
                                        m_project ? &m_project->content_directory() : nullptr, editing.language);
        if (!chosen.has_value())
        {
            return Result<bool>::failure(*chosen.try_error());
        }
        destination = chosen.take_value();
    }
    if (!destination)
    {
        return Result<bool>::success(false);
    }
    // 保存 Dialog の表示中にも外部で Checkout できるため、公開の直前に HEAD を確認する
    auto gitHead = observe_git_head();
    if (!gitHead.has_value() && (editing.gitHead || gitHead.try_error()->operation == "EditorGit.index_locked"))
    {
        return Result<bool>::failure(*gitHead.try_error());
    }
    if (editing.isGitReloadPending)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "EditorGit.reload_pending"});
    }
    // 保存 Dialog は FOS_OVERWRITEPROMPT で既存 File の置換を確認済み
    auto saved = app.save_scene(*m_windows.file_system(), *destination, useFileDialog || (needsConfirmation && a_confirmed));
    if (!saved.has_value())
    {
        return Result<bool>::failure(*saved.try_error());
    }
    clear_owned_scene_recovery();
    // 通常の保存成否は公開成功で判定し、電源断耐性の保証と混同しない
    editing.notice = app.document().is_prefab()
        ? editor_text(editing.language, "Prefab saved", "Prefab を保存しました")
        : editor_text(editing.language, "Scene saved", "シーンを保存しました");
    editing.needsAssetRefresh = true;
    editing.ui->reset();
    return Result<bool>::success(true);
}

void EditorHost::inspect_scene_recovery()
{
    auto &editing = *m_editing;
    editing.sceneRecoveries.clear();
    editing.activeRecoverySlot.clear();
    editing.sceneRecoveryRevision.reset();
    editing.nextSceneRecovery = {};
    auto found = list_scene_recoveries(*m_windows.file_system(), *m_project,
                                    editing.gitHead ? std::string_view(*editing.gitHead) : std::string_view{});
    if (!found.has_value())
    {
        editing.error = found.try_error()->operation;
        return;
    }
    editing.sceneRecoveries = found.take_value();
    if (!editing.sceneRecoveries.empty())
    {
        editing.notice = editor_text(editing.language, "An unsaved scene is available in File > Scene Recovery",
                                     "ファイル > シーンの復旧 から未保存のシーンを復旧できます");
    }
}

void EditorHost::clear_owned_scene_recovery()
{
    if (!m_project || !m_editing->sceneRecoveryRevision)
    {
        return;
    }
    auto removed = remove_scene_recovery(*m_windows.file_system(), *m_project, m_editing->activeRecoverySlot);
    if (!removed.has_value())
    {
        m_editing->error = removed.try_error()->operation;
        return;
    }
    m_editing->sceneRecoveryRevision.reset();
    m_editing->activeRecoverySlot.clear();
}

void EditorHost::poll_scene_recovery()
{
    if (!m_editing || !m_project || !m_windows.file_system() || !m_editing->application || m_editing->isGitReloadPending ||
        m_editing->isCloseConfirmed)
    {
        return;
    }
    auto &editing = *m_editing;
    const auto now = std::chrono::steady_clock::now();
    if (now < editing.nextSceneRecovery)
    {
        return;
    }
    // 連続編集に対する書き込み回数を制限し、Gizmo の一時状態を保存しない
    editing.nextSceneRecovery = now + std::chrono::seconds(3);
    const auto &document = editing.application->document();
    if (!document.is_dirty())
    {
        clear_owned_scene_recovery();
        return;
    }
    if (document.revision() == 0 || document.is_transform_editing() ||
        editing.sceneRecoveryRevision == document.revision())
    {
        return;
    }
    auto observed = observe_git_head();
    if (!observed.has_value() || editing.isGitReloadPending)
    {
        return;
    }
    // 未処理の復旧記録と別枠にし、前の文書や別の Editor の記録を上書きしない
    if (editing.activeRecoverySlot.empty() && !editing.sceneRecoveryRevision)
    {
        auto id = create_windows_uuid();
        if (!id.has_value())
        {
            editing.error = id.try_error()->operation;
            return;
        }
        editing.activeRecoverySlot = id.take_value();
    }
    auto saved = write_scene_recovery(*m_windows.file_system(), *m_project, document,
                                      editing.gitHead ? std::string_view(*editing.gitHead) : std::string_view{},
                                      editing.activeRecoverySlot);
    if (saved.has_value())
    {
        editing.sceneRecoveryRevision = document.revision();
    }
    else
    {
        editing.error = saved.try_error()->operation;
    }
}

/// @brief Document を捨てる操作を保留し、Modal の応答を待つ間も通常の Frame を継続する
Result<bool> EditorHost::begin_document_change(DocumentChangeKind a_kind, std::optional<Path> a_file)
{
    if (!m_editing)
    {
        return Result<bool>::success(true);
    }
    // 二度目の Close や同じ Frame の要求で、最初に保留した操作を上書きしない
    if (m_editing->pendingChange)
    {
        return Result<bool>::success(false);
    }
    // OS の Close が先に来た場合は削除確認を終了し、保存確認へ制御を渡す
    m_editing->scriptRemoval.reset();
    // 未選択画面は保存対象を持たず、最初の Project をそのまま開く
    if (!m_editing->application)
    {
        return Result<bool>::success(true);
    }
    auto &app = *m_editing->application;
    if (app.document().is_transform_editing())
    {
        auto committed = app.commit_transform_edit();
        if (!committed.has_value())
        {
            return Result<bool>::failure(*committed.try_error());
        }
        // Title Bar からの Close も UI の入力状態を確定し、取消後に古い Draft を残さない
        m_editing->ui->reset();
    }
    const bool includeProject = a_kind == DocumentChangeKind::Exit || a_kind == DocumentChangeKind::OpenProject ||
                                a_kind == DocumentChangeKind::BuildGame;
    if (!app.document().is_dirty() &&
        !(includeProject && (m_editing->inputSettings.is_dirty() || m_editing->ui->has_unsaved_effect())))
    {
        return Result<bool>::success(true);
    }
    m_editing->pendingChange = EditingState::PendingChange{a_kind, std::move(a_file), includeProject};
    return Result<bool>::success(false);
}

Result<void> EditorHost::save_editor_effect(EffectAsset a_effect)
{
    if (!m_project || !m_editing || !m_windows.file_system())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorEffect.no_project"});
    }
    auto observed = observe_git_head();
    if (!observed.has_value())
    {
        return observed;
    }
    if (m_editing->isGitReloadPending)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorGit.reload_pending"});
    }
    // 同じ ID と Path の外部編集を上書きしない。失敗した入力は次の試行まで保持する
    auto &files = *m_windows.file_system();
    auto bytes = files.read_all(a_effect.source, k_maxEffectAssetBytes);
    if (!bytes.has_value())
    {
        return Result<void>::failure(*bytes.try_error());
    }
    const auto &data = *bytes.try_value();
    auto current = parse_effect_asset(
        std::string_view(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()), a_effect.source);
    if (!current.has_value() || !m_editing->ui->matches_effect_baseline(*current.try_value()))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorEffect.external_change"});
    }
    auto saved = save_effect_asset(files, m_project->content_directory(), a_effect);
    if (saved.has_value())
    {
        m_editing->ui->accept_saved_effect(std::move(a_effect));
        m_editing->needsAssetRefresh = true;
    }
    return saved;
}

Result<bool> EditorHost::save_document_changes(bool a_includeProjectEdits)
{
    auto &editing = *m_editing;
    if (editing.application && editing.application->document().is_dirty())
    {
        auto saved = save_editor_scene(false, true);
        if (!saved.has_value() || !*saved.try_value())
        {
            return saved;
        }
    }
    if (a_includeProjectEdits && editing.ui->has_unsaved_effect())
    {
        auto draft = editing.ui->effect_to_save();
        if (!draft.has_value())
        {
            return Result<bool>::failure(*draft.try_error());
        }
        auto saved = save_editor_effect(draft.take_value());
        if (!saved.has_value())
        {
            return Result<bool>::failure(*saved.try_error());
        }
    }
    if (a_includeProjectEdits && editing.inputSettings.is_dirty())
    {
        auto *files = m_windows.file_system();
        if (!files || !m_project)
        {
            return Result<bool>::failure({ErrorCategory::InvalidState, "EditorInputSettings.no_project"});
        }
        // 外部 Checkout 後に以前の Project の入力設定を書かない
        auto gitHead = observe_git_head();
        if (!gitHead.has_value() && (editing.gitHead || gitHead.try_error()->operation == "EditorGit.index_locked"))
        {
            return Result<bool>::failure(*gitHead.try_error());
        }
        if (editing.isGitReloadPending)
        {
            return Result<bool>::failure({ErrorCategory::InvalidState, "EditorGit.reload_pending"});
        }
        auto saved = editing.inputSettings.save(*files, *m_project);
        if (!saved.has_value())
        {
            return Result<bool>::failure(*saved.try_error());
        }
    }
    return Result<bool>::success(true);
}

/// @brief 確認済みの Scene 切替または終了予約を、ImGui の借用がない地点で実行する
Result<void> EditorHost::execute_document_change(DocumentChangeKind a_kind, const Path *a_file)
{
    auto &editing = *m_editing;
    if (a_kind == DocumentChangeKind::OpenProject)
    {
        if (!m_pendingProject)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.project.not_prepared"});
        }
        m_isProjectChangeConfirmed = true;
        return Result<void>::success();
    }
    if (a_kind == DocumentChangeKind::BuildGame)
    {
        return start_game_build();
    }
    if (a_kind == DocumentChangeKind::Exit)
    {
        auto requested = request_editor_close(*editing.window);
        if (requested.has_value())
        {
            clear_owned_scene_recovery();
            editing.isCloseConfirmed = true;
        }
        return requested;
    }
    if (a_kind == DocumentChangeKind::OpenScene && !a_file)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.open_scene.file"});
    }
    if (!editing.application)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.scene.no_project"});
    }
    auto changed = a_kind == DocumentChangeKind::OpenScene
                       ? editing.application->open_scene(*m_windows.file_system(), *a_file)
                       : editing.application->new_scene();
    if (changed.has_value())
    {
        clear_owned_scene_recovery();
        editing.needsRenderAssetRefresh = true;
        editing.sceneViewCamera.reset();
        editing.lastSurface.reset();
        editing.ui->reset();
        // 保存してから新規作成した場合も、新しい Document の未保存表示を隠さない
        editing.notice.clear();
    }
    return changed;
}

const GameBuildStatus *EditorHost::game_build_status() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_gameBuildService ? &m_gameBuildService->status() : nullptr;
}

const EditorScriptStatus *EditorHost::script_status() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->scripts ? &m_editing->scripts->status()
                                                                                      : nullptr;
}

Result<void> EditorHost::open_ide()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.ide.owner"});
    }
    if (m_isClosed || !m_editing || !m_editing->application || !m_editing->scripts || m_editing->isGitReloadPending ||
        m_editing->pendingChange || m_pendingProject)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.unavailable"});
    return m_editing->scripts->open_folder();
}

Result<void> EditorHost::edit_script(std::string_view a_typeId)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.ide.owner"});
    }
    if (m_isClosed || !m_editing || !m_editing->application || !m_editing->scripts || m_editing->isGitReloadPending ||
        m_editing->pendingChange || m_pendingProject)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.unavailable"});
    return m_editing->scripts->open_script(a_typeId);
}

Result<void> EditorHost::build_scripts()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.ide.owner"});
    }
    if (m_isClosed || !m_editing || !m_editing->application || !m_editing->scripts || m_editing->isGitReloadPending ||
        m_editing->pendingChange || m_pendingProject)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.unavailable"});
    return m_editing->scripts->build_scripts();
}

Result<void> EditorHost::debug_play()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.ide.owner"});
    }
    if (m_isClosed || !m_editing || !m_editing->application || !m_editing->scripts || m_editing->isGitReloadPending ||
        m_editing->pendingChange || m_pendingProject)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.unavailable"});
    auto &app = *m_editing->application;
    if (app.document().is_transform_editing())
    {
        auto committed = app.commit_transform_edit();
        if (!committed.has_value())
        {
            return committed;
        }
        m_editing->ui->reset();
    }
    return m_editing->scripts->debug_play(app.document().scene());
}

Result<void> EditorHost::cancel_script_operation()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.ide.owner"});
    }
    if (m_isClosed || !m_editing || !m_editing->scripts)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.unavailable"});
    }
    return m_editing->scripts->cancel();
}

void EditorHost::poll_script_operations()
{
    if (!m_editing || !m_editing->scripts || m_isClosed)
    {
        return;
    }
    auto progressed = m_editing->scripts->poll();
    if (!progressed.has_value())
    {
        m_editing->error = progressed.try_error()->operation;
    }
    const auto &status = m_editing->scripts->status();
    m_editing->scriptStatusText = m_editing->scripts->status_message(m_editing->language);
    if (status.error)
    {
        m_editing->scriptStatusText += ": " + status.error->operation;
    }
}

bool EditorHost::has_pending_game_build_confirmation() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->pendingChange &&
           m_editing->pendingChange->kind == DocumentChangeKind::BuildGame;
}

Result<void> EditorHost::request_game_build(GameBuildTarget a_target)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.build.owner"});
    }
    if (!m_editing || !m_editing->application || m_editing->isGitReloadPending || m_isClosed ||
        !m_windows.file_system() || !m_project || !m_project->descriptor().gameTarget ||
        !m_project->startup_scene_file() || !m_gameBuildService)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.unavailable"});
    if (m_editing->pendingChange || m_pendingProject)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.confirmation_pending"});
    }
    if (m_editing->scripts && m_editing->scripts->status().isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.busy"});
    }
    auto validated = validate_game_build_target(a_target);
    if (!validated.has_value())
    {
        return validated;
    }
    const auto &status = m_gameBuildService->status();
    if (status.state == GameBuildState::Configuring || status.state == GameBuildState::Building ||
        status.isApplicationRunning)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.busy"});
    if (m_editing->play)
    {
        const auto state = m_editing->play->state();
        if (state == PlayState::Describing || state == PlayState::Starting || state == PlayState::Running ||
            state == PlayState::Stopping || state == PlayState::WaitingForDebugger)
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.play_busy"});
    }
    // 確認中に Target を変更しない。再要求は上で拒否し、最初の要求を保全する
    m_editing->buildTarget = std::move(a_target);
    auto confirmed = begin_document_change(DocumentChangeKind::BuildGame);
    if (!confirmed.has_value())
    {
        return Result<void>::failure(*confirmed.try_error());
    }
    return *confirmed.try_value() ? start_game_build() : Result<void>::success();
}

Result<void> EditorHost::start_game_build()
{
    if (!m_editing || !m_gameBuildService || !m_project)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.unavailable"});
    }
    // 保存済みの Project startupScene を配布する。編集中 Scene を勝手に起動 Scene へ置き換えない
    auto started = m_gameBuildService->start(*m_project, m_editing->buildTarget);
    if (started.has_value())
    {
        m_editing->appSettings = m_gameBuildService->status().appSettings;
        m_editing->error.clear();
        m_editing->notice = editor_text(m_editing->language, "Build started from saved project files",
                                        "保存済みファイルでビルドを開始しました");
    }
    return started;
}

void EditorHost::reload_game_app_settings()
{
    auto settings = load_game_app_settings(*m_windows.file_system(), *m_project);
    m_editing->canSaveAppSettings = settings.has_value();
    m_editing->previewAppRendering = false;
    if (settings.has_value())
    {
        m_editing->appSettings = settings.take_value();
    }
    else
    {
        m_editing->appSettings = {};
        m_editing->error = settings.try_error()->operation;
    }
    // Project を切り替えた時に以前の View の効果を残さない
    m_editing->gameDisplay = {m_editing->appSettings.display, m_editing->appSettings.display};
    m_editing->postProcess = m_editing->appSettings.postProcess;
    m_editing->isVignetteEnabled = m_editing->appSettings.isVignetteEnabled;
}

Result<void> EditorHost::confirm_game_build(GameBuildSaveChoice a_choice)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.build.owner"});
    }
    if (!has_pending_game_build_confirmation() || m_isClosed)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.no_confirmation"});
    }
    if (a_choice != GameBuildSaveChoice::Save && a_choice != GameBuildSaveChoice::SavedFiles &&
        a_choice != GameBuildSaveChoice::Cancel)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.build.save_choice"});
    // 取消や保存失敗でも応答は消費する。後の Frame で古い Build を再開しない
    const bool includeProject = m_editing->pendingChange->shouldSaveProjectEdits;
    m_editing->pendingChange.reset();
    m_editing->ui->reset();
    if (a_choice == GameBuildSaveChoice::Cancel)
    {
        return Result<void>::success();
    }
    if (a_choice == GameBuildSaveChoice::Save)
    {
        auto saved = save_document_changes(includeProject);
        if (!saved.has_value())
        {
            return Result<void>::failure(*saved.try_error());
        }
        if (!*saved.try_value())
        {
            return Result<void>::success();
        }
    }
    return start_game_build();
}

Result<void> EditorHost::cancel_game_build()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.build.owner"});
    }
    if (!m_editing || m_isClosed || !m_gameBuildService)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.unavailable"});
    }
    if (has_pending_game_build_confirmation())
    {
        return confirm_game_build(GameBuildSaveChoice::Cancel);
    }
    if (m_editing->scripts && m_editing->scripts->status().isBusy)
    {
        return cancel_script_operation();
    }
    return m_gameBuildService->cancel();
}

Result<void> EditorHost::run_game()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.build.owner"});
    }
    if (!m_editing || !m_editing->application || !m_project || m_isClosed || !m_gameBuildService ||
        m_editing->pendingChange || m_pendingProject || m_editing->isGitReloadPending)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.unavailable"});
    const auto &status = m_gameBuildService->status();
    if (status.state != GameBuildState::Succeeded || status.purpose != GameBuildPurpose::App ||
        status.target != m_editing->buildTarget || status.appSettings != m_editing->appSettings ||
        status.isApplicationRunning ||
        (m_editing->scripts && m_editing->scripts->status().isBusy))
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.selection_changed"});
    if (m_editing->play)
    {
        const auto state = m_editing->play->state();
        if (state == PlayState::Describing || state == PlayState::Starting || state == PlayState::Running ||
            state == PlayState::Stopping || state == PlayState::WaitingForDebugger)
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.play_busy"});
    }
    return m_gameBuildService->launch();
}

void EditorHost::poll_game_build()
{
    if (!m_gameBuildService || !m_editing || m_isClosed)
    {
        return;
    }
    auto polled = m_gameBuildService->poll();
    if (!polled.has_value())
    {
        m_editing->error = polled.try_error()->operation;
    }
    const auto &status = m_gameBuildService->status();
    const bool isConfigureOnly = status.purpose == GameBuildPurpose::IdeProject;
    const char *label = editor_text(m_editing->language, "Ready", "準備完了");
    switch (status.state)
    {
    case GameBuildState::Idle:
        break;
    case GameBuildState::Configuring:
        label = editor_text(m_editing->language, "Configuring CMake...", "CMake を構成中...");
        break;
    case GameBuildState::Building:
        label = status.purpose == GameBuildPurpose::ScriptModule
                    ? editor_text(m_editing->language, "Building scripts...", "スクリプトをビルド中...")
                    : editor_text(m_editing->language, "Building and packaging game...",
                                  "ゲームをビルド・パッケージ化中...");
        break;
    case GameBuildState::Succeeded:
        label = isConfigureOnly
                    ? editor_text(m_editing->language, "CMake configuration succeeded", "CMake の構成が完了しました")
                    : editor_text(m_editing->language, "Build succeeded", "ビルドが完了しました");
        break;
    case GameBuildState::Failed:
        label = isConfigureOnly
                    ? editor_text(m_editing->language, "CMake configuration failed", "CMake の構成に失敗しました")
                    : editor_text(m_editing->language, "Build failed", "ビルドに失敗しました");
        break;
    case GameBuildState::Cancelled:
        label = isConfigureOnly
                    ? editor_text(m_editing->language, "CMake configuration cancelled", "CMake の構成を中止しました")
                    : editor_text(m_editing->language, "Build cancelled", "ビルドを中止しました");
        break;
    }
    m_editing->buildStatusText = label;
    if (status.error)
    {
        m_editing->buildStatusText += ": " + status.error->operation;
    }
    if (status.applicationExitCode)
        m_editing->buildStatusText +=
            std::string(editor_text(m_editing->language, " / Game exited: ", " / ゲームの終了コード: ")) +
            std::to_string(*status.applicationExitCode);
}

bool EditorHost::has_play_configuration() const noexcept
{
    if (m_pendingProject || !m_editing || !m_editing->application || m_editing->isGitReloadPending)
    {
        return false;
    }
    return m_playExecutable.has_value() || m_scriptModule.has_value() ||
           (m_project && m_project->descriptor().gameTarget.has_value());
}

bool EditorHost::needs_git_script_build() const noexcept
{
    if (!m_editing || !m_project)
    {
        return false;
    }
    const auto found = m_editing->staleBranchBuilds.find(m_project->file().utf8());
    return found != m_editing->staleBranchBuilds.end() &&
           found->second[static_cast<std::size_t>(m_editing->gameConfiguration)];
}

void EditorHost::record_git_script_build() noexcept
{
    if (!m_project || !m_editing)
    {
        return;
    }
    const auto found = m_editing->staleBranchBuilds.find(m_project->file().utf8());
    if (found != m_editing->staleBranchBuilds.end())
    {
        found->second[static_cast<std::size_t>(m_editing->gameConfiguration)] = false;
        if (std::none_of(found->second.begin(), found->second.end(), [](bool a_stale) { return a_stale; }))
        {
            m_editing->staleBranchBuilds.erase(found);
        }
    }
}

GameBuildConfiguration EditorHost::game_configuration() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing ? m_editing->gameConfiguration
                                                                : GameBuildConfiguration::Development;
}

bool EditorHost::can_select_game_configuration() const noexcept
{
    // CMake は複数構成を一括生成するため、保存した選択は進行中の Configure と競合しない
    return can_begin_project_operation(true) && m_editing->application && m_project &&
           m_project->descriptor().gameTarget.has_value();
}

bool EditorHost::can_edit_script_sources() const noexcept
{
    return can_open_project() && m_editing->application && m_project && m_project->descriptor().gameTarget.has_value();
}

Result<void> EditorHost::import_table_csv(const Path &a_csv, std::string_view a_namesAssetId)
{
    if (!m_project || !can_open_project())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.table_import_busy"});
    }
    auto id = create_windows_uuid();
    if (!id.has_value())
    {
        return Result<void>::failure(*id.try_error());
    }
    auto imported = import_data_table(*m_windows.file_system(), m_project->content_directory(), a_csv,
                                      *id.try_value(), a_namesAssetId);
    if (!imported.has_value())
    {
        return Result<void>::failure(*imported.try_error());
    }
    m_editing->needsAssetRefresh = true;
    m_editing->notice = editor_text(m_editing->language, "Table imported.", "テーブルを取り込みました。");
    return Result<void>::success();
}

Result<void> EditorHost::refresh_editor_assets()
{
    m_editing->needsAssetRefresh = false;
    auto &files = *m_windows.file_system();
    auto assets = scan_editor_assets(files, *m_project);
    if (!assets.has_value())
    {
        return Result<void>::failure(*assets.try_error());
    }
    // 登録に失敗した場合も Assets から入力ファイルを確認できるようにする
    m_editing->assetFolders = assets.take_value();
    auto trash = scan_asset_trash(files, *m_project);
    if (!trash.has_value())
    {
        return Result<void>::failure(*trash.try_error());
    }
    m_editing->assetTrash = trash.take_value();
    auto catalog = AssetCatalog::load(files, m_project->content_directory());
    if (!catalog.has_value())
    {
        return Result<void>::failure(*catalog.try_error());
    }
    try
    {
        std::vector<EditorMaterialChoice> materials;
        materials.reserve(catalog.try_value()->materials().size());
        for (const auto &material : catalog.try_value()->materials())
        {
            materials.push_back({material.assetId, material.source.stem()});
        }
        std::ranges::sort(materials, {}, &EditorMaterialChoice::name);
        const auto modelEntries = catalog.try_value()->models();
        std::vector<ModelAsset> models(modelEntries.begin(), modelEntries.end());
        m_editing->materials = std::move(materials);
        const auto content = std::ranges::find_if(m_editing->assetFolders, [&](const EditorAssetFolder &a_folder)
        {
            return a_folder.path.utf8() == m_project->content_directory().utf8();
        });
        m_editing->scriptReferences = content == m_editing->assetFolders.end()
            ? std::vector<EditorScriptReferenceChoice>{}
            : collect_script_reference_choices(files, *content, *catalog.try_value());
        m_editing->dataTables.assign(catalog.try_value()->tables().begin(), catalog.try_value()->tables().end());
        const auto audioClips = catalog.try_value()->audio_clips();
        m_editing->audioClips.assign(audioClips.begin(), audioClips.end());
        const auto textures = catalog.try_value()->textures();
        m_editing->textures.assign(textures.begin(), textures.end());
        const auto materialAssets = catalog.try_value()->materials();
        m_editing->materialAssets.assign(materialAssets.begin(), materialAssets.end());
        m_editing->models = std::move(models);
        m_editing->needsRenderAssetRefresh |= m_editing->assetCatalog != nullptr;
        m_editing->previewAudio.reset();
        m_editing->assetCatalog = std::make_unique<AssetCatalog>(catalog.take_value());
        // 画像の再取り込みで永続 ID が同じ場合も、新しい Catalog 世代から読み直す
        m_editing->skyboxTextureId.clear();
        m_editing->skyboxTexture.reset();
        m_editing->skyboxDiffuseIbl.reset();
        m_editing->hasCheckedSkyboxDiffuseIbl = false;
        m_editing->skyboxSpecularIbl.reset();
        m_editing->hasCheckedSkyboxSpecularIbl = false;
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorAssets.choices"});
    }
}

/// @brief 表示中の Snapshot に必要な描画資源だけを Editor の Renderer へ公開する
Result<void> EditorHost::refresh_render_assets(std::span<const RenderObjectData> a_objects,
                                               const SceneEffectReferences &a_effects,
                                               std::span<const RenderDecalData> a_decals)
{
    auto &editing = *m_editing;
    if (!editing.assetCatalog)
    {
        return Result<void>::success();
    }
    if (!editing.needsRenderAssetRefresh &&
        std::ranges::all_of(a_decals, [&](const auto &a_decal)
                            { return editing.requestedRenderAssets.materials.contains(a_decal.materialId); }) &&
        std::ranges::all_of(a_effects.models, [&](auto a_id) { return editing.requestedRenderAssets.meshes.contains(a_id); }) &&
        std::ranges::all_of(a_effects.materials, [&](auto a_id) { return editing.requestedRenderAssets.materials.contains(a_id); }) &&
        std::ranges::equal(a_effects.textures, editing.requestedRenderAssets.effectTextures) &&
        std::ranges::all_of(a_objects, [&](const auto &a_object) { return editing.requestedRenderAssets.contains(a_object); }))
    {
        return Result<void>::success();
    }
    editing.needsRenderAssetRefresh = false;
    try
    {
        editing.requestedRenderAssets = requested_asset_ids(a_objects, a_decals, a_effects);
        auto cache = editing.textureCache;
        auto decoded = load_project_assets(*m_windows.file_system(), *editing.assetCatalog, &cache, {}, a_objects,
                                           a_effects, a_decals);
        if (!decoded.has_value())
        {
            return Result<void>::failure(*decoded.try_error());
        }
        auto ids = render_asset_ids(*decoded.try_value());
        auto bounds = collect_scene_view_bounds(decoded.try_value()->meshes);
        auto updated = m_sceneRenderer->set_assets(decoded.try_value()->meshes, decoded.try_value()->materials);
        if (!updated.has_value())
        {
            return updated;
        }
        editing.registeredRenderAssets = std::move(ids);
        editing.textureCache = std::move(cache);
        editing.meshBounds = std::move(bounds);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorAssets.render_allocation"});
    }
}

Result<void> EditorHost::confirm_script_removal()
{
    if (!can_edit_script_sources() || !m_editing->scriptRemoval || m_editing->isScriptUsagePreview)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.removal_busy"});
    }
    auto &editing = *m_editing;
    auto &application = *editing.application;
    auto &files = *m_windows.file_system();
    auto &removal = *editing.scriptRemoval;
    if (removal.requiresSceneSave)
    {
        auto saved = save_editor_scene(false);
        if (!saved.has_value())
        {
            return Result<void>::failure(*saved.try_error());
        }
        if (!*saved.try_value())
        {
            return Result<void>::success();
        }
        // 保存で参照先が変わるため、更新済みの影響範囲を表示して別の確定を待つ
        auto checked = inspect_script_removal(files, *m_project, application.document(), removal.typeId);
        if (!checked.has_value())
        {
            editing.scriptRemoval.reset();
            return Result<void>::failure(*checked.try_error());
        }
        editing.scriptRemoval = checked.take_value();
        return Result<void>::success();
    }

    auto observed = observe_git_head();
    if ((!observed.has_value() && (editing.gitHead || observed.try_error()->operation == "EditorGit.index_locked")) ||
        editing.isGitReloadPending)
    {
        editing.scriptRemoval.reset();
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.project_changed"});
    }
    // Scene の準備が失敗した場合も File と編集正本を削除前に戻せるよう、公開の一部として再読込する
    const auto reload = [&]() -> Result<void>
    { return removal.activeScene ? application.open_scene(files, *removal.activeScene) : Result<void>::success(); };
    auto executed = execute_script_removal(files, *m_project, application.document(), removal, reload);
    if (!executed.has_value())
    {
        editing.scriptRemoval.reset();
        editing.needsAssetRefresh = true;
        return executed;
    }
    application.forget_script_history(removal.typeId);
    editing.scriptRemoval.reset();
    editing.ui->reset();
    editing.needsAssetRefresh = true;
    editing.play.reset();
    editing.playScene.reset();
    editing.playObjectIndices.clear();
    editing.appliedViewTick.reset();
    editing.isGameBuildRequired = true;
    editing.notice =
        editor_text(editing.language, "Script removed from project", "プロジェクトからスクリプトを削除しました");
    // 削除は完了済み。再 Build の開始に失敗した場合も新しい Source を保持し、その失敗を表示する
    return build_scripts();
}

Result<void> EditorHost::request_script_creation(std::string_view a_name)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.create_script.owner"});
    }
    if (!can_edit_script_sources() || !m_windows.file_system())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.create_script.busy"});
    }
    // 作成の確定と構成生成を分け、生成失敗後も保存した Source から再試行できるようにする
    auto notice = std::string(editor_text(m_editing->language, "Created Source/", "作成: Source/")) +
                  std::string(a_name) +
                  editor_text(m_editing->language, ".h and .cpp - Build Scripts required",
                              ".h と .cpp。スクリプトのビルドが必要です。");
    auto created = create_script_source(*m_windows.file_system(), *m_project, a_name);
    if (!created.has_value())
    {
        return Result<void>::failure(*created.try_error());
    }
    m_editing->needsAssetRefresh = true;
    // 新しい型を含まない DLL の Metadata を Inspector に再利用しない
    m_editing->play.reset();
    m_editing->playScene.reset();
    m_editing->playObjectIndices.clear();
    m_editing->appliedViewTick.reset();
    m_editing->isGameBuildRequired = true;
    m_editing->error.clear();
    m_editing->notice = std::move(notice);
    if (!m_gameBuildService)
    {
        m_editing->error = editor_text(m_editing->language, "Script saved. CMake configuration unavailable",
                                       "スクリプトを保存しました。CMake の構成は利用できません。");
        return Result<void>::success();
    }
    // Script 用 Workspace を再生成し、Inspector へ型を反映する DLL Build は既存操作へ委ねる
    auto configured = prepare_script_workspace();
    if (!configured.has_value())
        m_editing->error =
            std::string(editor_text(m_editing->language, "Script saved. CMake configuration could not start: ",
                                    "スクリプトを保存しました。CMake の構成を開始できませんでした: ")) +
            configured.try_error()->operation;
    return Result<void>::success();
}

Result<void> EditorHost::prepare_script_workspace()
{
    if (!m_gameBuildService || !m_project || !m_project->descriptor().gameTarget)
    {
        return Result<void>::success();
    }
    auto target = current_native_game_build_target();
    if (!target.has_value())
    {
        return Result<void>::failure(*target.try_error());
    }
    target.try_value()->configuration = m_editing->gameConfiguration;
    return m_gameBuildService->start(*m_project, *target.try_value(), GameBuildPurpose::IdeProject);
}

Result<void> EditorHost::request_game_configuration(GameBuildConfiguration a_configuration)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.game_configuration.owner"});
    }
    if (game_build_configuration_name(a_configuration).empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.game_configuration"});
    }
    if (!can_select_game_configuration())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.game_configuration.busy"});
    }
    if (a_configuration == m_editing->gameConfiguration)
    {
        return Result<void>::success();
    }
    // 保存成功を先に確認し、File 失敗では選択済み DLL と型情報をそのまま使える状態を維持する
    auto saved = save_editor_game_configuration(*m_windows.file_system(), *m_project, a_configuration);
    if (!saved.has_value())
    {
        return saved;
    }
    m_editing->gameConfiguration = a_configuration;
    m_editing->error.clear();
    m_editing->ui->reset();
    // 他構成の Metadata / DLL を再利用せず、未 Build ではその構成の Build Scripts を案内する
    auto prepared = prepare_play();
    if (prepared.has_value())
    {
        prepared = m_editing->play->describe();
    }
    if (!prepared.has_value())
        m_editing->notice =
            std::string(editor_text(m_editing->language, "Game: ", "ゲーム構成: ")) +
            std::string(game_build_configuration_name(a_configuration)) +
            editor_text(m_editing->language, " - Build Scripts required", "。スクリプトのビルドが必要です。");
    else
        m_editing->notice = std::string(editor_text(m_editing->language, "Game: ", "ゲーム構成: ")) +
                            std::string(game_build_configuration_name(a_configuration));
    return Result<void>::success();
}

Result<void> EditorHost::start_play()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.play.owner_thread"});
    }
    if (m_isClosed || m_isInitializing || !m_editing || !m_editing->window || !m_editing->application ||
        m_editing->pendingChange || m_pendingProject || m_editing->isGitReloadPending ||
        (m_editing->scripts && m_editing->scripts->status().isBusy))
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.unavailable"});
    if (m_gameBuildService)
    {
        const auto state = m_gameBuildService->status().state;
        if (state == GameBuildState::Configuring || state == GameBuildState::Building ||
            m_gameBuildService->status().isApplicationRunning)
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.busy"});
    }
    auto prepared = prepare_play();
    if (!prepared.has_value())
    {
        return prepared;
    }
    const auto &scene = m_editing->application->document().scene();
    auto candidate = scene.descriptor();
    const auto parents = scene.parents();
    std::vector<std::optional<std::size_t>> playParents(parents.begin(), parents.end());
    m_editing->gameDisplay.scriptRevision = 0;
    m_editing->lastPlayDisplay = m_editing->displayBeforePlay = m_editing->gameDisplay.active;
    auto started = m_editing->play->start(scene, m_editing->gameDisplay.active, hardware_status());
    if (started.has_value())
    {
        m_editing->playScene = std::move(candidate);
        m_editing->playParents = std::move(playParents);
        m_editing->error.clear();
        m_editing->ui->reset();
    }
    return started;
}

Result<void> EditorHost::stop_play()
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.play.owner_thread"});
    }
    return m_editing && m_editing->play ? m_editing->play->stop() : Result<void>::success();
}

PlayState EditorHost::play_state() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->play ? m_editing->play->state()
                                                                                   : PlayState::Idle;
}

const PlayViewSnapshot *EditorHost::play_view_snapshot() const noexcept
{
    return std::this_thread::get_id() == m_ownerId && m_editing && m_editing->play ? m_editing->play->view_snapshot()
                                                                                   : nullptr;
}

Result<void> EditorHost::request_play_transform(std::string_view a_objectId, const math::floatTransform &a_transform)
{
    if (std::this_thread::get_id() != m_ownerId)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorHost.play.owner_thread"});
    }
    if (!m_editing || !m_editing->play || m_isClosed)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.not_running"});
    }
    auto requested = m_editing->play->set_transform(a_objectId, a_transform);
    return requested.has_value() ? Result<void>::success() : Result<void>::failure(*requested.try_error());
}

Result<void> EditorHost::prepare_play()
{
    if (!m_editing)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.document"});
    }
    if (!m_editing->application || m_editing->isGitReloadPending || needs_git_script_build())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorGit.build_scripts_required"});
    }
    if (m_editing->play)
    {
        const auto state = m_editing->play->state();
        if (state == PlayState::Describing || state == PlayState::Starting || state == PlayState::Running ||
            state == PlayState::Stopping || state == PlayState::WaitingForDebugger)
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.busy"});
    }
    // 検証失敗で以前の DLL / Metadata を再利用しない。稼働している子は上の判定で保全する
    m_editing->play.reset();
    m_editing->playScene.reset();
    m_editing->playObjectIndices.clear();
    m_editing->appliedViewTick.reset();
    m_editing->isGameBuildRequired = true;
    auto *files = m_windows.file_system();
    if (!files)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.file_system"});
    }
    try
    {
        auto config = resolve_editor_play_config(*files, m_project ? &*m_project : nullptr, m_playExecutable,
                                                 m_scriptModule, m_editing->gameConfiguration);
        if (!config.has_value())
        {
            return Result<void>::failure(*config.try_error());
        }
        auto created = PlayClient::create(config.take_value());
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_editing->play = created.take_value();
        m_editing->isGameBuildRequired = false;
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorHost.play.prepare_exception"});
    }
}

void EditorHost::poll_play()
{
    if (!m_editing || !m_editing->play)
    {
        return;
    }
    auto &editing = *m_editing;
    auto &play = *editing.play;
    auto polled = play.poll();
    if (!polled.has_value())
    {
        editing.error = polled.try_error()->operation;
    }
    if (play.state() == PlayState::Failed)
    {
        editing.error = std::string(play.error());
    }
    // 確認応答だけを Play の表示値へ反映し、保存・Undo の正本へ流入させない
    for (const auto &ack : play.take_acknowledgements())
    {
        if (!ack.isAccepted)
        {
            editing.error = ack.error;
            continue;
        }
        if (!editing.playScene)
        {
            continue;
        }
        for (auto &object : editing.playScene->objects)
            if (object.objectId == ack.objectId)
                for (auto &script : object.scripts)
                    if (script.instanceId == ack.scriptInstanceId)
                    {
                        const auto found =
                            std::find_if(script.properties.begin(), script.properties.end(), [&](const auto &a_value)
                                         { return a_value.propertyId == ack.value.propertyId; });
                        if (found == script.properties.end())
                        {
                            script.properties.push_back(ack.value);
                        }
                        else
                        {
                            *found = ack.value;
                        }
                    }
    }
    for (const auto &ack : play.take_transform_acknowledgements())
        if (!ack.isAccepted)
        {
            editing.error = ack.error;
        }
    // Pose の表示値を実行側から更新する。SceneDocument / Preview World / 保存 Data は変更しない
    if (const auto *view = play.view_snapshot(); view && editing.playScene && editing.appliedViewTick != view->tick)
    {
        if (editing.playObjectIndices.empty())
        {
            const auto &objects = editing.playScene->objects;
            editing.playObjectIndices.reserve(objects.size());
            for (std::size_t index = 0; index < objects.size(); ++index)
            {
                editing.playObjectIndices.emplace(objects[index].objectId, index);
            }
        }
        for (const auto &pose : view->transforms)
            if (const auto found = editing.playObjectIndices.find(pose.objectId);
                found != editing.playObjectIndices.end())
                editing.playScene->objects[found->second].transform = pose.transform;
        editing.playHardware.update_audio(view->hasAudioOutput);
        if (view->displayRevision > editing.gameDisplay.scriptRevision)
        {
            editing.gameDisplay = {view->display, view->display, view->displayRevision};
            editing.lastPlayDisplay = view->display;
        }
        editing.appliedViewTick = view->tick;
    }
    if ((play.state() == PlayState::Stopped || play.state() == PlayState::Failed) && editing.playScene)
    {
        editing.needsRenderAssetRefresh = true;
        editing.playScene.reset();
        editing.playObjectIndices.clear();
        editing.appliedViewTick.reset();
        editing.playHardware = HardwareManager{};
        if (editing.gameDisplay.scriptRevision)
        {
            editing.gameDisplay = {editing.displayBeforePlay, editing.displayBeforePlay};
        }
        // Play 中の Widget の Draft を次の編集 / 再 Play へ持ち越さない
        editing.ui->reset();
    }
}

/// @brief UI の所有値要求を Main 上で順に処理し、回復可能な操作失敗は通知に留める
Result<void> EditorHost::apply_editor_actions(std::optional<ScenePickRequest> &a_scenePick)
{
    if (!m_editing)
    {
        return Result<void>::success();
    }
    auto &editing = *m_editing;
    auto *app = editing.application.get();
    for (auto &action : editing.actions)
    {
        const bool isRemovalResponse = action.kind == EditorActionKind::ConfirmScriptRemoval ||
                                       action.kind == EditorActionKind::CancelScriptRemoval;
        const bool isConfirmation = action.kind == EditorActionKind::ConfirmSaveChanges ||
                                    action.kind == EditorActionKind::ConfirmDiscardChanges ||
                                    action.kind == EditorActionKind::CancelDocumentChange;
        // 同じ Frame で先に採用した切替要求を、後続の編集要求で変更しない
        if (editing.isGitReloadPending || ((editing.pendingChange || m_pendingProject) && !isConfirmation))
        {
            continue;
        }
        if (editing.scriptRemoval && !isRemovalResponse)
        {
            continue;
        }
        // 次の操作へ移ったら古い保存通知を消し、現在の Dirty 表示へ戻す
        editing.notice.clear();
        auto result = [&]() -> Result<void>
        {
            // 未選択画面でも文書に依存しない操作は受け付ける
            if (!app && action.kind != EditorActionKind::OpenProject && action.kind != EditorActionKind::Exit &&
                action.kind != EditorActionKind::ToggleDiagnostics && action.kind != EditorActionKind::SetLanguage)
                return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.action.no_project"});
            const bool isPlaying = editing.play && (editing.play->state() == PlayState::Starting ||
                                                    editing.play->state() == PlayState::Running ||
                                                    editing.play->state() == PlayState::Stopping ||
                                                    editing.play->state() == PlayState::WaitingForDebugger);
            // Play は起動時の Snapshot を所有する。実行中の通常編集を混ぜない
            if (isPlaying && action.kind != EditorActionKind::Stop &&
                action.kind != EditorActionKind::SetPlayTransform &&
                action.kind != EditorActionKind::SetSceneViewCamera &&
                action.kind != EditorActionKind::SetScriptProperty && action.kind != EditorActionKind::SelectObject &&
                action.kind != EditorActionKind::PickSceneObject &&
                action.kind != EditorActionKind::ToggleDiagnostics && action.kind != EditorActionKind::Exit &&
                action.kind != EditorActionKind::OpenIde && action.kind != EditorActionKind::OpenScriptSource &&
                action.kind != EditorActionKind::CancelScriptOperation &&
                action.kind != EditorActionKind::RefreshAssets && action.kind != EditorActionKind::SetLanguage &&
                !isConfirmation)
                return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.edit_locked"});
            switch (action.kind)
            {
            case EditorActionKind::RefreshAssets:
                editing.needsAssetRefresh = true;
                return Result<void>::success();
            case EditorActionKind::ImportPanoramaCubemap:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.import_busy"});
                }
                auto id = create_windows_uuid();
                if (!id.has_value())
                {
                    return Result<void>::failure(*id.try_error());
                }
                auto imported = import_panorama_cubemap(*m_windows.file_system(), m_project->content_directory(),
                                                        action.assetPath, *id.try_value());
                if (!imported.has_value())
                {
                    return Result<void>::failure(*imported.try_error());
                }
                editing.needsAssetRefresh = true;
                editing.notice = editor_text(editing.language, "Cubemap imported.", "Cubemapを取り込みました。");
                return Result<void>::success();
            }
            case EditorActionKind::SetSceneSkybox:
            {
                std::shared_ptr<const TextureResource> texture;
                std::optional<diffuseIblCoefficients> diffuseIbl;
                std::shared_ptr<const TextureResource> specularIbl;
                if (action.skybox)
                {
                    if (!editing.assetCatalog)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.catalog_unavailable"});
                    }
                    if (editing.skyboxTexture && editing.skyboxTextureId == action.skybox->textureAssetId)
                    {
                        texture = editing.skyboxTexture;
                    }
                    else
                    {
                        auto loaded = load_project_skybox(*m_windows.file_system(), *editing.assetCatalog,
                                                          action.skybox->textureAssetId);
                        if (!loaded.has_value())
                        {
                            return Result<void>::failure(*loaded.try_error());
                        }
                        texture = loaded.take_value();
                    }
                    if (texture == editing.skyboxTexture)
                    {
                        diffuseIbl = editing.skyboxDiffuseIbl;
                        specularIbl = editing.skyboxSpecularIbl;
                    }
                    if (action.skybox->isDiffuseIblEnabled && !diffuseIbl)
                    {
                        auto coefficients = project_diffuse_ibl(texture->data);
                        if (!coefficients.has_value())
                        {
                            return Result<void>::failure(*coefficients.try_error());
                        }
                        diffuseIbl = coefficients.take_value();
                    }
                    if (action.skybox->isSpecularIblEnabled && !specularIbl)
                    {
                        auto filtered = make_specular_ibl_preview(*texture);
                        if (!filtered.has_value())
                        {
                            return Result<void>::failure(*filtered.try_error());
                        }
                        specularIbl = filtered.take_value();
                    }
                }
                auto applied = app->set_skybox(action.skybox);
                if (applied.has_value())
                {
                    editing.skyboxTextureId = action.skybox ? action.skybox->textureAssetId : std::string{};
                    editing.skyboxTexture = std::move(texture);
                    editing.skyboxDiffuseIbl = std::move(diffuseIbl);
                    editing.hasCheckedSkyboxDiffuseIbl = editing.skyboxDiffuseIbl.has_value();
                    editing.skyboxSpecularIbl = std::move(specularIbl);
                    editing.hasCheckedSkyboxSpecularIbl = editing.skyboxSpecularIbl != nullptr;
                }
                return applied;
            }
            case EditorActionKind::ImportTexture:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.import_busy"});
                }
                auto id = create_windows_uuid();
                if (!id.has_value())
                {
                    return Result<void>::failure(*id.try_error());
                }
                auto imported = import_texture(*m_windows.file_system(), m_project->content_directory(),
                                               action.assetPath, *id.try_value(), action.textureColorSpace);
                if (!imported.has_value())
                {
                    return Result<void>::failure(*imported.try_error());
                }
                if (imported.try_value()->colorSpace != action.textureColorSpace)
                {
                    auto changed = set_texture_color_space(*m_windows.file_system(), m_project->content_directory(),
                                                           action.assetPath, action.textureColorSpace);
                    if (!changed.has_value())
                    {
                        return changed;
                    }
                }
                editing.needsAssetRefresh = true;
                editing.notice = editor_text(editing.language, "Texture settings saved.", "テクスチャ設定を保存しました。");
                return Result<void>::success();
            }
            case EditorActionKind::ImportDataTable:
                return import_table_csv(action.assetPath, action.tableNamesAssetId);
            case EditorActionKind::ImportAudio:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.import_busy"});
                }
                auto id = create_windows_uuid();
                if (!id.has_value())
                {
                    return Result<void>::failure(*id.try_error());
                }
                auto imported = import_audio(*m_windows.file_system(), m_project->content_directory(),
                                             action.assetPath, *id.try_value());
                if (!imported.has_value())
                {
                    if (imported.try_error()->operation.starts_with("Audio.wave.over_16_MiB"))
                    {
                        auto error = *imported.try_error();
                        error.operation = editor_text(editing.language,
                            "Warning: WAV is limited to 16 MiB. Convert long audio to Ogg Vorbis. ",
                            "警告　16 MiBを超えるWAVは再生できません。長い音源はOgg Vorbisに変換してください。") +
                            error.operation;
                        return Result<void>::failure(std::move(error));
                    }
                    return Result<void>::failure(*imported.try_error());
                }
                editing.needsAssetRefresh = true;
                editing.notice = editor_text(editing.language, "Audio clip imported.", "音源をインポートしました。");
                return Result<void>::success();
            }
            case EditorActionKind::SetAudioLoop:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.audio_clip_busy"});
                }
                const auto clip = std::ranges::find_if(editing.audioClips, [&](const AudioAsset &a_clip)
                {
                    return a_clip.definition.utf8() == action.assetPath.utf8();
                });
                if (clip == editing.audioClips.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.audio_clip_missing"});
                }
                auto updated = set_audio_loop(*m_windows.file_system(), *clip, action.loopStartFrame,
                                               action.loopEndFrame);
                if (!updated.has_value())
                {
                    return Result<void>::failure(*updated.try_error());
                }
                editing.needsAssetRefresh = true;
                editing.notice = editor_text(editing.language, "Audio loop saved.", "ループ範囲を保存しました。");
                return Result<void>::success();
            }
            case EditorActionKind::LoadAnimationRetarget:
            case EditorActionKind::SaveAnimationRetarget:
            {
                if (!m_project || !can_open_project() || !editing.assetCatalog || !action.retarget)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.retarget_busy"});
                }
                const auto target = std::ranges::find_if(editing.models, [&](const ModelAsset &a_model)
                {
                    return a_model.source.utf8() == action.assetPath.utf8();
                });
                if (target == editing.models.end() || !target->isSkinned)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.retarget_target"});
                }
                auto &files = *m_windows.file_system();
                if (action.kind == EditorActionKind::SaveAnimationRetarget)
                {
                    auto saved = save_animation_retarget(files, *editing.assetCatalog, *target, *action.retarget);
                    if (!saved.has_value())
                    {
                        return saved;
                    }
                    editing.needsAssetRefresh = true;
                    editing.notice = editor_text(editing.language, "Retargeted clips saved.", "変換したクリップを保存しました。");
                    return Result<void>::success();
                }
                // 同じ転送元を選び直した場合のみ、再取り込み用の手動設定を復元する
                auto loaded = load_animation_retarget(files, *target);
                if (!loaded.has_value())
                {
                    return Result<void>::failure(*loaded.try_error());
                }
                auto data = std::make_shared<EditorRetargetData>();
                data->targetId = target->assetId;
                data->profile = *action.retarget;
                if (*loaded.try_value() && (*loaded.try_value())->sourceModel == data->profile.sourceModel)
                {
                    data->profile = std::move(**loaded.try_value());
                }
                auto source = editing.assetCatalog->model(data->profile.sourceModel);
                if (!source.has_value())
                {
                    return Result<void>::failure(*source.try_error());
                }
                auto model = read_model_asset(files, (*source.try_value())->source);
                if (!model.has_value())
                {
                    return Result<void>::failure(*model.try_error());
                }
                const auto &skin = model.try_value()->mesh.skin();
                if (!skin)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.retarget_source"});
                }
                for (const auto &joint : skin->joints)
                {
                    data->sourceJoints.push_back(joint.name);
                }
                editing.retarget = std::move(data);
                return Result<void>::success();
            }
            case EditorActionKind::ImportModel:
            case EditorActionKind::ReimportModelWithMaterial:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.import_busy"});
                }
                const auto materialImport = action.kind == EditorActionKind::ReimportModelWithMaterial
                    ? ObjMaterialImport::FromSource : ObjMaterialImport::KeepExisting;
                const auto extension = action.assetPath.extension();
                const auto isGlb = std::ranges::equal(extension, std::string_view(".glb"), [](char a_left, char a_right)
                {
                    return (a_left >= 'A' && a_left <= 'Z' ? a_left + ('a' - 'A') : a_left) == a_right;
                });
                const auto import = isGlb ? import_glb_model : import_obj_model;
                auto imported = import(*m_windows.file_system(), m_project->content_directory(),
                                       action.assetPath, create_windows_uuid, materialImport);
                if (!imported.has_value())
                {
                    const auto &reason = imported.try_error()->operation;
                    if (reason == "ObjImporter.source_budget" || reason == "ObjImporter.geometry_limit")
                    {
                        auto error = *imported.try_error();
                        error.operation = editor_text(editing.language,
                            "Warning: single-model import exceeds 64 MiB, 1M vertices or 1M triangles. "
                            "Try scene import to split static geometry. ",
                            "警告　単体モデルの上限は64 MiB、100万頂点、100万三角形です。"
                            "静的モデルはシーン取り込みで分割できます。") + reason;
                        return Result<void>::failure(std::move(error));
                    }
                    return Result<void>::failure(*imported.try_error());
                }
                editing.needsAssetRefresh = true;
                editing.notice = editor_text(editing.language, "Model imported.", "モデルをインポートしました。");
                return Result<void>::success();
            }
            case EditorActionKind::ImportModelScene:
            case EditorActionKind::ImportStaticFbxScene:
            case EditorActionKind::ImportFbxNodeHierarchy:
            {
                const auto &document = app->document();
                if (!m_project || !can_open_project() || document.is_prefab() || document.is_transform_editing())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.model_scene_busy"});
                }
                ModelSceneImportBudget budget;
                if (const auto available = query_windows_available_memory())
                {
                    // Assimp の作業領域や複製、Editor が保持する資産に空きを残す
                    const auto usable = static_cast<std::size_t>((std::min<std::uint64_t>)(
                        *available, (std::numeric_limits<std::size_t>::max)()));
                    budget.maxSourceBytes = (std::max)(std::size_t{1}, usable / 16);
                    budget.maxDecodedBytes = (std::max)(std::size_t{1}, usable / 8);
                    constexpr std::size_t k_geometryBytesPerPart = 1024 * 1024;
                    budget.maxParts = (std::max)(std::size_t{1}, budget.maxDecodedBytes / k_geometryBytesPerPart);
                }
                const bool preservesNodes = action.kind == EditorActionKind::ImportFbxNodeHierarchy;
                const auto animation = action.kind == EditorActionKind::ImportModelScene
                    ? FbxAnimationImport::Reject : FbxAnimationImport::Ignore;
                auto imported = import_model_scene(*m_windows.file_system(), m_project->content_directory(),
                                                   action.assetPath, create_windows_uuid, budget, animation,
                                                   preservesNodes);
                if (!imported.has_value())
                {
                    auto error = *imported.try_error();
                    if (error.operation == "SceneImporter.skinned_part_budget")
                    {
                        error.operation = editor_text(editing.language,
                            "Warning: automatic splitting of skinned meshes is unavailable. Split before importing. ",
                            "警告　スキン付きメッシュの自動分割は未対応です。事前に分割してください。") +
                            error.operation;
                        return Result<void>::failure(std::move(error));
                    }
                    if (error.operation == "SceneImporter.source_budget" ||
                        error.operation == "SceneImporter.decoded_budget" ||
                        error.operation == "SceneImporter.part_budget")
                    {
                        error.operation = editor_text(editing.language,
                            "Warning: scene import exceeds the available budget. Split the file or free memory. ",
                            "警告　シーン取り込みの予算を超えました。元ファイルを分割するか空きメモリを増やしてください。") +
                            error.operation + " (source B=" + std::to_string(budget.maxSourceBytes) +
                            ", decoded B=" + std::to_string(budget.maxDecodedBytes) +
                            ", parts=" + std::to_string(budget.maxParts) + ")";
                        return Result<void>::failure(std::move(error));
                    }
                    return Result<void>::failure(*imported.try_error());
                }
                const auto placementFailure = [&](Error a_error)
                {
                    a_error.operation = editor_text(editing.language,
                        "Scene placement was skipped. Imported assets were kept. ",
                        "シーンには配置できませんでした。取り込んだアセットは保存されています。 ") + a_error.operation;
                    return Result<void>::failure(std::move(a_error));
                };

                // Catalog と Preview への登録が通るまで Scene は変更しない
                auto refreshed = refresh_editor_assets();
                if (!refreshed.has_value())
                {
                    return placementFailure(*refreshed.try_error());
                }
                const auto &scene = *imported.try_value();
                const auto place = [&]() -> Result<bool>
                {
                    if (!preservesNodes)
                    {
                        std::vector<EditorMeshGroupPart> parts;
                        parts.reserve(scene.parts.size());
                        for (const auto &part : scene.parts)
                        {
                            parts.push_back({part.name, part.meshId});
                        }
                        return app->place_mesh_group(scene.name, parts);
                    }
                    std::vector<EditorMeshGroupNode> nodes;
                    nodes.reserve(scene.nodes.size());
                    for (const auto &node : scene.nodes)
                    {
                        auto &placedNode = nodes.emplace_back(node.name, node.parentIndex, node.localTransform);
                        placedNode.meshes.reserve(node.meshes.size());
                        for (const auto &mesh : node.meshes)
                        {
                            placedNode.meshes.push_back({mesh.meshId, mesh.modelMeshIndex});
                        }
                    }
                    return app->place_mesh_nodes(scene.name, nodes);
                };
                auto placed = place();
                if (!placed.has_value())
                {
                    return placementFailure(*placed.try_error());
                }
                editing.notice = *placed.try_value()
                    ? editor_text(editing.language, "Imported models were added to the scene.",
                                  "取り込んだモデルをシーンに配置しました。")
                    : editor_text(editing.language, "Model assets updated. Existing scene placement was kept.",
                                  "モデルを更新しました。シーンの既存配置は保持されています。");
                return Result<void>::success();
            }
            case EditorActionKind::SetModelLodLevels:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.model_lod_busy"});
                }
                auto saved = set_model_lod_levels(*m_windows.file_system(), m_project->content_directory(),
                                                  action.assetPath, action.modelLodLevels);
                if (!saved.has_value())
                {
                    return saved;
                }
                editing.needsAssetRefresh = true;
                return Result<void>::success();
            }
            case EditorActionKind::SetMaterialProperties:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.material_busy"});
                }
                auto saved = set_material_properties(*m_windows.file_system(), m_project->content_directory(),
                                                     action.assetPath, action.materialBaseColor,
                                                     action.materialMetallicRoughness, action.metallicRoughnessTexture,
                                                     &action.materialAlphaOverride, &action.materialSurface);
                if (!saved.has_value())
                {
                    return saved;
                }
                editing.needsAssetRefresh = true;
                return Result<void>::success();
            }
            case EditorActionKind::CreateEffect:
            case EditorActionKind::SaveEffect:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.effect_busy"});
                }
                auto &files = *m_windows.file_system();
                const auto &content = m_project->content_directory();
                if (action.kind == EditorActionKind::CreateEffect)
                {
                    auto created = create_editor_effect(files, content, action.assetPath);
                    if (!created.has_value())
                    {
                        return created;
                    }
                }
                else if (action.effectAsset)
                {
                    return save_editor_effect(std::move(*action.effectAsset));
                }
                editing.needsAssetRefresh = true;
                return Result<void>::success();
            }
            case EditorActionKind::AddAssetModel:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.add_model_busy"});
                }
                const auto model = std::ranges::find_if(editing.models, [&](const ModelAsset &a_model)
                    { return a_model.source.utf8() == action.assetPath.utf8(); });
                if (model == editing.models.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.model_missing"});
                }
                const std::string_view material = model->materialAssetId ? *model->materialAssetId : std::string_view{};
                auto added = app->add_mesh_object(model->source.stem(), model->assetId, material);
                return added.has_value() ? Result<void>::success() : Result<void>::failure(*added.try_error());
            }
            case EditorActionKind::SetMaterial:
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.material_busy"});
                }
                if (!action.materialAssetId.empty() &&
                    std::ranges::find(editing.materials, action.materialAssetId, &EditorMaterialChoice::assetId) ==
                        editing.materials.end())
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.material_missing"});
                return app->set_material(action.objectId, action.materialAssetId, action.isDecal);
            case EditorActionKind::SetMaterialSlot:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.material_busy"});
                }
                const auto &objects = app->document().scene().descriptor().objects;
                const auto object = std::ranges::find(objects, action.objectId, &SceneObjectDescriptor::objectId);
                if (object == objects.end() || !object->mesh)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.model_missing"});
                }
                // 再取り込みで消えた Slot も解除できるようにし、新規の差し替えだけ現行の登録を確認する
                if (!action.materialAssetId.empty())
                {
                    const auto model = std::ranges::find(editing.models, object->mesh->assetId, &ModelAsset::assetId);
                    if (model == editing.models.end() ||
                        std::ranges::find(model->materialSlots, action.materialSlotId, &ModelMaterialSlot::id) ==
                            model->materialSlots.end())
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.material_slot_missing"});
                    }
                    if (std::ranges::find(editing.materials, action.materialAssetId, &EditorMaterialChoice::assetId) ==
                        editing.materials.end())
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.material_missing"});
                    }
                }
                return app->set_material_slot(action.objectId, action.materialSlotId, action.materialAssetId);
            }
            case EditorActionKind::SetComponentValues:
            {
                if (editing.play && editing.play->state() == PlayState::Describing)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.edit_locked"});
                }
                const auto *mesh = std::get_if<SceneMeshDescriptor>(&action.componentValues);
                if (mesh && !is_builtin_mesh_id(mesh->assetId) &&
                    std::ranges::find(editing.models, mesh->assetId, &ModelAsset::assetId) == editing.models.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.model_missing"});
                }
                const auto *material = std::get_if<SceneMaterialDescriptor>(&action.componentValues);
                if (material && !material->assetId.empty() &&
                    std::ranges::find(editing.materials, material->assetId, &EditorMaterialChoice::assetId) ==
                        editing.materials.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.material_missing"});
                }
                const auto *audio = std::get_if<SceneAudioSourceDescriptor>(&action.componentValues);
                if (audio && !audio->clipAssetId.empty() &&
                    std::ranges::find(editing.audioClips, audio->clipAssetId, &AudioAsset::assetId) ==
                        editing.audioClips.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.audio_clip_missing"});
                }
                const auto *effect = std::get_if<SceneEffectDescriptor>(&action.componentValues);
                if (effect && !effect->effectAssetId.empty() &&
                    (!editing.assetCatalog || !editing.assetCatalog->effect(effect->effectAssetId).has_value()))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.effect_missing"});
                }
                if (const auto *ui = std::get_if<GameUiElement>(&action.componentValues);
                    ui && !ui->textureAssetId.empty())
                {
                    if (!editing.assetCatalog)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.ui_texture_catalog"});
                    }
                    const auto texture = editing.assetCatalog->texture(ui->textureAssetId);
                    if (!texture.has_value())
                    {
                        return Result<void>::failure(*texture.try_error());
                    }
                    if ((*texture.try_value())->isCube)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.ui_texture_not_2d"});
                    }
                }
                return app->set_component_values(action.objectId, action.componentValues);
            }
            case EditorActionKind::SetSceneAmbientLight:
            {
                if (editing.play && editing.play->state() == PlayState::Describing)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.edit_locked"});
                }
                return app->set_ambient_light(action.ambientLight);
            }
            case EditorActionKind::InspectScriptRemoval:
            {
                if (!can_edit_script_sources())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.removal_busy"});
                }
                auto removal =
                    inspect_script_removal(*m_windows.file_system(), *m_project, app->document(), action.scriptTypeId);
                if (!removal.has_value())
                {
                    return Result<void>::failure(*removal.try_error());
                }
                editing.isScriptUsagePreview = !action.isEnabled;
                editing.scriptRemoval = removal.take_value();
                return Result<void>::success();
            }
            case EditorActionKind::ConfirmScriptRemoval:
                return confirm_script_removal();
            case EditorActionKind::CancelScriptRemoval:
                editing.scriptRemoval.reset();
                return Result<void>::success();
            case EditorActionKind::OpenAssetScene:
            {
                if (!can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.open_scene_busy"});
                }
                auto allowed = begin_document_change(DocumentChangeKind::OpenScene, action.assetPath);
                if (!allowed.has_value())
                {
                    return Result<void>::failure(*allowed.try_error());
                }
                return *allowed.try_value() ? execute_document_change(DocumentChangeKind::OpenScene, &action.assetPath)
                                            : Result<void>::success();
            }
            case EditorActionKind::EditAssetFiles:
            {
                if (!app || !m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.workspace_busy"});
                }
                auto observed = observe_git_head();
                if (!observed.has_value() || editing.isGitReloadPending)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.checkout_in_progress"});
                }
                auto changed = edit_asset_workspace(*m_windows.file_system(), *m_project, app->document(),
                                                    action.assetOperation, action.assetPath, action.assetDestination);
                if (changed.has_value())
                {
                    editing.needsAssetRefresh = true;
                    editing.notice = editor_text(editing.language, "Asset files updated", "アセットのファイルを更新しました");
                }
                return changed;
            }
            case EditorActionKind::CreatePrefab:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.prefab.create_busy"});
                }
                const auto chosen = choose_scene_file(*editing.window, true, nullptr, &m_project->content_directory(),
                                                      editing.language, true);
                if (!chosen.has_value())
                {
                    return Result<void>::failure(*chosen.try_error());
                }
                if (!*chosen.try_value())
                {
                    return Result<void>::success();
                }
                const auto gitHead = observe_git_head();
                if (!gitHead.has_value() && (editing.gitHead || gitHead.try_error()->operation == "EditorGit.index_locked"))
                {
                    return Result<void>::failure(*gitHead.try_error());
                }
                if (editing.isGitReloadPending)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorGit.reload_pending"});
                }
                const auto created =
                    app->create_prefab(*m_windows.file_system(), **chosen.try_value(), action.objectId);
                if (!created.has_value())
                {
                    return Result<void>::failure(*created.try_error());
                }
                editing.notice = editor_text(editing.language, "Prefab created", "Prefab を作成しました");
                editing.needsAssetRefresh = true;
                return Result<void>::success();
            }
            case EditorActionKind::AddAssetPrefab:
            {
                if (!can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.prefab.place_busy"});
                }
                return app->place_prefab(*m_windows.file_system(), action.assetPath);
            }
            case EditorActionKind::SetLanguage:
            {
                const auto *paths = m_windows.storage_paths();
                auto *files = m_windows.file_system();
                if (!paths || !files)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.file_system"});
                }
                // 保存に成功した言語を次 Frame から使用する
                auto saved = save_editor_language(*files, paths->dataRoot, action.language);
                if (saved.has_value())
                {
                    editing.language = action.language;
                }
                return saved;
            }
            case EditorActionKind::SetGameConfiguration:
                return request_game_configuration(action.gameConfiguration);
            case EditorActionKind::SetGameViewCamera:
                return app->select_game_view_camera(action.objectId);
            case EditorActionKind::CreateScript:
                return request_script_creation(action.scriptName);
            case EditorActionKind::SetPlayTransform:
                return request_play_transform(action.objectId, action.transform);
            case EditorActionKind::SetSceneViewCamera:
            {
                auto view = math::view_from_transform(action.transform);
                if (!view.has_value())
                {
                    return Result<void>::failure(*view.try_error());
                }
                editing.sceneViewCamera = action.transform;
                return Result<void>::success();
            }
            case EditorActionKind::OpenProject:
            {
                if (!can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.project.busy"});
                }
                auto chosen = m_projectDialog
                                  ? m_projectDialog(*editing.window, m_project ? &m_project->root() : nullptr)
                                  : choose_project_folder(*editing.window, m_project ? &m_project->root() : nullptr,
                                                          editing.language);
                if (!chosen.has_value())
                {
                    return Result<void>::failure(*chosen.try_error());
                }
                if (!*chosen.try_value())
                {
                    return Result<void>::success();
                }
                auto file = find_project_file(*m_windows.file_system(), **chosen.try_value());
                return file.has_value() ? request_open_project(*file.try_value())
                                        : Result<void>::failure(*file.try_error());
            }
            case EditorActionKind::OpenIde:
                return open_ide();
            case EditorActionKind::OpenScriptSource:
                return edit_script(action.scriptTypeId);
            case EditorActionKind::BuildScripts:
                return build_scripts();
            case EditorActionKind::DebugPlay:
                if (app->document().is_prefab())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.prefab.play"});
                }
                return debug_play();
            case EditorActionKind::CancelScriptOperation:
                return cancel_script_operation();
            case EditorActionKind::SetGameBuildTarget:
            {
                if (m_gameBuildService)
                {
                    const auto &status = m_gameBuildService->status();
                    if (status.state == GameBuildState::Configuring || status.state == GameBuildState::Building ||
                        status.isApplicationRunning)
                        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.busy"});
                }
                // 設定 Draft は未選択 Architecture を保持できる。開始時に完全検証する
                editing.buildTarget = action.buildTarget;
                return Result<void>::success();
            }
            case EditorActionKind::BuildGame:
                return request_game_build(editing.buildTarget);
            case EditorActionKind::SaveGameAppSettings:
            {
                if (!m_project || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.settings_busy"});
                }
                // 読めなかった設定を既定値で上書きしない。編集中の外部変更も保護する
                auto observed = observe_git_head();
                if (!observed.has_value())
                {
                    return observed;
                }
                if (editing.isGitReloadPending || !editing.canSaveAppSettings)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.settings_not_loaded"});
                }
                auto current = load_game_app_settings(*m_windows.file_system(), *m_project);
                if (!current.has_value() || *current.try_value() != editing.appSettings)
                {
                    editing.canSaveAppSettings = false;
                    editing.previewAppRendering = false;
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.settings_changed"});
                }
                auto settings = action.appSettings;
                auto saved = save_game_app_settings(*m_windows.file_system(), *m_project, settings);
                if (!saved.has_value())
                {
                    return saved;
                }
                editing.appSettings = std::move(settings);
                editing.gameDisplay = {editing.appSettings.display, editing.appSettings.display};
                editing.isVignetteEnabled = editing.appSettings.isVignetteEnabled;
                editing.error.clear();
                editing.notice = editor_text(editing.language, "App settings saved. Build to apply them.",
                                             "アプリ設定を保存しました。次のビルドで反映します。");
                return Result<void>::success();
            }
            case EditorActionKind::CancelGameBuild:
                return cancel_game_build();
            case EditorActionKind::RunGame:
                return run_game();
            case EditorActionKind::ReloadScripts:
            case EditorActionKind::Play:
            case EditorActionKind::Stop:
            {
                if (action.kind == EditorActionKind::Play && app->document().is_prefab())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.prefab.play"});
                }
                auto requested = [&]() -> Result<void>
                {
                    if (action.kind == EditorActionKind::Stop)
                    {
                        if (editing.scripts &&
                            (editing.scripts->status().isBusy || (editing.play && editing.play->is_debugging())))
                        {
                            auto cancelled = editing.scripts->cancel();
                            if (!cancelled.has_value())
                            {
                                return cancelled;
                            }
                        }
                        return editing.play ? editing.play->stop() : Result<void>::success();
                    }
                    if (editing.scripts && editing.scripts->status().isBusy)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.ide.busy"});
                    }
                    if (m_gameBuildService)
                    {
                        const auto state = m_gameBuildService->status().state;
                        if (state == GameBuildState::Configuring || state == GameBuildState::Building)
                        {
                            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.build.busy"});
                        }
                    }
                    if (action.kind == EditorActionKind::ReloadScripts)
                    {
                        // Reload の直前も成果物を再検証し、古い Hash / Path を再利用しない
                        auto prepared = prepare_play();
                        if (!prepared.has_value())
                        {
                            return prepared;
                        }
                        return editing.play->describe();
                    }
                    return start_play();
                }();
                if (!requested.has_value())
                {
                    auto error = *requested.try_error();
                    // ゲーム DLL・子 Process の Fatal は Editor 自体の Fatal にしない
                    error.category = ErrorCategory::PlatformFailure;
                    return Result<void>::failure(std::move(error));
                }
                return requested;
            }
            case EditorActionKind::ResetScriptValues:
            case EditorActionKind::PasteScriptValues:
            {
                if (!editing.play)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.script.types"});
                }
                if (editing.play->state() == PlayState::Describing)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.edit_locked"});
                }
                const auto &types = editing.play->types();
                const auto type = std::ranges::find(types, action.scriptTypeId, &ScriptTypeDescriptor::typeId);
                if (type == types.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.script.type"});
                }
                const auto &objects = app->document().scene().descriptor().objects;
                const auto reference_error = [&](ScriptPropertyKind a_kind, std::string_view a_id,
                                                 ScriptAssetKind a_assetKind) -> const char *
                {
                    if (a_id.empty())
                    {
                        return nullptr;
                    }
                    if (a_kind == ScriptPropertyKind::Object)
                    {
                        return std::ranges::find(objects, a_id, &SceneObjectDescriptor::objectId) == objects.end()
                            ? "EditorHost.script.object_ref" : nullptr;
                    }
                    if (a_kind == ScriptPropertyKind::Asset || a_kind == ScriptPropertyKind::Scene ||
                        a_kind == ScriptPropertyKind::Prefab)
                    {
                        const bool isBuiltin = a_kind == ScriptPropertyKind::Asset && is_builtin_mesh_id(a_id) &&
                            (a_assetKind == ScriptAssetKind::Any || a_assetKind == ScriptAssetKind::Model);
                        const bool found = std::ranges::any_of(editing.scriptReferences, [&](const auto &a_ref)
                        {
                            return a_kind == a_ref.kind && a_id == a_ref.id &&
                                   (a_assetKind == ScriptAssetKind::Any || a_assetKind == a_ref.assetKind);
                        });
                        if (!isBuiltin && !found)
                        {
                            return "EditorHost.script.asset_ref";
                        }
                    }
                    return nullptr;
                };
                if (action.kind == EditorActionKind::ResetScriptValues)
                {
                    for (const auto &property : type->properties)
                    {
                        const auto *error = reference_error(property.kind, property.defaultText, property.assetKind);
                        if (property.can_edit() && error)
                        {
                            return Result<void>::failure({ErrorCategory::InvalidArgument, error});
                        }
                    }
                    return app->set_script_values(action.objectId, action.scriptInstanceId, *type, std::nullopt);
                }
                for (const auto &value : action.scriptValues)
                {
                    const auto *metadata = type->find_property(value.propertyId);
                    const auto assetKind = metadata ? metadata->assetKind : ScriptAssetKind::Any;
                    if (const auto *error = reference_error(value.kind, value.text, assetKind))
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, error});
                    }
                }
                return app->set_script_values(action.objectId, action.scriptInstanceId, *type,
                                              std::span<const ScriptPropertyValue>(action.scriptValues));
            }
            case EditorActionKind::AddScript:
            case EditorActionKind::RemoveScript:
            case EditorActionKind::MoveScriptUp:
            case EditorActionKind::MoveScriptDown:
            case EditorActionKind::SetScriptEnabled:
            case EditorActionKind::SetScriptProperty:
            {
                if (isPlaying)
                {
                    auto requested =
                        editing.play->set_property(action.objectId, action.scriptInstanceId, action.property);
                    if (!requested.has_value())
                    {
                        auto error = *requested.try_error();
                        error.category = ErrorCategory::PlatformFailure;
                        return Result<void>::failure(std::move(error));
                    }
                    return Result<void>::success();
                }
                const auto &objects = app->document().scene().descriptor().objects;
                const auto object = std::find_if(objects.begin(), objects.end(), [&](const auto &a_object)
                                                 { return a_object.objectId == action.objectId; });
                if (object == objects.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.script.object"});
                }
                auto scripts = object->scripts;
                if (action.kind == EditorActionKind::AddScript)
                {
                    if (!editing.play)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.script.types"});
                    }
                    const auto &types = editing.play->types();
                    const auto type = std::find_if(types.begin(), types.end(), [&](const auto &a_type)
                                                   { return a_type.typeId == action.scriptTypeId; });
                    if (type == types.end())
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.script.type"});
                    }
                    auto id = create_windows_uuid();
                    if (!id.has_value())
                    {
                        return Result<void>::failure(*id.try_error());
                    }
                    ScriptDescriptor script;
                    script.instanceId = id.take_value();
                    script.typeId = type->typeId;
                    script.schemaVersion = type->schemaVersion;
                    for (const auto &property : type->properties)
                    {
                        if (property.access.isPersistent)
                        {
                            script.properties.push_back(property.default_value());
                        }
                    }
                    scripts.push_back(std::move(script));
                }
                else
                {
                    const auto script = std::find_if(scripts.begin(), scripts.end(), [&](const auto &a_script)
                                                     { return a_script.instanceId == action.scriptInstanceId; });
                    if (script == scripts.end())
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.script.instance"});
                    }
                    if (action.kind == EditorActionKind::RemoveScript)
                    {
                        scripts.erase(script);
                    }
                    else if (action.kind == EditorActionKind::MoveScriptUp ||
                             action.kind == EditorActionKind::MoveScriptDown)
                    {
                        const bool isMovingUp = action.kind == EditorActionKind::MoveScriptUp;
                        if ((isMovingUp && script == scripts.begin()) || (!isMovingUp && script + 1 == scripts.end()))
                        {
                            return Result<void>::success();
                        }
                        // 設定と Instance ID を保持したまま実行順だけを変更する
                        std::iter_swap(script, isMovingUp ? script - 1 : script + 1);
                    }
                    else if (action.kind == EditorActionKind::SetScriptEnabled)
                    {
                        script->isEnabled = action.isEnabled;
                    }
                    else
                    {
                        if (!editing.play)
                        {
                            return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.script.types"});
                        }
                        const auto &types = editing.play->types();
                        const auto type =
                            std::find_if(types.begin(), types.end(),
                                         [&](const auto &a_type) { return a_type.typeId == script->typeId; });
                        if (type == types.end())
                        {
                            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.script.type"});
                        }
                        auto edited = apply_script_property_edit(*script, *type, action.property);
                        if (!edited.has_value())
                        {
                            return edited;
                        }
                    }
                }
                return app->set_scripts(action.objectId, std::move(scripts));
            }
            case EditorActionKind::NewScene:
            case EditorActionKind::OpenScene:
            case EditorActionKind::Exit:
            {
                std::optional<Path> file;
                if (action.kind == EditorActionKind::OpenScene)
                {
                    auto chosen =
                        choose_scene_file(*editing.window, false, app->document().file(),
                                          m_project ? &m_project->content_directory() : nullptr, editing.language);
                    if (!chosen.has_value())
                    {
                        return Result<void>::failure(*chosen.try_error());
                    }
                    file = chosen.take_value();
                    if (!file)
                    {
                        return Result<void>::success();
                    }
                }
                const auto kind = action.kind == EditorActionKind::NewScene    ? DocumentChangeKind::NewScene
                                  : action.kind == EditorActionKind::OpenScene ? DocumentChangeKind::OpenScene
                                                                               : DocumentChangeKind::Exit;
                auto confirmed = begin_document_change(kind, file);
                if (!confirmed.has_value())
                {
                    return Result<void>::failure(*confirmed.try_error());
                }
                if (!*confirmed.try_value())
                {
                    return Result<void>::success();
                }
                return execute_document_change(kind, file ? &*file : nullptr);
            }
            case EditorActionKind::ConfirmSaveChanges:
            case EditorActionKind::ConfirmDiscardChanges:
            case EditorActionKind::CancelDocumentChange:
            {
                if (!editing.pendingChange)
                {
                    return Result<void>::success();
                }
                if (editing.pendingChange->kind == DocumentChangeKind::OpenProject)
                    return confirm_open_project(
                        action.kind == EditorActionKind::ConfirmSaveChanges      ? ProjectOpenSaveChoice::Save
                        : action.kind == EditorActionKind::ConfirmDiscardChanges ? ProjectOpenSaveChoice::Discard
                                                                                 : ProjectOpenSaveChoice::Cancel);
                if (editing.pendingChange->kind == DocumentChangeKind::BuildGame)
                    return confirm_game_build(
                        action.kind == EditorActionKind::ConfirmSaveChanges      ? GameBuildSaveChoice::Save
                        : action.kind == EditorActionKind::ConfirmDiscardChanges ? GameBuildSaveChoice::SavedFiles
                                                                                 : GameBuildSaveChoice::Cancel);
                // 応答を一回だけ消費する。保存取消・失敗でも古い要求を後から実行しない
                auto pending = std::move(*editing.pendingChange);
                editing.pendingChange.reset();
                // 次の Pump が直ちに Close を受けても、新しい Modal を表示できるよう応答状態を解放する
                editing.ui->reset();
                if (action.kind == EditorActionKind::CancelDocumentChange)
                {
                    return Result<void>::success();
                }
                if (action.kind == EditorActionKind::ConfirmSaveChanges)
                {
                    auto saved = save_document_changes(pending.shouldSaveProjectEdits);
                    if (!saved.has_value())
                    {
                        return Result<void>::failure(*saved.try_error());
                    }
                    if (!*saved.try_value())
                    {
                        return Result<void>::success();
                    }
                }
                return execute_document_change(pending.kind, pending.file ? &*pending.file : nullptr);
            }
            case EditorActionKind::SaveScene:
            case EditorActionKind::SaveSceneAs:
            {
                auto saved = save_editor_scene(action.kind == EditorActionKind::SaveSceneAs);
                return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
            }
            case EditorActionKind::RestoreSceneRecovery:
            case EditorActionKind::DiscardSceneRecovery:
            {
                const auto entry = std::ranges::find_if(editing.sceneRecoveries, [&](const auto &a_record)
                {
                    return a_record.first == action.recoverySlot;
                });
                if (!m_project || entry == editing.sceneRecoveries.end() || !can_open_project())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorRecovery.busy"});
                }
                auto observed = observe_git_head();
                if (!observed.has_value() || editing.isGitReloadPending)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorRecovery.git_head_changed"});
                }
                auto &files = *m_windows.file_system();
                if (action.kind == EditorActionKind::DiscardSceneRecovery)
                {
                    auto removed = remove_scene_recovery(files, *m_project, action.recoverySlot);
                    if (removed.has_value())
                    {
                        editing.sceneRecoveries.erase(entry);
                        editing.notice.clear();
                    }
                    return removed;
                }
                if (!app || (app->document().is_dirty() && app->document().revision() != 0))
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorRecovery.unsaved_document"});
                }
                std::string savedText;
                auto recovered = read_scene_recovery(
                    files, *m_project, editing.gitHead ? std::string_view(*editing.gitHead) : std::string_view{},
                    action.recoverySlot, &savedText);
                if (!recovered.has_value())
                {
                    return Result<void>::failure(*recovered.try_error());
                }
                auto restored = app->restore_scene(std::move(recovered.try_value()->first),
                                                   std::move(recovered.try_value()->second), std::move(savedText));
                if (restored.has_value())
                {
                    clear_owned_scene_recovery();
                    editing.activeRecoverySlot = std::move(action.recoverySlot);
                    editing.sceneRecoveries.erase(entry);
                    editing.sceneRecoveryRevision = app->document().revision();
                    editing.sceneViewCamera.reset();
                    editing.lastSurface.reset();
                    editing.needsRenderAssetRefresh = true;
                    editing.ui->reset();
                    editing.notice = app->document().file()
                        ? editor_text(editing.language, "Unsaved scene restored", "未保存のシーンを復旧しました")
                        : editor_text(editing.language, "Scene restored. Save it to a location you choose.",
                                      "シーンを復旧しました。保存先を選んで保存してください");
                }
                return restored;
            }
            case EditorActionKind::AddComponent:
            case EditorActionKind::RemoveComponent:
                if (editing.play && editing.play->state() == PlayState::Describing)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.play.edit_locked"});
                }
                return action.kind == EditorActionKind::AddComponent
                           ? app->add_component(action.objectId, action.component)
                           : app->remove_component(action.objectId, action.component);
            case EditorActionKind::AddCube:
            {
                auto added = app->add_cube();
                return added.has_value() ? Result<void>::success() : Result<void>::failure(*added.try_error());
            }
            case EditorActionKind::AddBuiltinMesh:
            {
                if (!is_builtin_mesh_id(action.builtinMeshId))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.primitive_id"});
                }
                auto added = app->add_mesh_object(action.objectName, action.builtinMeshId);
                return added.has_value() ? Result<void>::success() : Result<void>::failure(*added.try_error());
            }
            case EditorActionKind::DeleteObject:
                return app->delete_object(action.objectId, action.deleteSelection);
            case EditorActionKind::RenameObject:
                return app->rename_object(action.objectId, action.objectName);
            case EditorActionKind::ReparentObject:
                return app->reparent_object(action.objectId, action.parentObjectId);
            case EditorActionKind::SelectObject:
                editing.pendingPick.reset();
                editing.lastSurface.reset();
                return app->select_object(action.objectId, action.selectionMode);
            case EditorActionKind::PickSceneObject:
                // Camera ID も受け取り、描画 Mesh に当たらないクリックだけに使う
                a_scenePick.emplace(ScenePickRequest{action.scenePickNdc, std::move(action.objectId),
                                                    action.selectionMode == EditorSelectionMode::Toggle});
                return Result<void>::success();
            case EditorActionKind::BeginTransformEdit:
                editing.pendingPick.reset();
                return app->begin_transform_edit(action.objectId);
            case EditorActionKind::PreviewTransform:
                return app->preview_transform(action.transform);
            case EditorActionKind::CommitTransformEdit:
                return app->commit_transform_edit();
            case EditorActionKind::CancelTransformEdit:
                return app->cancel_transform_edit();
            case EditorActionKind::Undo:
                return app->undo();
            case EditorActionKind::Redo:
                return app->redo();
            case EditorActionKind::ToggleDiagnostics:
                editing.isDiagnosticsVisible = !editing.isDiagnosticsVisible;
                return Result<void>::success();
            case EditorActionKind::ReloadShaders:
                if (!m_shaderReload ||
                    m_shaderReload->state.load(std::memory_order_acquire) != ShaderReload::State::Idle)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "EditorHost.reload_shaders.busy"});
                }
                editing.notice = editor_text(editing.language, "Reloading shaders...", "シェーダー再読込中...");
                m_shaderReload->state.store(ShaderReload::State::Requested, std::memory_order_release);
                return Result<void>::success();
            }
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorHost.editor_action"});
        }();
        if (!result.has_value())
        {
            // 致命的状態だけは上位へ返し、入力値・File の失敗では現 Document を維持する
            if (result.try_error()->category == ErrorCategory::Fatal)
            {
                return result;
            }
            editing.error = result.try_error()->operation;
            if (editing.error == "Editor.document.external_change" || editing.error == "EditorEffect.external_change")
            {
                editing.error = editor_text(editing.language,
                                            "The original file changed or is unreadable. Save stopped to avoid overwriting it.",
                                            "元ファイルが変更されたか読めません。上書きを中止しました。");
            }
            if ((action.kind == EditorActionKind::DeleteObject || action.kind == EditorActionKind::RemoveComponent) &&
                editing.error == "Editor.preview.camera_count")
                editing.error = editor_text(editing.language, "A scene with renderable objects needs an active camera.",
                                            "描画対象があるシーンには有効なカメラが必要です。");
            editing.notice.clear();
            if (app && app->document().is_transform_editing())
            {
                auto canceled = app->cancel_transform_edit();
                if (!canceled.has_value())
                {
                    return canceled;
                }
            }
            editing.ui->reset();
            break;
        }
        editing.error.clear();
    }
    editing.actions.clear();
    return Result<void>::success();
}

/// @brief Graph が Manager を借用しなくなってから Context を停止する
Result<void> EditorHost::shutdown_ui()
{
    if (m_sceneRenderer)
    {
        auto stopped = m_sceneRenderer->shutdown();
        if (!stopped.has_value())
        {
            return stopped;
        }
        m_sceneRenderer.reset();
    }
    if (!m_imgui)
    {
        return Result<void>::success();
    }
    auto result = m_imgui->shutdown();
    // Context が既に失効した場合も Manager の所有権を回収する
    if (result.has_value() || !m_imgui->frame_info().has_value())
    {
        m_imgui.reset();
    }
    return result;
}
/// @brief 検証済み要求を下位 Host へ渡し、UI 構築中に Worker を停止しない
Result<void> EditorHost::request_performance_settings(PerformanceSettings a_settings)
{
    return m_windows.request_performance_settings(a_settings);
}

/// @brief 下位 Host の適用済み設定だけを参照する
Result<PerformanceSettings> EditorHost::performance_settings() const
{
    return m_windows.performance_settings();
}

/// @brief 要求値と実効同期状態を混同せず、下位 Host の所有 Snapshot を返す
Result<PerformanceSettingsStatus> EditorHost::performance_settings_status() const
{
    return m_windows.performance_settings_status();
}

/// @brief 適用途中の重複変更を UI が抑制できるようにする
bool EditorHost::has_pending_performance_settings() const noexcept
{
    return m_windows.has_pending_performance_settings();
}

HardwareSnapshot EditorHost::hardware_status(bool a_includePublishedFrame) const noexcept
{
    auto base = m_windows.hardware_snapshot();
    SceneHardwareRequest request;
    if (m_editing)
    {
        const auto &editing = *m_editing;
        constexpr auto audio = HardwareFeature::AudioOutput;
        base.features[static_cast<std::size_t>(audio)] = editing.playHardware.snapshot().status(audio);
        request.allowsAdvancedPaths = m_hasSceneView && m_sceneRenderer;
        request.hasModern = m_sceneRenderer && m_sceneRenderer->supports_modern();
        // 直前の Masked を次の Frame に持ち越さず、新しい描画候補の検査は Renderer に任せる
        request.hasMaskedDraws = a_includePublishedFrame && m_sceneRenderer && m_sceneRenderer->has_masked_draws();
        request.hasMeshShader = m_sceneRenderer && m_sceneRenderer->supports_mesh_shader();
        request.hasRayTracing = m_sceneRenderer && m_sceneRenderer->supports_inline_ray_tracing();
        if (editing.ui)
        {
            const auto visibility = editing.ui->view_visibility();
            request.isWireframe = visibility.isSceneVisible && visibility.isSceneWireframe;
        }
        request.lighting = editing.previewAppRendering ? editing.appSettings.lightingMode : editing.lightingMode;
        if (!editing.previewAppRendering)
        {
            request.mesh = editing.meshMode;
            request.geometry = editing.geometryMode;
            request.shadingRate = editing.shadingRate;
            request.rayLighting = editing.rayLighting;
        }
    }
    return resolve_scene_hardware(base, request);
}

void EditorHost::draw_hardware_status() const
{
    const auto language = m_editing ? m_editing->language : EditorLanguage::English;
    const auto text = [language](const char *a_english, const char *a_japanese)
    { return editor_text(language, a_english, a_japanese); };
    if (!ImGui::CollapsingHeader(text("Hardware status###HardwareStatus", "ハードウェア対応状況###HardwareStatus")))
    {
        return;
    }

    // 初期化時に照会した情報を使い、ウィンドウを開いていてもドライバーへの問い合わせを増やさない
    if (const auto *device = m_windows.graphics_device())
    {
        ImGui::TextWrapped("%s", device->adapterName.c_str());
        if (const auto &sm = device->shaderModel)
        {
            ImGui::Text("SM %u.%u", sm->major, sm->minor);
        }
        if (const auto &driver = device->driverVersion)
        {
            ImGui::Text("%s %d.%d.%d.%d", text("Driver", "ドライバー"), driver->major, driver->minor, driver->build,
                        driver->revision);
        }
    }
    if (const auto *cpu = m_windows.system_environment())
    {
        ImGui::Text("%s %u%s", text("Logical CPUs", "論理 CPU"), cpu->logicalCpuCount,
                    cpu->usesCpuSetFallback ? " (Affinity)" : "");
        if (cpu->usableMemoryBytes)
        {
            ImGui::Text("%s %.1f GiB", text("Usable memory", "利用可能メモリ"),
                        static_cast<double>(*cpu->usableMemoryBytes) / (1024.0 * 1024.0 * 1024.0));
        }
    }

    const std::array names = {
        text("Hardware GPU", "ハードウェア GPU"), "Modern", "Mesh Shader", "DXR",
        text("DXR shadows/AO/GI", "DXR 影・AO・GI"), "VRS", text("Regional VRS", "領域 VRS"),
        "Enhanced Barriers", "Tearing", "Waitable", text("Play audio", "Play 音声"),
        text("High-res timer", "高精度タイマー"), text("Job workers", "ジョブワーカー"),
        text("Async reads", "非同期読込"), text("Keyboard", "キーボード"), text("Mouse", "マウス")};
    const std::array reasons = {"-", text("Unknown", "未確認"), text("Unsupported", "非対応"),
                                text("Incompatible", "併用不可"), text("Policy", "構成による制限"),
                                text("Init failed", "初期化失敗"), text("Disconnected", "未接続"),
                                text("Software", "ソフトウェア代替")};
    static_assert(names.size() == static_cast<std::size_t>(HardwareFeature::Count));
    static_assert(reasons.size() == static_cast<std::size_t>(HardwareReason::Count));
    const auto snapshot = hardware_status();
    if (ImGui::BeginTable("##hardware", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                          ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 13.0f)))
    {
        ImGui::TableSetupColumn(text("Feature", "機能"));
        ImGui::TableSetupColumn(text("Supported", "対応"));
        ImGui::TableSetupColumn(text("Available", "利用可"));
        ImGui::TableSetupColumn(text("Requested", "要求"));
        ImGui::TableSetupColumn(text("Active", "有効"));
        ImGui::TableSetupColumn(text("Reason", "理由"));
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            const auto &feature = snapshot.features[i];
            const auto cell = [](const char *a_text)
            {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(a_text);
            };
            ImGui::TableNextRow();
            cell(names[i]);
            cell(feature.reason == HardwareReason::Unknown ? "-" : feature.isSupported ? "Yes" : "No");
            cell(feature.isAvailable ? "Yes" : "No");
            cell(feature.isRequested ? "ON" : "OFF");
            cell(feature.isEnabled ? "ON" : "OFF");
            cell(reasons[static_cast<std::size_t>(feature.reason)]);
        }
        ImGui::EndTable();
    }
}

/// @brief 性能設定の編集値と実行値を分離し、Apply によって変更境界へ要求する
Result<void> EditorHost::build_graphics_preferences_ui()
{
    auto applied = m_windows.performance_settings();
    if (!applied.has_value())
    {
        return Result<void>::failure(*applied.try_error());
    }
    // 編集用の値は最初の表示時に実行中の値から作る
    if (!m_settingsDraft)
    {
        m_settingsDraft = *applied.try_value();
    }
    const auto language = m_editing ? m_editing->language : EditorLanguage::English;
    const auto text = [language](const char *a_english, const char *a_japanese)
    { return editor_text(language, a_english, a_japanese); };
    draw_hardware_status();
    if (m_editing)
    {
        auto &editing = *m_editing;
        if (ImGui::CollapsingHeader(text("Display (Game View)###Display", "ディスプレイ（ゲームビュー）###Display")))
        {
            ImGui::PushID("DisplayPreview");
            draw_game_display_preview(language, editing.gameDisplay, editing.appSettings.display);
            ImGui::PopID();
        }
        const std::array cullingOptions = {"OFF", text("CPU (Mesh)", "CPU（メッシュ）"),
                                           text("CPU (Section)", "CPU（描画区画）"),
                                           text("CPU (Meshlet)", "CPU（メッシュレット）"),
                                           text("GPU (Section Frustum + LOD)", "GPU（描画区画の視錐台判定と LOD）")};
        constexpr std::array k_indirectOptions = {"GPU", "CPU"};
        constexpr std::array k_lightingOptions = {"Forward", "Clustered Forward", "Deferred"};
        const std::array diffuseOptions = {text("Lambert", "ランバート"), text("Half-Lambert", "ハーフランバート")};
        constexpr std::array k_meshModes = {"Classic", "Modern"};
        constexpr std::array k_geometryModes = {"Vertex Shader", "Mesh Shader"};
        int culling = static_cast<int>(editing.frustumCulling);
        int indirect = static_cast<int>(editing.indirectBuild);
        if (m_project && editing.canSaveAppSettings)
        {
            ImGui::Checkbox(text("Preview saved App rendering###PreviewAppRendering",
                                 "製品の保存済み描画設定でプレビュー###PreviewAppRendering"),
                            &editing.previewAppRendering);
            const auto &app = editing.appSettings;
            if (editing.previewAppRendering)
            {
                ImGui::TextWrapped("%s", text("Both views use App rendering. Turn off to restore Editor settings.",
                                              "両ビューで製品の描画設定を使用中です。OFF で編集用の設定に戻ります。"));
                auto fixedResources = app.sceneResources;
                fixedResources.effectParticleBudget = k_maxViewEffectParticles;
                if (fixedResources != SceneResourceSettings{})
                {
                    ImGui::TextWrapped("%s", text(
                        "Warning: shadow atlas and buffer budgets are applied only at App startup.",
                        "警告　影アトラスの確保とバッファ予算の変更は製品App起動時のみ反映されます。"));
                }
            }
            else if (editing.lightingMode != app.lightingMode || editing.useScreenEdgeLod != app.useScreenEdgeLod ||
                     editing.useBillboardLod != app.useBillboardLod || editing.diffuseModel != SceneDiffuseModel::Lambert ||
                     editing.effectParticleBudget != app.sceneResources.effectParticleBudget ||
                     editing.textureFilter != SceneTextureFilter::Trilinear ||
                     editing.geometryMode != SceneGeometryMode::VertexShader || editing.meshMode != SceneMeshMode::Classic ||
                     editing.isVignetteEnabled != app.isVignetteEnabled || editing.postProcess != app.postProcess)
            {
                ImGui::TextWrapped("%s", text("Editor overrides differ from the App. The App uses Classic, vertex shaders, Lambert and trilinear filtering.",
                                              "製品と編集用の描画設定が異なります。製品は Classic、頂点シェーダー、Lambert、トライリニアを使用します。"));
            }
        }
        int lighting = static_cast<int>(editing.lightingMode);
        int diffuseModel = static_cast<int>(editing.diffuseModel);
        // この値は Frame 単位で採用できるため、表示方式の再構築や Apply 操作を待たない
        ImGui::BeginDisabled(!m_performancePolicy.usersMayEdit || !m_sceneRenderer || editing.previewAppRendering);
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.48f);
        if (ImGui::CollapsingHeader(text("Rendering and lighting###ScenePipeline", "描画方式とライティング###ScenePipeline"),
                                    ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (ImGui::Combo(text("Lighting###SceneLighting", "ライティング###SceneLighting"), &lighting,
                             k_lightingOptions.data(), static_cast<int>(k_lightingOptions.size())))
            {
                editing.lightingMode = static_cast<SceneLightingMode>(lighting);
            }
            if (ImGui::Combo(text("Diffuse reflection###DiffuseModel", "拡散反射###DiffuseModel"), &diffuseModel,
                             diffuseOptions.data(), static_cast<int>(diffuseOptions.size())))
            {
                editing.diffuseModel = static_cast<SceneDiffuseModel>(diffuseModel);
            }
            // 両 View が同じ描画枠で切り替わるように、設定値だけを次の Snapshot に渡す
            const std::array filters = {text("Trilinear", "トライリニア"), text("Point", "ポイント"),
                                        text("Anisotropic 2x", "異方性 2x"), text("Anisotropic 4x", "異方性 4x"),
                                        text("Anisotropic 8x", "異方性 8x"), text("Anisotropic 16x", "異方性 16x")};
            static_assert(filters.size() == static_cast<std::size_t>(SceneTextureFilter::Count));
            auto filter = static_cast<int>(editing.textureFilter);
            if (ImGui::Combo(text("Texture filtering###TextureFilter", "テクスチャフィルタリング###TextureFilter"),
                             &filter, filters.data(), static_cast<int>(filters.size())))
            {
                editing.textureFilter = static_cast<SceneTextureFilter>(filter);
            }
            auto particles = static_cast<int>(editing.effectParticleBudget);
            if (ImGui::DragInt(text("Particle limit###EffectBudget", "粒子数上限###EffectBudget"), &particles,
                               64.0f, 1, static_cast<int>(k_maxViewEffectParticles), "%d", ImGuiSliderFlags_AlwaysClamp))
            {
                editing.effectParticleBudget = static_cast<std::uint32_t>(particles);
            }
            ImGui::SetItemTooltip("%s", text("Shared by Scene and Game views. Effect Editor preview is independent.",
                                              "Scene と Game で共有します。エフェクトエディタのプレビューは別枠です。"));
            const bool supportsModern = m_sceneRenderer && m_sceneRenderer->supports_modern();
            const auto modern = hardware_status(false).status(HardwareFeature::Modern);
            int meshMode = static_cast<int>(modern.isEnabled ? SceneMeshMode::Modern : SceneMeshMode::Classic);
            ImGui::BeginDisabled(!modern.isAvailable);
            if (ImGui::Combo(text("Mesh rendering###SceneMeshMode", "メッシュ描画###SceneMeshMode"), &meshMode,
                             k_meshModes.data(), static_cast<int>(k_meshModes.size())))
            {
                editing.meshMode = static_cast<SceneMeshMode>(meshMode);
            }
            ImGui::EndDisabled();
            if (m_sceneRenderer && !supportsModern)
            {
                ImGui::TextDisabled("Modern: SM 6.6 / Resource Binding Tier 3");
            }
            ImGui::BeginDisabled(editing.lightingMode == SceneLightingMode::Forward);
            const bool deferred = editing.lightingMode == SceneLightingMode::Deferred;
            if (!deferred && editing.lightList == SceneLightList::GpuTiles)
            {
                editing.lightList = SceneLightList::GpuClusters;
            }
            const char *lightLists[] = {"CPU Clusters", "GPU Clusters", "GPU Tiles"};
            auto lightList = static_cast<int>(editing.lightList);
            if (ImGui::Combo(text("Light lists###LightLists", "光源リスト###LightLists"), &lightList, lightLists,
                             deferred ? 3 : 2))
            {
                editing.lightList = static_cast<SceneLightList>(lightList);
            }
            int clusterGrid[] = {static_cast<int>(editing.clusterGrid.columns), static_cast<int>(editing.clusterGrid.rows),
                                 static_cast<int>(editing.clusterGrid.depthSlices)};
            const bool tiled = editing.lightList == SceneLightList::GpuTiles;
            const auto gridLabel = tiled ? text("Tiles (X / Y)###TileGrid", "タイル分割数（横 / 縦）###TileGrid")
                                         : text("Clusters (X / Y / Z)###ClusterGrid", "クラスタ分割数（横 / 縦 / 奥行き）###ClusterGrid");
            if (ImGui::DragScalarN(gridLabel, ImGuiDataType_S32, clusterGrid, tiled ? 2 : 3, 1.0f))
            {
                for (int &division : clusterGrid)
                {
                    division = std::clamp(division, 1, static_cast<int>(k_maxSceneClusterDivisions));
                }
                editing.clusterGrid = {static_cast<std::uint32_t>(clusterGrid[0]),
                                       static_cast<std::uint32_t>(clusterGrid[1]),
                                       static_cast<std::uint32_t>(clusterGrid[2])};
            }
            ImGui::EndDisabled();
        }
        if (ImGui::CollapsingHeader(text("Visibility and LOD###VisibilityOptions", "可視判定と LOD###VisibilityOptions")))
        {
            ImGui::Checkbox(text("GPU picking###GpuPicking", "GPU でオブジェクトを選択###GpuPicking"),
                            &editing.useGpuPicking);
            if (ImGui::Combo(text("Frustum culling###FrustumCulling", "視錐台カリング###FrustumCulling"),
                             &culling, cullingOptions.data(), static_cast<int>(cullingOptions.size())))
            {
                editing.frustumCulling = static_cast<SceneFrustumCulling>(culling);
            }
            if (ImGui::Combo(text("Indirect arguments###IndirectArguments", "間接描画引数の生成###IndirectArguments"),
                             &indirect, k_indirectOptions.data(), static_cast<int>(k_indirectOptions.size())))
            {
                editing.indirectBuild = static_cast<SceneIndirectBuild>(indirect);
            }
            ImGui::Checkbox(text("Upload changed ranges###IncrementalUploads", "変更範囲だけ転送###IncrementalUploads"),
                            &editing.useIncrementalUploads);
            ImGui::Checkbox(text("Model LOD###AuthoredLods", "モデル指定 LOD###AuthoredLods"), &editing.useAuthoredLods);
            ImGui::Checkbox(text("Automatic LOD###MeshLod", "自動 LOD###MeshLod"), &editing.lod);
            ImGui::Checkbox(text("Screen-edge LOD###ScreenEdgeLod", "画面端 LOD###ScreenEdgeLod"), &editing.useScreenEdgeLod);
            ImGui::Checkbox(text("Billboard at farthest LOD###BillboardLod", "最遠 LOD の Billboard###BillboardLod"),
                            &editing.useBillboardLod);
            ImGui::BeginDisabled(!editing.lod);
            ImGui::SliderFloat(text("LOD bias###LodBias", "LOD 強度###LodBias"), &editing.lodBias, -2.0f, 2.0f, "%.2f",
                               ImGuiSliderFlags_AlwaysClamp);
            ImGui::EndDisabled();
            if (editing.lod && editing.isLodPreparing)
            {
                ImGui::TextUnformatted(text("Preparing mesh LOD", "メッシュ LOD を準備中"));
            }
            ImGui::Checkbox(text("Logarithmic front-to-back batches###LogDepthBatches",
                                 "不透明描画を対数距離の手前順に分割###LogDepthBatches"), &editing.useLogDepthBatches);
            constexpr std::array k_occlusionModes = {"OFF", "CPU Hi-Z", "GPU Hi-Z"};
            int occlusion = editing.useGpuOcclusionCulling ? 2 : editing.useOcclusionCulling ? 1 : 0;
            if (ImGui::Combo(text("Occlusion culling###OcclusionCulling", "遮蔽カリング###OcclusionCulling"), &occlusion,
                             k_occlusionModes.data(), static_cast<int>(k_occlusionModes.size())))
            {
                editing.useOcclusionCulling = occlusion == 1;
                editing.useGpuOcclusionCulling = occlusion == 2;
            }
            if (editing.useGpuOcclusionCulling &&
                (editing.indirectBuild == SceneIndirectBuild::Cpu || hardware_status().status(HardwareFeature::Modern).isEnabled))
            {
                ImGui::TextDisabled("%s", text("GPU Hi-Z requires Classic with GPU indirect arguments",
                                              "GPU Hi-Z は Classic と GPU 間接描画で有効になります"));
            }
            ImGui::BeginDisabled(!editing.useGpuOcclusionCulling ||
                                 editing.indirectBuild == SceneIndirectBuild::Cpu ||
                                 hardware_status().status(HardwareFeature::Modern).isEnabled);
            // 可視性の精度と遮蔽源の準備負荷だけを調整し、Dispatch の上限は変更しない
            if (ImGui::TreeNode(text("GPU Hi-Z budget###HiZBudget", "GPU Hi-Z 予算###HiZBudget")))
            {
                auto &budget = editing.hiZBudget;
                // 符号付きで編集し、負の入力が巨大な符号なし予算へ変換されるのを防ぐ
                const auto editCount = [](const char *a_label, std::uint32_t &a_count)
                {
                    std::int64_t value = a_count;
                    if (ImGui::InputScalar(a_label, ImGuiDataType_S64, &value))
                    {
                        a_count = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
                            value, 0, (std::numeric_limits<std::uint32_t>::max)()));
                    }
                };
                editCount(text("Occluders###HiZOccluders", "遮蔽源数###HiZOccluders"), budget.maxOccluders);
                editCount(text("Triangles###HiZTriangles", "三角形数###HiZTriangles"), budget.maxTriangles);
                float radius = static_cast<float>(budget.minimumProjectedRadius);
                if (ImGui::SliderFloat(text("Min. radius###HiZRadius", "最小投影半径###HiZRadius"),
                                       &radius, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
                {
                    budget.minimumProjectedRadius = radius;
                }
                if (budget.maxOccluders == 0 || budget.maxTriangles == 0)
                {
                    ImGui::TextWrapped("%s", text("Zero budget disables occluder selection.",
                                                   "予算が0のため遮蔽源の選別は無効です。"));
                }
                if (ImGui::Button(text("Reset budget###ResetHiZ", "既定値に戻す###ResetHiZ")))
                {
                    budget = {};
                }
                ImGui::TreePop();
            }
            ImGui::Checkbox(text("Two-pass Hi-Z (instance, meshlet)###TemporalHiZ", "二段階 Hi-Z (Instance・Meshlet)###TemporalHiZ"),
                            &editing.useTemporalHiZ);
            ImGui::Checkbox(text("Cull spatial cells first###GpuCellOcclusion", "空間セルを先に遮蔽判定###GpuCellOcclusion"),
                            &editing.useGpuCellOcclusionCulling);
            if (editing.useGpuCellOcclusionCulling)
            {
                ImGui::SliderFloat(text("Cell size###GpuCellSize", "セルの一辺###GpuCellSize"),
                                   &editing.gpuOcclusionCellSize, 1.0f, 64.0f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::EndDisabled();
            const bool isWireframe = editing.application && editing.ui && editing.ui->view_visibility().isSceneWireframe;
            if (editing.frustumCulling == SceneFrustumCulling::GpuSection &&
                (editing.indirectBuild != SceneIndirectBuild::Gpu || hardware_status().status(HardwareFeature::Modern).isEnabled ||
                 editing.useOcclusionCulling || isWireframe))
            {
                constexpr auto k_gpuVisibilityEnglish = "GPU frustum and LOD require Classic, GPU indirect arguments, "
                    "solid drawing, and occlusion set to Off or GPU Hi-Z. CPU section culling is active.";
                constexpr auto k_gpuVisibilityJapanese = "GPU の視錐台判定と LOD 選択には Classic、GPU 間接描画、"
                    "ソリッド描画、遮蔽カリング OFF または GPU Hi-Z が必要です。現在は CPU（描画区画）で処理します。";
                ImGui::TextWrapped("%s", text(k_gpuVisibilityEnglish, k_gpuVisibilityJapanese));
            }
        }
        // 設定欄が閉じていても、照明方式を切り替えた時点で無効な経路を解除する
        const bool supportsMeshShader = m_sceneRenderer && m_sceneRenderer->supports_mesh_shader();
        const bool canUseMeshShader = hardware_status().status(HardwareFeature::MeshShader).isAvailable;
        if (ImGui::CollapsingHeader(text("Geometry and meshlets###GeometryOptions", "ジオメトリとメッシュレット###GeometryOptions")))
        {
            int geometryMode = static_cast<int>(canUseMeshShader ? editing.geometryMode : SceneGeometryMode::VertexShader);
            ImGui::BeginDisabled(!canUseMeshShader);
            if (ImGui::Combo(text("Geometry processing###SceneGeometryMode", "ジオメトリ処理###SceneGeometryMode"),
                             &geometryMode, k_geometryModes.data(), static_cast<int>(k_geometryModes.size())))
            {
                editing.geometryMode = static_cast<SceneGeometryMode>(geometryMode);
            }
            ImGui::BeginDisabled(editing.geometryMode != SceneGeometryMode::MeshShader);
            ImGui::Checkbox(text("GPU meshlet frustum culling###GpuMeshletFrustumCulling",
                                 "GPU メッシュレット視錐台カリング###GpuMeshletFrustumCulling"),
                            &editing.gpuMeshletFrustumCulling);
            ImGui::Checkbox(text("GPU meshlet normal cone culling###GpuMeshletConeCulling",
                                 "GPU メッシュレット背面カリング（法線コーン）###GpuMeshletConeCulling"),
                            &editing.gpuMeshletConeCulling);
            ImGui::BeginDisabled(editing.indirectBuild != SceneIndirectBuild::Gpu);
            ImGui::Checkbox(text("GPU meshlet occlusion culling###GpuMeshletOcclusionCulling",
                                 "GPU メッシュレット遮蔽カリング###GpuMeshletOcclusionCulling"),
                            &editing.gpuMeshletOcclusionCulling);
            ImGui::EndDisabled();
            ImGui::Checkbox(text("Mesh shader triangle backface culling###GpuMeshletTriangleCulling",
                                 "Mesh Shader の三角形背面カリング###GpuMeshletTriangleCulling"),
                            &editing.gpuMeshletTriangleCulling);
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            if (m_sceneRenderer && !supportsMeshShader)
            {
                ImGui::TextDisabled("Mesh Shader: Tier 1 / SM 6.5");
            }
            else if (supportsMeshShader && !canUseMeshShader)
            {
                ImGui::TextDisabled("%s", text("Mesh Shader requires Classic with Forward or Clustered Forward",
                                              "Mesh Shader は Classic の Forward または Clustered Forward で選択できます"));
            }
        }
        if (ImGui::CollapsingHeader(text("Shadow atlas###ShadowOptions", "シャドウアトラス###ShadowOptions")))
        {
            auto &shadow = editing.shadows;
            ImGui::Checkbox(text("Cascades###cascades", "平行光のカスケード###cascades"), &shadow.useCascades);
            ImGui::BeginDisabled(!shadow.useCascades);
            ImGui::SliderFloat(text("Distance###cascadeDistance", "分割距離###cascadeDistance"),
                               &shadow.cascadeDistance, 1.0f, 1000.0f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
            ImGui::EndDisabled();
            ImGui::Checkbox(text("Soft PCF###softPcf", "影の境界をぼかす###softPcf"), &shadow.softFilter);
            ImGui::Checkbox(text("Directional contact shadows###contactShadows", "平行光の接触影###contactShadows"),
                            &shadow.contactShadows);
            ImGui::BeginDisabled(!shadow.contactShadows);
            ImGui::SliderFloat(text("Contact distance###contactDistance", "接触距離###contactDistance"),
                               &shadow.contactDistance, 0.001f, 2.0f, "%.3f m", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat(text("Contact strength###contactStrength", "接触影の強度###contactStrength"),
                               &shadow.contactStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::EndDisabled();
            const auto resolution = [](const char *a_name, unsigned &a_reduction)
            {
                int choice = static_cast<int>(a_reduction);
                constexpr std::array choices = {"100%", "50%", "25%"};
                if (ImGui::Combo(a_name, &choice, choices.data(), static_cast<int>(choices.size())))
                {
                    a_reduction = static_cast<unsigned>(choice);
                }
            };
            resolution(text("Directional###sunTile", "平行光###sunTile"), shadow.directionalReduction);
            resolution(text("Spot###spotTile", "スポットライト###spotTile"), shadow.spotReduction);
            resolution(text("Point###pointTile", "点光源###pointTile"), shadow.pointReduction);
        }
        if (ImGui::CollapsingHeader(text("Ray tracing (DXR)###RayTracingOptions", "レイトレーシング (DXR)###RayTracingOptions")))
        {
            const bool supportsDxr = m_sceneRenderer && m_sceneRenderer->supports_inline_ray_tracing();
            ImGui::BeginDisabled(!supportsDxr);
            // 参照用のパストレースはシーンの直射・間接光を独自に評価する
            ImGui::BeginDisabled(editing.rayLighting.pathTracing);
            const auto hardware = hardware_status();
            const bool canUseRayShading = hardware.status(HardwareFeature::RayShading).isAvailable;
            ImGui::BeginDisabled(!canUseRayShading);
            ImGui::Checkbox(text("DXR light shadows###RayShadows", "DXR 光源別の影###RayShadows"),
                            &editing.rayLighting.shadows);
            ImGui::Checkbox(text("DXR ambient occlusion###RayOcclusion", "DXR 環境遮蔽###RayOcclusion"),
                            &editing.rayLighting.occlusion);
            ImGui::EndDisabled();
            ImGui::Checkbox(text("DXR reflections###RayReflections", "DXR 反射###RayReflections"),
                            &editing.rayLighting.reflections);
            auto &ray = editing.rayLighting;
            if (hardware.status(HardwareFeature::MeshShader).isEnabled)
            {
                ImGui::TextWrapped("%s", text("Use Vertex Shader for DXR shadows, occlusion and DDGI.",
                                              "DXR の影・環境遮蔽・DDGI は Vertex Shader で表示できます。"));
            }
            ImGui::BeginDisabled(!canUseRayShading);
            ImGui::Checkbox(text("Diffuse GI (DDGI)###RayGi", "間接拡散光 (DDGI)###RayGi"), &ray.diffuseGi);
            if (ray.diffuseGi)
            {
                ImGui::DragFloat3(text("Probe center###ProbeCenter", "プローブ中心###ProbeCenter"),
                                  ray.probeCenter.data(), 0.05f);
                ImGui::SliderFloat(text("Probe spacing###ProbeSpacing", "プローブ間隔###ProbeSpacing"),
                                   &ray.probeSpacing, 0.1f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SliderFloat(text("GI intensity###ProbeIntensity", "間接光の強さ###ProbeIntensity"),
                                   &ray.giIntensity, 0.0f, 5.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SliderFloat(text("GI history###ProbeHistory", "履歴の重み###ProbeHistory"),
                                   &ray.probeHistory, 0.0f, 0.98f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::Checkbox(text("Show probes in Scene View###ProbeView", "Scene View にプローブを表示###ProbeView"),
                                &ray.showProbes);
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::Checkbox(text("Reference path tracing###RayPath", "参照パストレース###RayPath"),
                            &editing.rayLighting.pathTracing);
            if (ray.pathTracing)
            {
                ImGui::SliderInt(text("Bounces###RayBounces", "反射回数###RayBounces"), &ray.pathBounces, 1, 8,
                                 "%d", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::Checkbox(text("DXR denoise###RayDenoise", "DXR ノイズ低減###RayDenoise"),
                            &editing.rayLighting.denoise);
            if (ImGui::Button(text("Reset accumulation###RayReset", "蓄積をリセット###RayReset")))
            {
                ++editing.rayLighting.resetRevision;
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("%s", supportsDxr
                ? text("DXR: static opaque / masked meshes", "DXR は静的な不透明／Masked メッシュに対応")
                : text("DXR requires Tier 1.1 and SM 6.5", "DXR には Tier 1.1 と SM 6.5 が必要です"));
        }
        if (ImGui::CollapsingHeader(text("Variable rate shading (VRS)###RateOptions", "可変レートシェーディング (VRS)###RateOptions")))
        {
            // VRS は Mesh の描画区間だけに適用する。非対応の経路に切り替えても設定は保持する
            const auto vrsTier = m_sceneRenderer ? m_sceneRenderer->shading_rate_tier() : 0u;
            const bool canUseVrs = vrsTier > 0 && hardware_status().status(HardwareFeature::VariableRateShading).isAvailable;
            ImGui::BeginDisabled(!canUseVrs);
            constexpr std::array k_rates = {"1 x 1 (Off)", "2 x 1", "1 x 2", "2 x 2"};
            auto &vrs = editing.shadingRate;
            int rate = static_cast<int>(vrs.rate);
            if (ImGui::Combo(text("Mesh shading rate###SceneVrs", "メッシュのシェーディングレート###SceneVrs"),
                             &rate, k_rates.data(), static_cast<int>(k_rates.size())))
            {
                vrs.rate = static_cast<SceneShadingRate>(rate);
            }
            const auto regional = hardware_status().status(HardwareFeature::RegionalShading);
            ImGui::BeginDisabled(!regional.isAvailable || vrs.rate == SceneShadingRate::Full);
            ImGui::Checkbox(text("Restrict to region###RegionVrs", "指定領域のみ適用###RegionVrs"), &vrs.isRegional);
            if (vrs.isRegional)
            {
                ImGui::SliderFloat2(text("Center XY###VrsCenter", "領域の中心 XY###VrsCenter"), vrs.center.data(),
                                    0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SliderFloat2(text("Width / height###VrsSize", "領域の幅 / 高さ###VrsSize"), vrs.size.data(),
                                    0.05f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            if (!canUseVrs)
            {
                ImGui::TextDisabled("%s", text("VRS requires Tier 1 and Classic Forward or Clustered Forward",
                                              "VRS には Tier 1 と Classic の Forward または Clustered Forward が必要です"));
            }
        }
        if (ImGui::CollapsingHeader(text("Post processing###ScenePost", "ポストプロセス###ScenePost")))
        {
            auto &post = editing.postProcess;
            draw_post_process_controls(language, post, editing.isVignetteEnabled);
            if (post.dynamicResolution)
            {
                ImGui::Text(text("Render scale %.0f%%", "現在の内部解像度 %.0f%%"), editing.resolution.scale() * 100.0f);
            }
            ImGui::Separator();
            if (ImGui::Button(text("Reset post processing###ResetPost", "画面効果をリセット###ResetPost")))
            {
                post = {};
                editing.isVignetteEnabled = false;
            }
            // 未確定の Build Panel 入力には触れず、保存済み設定の画面効果だけを更新する
            const bool isModified = editing.appSettings.postProcess != post ||
                                    editing.appSettings.isVignetteEnabled != editing.isVignetteEnabled;
            ImGui::SameLine();
            ImGui::BeginDisabled(!isModified);
            if (ImGui::Button(text("Revert###RevertPost", "変更を戻す###RevertPost")))
            {
                post = editing.appSettings.postProcess;
                editing.isVignetteEnabled = editing.appSettings.isVignetteEnabled;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!m_project || !editing.canSaveAppSettings || !can_open_project() || !isModified);
            if (ImGui::Button(text("Save to project###SavePost", "プロジェクトに保存###SavePost")))
            {
                auto observed = observe_git_head();
                auto settings = load_game_app_settings(*m_windows.file_system(), *m_project);
                if (!observed.has_value() || editing.isGitReloadPending || !settings.has_value() ||
                    *settings.try_value() != editing.appSettings)
                {
                    editing.canSaveAppSettings = false;
                    editing.previewAppRendering = false;
                    editing.error = text("App settings changed. Reopen the project before saving.",
                                         "アプリ設定が変更されたか読めません。プロジェクトを開き直してください。");
                }
                else
                {
                    auto updated = settings.take_value();
                    updated.postProcess = post;
                    updated.isVignetteEnabled = editing.isVignetteEnabled;
                    auto saved = save_game_app_settings(*m_windows.file_system(), *m_project, updated);
                    if (!saved.has_value())
                    {
                        editing.error = saved.try_error()->operation;
                    }
                    else
                    {
                        editing.appSettings = std::move(updated);
                        editing.error.clear();
                        editing.notice = text("Post processing saved. Rebuild the App to apply.",
                                              "画面効果を保存しました。次のアプリビルドで反映します。");
                    }
                }
            }
            ImGui::EndDisabled();
        }
        ImGui::PopItemWidth();
        ImGui::EndDisabled();
    }
    if (!ImGui::CollapsingHeader(text("Frame rate and presentation###FrameSettings",
                                      "フレームレートと画面表示###FrameSettings")))
    {
        return Result<void>::success();
    }
    auto &settings = *m_settingsDraft;
    auto &frame = settings.frame;
    auto &gpu = settings.gpu;
    auto &present = settings.presentation;
    const bool isPending = m_windows.has_pending_performance_settings();
    ImGui::Text(text("Active request: %u FPS / buffering %u", "現在の要求値: %u FPS / バッファリング %u"),
                applied.try_value()->frame.maxFps, applied.try_value()->gpu.resourceFrameCount);
    ImGui::Text(text("Derived: workers %s / CPU slots %u / update lead %u",
                     "要求から算出: ワーカー %s / CPU 枠 %u / 更新先行数 %u"),
                applied.try_value()->frame.useWorkerThreads ? "ON" : "OFF",
                applied.try_value()->frame.maxFramesInFlight, update_lead_frames(applied.try_value()->frame));
    ImGui::Text(text("Unfinished GPU limit: %u", "GPU 未完了フレーム上限: %u"),
                applied.try_value()->gpu.maxFramesInFlight);
    ImGui::TextUnformatted(isPending ? text("Applying at frame boundary...", "フレーム境界での適用を待機中...")
                                     : text("Ready", "準備完了"));
    // 要求値と実際に採用された同期条件を別々に表示する
    auto status = m_windows.performance_settings_status();
    if (status.has_value())
    {
        const auto &requested = status.try_value()->requested.frame;
        const auto &effective = status.try_value()->effective.frame;
        ImGui::Text(text("Effective: workers %s / CPU slots %u / update lead %u",
                         "実行中: ワーカー %s / CPU 枠 %u / 更新先行数 %u"),
                    effective.useWorkerThreads ? "ON" : "OFF", effective.maxFramesInFlight,
                    effective.maxUpdateLeadFrames.value_or(0));
        ImGui::Text(
            text("Spin requested: %.3f us / effective: %.3f us", "スピン待機の要求値: %.3f us / 適用値: %.3f us"),
            std::chrono::duration<double, std::micro>(requested.spinDuration).count(),
            std::chrono::duration<double, std::micro>(effective.spinDuration).count());
        ImGui::Text(text("Prediction slack requested: %.3f us / effective: %.3f us",
                         "表示予測の余裕時間の要求値: %.3f us / 適用値: %.3f us"),
                    std::chrono::duration<double, std::micro>(requested.predictionSlack).count(),
                    std::chrono::duration<double, std::micro>(effective.predictionSlack).count());
        const auto &queued = status.try_value()->effective.presentation.maxQueuedFrames;
        if (queued)
        {
            ImGui::Text(
                text("Display queue requested: %u / effective: %u", "表示キュー上限の要求値: %u / 適用値: %u"),
                status.try_value()->requested.presentation.maxQueuedFrames, *queued);
        }
        else
        {
            ImGui::Text(text("Display queue requested: %u / effective: inactive (Waitable OFF)",
                             "表示キュー上限の要求値: %u / 適用なし（待機可能な表示が無効）"),
                        status.try_value()->requested.presentation.maxQueuedFrames);
        }
        const char *modes[] = {text("Fixed period", "固定間隔"), text("Presentation ready", "表示準備待ち"),
                               text("Display prediction", "表示時刻を予測")};
        ImGui::Text(text("Sync requested: %s / effective: %s", "同期の要求値: %s / 適用値: %s"),
                    modes[static_cast<int>(status.try_value()->requested.frame.syncMode)],
                    modes[static_cast<int>(status.try_value()->effective.frame.syncMode)]);
        if (status.try_value()->syncFallback != FrameSyncFallback::None)
        {
            ImGui::TextUnformatted(
                status.try_value()->syncFallback == FrameSyncFallback::DisplayTimingUnavailable
                    ? text("Fallback: prediction needs VSync and fresh DXGI statistics",
                           "表示時刻の予測には VSync と最新の DXGI "
                           "統計が必要なため、代替の同期方法を使用しています。")
                    : text("Fallback: waitable presentation unavailable",
                           "待機可能な表示を利用できないため、代替の同期方法を使用しています。"));
        }
        if (status.try_value()->requested.presentation.isTearingAllowed &&
            !status.try_value()->effective.presentation.isTearingAllowed)
        {
            ImGui::TextUnformatted(text("Tearing requested but unsupported by DXGI",
                                        "ティアリングを許可する要求は DXGI でサポートされていません。"));
        }
    }
    ImGui::BeginDisabled(isPending || !m_performancePolicy.usersMayEdit);
    // Preset は編集値へ反映し、実行構成の変更は Apply まで保留する
    if (ImGui::Button(text("Balanced", "バランス###Balanced")))
    {
        settings = performance_preset(PerformancePreset::Balanced);
    }
    ImGui::SameLine();
    if (ImGui::Button(text("Low latency", "低遅延###Low latency")))
    {
        settings = performance_preset(PerformancePreset::LowLatency);
    }
    ImGui::SameLine();
    if (ImGui::Button(text("Throughput", "スループット###Throughput")))
    {
        settings = performance_preset(PerformancePreset::Throughput);
    }
    // Policy を越える入力は要求時にも検証する。Widget の値だけを信用しない
    auto slider = [](const char *a_label, std::uint32_t &a_value, int a_min, int a_max)
    {
        int value = static_cast<int>(a_value);
        if (ImGui::SliderInt(a_label, &value, a_min, a_max))
        {
            a_value = static_cast<std::uint32_t>(value);
            return true;
        }
        return false;
    };
    slider(text("FPS limit (0: unlimited)", "FPS 上限（0 で無制限）###FPS limit (0: unlimited)"), frame.maxFps,
           m_performancePolicy.allowsUnlimitedFps ? 0 : 1, static_cast<int>(m_performancePolicy.maxFps));
    // 一つの枠数から CPU / GPU 容量、Worker と先行数を同時に更新する
    // CPU・GPU・先行数の Policy が許す共通の枠数上限を求める
    const auto maxBuffering = (std::min)({8u, m_performancePolicy.maxCpuFrames, m_performancePolicy.maxGpuFrames,
                                          (std::min)(m_performancePolicy.maxUpdateLeadFrames, 7u) + 1});
    auto buffering = gpu.resourceFrameCount;
    ImGui::BeginDisabled(maxBuffering == 0);
    if (slider(text("Buffering (frames)", "バッファリング（フレーム数）###Buffering (frames)"), buffering, 1,
               static_cast<int>((std::max)(maxBuffering, 1u))))
    {
        // Buffering 変更から CPU Snapshot・Worker・Update 先行数を一括導出する
        auto edited = set_frame_buffering(settings, buffering);
        if (!edited.has_value())
        {
            m_settingsError = edited.try_error()->operation;
        }
    }
    ImGui::EndDisabled();
    ImGui::Text(text("%s buffering: workers %s / CPU slots %u / update lead %u",
                     "%sバッファリング: ワーカー %s / CPU 枠 %u / 更新先行数 %u"),
                buffering == 1   ? text("Single", "シングル")
                : buffering == 2 ? text("Double", "ダブル")
                : buffering == 3 ? text("Triple", "トリプル")
                                 : text("Multi-frame", "複数フレームの"),
                frame.useWorkerThreads ? "ON" : "OFF", frame.maxFramesInFlight, update_lead_frames(frame));
    slider(text("Unfinished GPU frames", "GPU 未完了フレーム上限###Unfinished GPU frames"), gpu.maxFramesInFlight,
           1, static_cast<int>(gpu.resourceFrameCount));
    slider(text("SwapChain buffers", "スワップチェーンのバッファー数###SwapChain buffers"), present.bufferCount, 2,
           static_cast<int>(m_performancePolicy.maxSwapChainBuffers));
    ImGui::Checkbox(text("Waitable presentation", "待機可能な表示###Waitable presentation"),
                    &present.isWaitableEnabled);
    ImGui::BeginDisabled(!performance_settings_controls(settings).canEditQueuedPresents);
    slider(text("Queued presents", "表示キュー上限###Queued presents"), present.maxQueuedFrames, 1,
           static_cast<int>(m_performancePolicy.maxQueuedFrames));
    ImGui::EndDisabled();
    if (!present.isWaitableEnabled)
    {
        ImGui::TextWrapped(text("Queued presents requires Waitable presentation; the request is retained",
                                "表示キュー上限の適用には、待機可能な表示が必要です。要求値は保持されます。"));
    }
    // VSync を有効にすると両立できない Tearing を解除する
    if (ImGui::Checkbox("VSync", &present.isVSyncEnabled) && present.isVSyncEnabled)
    {
        present.isTearingAllowed = false;
    }
    // Tearing を有効にすると VSync を解除する
    if (ImGui::Checkbox(text("Allow tearing", "ティアリングを許可###Allow tearing"), &present.isTearingAllowed) &&
        present.isTearingAllowed)
    {
        present.isVSyncEnabled = false;
    }
    ImGui::BeginDisabled(!performance_settings_controls(settings).canEditWaitMode);
    int wait = static_cast<int>(frame.waitMode);
    if (ImGui::Combo(text("Wait method", "待機方法###Wait method"), &wait,
                     text("Sleep\0Sleep + short spin\0", "スリープ\0スリープ＋短いスピン待機\0")))
    {
        frame.waitMode = static_cast<FrameWaitMode>(wait);
    }
    ImGui::EndDisabled();
    // FPS 無制限では時間制限用の待機設定を未適用として表示する
    if (frame.maxFps == 0)
    {
        ImGui::TextWrapped(text("FPS wait method is inactive with an unlimited FPS request",
                                "FPS が無制限のときは FPS 制限の待機方法を適用しません。"));
    }
    ImGui::BeginDisabled(!performance_settings_controls(settings).canEditSpin);
    int spin = static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(frame.spinDuration).count());
    if (ImGui::SliderInt(text("Spin (us)", "スピン待機（us）###Spin (us)"), &spin, 0, 5000))
    {
        frame.spinDuration = std::chrono::microseconds(spin);
    }
    ImGui::EndDisabled();
    if (!performance_settings_controls(settings).canEditSpin)
    {
        ImGui::TextWrapped(
            text("Spin requires an FPS limit and Sleep + short spin; the request is retained",
                 "スピン待機の適用には、FPS 上限と「スリープ＋短いスピン待機」が必要です。要求値は保持されます。"));
    }
    else
    {
        ImGui::TextWrapped(text("Spin is capped at 1/8 of the FPS period in both thread modes",
                                "スピン待機の上限は、どのスレッド構成でも FPS 間隔の 1/8 です。"));
    }
    int sync = static_cast<int>(frame.syncMode);
    if (ImGui::Combo(text("Synchronization", "同期方法###Synchronization"), &sync,
                     text("Fixed period\0Presentation ready\0Display prediction\0",
                          "固定間隔\0表示準備待ち\0表示時刻を予測\0")))
    {
        frame.syncMode = static_cast<FrameSyncMode>(sync);
    }
    ImGui::BeginDisabled(!performance_settings_controls(settings).canEditPredictionSlack);
    int slack =
        static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(frame.predictionSlack).count());
    if (ImGui::SliderInt(text("Prediction slack (us)", "表示予測の余裕時間（us）###Prediction slack (us)"), &slack,
                         0, 100000))
    {
        frame.predictionSlack = std::chrono::microseconds(slack);
    }
    ImGui::EndDisabled();
    if (!performance_settings_controls(settings).canEditPredictionSlack)
    {
        ImGui::TextWrapped(
            text("Prediction slack requires Display prediction, Waitable and VSync; the request is retained",
                 "余裕時間の適用には、表示時刻の予測、待機可能な表示、VSync が必要です。要求値は保持されます。"));
    }
    // 編集値を検証し、次の安全な Main 境界での適用を要求する
    if (ImGui::Button(text("Apply", "適用###Apply")))
    {
        auto requested = request_performance_settings(settings);
        m_settingsError = requested.has_value() ? std::string{} : requested.try_error()->operation;
    }
    ImGui::EndDisabled();
    if (!m_settingsError.empty())
    {
        ImGui::Text(text("Settings error: %s", "設定エラー: %s"), m_settingsError.c_str());
    }
    return Result<void>::success();
}
/// @brief ユーザーの FPS / 表示設定と独立した開発者の更新設定を下位 Host へ渡す
Result<void> EditorHost::request_simulation_config(SimulationConfig a_config)
{
    return m_windows.request_simulation_config(a_config);
}

/// @brief Frame ごとに保存した不変の Tick と補間係数を取得する
Result<FrameSimulationInfo> EditorHost::frame_simulation_info(std::uint64_t a_frame) const
{
    return m_windows.frame_simulation_info(a_frame);
}
} // namespace cue
