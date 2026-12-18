#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <Foundation/Result.h>
#include <RenderData/SkeletalAnimationData.h>

struct aiMesh;
struct aiScene;

namespace cue::detail
{
struct GlbSkinSource;

/// @brief Scene Node 順の骨格と、GLB Skin 内の番号から骨格内の番号への対応
struct GlbSkin final
{
    std::shared_ptr<SkinnedMeshData> mesh;
    std::vector<std::uint16_t> jointIndices;
};

/// @brief 親子関係、基準姿勢、逆バインド行列、Animation を CueEngine の Model 座標で読み取る
[[nodiscard]] Result<GlbSkin> read_glb_skin(const aiScene &a_scene, const GlbSkinSource &a_source);

/// @brief 元 Primitive の全頂点と同じ順に Skin の影響を追加する
[[nodiscard]] Result<void> append_glb_skin_vertices(const aiMesh &a_mesh, GlbSkin &a_skin);
} // namespace cue::detail
