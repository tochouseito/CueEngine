#pragma once

#include <cstdint>

namespace cue
{
/// @brief World ごとに物理の実行枠と容量を指定する。Worker が 0 なら呼出側で更新する
struct PhysicsSettings final
{
    std::uint32_t maxWorkers = 2;
    std::uint32_t maxBodies = 16384;
    std::uint32_t maxBodyPairs = 65536;
    std::uint32_t maxContacts = 16384;
    std::uint32_t collisionSteps = 1;
    std::uint32_t maxSlides = 3;
};
} // namespace cue
