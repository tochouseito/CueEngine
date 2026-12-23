#include <Foundation/Random.h>

#include <cmath>
#include <cstdint>
#include <limits>

/// @brief シード・保存地点からの再現と整数および浮動小数点の境界を検証する
int main()
{
    cue::Random sequence(0);
    if (sequence.next() != 0xe220a8397b1dcdafull)
    {
        return 1;
    }
    cue::Random second(0);
    sequence.restore(0);
    for (int i = 0; i < 256; ++i)
    {
        if (sequence.next() != second.next())
        {
            return 2;
        }
    }
    const auto state = sequence.state();
    auto integer = sequence.integer(-6, 4);
    auto real = sequence.real(-1.0f, 10.0f);
    sequence.restore(state);
    auto repeatedInt = sequence.integer(-6, 4);
    auto repeatedReal = sequence.real(-1.0f, 10.0f);
    if (!integer.has_value() || !real.has_value() || !repeatedInt.has_value() || !repeatedReal.has_value() ||
        repeatedInt.take_value() != integer.take_value() || repeatedReal.take_value() != real.take_value())
    {
        return 3;
    }
    const auto prior = sequence.state();
    if (sequence.integer(1, -1).has_value() || sequence.real(1.0f, -1.0f).has_value() ||
        sequence.real(0.0f, std::numeric_limits<float>::infinity()).has_value() ||
        sequence.real(std::numeric_limits<float>::quiet_NaN(), 1.0f).has_value() || prior != sequence.state())
    {
        return 4;
    }
    auto pointInt = sequence.integer(-7, -7);
    auto pointReal = sequence.real(2.0f, 2.0f);
    if (!pointInt.has_value() || !pointReal.has_value() || pointInt.take_value() != -7 || pointReal.take_value() != 2.0f ||
        !sequence.integer(INT32_MIN, INT32_MAX).has_value() || !sequence.integer(0u, UINT32_MAX).has_value())
    {
        return 5;
    }
    constexpr float k_limit = (std::numeric_limits<float>::max)();
    bool hasLow = false;
    bool hasHigh = false;
    for (int i = 0; i < 1024; ++i)
    {
        auto numberResult = sequence.integer(-1, 2);
        auto largeResult = sequence.real(-k_limit, k_limit);
        auto narrow = sequence.real(1.0f, std::nextafter(1.0f, 2.0f));
        if (!numberResult.has_value() || !largeResult.has_value() || !narrow.has_value())
        {
            return 6;
        }
        const auto number = numberResult.take_value();
        const auto large = largeResult.take_value();
        if (number < -1 || number > 2 || !std::isfinite(large) || large >= k_limit || narrow.take_value() != 1.0f)
        {
            return 7;
        }
        hasLow |= number == -1;
        hasHigh |= number == 2;
    }
    return hasLow && hasHigh ? 0 : 8;
}
