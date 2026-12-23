#pragma once

#include <cmath>
#include <concepts>
#include <cstdint>

#include <Foundation/Result.h>

namespace cue
{
/// @brief シミュレーション用の独立した SplitMix64 系列。処理単位で所有し、共有時は呼出側で直列化する
/// 失敗した範囲指定は系列を進めない。セキュリティ用途には使用しない
class Random final
{
public:
    /// @brief 0 を含む任意の 64 bit 値で初期化する
    explicit constexpr Random(std::uint64_t a_seed) noexcept : m_state(a_seed)
    {
    }

    /// @brief 次回取得の直前の状態を値で保存する
    [[nodiscard]] constexpr std::uint64_t state() const noexcept
    {
        return m_state;
    }

    /// @brief 保存状態から再開する。初期シードを渡すと先頭に戻る
    constexpr void restore(std::uint64_t a_state) noexcept
    {
        m_state = a_state;
    }

    /// @brief 符号なし整数の 64 bit 折り返しを含めて同じ系列を再現する
    [[nodiscard]] constexpr std::uint64_t next() noexcept
    {
        auto value = (m_state += 0x9e3779b97f4a7c15ull);
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
        return value ^ (value >> 31);
    }

    /// @brief 両端を含む 32 bit 整数範囲に偏りなく分配する
    template <typename T>
        requires(std::same_as<T, std::int32_t> || std::same_as<T, std::uint32_t>)
    [[nodiscard]] Result<T> integer(T a_min, T a_max)
    {
        if (a_min > a_max)
        {
            return Result<T>::failure({ErrorCategory::InvalidArgument, "Random.integer.range"});
        }
        // 全範囲の要素数は 2^32。余りが均等になるよう先頭の端数を棄却する
        const auto low = static_cast<std::int64_t>(a_min);
        const auto count = static_cast<std::uint64_t>(static_cast<std::int64_t>(a_max) - low + 1);
        const auto remainder = (std::uint64_t{0} - count) % count;
        auto value = next();
        while (value < remainder)
        {
            value = next();
        }
        return Result<T>::success(static_cast<T>(low + static_cast<std::int64_t>(value % count)));
    }

    /// @brief 有限の半開区間 [min, max) に分配する。両端が等しいときはその値を返す
    [[nodiscard]] Result<float> real(float a_min = 0.0f, float a_max = 1.0f)
    {
        if (!std::isfinite(a_min) || !std::isfinite(a_max) || a_min > a_max)
        {
            return Result<float>::failure({ErrorCategory::InvalidArgument, "Random.real.range"});
        }
        // 上位 24 bit は float に正確に収まる。丸めで上端に一致した場合だけ下限側へ 1 段戻す
        const auto unit = static_cast<float>(next() >> 40) * 0x1p-24f;
        const float value = std::lerp(a_min, a_max, unit);
        return Result<float>::success(value < a_max ? value : std::nextafter(a_max, a_min));
    }

private:
    std::uint64_t m_state;
};
} // namespace cue
