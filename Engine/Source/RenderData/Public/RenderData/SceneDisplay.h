#pragma once

#include <cmath>
#include <cstdint>

namespace cue
{
/// @brief 主 View だけに適用する表示。番号は描画 Shader の分岐と共有する
enum class SceneDisplay : std::uint32_t
{
    Lit,
    BaseColor,
    Normal,
    Depth,
    Roughness,
    Metallic,
    MaterialId,
    ClusterLights,
    DirectLight,
    IndirectLight,
    Mip,
    Occlusion,
    Motion,
    Emission,
    MaterialOcclusion,
    ShadingModel,
    Tangent,
    Anisotropy,
    ClearCoat,
    CoatRoughness,
    Sheen,
    EntityId,
    MeshletId,
    Overdraw,
    ShadingRate,
    GBuffer,
    Count
};

/// @brief View 間で共有するワールド空間の環境。距離は m、風速は m/s、角度は度
struct SceneWeather final
{
    float windSpeed = 3.0f;
    float windAzimuth = 0.0f;
    // 手動角度を既定とし、時計を使う場合は 6 時に日の出、18 時に日没とする
    bool useSolarClock = false;
    float solarHour = 12.0f;
    float localFogX = 0.0f;
    float localFogY = 0.0f;
    float localFogZ = 0.0f;
    float localFogRadius = 5.0f;
    float localFogDensity = 0.0f;
    float sunAzimuth = 36.869896f;
    float sunPower = 1.0f;
    float moonPower = 0.1f;
    float haze = 2.0f;
    float groundAlbedo = 0.2f;
    float starPower = 1.0f;
    float starCutoff = 0.9988f;
    float cloudBase = 120.0f;
    float cloudDepth = 60.0f;
    float fogBase = 0.0f;
    float fogStart = 0.0f;
    float fogEnd = 250.0f;
    float minimumFog = 0.0f;
    float fogRed = 0.59f;
    float fogGreen = 0.72f;
    float fogBlue = 0.84f;
    float scattering = 1.0f;
    float rainfall = 0.0f;
    float wetness = 0.8f;
    float splash = 0.7f;
    float seaLevel = 0.0f;
    float waves = 0.6f;
    float foam = 0.6f;
    bool celestialLighting = false;
    bool ocean = false;
    // 霧は高さ・視線積分・視錐台グリッド、品質は低・中・高の順に保存する
    std::uint32_t fogMode = 0;
    std::uint32_t quality = 1;

    /// @brief 設定変更時に以前の散乱光を捨てる
    [[nodiscard]] constexpr bool operator==(const SceneWeather &) const noexcept = default;

