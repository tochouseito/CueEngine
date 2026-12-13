#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <stop_token>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
class MeshData;

/// @brief Mesh 内の TriangleList の連続範囲。Material の境界は呼出側が保持する
struct MeshIndexRange final
{
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = 0;
};

/// @brief 元の VB と IB に続く簡略化 Index 範囲と、ローカル座標単位の誤差
struct MeshLodRange final
{
    MeshIndexRange indices;
    float error = 0.0f;
};

using meshSectionLods = std::array<MeshLodRange, 2>;
inline constexpr std::uint32_t k_meshLodMinimumIndexCount = 96 * 3;

/// @brief 元の Index 列へ連結して使う詳細度別 Index と、入力 Section 順の範囲
struct MeshLodIndices final
{
    std::vector<std::uint32_t> appendedIndices;
    std::vector<meshSectionLods> sections;
};

/// @brief 一つの描画範囲内で Triangle を並べ替える。頂点番号と Triangle の向きは維持する
/// 借用範囲を呼出中だけ更新する。作業領域の確保失敗は例外として伝える
void optimize_mesh_vertex_cache(std::span<std::uint32_t> a_indices);

/// @brief 各 Section の境界を固定した簡略化 Index を作る。空の Section Span は全範囲を一件とする
/// Mesh は呼出中だけ借用する。キャンセル・不正入力・確保失敗では部分結果を返さない
[[nodiscard]] Result<MeshLodIndices> build_mesh_lod_indices(const MeshData &a_mesh,
    std::span<const MeshIndexRange> a_sections = {}, std::stop_token a_stop = {});
} // namespace cue
