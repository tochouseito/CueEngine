#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>

#include <Foundation/Error.h>

namespace cue
{
/// @brief 生成した C# の整数式を左から順に評価して保持する。昇格済みの 32 / 64 bit の値だけを渡す
template <typename T> struct IntegerOperands final
{
    static_assert(std::is_integral_v<T> && (sizeof(T) == 4 || sizeof(T) == 8));
    using unsignedType = std::make_unsigned_t<T>;
    T left;
    T right;

    /// @brief C# の既定の unchecked 演算と同じ下位ビットを得る。符号付き演算のオーバーフローを避ける
    [[nodiscard]] constexpr T add() const noexcept
    {
        return static_cast<T>(static_cast<unsignedType>(left) + static_cast<unsignedType>(right));
    }

    /// @brief 単項マイナスも 0 からの減算として扱う
    [[nodiscard]] constexpr T subtract() const noexcept
    {
        return static_cast<T>(static_cast<unsignedType>(left) - static_cast<unsignedType>(right));
    }

    /// @brief 符号付きの積が表現範囲を超える場合も結果のビット列を維持する
    [[nodiscard]] constexpr T multiply() const noexcept
    {
        return static_cast<T>(static_cast<unsignedType>(left) * static_cast<unsignedType>(right));
    }

    /// @brief CPU の整数除算例外になる前に Script の例外境界へ元の C# 行を通知する
    [[nodiscard]] T divide(const char *a_location) const
    {
        if (right == 0)
        {
            throw Error{ErrorCategory::InvalidArgument, std::string(a_location) + "DivideByZeroException"};
        }
        if constexpr (std::is_signed_v<T>)
        {
            if (left == (std::numeric_limits<T>::min)() && right == T{-1})
            {
                throw Error{ErrorCategory::InvalidArgument, std::string(a_location) + "OverflowException"};
            }
        }
        return left / right;
    }
};
} // namespace cue
