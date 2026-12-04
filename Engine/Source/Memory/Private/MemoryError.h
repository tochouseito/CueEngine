#pragma once

#include <new>

#include <Foundation/Error.h>

namespace cue::detail
{
/// @brief 診断文字列を確保できない場合も分類を保持し、確保の失敗を Result で返せるようにする
inline Error memory_error(ErrorCategory a_category, const char *a_operation) noexcept
{
    try
    {
        return {a_category, a_operation};
    }
    catch (const std::bad_alloc &)
    {
        return {a_category, {}};
    }
}
} // namespace cue::detail
