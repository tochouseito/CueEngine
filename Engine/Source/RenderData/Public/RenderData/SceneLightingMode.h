#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace cue
{
/// @brief View で使う点光源の評価方式。描画基盤と配布設定で共用する
enum class SceneLightingMode
{
    Forward,
    ClusteredForward,
    Deferred,
};

inline constexpr std::uint32_t k_maxSceneClusterDivisions = 64;

/// @brief View の画面 XY と対数 Depth を分割する。既定値は既存 Scene と同じ Grid を使う
struct SceneClusterGrid final
{
    std::uint32_t columns = 16;
    std::uint32_t rows = 9;
    std::uint32_t depthSlices = 16;

    /// @brief 0 除算を防ぎ、Frame ごとのクラスタ一覧の作業量と容量を制限する
    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return columns >= 1 && columns <= k_maxSceneClusterDivisions &&
               rows >= 1 && rows <= k_maxSceneClusterDivisions &&
               depthSlices >= 1 && depthSlices <= k_maxSceneClusterDivisions;
    }

    /// @brief 検証済み Grid 全体の Range 数を返す
    [[nodiscard]] constexpr std::uint32_t count() const noexcept
    {
        return columns * rows * depthSlices;
    }
};

/// @brief Editor の保存設定と起動設定で使う固定 Token を返す。未知の列挙値は空とする
[[nodiscard]] constexpr std::string_view scene_lighting_mode_token(SceneLightingMode a_mode) noexcept
{
    switch (a_mode)
    {
    case SceneLightingMode::Forward: return "forward";
    case SceneLightingMode::ClusteredForward: return "clustered_forward";
    case SceneLightingMode::Deferred: return "deferred";
    }
    return {};
}

/// @brief 保存した Token を読み、未知の値を呼出元へ返す
[[nodiscard]] constexpr std::optional<SceneLightingMode> parse_scene_lighting_mode(std::string_view a_token) noexcept
{
    constexpr std::array modes = {SceneLightingMode::Forward, SceneLightingMode::ClusteredForward,
                                  SceneLightingMode::Deferred};
    for (const auto mode : modes)
    {
        if (scene_lighting_mode_token(mode) == a_token)
        {
            return mode;
        }
    }
    return std::nullopt;
}
} // namespace cue
