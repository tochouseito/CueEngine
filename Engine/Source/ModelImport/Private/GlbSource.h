#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>

#include <Assets/MaterialProperties.h>
#include <Foundation/Result.h>

struct aiScene;

namespace Assimp
{
class Importer;
}

namespace cue::detail
{
/// @brief GLB の永続 Slot を識別する元データ。PNG の Bytes は Assimp Scene の寿命まで借用する
struct GlbMaterial final
{
    std::string key;
    std::string name;
    std::array<float, 4> color;
    std::span<const std::byte> png;
    MetallicRoughness metallicRoughness;
    std::span<const std::byte> metallicRoughnessPng;
};

/// @brief 単一の GLB から静的 Scene を取得する。Scene は Importer が所有し、入力 Bytes は呼出中だけ借りる
[[nodiscard]] Result<const aiScene *> open_glb(Assimp::Importer &a_importer, std::span<const std::byte> a_bytes);

/// @brief Assimp のデータから Slot を識別し、不透明な色・表面係数・埋め込み PNG を取り出す
[[nodiscard]] Result<GlbMaterial> read_glb_material(const aiScene &a_scene, unsigned int a_materialIndex);
} // namespace cue::detail