    /// @brief 範囲の逆転と有限値以外を GPU 転送前に拒否する
    [[nodiscard]] bool is_valid() const noexcept
    {
        const auto within = [](float a_value, float a_min, float a_max)
        {
            return std::isfinite(a_value) && a_value >= a_min && a_value <= a_max;
        };
        return within(windSpeed, 0.0f, 40.0f) && within(windAzimuth, -180.0f, 180.0f) &&
               within(solarHour, 0.0f, 24.0f) && within(localFogRadius, 0.01f, 5000.0f) &&
               within(localFogDensity, 0.0f, 10.0f) && within(localFogX, -1000000.0f, 1000000.0f) &&
               within(localFogY, -1000000.0f, 1000000.0f) && within(localFogZ, -1000000.0f, 1000000.0f) &&
               within(sunAzimuth, -180.0f, 180.0f) && within(sunPower, 0.0f, 20.0f) &&
               within(moonPower, 0.0f, 4.0f) && within(haze, 1.0f, 10.0f) &&
               within(groundAlbedo, 0.0f, 1.0f) && within(starPower, 0.0f, 10.0f) &&
               within(starCutoff, 0.95f, 1.0f) && within(cloudBase, 5.0f, 5000.0f) &&
               within(cloudDepth, 1.0f, 2000.0f) && within(fogBase, -1000.0f, 3000.0f) &&
               within(fogStart, 0.0f, 1000.0f) && within(fogEnd, 1.0f, 5000.0f) &&
               within(minimumFog, 0.0f, 1.0f) && within(fogRed, 0.0f, 1.0f) &&
               within(fogGreen, 0.0f, 1.0f) && within(fogBlue, 0.0f, 1.0f) &&
               within(scattering, 0.0f, 5.0f) && within(rainfall, 0.0f, 1.0f) &&
               within(wetness, 0.0f, 1.0f) && within(splash, 0.0f, 1.0f) &&
               within(seaLevel, -1000.0f, 1000.0f) && within(waves, 0.0f, 4.0f) &&
               within(foam, 0.0f, 1.0f) && fogStart < fogEnd &&
               fogMode <= 2 && quality <= 2;
    }
};

/// @brief Scene と Game で同時に適用する画面効果。出力は UI 合成前の表示色とする
struct ScenePostProcess final
{
    float exposureEv = 0.0f;
    float bloom = 0.0f;
    float threshold = 1.0f;
    float ambientOcclusion = 0.0f;
    float focusDistance = 5.0f;
    float aperture = 0.0f;
    float motionBlur = 0.0f;
    float sharpening = 0.0f;
    float distortion = 0.0f;
    float chromaticAberration = 0.0f;
    float filmGrain = 0.0f;
    float scanlines = 0.0f;
    float vignetteStrength = 0.4f;
    float vignetteStart = 0.2f;
    float fogDensity = 0.0f;
    float fogFalloff = 0.1f;
    float sunElevation = 35.0f;
    float cloudCover = 0.0f;
    float flare = 0.0f;
    float rain = 0.0f;
    float reflections = 0.0f;
    float lightShafts = 0.0f;
    bool toneMapping = false;
    bool autoExposure = false;
    bool edgeSmoothing = false;
    bool proceduralSky = false;
    bool temporalSmoothing = false;
    // 出力解像度に対する各辺の比率。自動調整時も指定した上限を超えない
    float renderScale = 1.0f;
    float minimumRenderScale = 0.5f;
    float gpuBudgetMs = 1000.0f / 60.0f;
    bool dynamicResolution = false;
    // 距離は Scene の長さ単位。時間補間は履歴を信用できるときの重みの上限
    float occlusionRadius = 0.75f;
    float reflectionDistance = 25.0f;
    float historyWeight = 0.9f;
    float bloomSpread = 0.65f;
    float lensDirt = 0.0f;
    SceneWeather weather;

    /// @brief 前回の姿勢と画素対応を必要とする画面効果を選ぶ
    [[nodiscard]] bool needs_motion() const noexcept { return temporalSmoothing || motionBlur > 0; }

    /// @brief 保存前の変更検出と、既定値の旧形式保存に使う
    [[nodiscard]] constexpr bool operator==(const ScenePostProcess &) const noexcept = default;

    /// @brief 不正な値が投影・露出・深度計算に伝わる前に Frame の公開を中止する
    [[nodiscard]] bool is_valid() const noexcept
    {
        const auto within = [](float a_value, float a_min, float a_max)
        {
            return std::isfinite(a_value) && a_value >= a_min && a_value <= a_max;
        };
        return weather.is_valid() && within(exposureEv, -12, 12) && within(bloom, 0, 4) && within(threshold, 0, 64) &&
               within(ambientOcclusion, 0, 1) && within(focusDistance, 0.01f, 10000) &&
               within(aperture, 0, 24) && within(motionBlur, 0, 2) && within(sharpening, 0, 1) &&
               within(distortion, -0.4f, 0.4f) && within(chromaticAberration, 0, 0.1f) &&
               within(filmGrain, 0, 1) && within(scanlines, 0, 1) && within(vignetteStrength, 0, 1) &&
               within(vignetteStart, 0, 1.99f) && within(fogDensity, 0, 1) && within(fogFalloff, 0, 4) &&
               within(sunElevation, -90, 90) && within(cloudCover, 0, 1) && within(flare, 0, 2) &&
               within(rain, 0, 1) && within(reflections, 0, 1) && within(lightShafts, 0, 1) &&
               within(renderScale, 0.5f, 1) && within(minimumRenderScale, 0.5f, renderScale) &&
               within(gpuBudgetMs, 1, 100) && within(occlusionRadius, 0.01f, 10) &&
               within(reflectionDistance, 0.1f, 250) && within(historyWeight, 0, 0.98f) &&
               within(bloomSpread, 0, 1) && within(lensDirt, 0, 2);
    }
};
} // namespace cue
