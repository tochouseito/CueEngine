#pragma once

#include <utility>

#include <Foundation/Result.h>

namespace cue::script
{
/// @brief 必須の処理結果から所有値を取り出し、失敗は cue::Error として Script の実行境界へ送る
template <typename T> [[nodiscard]] T require(Result<T> a_result)
{
    if (auto *error = a_result.try_error())
    {
        throw std::move(*error);
    }
    return a_result.take_value();
}

/// @brief 所有値を持たない必須処理の失敗を Script の実行境界へ送る
inline void require(Result<void> a_result)
{
    if (auto *error = a_result.try_error())
    {
        throw std::move(*error);
    }
}
} // namespace cue::script
