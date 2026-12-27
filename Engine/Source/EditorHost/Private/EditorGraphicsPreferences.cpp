#include <EditorHost/EditorHost.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

#include <imgui.h>

#include <EditorHost/PerformanceSettingsEditing.h>
#include <EditorUi/EditorUi.h>
#include <Platform/Windows/WindowsEnvironment.h>
#include <RHI/RenderDevice.h>
#include <SceneRender/SceneHardware.h>

#include "EditorEditingState.h"
#include "EditorGameSettings.h"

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
    { ImGui::SliderFloat(a_label, &a_value, a_min, a_max, "%.3f", ImGuiSliderFlags_AlwaysClamp); };
    if (ImGui::TreeNodeEx(text("Exposure and bloom###PostExposure", "露出とブルーム###PostExposure"),
                          ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::Checkbox(text("Tone mapping###toneMapping", "トーンマッピング###toneMapping"), &a_post.toneMapping);
        ImGui::Checkbox(text("Auto exposure###autoExposure", "自動露出###autoExposure"), &a_post.autoExposure);
        slider(text("Exposure (EV)###exposureEv", "露出補正 (EV)###exposureEv"), a_post.exposureEv, -12.0f, 12.0f);
        slider(text("Bloom###bloom", "ブルーム###bloom"), a_post.bloom, 0.0f, 4.0f);
        ImGui::BeginDisabled(a_post.bloom == 0.0f);
        slider(text("Bloom threshold###threshold", "輝度の閾値###threshold"), a_post.threshold, 0.0f, 64.0f);
        slider(text("Bloom spread###spread", "光の広がり###spread"), a_post.bloomSpread, 0, 1);
        slider(text("Lens dirt###lensDirt", "レンズの汚れ###lensDirt"), a_post.lensDirt, 0, 2);
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx(text("Image quality###PostQuality", "画質###PostQuality"), ImGuiTreeNodeFlags_None))
    {
        slider(text("Render scale###renderScale", "内部解像度の倍率###renderScale"), a_post.renderScale, 0.5f, 1.0f);
        a_post.minimumRenderScale = (std::min)(a_post.minimumRenderScale, a_post.renderScale);
        ImGui::Checkbox(text("Dynamic resolution###dynamicScale", "動的解像度###dynamicScale"),
                        &a_post.dynamicResolution);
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
        slider(text("Sharpen###sharpening", "鮮鋭化###sharpening"), a_post.sharpening, 0.0f, 1.0f);
        slider(text("SSAO###ambientOcclusion", "環境遮蔽###ambientOcclusion"), a_post.ambientOcclusion, 0.0f, 1.0f);
        slider(text("SSAO radius###aoRadius", "遮蔽の半径###aoRadius"), a_post.occlusionRadius, 0.01f, 10);
        slider(text("Screen reflections###reflections", "スクリーン空間反射###reflections"), a_post.reflections, 0.0f,
               1.0f);
        ImGui::BeginDisabled(a_post.reflections == 0);
        slider(text("SSR ray length###ssrLength", "反射の探索距離###ssrLength"), a_post.reflectionDistance, 0.1f, 250);
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
    auto &weather = a_post.weather;
    if (ImGui::TreeNodeEx(text("Sky and atmosphere###PostSky", "空と大気###PostSky"), ImGuiTreeNodeFlags_None))
    {
        ImGui::Checkbox(text("Procedural sky###proceduralSky", "空の自動生成###proceduralSky"), &a_post.proceduralSky);
        slider(text("Sun altitude###sunElevation", "太陽高度###sunElevation"), a_post.sunElevation, -90.0f, 90.0f);
        ImGui::Checkbox(text("Solar clock###useSolarClock", "時刻で天体を動かす###useSolarClock"),
                        &weather.useSolarClock);
        slider(text("Time of day###solarHour", "時刻###solarHour"), weather.solarHour, 0.0f, 24.0f);
        slider(text("Sun azimuth###sunAzimuth", "太陽方位###sunAzimuth"), weather.sunAzimuth, -180.0f, 180.0f);
        ImGui::Checkbox(
            text("Light scene with sun and moon###celestialLighting", "太陽と月を光源に追加###celestialLighting"),
            &weather.celestialLighting);
        slider(text("Sun intensity###sunPower", "太陽の強度###sunPower"), weather.sunPower, 0.0f, 20.0f);
        slider(text("Moon intensity###moonPower", "月の強度###moonPower"), weather.moonPower, 0.0f, 4.0f);
        ImGui::BeginDisabled(!a_post.proceduralSky);
        slider(text("Turbidity###haze", "大気の濁度###haze"), weather.haze, 1.0f, 10.0f);
        slider(text("Ground albedo###groundAlbedo", "地面の反射率###groundAlbedo"), weather.groundAlbedo, 0.0f, 1.0f);
        slider(text("Star brightness###starPower", "星の明るさ###starPower"), weather.starPower, 0.0f, 10.0f);
        slider(text("Star threshold###starCutoff", "星の閾値###starCutoff"), weather.starCutoff, 0.95f, 1.0f);
        slider(text("Cloud cover###cloudCover", "雲量###cloudCover"), a_post.cloudCover, 0.0f, 1.0f);
        slider(text("Cloud base###cloudBase", "雲底高度###cloudBase"), weather.cloudBase, 5.0f, 5000.0f);
        slider(text("Cloud depth###cloudDepth", "雲の厚さ###cloudDepth"), weather.cloudDepth, 1.0f, 2000.0f);
        ImGui::EndDisabled();
        slider(text("Height fog###fogDensity", "高さ霧の密度###fogDensity"), a_post.fogDensity, 0.0f, 1.0f);
        ImGui::BeginDisabled(a_post.fogDensity == 0.0f);
        slider(text("Height falloff###fogFalloff", "高さ減衰###fogFalloff"), a_post.fogFalloff, 0.0f, 4.0f);
        int fogMode = static_cast<int>(weather.fogMode);
        if (ImGui::Combo(text("Fog model###fogMode", "霧の方式###fogMode"), &fogMode,
                         text("Height\0Ray march\0Froxel\0", "高さ霧\0レイマーチ\0フロクセル\0")))
        {
            weather.fogMode = static_cast<std::uint32_t>(fogMode);
        }
        slider(text("Local fog density###localFogDensity", "局所霧の濃度###localFogDensity"), weather.localFogDensity,
               0.0f, 10.0f);
        slider(text("Fog center X###fogX", "局所霧の中心 X###fogX"), weather.localFogX, -1000.0f, 1000.0f);
        slider(text("Fog center Y###fogY", "局所霧の中心 Y###fogY"), weather.localFogY, -1000.0f, 1000.0f);
        slider(text("Fog center Z###fogZ", "局所霧の中心 Z###fogZ"), weather.localFogZ, -1000.0f, 1000.0f);
        slider(text("Local fog radius###fogRadius", "局所霧の半径###fogRadius"), weather.localFogRadius, 0.01f,
               5000.0f);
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
        slider(text("Lens flare###flare", "レンズフレア###flare"), a_post.flare, 0.0f, 2.0f);
        slider(text("Light shafts###lightShafts", "光芒###lightShafts"), a_post.lightShafts, 0.0f, 1.0f);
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
    if (ImGui::TreeNodeEx(text("Camera and lens###PostLens", "カメラとレンズ###PostLens"), ImGuiTreeNodeFlags_None))
    {
        slider(text("Blur radius###aperture", "ボケ半径###aperture"), a_post.aperture, 0.0f, 24.0f);
        ImGui::BeginDisabled(a_post.aperture == 0.0f);
        ImGui::DragFloat(text("Focus distance###focusDistance", "ピント距離###focusDistance"), &a_post.focusDistance,
                         (std::max)(0.01f, a_post.focusDistance * 0.01f), 0.01f, 10000.0f, "%.2f m",
                         ImGuiSliderFlags_AlwaysClamp);
        ImGui::EndDisabled();
        slider(text("Motion blur###motionBlur", "モーションブラー###motionBlur"), a_post.motionBlur, 0.0f, 2.0f);
        slider(text("Distortion###distortion", "レンズ歪み###distortion"), a_post.distortion, -0.4f, 0.4f);
        slider(text("Chromatic aberration###chromaticAberration", "色収差###chromaticAberration"),
               a_post.chromaticAberration, 0.0f, 0.1f);
        slider(text("Lens droplets###rain", "レンズの水滴###rain"), a_post.rain, 0.0f, 1.0f);
        ImGui::TreePop();
    }
    if (ImGui::TreeNodeEx(text("Finishing###PostFinish", "仕上げ###PostFinish"), ImGuiTreeNodeFlags_None))
    {
        ImGui::Checkbox(text("Vignette###SceneVignette", "ヴィネット###SceneVignette"), &a_vignette);
        ImGui::BeginDisabled(!a_vignette);
        slider(text("Vignette amount###vignetteStrength", "ヴィネット強度###vignetteStrength"), a_post.vignetteStrength,
               0.0f, 1.0f);
        slider(text("Vignette start###vignetteStart", "ヴィネット範囲###vignetteStart"), a_post.vignetteStart, 0.0f,
               1.99f);
        ImGui::EndDisabled();
        slider(text("Grain###filmGrain", "フィルム粒子###filmGrain"), a_post.filmGrain, 0.0f, 1.0f);
        slider(text("Scanlines###scanlines", "走査線###scanlines"), a_post.scanlines, 0.0f, 1.0f);
        ImGui::TreePop();
    }
}
} // namespace

Result<void> EditorHost::check_app_settings_revision()
{
    auto &editing = *m_editing;
    // 観測した Git の世代とディスクの双方を確認し、外部更新を古い設定で上書きしない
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
    return Result<void>::success();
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

    const std::array names = {text("Hardware GPU", "ハードウェア GPU"),
                              "Modern",
                              "Mesh Shader",
                              "DXR",
                              text("DXR shadows/AO/GI", "DXR 影・AO・GI"),
                              "VRS",
                              text("Regional VRS", "領域 VRS"),
                              "Enhanced Barriers",
                              "Tearing",
                              "Waitable",
                              text("Play audio", "Play 音声"),
                              text("High-res timer", "高精度タイマー"),
                              text("Job workers", "ジョブワーカー"),
                              text("Async reads", "非同期読込"),
                              text("Keyboard", "キーボード"),
                              text("Mouse", "マウス")};
    const std::array reasons = {"-",
                                text("Unknown", "未確認"),
                                text("Unsupported", "非対応"),
                                text("Incompatible", "併用不可"),
                                text("Policy", "構成による制限"),
                                text("Init failed", "初期化失敗"),
                                text("Disconnected", "未接続"),
                                text("Software", "ソフトウェア代替")};
    static_assert(names.size() == static_cast<std::size_t>(HardwareFeature::Count));
    static_assert(reasons.size() == static_cast<std::size_t>(HardwareReason::Count));
    const auto snapshot = hardware_status();
    if (ImGui::BeginTable("##hardware", 6,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollX |
                              ImGuiTableFlags_SizingFixedFit,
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
                    ImGui::TextWrapped(
                        "%s", text("Warning: shadow atlas and buffer budgets are applied only at App startup.",
                                   "警告　影アトラスの確保とバッファ予算の変更は製品App起動時のみ反映されます。"));
                }
            }
            else if (editing.lightingMode != app.lightingMode || editing.useScreenEdgeLod != app.useScreenEdgeLod ||
                     editing.useBillboardLod != app.useBillboardLod ||
                     editing.diffuseModel != SceneDiffuseModel::Lambert ||
                     editing.effectParticleBudget != app.sceneResources.effectParticleBudget ||
                     editing.textureFilter != SceneTextureFilter::Trilinear ||
                     editing.geometryMode != SceneGeometryMode::VertexShader ||
                     editing.meshMode != SceneMeshMode::Classic || editing.isVignetteEnabled != app.isVignetteEnabled ||
                     editing.postProcess != app.postProcess)
            {
                ImGui::TextWrapped("%s", text("Editor overrides differ from the App. The App uses Classic, vertex "
                                              "shaders, Lambert and trilinear filtering.",
                                              "製品と編集用の描画設定が異なります。製品は "
                                              "Classic、頂点シェーダー、Lambert、トライリニアを使用します。"));
            }
        }
        int lighting = static_cast<int>(editing.lightingMode);
        int diffuseModel = static_cast<int>(editing.diffuseModel);
        // この値は Frame 単位で採用できるため、表示方式の再構築や Apply 操作を待たない
        ImGui::BeginDisabled(!m_performancePolicy.usersMayEdit || !m_sceneRenderer || editing.previewAppRendering);
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.48f);
        if (ImGui::CollapsingHeader(
                text("Rendering and lighting###ScenePipeline", "描画方式とライティング###ScenePipeline"),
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
            const std::array filters = {text("Trilinear", "トライリニア"),   text("Point", "ポイント"),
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
            if (ImGui::DragInt(text("Particle limit###EffectBudget", "粒子数上限###EffectBudget"), &particles, 64.0f, 1,
                               static_cast<int>(k_maxViewEffectParticles), "%d", ImGuiSliderFlags_AlwaysClamp))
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
            int clusterGrid[] = {static_cast<int>(editing.clusterGrid.columns),
                                 static_cast<int>(editing.clusterGrid.rows),
                                 static_cast<int>(editing.clusterGrid.depthSlices)};
            const bool tiled = editing.lightList == SceneLightList::GpuTiles;
            const auto gridLabel =
                tiled ? text("Tiles (X / Y)###TileGrid", "タイル分割数（横 / 縦）###TileGrid")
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
        if (ImGui::CollapsingHeader(
                text("Visibility and LOD###VisibilityOptions", "可視判定と LOD###VisibilityOptions")))
        {
            ImGui::Checkbox(text("GPU picking###GpuPicking", "GPU でオブジェクトを選択###GpuPicking"),
                            &editing.useGpuPicking);
            if (ImGui::Combo(text("Frustum culling###FrustumCulling", "視錐台カリング###FrustumCulling"), &culling,
                             cullingOptions.data(), static_cast<int>(cullingOptions.size())))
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
            ImGui::Checkbox(text("Model LOD###AuthoredLods", "モデル指定 LOD###AuthoredLods"),
                            &editing.useAuthoredLods);
            ImGui::Checkbox(text("Automatic LOD###MeshLod", "自動 LOD###MeshLod"), &editing.lod);
            ImGui::Checkbox(text("Screen-edge LOD###ScreenEdgeLod", "画面端 LOD###ScreenEdgeLod"),
                            &editing.useScreenEdgeLod);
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
                                 "不透明描画を対数距離の手前順に分割###LogDepthBatches"),
                            &editing.useLogDepthBatches);
            constexpr std::array k_occlusionModes = {"OFF", "CPU Hi-Z", "GPU Hi-Z"};
            int occlusion = editing.useGpuOcclusionCulling ? 2 : editing.useOcclusionCulling ? 1 : 0;
            if (ImGui::Combo(text("Occlusion culling###OcclusionCulling", "遮蔽カリング###OcclusionCulling"),
                             &occlusion, k_occlusionModes.data(), static_cast<int>(k_occlusionModes.size())))
            {
                editing.useOcclusionCulling = occlusion == 1;
                editing.useGpuOcclusionCulling = occlusion == 2;
            }
            if (editing.useGpuOcclusionCulling && (editing.indirectBuild == SceneIndirectBuild::Cpu ||
                                                   hardware_status().status(HardwareFeature::Modern).isEnabled))
            {
                ImGui::TextDisabled("%s", text("GPU Hi-Z requires Classic with GPU indirect arguments",
                                               "GPU Hi-Z は Classic と GPU 間接描画で有効になります"));
            }
            ImGui::BeginDisabled(!editing.useGpuOcclusionCulling || editing.indirectBuild == SceneIndirectBuild::Cpu ||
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
                        a_count = static_cast<std::uint32_t>(
                            std::clamp<std::int64_t>(value, 0, (std::numeric_limits<std::uint32_t>::max)()));
                    }
                };
                editCount(text("Occluders###HiZOccluders", "遮蔽源数###HiZOccluders"), budget.maxOccluders);
                editCount(text("Triangles###HiZTriangles", "三角形数###HiZTriangles"), budget.maxTriangles);
                float radius = static_cast<float>(budget.minimumProjectedRadius);
                if (ImGui::SliderFloat(text("Min. radius###HiZRadius", "最小投影半径###HiZRadius"), &radius, 0.0f, 1.0f,
                                       "%.3f", ImGuiSliderFlags_AlwaysClamp))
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
            ImGui::Checkbox(text("Two-pass Hi-Z (instance, meshlet)###TemporalHiZ",
                                 "二段階 Hi-Z (Instance・Meshlet)###TemporalHiZ"),
                            &editing.useTemporalHiZ);
            ImGui::Checkbox(
                text("Cull spatial cells first###GpuCellOcclusion", "空間セルを先に遮蔽判定###GpuCellOcclusion"),
                &editing.useGpuCellOcclusionCulling);
            if (editing.useGpuCellOcclusionCulling)
            {
                ImGui::SliderFloat(text("Cell size###GpuCellSize", "セルの一辺###GpuCellSize"),
                                   &editing.gpuOcclusionCellSize, 1.0f, 64.0f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::EndDisabled();
            const bool isWireframe =
                editing.application && editing.ui && editing.ui->view_visibility().isSceneWireframe;
            if (editing.frustumCulling == SceneFrustumCulling::GpuSection &&
                (editing.indirectBuild != SceneIndirectBuild::Gpu ||
                 hardware_status().status(HardwareFeature::Modern).isEnabled || editing.useOcclusionCulling ||
                 isWireframe))
            {
                constexpr auto k_gpuVisibilityEnglish =
                    "GPU frustum and LOD require Classic, GPU indirect arguments, "
                    "solid drawing, and occlusion set to Off or GPU Hi-Z. CPU section culling is active.";
                constexpr auto k_gpuVisibilityJapanese =
                    "GPU の視錐台判定と LOD 選択には Classic、GPU 間接描画、"
                    "ソリッド描画、遮蔽カリング OFF または GPU Hi-Z が必要です。現在は CPU（描画区画）で処理します。";
                ImGui::TextWrapped("%s", text(k_gpuVisibilityEnglish, k_gpuVisibilityJapanese));
            }
        }
        // 設定欄が閉じていても、照明方式を切り替えた時点で無効な経路を解除する
        const bool supportsMeshShader = m_sceneRenderer && m_sceneRenderer->supports_mesh_shader();
        const bool canUseMeshShader = hardware_status().status(HardwareFeature::MeshShader).isAvailable;
        if (ImGui::CollapsingHeader(
                text("Geometry and meshlets###GeometryOptions", "ジオメトリとメッシュレット###GeometryOptions")))
        {
            int geometryMode =
                static_cast<int>(canUseMeshShader ? editing.geometryMode : SceneGeometryMode::VertexShader);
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
                ImGui::TextDisabled("%s",
                                    text("Mesh Shader requires Classic with Forward or Clustered Forward",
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
        if (ImGui::CollapsingHeader(
                text("Ray tracing (DXR)###RayTracingOptions", "レイトレーシング (DXR)###RayTracingOptions")))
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
                ImGui::SliderFloat(text("GI history###ProbeHistory", "履歴の重み###ProbeHistory"), &ray.probeHistory,
                                   0.0f, 0.98f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::Checkbox(
                    text("Show probes in Scene View###ProbeView", "Scene View にプローブを表示###ProbeView"),
                    &ray.showProbes);
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::Checkbox(text("Reference path tracing###RayPath", "参照パストレース###RayPath"),
                            &editing.rayLighting.pathTracing);
            if (ray.pathTracing)
            {
                ImGui::SliderInt(text("Bounces###RayBounces", "反射回数###RayBounces"), &ray.pathBounces, 1, 8, "%d",
                                 ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::Checkbox(text("DXR denoise###RayDenoise", "DXR ノイズ低減###RayDenoise"),
                            &editing.rayLighting.denoise);
            if (ImGui::Button(text("Reset accumulation###RayReset", "蓄積をリセット###RayReset")))
            {
                ++editing.rayLighting.resetRevision;
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled(
                "%s", supportsDxr
                          ? text("DXR: static opaque / masked meshes", "DXR は静的な不透明／Masked メッシュに対応")
                          : text("DXR requires Tier 1.1 and SM 6.5", "DXR には Tier 1.1 と SM 6.5 が必要です"));
        }
        if (ImGui::CollapsingHeader(
                text("Variable rate shading (VRS)###RateOptions", "可変レートシェーディング (VRS)###RateOptions")))
        {
            // VRS は Mesh の描画区間だけに適用する。非対応の経路に切り替えても設定は保持する
            const auto vrsTier = m_sceneRenderer ? m_sceneRenderer->shading_rate_tier() : 0u;
            const bool canUseVrs =
                vrsTier > 0 && hardware_status().status(HardwareFeature::VariableRateShading).isAvailable;
            ImGui::BeginDisabled(!canUseVrs);
            constexpr std::array k_rates = {"1 x 1 (Off)", "2 x 1", "1 x 2", "2 x 2"};
            auto &vrs = editing.shadingRate;
            int rate = static_cast<int>(vrs.rate);
            if (ImGui::Combo(text("Mesh shading rate###SceneVrs", "メッシュのシェーディングレート###SceneVrs"), &rate,
                             k_rates.data(), static_cast<int>(k_rates.size())))
            {
                vrs.rate = static_cast<SceneShadingRate>(rate);
            }
            const auto regional = hardware_status().status(HardwareFeature::RegionalShading);
            ImGui::BeginDisabled(!regional.isAvailable || vrs.rate == SceneShadingRate::Full);
            ImGui::Checkbox(text("Restrict to region###RegionVrs", "指定領域のみ適用###RegionVrs"), &vrs.isRegional);
            if (vrs.isRegional)
            {
                ImGui::SliderFloat2(text("Center XY###VrsCenter", "領域の中心 XY###VrsCenter"), vrs.center.data(), 0.0f,
                                    1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SliderFloat2(text("Width / height###VrsSize", "領域の幅 / 高さ###VrsSize"), vrs.size.data(),
                                    0.05f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            if (!canUseVrs)
            {
                ImGui::TextDisabled("%s",
                                    text("VRS requires Tier 1 and Classic Forward or Clustered Forward",
                                         "VRS には Tier 1 と Classic の Forward または Clustered Forward が必要です"));
            }
        }
        if (ImGui::CollapsingHeader(text("Post processing###ScenePost", "ポストプロセス###ScenePost")))
        {
            auto &post = editing.postProcess;
            draw_post_process_controls(language, post, editing.isVignetteEnabled);
            if (post.dynamicResolution)
            {
                ImGui::Text(text("Render scale %.0f%%", "現在の内部解像度 %.0f%%"),
                            editing.resolution.scale() * 100.0f);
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
                auto revision = check_app_settings_revision();
                if (!revision.has_value())
                {
                    editing.canSaveAppSettings = false;
                    editing.previewAppRendering = false;
                    editing.error = text("App settings changed. Reopen the project before saving.",
                                         "アプリ設定が変更されたか読めません。プロジェクトを開き直してください。");
                }
                else
                {
                    auto updated = editing.appSettings;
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
    if (!ImGui::CollapsingHeader(
            text("Frame rate and presentation###FrameSettings", "フレームレートと画面表示###FrameSettings")))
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
            ImGui::Text(text("Display queue requested: %u / effective: %u", "表示キュー上限の要求値: %u / 適用値: %u"),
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
            ImGui::TextUnformatted(status.try_value()->syncFallback == FrameSyncFallback::DisplayTimingUnavailable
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
    slider(text("Unfinished GPU frames", "GPU 未完了フレーム上限###Unfinished GPU frames"), gpu.maxFramesInFlight, 1,
           static_cast<int>(gpu.resourceFrameCount));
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
    if (ImGui::Combo(
            text("Synchronization", "同期方法###Synchronization"), &sync,
            text("Fixed period\0Presentation ready\0Display prediction\0", "固定間隔\0表示準備待ち\0表示時刻を予測\0")))
    {
        frame.syncMode = static_cast<FrameSyncMode>(sync);
    }
    ImGui::BeginDisabled(!performance_settings_controls(settings).canEditPredictionSlack);
    int slack = static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(frame.predictionSlack).count());
    if (ImGui::SliderInt(text("Prediction slack (us)", "表示予測の余裕時間（us）###Prediction slack (us)"), &slack, 0,
                         100000))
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
} // namespace cue
