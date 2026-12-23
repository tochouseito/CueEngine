#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

#include <RenderData/SceneDisplay.h>

namespace cue
{
namespace detail
{
/// @brief Project と製品の両方で使う v1 の並び。保存と読込で同じメンバーを参照する
template <typename Post>
auto scene_post_process_fields(Post &a_post)
{
    return std::tie(a_post.exposureEv, a_post.bloom, a_post.threshold, a_post.ambientOcclusion,
                    a_post.focusDistance, a_post.aperture, a_post.motionBlur, a_post.sharpening,
                    a_post.distortion, a_post.chromaticAberration, a_post.filmGrain, a_post.scanlines,
                    a_post.vignetteStrength, a_post.vignetteStart, a_post.fogDensity, a_post.fogFalloff,
                    a_post.sunElevation, a_post.cloudCover, a_post.flare, a_post.rain, a_post.reflections,
                    a_post.lightShafts, a_post.toneMapping, a_post.autoExposure, a_post.edgeSmoothing,
                    a_post.proceduralSky, a_post.temporalSmoothing);
}

/// @brief 既存の画質設定に v3 の追記分を同じ順序で連結する
template <typename Post>
auto screen_effect_fields(Post &a_post)
{
    return std::tie(a_post.occlusionRadius, a_post.reflectionDistance, a_post.historyWeight,
                    a_post.bloomSpread, a_post.lensDirt);
}
/// @brief v4 の環境設定は旧版の数値列を変更せず末尾に追加する
template <typename Weather>
auto weather_fields(Weather &a_weather)
{
    return std::tie(a_weather.windSpeed, a_weather.windAzimuth, a_weather.sunAzimuth,
                    a_weather.sunPower, a_weather.moonPower, a_weather.haze,
                    a_weather.groundAlbedo, a_weather.starPower, a_weather.starCutoff,
                    a_weather.cloudBase, a_weather.cloudDepth, a_weather.fogBase,
                    a_weather.fogStart, a_weather.fogEnd, a_weather.minimumFog,
                    a_weather.fogRed, a_weather.fogGreen, a_weather.fogBlue,
                    a_weather.scattering, a_weather.rainfall, a_weather.wetness,
                    a_weather.splash, a_weather.seaLevel, a_weather.waves,
                    a_weather.foam, a_weather.celestialLighting, a_weather.ocean,
                    a_weather.fogMode, a_weather.quality);
}
/// @brief 時刻と局所霧を明示した場合だけ v5 の追加フィールドを保存する
template <typename Weather>
auto volume_fields(Weather &a_weather)
{
    return std::tie(a_weather.useSolarClock, a_weather.solarHour, a_weather.localFogX, a_weather.localFogY,
                    a_weather.localFogZ, a_weather.localFogRadius, a_weather.localFogDensity);
}
} // namespace detail

/// @brief 検証済みの設定を一行へ変換する。小数点は Locale に依存せず、再読込で同じ値に戻す
[[nodiscard]] inline std::string serialize_scene_post_process(const ScenePostProcess &a_post)
{
    // 解像度が既定値のときは従来の Project と同じ表現を保つ
    constexpr ScenePostProcess defaults;
    const bool weather = a_post.weather != defaults.weather;
    const bool quality = weather || detail::screen_effect_fields(a_post) != detail::screen_effect_fields(defaults);
    const bool extended = quality || a_post.renderScale != 1 || a_post.minimumRenderScale != 0.5f ||
                          a_post.dynamicResolution || a_post.gpuBudgetMs != ScenePostProcess{}.gpuBudgetMs;
    const bool volume = detail::volume_fields(a_post.weather) != detail::volume_fields(defaults.weather);
    std::string text = volume ? "5" : weather ? "4" : (quality ? "3" : (extended ? "2" : "1"));
    const auto append = [&](auto a_value)
    {
        text += ',';
        if constexpr (std::is_same_v<decltype(a_value), bool>)
        {
            text += a_value ? '1' : '0';
        }
        else
        {
            char buffer[32];
            const auto end = std::to_chars(buffer, buffer + sizeof(buffer), a_value).ptr;
            text.append(buffer, end);
        }
    };
    std::apply([&](auto... a_fields) { (append(a_fields), ...); }, detail::scene_post_process_fields(a_post));
    if (extended)
    {
        append(a_post.renderScale);
        append(a_post.minimumRenderScale);
        append(a_post.gpuBudgetMs);
        append(a_post.dynamicResolution);
    }
    if (quality)
    {
        std::apply([&](auto... a_fields) { (append(a_fields), ...); }, detail::screen_effect_fields(a_post));
    }
    if (weather)
    {
        std::apply([&](auto... a_fields) { (append(a_fields), ...); }, detail::weather_fields(a_post.weather));
    }
    if (volume)
    {
        std::apply([&](auto... a_fields) { (append(a_fields), ...); }, detail::volume_fields(a_post.weather));
    }
    return text;
}

/// @brief 版・数・末尾・係数を全て検証してから設定を返す
[[nodiscard]] inline std::optional<ScenePostProcess> parse_scene_post_process(std::string_view a_text)
{
    const bool volume = a_text.starts_with("5,");
    const bool weather = volume || a_text.starts_with("4,");
    const bool quality = weather || a_text.starts_with("3,");
    const bool extended = quality || a_text.starts_with("2,");
    if (!extended && !a_text.starts_with("1,"))
    {
        return std::nullopt;
    }
    a_text.remove_prefix(1);
    ScenePostProcess post;
    const auto read = [&](auto &a_value)
    {
        if (!a_text.starts_with(','))
        {
            return false;
        }
        a_text.remove_prefix(1);
        const auto field = a_text.substr(0, a_text.find(','));
        a_text.remove_prefix(field.size());
        if constexpr (std::is_same_v<std::remove_reference_t<decltype(a_value)>, bool>)
        {
            a_value = field == "1";
            return a_value || field == "0";
        }
        else
        {
            const auto end = field.data() + field.size();
            const auto parsed = std::from_chars(field.data(), end, a_value);
            return parsed.ec == std::errc{} && parsed.ptr == end;
        }
    };
    if (!std::apply([&](auto &...a_fields) { return (read(a_fields) && ...); },
                    detail::scene_post_process_fields(post)) ||
        (extended && (!read(post.renderScale) || !read(post.minimumRenderScale) ||
                      !read(post.gpuBudgetMs) || !read(post.dynamicResolution))) ||
        (quality && !std::apply([&](auto &...a_fields) { return (read(a_fields) && ...); },
                                detail::screen_effect_fields(post))) ||
        (weather && !std::apply([&](auto &...a_fields) { return (read(a_fields) && ...); },
                                detail::weather_fields(post.weather))) ||
        (volume && !std::apply([&](auto &...a_fields) { return (read(a_fields) && ...); },
                              detail::volume_fields(post.weather))) ||
        !a_text.empty() || !post.is_valid())
    {
        return std::nullopt;
    }
    return post;
}
} // namespace cue
