#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include <Assets/MeshData.h>
#include <Assets/ModelAsset.h>
#include <Foundation/Result.h>
#include <Math/Vector3.h>

namespace cue
{
/// @brief Mesh 内の TriangleList の連続範囲。Material の境界は呼出側が保持する
struct MeshIndexRange final
{
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = 0;
};

/// @brief 参照する頂点を包む Mesh のローカル座標系の球
struct MeshBoundingSphere final
{
    math::double3 center;
    double radius = 0;
};

/// @brief 元の描画区画順の Meshlet Bounds。Index Buffer は入力のまま使用する
struct MeshletBounds final
{
    std::vector<MeshBoundingSphere> spheres;
    std::vector<std::size_t> sectionOffsets;

    /// @brief 所有 Data が有効な間だけ一つの区画を借りる。空なら区画全体の Bounds を使う
    [[nodiscard]] std::span<const MeshBoundingSphere> section(std::size_t a_index) const noexcept;
};

inline constexpr std::uint32_t k_meshletMaxVertices = 64;
inline constexpr std::uint32_t k_meshletMaxTriangles = 124;

/// @brief Section が保持する連続 Meshlet 範囲
struct MeshletRange final
{
    std::uint32_t firstMeshlet = 0;
    std::uint32_t meshletCount = 0;
};

/// @brief GPU と共有する Meshlet。Offset は MeshletGeometry の各配列内の要素番号
struct MeshletRecord final
{
    std::uint32_t vertexOffset = 0;
    std::uint32_t triangleOffset = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t triangleCount = 0;
};
static_assert(sizeof(MeshletRecord) == 4 * sizeof(std::uint32_t));

/// @brief GPU の float4 と同じ順序で格納する Meshlet のローカル境界球
struct MeshletCullSphere final
{
    std::array<float, 3> center{};
    // Float で表現できない境界は負の半径で表し、カリングの対象外にする
    float radius = -1.0f;
};
static_assert(sizeof(MeshletCullSphere) == 4 * sizeof(float));
static_assert(offsetof(MeshletCullSphere, radius) == 3 * sizeof(float));

/// @brief 三角形の幾何法線を包む Meshlet の法線コーン。GPU の float4 と同じ順序で格納する
struct MeshletCullCone final
{
    std::array<float, 3> axis{};
    // コーンの半角の sin。1 は安全に判定できないためカリングを行わない
    float cutoff = 1.0f;
};
static_assert(sizeof(MeshletCullCone) == 4 * sizeof(float));
static_assert(offsetof(MeshletCullCone, cutoff) == 3 * sizeof(float));

/// @brief 元 Mesh の頂点を参照する Meshlet 頂点表と TriangleList を所有する
struct MeshletGeometry final
{
    std::vector<MeshletRecord> meshlets;
    // MeshletRecord と同じ添字で GPU が境界球と法線コーンを参照する
    std::vector<MeshletCullSphere> bounds;
    std::vector<MeshletCullCone> cones;
    std::vector<std::uint32_t> vertexIndices;
    // 下位 24 bit の各 Byte は Meshlet 内の頂点番号。各 Triangle は元の頂点順を保持する
    std::vector<std::uint32_t> triangles;
    std::vector<MeshletRange> sections;
};

/// @brief 元の VB と IB に続く簡略化 Index 範囲と、ローカル座標単位の誤差
struct MeshLodRange final
{
    MeshIndexRange indices;
    float error = 0.0f;
    float switchDistanceMeters = 0.0f;
    std::optional<std::size_t> meshletSection;
};

using meshSectionLods = std::array<MeshLodRange, k_maxModelLodLevels>;
inline constexpr std::uint32_t k_meshLodMinimumIndexCount = 96 * 3;

/// @brief 元の Index 列へ連結して使う詳細度別 Index と、入力 Section 順の範囲
struct MeshLodIndices final
{
    std::vector<std::uint32_t> appendedIndices;
    std::vector<meshSectionLods> sections;
};

/// @brief 元 Mesh と、各 LOD 区画で使う頂点だけを連結した GPU 転送用 Geometry
struct PackedMeshLods final
{
    std::optional<MeshData> packedMesh;
    std::vector<meshSectionLods> sections;
};

/// @brief 一つの描画範囲内で Triangle を並べ替える。頂点番号と Triangle の向きは維持する
/// 借用範囲を呼出中だけ更新する。作業領域の確保失敗は例外として伝える
void optimize_mesh_vertex_cache(std::span<std::uint32_t> a_indices);

/// @brief 各描画区画を独立して分割する。空の Section Span は Mesh 全体を一区画とする
/// 入力は呼出中だけ借用し、キャンセルや確保失敗では部分結果を返さない
[[nodiscard]] Result<MeshletBounds> build_meshlet_bounds(const MeshData &a_mesh,
    std::span<const MeshIndexRange> a_sections = {}, std::stop_token a_stop = {});

/// @brief Section ごとに全 Triangle を Meshlet に変換し、Vertex Buffer を共有する描画用の配列を返す
/// 空の Section Span は Mesh 全体を一区画とする。入力は呼出中だけ借用し、失敗時に部分結果を返さない
/// 追加 Index を指定した場合は、元の Index 数を基点とする LOD の範囲も指定できる
[[nodiscard]] Result<MeshletGeometry> build_meshlet_geometry(const MeshData &a_mesh,
    std::span<const MeshIndexRange> a_sections = {}, std::stop_token a_stop = {},
    std::span<const std::uint32_t> a_appendedIndices = {});

/// @brief 各 Section の境界を固定した簡略化 Index を作る。空の Section Span は全範囲を一件とする
/// Mesh は呼出中だけ借用する。キャンセル・不正入力・確保失敗では部分結果を返さない
/// Level が空なら自動 LOD、指定があれば目標比率に基づく距離 LOD を生成する
[[nodiscard]] Result<MeshLodIndices> build_mesh_lod_indices(const MeshData &a_mesh,
    std::span<const MeshIndexRange> a_sections = {}, std::stop_token a_stop = {},
    std::span<const ModelLodLevel> a_levels = {});

/// @brief 各 LOD 区画の頂点を最初の参照順で詰め、元の Geometry と同じ VB・IB に連結する
/// 入力は呼出中だけ借用する。LOD が生成されないときは元 Mesh を再利用するため packedMesh を空で返す
[[nodiscard]] Result<PackedMeshLods> build_packed_mesh_lods(const MeshData &a_mesh,
    std::span<const MeshIndexRange> a_sections = {}, std::stop_token a_stop = {},
    std::span<const ModelLodLevel> a_levels = {});
} // namespace cue
