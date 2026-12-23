#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <Assets/MaterialProperties.h>
#include <Foundation/Result.h>
#include <Math/Transform.h>
#include <RenderData/SkeletalAnimationData.h>

struct aiScene;

namespace Assimp
{
class Importer;
}

namespace cue::detail
{
/// @brief GLB の Node 順序と、元 File が TRS で指定した基準姿勢
struct GlbSkinNode final
{
    std::vector<std::uint32_t> children;
    std::optional<math::floatTransform> restPose;
};

/// @brief Assimp が省略する Skin の Node 番号。配列は元 GLB の順序を保つ
struct GlbSkinSource final
{
    std::vector<std::uint32_t> joints;
    std::vector<std::uint32_t> roots;
    std::vector<GlbSkinNode> nodes;
    // Assimp が保持しない補間と接線だけを元 Node 番号で上書きする
    std::vector<std::map<std::uint32_t, AnimationTrackDesc>> curves;
};

/// @brief GLB の表面設定と埋め込み画像を色空間の異なる用途ごとに区別して渡す
struct GlbSurface final
{
    SurfaceLayers layers;
    std::span<const std::byte> normal;
    std::span<const std::byte> emissive;
    std::span<const std::byte> occlusion;
};

/// @brief GLB の永続 Slot を識別する元データ。PNG の Bytes は Assimp Scene の寿命まで借用する
struct GlbMaterial final
{
    std::string key;
    std::string name;
    std::array<float, 4> color;
    std::span<const std::byte> png;
    MetallicRoughness metallicRoughness;
    std::span<const std::byte> metallicRoughnessPng;
    MaterialAlpha alpha;
    GlbSurface surface;
};

/// @brief 単一の GLB を開く。Scene は Importer が所有し、入力 Bytes は呼出中だけ借りる
[[nodiscard]] Result<const aiScene *> open_glb(Assimp::Importer &a_importer, std::span<const std::byte> a_bytes,
                                              GlbSkinSource &a_skin);

/// @brief Assimp のデータから Slot を識別し、色・表面係数・Alpha・埋め込み PNG を取り出す
[[nodiscard]] Result<GlbMaterial> read_glb_material(const aiScene &a_scene, unsigned int a_materialIndex);
} // namespace cue::detail
