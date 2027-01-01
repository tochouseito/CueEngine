#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <Foundation/Utf8.h>

namespace cue
{
/// @brief 始点からの World 距離に名前を付ける。全長を超えたマーカーは縮尺を戻すまで休止する
struct SplineMarker final
{
    static constexpr std::size_t k_maxNameBytes = 255;
    std::string name;
    float distance{};

    /// @brief 同じ位置に異なる名前のマーカーを配置できる
    [[nodiscard]] bool operator==(const SplineMarker &) const = default;
};

/// @brief 形状の閉路設定とは独立した再生設定。経過時間は利用する側で保持する
struct SplineMotion final
{
    bool loop = false;
    std::vector<SplineMarker> markers;

    /// @brief 名前は保存形式の区切りと制御文字を除いた UTF-8 とし、経路内で一意にする
    [[nodiscard]] bool is_valid() const
    {
        std::unordered_set<std::string_view> names;
        for (const auto &marker : markers)
        {
            const auto &name = marker.name;
            if (name.empty() || name.size() > SplineMarker::k_maxNameBytes || name.front() == ' ' ||
                name.back() == ' ' || !is_valid_utf8_text(name) ||
                std::ranges::any_of(name,
                                    [](unsigned char a_ch) { return a_ch < 0x20 || a_ch == 0x7f || a_ch == '|'; }) ||
                !std::isfinite(marker.distance) || marker.distance < 0 || !names.insert(name).second)
            {
                return false;
            }
        }
        return true;
    }

    /// @brief 編集履歴と保存後の再読込でマーカーの順序も比較する
    [[nodiscard]] bool operator==(const SplineMotion &) const = default;
};
} // namespace cue
