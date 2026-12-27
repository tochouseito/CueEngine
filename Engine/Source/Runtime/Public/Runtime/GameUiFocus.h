#pragma once

#include <array>
#include <cstddef>
#include <optional>

#include <Foundation/GameInput.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
/// @brief UI が先に受け取った操作を解放まで保持する。World を越えて共有しない
struct GameUiFocus final
{
    std::optional<EntityHandle> selected;
    std::array<bool, static_cast<std::size_t>(GameKey::Count)> captured{};

    /// @brief 押下を UI が使ったキーだけを解放通知までゲーム側から除外する
    void filter(GameInputFrame &a_input) noexcept
    {
        for (std::size_t key = 0; key < captured.size(); ++key)
        {
            if (captured[key])
            {
                captured[key] = (a_input.keys[key] & k_inputDown) != 0;
                a_input.keys[key] = 0;
            }
        }
    }
};
} // namespace cue
