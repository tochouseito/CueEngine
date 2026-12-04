#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace cue
{
/// @brief Source・Entry Point・Profile・Define を指定する Key と Cook 済み Shader を所有する
struct CookedShader final
{
    std::string key;
    std::vector<std::byte> bytecode;
};
} // namespace cue
