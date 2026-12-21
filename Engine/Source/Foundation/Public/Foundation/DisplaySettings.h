#pragma once

#include <cstdint>

namespace cue
{
enum class DisplayMode : std::uint32_t
{
    Windowed,
    Borderless,
    Fullscreen
};

/// @brief 製品とプレビューで共有する希望値。モニター 0 は自動、1 以降はプライマリから数える
struct DisplaySettings final
{
    std::uint32_t width = 1280;
    std::uint32_t height = 720;
    std::uint32_t maxFps = 60;
    DisplayMode mode = DisplayMode::Windowed;
    std::uint32_t monitor = 0;
    std::uint32_t refreshHz = 0;
    // 両方 0 なら出力に追従。固定時は余白を除いた領域だけをゲーム座標に使う
    std::uint32_t aspectWidth = 0;
    std::uint32_t aspectHeight = 0;
    bool isVSyncEnabled = false;
    bool isTearingAllowed = false;

    /// @brief 機器の対応範囲は適用先で確認し、ここでは共通の形式と排他条件を検証する
    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return width && height && width <= 16384 && height <= 16384 && maxFps <= 10000 &&
               mode <= DisplayMode::Fullscreen && monitor <= 256 && refreshHz <= 1000 &&
               (mode == DisplayMode::Fullscreen || !refreshHz) &&
               (!isTearingAllowed || (!isVSyncEnabled && mode != DisplayMode::Fullscreen)) &&
               ((!aspectWidth && !aspectHeight) ||
                (aspectWidth && aspectHeight && aspectWidth <= 16384 && aspectHeight <= 16384));
    }

    /// @brief 保存値とプレビューの一致を判定する
    bool operator==(const DisplaySettings &) const = default;
};

struct DisplayRect final
{
    std::uint32_t x, y, width, height;
};

/// @brief 出力に内接する中央矩形を整数で求め、奇数の余りを右または下に寄せる
[[nodiscard]] constexpr DisplayRect fit_display(std::uint32_t a_width, std::uint32_t a_height,
                                                std::uint32_t a_aspectWidth, std::uint32_t a_aspectHeight) noexcept
{
    if (!a_width || !a_height || !a_aspectWidth || !a_aspectHeight)
    {
        return {0, 0, a_width, a_height};
    }
    const auto horizontal = std::uint64_t{a_height} * a_aspectWidth;
    const auto vertical = std::uint64_t{a_width} * a_aspectHeight;
    if (horizontal < vertical)
    {
        const auto width = static_cast<std::uint32_t>(horizontal / a_aspectHeight);
        return {(a_width - (width ? width : 1)) / 2, 0, width ? width : 1, a_height};
    }
    const auto height = static_cast<std::uint32_t>(vertical / a_aspectWidth);
    return {0, (a_height - (height ? height : 1)) / 2, a_width, height ? height : 1};
}

/// @brief ボーダーレスはデスクトップを占有し、指定解像度で作った画像を縦横比を保って拡大する
[[nodiscard]] constexpr DisplayRect display_viewport(const DisplaySettings &a_settings, std::uint32_t a_width,
                                                      std::uint32_t a_height) noexcept
{
    if (a_settings.mode == DisplayMode::Borderless && !a_settings.aspectWidth)
    {
        return fit_display(a_width, a_height, a_settings.width, a_settings.height);
    }
    return fit_display(a_width, a_height, a_settings.aspectWidth, a_settings.aspectHeight);
}
} // namespace cue
