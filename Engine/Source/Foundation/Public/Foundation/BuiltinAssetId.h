#pragma once

#include <array>
#include <string_view>

namespace cue
{
inline constexpr std::string_view k_cubeMeshId = "cue://engine/mesh/cube";
inline constexpr std::string_view k_planeMeshId = "cue://engine/mesh/plane";
inline constexpr std::string_view k_sphereMeshId = "cue://engine/mesh/sphere";
inline constexpr std::string_view k_ringMeshId = "cue://engine/mesh/ring";
inline constexpr std::string_view k_cylinderMeshId = "cue://engine/mesh/cylinder";
inline constexpr std::array k_builtinMeshIds{k_cubeMeshId, k_planeMeshId, k_sphereMeshId, k_ringMeshId, k_cylinderMeshId};

/// @brief Engine が生成する Mesh の永続 ID だけを受理する
[[nodiscard]] constexpr bool is_builtin_mesh_id(std::string_view a_id) noexcept
{
    for (const auto id : k_builtinMeshIds)
    {
        if (id == a_id)
        {
            return true;
        }
    }
    return false;
}
} // namespace cue
