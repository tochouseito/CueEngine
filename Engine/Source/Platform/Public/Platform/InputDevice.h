#pragma once

#include <cstdint>

#include <Foundation/GameInput.h>

namespace cue
{
enum class InputDeviceKind
{
    Keyboard,
    Mouse,
};

/// @brief 物理機器ごとの入力。ID は同じ監視期間内で再利用せず、OS のハンドルを公開しない
struct InputDeviceFrame final
{
    std::uint64_t id;
    InputDeviceKind kind;
    bool didConnect;
    bool isConnected;
    GameInputFrame input;
};
} // namespace cue
