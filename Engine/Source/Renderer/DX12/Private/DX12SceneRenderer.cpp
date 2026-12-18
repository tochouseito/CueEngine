#include <SceneRender/SceneRenderer.h>

#include "DX12ClusteredLights.h"
#include "DX12GameUiPass.h"
#include "DX12MeshUpload.h"
#include "DX12SceneHiZ.h"
#include "DX12SceneMaterials.h"
#include "DX12SceneMeshLod.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#if !defined(CUE_SHIPPING)
#include <pix3.h>
#endif

#include <Animation/SkeletalAnimation.h>
#include <Assets/AssetId.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/MeshOptimization.h>
#include <Assets/ResourceManager.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12MeshPool.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RenderDevice.h>
#include <Jobs/JobSystem.h>
#include <Math/Projection.h>
#include <Math/VectorOperations.h>
#include <Platform/Diagnostics.h>
#include <Profiler/TimingTrace.h>
#include <Profiler/TracyProfiling.h>
#include <RHI/MeshPool.h>
#include <RenderData/EffectBlendMode.h>
#include <RenderData/EffectPlayback.h>
#include <RenderData/SkeletalAnimationData.h>

namespace cue
{
namespace
{
constexpr std::size_t k_maxFrames = 64;
constexpr std::uint32_t k_depthBins = 8;
constexpr std::uint32_t k_computeGroupSize = 64;
constexpr std::uint32_t k_gpuHiZTileSize = 4;
constexpr std::size_t k_gpuHiZMaxOccluders = 48;
constexpr std::uint32_t k_gpuHiZTriangleBudget = 196'608;
constexpr double k_gpuHiZMinProjectedRadius = 0.045;
// 候補がすべて別 Group の場合も Reset の 1 次元 Dispatch で扱える件数
constexpr auto k_dispatchGroupLimit = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
constexpr std::uint32_t k_maxDraws = k_dispatchGroupLimit * k_computeGroupSize / k_depthBins;
constexpr std::string_view k_defaultSlotId = "default";
constexpr std::uint64_t k_minSceneUploadBytes = 384ull * 1024 * 1024;

/// @brief 常駐予算と別に、転送元と Texture の行パディング作業領域を確保できる上限を求める
constexpr std::uint64_t scene_upload_limit(std::uint64_t a_textureBudgetBytes) noexcept
{
    const auto max = (std::numeric_limits<std::uint64_t>::max)();
    const auto doubled = a_textureBudgetBytes > max / 2 ? max : a_textureBudgetBytes * 2;
    return (std::max)(k_minSceneUploadBytes, doubled);
}

/// @brief Root Signature の Texture Table と同じ枠数の Pixel Shader を選ぶ
ShaderCompileDesc mesh_pixel_shader(std::uint32_t a_textureSlots, bool a_isDeferred = false)
{
    ShaderCompileDesc desc{a_isDeferred ? "MeshPass.GBuffer.PS" : "MeshPass.PS", "Hlsl/StaticMesh.hlsl",
                           a_isDeferred ? "ps_gbuffer" : "ps_main", ShaderStage::Pixel};
    if (a_textureSlots != dx12::k_sceneTextureCount)
    {
        desc.defines.push_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(a_textureSlots));
    }
    return desc;
}

using matrixRecord = std::array<float, 16>;
using occlusionBounds = std::array<float, 4>;

/// @brief GPU で遮蔽判定した候補を消費する Classic の間接描画だけで有効にする
[[nodiscard]] bool uses_gpu_hiz(const SceneRenderViews &a_views) noexcept
{
    return a_views.useGpuOcclusionCulling && a_views.indirectBuild == SceneIndirectBuild::Gpu &&
           a_views.meshMode == SceneMeshMode::Classic && !a_views.isWireframe;
}

/// @brief 空間セルを既存の GPU Hi-Z 階層へ接続できる Frame かを判定する
[[nodiscard]] bool uses_gpu_cells(const SceneRenderViews &a_views) noexcept
{
    return a_views.useGpuCellOcclusionCulling && uses_gpu_hiz(a_views);
}

/// @brief Classic の不透明描画で、Mesh Shader による Geometry の生成を要求しているか調べる
[[nodiscard]] bool requests_mesh_shader(const SceneRenderViews &a_views) noexcept
{
    return a_views.geometryMode == SceneGeometryMode::MeshShader && a_views.meshMode == SceneMeshMode::Classic &&
           a_views.lightingMode != SceneLightingMode::Deferred && !a_views.isWireframe;
}

/// @brief Classic Forward の View にだけ、独立した Vertex Shader の変形結果を描く
[[nodiscard]] bool draws_skinned_meshes(const SceneRenderViews &a_views) noexcept
{
    return a_views.meshMode == SceneMeshMode::Classic && a_views.lightingMode != SceneLightingMode::Deferred;
}

/// @brief Vertex Shader を使う Classic Forward の照明で拡散 IBL を評価する
[[nodiscard]] bool uses_diffuse_ibl(const SceneRenderViews &a_views) noexcept
{
    return a_views.diffuseIbl.has_value() && draws_skinned_meshes(a_views) &&
           a_views.geometryMode == SceneGeometryMode::VertexShader;
}

/// @brief 鏡面 IBL を固定の Classic Vertex／Forward 経路で評価する
[[nodiscard]] bool uses_specular_ibl(const SceneRenderViews &a_views) noexcept
{
    return a_views.hasPrefilteredSkybox && a_views.specularIblIntensity > 0.0f && draws_skinned_meshes(a_views) &&
           a_views.geometryMode == SceneGeometryMode::VertexShader;
}

/// @brief 候補全体の設定とは独立に、GPU 間接 Meshlet のために現在の Depth を用意するか調べる
[[nodiscard]] bool uses_meshlet_hiz(const SceneRenderViews &a_views) noexcept
{
    return a_views.gpuMeshletOcclusionCulling && a_views.indirectBuild == SceneIndirectBuild::Gpu &&
           requests_mesh_shader(a_views);
}

/// @brief 同じ選択結果を使って間接描画を組み立てられる場合に GPU 選択を有効にする
[[nodiscard]] bool uses_gpu_selection(const SceneRenderViews &a_views) noexcept
{
    return a_views.frustumCulling == SceneFrustumCulling::GpuSection &&
           a_views.indirectBuild == SceneIndirectBuild::Gpu && a_views.meshMode == SceneMeshMode::Classic &&
           !a_views.isWireframe && (!a_views.useOcclusionCulling || uses_gpu_hiz(a_views));
}

constexpr auto k_noGpuLodGroup = (std::numeric_limits<std::uint32_t>::max)();
constexpr std::uint32_t k_gpuCullObject = 1u;
constexpr std::uint32_t k_gpuCullSection = 2u;
constexpr std::uint32_t k_gpuDistanceLod = 4u;
constexpr std::uint32_t k_gpuAutomaticLod = 8u;

/// @brief LOD0 の Group ごとに選択可能な範囲を保持する。SceneVisibility.hlsl と配置を共有する
struct GpuSelectionRecord final
{
    occlusionBounds objectBounds{};
    occlusionBounds sectionBounds{};
    std::array<std::uint32_t, 4> lodGroups{k_noGpuLodGroup, k_noGpuLodGroup, k_noGpuLodGroup, k_noGpuLodGroup};
    std::array<float, 4> distances{};
    std::array<float, 4> errors{};
    std::uint32_t flags = 0;
    std::array<std::uint32_t, 3> padding{};
};
static_assert(sizeof(GpuSelectionRecord) == 96 && k_maxModelLodLevels == 4);

// HLSL と Command Signature が共有する Buffer Record
struct Candidate final
{
    std::uint32_t transformIndex;
    std::uint32_t groupIndex;
    std::uint32_t materialId;
    // 負の Alpha は Base Color の上書き指定がないことを示す
    std::array<float, 4> baseColorOverride;
};
constexpr std::array<float, 4> k_noBaseColorOverride{0, 0, 0, -1};
struct MeshRange final
{
    std::uint32_t indexCount;
    std::uint32_t firstIndex;
    std::int32_t baseVertex;
    // 上位 Bit は Page の順番、最下位 Bit は 32-bit Index を表す
    std::uint32_t pageAndIndexFormat = 0;
};
struct Page final
{
    std::uint32_t firstGroup;
    std::uint32_t groupCount;
    std::uint32_t firstCommand;
};
struct Batch final
{
    std::uint32_t count;
    std::uint32_t instanceStart;
    std::uint32_t written;
};
struct IndirectDraw final
{
    std::uint32_t instanceStart;
    D3D12_DRAW_INDEXED_ARGUMENTS arguments;
};
struct IndirectMeshDispatch final
{
    std::uint32_t instanceStart;
    std::uint32_t firstMeshlet;
    std::uint32_t meshletCount;
    std::int32_t baseVertex;
    std::uint32_t instanceCount;
    D3D12_DISPATCH_MESH_ARGUMENTS arguments;
};
constexpr std::uint32_t k_meshDispatchWidth = 1024;
constexpr std::uint32_t k_maxMeshDispatchGroups = k_meshDispatchWidth * 4095;
constexpr std::uint32_t k_meshDispatchConstants = 5;
// 1 AS Group が 64 個の Meshlet を判定する。MeshShaderForward.hlsl と同じ幅を使う
constexpr std::uint32_t k_meshCullGroupSize = 64;
constexpr std::uint32_t k_meshletFrustumCull = 1u;
constexpr std::uint32_t k_meshletConeCull = 2u;
constexpr std::uint32_t k_meshletOcclusionCull = 4u;
using meshletEyeRecord = std::array<float, 4>;
constexpr meshletEyeRecord k_invalidMeshletEye{0.0f, 0.0f, 0.0f, -1.0f};
static_assert((k_maxMeshDispatchGroups + k_meshCullGroupSize - 1) / k_meshCullGroupSize <= k_dispatchGroupLimit);
static_assert(sizeof(IndirectMeshDispatch) == 8 * sizeof(std::uint32_t));
static_assert(sizeof(MeshletRange) == 2 * sizeof(std::uint32_t));

// Camera に依存しない World / 法線行列は Scene View と Game View で共有する
struct LightingTransform final
{
    math::float4x4 world;
    std::array<std::array<float, 4>, 3> normalRows{};
};

struct LightingConstants final
{
    math::float3 ambient{};
    std::uint32_t localLightCount = 0;
    math::float3 viewPosition{};
    std::uint32_t flags = 0;
    dx12::ClusterLightParameters clusters;
    std::uint32_t directionalLightCount = 0;
};

// 点・スポット・平行光の後ろに、スポットの角度、影の行列、点光源の深度情報を並べる
struct LightRecord final
{
    math::float3 positionOrDirection;
    float range;
    math::float3 color;
    float intensity;
};

// LightingFrame の flags と一致させる。Camera の復元失敗時も拡散光は描画できる
constexpr std::uint32_t k_lightingEnabled = 1u;
constexpr std::uint32_t k_viewPositionValid = 2u;
constexpr std::uint32_t k_clusteredLighting = 4u;
constexpr std::uint32_t k_directionalShadowEnabled = 8u;
constexpr std::uint32_t k_spotShadowEnabled = 16u;
constexpr std::uint32_t k_pointShadowEnabled = 32u;
constexpr std::uint32_t k_halfLambertDiffuse = 64u;
constexpr std::uint32_t k_diffuseIblEnabled = 128u;
constexpr std::uint32_t k_shadowEnabledMask = k_directionalShadowEnabled | k_spotShadowEnabled | k_pointShadowEnabled;
constexpr std::uint32_t k_directionalShadowLightShift = 8u;
// 影を作る光源の Index は 8～15 bit、スポット光源の件数は 16～31 bit に格納する
constexpr std::uint32_t k_spotLightCountShift = 16u;
constexpr std::uint32_t k_shadowTileSize = 2048;
constexpr std::uint32_t k_spotShadowTileSize = k_shadowTileSize / 2;
constexpr std::uint32_t k_maxSpotShadowCount = 4;
constexpr std::uint32_t k_pointShadowTileSize = 512;
constexpr std::uint32_t k_pointShadowFaceCount = 6;
constexpr std::uint32_t k_shadowAtlasWidth = k_shadowTileSize * 2;
constexpr std::uint32_t k_shadowMatrixRecords = 2;
constexpr std::uint32_t k_maxShadowRecords = (1 + k_maxSpotShadowCount) * k_shadowMatrixRecords + 1;
constexpr std::uint32_t k_diffuseIblRecords = 5;
constexpr std::uint32_t k_lightingDwordCount = sizeof(LightingConstants) / sizeof(std::uint32_t);

static_assert(sizeof(Candidate) == 28 && offsetof(Candidate, baseColorOverride) == 12);
static_assert(sizeof(MeshRange) == 16 && sizeof(Page) == 12 && sizeof(Batch) == 12);
static_assert(sizeof(IndirectDraw) == 24 && offsetof(IndirectDraw, arguments) == 4);
static_assert(sizeof(SceneDebugLine) == 40 && offsetof(SceneDebugLine, color) == 24);
static_assert(sizeof(LightingTransform) == 112 && offsetof(LightingTransform, normalRows) == 64);
static_assert(sizeof(LightingConstants) == 64 && offsetof(LightingConstants, localLightCount) == 12 &&
              offsetof(LightingConstants, viewPosition) == 16 && offsetof(LightingConstants, flags) == 28 &&
              offsetof(LightingConstants, clusters) == 32 &&
              offsetof(LightingConstants, directionalLightCount) == 60);
static_assert(sizeof(dx12::ClusterLightRange) == 8 && sizeof(dx12::ClusterLightParameters) == 28 &&
              sizeof(SceneClusterGrid) == 12 && offsetof(dx12::ClusterLightParameters, grid) == 16);
static_assert(sizeof(LightRecord) == 32 && offsetof(LightRecord, range) == 12 &&
              offsetof(LightRecord, color) == 16 && offsetof(LightRecord, intensity) == 28);
static_assert(sizeof(matrixRecord) == k_shadowMatrixRecords * sizeof(LightRecord));
static_assert(k_pointShadowFaceCount * k_pointShadowTileSize <= k_shadowAtlasWidth);
static_assert(k_maxRenderDirectionalLights <= (1u << (k_spotLightCountShift - k_directionalShadowLightShift)));
static_assert(k_maxRenderSpotLights < (1u << (32u - k_spotLightCountShift)));

/// @brief 距離のある光源を GPU の同じ一覧に並べ、クラスタもその Index を使う
[[nodiscard]] std::size_t local_light_count(const SceneRenderSnapshot &a_snapshot) noexcept
{
    return a_snapshot.pointLights.size() + a_snapshot.spotLights.size();
}

/// @brief 角度の補助レコードまで含め、影の行列が始まる位置を返す
[[nodiscard]] std::size_t light_record_count(const SceneRenderSnapshot &a_snapshot) noexcept
{
    return local_light_count(a_snapshot) + a_snapshot.directionalLights.size() + a_snapshot.spotLights.size();
}

/// @brief 光量のある最初の影付き平行光源を、照明一覧の並び順で選ぶ
[[nodiscard]] bool casts_directional_shadow(const RenderDirectionalLight &a_light) noexcept
{
    return a_light.castsShadow != 0 && a_light.intensity > 0.0f;
}

/// @brief スポットライトも、光量がある最初の指定だけを深度描画に使う
[[nodiscard]] bool casts_spot_shadow(const RenderSpotLight &a_light) noexcept
{
    return a_light.castsShadow != 0 && a_light.intensity > 0.0f;
}

[[nodiscard]] std::optional<math::float4x4> spot_shadow_projection(const RenderSpotLight &a_light);

/// @brief 点光源の影は、影が有効で光量のある最初の点光源に割り当てる
[[nodiscard]] bool casts_point_shadow(const RenderPointLight &a_light) noexcept
{
    return a_light.castsShadow != 0 && a_light.intensity > 0.0f;
}

/// @brief 非一様 Scale と親からの Shear にも法線が接平面と直交する行列を用意する
[[nodiscard]] LightingTransform make_lighting_transform(const math::float4x4 &a_world)
{
    LightingTransform packed{a_world};
    math::double4x4 linear;
    for (std::size_t row = 0; row < 3; ++row)
    {
        for (std::size_t column = 0; column < 3; ++column)
        {
            linear.values[row][column] = a_world.values[row][column];
        }
    }
    // 平行移動は法線に影響しない。逆変換できない形状では環境光のみを適用する
    const auto inverse = math::inverse(linear);
    if (const auto *matrix = inverse.try_value())
    {
        const auto normal = math::transpose(*matrix);
        double largest = 0.0;
        for (std::size_t row = 0; row < 3; ++row)
        {
            for (std::size_t column = 0; column < 3; ++column)
            {
                largest = (std::max)(largest, std::abs(normal.values[row][column]));
            }
        }
        // Pixel 側で正規化するため、全成分を同じ係数で縮めて Float の範囲に収める
        for (std::size_t row = 0; row < 3; ++row)
        {
            for (std::size_t column = 0; column < 3; ++column)
            {
                packed.normalRows[row][column] = static_cast<float>(normal.values[row][column] / largest);
            }
        }
    }
    return packed;
}

/// @brief View の回転・拡縮を戻す基底を、World 座標の大きさに依存せず計算する
[[nodiscard]] Result<math::double4x4> inverse_view_basis(const math::float4x4 &a_view)
{
    // 平行移動を逆行列に含めず、大きい World 座標でも基底だけで残差を判定する
    math::double4x4 basis;
    for (std::size_t row = 0; row < 3; ++row)
    {
        for (std::size_t column = 0; column < 3; ++column)
        {
            basis.values[row][column] = a_view.values[row][column];
        }
    }
    return math::inverse(basis);
}

/// @brief View が表す Camera 原点を復元して、その View の点光源による鏡面反射を有効にする
[[nodiscard]] LightingConstants make_view_lighting(LightingConstants a_lighting, const math::float4x4 &a_view)
{
    const auto inverse = inverse_view_basis(a_view);
    if (!inverse.has_value())
    {
        return a_lighting;
    }
    const auto &translation = a_view.values[3];
    const auto origin = math::transform_direction(math::double3{-translation[0], -translation[1], -translation[2]},
                                                   *inverse.try_value());
    if (const auto *point = origin.try_value(); point &&
        (std::max)({std::abs(point->x), std::abs(point->y), std::abs(point->z)}) <=
            (std::numeric_limits<float>::max)())
    {
        a_lighting.viewPosition = {static_cast<float>(point->x), static_cast<float>(point->y),
                                   static_cast<float>(point->z)};
        a_lighting.flags |= k_viewPositionValid;
    }
    return a_lighting;
}

/// @brief Graphics の Instance Buffer と選択表示が同じ WVP の配置を使う
[[nodiscard]] matrixRecord pack_scene_matrix(const math::float4x4 &a_matrix) noexcept
{
    matrixRecord result{};
    for (std::size_t row = 0; row < a_matrix.values.size(); ++row)
    {
        std::ranges::copy(a_matrix.values[row], result.begin() + row * a_matrix.values[row].size());
    }
    return result;
}

/// @brief Scene、Preview、Play が公開した RGB と強度を GPU に渡せるか確認する
[[nodiscard]] bool valid_light_color(math::float3 a_color, float a_intensity) noexcept
{
    return 0.0f <= a_color.x && a_color.x <= 1.0f && 0.0f <= a_color.y && a_color.y <= 1.0f &&
           0.0f <= a_color.z && a_color.z <= 1.0f && std::isfinite(a_intensity) && a_intensity >= 0.0f;
}

using MeshSphere = MeshBoundingSphere;

/// @brief 全頂点を包む AABB の対角線から球を作る。公開前の Geometry 準備で一度だけ評価する
template <std::ranges::forward_range PositionRange>
[[nodiscard]] MeshSphere make_mesh_sphere(const PositionRange &a_positions) noexcept
{
    auto lower = *std::ranges::begin(a_positions);
    auto upper = lower;
    for (const auto &position : a_positions)
    {
        lower.x = (std::min)(lower.x, position.x);
        lower.y = (std::min)(lower.y, position.y);
        lower.z = (std::min)(lower.z, position.z);
        upper.x = (std::max)(upper.x, position.x);
        upper.y = (std::max)(upper.y, position.y);
        upper.z = (std::max)(upper.z, position.z);
    }
    const double halfX = (double(upper.x) - lower.x) * 0.5;
    const double halfY = (double(upper.y) - lower.y) * 0.5;
    const double halfZ = (double(upper.z) - lower.z) * 0.5;
    return {{lower.x + halfX, lower.y + halfY, lower.z + halfZ},
            std::sqrt(halfX * halfX + halfY * halfY + halfZ * halfZ)};
}

/// @brief 共有 Quad の大きさと切替には、元の頂点を包含する AABB 中心の最小半径を使う
[[nodiscard]] double billboard_radius(std::span<const math::float3> a_positions, math::double3 a_center) noexcept
{
    double squared = 0.0;
    for (const auto &point : a_positions)
    {
        const math::double3 delta{point.x - a_center.x, point.y - a_center.y, point.z - a_center.z};
        squared = (std::max)(squared, math::dot(delta, delta));
    }
    return std::sqrt(squared);
}

// 画面縦半分を 1 とする投影半径。旧 CueEngine の最遠 LOD の既定の閾値に合わせる
constexpr double k_maxBillboardProjectedRadius = 0.012;

/// @brief モデルの最後の距離 LOD を越え、縦方向に十分小さく投影される View で Quad を選ぶ
[[nodiscard]] bool selects_billboard_lod(const MeshSphere &a_bounds, const math::float4x4 &a_wvp,
                                        float a_minimumDistance) noexcept
{
    const auto &m = a_wvp.values;
    const auto centerAt = [&](std::size_t a_column)
    {
        return a_bounds.center.x * m[0][a_column] + a_bounds.center.y * m[1][a_column] +
            a_bounds.center.z * m[2][a_column] + m[3][a_column];
    };
    const auto distance = centerAt(3);
    if (a_bounds.radius <= 0.0 || distance <= 0.0 || distance < a_minimumDistance)
    {
        return false;
    }
    const auto radiusSquared = a_bounds.radius * a_bounds.radius;
    const auto normSquared = [&](std::size_t a_column)
    {
        return double(m[0][a_column]) * m[0][a_column] + double(m[1][a_column]) * m[1][a_column] +
            double(m[2][a_column]) * m[2][a_column];
    };
    const auto maximum = distance * k_maxBillboardProjectedRadius;
    const auto clipZ = centerAt(2);
    return radiusSquared * normSquared(1) < maximum * maximum &&
        clipZ > 0.0 && clipZ * clipZ > radiusSquared * normSquared(2);
}

/// @brief 非一様 Scale から作った Quad 自体も、切替可能な投影サイズ内であることを確認する
[[nodiscard]] bool has_billboard_quad_size(const math::float4x4 &a_quadWvp) noexcept
{
    const auto &m = a_quadWvp.values;
    const auto minW = double(m[3][3]) - std::abs(m[0][3]) - std::abs(m[1][3]);
    const auto yRadius = double(std::abs(m[0][1])) + std::abs(m[1][1]);
    return minW > 0.0 && yRadius < minW * k_maxBillboardProjectedRadius;
}

/// @brief View の基底と Model の境界球を使い、同じ中心でカメラに正対する Quad を作る
[[nodiscard]] std::optional<math::float4x4> make_billboard_world(
    const MeshSphere &a_bounds, const math::float4x4 &a_world, const math::double4x4 &a_viewBasis) noexcept
{
    const auto &m = a_world.values;
    const std::array basis{
        math::double3{m[0][0], m[0][1], m[0][2]},
        math::double3{m[1][0], m[1][1], m[1][2]},
        math::double3{m[2][0], m[2][1], m[2][2]},
    };
    // 最大固有値の行和上界を使い、非一様 Scale と Shear があっても半径を縮め過ぎない
    double maxScaleSquared = 0.0;
    for (const auto &row : basis)
    {
        double rowSum = 0.0;
        for (const auto &column : basis)
        {
            rowSum += std::abs(math::dot(row, column));
        }
        maxScaleSquared = (std::max)(maxScaleSquared, rowSum);
    }
    const double radius = a_bounds.radius * std::sqrt(maxScaleSquared);
    if (radius <= 0.0 || !std::isfinite(radius))
    {
        return std::nullopt;
    }
    const auto center = basis[0] * a_bounds.center.x + basis[1] * a_bounds.center.y +
        basis[2] * a_bounds.center.z + math::double3{m[3][0], m[3][1], m[3][2]};
    math::float4x4 world;
    for (std::size_t row = 0; row < 3; ++row)
    {
        for (std::size_t column = 0; column < 3; ++column)
        {
            world.values[row][column] = static_cast<float>(a_viewBasis.values[row][column] * radius);
        }
    }
    world.values[3] = {static_cast<float>(center.x), static_cast<float>(center.y), static_cast<float>(center.z), 1.0f};
    return math::is_finite(world) ? std::optional{world} : std::nullopt;
}

/// @brief Clip 平面を Mesh の Local 空間で評価し、一つの平面の外側に球全体がある場合だけ除外する
[[nodiscard]] bool outside_frustum(const MeshSphere &a_sphere, const math::float4x4 &a_wvp) noexcept
{
    struct ClipPlane final
    {
        std::size_t column;
        std::size_t other;
        double sign;
    };
    // 行ベクトルの行列なので W ± X、W ± Y、Z、W - Z の各係数は対応する列から取り出せる
    constexpr std::array<ClipPlane, 6> planes{{{3, 0, 1}, {3, 0, -1}, {3, 1, 1},
                                               {3, 1, -1}, {2, 2, 0}, {3, 2, -1}}};
    const std::array<double, 4> center{a_sphere.center.x, a_sphere.center.y, a_sphere.center.z, 1};
    const auto &matrix = a_wvp.values;
    for (const auto &plane : planes)
    {
        std::array<double, 4> coefficients{};
        double distance = 0;
        for (std::size_t row = 0; row < coefficients.size(); ++row)
        {
            coefficients[row] = matrix[row][plane.column] + plane.sign * matrix[row][plane.other];
            distance += coefficients[row] * center[row];
        }
        if (distance >= 0)
        {
            continue;
        }
        // Shader の Float 演算と平面上での丸めを考え、入力項の大きさに応じた余裕を残す
        double magnitude = 0;
        for (std::size_t row = 0; row < coefficients.size(); ++row)
        {
            const double maxLocal = row == 3 ? 1 : std::abs(center[row]) + a_sphere.radius;
            magnitude += maxLocal * (std::abs(matrix[row][plane.column]) +
                                     std::abs(plane.sign * matrix[row][plane.other]));
        }
        constexpr auto k_clipTolerance = 16.0 * (std::numeric_limits<float>::epsilon)();
        const double separation = -distance - k_clipTolerance * magnitude;
        const double normalSquared = coefficients[0] * coefficients[0] + coefficients[1] * coefficients[1] +
                                     coefficients[2] * coefficients[2];
        if (separation > 0 && separation * separation > a_sphere.radius * a_sphere.radius * normalSquared)
        {
            return true;
        }
    }
    return false;
}

/// @brief 描画に使う透視 WVP の X / Y / W が 0 になるローカルの視点を復元する
[[nodiscard]] meshletEyeRecord make_meshlet_eye(const math::float4x4 &a_wvp) noexcept
{
    const auto &m = a_wvp.values;
    const math::double3 x{m[0][0], m[1][0], m[2][0]};
    const math::double3 y{m[0][1], m[1][1], m[2][1]};
    const math::double3 w{m[0][3], m[1][3], m[2][3]};
    const auto cofactorX = math::cross(y, w);
    const auto cofactorY = math::cross(w, x);
    const auto cofactorW = math::cross(x, y);
    const auto det = math::dot(x, cofactorX);
    const auto basisSize = math::length(x) * math::length(y) * math::length(w);
    // 右手系の透視投影は W = -View Z。反転と退化では同じ外向き法線を使えない
    const auto determinantTolerance = basisSize * (64.0 * std::numeric_limits<float>::epsilon());
    if (!std::isfinite(det) || !(det < -determinantTolerance))
    {
        return k_invalidMeshletEye;
    }
    const auto eye = (cofactorX * -double{m[3][0]} + cofactorY * -double{m[3][1]} +
                      cofactorW * -double{m[3][3]}) * (1.0 / det);
    constexpr auto floatMax = (std::numeric_limits<float>::max)();
    if (!math::is_finite(eye) || std::abs(eye.x) > floatMax || std::abs(eye.y) > floatMax || std::abs(eye.z) > floatMax)
    {
        return k_invalidMeshletEye;
    }
    meshletEyeRecord record{static_cast<float>(eye.x), static_cast<float>(eye.y), static_cast<float>(eye.z)};
    const math::double3 packed{record[0], record[1], record[2]};
    const auto residual_bound = [&packed](const math::double3 &a_column, double a_translation) noexcept
    {
        const auto magnitude = std::abs(a_column.x * packed.x) + std::abs(a_column.y * packed.y) +
                               std::abs(a_column.z * packed.z) + std::abs(a_translation);
        return std::abs(math::dot(packed, a_column) + a_translation) +
            (64.0 * std::numeric_limits<double>::epsilon()) * magnitude;
    };
    // 格納後の Float 視点の残差を逆基底で距離に戻し、GPU 側で球の半径に加える
    const auto margin = (residual_bound(x, m[3][0]) * math::length(cofactorX) +
                         residual_bound(y, m[3][1]) * math::length(cofactorY) +
                         residual_bound(w, m[3][3]) * math::length(cofactorW)) / -det;
    if (!std::isfinite(margin) || margin >= floatMax)
    {
        return k_invalidMeshletEye;
    }
    record[3] = std::nextafter(static_cast<float>(margin), std::numeric_limits<float>::infinity());
    return std::isfinite(record[3]) ? record : k_invalidMeshletEye;
}

/// @brief MeshPool の頂点と同じ Fence で公開し、GPU 枠が描画完了まで保持する
struct SceneMeshlets final
{
    std::shared_ptr<dx12::DX12GpuResource> data;
    std::array<std::uint64_t, 3> geometryOffsets{};
    std::uint64_t boundsOffset = 0;
    std::uint64_t conesOffset = 0;
    std::vector<MeshletRange> sections;
};

/// @brief Project Mesh の Pool Handle を複数の公開世代で共有する
/// Backend が Pool を所有し、記録済み GPU Frame の Lease は退役後も転送・描画完了まで有効
/// @brief Model 世代が保持する元頂点の重みと Render Thread 専用の姿勢計算
struct SceneSkin final
{
    std::unique_ptr<SkeletalAnimation> animation;
    std::unique_ptr<dx12::DX12GpuResource> influences;
};

struct RegisteredMesh final
{
    /// @brief 同じ Geometry を再登録した場合の比較に CPU 正本を保持する
    RegisteredMesh(IMeshPool &a_pool, std::shared_ptr<const MeshData> a_source,
                   std::span<const SceneMeshSection> a_sections, std::span<const ModelLodLevel> a_levels = {})
        : pool(a_pool), source(std::move(a_source)), lodLevels(a_levels.begin(), a_levels.end())
    {
        ranges.reserve(a_sections.size());
        for (const auto &section : a_sections)
        {
            ranges.push_back({section.firstIndex, section.indexCount});
        }
    }

    /// @brief 最後の公開世代が参照を返した時点で、新規 Lease の取得を止める
    ~RegisteredMesh()
    {
        if (handle.is_valid())
        {
            auto retired = pool.retire(handle);
            if (!retired.has_value())
                report_log_error("SceneRenderer.retire_mesh", *retired.try_error(), LogLevel::Error);
        }
    }

    /// @brief Render Thread が初めて Hi-Z に使う時だけ不変 Geometry の遮蔽候補を抽出する
    [[nodiscard]] std::span<const dx12::SceneOccluderTriangle> occluder_triangles() const
    {
        if (!occluders)
        {
            occluders = dx12::select_scene_occluders(*source);
        }
        return *occluders;
    }

    IMeshPool &pool;
    std::shared_ptr<const MeshData> source;
    std::shared_ptr<const MeshletBounds> meshletBounds;
    std::shared_ptr<const SceneMeshlets> meshlets;
    SceneSkin skin;
    std::vector<MeshIndexRange> ranges;
    std::vector<ModelLodLevel> lodLevels;
    std::vector<meshSectionLods> lods;
    bool lodPrepared = false;
    MeshSphere bounds;
    double billboardRadius = 0.0;
    MeshHandle handle;
    mutable std::optional<std::vector<dx12::SceneOccluderTriangle>> occluders;
};

/// @brief 描画範囲は公開世代ごとに所有し、同じ Geometry なら Pool Handle を共有する
struct SceneMeshEntry final
{
    std::shared_ptr<const RegisteredMesh> geometry;
    std::vector<SceneMeshSection> sections;
    std::vector<MeshSphere> sectionBounds;
    std::vector<SceneModelMeshRange> modelMeshes;
    std::vector<MeshSphere> modelMeshBounds;
};

/// @brief 個別 Model Mesh にはその区画の球を、Model 全体には頂点から求めた半径を使う
[[nodiscard]] MeshSphere billboard_bounds(const SceneMeshEntry &a_mesh,
                                          std::optional<std::uint32_t> a_modelMeshIndex) noexcept
{
    if (a_modelMeshIndex)
    {
        return a_mesh.modelMeshBounds[*a_modelMeshIndex];
    }
    return {a_mesh.geometry->bounds.center, a_mesh.geometry->billboardRadius};
}

/// @brief 明示した距離 LOD を使う場合、その最終段より手前に Billboard を持ち込まない
[[nodiscard]] float last_billboard_distance(const SceneMeshEntry &a_mesh, const SceneRenderViews &a_views) noexcept
{
    const auto &levels = a_mesh.geometry->lodLevels;
    return a_views.useAuthoredLods && !levels.empty() ? levels.back().switchDistanceMeters : 0.0f;
}

using sceneMeshSet = std::map<std::string, SceneMeshEntry, std::less<>>;

/// @brief Section 列を構成する元 Index の連続範囲を返す。Section 列は空でないことを前提とする
[[nodiscard]] MeshIndexRange section_index_range(std::span<const SceneMeshSection> a_sections) noexcept
{
    const auto first = a_sections.front().firstIndex;
    const auto &last = a_sections.back();
    return {first, last.firstIndex - first + last.indexCount};
}

/// @brief Index 範囲が実際に参照する頂点だけから、共有頂点列の局所 Bounds を作る
[[nodiscard]] MeshSphere build_index_bounds(const MeshData &a_mesh, MeshIndexRange a_range) noexcept
{
    const auto positions = a_mesh.positions();
    const auto calculate = [&](auto a_indices)
    {
        const auto indexed = a_indices.subspan(a_range.firstIndex, a_range.indexCount) |
            std::views::transform([positions](auto a_index) { return positions[a_index]; });
        return make_mesh_sphere(indexed);
    };
    return a_mesh.index_format() == MeshIndexFormat::Uint16 ? calculate(a_mesh.indices16())
                                                           : calculate(a_mesh.indices32());
}

/// @brief 連続した範囲を ModelMesh に分け、各区画を一つの ModelMesh だけに所属させる
[[nodiscard]] bool valid_model_meshes(std::span<const SceneModelMeshRange> a_meshes, std::size_t a_sectionCount,
                                     std::size_t a_vertexCount) noexcept
{
    if (a_meshes.empty())
    {
        return true;
    }
    std::size_t nextSection = 0;
    std::size_t nextVertex = 0;
    for (const auto &mesh : a_meshes)
    {
        if (mesh.firstSection != nextSection || mesh.sectionCount == 0 ||
            mesh.sectionCount > a_sectionCount - nextSection || mesh.firstVertex != nextVertex ||
            mesh.vertexCount == 0 || mesh.vertexCount > a_vertexCount - nextVertex)
        {
            return false;
        }
        nextSection += mesh.sectionCount;
        nextVertex += mesh.vertexCount;
    }
    return nextSection == a_sectionCount && nextVertex == a_vertexCount;
}

/// @brief 公開時に検証した ModelMesh が描画できる区画を借用する
[[nodiscard]] std::span<const SceneMeshSection> object_sections(const SceneMeshEntry &a_entry,
                                                               std::optional<std::uint32_t> a_modelMesh) noexcept
{
    const std::span sections{a_entry.sections};
    if (!a_modelMesh)
    {
        return sections;
    }
    const auto &range = a_entry.modelMeshes[*a_modelMesh];
    return sections.subspan(range.firstSection, range.sectionCount);
}

/// @brief Material だけ変わった場合、同じ Index 範囲の Bounds を再利用できるか調べる
[[nodiscard]] bool same_section_ranges(std::span<const SceneMeshSection> a_left,
                                       std::span<const SceneMeshSection> a_right)
{
    return std::ranges::equal(a_left, a_right, [](const auto &a_lhs, const auto &a_rhs)
    {
        return a_lhs.firstIndex == a_rhs.firstIndex && a_lhs.indexCount == a_rhs.indexCount;
    });
}

/// @brief Asset を読み直しても同じ値なら、現在の GPU Upload と Page を再利用できる
bool is_same_geometry(const MeshData &a_left, const MeshData &a_right)
{
    return &a_left == &a_right ||
           (a_left.skin() == a_right.skin() && a_left.index_format() == a_right.index_format() &&
            std::ranges::equal(a_left.positions(), a_right.positions()) &&
            std::ranges::equal(a_left.normals(), a_right.normals()) &&
            std::ranges::equal(a_left.uv0(), a_right.uv0()) &&
            std::ranges::equal(a_left.indices16(), a_right.indices16()) &&
            std::ranges::equal(a_left.indices32(), a_right.indices32()));
}

/// @brief MeshPass が使用する全頂点 Stream と Index が揃っているか確認する
[[nodiscard]] bool has_geometry(const MeshData &a_mesh) noexcept
{
    return !a_mesh.positions().empty() && !a_mesh.normals().empty() && !a_mesh.uv0().empty() &&
           a_mesh.index_count() != 0;
}

/// @brief 全 Index を重複なく使う場合にだけ、通常描画と選択 Mask が同じ Geometry を使用できる
[[nodiscard]] bool valid_sections(std::span<const SceneMeshSection> a_sections, std::uint32_t a_indexCount) noexcept
{
    if (a_sections.empty())
    {
        return true;
    }
    if (a_sections.size() > k_maxDraws)
    {
        return false;
    }
    std::uint32_t nextIndex = 0;
    for (const auto &section : a_sections)
    {
        if (section.firstIndex != nextIndex || section.indexCount == 0 || section.indexCount % 3 != 0 ||
            section.indexCount > a_indexCount - nextIndex ||
            (section.materialSlotId != k_defaultSlotId && !is_valid_uuid_text(section.materialSlotId)) ||
            (section.materialAssetId && section.materialAssetId->empty()))
        {
            return false;
        }
        nextIndex += section.indexCount;
    }
    return nextIndex == a_indexCount;
}

/// @brief Slot の上書きを優先し、旧 MaterialComponent は default Slot のみに引き継ぐ
[[nodiscard]] std::optional<std::string_view> resolve_material(const RenderObjectData &a_object,
                                                              const SceneMeshSection *a_section) noexcept
{
    const std::string_view slotId = a_section ? std::string_view(a_section->materialSlotId) : k_defaultSlotId;
    const auto override = std::ranges::find_if(a_object.materialSlotOverrides, [slotId](const auto &a_override)
    {
        return a_override.slotId == slotId;
    });
    if (override != a_object.materialSlotOverrides.end())
    {
        return std::string_view(override->materialAssetId);
    }
    if (slotId == k_defaultSlotId && a_object.materialId)
    {
        return std::string_view(*a_object.materialId);
    }
    if (a_section && a_section->materialAssetId)
    {
        return std::string_view(*a_section->materialAssetId);
    }
    return std::nullopt;
}

/// @brief 準備中の Mesh 世代と、Copy Queue に提出する新規 Geometry を所有する
struct SceneMeshUpdate final
{
    std::shared_ptr<sceneMeshSet> meshes;
    std::vector<std::shared_ptr<RegisteredMesh>> uploads;
    std::size_t nextUpload = 0;
};

/// @brief 全定義を検証し、現在の世代と同一の Geometry は再利用する
Result<SceneMeshUpdate> prepare_mesh_update(IMeshPool &a_pool, const sceneMeshSet &a_current,
                                          std::span<const SceneMeshDesc> a_meshes)
{
    using R = Result<SceneMeshUpdate>;
    try
    {
        SceneMeshUpdate update;
        update.meshes = std::make_shared<sceneMeshSet>();
        for (const auto &asset : a_meshes)
        {
            // 起動時に登録する Cube のみ別管理とし、他の組み込み形状は通常の Scene Mesh 世代に載せる
            if (!is_valid_mesh_asset_id(asset.assetId) || asset.assetId == k_cubeMeshId ||
                !asset.mesh || !has_geometry(*asset.mesh) ||
                !valid_sections(asset.sections, asset.mesh->index_count()) ||
                !valid_model_meshes(asset.modelMeshes, asset.sections.size(), asset.mesh->positions().size()) ||
                !is_valid_model_lod_levels(asset.lodLevels) ||
                !update.meshes->try_emplace(asset.assetId).second)
            {
                return R::failure(
                    {ErrorCategory::InvalidArgument, "SceneRenderer.mesh_definition:" + asset.assetId});
            }
            auto &registration = update.meshes->at(asset.assetId);
            registration.sections = asset.sections;
            registration.modelMeshes = asset.modelMeshes;
            const auto previous = a_current.find(asset.assetId);
            if (previous != a_current.end() && same_section_ranges(registration.sections, previous->second.sections) &&
                previous->second.geometry->lodLevels == asset.lodLevels &&
                is_same_geometry(*previous->second.geometry->source, *asset.mesh))
            {
                registration.geometry = previous->second.geometry;
                registration.sectionBounds = previous->second.sectionBounds;
            }
            else
            {
                registration.sectionBounds.reserve(asset.sections.size());
                for (const auto &section : asset.sections)
                {
                    registration.sectionBounds.push_back(
                        build_index_bounds(*asset.mesh, {section.firstIndex, section.indexCount}));
                }
                auto uploaded = std::make_shared<RegisteredMesh>(a_pool, asset.mesh, asset.sections, asset.lodLevels);
                registration.geometry = uploaded;
                update.uploads.push_back(std::move(uploaded));
            }
            if (previous != a_current.end() && registration.geometry == previous->second.geometry &&
                registration.modelMeshes == previous->second.modelMeshes)
            {
                registration.modelMeshBounds = previous->second.modelMeshBounds;
                continue;
            }
            registration.modelMeshBounds.reserve(asset.modelMeshes.size());
            const std::span sections{asset.sections};
            for (const auto &modelMesh : asset.modelMeshes)
            {
                registration.modelMeshBounds.push_back(modelMesh.sectionCount == 1
                    ? registration.sectionBounds[modelMesh.firstSection]
                    : build_index_bounds(*asset.mesh,
                        section_index_range(sections.subspan(modelMesh.firstSection, modelMesh.sectionCount))));
            }
        }
        return R::success(std::move(update));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneRenderer.mesh_allocation"});
    }
}

/// @brief Meshlet Bounds の確保に失敗した場合も、既存の区画 Bounds で描けるようにする
[[nodiscard]] std::shared_ptr<const MeshletBounds> prepare_meshlet_bounds(
    const MeshData &a_mesh, std::span<const MeshIndexRange> a_ranges, std::stop_token a_stop = {})
{
    try
    {
        auto bounds = build_meshlet_bounds(a_mesh, a_ranges, a_stop);
        if (bounds.has_value() && !bounds.try_value()->spheres.empty())
        {
            return std::make_shared<const MeshletBounds>(bounds.take_value());
        }
    }
    catch (const std::bad_alloc &)
    {
        // 描画資源の公開は続け、区画全体の Bounds を使う
    }
    return {};
}

/// @brief 作業 Thread が準備した VB／IB と Bounds、LOD の選択情報を公開側へ渡す
struct PreparedSceneMesh final
{
    dx12::DX12PreparedMeshUpload upload;
    MeshSphere bounds;
    double billboardRadius;
    std::vector<meshSectionLods> lods;
    std::shared_ptr<const MeshletBounds> meshletBounds;
    std::shared_ptr<const SceneMeshlets> meshlets;
    SceneSkin skin;
};

/// @brief 静止頂点と同じ並びの重みを一度だけ GPU から読めるようにする
[[nodiscard]] Result<SceneSkin> prepare_scene_skin(ID3D12Device &a_device, const MeshData &a_mesh)
{
    using skinResult = Result<SceneSkin>;
    const auto &skin = a_mesh.skin();
    if (!skin || skin->clips.empty())
    {
        return skinResult::success({});
    }
    auto animation = SkeletalAnimation::create(skin->joints, skin->clips);
    if (!animation.has_value())
    {
        return skinResult::failure(*animation.try_error());
    }
    // HLSL の uint2 は 4 本の 16 bit Joint 番号を格納し、その直後に 4 重みを読む
    static_assert(sizeof(SkinVertex) == 24 && offsetof(SkinVertex, weights) == 8);
    const auto bytes = std::as_bytes(std::span{skin->vertices});
    auto buffer = dx12::DX12GpuResource::create_buffer(
        a_device, {bytes.size(), GpuMemoryUsage::Upload}, L"CueEngine Scene Skin Influences");
    if (!buffer.has_value())
    {
        return skinResult::failure(*buffer.try_error());
    }
    auto written = (*buffer.try_value())->write(0, bytes);
    if (!written.has_value())
    {
        return skinResult::failure(*written.try_error());
    }
    return skinResult::success({animation.take_value(), buffer.take_value()});
}

/// @brief CPU 側の詰め直し結果を返し、Fence まで必要な Upload Buffer の予約だけを残す
void release_packed_scene_mesh(PackedMeshLods &a_lod, dx12::DX12PreparedMeshUpload &a_upload) noexcept
{
    if (!a_lod.packedMesh)
    {
        return;
    }
    a_lod.packedMesh.reset();
    std::uint64_t uploadBytes = 0;
    for (const auto &staging : a_upload.staging)
    {
        if (staging)
        {
            uploadBytes += staging->buffer_size();
        }
    }
    a_upload.reservation.shrink(uploadBytes);
}

/// @brief Meshlet の形状とカリング用データを同じ Copy Fence で公開する
[[nodiscard]] Result<std::shared_ptr<const SceneMeshlets>> prepare_scene_meshlets(
    ID3D12Device &a_device, const MeshData &a_mesh, std::span<const MeshIndexRange> a_ranges,
    PackedMeshLods &a_lod, std::span<const std::uint32_t> a_sharedLodIndices,
    dx12::DX12PreparedMeshUpload &a_upload, std::stop_token a_stop,
    const std::shared_ptr<dx12::SceneUploadBudget> &a_budget)
{
    using R = Result<std::shared_ptr<const SceneMeshlets>>;
    try
    {
        std::vector<MeshIndexRange> ranges;
        if (a_lod.packedMesh || !a_sharedLodIndices.empty())
        {
            ranges.assign(a_ranges.begin(), a_ranges.end());
            if (ranges.empty())
            {
                ranges.push_back({0, a_mesh.index_count()});
            }
            for (auto &section : a_lod.sections)
            {
                for (auto &level : section)
                {
                    if (level.indices.indexCount != 0)
                    {
                        level.meshletSection = ranges.size();
                        ranges.push_back(level.indices);
                    }
                }
            }
            a_ranges = ranges;
        }
        // Mesh Shader も Indexed Draw と同じ頂点番号を使い、Page 上の BaseVertex を共有する
        auto built = build_meshlet_geometry(a_lod.packedMesh ? *a_lod.packedMesh : a_mesh, a_ranges, a_stop,
                                            a_sharedLodIndices);
        release_packed_scene_mesh(a_lod, a_upload);
        if (!built.has_value())
        {
            return R::failure(*built.try_error());
        }
        auto geometry = built.take_value();
        const std::array payloads = {std::as_bytes(std::span{geometry.meshlets}),
                                     std::as_bytes(std::span{geometry.vertexIndices}),
                                     std::as_bytes(std::span{geometry.triangles}),
                                     std::as_bytes(std::span{geometry.bounds}),
                                     std::as_bytes(std::span{geometry.cones})};
        auto meshlets = std::make_shared<SceneMeshlets>();
        std::array<std::uint64_t, payloads.size()> offsets{};
        std::uint64_t bytes = 0;
        for (std::size_t index = 0; index < payloads.size(); ++index)
        {
            // 連続したデータを別々の Root SRV として参照する
            bytes = (bytes + 15u) & ~std::uint64_t{15};
            offsets[index] = bytes;
            bytes += payloads[index].size();
        }
        auto reservation = dx12::SceneUploadReservation::create(a_budget, bytes);
        if (!reservation.has_value())
        {
            return R::failure(*reservation.try_error());
        }
        auto target = dx12::DX12GpuResource::create_buffer(a_device, {bytes}, L"CueEngine Scene Meshlets");
        if (!target.has_value())
        {
            return R::failure(*target.try_error());
        }
        auto staging = dx12::DX12GpuResource::create_buffer(
            a_device, {bytes, GpuMemoryUsage::Upload}, L"CueEngine Scene Meshlet Upload");
        if (!staging.has_value())
        {
            return R::failure(*staging.try_error());
        }
        for (std::size_t index = 0; index < payloads.size(); ++index)
        {
            auto written = (*staging.try_value())->write(offsets[index], payloads[index]);
            if (!written.has_value())
            {
                return R::failure(*written.try_error());
            }
        }
        std::copy_n(offsets.begin(), meshlets->geometryOffsets.size(), meshlets->geometryOffsets.begin());
        meshlets->boundsOffset = offsets[3];
        meshlets->conesOffset = offsets[4];
        meshlets->data = target.take_value();
        meshlets->sections = std::move(geometry.sections);
        a_upload.auxiliaryReservation = reservation.take_value();
        a_upload.auxiliaryStaging = staging.take_value();
        a_upload.auxiliaryDestination = meshlets->data;
        return R::success(std::move(meshlets));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneRenderer.meshlet_allocation"});
    }
}

/// @brief 待てば回復する予算不足やキャンセルを除き、転送形式の切り替えを試せる上限を判定する
[[nodiscard]] bool exceeds_mesh_upload_limit(const Error &a_error) noexcept
{
    return a_error.operation == "SceneRenderer.upload_budget" || a_error.operation == "DX12MeshPool.upload.mesh" ||
           a_error.operation == "DX12MeshPool.upload.lod_indices";
}

/// @brief LOD を詰めた頂点と Index を一つの MeshPool 転送にまとめる
[[nodiscard]] Result<PreparedSceneMesh> prepare_scene_mesh(
    ID3D12Device &a_device, const MeshData &a_mesh, std::span<const MeshIndexRange> a_ranges,
    bool a_includeLod, bool a_includeMeshlets, std::stop_token a_stop = {},
    const std::shared_ptr<dx12::SceneUploadBudget> &a_budget = {},
    std::span<const ModelLodLevel> a_levels = {})
{
    using R = Result<PreparedSceneMesh>;
    auto skin = prepare_scene_skin(a_device, a_mesh);
    if (!skin.has_value())
    {
        return R::failure(*skin.try_error());
    }
    if (skin.try_value()->animation)
    {
        // 変形に使う頂点番号を保つ。基準姿勢の LOD や Meshlet Bounds は使わない
        a_includeLod = false;
        a_includeMeshlets = false;
        a_levels = {};
    }
    PackedMeshLods lod;
    if (a_includeLod || !a_levels.empty())
    {
        auto generated = build_packed_mesh_lods(a_mesh, a_ranges, a_stop, a_levels);
        if (!generated.has_value() && (!a_levels.empty() || generated.try_error()->operation != "MeshLod.allocation"))
        {
            return R::failure(std::move(*generated.try_error()));
        }
        if (generated.has_value())
        {
            lod = generated.take_value();
        }
    }
    auto upload = dx12::prepare_mesh_upload(a_device, lod.packedMesh ? *lod.packedMesh : a_mesh,
                                           a_stop, a_budget, a_mesh.index_count());
    MeshLodIndices sharedLod;
    if (!upload.has_value() && lod.packedMesh && exceeds_mesh_upload_limit(*upload.try_error()))
    {
        // Vertex を複製できないときも、元 VB を参照する LOD で指定された統合方法を使う
        lod = {};
        auto generated = build_mesh_lod_indices(a_mesh, a_ranges, a_stop, a_levels);
        if (!generated.has_value() && (!a_levels.empty() || generated.try_error()->operation != "MeshLod.allocation"))
        {
            return R::failure(std::move(*generated.try_error()));
        }
        if (generated.has_value())
        {
            sharedLod = generated.take_value();
            lod.sections = std::move(sharedLod.sections);
        }
        upload = dx12::prepare_mesh_upload(a_device, a_mesh, a_stop, a_budget, 0, sharedLod.appendedIndices);
    }
    if (!upload.has_value() && a_levels.empty() && !sharedLod.appendedIndices.empty() &&
        exceeds_mesh_upload_limit(*upload.try_error()))
    {
        // 詳細度を加えた転送だけが予算を超える場合、元 Geometry の公開を優先する
        lod = {};
        sharedLod = {};
        upload = dx12::prepare_mesh_upload(a_device, a_mesh, a_stop, a_budget);
    }
    if (!upload.has_value())
    {
        return R::failure(std::move(*upload.try_error()));
    }
    // LOD の差し替えは元 Geometry の Meshlet Bounds を引き継いでいる
    auto bounds = a_includeLod ? nullptr : prepare_meshlet_bounds(a_mesh, a_ranges, a_stop);
    std::shared_ptr<const SceneMeshlets> meshlets;
    if (a_includeMeshlets && !a_includeLod && !a_stop.stop_requested())
    {
        auto prepared = prepare_scene_meshlets(a_device, a_mesh, a_ranges, lod, sharedLod.appendedIndices,
                                               *upload.try_value(), a_stop, a_budget);
        if (prepared.has_value())
        {
            meshlets = prepared.take_value();
        }
        else if (!a_stop.stop_requested())
        {
            // 追加データを用意できない Mesh は既存の Indexed Draw で描く
            report_log_error("SceneRenderer.prepare_meshlets", *prepared.try_error(), LogLevel::Warning);
        }
    }
    release_packed_scene_mesh(lod, *upload.try_value());
    if (a_stop.stop_requested())
    {
        return R::failure({ErrorCategory::InvalidState, "SceneRenderer.mesh_preparation_cancelled"});
    }
    const auto meshBounds = make_mesh_sphere(a_mesh.positions());
    return R::success({upload.take_value(), meshBounds, billboard_radius(a_mesh.positions(), meshBounds.center),
                       std::move(lod.sections), std::move(bounds), std::move(meshlets), skin.take_value()});
}

/// @brief 起動や Editor で、すべての Copy 完了後に次の Mesh 世代を返す
Result<std::shared_ptr<const sceneMeshSet>>
prepare_meshes(dx12::DX12MeshPool &a_pool, const sceneMeshSet &a_current, std::span<const SceneMeshDesc> a_meshes,
               ID3D12Device &a_device, bool a_includeMeshlets)
{
    using R = Result<std::shared_ptr<const sceneMeshSet>>;
    auto prepared = prepare_mesh_update(a_pool, a_current, a_meshes);
    if (!prepared.has_value())
    {
        return R::failure(*prepared.try_error());
    }
    auto update = prepared.take_value();
    for (auto &mesh : update.uploads)
    {
        auto data = prepare_scene_mesh(a_device, *mesh->source, mesh->ranges, false, a_includeMeshlets, {}, {},
                                       mesh->lodLevels);
        if (!data.has_value())
        {
            return R::failure(*data.try_error());
        }
        auto preparedMesh = data.take_value();
        auto handle = a_pool.upload_unpublished(std::move(preparedMesh.upload));
        if (!handle.has_value())
        {
            return R::failure(*handle.try_error());
        }
        mesh->handle = handle.take_value();
        auto ready = a_pool.wait_ready(mesh->handle);
        if (!ready.has_value())
        {
            return R::failure(*ready.try_error());
        }
        mesh->bounds = preparedMesh.bounds;
        mesh->billboardRadius = preparedMesh.billboardRadius;
        mesh->lods = std::move(preparedMesh.lods);
        mesh->lodPrepared = !mesh->lodLevels.empty();
        mesh->meshletBounds = std::move(preparedMesh.meshletBounds);
        mesh->meshlets = std::move(preparedMesh.meshlets);
        mesh->skin = std::move(preparedMesh.skin);
    }
    if (!update.uploads.empty())
    {
        a_pool.publish_upload_pages();
    }
    return R::success(std::move(update.meshes));
}

/// @brief Job の結果と停止要求を保持する。Job 本体は Renderer を借用しない
template <class T> struct ScenePreparation final
{
    JobHandle job;
    std::stop_source stop;
    std::shared_ptr<T> output;
};

/// @brief Worker 側で候補を準備し、Job の終端状態で所有値を受け渡せるようにする
template <class T, class Prepare>
Result<ScenePreparation<T>> start_scene_preparation(JobSystem &a_jobs, Prepare a_prepare)
{
    using R = Result<ScenePreparation<T>>;
    try
    {
        ScenePreparation<T> preparation{{}, {}, std::make_shared<T>()};
        auto submitted = a_jobs.submit(
            [prepare = std::move(a_prepare), stop = preparation.stop,
             output = preparation.output](std::stop_token a_jobStop) mutable
            {
                const std::stop_callback forwardStop(a_jobStop, [&stop]() { stop.request_stop(); });
                auto prepared = prepare(stop.get_token());
                if (!prepared.has_value())
                {
                    return Result<void>::failure(std::move(*prepared.try_error()));
                }
                *output = prepared.take_value();
                return Result<void>::success();
            });
        if (!submitted.has_value())
        {
            return R::failure(std::move(*submitted.try_error()));
        }
        preparation.job = submitted.take_value();
        return R::success(std::move(preparation));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SceneRenderer.asset_preparation.allocation"});
    }
}

/// @brief Job の結果を受け取ってよい終端状態か、待たずに確認する
Result<bool> is_preparation_finished(JobSystem &a_jobs, const JobHandle &a_job)
{
    const auto status = a_jobs.status(a_job);
    if (!status.has_value())
    {
        return Result<bool>::failure(*status.try_error());
    }
    const auto phase = *status.try_value();
    return Result<bool>::success(phase != JobStatus::Pending && phase != JobStatus::Running);
}

/// @brief Worker が準備した転送元と、後続 Frame の可視判定で使う値を一緒に Owner に戻す
/// @brief 片方だけ完了しても公開せず、Scene が実体化するまで両方を保持する
struct SceneAssetUpdate final
{
    SceneMeshUpdate meshes;
    dx12::SceneMaterialUpdate materials;
    JobSystem *jobs = nullptr;
    std::optional<ScenePreparation<dx12::SceneMaterialUpdate>> materialPreparation;
    std::optional<ScenePreparation<PreparedSceneMesh>> meshPreparation;
    bool isLodOnly = false;
    bool isCancelled = false;
    bool isReady = false;

    /// @brief Job が所有する資源を強制解放せず、残っている CPU 準備の停止を要求する
    void stop_preparation() noexcept
    {
        if (materialPreparation)
        {
            materialPreparation->stop.request_stop();
        }
        if (meshPreparation)
        {
            meshPreparation->stop.request_stop();
        }
    }
};

struct SceneRendererState final
{
    /// @brief Renderer の生成時に Texture の常駐予算と未使用資源の保持方針を固定する
    explicit SceneRendererState(std::uint64_t a_textureBudgetBytes, bool a_useExtendedTextureTable,
                                bool a_keepUnusedTextures, bool a_supportsModern, bool a_supportsMeshShader)
        : texturePool(a_textureBudgetBytes, a_useExtendedTextureTable),
          uploadBudget(std::make_shared<dx12::SceneUploadBudget>(scene_upload_limit(a_textureBudgetBytes))),
          keepUnusedTextures(a_keepUnusedTextures), supportsModern(a_supportsModern),
          supportsMeshShader(a_supportsMeshShader)
    {
    }

    /// @brief 公開時点の Mesh と Material の世代を Scene の値と一緒に固定する
    struct PublishedFrame final
    {
        std::uint64_t frameNumber;
        std::uint32_t candidateCount;
        std::uint32_t candidateCapacity;
        SceneRenderSnapshot snapshot;
        SceneRenderViews views;
        std::shared_ptr<const sceneMeshSet> meshAssets;
        std::shared_ptr<const dx12::SceneMaterialSet> materials;
        bool hasSkinnedMeshes = false;
        bool hasTranslucentMaterials = false;
    };

    std::mutex mutex;
    dx12::DX12MeshPool *meshes = nullptr;
    dx12::DX12Backend *backend = nullptr;
    const dx12::DX12ResourceContext *resources = nullptr;
    MeshHandle cube;
    MeshHandle billboard;
    std::shared_ptr<const SceneMeshlets> cubeMeshlets;
    std::shared_ptr<const SceneMeshlets> billboardMeshlets;
    MeshSphere cubeBounds;
    MeshSphere billboardBounds;
    std::vector<dx12::SceneOccluderTriangle> cubeOccluders;
    std::shared_ptr<const sceneMeshSet> meshAssets;
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    dx12::DX12TexturePool texturePool;
    const std::shared_ptr<dx12::SceneUploadBudget> uploadBudget;
    const bool keepUnusedTextures;
    const bool supportsModern;
    const bool supportsMeshShader;
    std::optional<dx12::SceneMaterialUpdate> materialUpdate;
    dx12::SceneAssetTransferCounts assetTransfers;
    std::map<std::uint64_t, PublishedFrame> pending;
    std::optional<PublishedFrame> active;
    std::optional<std::uint64_t> lastPublished;
    bool isStopped = false;
    bool isRendering = false;
};

enum Buffer
{
    Transforms,
    Candidates,
    MeshRanges,
    Pages,
    LightingTransforms,
    Lights,
    Batches,
    Instances,
    Arguments,
    CommandCounts,
    HiZBounds,
    HiZVisibility,
    HiZCellBounds,
    HiZCellIndices,
    HiZCellVisibility,
    GpuSelectionInputs,
    GpuSelectedGroups,
    MeshletRanges,
    MeshArguments,
    MeshCommandCounts,
    MeshletLocalEyes,
    BufferCount,
};

struct BufferSpec final
{
    const char *name;
    GpuBufferDesc desc;
};
constexpr std::array<BufferSpec, BufferCount> k_buffers = {{
    {"Scene.Transforms", {sizeof(matrixRecord), GpuMemoryUsage::Default, true}},
    {"Scene.Candidates", {sizeof(Candidate)}},
    {"Scene.MeshRanges", {sizeof(MeshRange)}},
    {"Scene.Pages", {sizeof(Page)}},
    {"Scene.LightingTransforms", {sizeof(LightingTransform)}},
    {"Scene.Lights", {sizeof(LightRecord)}},
    {"Scene.Batches", {k_depthBins * sizeof(Batch), GpuMemoryUsage::Default, true}},
    {"Scene.Instances", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.IndirectArguments", {sizeof(IndirectDraw), GpuMemoryUsage::Default, true}},
    {"Scene.IndirectCounts", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.HiZ.Bounds", {sizeof(occlusionBounds)}},
    {"Scene.HiZ.Visibility", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.HiZ.CellBounds", {sizeof(occlusionBounds)}},
    {"Scene.HiZ.CellIndices", {sizeof(std::uint32_t)}},
    {"Scene.HiZ.CellVisibility", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.Visibility.Inputs", {96}},
    {"Scene.Visibility.SelectedGroups", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.MeshletRanges", {sizeof(MeshletRange)}},
    {"Scene.MeshDispatchArguments", {sizeof(IndirectMeshDispatch), GpuMemoryUsage::Default, true}},
    {"Scene.MeshDispatchCounts", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.MeshletLocalEyes", {sizeof(meshletEyeRecord)}},
}};
constexpr std::size_t k_viewCount = 2;
constexpr std::array k_sharedUploadBuffers = {MeshRanges, Pages, LightingTransforms, Lights};
constexpr std::uint32_t k_lightingRootIndex = 6;
constexpr std::uint32_t k_lightingTransformsRootIndex = 7;
constexpr std::uint32_t k_lightsRootIndex = 8;
constexpr std::uint32_t k_clusterRangesRootIndex = 9;
constexpr std::uint32_t k_clusterLightIndicesRootIndex = 10;
constexpr std::uint32_t k_meshSrvsRootIndex = 11;
constexpr std::uint32_t k_meshCullBoundsRootIndex = 17;
constexpr std::uint32_t k_meshCullFlagsRootIndex = 18;
constexpr std::uint32_t k_meshCullConesRootIndex = 19;
constexpr std::uint32_t k_meshCullEyesRootIndex = 20;
constexpr std::uint32_t k_meshCullHiZRootIndex = 21;
constexpr std::uint32_t k_meshCullCandidatesRootIndex = 22;

/// @brief 公開した件数から、カリング結果を格納できる物理容量を求める
std::uint64_t required_buffer_size(const SceneRendererState &a_scene, Buffer a_buffer) noexcept
{
    const auto stride = k_buffers[a_buffer].desc.byteSize;
    if (!a_scene.active)
    {
        return stride;
    }
    const auto &frame = *a_scene.active;
    if ((a_buffer == HiZBounds && !uses_gpu_hiz(frame.views) && !uses_meshlet_hiz(frame.views)) ||
        (a_buffer == HiZVisibility && !uses_gpu_hiz(frame.views)) ||
        ((a_buffer == HiZCellBounds || a_buffer == HiZCellIndices || a_buffer == HiZCellVisibility) &&
         !uses_gpu_cells(frame.views)))
    {
        return stride;
    }
    if ((a_buffer == GpuSelectionInputs || a_buffer == GpuSelectedGroups) && !uses_gpu_selection(frame.views))
    {
        return stride;
    }
    if (a_buffer == MeshletLocalEyes && !frame.views.gpuMeshletConeCulling)
    {
        return stride;
    }
    std::uint64_t records = frame.candidateCapacity;
    if (uses_gpu_selection(frame.views) &&
        (a_buffer == MeshRanges || a_buffer == MeshletRanges || a_buffer == Batches || a_buffer == GpuSelectionInputs))
    {
        // 選択肢は各候補につき LOD0 と最大 4 段。Instance と Command は実際に選んだ一枠だけ使う
        records = (std::min)(std::uint64_t{k_maxDraws}, records * (1u + k_maxModelLodLevels));
    }
    else if (a_buffer == Lights)
    {
        records = light_record_count(frame.snapshot);
        if (uses_diffuse_ibl(frame.views) ||
            std::ranges::any_of(frame.snapshot.directionalLights, casts_directional_shadow) ||
            std::ranges::any_of(frame.snapshot.spotLights, casts_spot_shadow) ||
            std::ranges::any_of(frame.snapshot.pointLights, casts_point_shadow))
        {
            records += k_maxShadowRecords;
        }
        if (uses_diffuse_ibl(frame.views))
        {
            records += k_diffuseIblRecords;
        }
    }
    else if (a_buffer == Transforms || a_buffer == LightingTransforms || a_buffer == Pages ||
             a_buffer == CommandCounts || a_buffer == MeshCommandCounts || a_buffer == MeshletLocalEyes)
    {
        // 一つの Model が View ごとに異なる姿勢で Billboard に切り替わる場合も格納する
        const bool canSplitBillboard = frame.views.useBillboardLod &&
            frame.views.isPrimaryVisible && frame.views.isSecondaryVisible;
        records = frame.snapshot.objects.size() * (canSplitBillboard ? k_viewCount : 1u);
    }
    return (std::max)(std::uint64_t{1}, records) * stride;
}

struct DrawPage final
{
    Page gpu;
    std::uint32_t maxCommands;
    std::uint32_t meshLeaseIndex;
    std::shared_ptr<const SceneMeshlets> meshlets;
    bool hasIndexedFallback = false;
};

struct SelectedMaskDraw final
{
    MeshIndexRange indices;
    std::uint32_t materialId;
    float alphaFactor;
};

struct SelectedMesh final
{
    std::uint32_t leaseIndex;
    matrixRecord worldViewProjection;
    std::vector<SelectedMaskDraw> draws;
};

struct HiZOccluder final
{
    std::size_t candidate;
    double score;
    std::uint32_t meshLeaseIndex;
    std::uint32_t groupIndex;
    MeshRange range;
    std::uint32_t transformIndex;
};

struct HiZLevel final
{
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t offset;
};

/// @brief Double の球を Float にしても、元の頂点が境界の外に出ないよう半径を広げる
[[nodiscard]] occlusionBounds pack_hiz_bounds(const MeshSphere &a_bounds, bool a_protect) noexcept
{
    const auto &c = a_bounds.center;
    const math::float3 center{static_cast<float>(c.x), static_cast<float>(c.y), static_cast<float>(c.z)};
    const auto centerError = std::abs(c.x - center.x) + std::abs(c.y - center.y) + std::abs(c.z - center.z);
    const auto radius = std::nextafter(static_cast<float>(a_bounds.radius + centerError),
                                       std::numeric_limits<float>::infinity());
    const bool hasBounds = std::isfinite(radius) && std::isfinite(center.x) && std::isfinite(center.y) &&
                           std::isfinite(center.z) && a_bounds.radius > 0.0;
    return a_protect || !hasBounds ? occlusionBounds{0, 0, 0, -1}
                                   : occlusionBounds{center.x, center.y, center.z, radius};
}

constexpr auto k_unassignedOcclusionCell = (std::numeric_limits<std::uint32_t>::max)();

struct OcclusionCells final
{
    std::vector<occlusionBounds> bounds;
    std::vector<std::uint32_t> indices;
};

/// @brief World 上の中心で区画を割り当て、区画境界をまたぐ表面まで含む包絡球を作る
[[nodiscard]] OcclusionCells group_occlusion_cells(std::span<const Candidate> a_candidates,
    std::span<const occlusionBounds> a_bounds, std::span<const LightingTransform> a_worlds, float a_cellSize)
{
    struct Cell final
    {
        std::array<double, 3> lower;
        std::array<double, 3> upper;
        std::uint32_t count = 1;
    };
    std::map<std::array<double, 3>, std::uint32_t> groups;
    std::vector<Cell> cells;
    OcclusionCells result;
    result.indices.resize(a_candidates.size(), k_unassignedOcclusionCell);
    for (std::size_t index = 0; index < a_candidates.size(); ++index)
    {
        const auto &sphere = a_bounds[index];
        const auto transform = a_candidates[index].transformIndex;
        if (sphere[3] <= 0.0f || transform >= a_worlds.size())
        {
            // 遮蔽物自身・選択中の Mesh・壊れた Bounds は細粒度判定へ戻す
            continue;
        }
        const auto &world = a_worlds[transform].world.values;
        if (world[0][3] != 0.0f || world[1][3] != 0.0f || world[2][3] != 0.0f || world[3][3] != 1.0f)
        {
            continue;
        }
        std::array<double, 3> key{};
        std::array<double, 3> lower{};
        std::array<double, 3> upper{};
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            double center = world[3][axis];
            double magnitude = std::abs(center);
            double extent = 0.0;
            for (std::size_t basis = 0; basis < 3; ++basis)
            {
                const double coefficient = world[basis][axis];
                center += double(sphere[basis]) * coefficient;
                magnitude += std::abs(double(sphere[basis]) * coefficient);
                extent += std::abs(coefficient) * double(sphere[3]);
            }
            // 元の WVP 側の積和と別経路で計算するため、World 箱を Float の誤差分だけ外へ広げる
            extent += 32.0 * std::numeric_limits<float>::epsilon() * (1.0 + magnitude + extent);
            key[axis] = std::floor(center / a_cellSize);
            lower[axis] = center - extent;
            upper[axis] = center + extent;
        }
        const auto [group, inserted] = groups.try_emplace(key, static_cast<std::uint32_t>(cells.size()));
        result.indices[index] = group->second;
        if (inserted)
        {
            cells.push_back({lower, upper});
        }
        else
        {
            auto &cell = cells[group->second];
            ++cell.count;
            for (std::size_t axis = 0; axis < key.size(); ++axis)
            {
                cell.lower[axis] = (std::min)(cell.lower[axis], lower[axis]);
                cell.upper[axis] = (std::max)(cell.upper[axis], upper[axis]);
            }
        }
    }
    std::vector<std::uint32_t> assigned(cells.size(), k_unassignedOcclusionCell);
    for (std::size_t index = 0; index < cells.size(); ++index)
    {
        const auto &cell = cells[index];
        if (cell.count < 2)
        {
            continue;
        }
        const auto &a = cell.lower;
        const auto &b = cell.upper;
        const math::double3 center{(a[0] + b[0]) * 0.5, (a[1] + b[1]) * 0.5, (a[2] + b[2]) * 0.5};
        const auto radius = std::hypot(b[0] - center.x, b[1] - center.y, b[2] - center.z);
        const auto sphere = pack_hiz_bounds({center, radius}, false);
        if (sphere[3] > 0.0f)
        {
            assigned[index] = static_cast<std::uint32_t>(result.bounds.size());
            result.bounds.push_back(sphere);
        }
    }
    for (auto &index : result.indices)
    {
        if (index != k_unassignedOcclusionCell)
        {
            index = assigned[index];
        }
    }
    return result;
}

/// @brief 実際に描く区画の中から、画面の被覆に対して安価な Occluder を予算内で選ぶ
void select_hiz_occluders(std::span<const Candidate> a_candidates, std::span<occlusionBounds> a_bounds,
                          std::span<const matrixRecord> a_transforms, std::span<const MeshRange> a_ranges,
                          std::span<const DrawPage> a_pages, std::span<const GpuSelectionRecord> a_gpuInputs,
                           std::span<const dx12::SceneMaterialRecord> a_materials, std::uint32_t a_width,
                           std::uint32_t a_height, const SceneRenderViews &a_views,
                          std::vector<HiZOccluder> &a_draws)
{
    const auto lowerFirst = [](const HiZOccluder &a_left, const HiZOccluder &a_right)
    {
        return a_left.score > a_right.score;
    };
    a_draws.reserve(k_gpuHiZMaxOccluders);
    for (std::size_t index = 0; index < a_candidates.size(); ++index)
    {
        const auto &bound = a_bounds[index];
        const auto &candidate = a_candidates[index];
        // 未被覆の画素を遮蔽物として扱わないため、Masked は粗い深度の描画対象から除く
        if (a_materials[candidate.materialId].alphaMode == static_cast<std::uint32_t>(MaterialAlphaMode::Masked))
        {
            continue;
        }
        auto groupIndex = candidate.groupIndex;
        if (bound[3] <= 0.0f || (a_gpuInputs.empty() && a_ranges[groupIndex].indexCount / 3 > k_gpuHiZTriangleBudget))
        {
            continue;
        }
        const auto &matrix = a_transforms[candidate.transformIndex];
        const auto clip = [&](std::size_t a_column)
        {
            return double(bound[0]) * matrix[a_column] + double(bound[1]) * matrix[4 + a_column] +
                   double(bound[2]) * matrix[8 + a_column] + matrix[12 + a_column];
        };
        const auto w = clip(3);
        if (w <= 0.0)
        {
            continue;
        }
        const auto screenX = clip(0) / w;
        const auto screenY = clip(1) / w;
        const double y0 = matrix[1];
        const double y1 = matrix[5];
        const double y2 = matrix[9];
        const auto radius = double(bound[3]) * std::sqrt(y0 * y0 + y1 * y1 + y2 * y2) / w;
        if (radius < k_gpuHiZMinProjectedRadius ||
            std::abs(screenX) > 1.0 + radius || std::abs(screenY) > 1.0 + radius)
        {
            continue;
        }
        if (!a_gpuInputs.empty())
        {
            const auto &input = a_gpuInputs[groupIndex];
            if ((input.flags & (k_gpuDistanceLod | k_gpuAutomaticLod)) != 0)
            {
                // 面積を持つ Occluder だけを CPU で予測する。Depth VS が実際の GPU 選択と照合する
                meshSectionLods levels{};
                for (std::size_t lod = 0; lod < levels.size(); ++lod)
                {
                    if (input.lodGroups[lod] != k_noGpuLodGroup)
                    {
                        levels[lod] = {{0, 1}, input.errors[lod], input.distances[lod]};
                    }
                }
                const auto wvp = std::bit_cast<math::float4x4>(matrix);
                const auto &sphere = input.sectionBounds;
                const auto selected = dx12::select_scene_mesh_lod(levels, {sphere[0], sphere[1], sphere[2]}, sphere[3],
                    wvp, a_width, a_height, a_views.lodBias, (input.flags & k_gpuDistanceLod) != 0,
                    a_views.useScreenEdgeLod);
                if (selected)
                {
                    groupIndex = input.lodGroups[static_cast<std::size_t>(selected - levels.data())];
                }
            }
        }
        const auto &range = a_ranges[groupIndex];
        const auto triangles = range.indexCount / 3;
        if (triangles > k_gpuHiZTriangleBudget)
        {
            continue;
        }
        const auto screenRadius = (std::min)(radius, 1.0);
        const auto score = screenRadius * screenRadius / (1.0 + double(triangles) / 4096.0);
        if (a_draws.size() == k_gpuHiZMaxOccluders)
        {
            if (score <= a_draws.front().score)
            {
                continue;
            }
            std::pop_heap(a_draws.begin(), a_draws.end(), lowerFirst);
            a_draws.pop_back();
        }
        const auto page = range.pageAndIndexFormat >> 1u;
        a_draws.push_back({index, score, a_pages[page].meshLeaseIndex, groupIndex, range, candidate.transformIndex});
        std::push_heap(a_draws.begin(), a_draws.end(), lowerFirst);
    }
    std::sort_heap(a_draws.begin(), a_draws.end(), lowerFirst);
    std::uint32_t remaining = k_gpuHiZTriangleBudget;
    // 深度の作成に使った候補は、その Depth を根拠に自分や他の Occluder から除外しない
    std::erase_if(a_draws, [&](const HiZOccluder &a_draw)
    {
        const auto triangles = a_draw.range.indexCount / 3;
        if (triangles > remaining)
        {
            return true;
        }
        remaining -= triangles;
        a_bounds[a_draw.candidate][3] = -1.0f;
        return false;
    });
}

/// @brief 更新差分と照合する CPU 正本。再確保されても古い Native アドレスを取り違えない
struct BufferUploadHistory final
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::vector<std::byte> bytes;
    std::uint64_t topologyRevision = 0;
};

/// @brief Camera と Transform から独立した間接描画の入力。Mesh の Lease は GPU 枠で取得する
struct PreparedMeshDraws final
{
    std::vector<Candidate> candidates;
    std::vector<occlusionBounds> candidateBounds;
    std::vector<MeshRange> meshRanges;
    std::vector<MeshletRange> meshletRanges;
    std::vector<GpuSelectionRecord> selectionInputs;
    std::vector<Page> pages;
};

struct ResidentMeshKey final
{
    std::uint32_t viewMask;
    std::uint32_t meshletCullFlags;
    bool usesMeshShader;
    bool usesHiZ;
    bool usesBillboard;
    bool usesAuthoredLods;
    bool usesAutomaticLods;
    std::optional<std::size_t> outlinedObject;

    /// @brief 候補や描画 Page の構造を変更する条件の一致を確認する
    [[nodiscard]] bool operator==(const ResidentMeshKey &) const noexcept = default;
};

struct BillboardLodInput final
{
    MeshSphere bounds;
    float minimumDistance = 0;
};

/// @brief 構造の世代を再利用し、GPU 枠ごとに最後に提出した転送世代と照合する
struct ResidentMeshDraws final
{
    PreparedMeshDraws draws;
    std::uint64_t revision = 0;
    ResidentMeshKey key{};
    std::shared_ptr<const sceneMeshSet> meshAssets;
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    std::vector<RenderObjectData> objects;
    std::vector<MeshHandle> meshHandles;
    std::vector<DrawPage> drawPages;
    std::optional<SelectedMesh> selected;
    std::vector<BillboardLodInput> billboards;
    std::vector<LightingTransform> lightingTransforms;
    // Hi-Z の遮蔽物候補と Billboard の判定に使う CPU 側の行列は必要なときだけ更新する
    std::array<math::float4x4, k_viewCount> cameraViews;
    std::array<math::float4x4, k_viewCount> projections;
    std::array<std::vector<matrixRecord>, k_viewCount> transforms;
    std::array<std::vector<meshletEyeRecord>, k_viewCount> meshletEyes;
    bool usesMeshShader = false;
};

/// @brief Transform 以外の変更が描画候補と資源参照を更新したか調べる
[[nodiscard]] bool has_same_draw_binding(const RenderObjectData &a_left, const RenderObjectData &a_right) noexcept
{
    return a_left.meshId == a_right.meshId && a_left.modelMeshIndex == a_right.modelMeshIndex &&
           a_left.materialId == a_right.materialId && a_left.textureOverride == a_right.textureOverride &&
           a_left.baseColorOverride == a_right.baseColorOverride &&
           std::ranges::equal(a_left.materialSlotOverrides, a_right.materialSlotOverrides,
               [](const RenderMaterialSlotOverride &a_first, const RenderMaterialSlotOverride &a_second)
               {
                   return a_first.slotId == a_second.slotId && a_first.materialAssetId == a_second.materialAssetId;
               });
}

/// @brief 更新された World と View の組み合わせだけを CPU の補助判定へ反映する
Result<bool> update_resident_transforms(ResidentMeshDraws &a_draws, std::span<const RenderObjectData> a_objects,
    const std::array<const RenderCameraData *, k_viewCount> &a_cameras,
    const std::array<math::float4x4, k_viewCount> &a_projections,
    const std::array<std::optional<math::double4x4>, k_viewCount> &a_billboardBases)
{
    std::array<bool, k_viewCount> changedViews{};
    for (std::size_t view = 0; view < k_viewCount; ++view)
    {
        changedViews[view] = a_cameras[view] && (a_draws.cameraViews[view] != a_cameras[view]->view ||
                                                a_draws.projections[view] != a_projections[view]);
        if (changedViews[view])
        {
            a_draws.cameraViews[view] = a_cameras[view]->view;
            a_draws.projections[view] = a_projections[view];
        }
    }
    for (std::size_t index = 0; index < a_objects.size(); ++index)
    {
        auto &lighting = a_draws.lightingTransforms[index];
        const auto &world = a_objects[index].world;
        const bool changedWorld = lighting.world != world;
        if (changedWorld)
        {
            if (std::equal(world.values.begin(), world.values.begin() + 3, lighting.world.values.begin()))
            {
                lighting.world = world;
            }
            else
            {
                lighting = make_lighting_transform(world);
            }
        }
        for (std::size_t view = 0; view < k_viewCount; ++view)
        {
            if (!a_cameras[view] || (!changedViews[view] && !changedWorld))
            {
                continue;
            }
            const auto wvp = world * a_cameras[view]->view * a_projections[view];
            if (!math::is_finite(wvp))
            {
                return Result<bool>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.transform"});
            }
            const auto &billboard = a_draws.billboards[index];
            if (a_billboardBases[view] && selects_billboard_lod(billboard.bounds, wvp, billboard.minimumDistance))
            {
                const auto quad = make_billboard_world(billboard.bounds, world, *a_billboardBases[view]);
                if (quad && has_billboard_quad_size(*quad * a_cameras[view]->view * a_projections[view]))
                {
                    // View 専用の Quad への切替は候補の構造を変えるため、その Frame の列を組み直す
                    return Result<bool>::success(false);
                }
            }
            a_draws.transforms[view][index] = pack_scene_matrix(wvp);
            if (!a_draws.meshletEyes[view].empty())
            {
                a_draws.meshletEyes[view][index] = make_meshlet_eye(wvp);
            }
        }
    }
    return Result<bool>::success(true);
};

/// @brief View ごとに異なる WVP と、同じ Forward 照明向けの World 法線行列
struct SkinnedObjectRecord final
{
    matrixRecord worldViewProjection;
    LightingTransform world;
    std::array<float, 4> baseColorOverride;
};
static_assert(sizeof(SkinnedObjectRecord) == 192);

/// @brief 同じ Model を描く全 Object と View が参照する一つの姿勢
struct SkinnedGeometry final
{
    std::shared_ptr<const RegisteredMesh> asset;
    meshLease mesh;
};

/// @brief 一つの描画区画は Model の VB／IB、材質と View 別 Object Record を共有する
struct SkinnedDraw final
{
    std::size_t geometryIndex = 0;
    MeshIndexRange indices;
    std::uint32_t materialId = 0;
    std::uint64_t objectOffset = 0;
    std::uint64_t paletteOffset = 0;
    math::float3 worldCenter{};
};

/// @brief 半透明区画は同じ Mesh Page を借用し、各 View の透明 Pass で奥行き順に記録する
struct TranslucentDraw final
{
    std::uint32_t meshIndex;
    MeshIndexRange indices;
    std::uint32_t materialId;
    std::uint32_t viewMask;
    math::float4x4 world;
    std::array<float, 4> baseColorOverride;
    math::float3 worldCenter;
};

/// @brief GPU 枠の完了まで Upload と Page の借用を保持する
struct MeshFrame final
{
    std::unique_ptr<dx12::DX12GpuResource> upload;
    std::array<std::array<BufferUploadHistory, BufferCount>, k_viewCount> uploadHistory;
    bool hasPendingUploadHistory = false;
    bool hasSubmittedUploadHistory = false;
    std::vector<meshLease> meshes;
    std::vector<DrawPage> pages;
    std::unique_ptr<dx12::DX12GpuResource> skinnedUpload;
    std::vector<SkinnedGeometry> skinnedGeometries;
    std::vector<SkinnedDraw> skinnedDraws;
    std::vector<TranslucentDraw> translucentDraws;
    std::vector<SceneDebugLine> boneDebugLines;
    std::optional<dx12::DX12SkyboxUpload> skyboxUpload;
    std::shared_ptr<const dx12::DX12SceneSkybox> skybox;
    // cos、sin、鏡面強度、最大 Mip。強度 0 で Shader の Cube 参照を省く
    std::array<float, 4> specularIbl{};
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    std::optional<SelectedMesh> selected;
    LightingConstants lighting;
    std::array<math::float4x4, k_maxSpotShadowCount> spotShadowProjections;
    std::uint32_t spotShadowCount = 0;
    std::array<std::uint32_t, k_viewCount> candidateCounts{};
    std::array<std::vector<HiZOccluder>, k_viewCount> occluders;
    std::array<std::uint32_t, k_viewCount> occlusionCellCounts{};
    std::array<math::float4x4, k_viewCount> projections;
    std::uint32_t gpuTransformCount = 0;
    std::uint32_t groupCount = 0;
    bool hasSeparateCandidates = false;
    bool usesMeshShader = false;
    std::uint32_t meshletCullFlags = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> shadowTextureHeap;
    std::weak_ptr<const dx12::DX12TextureTable> textureHeapMaterials;
};

struct ViewClusters final
{
    FrameGraphResourceHandle ranges;
    FrameGraphResourceHandle indices;
    std::array<dx12::ClusterLightParameters, k_maxFrames> parameters{};
};

// Modern の Resolve も同じ線形色・法線・材質モデルを書き込める View 単位の契約
constexpr std::string_view k_gBufferBaseColor = "GBuffer.BaseColorMetallic";
constexpr std::string_view k_gBufferNormal = "GBuffer.NormalRoughnessModel";
constexpr auto k_gBufferFormat = GpuTextureFormat::Rgba16Float;
constexpr auto k_visibilityFormat = GpuTextureFormat::Rg32Uint;
constexpr std::uint32_t k_visibilityDescriptorsPerPage = 4;

struct ViewTargets final
{
    FrameGraphResourceHandle color;
    FrameGraphResourceHandle depth;
    FrameGraphResourceHandle hiZ;
    std::vector<HiZLevel> hiZLevels;
    std::array<FrameGraphResourceHandle, 2> gBuffer{};
    FrameGraphResourceHandle visibility;
};

struct DeferredCameraConstants final
{
    matrixRecord inverseView;
    std::array<float, 4> projection;
};
constexpr std::uint32_t k_deferredCameraDwordCount = sizeof(DeferredCameraConstants) / sizeof(std::uint32_t);
static_assert(k_deferredCameraDwordCount == 20);

/// @brief 描画 Pass 群が同じ Graph の資源と記録中の GPU 枠を参照する
struct MeshGraph final
{
    std::shared_ptr<SceneRendererState> scene;
    std::array<std::array<FrameGraphResourceHandle, BufferCount>, k_viewCount> buffers{};
    std::array<MeshFrame, k_maxFrames> frames{};
    std::array<ViewClusters, k_viewCount> clusters{};
    std::array<ViewTargets, k_viewCount> targets{};
    FrameGraphResourceHandle shadowAtlas;
    SceneRenderPassOptions options;
    std::unique_ptr<ResidentMeshDraws> residentDraws;
    std::shared_ptr<const dx12::DX12SceneSkybox> submittedSkybox;
    std::uint64_t nextTopologyRevision = 0;

    /// @brief GPU 枠で有効な View 数を Graph 構築時に固定する
    [[nodiscard]] std::size_t view_count() const noexcept
    {
        return options.hasSecondaryView ? k_viewCount : 1;
    }

    /// @brief 記録中の Frame に対する可視性を Main の UI 状態と同じ値で判定する
    [[nodiscard]] bool is_visible(std::size_t a_view) const noexcept
    {
        const auto &active = scene->active;
        return active && (a_view == 0 ? active->views.isPrimaryVisible : active->views.isSecondaryVisible);
    }

    /// @brief 主 View だけ Camera を上書きできる。可視でない View に加えて Camera のない View も空描画にする
    [[nodiscard]] const RenderCameraData *camera(std::size_t a_view) const noexcept
    {
        if (!is_visible(a_view))
        {
            return nullptr;
        }
        const auto &active = *scene->active;
        const auto &camera = a_view == 0 && active.views.primaryCamera ? active.views.primaryCamera
                                                                      : active.snapshot.camera;
        return camera ? &*camera : nullptr;
    }

    /// @brief 候補が共通の Frame は両 View で同じ Buffer を読み、CPU の追加転送を省く
    [[nodiscard]] FrameGraphResourceHandle candidate_buffer(const MeshFrame &a_frame, std::size_t a_view) const noexcept
    {
        return buffers[a_frame.hasSeparateCandidates ? a_view : 0][Candidates];
    }
};

/// @brief 最初の利用 Pass で Cube を Graphics Queue に記録し、同じ Frame の描画で共有する
Result<void> prepare_skybox(MeshGraph &a_graph, dx12::DX12FrameGraphContext &a_context, MeshFrame &a_frame,
                           const std::shared_ptr<const TextureResource> &a_source)
{
    if (a_frame.skybox)
    {
        return Result<void>::success();
    }
    const auto &scene = *a_graph.scene;
    const auto &materials = scene.active->materials;
    const auto bytes = scene.texturePool.skybox_budget(materials ? materials->textures.get() : nullptr);
    if (a_graph.submittedSkybox && a_graph.submittedSkybox->texture->residentBytes <= bytes)
    {
        a_frame.skybox = a_graph.submittedSkybox;
        return Result<void>::success();
    }
    a_graph.submittedSkybox.reset();
    auto prepared = scene.texturePool.prepare_skybox(*scene.resources->device.device(), a_source, bytes,
                                                     scene.uploadBudget);
    if (!prepared.has_value())
    {
        // 別の Asset が転送予算を保持している間は背景色を使い、次の Frame で再試行する
        if (prepared.try_error()->operation == dx12::k_sceneUploadBudgetBusy)
        {
            return Result<void>::success();
        }
        return Result<void>::failure(*prepared.try_error());
    }
    a_frame.skyboxUpload = prepared.take_value();
    const auto &upload = *a_frame.skyboxUpload;
    a_frame.skybox = upload.skybox;
    // Graph 外の読み取り専用 Resource は最初の Copy と Shader 読取の間だけ明示遷移する
    auto &list = a_context.command_list();
    D3D12_RESOURCE_BARRIER transition{};
    transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    transition.Transition.pResource = upload.skybox->texture->resource.Get();
    transition.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    transition.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    transition.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list.ResourceBarrier(1, &transition);
    upload.upload.record(list);
    transition.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    transition.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    list.ResourceBarrier(1, &transition);
    return Result<void>::success();
}

/// @brief 影や鏡面 IBL が加わる Frame の Heap を更新する。元の公開 Material Heap は変更しない
Result<void> prepare_scene_texture_heap(ID3D12Device &a_device, MeshFrame &a_frame)
{
    const auto &textures = a_frame.materials->textures;
    auto &heap = a_frame.shadowTextureHeap;
    if (!heap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = textures->slotCount;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        const auto created = a_device.CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
        if (FAILED(created))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Scene.Lighting.texture_heap", created});
        }
        heap->SetName(L"CueEngine Frame Lighting Texture Descriptors");
    }
    const auto start = heap->GetCPUDescriptorHandleForHeapStart();
    if (a_frame.textureHeapMaterials.lock() != textures)
    {
        dx12::write_scene_texture_descriptors(a_device, *textures, start);
        a_frame.textureHeapMaterials = textures;
    }
    const auto stride = a_device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto *cube = a_frame.specularIbl[2] > 0.0f ? a_frame.skybox->texture->resource.Get() : nullptr;
    dx12::write_scene_environment_descriptor(a_device, cube, {start.ptr + (textures->slotCount - 1) * stride});
    return Result<void>::success();
}

/// @brief Material と同じ Heap の末尾を Cube に設定し、同じ Frame の鏡面パラメーターを渡す
void bind_specular_environment(ID3D12GraphicsCommandList &a_list, ID3D12DescriptorHeap &a_heap,
                               const MeshFrame &a_frame, std::uint32_t a_rootIndex, std::uint32_t a_stride)
{
    auto cube = a_heap.GetGPUDescriptorHandleForHeapStart();
    cube.ptr += (a_frame.materials->textures->slotCount - 1) * a_stride;
    a_list.SetGraphicsRootDescriptorTable(a_rootIndex, cube);
    a_list.SetGraphicsRoot32BitConstants(a_rootIndex + 1, static_cast<UINT>(a_frame.specularIbl.size()),
                                        a_frame.specularIbl.data(), 0);
}

inline constexpr std::uint32_t k_maxEffectEmitters = 128;
inline constexpr std::uint32_t k_maxEffectParticles = 16'384;
inline constexpr std::uint32_t k_effectParticleStride = 80;
inline constexpr std::uint32_t k_effectComputeConstants = 28;
inline constexpr std::uint32_t k_effectOrderConstants = 20;
inline constexpr std::uint64_t k_effectOrderEntryBytes = 2 * sizeof(std::uint32_t);
inline constexpr std::uint32_t k_effectOrderGroupSize = 256;
inline constexpr std::uint32_t k_effectDrawConstants = 36;
inline constexpr std::size_t k_effectPreviewIndex = 2;

/// @brief Scene/Game View は同じ粒子列を参照し、透過描画の粒子順は各 View が個別に保持する
struct ParticleGraph final
{
    std::shared_ptr<MeshGraph> scene;
    std::array<FrameGraphResourceHandle, 2> particles{};
    std::array<FrameGraphResourceHandle, 3> order{};
    std::array<FrameGraphResourceHandle, 3> accumulation{};
    std::array<FrameGraphResourceHandle, 2> baseColor{};
    FrameGraphResourceHandle previewColor;
    std::array<std::shared_ptr<const dx12::SceneMaterialSet>, k_maxFrames> materials{};
};

/// @brief View 共通の Snapshot 粒子と Editor 専用 Preview 粒子を公開 Frame から借用する
[[nodiscard]] std::span<const RenderEffectEmitter> effect_emitters(const ParticleGraph &a_graph,
                                                                     bool a_preview) noexcept
{
    const auto &active = *a_graph.scene->scene->active;
    return a_preview ? std::span{active.views.effectPreviewEmitters} : std::span{active.snapshot.effectEmitters};
}

/// @brief GPU Buffer に対する描画 Instance 数を上限検証後の入力から求める
[[nodiscard]] std::uint32_t effect_particle_count(std::span<const RenderEffectEmitter> a_emitters) noexcept
{
    std::uint32_t count = 0;
    for (const auto &emitter : a_emitters)
    {
        count += emitter.count;
    }
    return count;
}

/// @brief 描画順が結果に影響する場合に限り GPU で整列する
[[nodiscard]] bool effect_requires_depth_sort(std::span<const RenderEffectEmitter> a_emitters,
                                               std::uint32_t a_count) noexcept
{
    return a_count > 1 && std::ranges::any_of(a_emitters, [](const RenderEffectEmitter &a_emitter)
    {
        return a_emitter.count != 0 && a_emitter.blendMode == EffectBlendMode::Alpha;
    });
}

/// @brief GPU の解析入力を有限値に限定し、粒子速度・経過時間の積も Float 範囲に収める
[[nodiscard]] bool is_valid_effect_emitter(const RenderEffectEmitter &a_emitter) noexcept
{
    const auto directionLength = math::dot(a_emitter.direction, a_emitter.direction);
    return math::is_finite(a_emitter.origin) && math::is_finite(a_emitter.direction) &&
           std::isfinite(directionLength) && directionLength > 1.0e-8f &&
           std::isfinite(a_emitter.ageSeconds) && a_emitter.ageSeconds >= 0.0f &&
           std::isfinite(a_emitter.lifetimeSeconds) && a_emitter.lifetimeSeconds > 0.0f &&
           a_emitter.lifetimeSeconds <= 3600.0f &&
           std::isfinite(a_emitter.speed) && a_emitter.speed >= 0.0f &&
           std::isfinite(a_emitter.size) && a_emitter.size > 0.0f &&
           is_valid_effect_playback(a_emitter.playback) && is_valid_effect_motion(a_emitter.motion) &&
           is_valid_effect_blend_mode(a_emitter.blendMode) &&
           is_valid_effect_render_mode(a_emitter.renderMode) &&
           double(a_emitter.speed) * a_emitter.lifetimeSeconds < (std::numeric_limits<float>::max)() / 4.0 &&
           std::ranges::all_of(a_emitter.color, [](float a_value)
           {
               return std::isfinite(a_value) && a_value >= 0.0f && a_value <= 1.0f;
           });
}

/// @brief Preview Camera を Scene/Game の Camera と独立して選ぶ
[[nodiscard]] const RenderCameraData *effect_camera(const ParticleGraph &a_graph, std::size_t a_view) noexcept
{
    if (a_view != k_effectPreviewIndex)
    {
        return a_graph.scene->camera(a_view);
    }
    const auto &camera = a_graph.scene->scene->active->views.effectPreviewCamera;
    return camera ? &*camera : nullptr;
}

/// @brief 同一 View のカメラとクラスタ一覧を、Forward と Deferred の照明へ同じ形式で渡す
[[nodiscard]] LightingConstants lighting_for_view(const MeshFrame &a_frame, const RenderCameraData &a_camera,
                                                  const dx12::ClusterLightParameters &a_clusters)
{
    auto lighting = (a_frame.lighting.localLightCount != 0 || a_frame.lighting.directionalLightCount != 0 ||
                     a_frame.specularIbl[2] > 0.0f) &&
        a_frame.materials->hasMetallicRoughness
        ? make_view_lighting(a_frame.lighting, a_camera.view) : a_frame.lighting;
    if (a_clusters.logDepthScale > 0.0f)
    {
        lighting.flags |= k_clusteredLighting;
        lighting.clusters = a_clusters;
    }
    return lighting;
}

/// @brief Ready から転送中に変わった Page は今の Frame だけ見送る
Result<meshLease> acquire_ready(IMeshPool &a_pool, MeshHandle a_handle)
{
    auto status = a_pool.status(a_handle);
    if (!status.has_value())
        return Result<meshLease>::failure(*status.try_error());
    if (*status.try_value() == MeshStatus::Uploading)
        return Result<meshLease>::success(nullptr);
    auto lease = a_pool.acquire(a_handle);
    if (!lease.has_value())
    {
        status = a_pool.status(a_handle);
        if (status.has_value() && *status.try_value() == MeshStatus::Uploading)
            return Result<meshLease>::success(nullptr);
    }
    return lease;
}

/// @brief CPU 生成でも GPU の Command Signature と同じ配列を使う
struct CpuIndirectDraws final
{
    std::vector<std::uint32_t> instances;
    std::vector<IndirectDraw> arguments;
    std::vector<std::uint32_t> commandCounts;
    std::vector<IndirectMeshDispatch> meshArguments;
    std::vector<std::uint32_t> meshCommandCounts;
};

/// @brief GPU と同じ Page・深度順で Batch を展開し、一つのコマンドで同じ Mesh を描く
[[nodiscard]] CpuIndirectDraws build_cpu_indirect_draws(std::span<const Candidate> a_candidates,
                                                       std::span<const matrixRecord> a_transforms,
                                                       std::span<const MeshRange> a_ranges,
                                                       std::span<const DrawPage> a_pages,
                                                       std::span<const MeshletRange> a_meshletRanges,
                                                       bool a_cullsMeshletsOnGpu)
{
    const auto batch_index = [&](const Candidate &a_candidate)
    {
        const auto &matrix = a_transforms[a_candidate.transformIndex];
        const auto depth = matrix[15] > 0.0f ? std::clamp(matrix[14] / matrix[15], 0.0f, 1.0f) : 0.0f;
        const auto depthBin = (std::min)(static_cast<std::uint32_t>(depth * k_depthBins), k_depthBins - 1);
        return a_candidate.groupIndex * k_depthBins + depthBin;
    };
    std::vector<Batch> batches(a_ranges.size() * k_depthBins);
    for (const auto &candidate : a_candidates)
    {
        ++batches[batch_index(candidate)].count;
    }

    CpuIndirectDraws draws;
    const auto &lastPage = a_pages.back();
    const auto reservedCount = lastPage.gpu.firstCommand + lastPage.maxCommands;
    draws.instances.resize(reservedCount);
    draws.arguments.resize(reservedCount);
    draws.commandCounts.reserve(a_pages.size());
    if (!a_meshletRanges.empty())
    {
        draws.meshArguments.resize(reservedCount);
        draws.meshCommandCounts.reserve(a_pages.size());
    }
    for (const auto &page : a_pages)
    {
        auto instanceOffset = page.gpu.firstCommand;
        std::uint32_t commandCount = 0;
        std::uint32_t meshCommandCount = 0;
        for (std::uint32_t depth = 0; depth < k_depthBins; ++depth)
        {
            const auto end = (page.gpu.firstGroup + page.gpu.groupCount) * k_depthBins;
            for (auto index = page.gpu.firstGroup * k_depthBins + depth; index < end; index += k_depthBins)
            {
                auto &batch = batches[index];
                if (batch.count == 0)
                {
                    continue;
                }
                batch.instanceStart = instanceOffset;
                const auto groupIndex = index / k_depthBins;
                const auto &range = a_ranges[groupIndex];
                const auto meshlets = a_meshletRanges.empty() ? MeshletRange{} : a_meshletRanges[groupIndex];
                // 既存の Batch ごとに一つ生成し、GPU の Grid 上限を超える Batch は Indexed Draw に渡す
                if (meshlets.meshletCount != 0 && batch.count <= k_maxMeshDispatchGroups / meshlets.meshletCount)
                {
                    const auto groups = batch.count * meshlets.meshletCount;
                    auto grid = groups <= k_dispatchGroupLimit
                        ? D3D12_DISPATCH_MESH_ARGUMENTS{groups, 1, 1}
                        : D3D12_DISPATCH_MESH_ARGUMENTS{
                            k_meshDispatchWidth, (groups + k_meshDispatchWidth - 1) / k_meshDispatchWidth, 1};
                    if (a_cullsMeshletsOnGpu)
                    {
                        // 同じ Command で AS を起動し、可視 Meshlet の MS を AS 内から呼び出す
                        grid = {(groups + k_meshCullGroupSize - 1) / k_meshCullGroupSize, 1, 1};
                    }
                    draws.meshArguments[page.gpu.firstCommand + meshCommandCount++] = {
                        instanceOffset, meshlets.firstMeshlet, meshlets.meshletCount, range.baseVertex, batch.count,
                        grid};
                }
                else
                {
                    draws.arguments[page.gpu.firstCommand + commandCount++] = {
                        instanceOffset, {range.indexCount, batch.count, range.firstIndex, range.baseVertex, 0}};
                }
                instanceOffset += batch.count;
            }
        }
        draws.commandCounts.push_back(commandCount);
        if (!a_meshletRanges.empty())
        {
            draws.meshCommandCounts.push_back(meshCommandCount);
        }
    }
    for (std::uint32_t index = 0; index < a_candidates.size(); ++index)
    {
        auto &batch = batches[batch_index(a_candidates[index])];
        draws.instances[batch.instanceStart + batch.written++] = index;
    }
    return draws;
}

/// @brief View ごとに同じ Frame の深度と、その深度を作る描画区画を保持する
struct SceneOcclusionFrame final
{
    struct SourceTriangle final
    {
        std::size_t object;
        std::uint32_t firstIndex;
    };

    /// @brief View の実画素寸法を使う
    explicit SceneOcclusionFrame(std::uint32_t a_width, std::uint32_t a_height) : depth(a_width, a_height)
    {
    }

    dx12::SceneHiZ depth;
    std::vector<SourceTriangle> sourceTriangles;
    // 後段の候補準備まで、遮蔽物の Page を別の Upload に再利用させない
    std::vector<meshLease> leases;
};

/// @brief 遮蔽に使う元の区画が、この View の描画でも LOD0 を使うことを確認する
[[nodiscard]] bool can_rasterize_source_triangle(const SceneMeshEntry &a_asset,
                                                 const dx12::SceneOccluderTriangle &a_triangle,
                                                 const math::float4x4 &a_wvp, const FrameGraphContext &a_context,
                                                 const SceneRenderViews &a_views) noexcept
{
    const auto &lods = a_asset.geometry->lods;
    const bool usesDistance = !a_asset.geometry->lodLevels.empty();
    if (lods.empty() || !(usesDistance ? a_views.useAuthoredLods : a_views.lod))
    {
        return true;
    }
    std::size_t index = 0;
    const auto *bounds = &a_asset.geometry->bounds;
    if (!a_asset.sections.empty())
    {
        // 登録時に順序と連続範囲を検証済みで、選んだ三角形は元の Index 列の範囲内にある
        const auto next = std::ranges::upper_bound(a_asset.sections, a_triangle.firstIndex, {},
                                                   &SceneMeshSection::firstIndex);
        index = static_cast<std::size_t>(next - a_asset.sections.begin() - 1);
        bounds = &a_asset.sectionBounds[index];
    }
    return index >= lods.size() ||
           !dx12::select_scene_mesh_lod(lods[index], bounds->center, bounds->radius, a_wvp,
                                        a_context.width(), a_context.height(), a_views.lodBias, usesDistance,
                                        a_views.useScreenEdgeLod);
}

/// @brief 現在の不透明 Geometry だけから保守的な View 別 Depth を用意する
[[nodiscard]] std::array<std::unique_ptr<SceneOcclusionFrame>, k_viewCount> build_scene_occlusion(
    const MeshGraph &a_graph, const FrameGraphContext &a_context,
    const std::array<math::float4x4, k_viewCount> &a_projections,
    const std::array<const RenderCameraData *, k_viewCount> &a_cameras)
{
    std::array<std::unique_ptr<SceneOcclusionFrame>, k_viewCount> views;
    const auto &scene = *a_graph.scene;
    const auto &active = *scene.active;
    if (!active.views.useOcclusionCulling || uses_gpu_hiz(active.views) || active.candidateCount < 2)
    {
        return views;
    }

    TimingTraceScope preparation("Scene.HiZ.Build");
    for (std::size_t view = 0; view < a_graph.view_count(); ++view)
    {
        // Wireframe では三角形内部が描かれないため、深度の生成そのものを行わない
        if (!a_cameras[view] || (view == 0 && active.views.isWireframe && a_graph.options.enablePrimaryDebug))
        {
            continue;
        }
        auto occlusion = std::make_unique<SceneOcclusionFrame>(a_context.width(), a_context.height());
        const auto &objects = active.snapshot.objects;
        const auto &meshAssets = *active.meshAssets;
        for (std::size_t index = 0; index < objects.size() && occlusion->depth.has_budget(); ++index)
        {
            const auto &object = objects[index];
            auto handle = scene.cube;
            const auto *bounds = &scene.cubeBounds;
            const SceneMeshEntry *entry = nullptr;
            std::optional<MeshIndexRange> modelIndices;
            if (object.meshId != k_cubeMeshId)
            {
                const auto asset = meshAssets.find(object.meshId);
                if (asset == meshAssets.end())
                {
                    continue;
                }
                entry = &asset->second;
                if (draws_skinned_meshes(active.views) && entry->geometry->skin.animation)
                {
                    // 変形前の三角形を使うと、実際には見える形状を遮蔽してしまう
                    continue;
                }
                handle = entry->geometry->handle;
                bounds = &entry->geometry->bounds;
                if (object.modelMeshIndex)
                {
                    bounds = &entry->modelMeshBounds[*object.modelMeshIndex];
                    modelIndices = section_index_range(object_sections(*entry, object.modelMeshIndex));
                }
            }
            const auto hasCoverageHoles = [&](const SceneMeshSection *a_section)
            {
                const auto material = resolve_material(object, a_section);
                if (!material)
                {
                    return false;
                }
                const auto id = active.materials->ids.find(*material)->second;
                return active.materials->values[id].alphaMode !=
                    static_cast<std::uint32_t>(MaterialAlphaMode::Opaque);
            };
            const auto sections = entry ? object_sections(*entry, object.modelMeshIndex) :
                std::span<const SceneMeshSection>{};
            // CPU の粗い深度は alpha をサンプリングしないため、穴のある Object は遮蔽物にしない
            if (sections.empty() ? hasCoverageHoles(nullptr) :
                std::ranges::any_of(sections, [&](const auto &a_section) { return hasCoverageHoles(&a_section); }))
            {
                continue;
            }
            const auto wvp = object.world * a_cameras[view]->view * a_projections[view];
            if (!math::is_finite(wvp) || outside_frustum(*bounds, wvp))
            {
                continue;
            }
            if (entry && active.views.useBillboardLod && scene.billboard.is_valid() &&
                selects_billboard_lod(billboard_bounds(*entry, object.modelMeshIndex), wvp,
                                      last_billboard_distance(*entry, active.views)))
            {
                // Quad に置き換えた Object の元の三角形を遮蔽物にすると、奥の形状まで落としてしまう
                continue;
            }
            auto acquired = acquire_ready(*scene.meshes, handle);
            if (!acquired.has_value() || !*acquired.try_value())
            {
                // 未公開 Geometry は遮蔽物にしない。描画側は同じ Lease の結果を個別に処理する
                continue;
            }
            const auto triangles = entry ? entry->geometry->occluder_triangles() :
                                          std::span<const dx12::SceneOccluderTriangle>(scene.cubeOccluders);
            const auto before = occlusion->sourceTriangles.size();
            for (const auto &triangle : triangles)
            {
                if (!occlusion->depth.has_budget())
                {
                    break;
                }
                // 同じ Page を使う別 Node の三角形は、この Object の World 行列では描かれない
                if (modelIndices && (triangle.firstIndex < modelIndices->firstIndex ||
                    triangle.firstIndex - modelIndices->firstIndex >= modelIndices->indexCount))
                {
                    continue;
                }
                if (entry && !can_rasterize_source_triangle(*entry, triangle, wvp, a_context, active.views))
                {
                    continue;
                }
                if (occlusion->depth.rasterize(triangle, wvp))
                {
                    occlusion->sourceTriangles.push_back({index, triangle.firstIndex});
                }
            }
            if (before != occlusion->sourceTriangles.size())
            {
                occlusion->leases.push_back(acquired.take_value());
            }
        }
        if (!occlusion->sourceTriangles.empty())
        {
            occlusion->depth.finish();
            views[view] = std::move(occlusion);
        }
    }
    return views;
}

/// @brief 深度に寄与した区画を必ず描画し、他の区画だけを保守的な Bounds で判定する
[[nodiscard]] bool is_scene_occluded(const SceneOcclusionFrame &a_occlusion, std::size_t a_object,
                                    const SceneMeshSection *a_section, const MeshSphere &a_bounds,
                                    const math::float4x4 &a_wvp) noexcept
{
    const auto sources = std::ranges::equal_range(a_occlusion.sourceTriangles, a_object, {},
                                                   &SceneOcclusionFrame::SourceTriangle::object);
    if (std::ranges::any_of(sources, [&](const auto &a_source)
        {
            return !a_section || (a_source.firstIndex >= a_section->firstIndex &&
                   a_source.firstIndex - a_section->firstIndex < a_section->indexCount);
        }))
    {
        return false;
    }
    const auto &center = a_bounds.center;
    const auto radius = a_bounds.radius;
    return a_occlusion.depth.occludes({center.x - radius, center.y - radius, center.z - radius},
                                     {center.x + radius, center.y + radius, center.z + radius}, a_wvp);
}

/// @brief Frame の Camera を一度解決して、候補準備と GPU への定数設定に使う
struct MeshViewInputs final
{
    std::array<const RenderCameraData *, k_viewCount> cameras{};
    std::array<math::float4x4, k_viewCount> projections{};
    std::array<std::optional<math::double4x4>, k_viewCount> billboardBases{};
    std::uint32_t activeViewMask = 0;
};

/// @brief 逆バインドを掛ける前の Joint 原点を World 座標へ移し、親子を一組ずつ結ぶ
[[nodiscard]] Result<void> append_bone_debug_lines(std::vector<SceneDebugLine> &a_lines,
    std::span<const SkeletalJointDesc> a_joints, std::span<const math::float4x4> a_pose,
    const math::float4x4 &a_world)
{
    constexpr math::float4 k_boneColor{1.0f, 0.84f, 0.12f, 1.0f};
    // Pose は既に親子を積んだ Model 空間。最終頂点用の行列を使うと Joint 原点がずれる
    const auto worldJoint = [&](std::size_t a_index)
    {
        const auto &origin = a_pose[a_index].values[3];
        return math::transform_point(math::float3{origin[0], origin[1], origin[2]}, a_world);
    };
    a_lines.reserve((std::min)(a_joints.size(), k_maxSceneDebugLines));
    for (std::size_t index = 0; index < a_joints.size() && a_lines.size() < k_maxSceneDebugLines; ++index)
    {
        const auto parent = a_joints[index].parent;
        if (parent < 0)
        {
            continue;
        }
        const auto start = worldJoint(static_cast<std::size_t>(parent));
        const auto end = worldJoint(index);
        if (!start.has_value() || !end.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Skin.debug_bones_position"});
        }
        a_lines.push_back({*start.try_value(), *end.try_value(), k_boneColor});
    }
    return Result<void>::success();
}

/// @brief 同じ Model の同じ時刻・遷移比率だけを一つの Palette にまとめる
struct SkinPoseKey final
{
    std::size_t geometry;
    std::size_t clip;
    float seconds;
    std::size_t fromClip;
    float fromSeconds;
    float weight;

    [[nodiscard]] auto operator<=>(const SkinPoseKey &) const noexcept = default;
};

/// @brief 設定されていない旧 Scene は先頭 Clip の共通時刻を保ち、差し戻された Clip は先頭へ戻す
[[nodiscard]] SkinPoseKey skin_pose_key(std::size_t a_geometry, const SkinnedMeshData &a_skin,
                                      const std::optional<AnimationPlaybackFrame> &a_frame,
                                      double a_defaultSeconds)
{
    if (!a_frame)
    {
        const auto duration = static_cast<double>(a_skin.clips.front().durationSeconds);
        return {a_geometry, 0, static_cast<float>(std::fmod(a_defaultSeconds, duration)), 0, 0.0f, 1.0f};
    }

    const auto &playback = a_frame->playback;
    const std::size_t clip = playback.clip < a_skin.clips.size() ? playback.clip : 0;
    const auto elapsed = a_frame->elapsedSeconds;
    const auto position = static_cast<double>(playback.startSeconds) + elapsed * playback.speed;
    const auto sampleTime = [&](std::size_t a_index, double a_position, bool a_loop)
    {
        const auto duration = static_cast<double>(a_skin.clips[a_index].durationSeconds);
        return static_cast<float>(a_loop ? std::fmod(a_position, duration) : (std::min)(a_position, duration));
    };
    SkinPoseKey result{a_geometry, clip, sampleTime(clip, position, playback.isLooping && elapsed > 0.0),
                       0, 0.0f, 1.0f};
    if (playback.fromClip && *playback.fromClip < a_skin.clips.size() &&
        elapsed < playback.transitionSeconds)
    {
        result.fromClip = *playback.fromClip;
        double fromPosition = position;
        bool fromLoops = playback.isLooping;
        if (a_frame->hasRuntimeTransition)
        {
            fromPosition = a_frame->fromStartSeconds + elapsed * a_frame->fromSpeed;
            fromLoops = a_frame->fromLoops;
        }
        result.fromSeconds = sampleTime(result.fromClip, fromPosition, fromLoops);
        result.weight = static_cast<float>(elapsed / playback.transitionSeconds);
    }
    return result;
}

/// @brief Object ごとの姿勢を必要な組み合わせだけ計算し、両 View から読む Upload Heap へ置く
[[nodiscard]] Result<void> prepare_skinned_draws(const SceneRendererState &a_scene, MeshFrame &a_frame,
                                                 const MeshViewInputs &a_views, bool a_drawsBones)
{
    const auto &active = *a_scene.active;
    const auto *boneObject = a_drawsBones && active.views.boneDebugObject
        ? &active.snapshot.objects[*active.views.boneDebugObject] : nullptr;
    std::map<std::string_view, std::size_t> geometryIndices;
    std::map<SkinPoseKey, std::uint64_t> paletteOffsets;
    std::vector<LightingTransform> palettes;
    std::vector<math::float4x4> pose;
    std::vector<std::array<SkinnedObjectRecord, k_viewCount>> objects;
    for (const auto &object : active.snapshot.objects)
    {
        const auto mesh = active.meshAssets->find(object.meshId);
        if (mesh == active.meshAssets->end() || !mesh->second.geometry->skin.animation)
        {
            continue;
        }
        const auto &asset = mesh->second.geometry;
        const auto [entry, isNew] = geometryIndices.try_emplace(object.meshId, a_frame.skinnedGeometries.size());
        if (isNew)
        {
            auto acquired = acquire_ready(*a_scene.meshes, asset->handle);
            if (!acquired.has_value())
            {
                return Result<void>::failure(*acquired.try_error());
            }
            a_frame.skinnedGeometries.push_back({asset, acquired.take_value()});
        }
        const auto *lease = a_frame.skinnedGeometries[entry->second].mesh.get();
        if (!lease)
        {
            continue;
        }
        if (object.animation && !is_valid_animation_frame(*object.animation))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Skin.animation"});
        }
        const auto &skin = *asset->source->skin();
        const auto key = skin_pose_key(entry->second, skin, object.animation, active.views.animationTimeSeconds);
        const auto [palette, isNewPose] = paletteOffsets.try_emplace(key, palettes.size() * sizeof(LightingTransform));
        if (isNewPose || boneObject == &object)
        {
            pose.resize(skin.joints.size());
            std::optional<AnimationTransitionSample> transition;
            if (key.weight < 1.0f)
            {
                transition = AnimationTransitionSample{key.fromClip, key.fromSeconds, key.weight};
            }
            auto sampled = asset->skin.animation->sample(key.clip, key.seconds, pose, transition);
            if (!sampled.has_value())
            {
                return sampled;
            }
            if (boneObject == &object)
            {
                auto lines = append_bone_debug_lines(a_frame.boneDebugLines, skin.joints, pose, object.world);
                if (!lines.has_value())
                {
                    return lines;
                }
            }
            if (isNewPose)
            {
                for (std::size_t index = 0; index < pose.size(); ++index)
                {
                    // Cue は行 Vector を使い、基準頂点を Joint 座標へ戻してからその姿勢を適用する
                    const auto deform = skin.joints[index].inverseBind * pose[index];
                    if (!math::is_finite(deform))
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Skin.palette"});
                    }
                    palettes.push_back(make_lighting_transform(deform));
                }
            }
        }
        const auto offset = objects.size() * sizeof(std::array<SkinnedObjectRecord, k_viewCount>);
        auto &records = objects.emplace_back();
        const auto world = make_lighting_transform(object.world);
        for (std::size_t view = 0; view < a_views.cameras.size(); ++view)
        {
            if (a_views.cameras[view])
            {
                const auto wvp = object.world * a_views.cameras[view]->view * a_views.projections[view];
                if (!math::is_finite(wvp))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Skin.transform"});
                }
                records[view] = {pack_scene_matrix(wvp), world, object.baseColorOverride.value_or(k_noBaseColorOverride)};
            }
        }
        const auto &range = lease->draw_range();
        const auto append = [&](MeshIndexRange a_indices, const SceneMeshSection *a_section)
        {
            const auto material = resolve_material(object, a_section);
            const auto materialId = material ? a_frame.materials->ids.find(*material)->second : 0u;
            const auto &origin = object.world.values[3];
            a_frame.skinnedDraws.push_back({entry->second, a_indices, materialId, offset, palette->second,
                                          {origin[0], origin[1], origin[2]}});
        };
        const auto sections = object_sections(mesh->second, object.modelMeshIndex);
        if (sections.empty())
        {
            append({range.firstIndex, range.indexCount}, nullptr);
        }
        for (const auto &section : sections)
        {
            append({range.firstIndex + section.firstIndex, section.indexCount}, &section);
        }
    }
    if (a_frame.skinnedDraws.empty())
    {
        return Result<void>::success();
    }
    const auto paletteBytes = std::as_bytes(std::span{palettes});
    const auto objectBytes = std::as_bytes(std::span{objects});
    const auto size = paletteBytes.size() + objectBytes.size();
    if (!a_frame.skinnedUpload || a_frame.skinnedUpload->buffer_size() < size)
    {
        auto upload = dx12::DX12GpuResource::create_buffer(*a_scene.resources->device.device(),
            {size, GpuMemoryUsage::Upload}, L"CueEngine Scene Skin Frame");
        if (!upload.has_value())
        {
            return Result<void>::failure(*upload.try_error());
        }
        a_frame.skinnedUpload = upload.take_value();
    }
    auto written = a_frame.skinnedUpload->write(0, paletteBytes);
    if (!written.has_value())
    {
        return written;
    }
    for (auto &draw : a_frame.skinnedDraws)
    {
        draw.objectOffset += paletteBytes.size();
    }
    return a_frame.skinnedUpload->write(paletteBytes.size(), objectBytes);
}

/// @brief 低頻度の構造更新と既存 CPU 経路の作業領域。常駐可能な入力は Graph に移す
struct MeshDrawPreparation final
{
    PreparedMeshDraws draws;
    std::vector<MeshHandle> meshHandles;
    std::vector<BillboardLodInput> billboards;
    std::vector<std::uint32_t> candidateViews;
    std::vector<LightingTransform> lightingTransforms;
    std::array<std::vector<matrixRecord>, k_viewCount> transforms;
    std::array<std::vector<meshletEyeRecord>, k_viewCount> meshletEyes;
    bool canStayResident = false;
};

/// @brief 同じ Mesh の範囲を再利用し、Compute が読む連続した候補を GPU 枠に転送する
class MeshUploadPass final : public FrameGraphPass
{
  public:
    /// @brief 間接描画 Pass 群と同じ Graph の資源を借用する
    explicit MeshUploadPass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph))
    {
    }

    /// @brief PIX とエラーに表示する Pass 名を返す
    const char *name() const noexcept override
    {
        return "Scene.Upload";
    }
    /// @brief Copy・Compute・Draw は同じ Queue 上で順序付ける
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 後続 Pass の入出力となる Default Buffer を確保する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            for (std::size_t index = 0; index < k_buffers.size(); ++index)
            {
                if (index >= MeshletRanges && !m_graph->options.enableMeshShader)
                {
                    continue;
                }
                if (view != 0 && index == MeshletRanges)
                {
                    m_graph->buffers[view][index] = m_graph->buffers[0][index];
                    continue;
                }
                if (view != 0 && std::ranges::find(k_sharedUploadBuffers, static_cast<Buffer>(index)) !=
                                     k_sharedUploadBuffers.end())
                {
                    m_graph->buffers[view][index] = m_graph->buffers[0][index];
                    continue;
                }
                const auto &spec = k_buffers[index];
                const auto name = view == 0 ? std::string(spec.name) : std::string("Secondary.") + spec.name;
                // 別 View の GPU アドレスを維持して、GPU 枠ごとに必要な分だけ確保する
                auto created = a_builder.create_growing_buffer(name, spec.desc,
                    [scene = m_graph->scene, buffer = static_cast<Buffer>(index)]() noexcept
                    {
                        return required_buffer_size(*scene, buffer);
                    });
                if (!created.has_value())
                {
                    return Result<void>::failure(*created.try_error());
                }
                m_graph->buffers[view][index] = created.take_value();
            }
        }
        return Result<void>::success();
    }

    /// @brief Upload 先だけを宣言し、固定 State の Upload Heap は GPU 枠で保持する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        for (const auto buffer : k_sharedUploadBuffers)
        {
            auto used = a_builder.use(m_graph->buffers[0][buffer], FrameGraphAccess::Write,
                                      FrameGraphResourceState::CopyDestination);
            if (!used.has_value())
                return used;
        }
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            for (const auto buffer : {Transforms, Candidates, Instances, Arguments, CommandCounts, HiZBounds,
                                      HiZCellBounds, HiZCellIndices, GpuSelectionInputs})
            {
                auto used = a_builder.use(m_graph->buffers[view][buffer], FrameGraphAccess::Write,
                                          FrameGraphResourceState::CopyDestination);
                if (!used.has_value())
                {
                    return used;
                }
            }
            if (m_graph->options.enableMeshShader)
            {
                for (const auto buffer : {MeshletRanges, MeshArguments, MeshCommandCounts, MeshletLocalEyes})
                {
                    if (view != 0 && buffer == MeshletRanges)
                    {
                        continue;
                    }
                    auto used = a_builder.use(m_graph->buffers[view][buffer], FrameGraphAccess::Write,
                                              FrameGraphResourceState::CopyDestination);
                    if (!used.has_value())
                    {
                        return used;
                    }
                }
            }
        }
        return Result<void>::success();
    }

    /// @brief 実際に提出したデータだけを次に同じ GPU 枠を使う Frame の差分基準にする
    void on_frame_submitted(std::uint32_t a_frameIndex) noexcept override
    {
        auto &frame = m_graph->frames[a_frameIndex];
        if (frame.hasPendingUploadHistory)
        {
            frame.hasSubmittedUploadHistory = true;
            frame.hasPendingUploadHistory = false;
        }
    }

    /// @brief Snapshot の所有値から Mesh と Page を解決し、候補の参照を GPU へ公開する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native || a_context.frame_index() >= m_graph->frames.size())
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.context"});
        auto &frame = m_graph->frames[a_context.frame_index()];
        frame.hasPendingUploadHistory = false;
        // Graph が同じ GPU 枠の Fence を待った後なので、前回の Page を返せる
        frame.meshes.clear();
        frame.pages.clear();
        frame.skinnedDraws.clear();
        frame.translucentDraws.clear();
        frame.skinnedGeometries.clear();
        frame.boneDebugLines.clear();
        frame.skyboxUpload.reset();
        frame.skybox.reset();
        frame.specularIbl = {};
        frame.materials.reset();
        frame.selected.reset();
        frame.lighting = {};
        frame.spotShadowCount = 0;
        frame.candidateCounts = {};
        frame.occlusionCellCounts = {};
        for (auto &occluders : frame.occluders)
        {
            occluders.clear();
        }
        frame.groupCount = 0;
        frame.gpuTransformCount = 0;
        frame.hasSeparateCandidates = false;
        frame.usesMeshShader = false;
        frame.meshletCullFlags = 0;
        const auto &scene = *m_graph->scene;
        // 前に提出した Cube は同じ Asset の描画に再利用し、差し替え前の世代は GPU 枠が保持する
        if (m_graph->submittedSkybox &&
            (!scene.active || scene.active->views.skybox != m_graph->submittedSkybox->texture->source))
        {
            m_graph->submittedSkybox.reset();
        }
        // 最後の GPU 枠が解放された退役 Mesh は、新しい Upload を待たず Pool に戻す
        auto collected = scene.meshes->collect_retired();
        if (!collected.has_value())
        {
            return Result<void>::failure(*collected.try_error());
        }
        if (!scene.active || scene.active->snapshot.objects.empty())
        {
            m_graph->residentDraws.reset();
            return Result<void>::success();
        }
        const auto &views = scene.active->views;
        frame.materials = scene.active->materials;
        auto *device = scene.resources->device.device();
        if (uses_specular_ibl(views) && frame.materials && frame.materials->hasMetallicRoughness &&
            (m_graph->camera(0) || m_graph->camera(1)))
        {
            auto prepared = prepare_skybox(*m_graph, *native, frame, views.skybox);
            if (!prepared.has_value())
            {
                return prepared;
            }
            if (frame.skybox)
            {
                frame.specularIbl = {std::cos(views.skyboxRotationRadians), std::sin(views.skyboxRotationRadians),
                                     views.specularIblIntensity, float(views.skybox->data.mipCount - 1)};
                auto descriptors = prepare_scene_texture_heap(*device, frame);
                if (!descriptors.has_value())
                {
                    return descriptors;
                }
            }
        }
        const bool requestsMeshShader = m_graph->options.enableMeshShader && requests_mesh_shader(views);
        const bool usesMeshletHiZ = requestsMeshShader && uses_meshlet_hiz(views);
        if (requestsMeshShader)
        {
            frame.meshletCullFlags = (views.gpuMeshletFrustumCulling ? k_meshletFrustumCull : 0u) |
                                    (views.gpuMeshletConeCulling ? k_meshletConeCull : 0u) |
                                    (usesMeshletHiZ ? k_meshletOcclusionCull : 0u);
        }
        const bool usesGpuSelection = uses_gpu_selection(views);
        const bool cullsMeshletCones = (frame.meshletCullFlags & k_meshletConeCull) != 0;
        const bool cullsMeshlets = views.frustumCulling == SceneFrustumCulling::CpuMeshlet;
        const bool cullsSections = views.frustumCulling == SceneFrustumCulling::CpuSection || cullsMeshlets ||
                                   (views.frustumCulling == SceneFrustumCulling::GpuSection && !usesGpuSelection);
        const bool buildsOnCpu = views.indirectBuild == SceneIndirectBuild::Cpu;
        const bool buildsHiZ = uses_gpu_hiz(views) || usesMeshletHiZ;
        const char *cullingName = usesGpuSelection ? "GPU SECTION" :
            cullsMeshlets ? "MESHLET" : cullsSections ? "SECTION" :
            views.frustumCulling != SceneFrustumCulling::Off ? "CPU" : "OFF";
        const char *indirectName = buildsOnCpu ? "CPU" : "GPU";
        const TimingTraceFrame logicalFrame(scene.active->frameNumber);
        TimingTraceScope prepScope("Scene.PrepareCandidates");
        const bool isTracyConnected = tracy_is_connected();
        using clock = std::chrono::steady_clock;
        const auto prepStarted = isTracyConnected ? clock::now() : clock::time_point{};
        const auto &snapshot = scene.active->snapshot;
        const auto localLightCount = local_light_count(snapshot);
        const bool hasDiffuseIbl = uses_diffuse_ibl(views);
        if (snapshot.ambientLight || localLightCount != 0 || !snapshot.directionalLights.empty() || hasDiffuseIbl ||
            frame.specularIbl[2] > 0.0f)
        {
            const auto ambient = snapshot.ambientLight.value_or(RenderAmbientLight{{}, 0.0f});
            const auto spotLightCount = static_cast<std::uint32_t>(snapshot.spotLights.size());
            const auto diffuseFlags = views.diffuseModel == SceneDiffuseModel::HalfLambert ? k_halfLambertDiffuse : 0u;
            frame.lighting = {ambient.color * ambient.intensity,
                              static_cast<std::uint32_t>(localLightCount), {},
                              k_lightingEnabled | diffuseFlags | (spotLightCount << k_spotLightCountShift), {},
                              static_cast<std::uint32_t>(snapshot.directionalLights.size())};
            if (hasDiffuseIbl)
            {
                frame.lighting.flags |= k_diffuseIblEnabled;
            }
        }
        // Page と Material は共有する。Camera と視錐台判定は View ごとに独立させる
        MeshViewInputs viewInputs;
        auto &[cameras, projections, billboardBases, activeViewMask] = viewInputs;
        bool canUseGpuTransforms = usesGpuSelection;
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            const auto *camera = m_graph->camera(view);
            if (camera)
            {
                auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                          float(a_context.width()) / float(a_context.height()),
                                                          camera->nearClip, camera->farClip);
                if (!projection.has_value())
                {
                    return Result<void>::failure(*projection.try_error());
                }
                cameras[view] = camera;
                projections[view] = projection.take_value();
                frame.projections[view] = projections[view];
                canUseGpuTransforms = canUseGpuTransforms && math::is_finite(camera->view);
                if (views.useBillboardLod)
                {
                    auto basis = inverse_view_basis(camera->view);
                    if (basis.has_value())
                    {
                        billboardBases[view] = basis.take_value();
                    }
                }
                activeViewMask |= 1u << view;
            }
        }
        if (activeViewMask == 0)
        {
            return Result<void>::success();
        }
        if (!frame.materials)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Upload.materials"});
        }
        const bool hasSkinnedMeshes = scene.active->hasSkinnedMeshes && draws_skinned_meshes(views);
        if (hasSkinnedMeshes)
        {
            auto skinned = prepare_skinned_draws(scene, frame, viewInputs,
                                                 m_graph->options.enablePrimaryDebug && cameras[0] != nullptr);
            if (!skinned.has_value())
            {
                return skinned;
            }
        }
        canUseGpuTransforms = canUseGpuTransforms && !hasSkinnedMeshes && !scene.active->hasTranslucentMaterials;

        const ResidentMeshKey residentKey{activeViewMask, frame.meshletCullFlags, requestsMeshShader, buildsHiZ,
            views.useBillboardLod, views.useAuthoredLods, views.lod,
            m_graph->options.enablePrimaryDebug ? views.outlinedObject : std::nullopt};
        auto &resident = m_graph->residentDraws;
        if (!canUseGpuTransforms || (resident && (resident->key != residentKey ||
            resident->meshAssets != scene.active->meshAssets || resident->materials != frame.materials ||
            !std::ranges::equal(resident->objects, snapshot.objects, has_same_draw_binding))))
        {
            resident.reset();
        }
        if (resident)
        {
            auto refreshed = update_resident_transforms(*resident, snapshot.objects, cameras, projections, billboardBases);
            if (!refreshed.has_value())
            {
                resident.reset();
                return Result<void>::failure(*refreshed.try_error());
            }
            if (!refreshed.take_value())
            {
                resident.reset();
            }
        }
        if (resident)
        {
            // 既存 Page に Asset の転送が入る場合がある。参照できる間だけ現在の GPU 枠で借用する
            for (const auto handle : resident->meshHandles)
            {
                auto acquired = acquire_ready(*scene.meshes, handle);
                if (!acquired.has_value())
                {
                    return Result<void>::failure(*acquired.try_error());
                }
                auto lease = acquired.take_value();
                if (!lease)
                {
                    resident.reset();
                    frame.meshes.clear();
                    break;
                }
                frame.meshes.push_back(std::move(lease));
            }
        }

        MeshDrawPreparation prepared;
        const bool reused = resident != nullptr;
        if (!reused)
        {
            auto ready = prepare_draws(a_context, frame, viewInputs, residentKey, prepared, cullingName, isTracyConnected);
            if (!ready.has_value())
            {
                return ready;
            }
            if (canUseGpuTransforms && prepared.canStayResident && !frame.hasSeparateCandidates &&
                !prepared.draws.candidates.empty())
            {
                auto next = std::make_unique<ResidentMeshDraws>();
                next->revision = ++m_graph->nextTopologyRevision;
                next->key = residentKey;
                next->meshAssets = scene.active->meshAssets;
                next->materials = frame.materials;
                next->objects = snapshot.objects;
                next->draws = std::move(prepared.draws);
                next->meshHandles = std::move(prepared.meshHandles);
                next->drawPages = frame.pages;
                next->selected = frame.selected;
                next->billboards = std::move(prepared.billboards);
                next->lightingTransforms = std::move(prepared.lightingTransforms);
                next->projections = projections;
                next->transforms = std::move(prepared.transforms);
                next->meshletEyes = std::move(prepared.meshletEyes);
                next->usesMeshShader = frame.usesMeshShader;
                for (std::size_t view = 0; view < k_viewCount; ++view)
                {
                    if (cameras[view])
                    {
                        next->cameraViews[view] = cameras[view]->view;
                    }
                }
                resident = std::move(next);
            }
        }
        if (resident)
        {
            if (reused)
            {
                frame.pages = resident->drawPages;
                frame.usesMeshShader = resident->usesMeshShader;
                frame.selected = resident->selected;
                if (frame.selected && residentKey.outlinedObject)
                {
                    frame.selected->worldViewProjection = resident->transforms[0][*residentKey.outlinedObject];
                }
                for (std::size_t view = 0; view < k_viewCount; ++view)
                {
                    if (cameras[view])
                    {
                        frame.candidateCounts[view] = static_cast<std::uint32_t>(resident->draws.candidates.size());
                        trace_tracy_draw_candidates(view == 0 && m_graph->options.hasSecondaryView ? "Scene View" : "Game View",
                            scene.active->frameNumber, cullingName, scene.active->candidateCount, frame.candidateCounts[view]);
                    }
                }
            }
        }

        const auto &draws = resident ? resident->draws : prepared.draws;
        const auto &[candidates, candidateBounds, meshRanges, meshletRanges, sortedGpuInputs, pages] = draws;
        const auto &candidateViews = prepared.candidateViews;
        const auto &lightingTransforms = resident ? resident->lightingTransforms : prepared.lightingTransforms;
        const auto &transforms = resident ? resident->transforms : prepared.transforms;
        const auto &meshletEyes = resident ? resident->meshletEyes : prepared.meshletEyes;
        if (canUseGpuTransforms)
        {
            frame.gpuTransformCount = static_cast<std::uint32_t>(lightingTransforms.size());
        }
        if (candidates.empty() && frame.skinnedDraws.empty() && frame.translucentDraws.empty())
        {
            if (isTracyConnected)
            {
                trace_tracy_scene_work(scene.active->frameNumber, cullingName, indirectName,
                                       clock::now() - prepStarted, {}, 0);
            }
            return Result<void>::success();
        }

        prepScope.finish();
        const auto prepTime = isTracyConnected ? clock::now() - prepStarted : clock::duration{};
        auto indirectTime = clock::duration{};
        // CPU の光源データから GPU の共通形式へ詰める。影の担当は深度を記録する Pass が決める
        std::vector<LightRecord> lights;
        lights.reserve(light_record_count(snapshot));
        for (const auto &light : snapshot.pointLights)
        {
            lights.push_back({light.position, light.range, light.color, light.intensity});
        }
        for (const auto &light : snapshot.spotLights)
        {
            lights.push_back({light.position, light.range, light.color, light.intensity});
        }
        for (const auto &light : snapshot.directionalLights)
        {
            lights.push_back({light.direction, 0.0f, light.color, light.intensity});
        }
        // スポット光源にだけ必要な方向と角度を、照明の基本情報とは別の連続範囲に置く
        const auto conesStart = lights.size();
        for (const auto &light : snapshot.spotLights)
        {
            LightRecord cone{light.direction, light.cosOuterAngle, {light.cosInnerAngle, 0.0f, 0.0f}, 0.0f};
            if (frame.spotShadowCount < k_maxSpotShadowCount && casts_spot_shadow(light))
            {
                if (auto projection = spot_shadow_projection(light))
                {
                    frame.spotShadowProjections[frame.spotShadowCount++] = *projection;
                    // 0 は影なし。Shader と深度描画は同じ Slot を参照する
                    cone.intensity = static_cast<float>(frame.spotShadowCount);
                }
            }
            lights.push_back(cone);
        }
        if (frame.spotShadowCount > 0)
        {
            // 1 灯のときは従来の解像度、複数灯のときは右上を 4 分割する
            const auto tileSize = frame.spotShadowCount == 1 ? k_shadowTileSize : k_spotShadowTileSize;
            for (auto &cone : std::span{lights}.subspan(conesStart))
            {
                cone.color.y = static_cast<float>(tileSize);
            }
        }
        if (hasDiffuseIbl)
        {
            // 影 Pass が後で埋める範囲を確保し、その直後に 2 係数ずつ格納する
            const auto &sh = *views.diffuseIbl;
            lights.resize(lights.size() + k_maxShadowRecords);
            for (std::size_t index = 0; index + 1 < sh.size(); index += 2)
            {
                lights.push_back({sh[index], 0.0f, sh[index + 1], 0.0f});
            }
            lights.push_back({sh.back(), 0.0f,
                              {std::cos(views.skyboxRotationRadians), std::sin(views.skyboxRotationRadians),
                               views.diffuseIblIntensity}, 0.0f});
        }
        const std::array payloads = {std::as_bytes(std::span<const MeshRange>{meshRanges}),
                                     std::as_bytes(std::span<const Page>{pages}),
                                     std::as_bytes(std::span<const LightingTransform>{lightingTransforms}),
                                     std::as_bytes(std::span<const LightRecord>{lights})};
        std::uint64_t capacity = m_graph->view_count() *
            (required_buffer_size(scene, Transforms) + required_buffer_size(scene, Candidates));
        if (buildsHiZ)
        {
            capacity += m_graph->view_count() * required_buffer_size(scene, HiZBounds);
        }
        if (uses_gpu_cells(views))
        {
            capacity += m_graph->view_count() *
                (required_buffer_size(scene, HiZCellBounds) + required_buffer_size(scene, HiZCellIndices));
        }
        if (usesGpuSelection)
        {
            capacity += m_graph->view_count() * required_buffer_size(scene, GpuSelectionInputs);
        }
        if (frame.usesMeshShader && frame.meshletCullFlags != 0)
        {
            capacity += m_graph->view_count() * required_buffer_size(scene, MeshletLocalEyes);
        }
        for (const auto buffer : k_sharedUploadBuffers)
        {
            capacity += required_buffer_size(scene, buffer);
        }
        if (buildsOnCpu)
        {
            for (const auto buffer : {Instances, Arguments, CommandCounts})
            {
                capacity += m_graph->view_count() * required_buffer_size(scene, buffer);
            }
            if (frame.usesMeshShader)
            {
                capacity += m_graph->view_count() *
                    (required_buffer_size(scene, MeshArguments) + required_buffer_size(scene, MeshCommandCounts));
            }
        }
        else if (frame.usesMeshShader)
        {
            capacity += required_buffer_size(scene, MeshletRanges);
        }
        if (!frame.upload || frame.upload->buffer_size() < capacity)
        {
            // この GPU 枠の Fence は回収済みなので、旧 Upload を安全に差し替えられる
            auto created = dx12::DX12GpuResource::create_buffer(
                *scene.resources->device.device(), {capacity, GpuMemoryUsage::Upload}, L"CueEngine Scene Upload");
            if (!created.has_value())
                return Result<void>::failure(*created.try_error());
            frame.upload = created.take_value();
        }
        const bool usesIncremental = usesGpuSelection || views.useIncrementalUploads;
        const bool canReuseHistory = frame.hasSubmittedUploadHistory && usesIncremental;
        frame.hasSubmittedUploadHistory = false;
        if (!usesIncremental)
        {
            // OFF に切り替わった枠では差分比較用に保持していた CPU Bytes を返す
            frame.uploadHistory = {};
        }
        std::uint64_t offset = 0;
        const auto copy_payload = [&](FrameGraphResourceHandle a_target, std::span<const std::byte> a_payload,
                                      std::size_t a_destinationOffset)
        {
            auto written = frame.upload->write(offset, a_payload);
            if (!written.has_value())
            {
                return written;
            }
            auto copied = native->copy_upload_buffer(*frame.upload, a_target, a_payload.size(), offset,
                                                     a_destinationOffset);
            offset += a_payload.size();
            return copied;
        };
        const auto upload = [&](std::size_t a_view, Buffer a_buffer, std::span<const std::byte> a_payload,
                                bool a_isCpuOwned = true) -> Result<void>
        {
            if (a_payload.empty())
            {
                return Result<void>::success();
            }
            const auto target = m_graph->buffers[a_view][a_buffer];
            // GPU モードが書く引数・Count は同じ Frame Slot の旧 CPU Bytes と比較しない
            if (!usesIncremental || !a_isCpuOwned)
            {
                return copy_payload(target, a_payload, 0);
            }
            auto &history = frame.uploadHistory[a_view][a_buffer];
            auto *resource = native->resource(target);
            // 補助データと Transform は同じ枠の前回値と照合する。構造の入力は世代だけを比較する
            const bool isTopology = resident && (a_buffer == Candidates || a_buffer == MeshRanges ||
                a_buffer == Pages || a_buffer == GpuSelectionInputs || a_buffer == MeshletRanges);
            const auto topologyRevision = isTopology ? resident->revision : 0;
            const bool hasMatchingResource = canReuseHistory && history.resource.Get() == resource;
            if (hasMatchingResource && isTopology && history.topologyRevision == topologyRevision)
            {
                return Result<void>::success();
            }
            if (!hasMatchingResource || isTopology || history.topologyRevision != 0)
            {
                auto copied = copy_payload(target, a_payload, 0);
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            else
            {
                // 完全一致が多い固定 Camera / 静止 Object は比較一回で転送を省く
                if (history.bytes.size() == a_payload.size() &&
                    std::memcmp(history.bytes.data(), a_payload.data(), a_payload.size()) == 0)
                {
                    return Result<void>::success();
                }
                const auto stride = static_cast<std::size_t>(k_buffers[a_buffer].desc.byteSize);
                const auto equal_record = [&](std::size_t a_offset)
                {
                    return a_offset < history.bytes.size() &&
                           std::memcmp(history.bytes.data() + a_offset, a_payload.data() + a_offset, stride) == 0;
                };
                for (std::size_t position = 0; position < a_payload.size();)
                {
                    if (equal_record(position))
                    {
                        position += stride;
                        continue;
                    }
                    const auto begin = position;
                    do
                    {
                        position += stride;
                    } while (position < a_payload.size() && !equal_record(position));
                    auto copied = copy_payload(target, a_payload.subspan(begin, position - begin), begin);
                    if (!copied.has_value())
                    {
                        return copied;
                    }
                }
            }
            history.resource = resource;
            history.topologyRevision = topologyRevision;
            if (isTopology)
            {
                history.bytes.clear();
            }
            else
            {
                history.bytes.assign(a_payload.begin(), a_payload.end());
            }
            return Result<void>::success();
        };
        for (std::size_t index = 0; index < payloads.size(); ++index)
        {
            const auto buffer = k_sharedUploadBuffers[index];
            // CPU が間接引数を作る場合も、Modern の材質評価は GPU 上で MeshRange を読む
            if (buildsOnCpu && (buffer == Pages ||
                                (buffer == MeshRanges && views.meshMode == SceneMeshMode::Classic)))
            {
                continue;
            }
            auto copied = upload(0, buffer, payloads[index]);
            if (!copied.has_value())
            {
                return copied;
            }
        }
        if (frame.usesMeshShader && !buildsOnCpu)
        {
            auto copied = upload(0, MeshletRanges, std::as_bytes(std::span{meshletRanges}));
            if (!copied.has_value())
            {
                return copied;
            }
        }
        if (!frame.hasSeparateCandidates)
        {
            auto copied = upload(0, Candidates, std::as_bytes(std::span{candidates}));
            if (!copied.has_value())
            {
                return copied;
            }
        }
        std::vector<Candidate> visible;
        std::vector<occlusionBounds> viewBounds;
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (frame.candidateCounts[view] == 0)
            {
                continue;
            }
            auto copied = Result<void>::success();
            if (frame.gpuTransformCount == 0)
            {
                copied = upload(view, Transforms, std::as_bytes(std::span{transforms[view]}));
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            else
            {
                // UAV が前の CPU 転送結果を上書きする。CPU 経路へ戻ったときは必ず転送し直す
                frame.uploadHistory[view][Transforms] = {};
            }
            if (usesGpuSelection)
            {
                copied = upload(view, GpuSelectionInputs, std::as_bytes(std::span{sortedGpuInputs}));
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            if (frame.usesMeshShader && frame.meshletCullFlags != 0)
            {
                // 視錐台だけを使う時も、AS の未使用 Slot には有効な SRV を渡す
                const std::span<const meshletEyeRecord> eyes = cullsMeshletCones
                    ? std::span<const meshletEyeRecord>{meshletEyes[view]}
                    : std::span<const meshletEyeRecord>{&k_invalidMeshletEye, 1};
                copied = upload(view, MeshletLocalEyes, std::as_bytes(eyes));
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            std::span<const Candidate> viewCandidates = candidates;
            if (buildsHiZ)
            {
                viewBounds.clear();
            }
            if (frame.hasSeparateCandidates)
            {
                // 共通 Page の範囲内に View ごとの候補を詰める。CPU も同じ候補番号を使う
                visible.clear();
                visible.reserve(frame.candidateCounts[view]);
                const auto viewBit = 1u << view;
                for (std::size_t index = 0; index < candidates.size(); ++index)
                {
                    if ((candidateViews[index] & viewBit) != 0)
                    {
                        visible.push_back(candidates[index]);
                        if (buildsHiZ)
                        {
                            viewBounds.push_back(candidateBounds[index]);
                        }
                    }
                }
                viewCandidates = visible;
                copied = upload(view, Candidates, std::as_bytes(viewCandidates));
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            if (buildsHiZ)
            {
                if (!frame.hasSeparateCandidates)
                {
                    viewBounds = candidateBounds;
                }
                select_hiz_occluders(viewCandidates, viewBounds, transforms[view], meshRanges, frame.pages,
                    sortedGpuInputs, frame.materials->values, a_context.width(), a_context.height(), views,
                    frame.occluders[view]);
                if (!frame.occluders[view].empty())
                {
                    copied = upload(view, HiZBounds, std::as_bytes(std::span{viewBounds}));
                    if (!copied.has_value())
                    {
                        return copied;
                    }
                    if (uses_gpu_cells(views))
                    {
                        auto cells = group_occlusion_cells(viewCandidates, viewBounds, lightingTransforms,
                                                           views.gpuOcclusionCellSize);
                        if (!cells.bounds.empty())
                        {
                            frame.occlusionCellCounts[view] = static_cast<std::uint32_t>(cells.bounds.size());
                            copied = upload(view, HiZCellBounds, std::as_bytes(std::span{cells.bounds}));
                            if (!copied.has_value())
                            {
                                return copied;
                            }
                            copied = upload(view, HiZCellIndices, std::as_bytes(std::span{cells.indices}));
                            if (!copied.has_value())
                            {
                                return copied;
                            }
                        }
                    }
                }
            }
            if (buildsOnCpu)
            {
                TimingTraceScope indirectScope("Scene.BuildCpuIndirect");
                const auto indirectStarted = isTracyConnected ? clock::now() : clock::time_point{};
                const auto draws = build_cpu_indirect_draws(viewCandidates, transforms[view], meshRanges, frame.pages,
                                                           meshletRanges, frame.meshletCullFlags != 0);
                if (isTracyConnected)
                {
                    indirectTime += clock::now() - indirectStarted;
                }
                indirectScope.finish();
                const std::array outputs = {std::as_bytes(std::span{draws.instances}),
                                            std::as_bytes(std::span{draws.arguments}),
                                            std::as_bytes(std::span{draws.commandCounts})};
                constexpr std::array destinationBuffers = {Instances, Arguments, CommandCounts};
                for (std::size_t index = 0; index < outputs.size(); ++index)
                {
                    copied = upload(view, destinationBuffers[index], outputs[index], false);
                    if (!copied.has_value())
                    {
                        return copied;
                    }
                }
                if (frame.usesMeshShader)
                {
                    copied = upload(view, MeshArguments, std::as_bytes(std::span{draws.meshArguments}), false);
                    if (!copied.has_value())
                    {
                        return copied;
                    }
                    copied = upload(view, MeshCommandCounts, std::as_bytes(std::span{draws.meshCommandCounts}), false);
                    if (!copied.has_value())
                    {
                        return copied;
                    }
                }
            }
        }
        frame.groupCount = static_cast<std::uint32_t>(meshRanges.size());
        frame.hasPendingUploadHistory = usesIncremental;
        if (isTracyConnected)
        {
            trace_tracy_scene_work(scene.active->frameNumber, cullingName, indirectName, prepTime, indirectTime, offset);
        }
        return Result<void>::success();
    }

  private:
    /// @brief Mesh と Material の組合せを一度解決し、Page の順に安定した候補を構築する
    Result<void> prepare_draws(FrameGraphContext &a_context, MeshFrame &frame, const MeshViewInputs &a_views,
        const ResidentMeshKey &a_key, MeshDrawPreparation &a_prepared, const char *cullingName, bool isTracyConnected)
    {
        const auto &scene = *m_graph->scene;
        const auto &views = scene.active->views;
        const auto &snapshot = scene.active->snapshot;
        const auto &meshAssets = *scene.active->meshAssets;
        const auto &[cameras, projections, billboardBases, activeViewMask] = a_views;
        const auto occlusion = build_scene_occlusion(*m_graph, a_context, projections, cameras);
        const bool requestsMeshShader = a_key.usesMeshShader;
        const bool cullsMeshletCones = (a_key.meshletCullFlags & k_meshletConeCull) != 0;
        const bool usesGpuSelection = uses_gpu_selection(views);
        const bool usesCpuCulling = !usesGpuSelection && views.frustumCulling != SceneFrustumCulling::Off;
        const bool cullsMeshlets = views.frustumCulling == SceneFrustumCulling::CpuMeshlet;
        const bool cullsSections = views.frustumCulling == SceneFrustumCulling::CpuSection || cullsMeshlets ||
                                   (views.frustumCulling == SceneFrustumCulling::GpuSection && !usesGpuSelection);
        const bool usesGpuHiZ = a_key.usesHiZ;
        a_prepared.canStayResident = usesGpuSelection;

        struct ResolvedMesh final
        {
            const SceneMeshEntry *asset = nullptr;
            std::optional<std::uint32_t> leaseIndex;
        };
        std::map<std::string_view, ResolvedMesh> resolved;
        // 同じ Geometry の範囲と Material だけを同じ Batch にまとめる
        struct DrawGroup final
        {
            std::uint32_t meshLeaseIndex;
            MeshRange range;
            std::uint32_t candidateCount = 0;
            std::shared_ptr<const SceneMeshlets> meshlets;
            MeshletRange meshletRange;
        };
        std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> groupIndices;
        std::vector<DrawGroup> groups;
        std::vector<GpuSelectionRecord> gpuInputs;
        auto &candidates = a_prepared.draws.candidates;
        auto &candidateBounds = a_prepared.draws.candidateBounds;
        auto &candidateViews = a_prepared.candidateViews;
        auto &lightingTransforms = a_prepared.lightingTransforms;
        auto &transforms = a_prepared.transforms;
        auto &meshletEyes = a_prepared.meshletEyes;
        std::uint32_t candidateCountBeforeCulling = 0;
        std::array<std::uint64_t, k_viewCount> triangles{};
        candidates.reserve(scene.active->candidateCount);
        if (usesGpuHiZ)
        {
            candidateBounds.reserve(scene.active->candidateCount);
        }
        std::optional<std::uint32_t> billboardMeshIndex;
        if (views.useBillboardLod && scene.billboard.is_valid())
        {
            auto ready = acquire_ready(*scene.meshes, scene.billboard);
            if (!ready.has_value())
            {
                return Result<void>::failure(*ready.try_error());
            }
            if (*ready.try_value())
            {
                billboardMeshIndex = static_cast<std::uint32_t>(frame.meshes.size());
                frame.meshes.push_back(ready.take_value());
                if (a_prepared.canStayResident)
                {
                    a_prepared.meshHandles.push_back(scene.billboard);
                }
            }
            else
            {
                a_prepared.canStayResident = false;
            }
        }
        if (a_prepared.canStayResident)
        {
            a_prepared.billboards.reserve(snapshot.objects.size());
        }
        const bool keepsWorldTransforms = usesGpuSelection || uses_gpu_cells(views) ||
            (frame.lighting.flags & k_lightingEnabled) != 0;
        if (keepsWorldTransforms)
        {
            lightingTransforms.reserve(snapshot.objects.size());
        }
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (cameras[view])
            {
                transforms[view].reserve(snapshot.objects.size());
                if (cullsMeshletCones)
                {
                    meshletEyes[view].reserve(snapshot.objects.size());
                }
            }
        }
        std::uint32_t nextTransformIndex = 0;
        std::optional<LightingTransform> previousGpuLighting;
        const auto addTransforms = [&](const math::float4x4 &a_world,
                                       const std::array<math::float4x4, k_viewCount> &a_matrices)
        {
            if (keepsWorldTransforms)
            {
                // GPU で選別する全候補のうち、平行移動だけ異なる形状は同じ法線変換を共有できる
                if (usesGpuSelection && previousGpuLighting &&
                    std::equal(a_world.values.begin(), a_world.values.begin() + 3,
                               previousGpuLighting->world.values.begin()))
                {
                    auto lighting = *previousGpuLighting;
                    lighting.world = a_world;
                    lightingTransforms.push_back(lighting);
                }
                else
                {
                    lightingTransforms.push_back(make_lighting_transform(a_world));
                    if (usesGpuSelection)
                    {
                        previousGpuLighting = lightingTransforms.back();
                    }
                }
            }
            for (std::size_t view = 0; view < m_graph->view_count(); ++view)
            {
                if (cameras[view])
                {
                    transforms[view].push_back(pack_scene_matrix(a_matrices[view]));
                    if (cullsMeshletCones)
                    {
                        meshletEyes[view].push_back(make_meshlet_eye(a_matrices[view]));
                    }
                }
            }
            return nextTransformIndex++;
        };
        const auto registerDrawGroup = [&](std::uint32_t a_meshIndex, MeshRange a_range, std::uint32_t a_materialId,
                                           const std::shared_ptr<const SceneMeshlets> &a_meshlets,
                                           std::optional<std::size_t> a_meshletSection)
        {
            const auto [group, newGroup] = groupIndices.try_emplace(
                std::tuple{a_meshIndex, a_range.firstIndex, a_range.indexCount, a_materialId},
                static_cast<std::uint32_t>(groups.size()));
            if (newGroup)
            {
                DrawGroup draw{a_meshIndex, a_range};
                if (requestsMeshShader && a_meshlets)
                {
                    draw.meshlets = a_meshlets;
                    if (a_meshletSection && *a_meshletSection < a_meshlets->sections.size())
                    {
                        draw.meshletRange = a_meshlets->sections[*a_meshletSection];
                        frame.usesMeshShader |= draw.meshletRange.meshletCount != 0;
                    }
                }
                groups.push_back(std::move(draw));
                if (usesGpuSelection)
                {
                    gpuInputs.emplace_back();
                }
            }
            return group->second;
        };
        const auto appendCandidate = [&](std::uint32_t a_group, std::uint32_t a_materialId, std::uint32_t a_transform,
                                         std::uint32_t a_viewMask, const std::optional<std::array<float, 4>> &a_color,
                                         const MeshSphere &a_bounds, bool a_protectFromHiZ)
        {
            ++groups[a_group].candidateCount;
            if (a_viewMask != activeViewMask && !frame.hasSeparateCandidates)
            {
                // View が分かれた時点で、登録済みの共通候補にも View Mask を付ける
                candidateViews.assign(candidates.size(), activeViewMask);
                frame.hasSeparateCandidates = true;
            }
            candidates.push_back({a_transform, a_group, a_materialId, a_color.value_or(k_noBaseColorOverride)});
            if (usesGpuHiZ)
            {
                candidateBounds.push_back(pack_hiz_bounds(a_bounds, a_protectFromHiZ));
            }
            if (frame.hasSeparateCandidates)
            {
                candidateViews.push_back(a_viewMask);
            }
        };
        const auto addDrawCandidate = [&](std::uint32_t a_meshIndex, MeshRange a_range, std::uint32_t a_materialId,
                                          std::uint32_t a_transform, std::uint32_t a_viewMask,
                                          const std::optional<std::array<float, 4>> &a_color,
                                          const std::shared_ptr<const SceneMeshlets> &a_meshlets,
                                          std::optional<std::size_t> a_meshletSection, const MeshSphere &a_bounds,
                                          bool a_protectFromHiZ)
        {
            const auto group = registerDrawGroup(a_meshIndex, a_range, a_materialId, a_meshlets, a_meshletSection);
            appendCandidate(group, a_materialId, a_transform, a_viewMask, a_color, a_bounds, a_protectFromHiZ);
        };
        for (std::size_t objectIndex = 0; objectIndex < snapshot.objects.size(); ++objectIndex)
        {
            const auto &object = snapshot.objects[objectIndex];
            if (scene.active->hasSkinnedMeshes && draws_skinned_meshes(views))
            {
                const auto asset = meshAssets.find(object.meshId);
                if (asset != meshAssets.end() && asset->second.geometry->skin.animation)
                {
                    a_prepared.canStayResident = false;
                    continue;
                }
            }
            auto [entry, inserted] = resolved.try_emplace(object.meshId);
            if (inserted)
            {
                auto handle = scene.cube;
                if (object.meshId != k_cubeMeshId)
                {
                    const auto asset = meshAssets.find(object.meshId);
                    if (asset == meshAssets.end())
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.mesh_id"});
                    handle = asset->second.geometry->handle;
                    entry->second.asset = &asset->second;
                }
                auto acquired = acquire_ready(*scene.meshes, handle);
                if (!acquired.has_value())
                    return Result<void>::failure(*acquired.try_error());
                auto lease = acquired.take_value();
                if (lease)
                {
                    entry->second.leaseIndex = static_cast<std::uint32_t>(frame.meshes.size());
                    frame.meshes.push_back(std::move(lease));
                    if (a_prepared.canStayResident)
                    {
                        a_prepared.meshHandles.push_back(handle);
                    }
                }
                else
                {
                    a_prepared.canStayResident = false;
                }
            }
            if (!entry->second.leaseIndex)
                continue;
            const auto meshIndex = *entry->second.leaseIndex;
            const auto &range = frame.meshes[meshIndex]->draw_range();
            const auto *asset = entry->second.asset;
            const auto sections = asset ? object_sections(*asset, object.modelMeshIndex)
                                        : std::span<const SceneMeshSection>{};
            const auto isTransparent = [&](const SceneMeshSection *a_section)
            {
                const auto material = resolve_material(object, a_section);
                return material && frame.materials->values[frame.materials->ids.find(*material)->second].alphaMode ==
                    static_cast<std::uint32_t>(MaterialAlphaMode::Translucent);
            };
            const auto selectedDraw = [&](MeshIndexRange a_indices, const SceneMeshSection *a_section)
            {
                const auto material = resolve_material(object, a_section);
                const auto materialId = material ? frame.materials->ids.find(*material)->second : 0u;
                const float alphaFactor = object.baseColorOverride
                    ? (*object.baseColorOverride)[3] : frame.materials->values[materialId].baseColor[3];
                return SelectedMaskDraw{a_indices, materialId, alphaFactor};
            };
            const auto *objectBounds = &scene.cubeBounds;
            if (asset)
            {
                objectBounds = object.modelMeshIndex ? &asset->modelMeshBounds[*object.modelMeshIndex]
                                                    : &asset->geometry->bounds;
            }
            const auto sectionCount = static_cast<std::uint32_t>((std::max)(sections.size(), std::size_t{1}));
            candidateCountBeforeCulling += sectionCount;
            std::uint32_t visibleViewMask = 0;
            const bool containsTranslucency = scene.active->hasTranslucentMaterials &&
                (sections.empty() ? isTransparent(nullptr) :
                    std::ranges::any_of(sections, [&](const SceneMeshSection &a_section)
                    {
                        return isTransparent(&a_section);
                    }));
            const bool canUseBillboard = asset && billboardMeshIndex.has_value() && !containsTranslucency;
            const bool keepsOutline = m_graph->options.enablePrimaryDebug && views.outlinedObject == objectIndex;
            const auto billboardBounds = canUseBillboard ? billboard_bounds(*asset, object.modelMeshIndex) : MeshSphere{};
            const auto billboardDistance = canUseBillboard ? last_billboard_distance(*asset, views) : 0.0f;
            if (a_prepared.canStayResident)
            {
                a_prepared.billboards.push_back({billboardBounds, billboardDistance});
            }
            std::array<math::float4x4, k_viewCount> matrices{};
            for (std::size_t view = 0; view < m_graph->view_count(); ++view)
            {
                if (!cameras[view])
                {
                    continue;
                }
                auto &wvp = matrices[view];
                wvp = object.world * cameras[view]->view * projections[view];
                if (!math::is_finite(wvp))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.transform"});
                }
                if (canUseBillboard && billboardBases[view] &&
                    selects_billboard_lod(billboardBounds, wvp, billboardDistance))
                {
                    const auto world = make_billboard_world(billboardBounds, object.world, *billboardBases[view]);
                    if (world)
                    {
                        auto quadMatrices = std::array<math::float4x4, k_viewCount>{};
                        auto &quadWvp = quadMatrices[view];
                        quadWvp = *world * cameras[view]->view * projections[view];
                        if (math::is_finite(quadWvp) && has_billboard_quad_size(quadWvp))
                        {
                            a_prepared.canStayResident = false;
                            // Quad は元の球とは形が異なるので、自身の境界で可視判定する
                            if ((!(usesCpuCulling || usesGpuSelection) ||
                                 !outside_frustum(scene.billboardBounds, quadWvp)) &&
                                (!occlusion[view] || (view == 0 && keepsOutline) ||
                                 !is_scene_occluded(*occlusion[view], objectIndex, nullptr,
                                                    scene.billboardBounds, quadWvp)))
                            {
                                const auto material = resolve_material(object, sections.empty() ? nullptr : &sections.front());
                                const auto materialId = material ? frame.materials->ids.find(*material)->second : 0u;
                                const auto &quad = frame.meshes[*billboardMeshIndex]->draw_range();
                                const auto transform = addTransforms(*world, quadMatrices);
                                addDrawCandidate(*billboardMeshIndex, {quad.indexCount, quad.firstIndex, quad.baseVertex},
                                                 materialId, transform, 1u << view, object.baseColorOverride,
                                                 scene.billboardMeshlets, 0u, scene.billboardBounds, true);
                                ++frame.candidateCounts[view];
                                if (isTracyConnected)
                                {
                                    triangles[view] += quad.indexCount / 3u;
                                }
                                if (view == 0 && keepsOutline)
                                {
                                    frame.selected = SelectedMesh{*billboardMeshIndex, pack_scene_matrix(quadWvp),
                                        {selectedDraw({quad.firstIndex, quad.indexCount},
                                            sections.empty() ? nullptr : &sections.front())}};
                                }
                            }
                            continue;
                        }
                    }
                }
                if (!usesCpuCulling || !outside_frustum(*objectBounds, wvp))
                {
                    visibleViewMask |= 1u << view;
                }
            }
            if (visibleViewMask == 0)
            {
                continue;
            }
            const auto transformIndex = addTransforms(object.world, matrices);
            if ((visibleViewMask & 1u) != 0 && keepsOutline)
            {
                SelectedMesh selected{meshIndex, pack_scene_matrix(matrices[0]), {}};
                if (sections.empty())
                {
                    selected.draws.push_back(selectedDraw({range.firstIndex, range.indexCount}, nullptr));
                }
                else
                {
                    selected.draws.reserve(sections.size());
                    for (const auto &section : sections)
                    {
                        selected.draws.push_back(selectedDraw(
                            {range.firstIndex + section.firstIndex, section.indexCount}, &section));
                    }
                }
                frame.selected = std::move(selected);
            }
            const auto addCandidate = [&](const SceneMeshSection *a_section, std::size_t a_index)
            {
                const auto &bounds = a_section ? asset->sectionBounds[a_index] : *objectBounds;
                if (containsTranslucency && isTransparent(a_section))
                {
                    const auto material = resolve_material(object, a_section);
                    const auto materialId = frame.materials->ids.find(*material)->second;
                    const math::float3 center{static_cast<float>(bounds.center.x), static_cast<float>(bounds.center.y),
                                              static_cast<float>(bounds.center.z)};
                    const auto worldCenter = math::transform_point(center, object.world);
                    frame.translucentDraws.push_back({meshIndex,
                        {range.firstIndex + (a_section ? a_section->firstIndex : 0u),
                         a_section ? a_section->indexCount : range.indexCount},
                        materialId, visibleViewMask, object.world, object.baseColorOverride.value_or(k_noBaseColorOverride),
                        worldCenter.has_value() ? *worldCenter.try_value() : math::float3{}});
                    return;
                }
                auto sectionViewMask = visibleViewMask;
                std::array<const MeshLodRange *, k_viewCount> lods{};
                const bool usesDistance = asset && !asset->geometry->lodLevels.empty();
                const bool hasLod = (usesDistance ? views.useAuthoredLods : views.lod) &&
                    asset && a_index < asset->geometry->lods.size();
                if (usesGpuSelection)
                {
                    const auto material = resolve_material(object, a_section);
                    const auto materialId = material ? frame.materials->ids.find(*material)->second : 0u;
                    const auto &drawMeshlets = asset ? asset->geometry->meshlets : scene.cubeMeshlets;
                    const auto baseFirst = range.firstIndex + (a_section ? a_section->firstIndex : 0u);
                    const auto baseCount = a_section ? a_section->indexCount : range.indexCount;
                    const auto baseGroup = registerDrawGroup(meshIndex, {baseCount, baseFirst, range.baseVertex},
                                                             materialId, drawMeshlets, a_index);
                    if (gpuInputs[baseGroup].flags == 0)
                    {
                        GpuSelectionRecord input;
                        input.sectionBounds = pack_hiz_bounds(bounds, false);
                        // 区画を持つ場合は親 Model の付け方によらず、同じ区画の包絡球で検証する
                        input.objectBounds = input.sectionBounds;
                        input.flags = a_section ? k_gpuCullSection : k_gpuCullObject;
                        if (hasLod)
                        {
                            input.flags |= usesDistance ? k_gpuDistanceLod : k_gpuAutomaticLod;
                            const auto &levels = asset->geometry->lods[a_index];
                            for (std::size_t lod = 0; lod < levels.size(); ++lod)
                            {
                                const auto &level = levels[lod];
                                if (level.indices.indexCount != 0)
                                {
                                    input.lodGroups[lod] = registerDrawGroup(meshIndex,
                                        {level.indices.indexCount, range.firstIndex + level.indices.firstIndex,
                                         range.baseVertex}, materialId, drawMeshlets, level.meshletSection);
                                    input.distances[lod] = level.switchDistanceMeters;
                                    input.errors[lod] = level.error;
                                }
                            }
                        }
                        gpuInputs[baseGroup] = input;
                    }
                    const auto &hiZBounds = hasLod ? asset->geometry->bounds : bounds;
                    appendCandidate(baseGroup, materialId, transformIndex, sectionViewMask, object.baseColorOverride,
                                    hiZBounds, keepsOutline);
                    for (std::size_t view = 0; view < m_graph->view_count(); ++view)
                    {
                        frame.candidateCounts[view] += (sectionViewMask >> view) & 1u;
                    }
                    return;
                }
                const auto meshlets = cullsMeshlets && asset && asset->geometry->meshletBounds
                    ? asset->geometry->meshletBounds->section(a_index) : std::span<const MeshSphere>{};
                for (std::size_t view = 0; view < m_graph->view_count(); ++view)
                {
                    const auto viewBit = 1u << view;
                    if ((sectionViewMask & viewBit) == 0)
                    {
                        continue;
                    }
                    if ((cullsSections && a_section && outside_frustum(bounds, matrices[view])) ||
                        (occlusion[view] && (view != 0 || !keepsOutline) &&
                         is_scene_occluded(*occlusion[view], objectIndex, a_section, bounds, matrices[view])))
                    {
                        sectionViewMask &= ~viewBit;
                    }
                    else if (hasLod)
                    {
                        lods[view] = dx12::select_scene_mesh_lod(asset->geometry->lods[a_index], bounds.center, bounds.radius,
                            matrices[view], a_context.width(), a_context.height(), views.lodBias, usesDistance,
                            views.useScreenEdgeLod);
                    }
                    // LOD0 の Bounds は簡略化後の Triangle を包含する保証がない
                    // 全 Meshlet が外の場合だけ View を除外し、残った区画は元の範囲で描く
                    if ((sectionViewMask & viewBit) != 0 && !lods[view] && !meshlets.empty() &&
                        std::ranges::all_of(meshlets,
                            [&](const MeshSphere &a_sphere) { return outside_frustum(a_sphere, matrices[view]); }))
                    {
                        sectionViewMask &= ~viewBit;
                    }
                }
                if (sectionViewMask == 0)
                {
                    return;
                }
                const auto material = resolve_material(object, a_section);
                // publish_frame で検証した Material 世代を frame が保持している
                const auto materialId = material ? frame.materials->ids.find(*material)->second : 0u;
                const auto addDrawRange = [&](const MeshLodRange *a_lod, std::uint32_t a_viewMask)
                {
                    const auto firstIndex = range.firstIndex +
                        (a_lod ? a_lod->indices.firstIndex : a_section ? a_section->firstIndex : 0u);
                    const auto indexCount = a_lod ? a_lod->indices.indexCount :
                        a_section ? a_section->indexCount : range.indexCount;
                    const auto &drawMeshlets = asset ? asset->geometry->meshlets : scene.cubeMeshlets;
                    // 簡略化 Index は元の区画に無い頂点を使えるため、LOD は Geometry 全体の球で検証する
                    const auto &hiZBounds = a_lod ? asset->geometry->bounds : bounds;
                    addDrawCandidate(meshIndex, {indexCount, firstIndex, range.baseVertex}, materialId, transformIndex,
                                     a_viewMask, object.baseColorOverride, drawMeshlets,
                                     a_lod ? a_lod->meshletSection : std::optional{a_index}, hiZBounds, keepsOutline);
                };
                if (sectionViewMask == 3u && lods[0] != lods[1])
                {
                    addDrawRange(lods[0], 1u);
                    addDrawRange(lods[1], 2u);
                }
                else
                {
                    addDrawRange(lods[(sectionViewMask & 1u) != 0 ? 0 : 1], sectionViewMask);
                }
                for (std::size_t view = 0; view < m_graph->view_count(); ++view)
                {
                    frame.candidateCounts[view] += (sectionViewMask >> view) & 1u;
                    if (isTracyConnected && (sectionViewMask & (1u << view)) != 0)
                    {
                        const auto indexCount = lods[view] ? lods[view]->indices.indexCount :
                            a_section ? a_section->indexCount : range.indexCount;
                        triangles[view] += indexCount / 3u;
                    }
                }
            };
            if (sections.empty())
            {
                addCandidate(nullptr, 0);
            }
            else
            {
                const auto firstSection = static_cast<std::size_t>(sections.data() - asset->sections.data());
                for (std::size_t index = 0; index < sections.size(); ++index)
                {
                    addCandidate(&sections[index], firstSection + index);
                }
            }
        }
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (cameras[view])
            {
                const char *viewName = view == 0 && m_graph->options.hasSecondaryView ? "Scene View" : "Game View";
                trace_tracy_draw_candidates(viewName, scene.active->frameNumber, cullingName,
                                            candidateCountBeforeCulling, frame.candidateCounts[view]);
                if (isTracyConnected && !usesGpuSelection)
                {
                    trace_tracy_scene_triangles(viewName, scene.active->frameNumber, triangles[view]);
                }
            }
        }
        if (candidates.empty())
        {
            return Result<void>::success();
        }
        if (groups.size() > k_maxDraws)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.group_capacity"});
        }
        std::vector<std::uint32_t> possibleCounts;
        if (usesGpuSelection)
        {
            possibleCounts.resize(groups.size());
            for (std::size_t index = 0; index < groups.size(); ++index)
            {
                possibleCounts[index] += groups[index].candidateCount;
                for (const auto lodGroup : gpuInputs[index].lodGroups)
                {
                    if (lodGroup != k_noGpuLodGroup)
                    {
                        possibleCounts[lodGroup] += groups[index].candidateCount;
                    }
                }
            }
        }
        std::vector<std::uint32_t> sortedGroups(groups.size());
        std::iota(sortedGroups.begin(), sortedGroups.end(), 0u);
        // CPU は VB/IB の Bind 単位を決める。Page 内の深度バッチは Compute で生成する
        const auto draw_key = [&](const DrawGroup &a_group)
        {
            const auto pageId = frame.meshes[a_group.meshLeaseIndex]->draw_range().pageId;
            return std::pair{pageId, a_group.meshlets ? a_group.meshLeaseIndex + 1u : 0u};
        };
        std::stable_sort(
            sortedGroups.begin(), sortedGroups.end(), [&](std::uint32_t a_left, std::uint32_t a_right)
            {
                return draw_key(groups[a_left]) < draw_key(groups[a_right]);
            });

        std::vector<std::uint32_t> remap(groups.size());
        auto &meshRanges = a_prepared.draws.meshRanges;
        auto &meshletRanges = a_prepared.draws.meshletRanges;
        auto &sortedGpuInputs = a_prepared.draws.selectionInputs;
        auto &pages = a_prepared.draws.pages;
        std::uint32_t commandOffset = 0;
        for (const auto index : sortedGroups)
        {
            const auto &group = groups[index];
            const auto &range = frame.meshes[group.meshLeaseIndex]->draw_range();
            if (frame.pages.empty() ||
                frame.meshes[frame.pages.back().meshLeaseIndex]->draw_range().pageId != range.pageId ||
                frame.pages.back().meshlets != group.meshlets)
                frame.pages.push_back(
                    {{static_cast<std::uint32_t>(meshRanges.size()), 0, commandOffset}, 0, group.meshLeaseIndex,
                     group.meshlets});
            auto &page = frame.pages.back();
            ++page.gpu.groupCount;
            page.maxCommands += group.candidateCount;
            const auto possibleCount = usesGpuSelection ? possibleCounts[index] : group.candidateCount;
            page.hasIndexedFallback |= possibleCount != 0 && (group.meshletRange.meshletCount == 0 ||
                possibleCount > k_maxMeshDispatchGroups / (std::max)(group.meshletRange.meshletCount, 1u));
            commandOffset += group.candidateCount;
            remap[index] = static_cast<std::uint32_t>(meshRanges.size());
            auto meshRange = group.range;
            meshRange.pageAndIndexFormat = (static_cast<std::uint32_t>(frame.pages.size() - 1) << 1u) |
                static_cast<std::uint32_t>(range.indexFormat == MeshIndexFormat::Uint32);
            meshRanges.push_back(meshRange);
            if (frame.usesMeshShader)
            {
                meshletRanges.push_back(group.meshletRange);
            }
        }
        pages.reserve(frame.pages.size());
        for (const auto &page : frame.pages)
            pages.push_back(page.gpu);
        for (auto &candidate : candidates)
            candidate.groupIndex = remap[candidate.groupIndex];
        if (usesGpuSelection)
        {
            sortedGpuInputs.reserve(sortedGroups.size());
            for (const auto index : sortedGroups)
            {
                auto input = gpuInputs[index];
                for (auto &lod : input.lodGroups)
                {
                    if (lod != k_noGpuLodGroup)
                    {
                        lod = remap[lod];
                    }
                }
                sortedGpuInputs.push_back(input);
            }
        }

        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
};

/// @brief ローカル Mesh の球をライト座標の各軸に投影し、Shear や非一様 Scale も含めて囲う
class DirectionalShadowBounds final
{
  public:
    /// @brief Snapshot で検証済みの光の進行方向から、ライト座標系の直交基底を作る
    explicit DirectionalShadowBounds(math::float3 a_direction)
    {
        const math::double3 direction{a_direction.x, a_direction.y, a_direction.z};
        auto normalizedDirection = math::normalize(direction);
        const auto forward = normalizedDirection.take_value();
        const auto reference = std::abs(forward.y) < 0.95 ? math::double3{0.0, 1.0, 0.0}
                                                          : math::double3{0.0, 0.0, 1.0};
        auto normalizedTangent = math::normalize(math::cross(forward, reference));
        const auto right = normalizedTangent.take_value();
        m_axes = {right, math::cross(right, forward), forward};
        m_lower.fill(std::numeric_limits<double>::infinity());
        m_upper.fill(-std::numeric_limits<double>::infinity());
    }

    /// @brief 局所球のアフィン変換を各ライト軸へ投影し、キャスターの範囲へ加える
    void include(const MeshSphere &a_bounds, const math::float4x4 &a_world) noexcept
    {
        const auto &rows = a_world.values;
        for (std::size_t axis = 0; axis < m_axes.size(); ++axis)
        {
            const auto &basis = m_axes[axis];
            const auto project = [&](std::size_t a_row)
            {
                return rows[a_row][0] * basis.x + rows[a_row][1] * basis.y + rows[a_row][2] * basis.z;
            };
            const math::double3 coefficients{project(0), project(1), project(2)};
            const auto center = math::dot(a_bounds.center, coefficients) + project(3);
            const auto radius = a_bounds.radius * math::length(coefficients);
            m_lower[axis] = (std::min)(m_lower[axis], center - radius);
            m_upper[axis] = (std::max)(m_upper[axis], center + radius);
        }
    }

    /// @brief XY は [-1, 1]、光の進行方向は [0, 1] に収める。退化した軸にも最小幅を確保する
    [[nodiscard]] math::float4x4 projection() const noexcept
    {
        constexpr double k_minExtent = 0.01;
        auto result = math::float4x4::zero();
        for (std::size_t axis = 0; axis < m_axes.size(); ++axis)
        {
            const auto center = std::midpoint(m_lower[axis], m_upper[axis]);
            const auto extent = (std::max)(m_upper[axis] - m_lower[axis], k_minExtent);
            // PCF の周辺サンプルが Map 内に収まり、深度端でも丸めによる欠けが出ない余白を取る
            const auto padded = extent * (1.0 + 4.0 / k_shadowTileSize);
            const auto scale = (axis == 2 ? 1.0 : 2.0) / padded;
            result.values[0][axis] = static_cast<float>(m_axes[axis].x * scale);
            result.values[1][axis] = static_cast<float>(m_axes[axis].y * scale);
            result.values[2][axis] = static_cast<float>(m_axes[axis].z * scale);
            result.values[3][axis] = static_cast<float>((axis == 2 ? 0.5 : 0.0) - center * scale);
        }
        result.values[3][3] = 1.0f;
        return result;
    }

  private:
    std::array<math::double3, 3> m_axes{};
    std::array<double, 3> m_lower{};
    std::array<double, 3> m_upper{};
};

/// @brief 小さい照射範囲でも投影を作れるよう、Near は範囲に比例させて最大 5 cm に抑える
[[nodiscard]] float shadow_near_clip(float a_range) noexcept
{
    constexpr float k_nearLimitMeters = 0.05f;
    constexpr float k_nearRangeRatio = 0.01f;
    return (std::min)(k_nearLimitMeters, a_range * k_nearRangeRatio);
}

/// @brief 光の進行方向を View の -Z に合わせ、垂直方向では Z 軸を上方向の基準にする
[[nodiscard]] std::optional<math::float4x4> shadow_view_projection(math::float3 a_position, math::float3 a_forward,
                                                                  const math::float4x4 &a_projection)
{
    const auto reference = std::abs(a_forward.y) < 0.95f ? math::float3{0.0f, 1.0f, 0.0f}
                                                         : math::float3{0.0f, 0.0f, 1.0f};
    auto tangent = math::normalize(math::cross(a_forward, reference));
    if (!tangent.has_value())
    {
        return std::nullopt;
    }
    const auto right = tangent.take_value();
    const std::array axes{right, math::cross(right, a_forward), -a_forward};
    auto view = math::float4x4::zero();
    for (std::size_t axis = 0; axis < axes.size(); ++axis)
    {
        view.values[0][axis] = axes[axis].x;
        view.values[1][axis] = axes[axis].y;
        view.values[2][axis] = axes[axis].z;
        view.values[3][axis] = -math::dot(a_position, axes[axis]);
    }
    view.values[3][3] = 1.0f;
    const auto result = view * a_projection;
    return math::is_finite(result) ? std::optional{result} : std::nullopt;
}

/// @brief 円錐を外接する透視 Frustum を作り、円形の外角判定は照明 Shader に残す
[[nodiscard]] std::optional<math::float4x4> spot_shadow_projection(const RenderSpotLight &a_light)
{
    const auto fov = 2.0f * std::acos(a_light.cosOuterAngle);
    const auto projection = math::perspective_rh_zo(fov, 1.0f, shadow_near_clip(a_light.range), a_light.range);
    return projection.has_value()
        ? shadow_view_projection(a_light.position, a_light.direction, *projection.try_value())
        : std::nullopt;
}

struct PointShadowProjection final
{
    std::array<math::float4x4, k_pointShadowFaceCount> faces;
    float depthScale;
    float depthOffset;
    float nearClip;
};

/// @brief 90° の透視投影を全方向で共有し、Shader が選ぶ面の順にライトの View を並べる
[[nodiscard]] std::optional<PointShadowProjection> point_shadow_projection(const RenderPointLight &a_light)
{
    constexpr std::array<math::float3, k_pointShadowFaceCount> k_faceDirections{{
        {1.0f, 0.0f, 0.0f}, {-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f},
        {0.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.0f}}};
    const auto nearClip = shadow_near_clip(a_light.range);
    auto created = math::perspective_rh_zo(math::k_pi<float> * 0.5f, 1.0f, nearClip, a_light.range);
    if (!created.has_value())
    {
        return std::nullopt;
    }
    auto projection = created.take_value();
    // Shader の面座標と境界を揃えるため、90° に相当する XY の係数を厳密に 1 とする
    projection.values[0][0] = 1.0f;
    projection.values[1][1] = 1.0f;
    PointShadowProjection result{{}, -projection.values[2][2], projection.values[3][2], nearClip};
    for (std::size_t face = 0; face < k_faceDirections.size(); ++face)
    {
        const auto viewProjection = shadow_view_projection(a_light.position, k_faceDirections[face], projection);
        if (!viewProjection)
        {
            return std::nullopt;
        }
        result.faces[face] = *viewProjection;
    }
    return result;
}

/// @brief アトラスの深度を光源ごとの Tile に描き、全 Forward View で共有する
class SceneShadowPass final : public FrameGraphPass
{
  public:
    /// @brief 同じ FrameGraph の Mesh とライト一覧を Forward Pass と共有する
    explicit SceneShadowPass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph))
    {
    }

    /// @brief 深度描画と行列転送の計測名を返す
    const char *name() const noexcept override
    {
        return "Scene.Shadows";
    }

    /// @brief Mesh の描画と同じ Graphics Queue 上で深度を生成する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 深度資源と位置 Stream 専用の深度 PSO を登録する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        // DSV と SRV の両方を張り、深度パスから Forward へ FrameGraph の Barrier で受け渡す
        GpuTexture2DDesc depth;
        depth.width = k_shadowAtlasWidth;
        depth.height = k_shadowTileSize + k_pointShadowTileSize;
        depth.format = GpuTextureFormat::D32Float;
        depth.isDepthStencil = true;
        depth.isShaderReadable = true;
        auto texture = a_builder.create_transient_texture2d("Scene.Shadows.Atlas", depth);
        if (!texture.has_value())
        {
            return Result<void>::failure(*texture.try_error());
        }
        m_graph->shadowAtlas = texture.take_value();

        RootSignatureDesc signature;
        signature.name = "Scene.Shadows.Root";
        const auto textureSlots = m_graph->scene->texturePool.slot_count();
        signature.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 16},
                                {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, 4},
                                {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots}};
        signature.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto root = a_builder.create_root_signature(std::move(signature));
        if (!root.has_value())
        {
            return Result<void>::failure(*root.try_error());
        }
        auto vertex = a_builder.create_shader_blob({"Scene.Shadows.Vertex", "Hlsl/DirectionalShadow.hlsl",
                                                    "vs_directional_shadow", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        ShaderCompileDesc pixelDesc{"Scene.Shadows.Pixel", "Hlsl/DirectionalShadow.hlsl",
                                    "ps_directional_shadow", ShaderStage::Pixel};
        if (textureSlots != dx12::k_sceneTextureCount)
        {
            pixelDesc.defines.push_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(textureSlots));
        }
        auto pixel = a_builder.create_shader_blob(std::move(pixelDesc));
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = "Scene.Shadows.Pipeline";
        pipeline.rootSignature = root.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3},
                                  {"TEXCOORD", 0, 2, 0, VertexElementFormat::Float2}};
        pipeline.cullMode = CullMode::None;
        pipeline.isDepthEnabled = true;
        pipeline.isDepthOnly = true;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Scene.Upload が書いたライトの直後に行列を追記し、同じ一覧を Forward へ渡す
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto depth = a_builder.use(m_graph->shadowAtlas, FrameGraphAccess::Write,
                                   FrameGraphResourceState::DepthWrite);
        if (!depth.has_value())
        {
            return depth;
        }
        return a_builder.use(m_graph->buffers[0][Lights], FrameGraphAccess::Write,
                             FrameGraphResourceState::CopyDestination);
    }

    /// @brief 選ばれたライトに記録対象の Mesh がある場合だけ、影の入力一式を更新する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto frameIndex = a_context.frame_index();
        auto &frame = m_graph->frames[frameIndex];
        auto &shadow = m_frames[frameIndex];
        // GPU 枠の Fence 完了後に、前回の深度 Draw が借りた Mesh を返す
        shadow.meshes.clear();
        const auto &scene = *m_graph->scene;
        if (!scene.active || !frame.materials || scene.active->views.lightingMode == SceneLightingMode::Deferred ||
            std::ranges::all_of(frame.candidateCounts, [](std::uint32_t a_count) { return a_count == 0; }))
        {
            return Result<void>::success();
        }
        const auto &snapshot = scene.active->snapshot;
        const auto &directional = snapshot.directionalLights;
        const auto &points = snapshot.pointLights;
        const auto sun = std::ranges::find_if(directional, casts_directional_shadow);
        const auto point = std::ranges::find_if(points, casts_point_shadow);
        const auto pointProjection = point == points.end() ? std::nullopt : point_shadow_projection(*point);
        std::optional<DirectionalShadowBounds> bounds;
        if (sun != directional.end())
        {
            bounds.emplace(sun->direction);
        }
        if (!bounds && frame.spotShadowCount == 0 && !pointProjection)
        {
            return Result<void>::success();
        }

        // カメラで絞り込む前の全 Object を調べる。画面外の Mesh も画面内に影を落とせる
        std::vector<Draw> draws;
        auto gathered = gather_draws(scene, *frame.materials, shadow, bounds ? &*bounds : nullptr, draws);
        if (!gathered.has_value() || draws.empty())
        {
            return gathered;
        }
        const auto directionalProjection = bounds ? std::optional{bounds->projection()} : std::nullopt;
        if (directionalProjection && !math::is_finite(*directionalProjection))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.DirectionalShadow.projection"});
        }

        // 各光源のレコード位置を固定し、光源構成の変化で別 Tile の深度を参照させない
        std::array<LightRecord, k_maxShadowRecords> shadowRecords{};
        const auto writeMatrix = [&](std::size_t a_index, const math::float4x4 &a_projection)
        {
            const auto records = std::bit_cast<std::array<LightRecord, k_shadowMatrixRecords>>(
                pack_scene_matrix(a_projection));
            std::ranges::copy(records, shadowRecords.begin() + a_index * k_shadowMatrixRecords);
        };
        if (directionalProjection)
        {
            writeMatrix(0, *directionalProjection);
        }
        for (std::uint32_t spot = 0; spot < frame.spotShadowCount; ++spot)
        {
            writeMatrix(spot + 1, frame.spotShadowProjections[spot]);
        }
        if (pointProjection)
        {
            shadowRecords.back() = {{pointProjection->depthScale, pointProjection->depthOffset,
                                       pointProjection->nearClip}, static_cast<float>(point - points.begin()), {}, 0.0f};
        }
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        const auto offset = light_record_count(snapshot) * sizeof(LightRecord);
        auto uploaded = upload_shadow_records(native, shadow, shadowRecords, offset);
        if (!uploaded.has_value())
        {
            return uploaded;
        }
        auto descriptors = update_descriptors(native, frame);
        if (!descriptors.has_value())
        {
            return descriptors;
        }
        auto initialized = begin_depth(native, frame);
        if (!initialized.has_value())
        {
            return initialized;
        }
        std::uint32_t shadowFlags = 0;
        if (directionalProjection)
        {
            auto recorded = record_depth(native, draws, shadow, *directionalProjection, {0, 0, k_shadowTileSize}, false);
            if (!recorded.has_value())
            {
                return recorded;
            }
            const auto sunIndex = static_cast<std::uint32_t>(sun - directional.begin());
            shadowFlags |= k_directionalShadowEnabled | (sunIndex << k_directionalShadowLightShift);
        }
        for (std::uint32_t spot = 0; spot < frame.spotShadowCount; ++spot)
        {
            const auto size = frame.spotShadowCount == 1 ? k_shadowTileSize : k_spotShadowTileSize;
            const ShadowTile tile{k_shadowTileSize + (spot % 2) * size, (spot / 2) * size, size};
            auto recorded = record_depth(native, draws, shadow, frame.spotShadowProjections[spot], tile, true);
            if (!recorded.has_value())
            {
                return recorded;
            }
            shadowFlags |= k_spotShadowEnabled;
        }
        if (pointProjection)
        {
            // 下段に 512 × 512 の面を並べ、上段の平行光とスポットの画素を維持する
            for (std::uint32_t face = 0; face < k_pointShadowFaceCount; ++face)
            {
                const ShadowTile tile{face * k_pointShadowTileSize, k_shadowTileSize, k_pointShadowTileSize};
                auto recorded = record_depth(native, draws, shadow, pointProjection->faces[face], tile, true);
                if (!recorded.has_value())
                {
                    return recorded;
                }
            }
            shadowFlags |= k_pointShadowEnabled;
        }
        // 行列、SRV、各 Tile を揃えた Frame だけ、照明 Shader に影の使用を通知する
        frame.lighting.flags |= shadowFlags;
        return Result<void>::success();
    }

  private:
    struct ShadowTile final
    {
        std::uint32_t x;
        std::uint32_t y;
        std::uint32_t size;
    };

    struct Draw final
    {
        std::size_t leaseIndex;
        MeshIndexRange indices;
        std::uint32_t materialId;
        float alphaFactor;
        // 当該 Pass の記録中だけ公開 Snapshot から借用する
        const math::float4x4 *world;
        const MeshSphere *bounds;
    };

    struct ShadowFrame final
    {
        std::unique_ptr<dx12::DX12GpuResource> upload;
        std::vector<meshLease> meshes;
    };

    /// @brief 元のモデル形状を借用し、個別インポートでは選択した Model Mesh の区画だけを使う
    static Result<void> gather_draws(const SceneRendererState &a_scene, const dx12::SceneMaterialSet &a_materials,
                                      ShadowFrame &a_shadow,
                                     DirectionalShadowBounds *a_directionalBounds, std::vector<Draw> &a_draws)
    {
        struct Geometry final
        {
            const SceneMeshEntry *asset = nullptr;
            std::optional<std::size_t> leaseIndex;
        };
        std::map<std::string_view, Geometry, std::less<>> geometry;
        const auto &active = *a_scene.active;
        a_draws.reserve(active.snapshot.objects.size());
        for (const auto &object : active.snapshot.objects)
        {
            if (active.hasSkinnedMeshes && draws_skinned_meshes(active.views))
            {
                const auto asset = active.meshAssets->find(object.meshId);
                if (asset != active.meshAssets->end() && asset->second.geometry->skin.animation)
                {
                    // Shadow Pass は基準姿勢の VB だけを読むため、変形前の形状を投影しない
                    continue;
                }
            }
            auto [entry, inserted] = geometry.try_emplace(object.meshId);
            auto &source = entry->second;
            if (inserted)
            {
                auto handle = a_scene.cube;
                if (object.meshId != k_cubeMeshId)
                {
                    source.asset = &active.meshAssets->at(object.meshId);
                    handle = source.asset->geometry->handle;
                }
                auto acquired = acquire_ready(*a_scene.meshes, handle);
                if (!acquired.has_value())
                {
                    return Result<void>::failure(*acquired.try_error());
                }
                if (*acquired.try_value())
                {
                    source.leaseIndex = a_shadow.meshes.size();
                    a_shadow.meshes.push_back(acquired.take_value());
                }
            }
            if (!source.leaseIndex)
            {
                continue;
            }
            const auto *bounds = &a_scene.cubeBounds;
            const auto &range = a_shadow.meshes[*source.leaseIndex]->draw_range();
            MeshIndexRange indices{0, range.indexCount};
            std::span<const SceneMeshSection> sections;
            if (source.asset)
            {
                bounds = &source.asset->geometry->bounds;
                sections = object_sections(*source.asset, object.modelMeshIndex);
                if (!sections.empty())
                {
                    indices = section_index_range(sections);
                }
                if (object.modelMeshIndex)
                {
                    bounds = &source.asset->modelMeshBounds[*object.modelMeshIndex];
                }
            }
            if (a_directionalBounds)
            {
                a_directionalBounds->include(*bounds, object.world);
            }
            const auto appendDraw = [&](MeshIndexRange a_indices, const SceneMeshSection *a_section)
            {
                const auto material = resolve_material(object, a_section);
                const auto materialId = material ? a_materials.ids.find(*material)->second : 0u;
                if (a_materials.values[materialId].alphaMode == static_cast<std::uint32_t>(MaterialAlphaMode::Translucent))
                {
                    return;
                }
                const float alphaFactor = object.baseColorOverride
                    ? (*object.baseColorOverride)[3] : a_materials.values[materialId].baseColor[3];
                a_draws.push_back({*source.leaseIndex, a_indices, materialId, alphaFactor, &object.world, bounds});
            };
            if (sections.empty())
            {
                appendDraw(indices, nullptr);
            }
            else
            {
                for (const auto &section : sections)
                {
                    appendDraw({section.firstIndex, section.indexCount}, &section);
                }
            }
        }
        return Result<void>::success();
    }

    /// @brief 光源一覧の後ろに、照明 Shader が読む投影行列と深度係数を追記する
    Result<void> upload_shadow_records(dx12::DX12FrameGraphContext &a_context, ShadowFrame &a_shadow,
                                       std::span<const LightRecord> a_records, std::uint64_t a_offset)
    {
        if (!a_shadow.upload)
        {
            auto upload = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {sizeof(LightRecord) * k_maxShadowRecords, GpuMemoryUsage::Upload}, L"CueEngine Shadow Records Upload");
            if (!upload.has_value())
            {
                return Result<void>::failure(*upload.try_error());
            }
            a_shadow.upload = upload.take_value();
        }
        auto written = a_shadow.upload->write(0, std::as_bytes(a_records));
        if (!written.has_value())
        {
            return written;
        }
        return a_context.copy_upload_buffer(*a_shadow.upload, m_graph->buffers[0][Lights], a_records.size_bytes(),
                                             0, a_offset);
    }

    /// @brief Fence を回収した枠の Table に、現世代の Material Texture と深度 SRV を並べる
    Result<void> update_descriptors(dx12::DX12FrameGraphContext &a_context, MeshFrame &a_frame)
    {
        auto &device = *m_graph->scene->resources->device.device();
        auto prepared = prepare_scene_texture_heap(device, a_frame);
        if (!prepared.has_value())
        {
            return prepared;
        }
        const auto start = a_frame.shadowTextureHeap->GetCPUDescriptorHandleForHeapStart();
        auto *depth = a_context.resource(m_graph->shadowAtlas);
        if (!depth)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Shadows.atlas"});
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_FLOAT;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        // Material が未指定に使う 0 を予約済み SRV として再利用する。公開中の元 Heap は書き換えない
        device.CreateShaderResourceView(depth, &view, start);
        return Result<void>::success();
    }

    /// @brief Atlas を一度だけ初期化し、後続の Tile 描画で別の光源の深度を消さない
    Result<void> begin_depth(dx12::DX12FrameGraphContext &a_context, const MeshFrame &a_frame)
    {
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const auto depth = m_graph->shadowAtlas;
        auto target = a_context.set_render_targets(std::span<const FrameGraphResourceHandle>{}, depth);
        if (!target.has_value())
        {
            return target;
        }
        auto cleared = a_context.clear_depth(depth, 1.0f);
        if (!cleared.has_value())
        {
            return cleared;
        }
        auto &list = a_context.command_list();
        auto *heap = a_frame.materials->textures->heap.Get();
        ID3D12DescriptorHeap *heaps[] = {heap};
        list.SetDescriptorHeaps(1, heaps);
        list.SetGraphicsRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
        return Result<void>::success();
    }

    /// @brief 位置だけを用い、指定 Tile 内にライトから最初に見える不透明な面の深度を記録する
    Result<void> record_depth(dx12::DX12FrameGraphContext &a_context, std::span<const Draw> a_draws,
                              const ShadowFrame &a_shadow, const math::float4x4 &a_projection, ShadowTile a_tile,
                              bool a_usesFrustumCulling)
    {
        auto &list = a_context.command_list();
        // Tile の Viewport と Scissor で、別の投影先へ深度が書き込まれないようにする
        const D3D12_VIEWPORT viewport{float(a_tile.x), float(a_tile.y), float(a_tile.size), float(a_tile.size), 0.0f,
                                     1.0f};
        const D3D12_RECT scissor{static_cast<LONG>(a_tile.x), static_cast<LONG>(a_tile.y),
                                 static_cast<LONG>(a_tile.x + a_tile.size), static_cast<LONG>(a_tile.y + a_tile.size)};
        list.RSSetViewports(1, &viewport);
        list.RSSetScissorRects(1, &scissor);
        list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (const auto &draw : a_draws)
        {
            const auto worldProjection = *draw.world * a_projection;
            // Camera の可視性は使わず、ライトの投影範囲と合成行列を検証する
            if (a_usesFrustumCulling &&
                (!math::is_finite(worldProjection) || outside_frustum(*draw.bounds, worldProjection)))
            {
                continue;
            }
            const auto &range = a_shadow.meshes[draw.leaseIndex]->draw_range();
            const auto *position = dynamic_cast<const dx12::DX12GpuResource *>(range.vertices[0].resource);
            const auto *uv = dynamic_cast<const dx12::DX12GpuResource *>(range.vertices[2].resource);
            const auto *indices = dynamic_cast<const dx12::DX12GpuResource *>(range.indices.resource);
            if (!position || !uv || !indices)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Shadows.geometry"});
            }
            const D3D12_VERTEX_BUFFER_VIEW vb{position->resource()->GetGPUVirtualAddress(), range.vertices[0].byteSize,
                                             range.vertices[0].stride};
            const D3D12_VERTEX_BUFFER_VIEW uvView{uv->resource()->GetGPUVirtualAddress(), range.vertices[2].byteSize,
                                                  range.vertices[2].stride};
            const D3D12_INDEX_BUFFER_VIEW ib{indices->resource()->GetGPUVirtualAddress(), range.indices.byteSize,
                range.indexFormat == MeshIndexFormat::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
            const auto projected = pack_scene_matrix(worldProjection);
            auto constants = a_context.set_root_constants(0, std::bit_cast<std::array<std::uint32_t, 16>>(projected));
            if (!constants.has_value())
            {
                return constants;
            }
            const auto &material = m_graph->frames[a_context.frame_index()].materials->values[draw.materialId];
            const std::array alpha = {std::bit_cast<std::uint32_t>(draw.alphaFactor),
                                      std::bit_cast<std::uint32_t>(material.alphaCutoff), material.alphaMode,
                                      material.textureIndex};
            constants = a_context.set_root_constants(1, alpha);
            if (!constants.has_value())
            {
                return constants;
            }
            list.IASetVertexBuffers(0, 1, &vb);
            list.IASetVertexBuffers(2, 1, &uvView);
            list.IASetIndexBuffer(&ib);
            list.DrawIndexedInstanced(draw.indices.indexCount, 1, range.firstIndex + draw.indices.firstIndex,
                                      range.baseVertex, 0);
        }
        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::array<ShadowFrame, k_maxFrames> m_frames{};
    PipelineStateHandle m_pipeline;
};

/// @brief 同じ Frame Slot と View の資源を GPU 上で受け渡す Pass 群の共通部分
class GpuHiZPass : public FrameGraphPass
{
  public:
    /// @brief Main と Secondary の計測名を分ける
    GpuHiZPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view, std::string_view a_name)
        : m_graph(std::move(a_graph)), m_view(a_view),
          m_name(a_view == 0 ? std::string(a_name) : "Secondary." + std::string(a_name))
    {
    }

    /// @brief PIX と GPU 計測に使う名前を返す
    const char *name() const noexcept override
    {
        return m_name.c_str();
    }
    /// @brief Depth と Compute の遷移をメイン描画と同じ Graphics Queue で順序付ける
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

  protected:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    std::string m_name;
};

/// @brief 実際に描画する不透明な区画だけを、同じ View の深度へ書く
class GpuHiZOccluderPass final : public GpuHiZPass
{
  public:
    /// @brief FrameGraph の Depth 生成と Occluder Draw を View ごとに管理する
    GpuHiZOccluderPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : GpuHiZPass(std::move(a_graph), a_view, "Scene.GpuHiZ.Occluders")
    {
    }

    /// @brief 後で MeshPass が Clear して使う深度を、Compute から読む設定で作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        const auto color = a_builder.texture_desc(a_builder.final_color());
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        GpuTexture2DDesc depth;
        depth.width = color.try_value()->width;
        depth.height = color.try_value()->height;
        depth.format = GpuTextureFormat::D32Float;
        depth.isDepthStencil = true;
        depth.isShaderReadable = true;
        auto target = a_builder.create_transient_texture2d(m_view == 0 ? "SceneDepth" : "SecondaryViewDepth", depth);
        if (!target.has_value())
        {
            return Result<void>::failure(*target.try_error());
        }
        m_graph->targets[m_view].depth = target.take_value();
        RootSignatureDesc signature;
        signature.name = m_name + ".Root";
        signature.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 4},
                                {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0},
                                {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 1}};
        auto root = a_builder.create_root_signature(std::move(signature));
        if (!root.has_value())
        {
            return Result<void>::failure(*root.try_error());
        }
        auto vertex = a_builder.create_shader_blob({m_name, "Hlsl/SceneHiZ.hlsl", "vs_occluder", ShaderStage::Vertex,
                                                     {}, {"CUE_HIZ_OCCLUDER=1"}});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = m_name + ".Pipeline";
        pipeline.rootSignature = root.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3}};
        pipeline.cullMode = CullMode::Back;
        pipeline.isFrontCounterClockwise = true;
        pipeline.isDepthEnabled = true;
        pipeline.isDepthOnly = true;
        auto made = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!made.has_value())
        {
            return Result<void>::failure(*made.try_error());
        }
        m_pipeline = made.take_value();
        return Result<void>::success();
    }

    /// @brief Upload の後に描画し、後続の Compute に渡す Depth を初期化する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        // Occluder の頂点は MeshLease が保持する。候補の Upload と同じ記録区間に並べる
        auto afterUpload = a_builder.use(m_graph->buffers[m_view][HiZBounds], FrameGraphAccess::Read,
                                          FrameGraphResourceState::NonPixelShaderRead);
        if (!afterUpload.has_value())
        {
            return afterUpload;
        }
        auto afterSelection = a_builder.use(m_graph->buffers[m_view][GpuSelectedGroups], FrameGraphAccess::Read,
                                            FrameGraphResourceState::NonPixelShaderRead);
        if (!afterSelection.has_value())
        {
            return afterSelection;
        }
        auto transforms = a_builder.use(m_graph->buffers[m_view][Transforms], FrameGraphAccess::Read,
                                        FrameGraphResourceState::NonPixelShaderRead);
        if (!transforms.has_value())
        {
            return transforms;
        }
        return a_builder.use(m_graph->targets[m_view].depth, FrameGraphAccess::Write,
                             FrameGraphResourceState::DepthWrite);
    }

    /// @brief View の全サンプルを使い、未被覆部分には Clear Depth を保持する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        auto &frame = m_graph->frames[a_context.frame_index()];
        if (frame.occluders[m_view].empty())
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto selected = a_context.bind_buffer_srv(m_graph->buffers[m_view][GpuSelectedGroups], 1);
        if (!selected.has_value())
        {
            return selected;
        }
        auto transforms = a_context.bind_buffer_srv(m_graph->buffers[m_view][Transforms], 2);
        if (!transforms.has_value())
        {
            return transforms;
        }
        const auto &active = m_graph->scene->active;
        const bool usesGpuSelection = active && uses_gpu_selection(active->views);
        const auto depth = m_graph->targets[m_view].depth;
        auto target = a_context.set_render_targets(std::span<const FrameGraphResourceHandle>{}, depth);
        if (!target.has_value())
        {
            return target;
        }
        auto initialized = a_context.clear_depth(depth, 1.0f);
        if (!initialized.has_value())
        {
            return initialized;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        auto &list = static_cast<dx12::DX12FrameGraphContext &>(a_context).command_list();
        list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (const auto &occluder : frame.occluders[m_view])
        {
            const auto &draw = frame.meshes[occluder.meshLeaseIndex]->draw_range();
            const auto *position = dynamic_cast<const dx12::DX12GpuResource *>(draw.vertices[0].resource);
            const auto *indices = dynamic_cast<const dx12::DX12GpuResource *>(draw.indices.resource);
            if (!position || !indices)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Scene.GpuHiZ.geometry"});
            }
            const D3D12_VERTEX_BUFFER_VIEW vb{position->resource()->GetGPUVirtualAddress(), draw.vertices[0].byteSize,
                                             draw.vertices[0].stride};
            const D3D12_INDEX_BUFFER_VIEW ib{indices->resource()->GetGPUVirtualAddress(), draw.indices.byteSize,
                draw.indexFormat == MeshIndexFormat::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
            const std::array input = {usesGpuSelection ? 1u : 0u, static_cast<std::uint32_t>(occluder.candidate),
                                      occluder.groupIndex, occluder.transformIndex};
            auto constants = a_context.set_root_constants(0, input);
            if (!constants.has_value())
            {
                return constants;
            }
            list.IASetVertexBuffers(0, 1, &vb);
            list.IASetIndexBuffer(&ib);
            list.DrawIndexedInstanced(occluder.range.indexCount, 1, occluder.range.firstIndex,
                                      occluder.range.baseVertex, 0);
        }
        return Result<void>::success();
    }

  private:
    PipelineStateHandle m_pipeline;
};

/// @brief Compute Entry に必要な Root と PSO を FrameGraph に所有させる
[[nodiscard]] Result<PipelineStateHandle> create_hiz_compute(FrameGraphBuilder &a_builder, const std::string &a_name,
    std::string_view a_entry, std::initializer_list<RootParameterDesc> a_bindings, bool a_isCulling = false)
{
    RootSignatureDesc signature;
    signature.name = a_name + ".Root";
    signature.parameters = a_bindings;
    auto root = a_builder.create_root_signature(std::move(signature));
    if (!root.has_value())
    {
        return Result<PipelineStateHandle>::failure(*root.try_error());
    }
    ShaderCompileDesc desc{a_name, "Hlsl/SceneHiZ.hlsl", std::string(a_entry), ShaderStage::Compute};
    if (a_isCulling)
    {
        desc.defines.emplace_back("CUE_HIZ_CULL=1");
    }
    auto shader = a_builder.create_shader_blob(std::move(desc));
    if (!shader.has_value())
    {
        return Result<PipelineStateHandle>::failure(*shader.try_error());
    }
    return a_builder.create_compute_pipeline({a_name, root.take_value(), shader.take_value()});
}

/// @brief Depth の最大値を階層化し、未描画の穴から奥の候補が見える場合を残す
class GpuHiZBuildPass final : public GpuHiZPass
{
  public:
    /// @brief View 固有の Depth と階層 Buffer の生成を担当する
    GpuHiZBuildPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : GpuHiZPass(std::move(a_graph), a_view, "Scene.GpuHiZ.Build")
    {
    }

    /// @brief 4x4 のタイルを起点に、奇数寸法を切り上げて 1x1 まで同じ Buffer に配置する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto &targets = m_graph->targets[m_view];
        const auto depth = a_builder.texture_desc(targets.depth);
        if (!depth.has_value())
        {
            return Result<void>::failure(*depth.try_error());
        }
        auto width = (depth.try_value()->width + k_gpuHiZTileSize - 1) / k_gpuHiZTileSize;
        auto height = (depth.try_value()->height + k_gpuHiZTileSize - 1) / k_gpuHiZTileSize;
        std::uint32_t elements = 0;
        targets.hiZLevels.clear();
        for (;;)
        {
            targets.hiZLevels.push_back({width, height, elements});
            elements += width * height;
            if (width == 1 && height == 1)
            {
                break;
            }
            width = (width + 1) / 2;
            height = (height + 1) / 2;
        }
        // Root UAV／SRV は GPU アドレスで参照するため、階層には固有のアドレスを割り当てる
        auto buffer = a_builder.create_transient_buffer(m_name + ".Levels",
            {std::uint64_t{elements} * sizeof(float), GpuMemoryUsage::Default, true}, false);
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        targets.hiZ = buffer.take_value();
        const RootParameterDesc constants{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 4};
        const RootParameterDesc levels{RootParameterType::UnorderedAccess, ShaderVisibility::All, 0};
        auto build = create_hiz_compute(a_builder, m_name + ".Tiles", "build_tiles",
            {constants, {RootParameterType::SrvTable, ShaderVisibility::All, 0}, levels});
        if (!build.has_value())
        {
            return Result<void>::failure(*build.try_error());
        }
        m_build = build.take_value();
        auto reduce = create_hiz_compute(a_builder, m_name + ".Reduce", "reduce_depth", {constants, levels});
        if (!reduce.has_value())
        {
            return Result<void>::failure(*reduce.try_error());
        }
        m_reduce = reduce.take_value();
        return Result<void>::success();
    }

    /// @brief 深度専用の書き込みから Shader Read へ移行し、階層を UAV で生成する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &targets = m_graph->targets[m_view];
        auto depth = a_builder.use(targets.depth, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
        if (!depth.has_value())
        {
            return depth;
        }
        return a_builder.use(targets.hiZ, FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief 各段の書き込みを UAV Barrier で後続段の読み取りへ公開する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (m_graph->frames[a_context.frame_index()].occluders[m_view].empty())
        {
            return Result<void>::success();
        }
        const auto &targets = m_graph->targets[m_view];
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        auto built = a_context.set_compute_pipeline(m_build);
        if (!built.has_value())
        {
            return built;
        }
        auto depth = a_context.bind_texture2d(targets.depth, 1);
        if (!depth.has_value())
        {
            return depth;
        }
        auto levels = a_context.bind_buffer_uav(targets.hiZ, 2);
        if (!levels.has_value())
        {
            return levels;
        }
        auto constants = a_context.set_root_constants(0, std::array{a_context.width(), a_context.height(), 0u, 0u});
        if (!constants.has_value())
        {
            return constants;
        }
        const auto &first = targets.hiZLevels.front();
        auto dispatched = a_context.dispatch((first.width + 7) / 8, (first.height + 7) / 8, 1);
        if (!dispatched.has_value() || targets.hiZLevels.size() == 1)
        {
            return dispatched;
        }
        auto reduced = a_context.set_compute_pipeline(m_reduce);
        if (!reduced.has_value())
        {
            return reduced;
        }
        levels = a_context.bind_buffer_uav(targets.hiZ, 1);
        if (!levels.has_value())
        {
            return levels;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = native.resource(targets.hiZ);
        for (std::size_t index = 1; index < targets.hiZLevels.size(); ++index)
        {
            const auto &previous = targets.hiZLevels[index - 1];
            const auto &output = targets.hiZLevels[index];
            native.command_list().ResourceBarrier(1, &barrier);
            constants = a_context.set_root_constants(0,
                std::array{previous.width, previous.height, previous.offset, output.offset});
            if (!constants.has_value())
            {
                return constants;
            }
            dispatched = a_context.dispatch((output.width + 7) / 8, (output.height + 7) / 8, 1);
            if (!dispatched.has_value())
            {
                return dispatched;
            }
        }
        return Result<void>::success();
    }

  private:
    PipelineStateHandle m_build;
    PipelineStateHandle m_reduce;
};

/// @brief 不透明な Hi-Z を使い、複数候補を含む World 区画の可視性を先に調べる
class GpuHiZCellPass final : public GpuHiZPass
{
  public:
    /// @brief View ごとの深度階層と Projection を共有する
    GpuHiZCellPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : GpuHiZPass(std::move(a_graph), a_view, "Scene.GpuHiZ.Cells")
    {
    }

    /// @brief 個別候補判定と同じ遮蔽 Shader の入口を区画用に作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto made = create_hiz_compute(a_builder, m_name, "test_cells",
            {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 5},
             {RootParameterType::Constants, ShaderVisibility::All, 1, 0, 16},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 4},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 5},
             {RootParameterType::UnorderedAccess, ShaderVisibility::All, 2}}, true);
        if (!made.has_value())
        {
            return Result<void>::failure(*made.try_error());
        }
        m_pipeline = made.take_value();
        return Result<void>::success();
    }

    /// @brief 区画結果の UAV から細粒度判定の SRV への遷移を Graph に任せる
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &buffers = m_graph->buffers[m_view];
        const std::array inputs{buffers[HiZCellBounds], m_graph->targets[m_view].hiZ};
        for (const auto input : inputs)
        {
            auto read = a_builder.use(input, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
            if (!read.has_value())
            {
                return read;
            }
        }
        return a_builder.use(buffers[HiZCellVisibility], FrameGraphAccess::Write,
                             FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief 複数候補をまとめられた Frame だけ区画単位の GPU Work を発行する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto count = frame.occlusionCellCounts[m_view];
        const auto *camera = m_graph->camera(m_view);
        if (count == 0 || !camera)
        {
            return Result<void>::success();
        }
        const auto &buffers = m_graph->buffers[m_view];
        const auto &targets = m_graph->targets[m_view];
        auto result = a_context.set_compute_pipeline(m_pipeline);
        if (!result.has_value())
        {
            return result;
        }
        result = a_context.set_root_constants(0, std::array{a_context.width(), a_context.height(), count,
            static_cast<std::uint32_t>(targets.hiZLevels.size()), 0u});
        if (!result.has_value())
        {
            return result;
        }
        const auto viewProjection = pack_scene_matrix(camera->view * frame.projections[m_view]);
        result = a_context.set_root_constants(1, std::bit_cast<std::array<std::uint32_t, 16>>(viewProjection));
        if (!result.has_value())
        {
            return result;
        }
        result = a_context.bind_buffer_srv(targets.hiZ, 2);
        if (!result.has_value())
        {
            return result;
        }
        result = a_context.bind_buffer_srv(buffers[HiZCellBounds], 3);
        if (!result.has_value())
        {
            return result;
        }
        result = a_context.bind_buffer_uav(buffers[HiZCellVisibility], 4);
        if (!result.has_value())
        {
            return result;
        }
        return a_context.dispatch((count + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
    }

  private:
    PipelineStateHandle m_pipeline;
};

/// @brief バッチ集計と散布の両方が同じ可視性を参照できるよう、候補順のマスクを作る
class GpuHiZCullPass final : public GpuHiZPass
{
  public:
    /// @brief View 固有の候補に対し CPU への Readback なしで遮蔽を判定する
    GpuHiZCullPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : GpuHiZPass(std::move(a_graph), a_view, "Scene.GpuHiZ.Cull")
    {
    }

    /// @brief 共通候補と View 固有の WVP、Bounds、階層を結び付ける
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto made = create_hiz_compute(a_builder, m_name, "test_visibility",
            {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 5},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 1},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 2},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 3},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 4},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 6},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 7},
             {RootParameterType::UnorderedAccess, ShaderVisibility::All, 1}}, true);
        if (!made.has_value())
        {
            return Result<void>::failure(*made.try_error());
        }
        m_pipeline = made.take_value();
        return Result<void>::success();
    }

    /// @brief MeshCompute に渡す可視性だけを UAV で書き、候補を保持する Buffer は変更しない
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &view = m_graph->buffers[m_view];
        const std::array inputs = {view[HiZBounds], view[Candidates], view[Transforms], m_graph->targets[m_view].hiZ,
                                  view[HiZCellIndices], view[HiZCellVisibility]};
        for (const auto input : inputs)
        {
            auto used = a_builder.use(input, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        if (m_view != 0)
        {
            auto used = a_builder.use(m_graph->buffers[0][Candidates], FrameGraphAccess::Read,
                                      FrameGraphResourceState::NonPixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        return a_builder.use(view[HiZVisibility], FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief 候補全体の GPU 遮蔽を有効にした View だけマスクを生成する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        if (frame.occluders[m_view].empty() || !uses_gpu_hiz(m_graph->scene->active->views))
        {
            return Result<void>::success();
        }
        const auto &view = m_graph->buffers[m_view];
        const auto &targets = m_graph->targets[m_view];
        const auto count = frame.candidateCounts[m_view];
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto constants = a_context.set_root_constants(0, std::array{a_context.width(), a_context.height(), count,
            static_cast<std::uint32_t>(targets.hiZLevels.size()), frame.occlusionCellCounts[m_view]});
        if (!constants.has_value())
        {
            return constants;
        }
        const std::array inputs = {view[HiZBounds], m_graph->candidate_buffer(frame, m_view), view[Transforms],
                                   targets.hiZ, view[HiZCellIndices], view[HiZCellVisibility]};
        for (std::uint32_t index = 0; index < inputs.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(inputs[index], index + 1);
            if (!bound.has_value())
            {
                return bound;
            }
        }
        auto output = a_context.bind_buffer_uav(view[HiZVisibility], 7);
        if (!output.has_value())
        {
            return output;
        }
        return a_context.dispatch((count + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
    }

  private:
    PipelineStateHandle m_pipeline;
};

/// @brief World を再転送せず、同じ WVP を可視判定と描画で使う
class GpuTransformsPass final : public FrameGraphPass
{
  public:
    /// @brief 共通の World Table から View 専用の WVP を生成する
    GpuTransformsPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief Scene View と Game View の行列生成を区別する
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.GpuTransforms" : "Secondary.Scene.GpuTransforms";
    }

    /// @brief Copy・可視判定と同じ Queue で WVP を公開する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief HLSL 側の World、Camera と WVP の配置を結び付ける
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 1, 0, 33},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 3},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 1}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob(
            {name(), "Hlsl/SceneVisibility.hlsl", "build_scene_transforms", ShaderStage::Compute});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief WVP は後続 Pass が Shader Resource として読む
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &buffers = m_graph->buffers[m_view];
        auto used = a_builder.use(buffers[LightingTransforms], FrameGraphAccess::Read,
                                  FrameGraphResourceState::NonPixelShaderRead);
        if (!used.has_value())
        {
            return used;
        }
        return a_builder.use(buffers[Transforms], FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief 常駐経路で使用する枠だけを書き込み、CPU 経路の WVP は維持する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto *camera = m_graph->camera(m_view);
        if (frame.gpuTransformCount == 0 || frame.candidateCounts[m_view] == 0 || !camera)
        {
            return Result<void>::success();
        }
        auto result = a_context.set_compute_pipeline(m_pipeline);
        if (!result.has_value())
        {
            return result;
        }
        const auto view = std::bit_cast<std::array<std::uint32_t, 16>>(camera->view);
        const auto projection = std::bit_cast<std::array<std::uint32_t, 16>>(frame.projections[m_view]);
        std::array<std::uint32_t, 33> constants{};
        std::ranges::copy(view, constants.begin());
        std::ranges::copy(projection, constants.begin() + view.size());
        constants.back() = frame.gpuTransformCount;
        result = a_context.set_root_constants(0, constants);
        if (!result.has_value())
        {
            return result;
        }
        const auto &buffers = m_graph->buffers[m_view];
        result = a_context.bind_buffer_srv(buffers[LightingTransforms], 1);
        if (!result.has_value())
        {
            return result;
        }
        result = a_context.bind_buffer_uav(buffers[Transforms], 2);
        if (!result.has_value())
        {
            return result;
        }
        return a_context.dispatch((frame.gpuTransformCount + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
};

/// @brief View ごとの視錐台と LOD を評価し、間接描画が参照する Group を一度だけ選ぶ
class GpuVisibilityPass final : public FrameGraphPass
{
  public:
    /// @brief 同じ候補列から View ごとに別の Group を選ぶため、出力先を分離する
    GpuVisibilityPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief Scene View と Game View の計測を区別する
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.GpuVisibility" : "Secondary.Scene.GpuVisibility";
    }

    /// @brief Upload と間接描画の間を同じ Graphics Queue 上の Compute で結ぶ
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 候補・WVP・LOD の読み取りと Group 出力に対応する Compute PSO を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 5},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 0},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 2},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 0}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob(
            {name(), "Hlsl/SceneVisibility.hlsl", "select_scene_visibility", ShaderStage::Compute});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief 共通候補へ切り替える View でも Copy 後の読み取りを保証する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &view = m_graph->buffers[m_view];
        for (const auto input : {view[Transforms], view[Candidates], view[GpuSelectionInputs]})
        {
            auto used = a_builder.use(input, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        if (m_view != 0)
        {
            auto used = a_builder.use(m_graph->buffers[0][Candidates], FrameGraphAccess::Read,
                                      FrameGraphResourceState::NonPixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        return a_builder.use(view[GpuSelectedGroups], FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief GPU 選択が要求された View の実データ範囲だけを書き込む
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto count = frame.candidateCounts[m_view];
        if (count == 0 || !m_graph->camera(m_view) || !uses_gpu_selection(m_graph->scene->active->views))
        {
            return Result<void>::success();
        }
        const auto &view = m_graph->buffers[m_view];
        const auto &views = m_graph->scene->active->views;
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const std::array constants = {count, a_context.width(), a_context.height(),
            views.useScreenEdgeLod ? 1u : 0u, std::bit_cast<std::uint32_t>(views.lodBias)};
        auto set = a_context.set_root_constants(0, constants);
        if (!set.has_value())
        {
            return set;
        }
        const std::array inputs = {view[Transforms], m_graph->candidate_buffer(frame, m_view), view[GpuSelectionInputs]};
        for (std::uint32_t index = 0; index < inputs.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(inputs[index], index + 1);
            if (!bound.has_value())
            {
                return bound;
            }
        }
        auto output = a_context.bind_buffer_uav(view[GpuSelectedGroups], 4);
        if (!output.has_value())
        {
            return output;
        }
        return a_context.dispatch((count + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
};

struct ComputeBinding final
{
    Buffer buffer;
    RootParameterType type;
    std::uint32_t shaderRegister;
};
constexpr std::array k_resetBindings = {ComputeBinding{Batches, RootParameterType::UnorderedAccess, 0}};
constexpr std::array k_countBindings = {
    ComputeBinding{Transforms, RootParameterType::ShaderResource, 0},
    ComputeBinding{Candidates, RootParameterType::ShaderResource, 1},
    ComputeBinding{HiZVisibility, RootParameterType::ShaderResource, 6},
    ComputeBinding{GpuSelectedGroups, RootParameterType::ShaderResource, 7},
    ComputeBinding{Batches, RootParameterType::UnorderedAccess, 0},
};
constexpr std::array k_prefixBindings = {
    ComputeBinding{Pages, RootParameterType::ShaderResource, 3},
    ComputeBinding{Batches, RootParameterType::UnorderedAccess, 0},
};
constexpr std::array k_fillBindings = {
    ComputeBinding{Transforms, RootParameterType::ShaderResource, 0},
    ComputeBinding{Candidates, RootParameterType::ShaderResource, 1},
    ComputeBinding{HiZVisibility, RootParameterType::ShaderResource, 6},
    ComputeBinding{GpuSelectedGroups, RootParameterType::ShaderResource, 7},
    ComputeBinding{Batches, RootParameterType::UnorderedAccess, 0},
    ComputeBinding{Instances, RootParameterType::UnorderedAccess, 1},
};
constexpr std::array k_emitBindings = {
    ComputeBinding{MeshRanges, RootParameterType::ShaderResource, 2},
    ComputeBinding{Pages, RootParameterType::ShaderResource, 3},
    ComputeBinding{Batches, RootParameterType::ShaderResource, 4},
    ComputeBinding{Arguments, RootParameterType::UnorderedAccess, 2},
    ComputeBinding{CommandCounts, RootParameterType::UnorderedAccess, 3},
};
constexpr auto k_meshEmitBindings = std::array{
    ComputeBinding{MeshRanges, RootParameterType::ShaderResource, 2},
    ComputeBinding{Pages, RootParameterType::ShaderResource, 3},
    ComputeBinding{Batches, RootParameterType::ShaderResource, 4},
    ComputeBinding{MeshletRanges, RootParameterType::ShaderResource, 5},
    ComputeBinding{Arguments, RootParameterType::UnorderedAccess, 2},
    ComputeBinding{CommandCounts, RootParameterType::UnorderedAccess, 3},
    ComputeBinding{MeshArguments, RootParameterType::UnorderedAccess, 4},
    ComputeBinding{MeshCommandCounts, RootParameterType::UnorderedAccess, 5},
};

enum class Work
{
    Batch,
    Candidate,
    Page,
};
struct ComputeStage final
{
    const char *name;
    const char *entry;
    std::span<const ComputeBinding> bindings;
    Work work;
    std::optional<bool> meshShader;
};
constexpr std::array<ComputeStage, 5> k_computeStages = {{
    {"Scene.ResetBatches", "reset_batches", k_resetBindings, Work::Batch},
    {"Scene.CountBatches", "count_batches", k_countBindings, Work::Candidate},
    {"Scene.PrefixBatches", "prefix_batches", k_prefixBindings, Work::Page},
    {"Scene.FillBatches", "fill_batches", k_fillBindings, Work::Candidate},
    {"Scene.EmitCommands", "emit_commands", k_emitBindings, Work::Page, false},
}};
constexpr ComputeStage k_meshEmitStage{"Scene.EmitMeshCommands", "emit_mesh_commands", k_meshEmitBindings,
                                       Work::Page, true};

class MeshComputePass final : public FrameGraphPass
{
  public:
    /// @brief 一つの Compute 段階と、その段階だけが使う Binding を設定する
    MeshComputePass(std::shared_ptr<MeshGraph> a_graph, ComputeStage a_stage, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_stage(a_stage), m_view(a_view),
          m_name(a_view == 0 ? a_stage.name : std::string("Secondary.") + a_stage.name)
    {
    }
    /// @brief GPU 計測で各段階を区別する
    const char *name() const noexcept override
    {
        return m_name.c_str();
    }
    /// @brief Graphics Queue 上の Compute として Copy・Draw と同じ Timeline で動かす
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief Shader の各 Entry に必要な Root と Compute PSO を生成する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 6}};
        for (const auto &binding : m_stage.bindings)
            root.parameters.push_back({binding.type, ShaderVisibility::All, binding.shaderRegister});
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
            return Result<void>::failure(*signature.try_error());
        auto shader =
            a_builder.create_shader_blob({name(), "Hlsl/IndirectStaticMesh.hlsl", m_stage.entry, ShaderStage::Compute});
        if (!shader.has_value())
            return Result<void>::failure(*shader.try_error());
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
            return Result<void>::failure(*pipeline.try_error());
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief UAV の段階間依存と読み取りへの遷移を Graph に伝える
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        for (const auto &binding : m_stage.bindings)
        {
            const bool isUav = binding.type == RootParameterType::UnorderedAccess;
            auto used = a_builder.use(
                m_graph->buffers[m_view][binding.buffer], isUav ? FrameGraphAccess::Write : FrameGraphAccess::Read,
                isUav ? FrameGraphResourceState::UnorderedAccess : FrameGraphResourceState::NonPixelShaderRead);
            if (!used.has_value())
                return used;
            if (m_view != 0 && binding.buffer == Candidates)
            {
                auto shared = a_builder.use(m_graph->buffers[0][Candidates], FrameGraphAccess::Read,
                                             FrameGraphResourceState::NonPixelShaderRead);
                if (!shared.has_value())
                {
                    return shared;
                }
            }
        }
        return Result<void>::success();
    }

    /// @brief 実データ件数だけ Dispatch し、空 Frame の GPU 作業を省く
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto candidateCount = frame.candidateCounts[m_view];
        if (candidateCount == 0 || !m_graph->camera(m_view) ||
            m_graph->scene->active->views.indirectBuild == SceneIndirectBuild::Cpu ||
            (m_stage.meshShader && *m_stage.meshShader != frame.usesMeshShader))
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
            return pipeline;
        const auto pageCount = static_cast<std::uint32_t>(frame.pages.size());
        const auto &views = m_graph->scene->active->views;
        const std::array counts = {candidateCount, frame.groupCount, pageCount, frame.meshletCullFlags,
                                   uses_gpu_hiz(views) && !frame.occluders[m_view].empty() ? 1u : 0u,
                                   uses_gpu_selection(views) ? 1u : 0u};
        auto constants = a_context.set_root_constants(0, counts);
        if (!constants.has_value())
            return constants;
        for (std::uint32_t index = 0; index < m_stage.bindings.size(); ++index)
        {
            const auto &binding = m_stage.bindings[index];
            const auto handle = binding.buffer == Candidates ? m_graph->candidate_buffer(frame, m_view)
                                                             : m_graph->buffers[m_view][binding.buffer];
            auto bound = binding.type == RootParameterType::UnorderedAccess
                             ? a_context.bind_buffer_uav(handle, index + 1)
                             : a_context.bind_buffer_srv(handle, index + 1);
            if (!bound.has_value())
                return bound;
        }
        std::uint32_t workCount = candidateCount;
        if (m_stage.work == Work::Batch)
            workCount = frame.groupCount * k_depthBins;
        else if (m_stage.work == Work::Page)
            workCount = pageCount;
        return a_context.dispatch((workCount + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    ComputeStage m_stage;
    std::size_t m_view;
    std::string m_name;
    PipelineStateHandle m_pipeline;
};

/// @brief View ごとに点光源をクラスタへ分類し、同じ Frame の MeshPass が読む Default Buffer を公開する
class ClusterLightsPass final : public FrameGraphPass
{
  public:
    /// @brief FrameGraph の GPU 枠内に各 View 固有のクラスタ Buffer を作る
    ClusterLightsPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief PIX と TracyX で両 View のクラスタ転送を区別する
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.ClusterLights" : "Secondary.Scene.ClusterLights";
    }

    /// @brief MeshPass と同じ Queue に Copy を提出する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief Forward の枠は最小容量にして、クラスタを使う Frame だけ必要量を確保する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        const auto makeBuffer = [&](const char *a_suffix, std::uint64_t a_stride, bool a_isIndex)
        {
            return a_builder.create_growing_buffer(std::string(name()) + a_suffix, {a_stride},
                [graph = m_graph, view = m_view, stride = a_stride, isIndex = a_isIndex]() noexcept
                {
                    const auto &active = graph->scene->active;
                    if (!graph->camera(view) || active->views.lightingMode == SceneLightingMode::Forward)
                    {
                        return stride;
                    }
                    const auto lightCount = local_light_count(active->snapshot);
                    if (lightCount == 0)
                    {
                        return stride;
                    }
                    const auto &grid = active->views.clusterGrid;
                    return stride * (isIndex ? dx12::cluster_light_index_capacity(lightCount, grid) : grid.count());
                });
        };
        auto ranges = makeBuffer(".Ranges", sizeof(dx12::ClusterLightRange), false);
        if (!ranges.has_value())
        {
            return Result<void>::failure(*ranges.try_error());
        }
        auto indices = makeBuffer(".Indices", sizeof(std::uint32_t), true);
        if (!indices.has_value())
        {
            return Result<void>::failure(*indices.try_error());
        }
        m_graph->clusters[m_view].ranges = ranges.take_value();
        m_graph->clusters[m_view].indices = indices.take_value();
        return Result<void>::success();
    }

    /// @brief Cluster の転送が終わってから MeshPass が SRV として読むように依存を作る
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &clusters = m_graph->clusters[m_view];
        for (auto handle : {clusters.ranges, clusters.indices})
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination);
            if (!used.has_value())
            {
                return used;
            }
        }
        return Result<void>::success();
    }

    /// @brief 同じ GPU 枠の Fence 完了後だけ転送元を更新し、成功した Frame に限定してクラスタを使う
    Result<void> execute(FrameGraphContext &a_context) override
    {
        auto &clusters = m_graph->clusters[m_view];
        const auto frameIndex = a_context.frame_index();
        if (frameIndex >= clusters.parameters.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.ClusterLights.frame"});
        }
        clusters.parameters[frameIndex] = {};
        const auto *camera = m_graph->camera(m_view);
        const auto &active = *m_graph->scene->active;
        if (!camera || active.views.lightingMode == SceneLightingMode::Forward)
        {
            return Result<void>::success();
        }
        const auto lightCount = local_light_count(active.snapshot);
        dx12::ClusterLightParameters parameters;
        if (lightCount == 0 || !dx12::get_cluster_parameters(*camera, a_context.width(), a_context.height(),
                                                            active.views.clusterGrid, parameters))
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.ClusterLights.context"});
        }
        TimingTraceScope build(m_view == 0 ? "Scene.ClusterLights.Build" : "Secondary.Scene.ClusterLights.Build",
                               lightCount);
        const auto aspect = float(a_context.width()) / float(a_context.height());
        const auto grid = dx12::build_cluster_light_grid(*camera, aspect, parameters, active.snapshot.pointLights,
                                                        active.snapshot.spotLights);
        build.finish();
        const auto ranges = std::as_bytes(std::span{grid.ranges});
        const auto indices = std::as_bytes(std::span{grid.indices});
        auto &upload = m_uploads[frameIndex];
        const auto bytes = ranges.size() + indices.size();
        if (!upload || upload->buffer_size() < bytes)
        {
            const auto &device = m_graph->scene->resources->device;
            auto created = dx12::DX12GpuResource::create_buffer(
                *device.device(), {bytes, GpuMemoryUsage::Upload}, L"CueEngine Clustered Lights Upload");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            upload = created.take_value();
        }
        const auto copy = [&](FrameGraphResourceHandle a_buffer, std::span<const std::byte> a_data,
                              std::uint64_t a_offset)
        {
            auto written = upload->write(a_offset, a_data);
            return written.has_value() ? native->copy_upload_buffer(*upload, a_buffer, a_data.size(), a_offset)
                                       : std::move(written);
        };
        auto result = copy(clusters.ranges, ranges, 0);
        if (result.has_value() && !indices.empty())
        {
            result = copy(clusters.indices, indices, ranges.size());
        }
        if (result.has_value())
        {
            clusters.parameters[frameIndex] = parameters;
        }
        return result;
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_uploads;
};

/// @brief 同じ間接描画を Forward の出力先、または Deferred の GBuffer へ記録する
class MeshPass final : public FrameGraphPass
{
  public:
    /// @brief Mesh の借用と GPU 用バッチを生成側の Pass と共有する
    MeshPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view) : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }
    /// @brief PIX と GPU 計測で使う Pass 名を返す
    const char *name() const noexcept override
    {
        return m_view == 0 ? "MeshPass" : "Secondary.MeshPass";
    }
    /// @brief 記録先は引数生成と同じ Graphics Queue
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief Color・Depth・Material と ExecuteIndirect の描画設定を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto &targets = m_graph->targets[m_view];
        auto color = a_builder.get_texture("FinalColorTexture");
        if (!color.has_value())
            return Result<void>::failure(*color.try_error());
        targets.color = color.take_value();
        auto colorDesc = a_builder.texture_desc(targets.color);
        if (!colorDesc.has_value())
            return Result<void>::failure(*colorDesc.try_error());
        const auto colorFormat = colorDesc.take_value();
        m_format = colorFormat.format;
        m_clearColor = colorFormat.clearColor;
        if (m_view != 0)
        {
            auto secondary = a_builder.create_transient_texture2d(k_secondaryViewColor, colorFormat);
            if (!secondary.has_value())
            {
                return Result<void>::failure(*secondary.try_error());
            }
            targets.color = secondary.take_value();
        }
        if (m_graph->options.enableDeferred)
        {
            GpuTexture2DDesc gBuffer;
            gBuffer.width = colorFormat.width;
            gBuffer.height = colorFormat.height;
            gBuffer.format = k_gBufferFormat;
            gBuffer.isRenderTarget = true;
            gBuffer.isShaderReadable = true;
            gBuffer.clearColor = {};
            const std::array names = {k_gBufferBaseColor, k_gBufferNormal};
            for (std::size_t index = 0; index < names.size(); ++index)
            {
                const auto prefix = m_view == 0 ? "" : "Secondary.";
                auto created = a_builder.create_transient_texture2d(prefix + std::string(names[index]), gBuffer);
                if (!created.has_value())
                {
                    return Result<void>::failure(*created.try_error());
                }
                targets.gBuffer[index] = created.take_value();
            }
        }
        if (m_graph->options.enableModern)
        {
            GpuTexture2DDesc visibility;
            visibility.width = colorFormat.width;
            visibility.height = colorFormat.height;
            visibility.format = k_visibilityFormat;
            visibility.isRenderTarget = true;
            visibility.isShaderReadable = true;
            visibility.clearColor = {};
            auto created = a_builder.create_transient_texture2d(
                m_view == 0 ? "VisibilityBuffer" : "Secondary.VisibilityBuffer", visibility);
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            targets.visibility = created.take_value();
        }
        const auto &scene = *m_graph->scene;
        const auto textureSlots = scene.texturePool.slot_count();

        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 2},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots - 1},
                           {RootParameterType::Constants, ShaderVisibility::All, 1, 0, k_lightingDwordCount},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 68},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 69},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 70},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 71},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 2},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0, 4}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto rootResult = a_builder.create_root_signature(root);
        if (!rootResult.has_value())
            return Result<void>::failure(*rootResult.try_error());
        auto vertex =
            a_builder.create_shader_blob({"MeshPass.VS", "Hlsl/StaticMesh.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
            return Result<void>::failure(*vertex.try_error());
        auto pixel = a_builder.create_shader_blob(mesh_pixel_shader(textureSlots));
        if (!pixel.has_value())
            return Result<void>::failure(*pixel.try_error());
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = rootResult.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        pipeline.isDepthEnabled = true;
        pipeline.depthFormat = GpuTextureFormat::D32Float;
        pipeline.cullMode = CullMode::Back;
        pipeline.isFrontCounterClockwise = true;
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3},
                                  {"NORMAL", 0, 1, 0, VertexElementFormat::Float3},
                                  {"TEXCOORD", 0, 2, 0, VertexElementFormat::Float2}};
        // Wireframe も同じ Geometry を使い、照明モードごとの描画先に一致させる
        const auto createPipelines = [&](const GraphicsPipelineStateDesc &a_desc, PipelineStateHandle &a_solid,
                                         PipelineStateHandle &a_wireframe) -> Result<void>
        {
            auto created = a_builder.create_graphics_pipeline(a_desc);
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            a_solid = created.take_value();
            if (m_view == 0 && m_graph->options.enablePrimaryDebug)
            {
                auto wireframe = a_desc;
                wireframe.name += ".Wireframe";
                wireframe.isWireframe = true;
                auto wireCreated = a_builder.create_graphics_pipeline(std::move(wireframe));
                if (!wireCreated.has_value())
                {
                    return Result<void>::failure(*wireCreated.try_error());
                }
                a_wireframe = wireCreated.take_value();
            }
            return Result<void>::success();
        };
        auto forward = createPipelines(pipeline, m_pipeline, m_wireframe);
        if (!forward.has_value())
        {
            return forward;
        }
        if (m_graph->options.enableMeshShader)
        {
            auto meshPipeline = setup_mesh_shader(a_builder, std::move(root), pipeline);
            if (!meshPipeline.has_value())
            {
                return meshPipeline;
            }
        }
        if (m_graph->options.enableDeferred)
        {
            auto geometry = a_builder.create_shader_blob(mesh_pixel_shader(textureSlots, true));
            if (!geometry.has_value())
            {
                return Result<void>::failure(*geometry.try_error());
            }
            pipeline.name += ".GBuffer";
            pipeline.pixelShader = geometry.take_value();
            pipeline.renderTargetFormat = k_gBufferFormat;
            pipeline.additionalRenderTargetFormats = {k_gBufferFormat};
            auto deferred = createPipelines(pipeline, m_deferred, m_deferredWireframe);
            if (!deferred.has_value())
            {
                return deferred;
            }
        }
        if (m_graph->options.enableModern)
        {
            auto vertex = a_builder.create_shader_blob(
                {"Visibility.VS", "Hlsl/ModernVisibility.hlsl", "vs_visibility", ShaderStage::Vertex, "vs_6_6"});
            if (!vertex.has_value())
            {
                return Result<void>::failure(*vertex.try_error());
            }
            auto pixel = a_builder.create_shader_blob(
                {"Visibility.PS", "Hlsl/ModernVisibility.hlsl", "ps_visibility", ShaderStage::Pixel, "ps_6_6"});
            if (!pixel.has_value())
            {
                return Result<void>::failure(*pixel.try_error());
            }
            pipeline.name = std::string(name()) + ".Visibility";
            pipeline.vertexShader = vertex.take_value();
            pipeline.pixelShader = pixel.take_value();
            pipeline.renderTargetFormat = k_visibilityFormat;
            pipeline.additionalRenderTargetFormats.clear();
            pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3}};
            auto modern = createPipelines(pipeline, m_visibility, m_visibilityWireframe);
            if (!modern.has_value())
            {
                return modern;
            }
        }
        // Forward と GBuffer の Root Layout は共通なので、同じ間接 Command Signature を使う
        auto signature = scene.resources->pipelines.create_mesh_command_signature(m_pipeline, 0);
        if (!signature.has_value())
            return Result<void>::failure(*signature.try_error());
        m_signature = signature.take_value();
        return Result<void>::success();
    }

    /// @brief 描画先と Compute の書き込み結果を Graph に宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &buffers = m_graph->buffers[m_view];
        const auto &clusters = m_graph->clusters[m_view];
        const auto &targets = m_graph->targets[m_view];
        const auto sceneInputState = m_graph->options.enableMeshShader ? FrameGraphResourceState::ShaderRead
                                                                      : FrameGraphResourceState::NonPixelShaderRead;
        const std::array uses = {
            FrameGraphUse{targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget},
            FrameGraphUse{targets.depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite},
            FrameGraphUse{buffers[Transforms], FrameGraphAccess::Read, sceneInputState},
            FrameGraphUse{buffers[Candidates], FrameGraphAccess::Read, sceneInputState},
            FrameGraphUse{buffers[Instances], FrameGraphAccess::Read, sceneInputState},
            FrameGraphUse{buffers[LightingTransforms], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
            FrameGraphUse{buffers[Lights], FrameGraphAccess::Read,
                          FrameGraphResourceState::PixelShaderRead},
            FrameGraphUse{clusters.ranges, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead},
            FrameGraphUse{clusters.indices, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead},
            FrameGraphUse{buffers[Arguments], FrameGraphAccess::Read,
                          FrameGraphResourceState::IndirectArgument},
            FrameGraphUse{buffers[CommandCounts], FrameGraphAccess::Read,
                          FrameGraphResourceState::IndirectArgument},
        };
        for (const auto &use : uses)
        {
            auto used = a_builder.use(use.resource, use.access, use.state);
            if (!used.has_value())
                return used;
        }
        auto shadow = a_builder.use(m_graph->shadowAtlas, FrameGraphAccess::Read,
                                    FrameGraphResourceState::PixelShaderRead);
        if (!shadow.has_value())
        {
            return shadow;
        }
        if (m_graph->options.enableDeferred)
        {
            for (const auto target : targets.gBuffer)
            {
                auto used = a_builder.use(target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
                if (!used.has_value())
                {
                    return used;
                }
            }
        }
        if (m_graph->options.enableModern)
        {
            auto used = a_builder.use(targets.visibility, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
            if (!used.has_value())
            {
                return used;
            }
        }
        if (m_graph->options.enableMeshShader)
        {
            auto eyes = a_builder.use(buffers[MeshletLocalEyes], FrameGraphAccess::Read,
                                      FrameGraphResourceState::NonPixelShaderRead);
            if (!eyes.has_value())
            {
                return eyes;
            }
            for (const auto buffer : {MeshArguments, MeshCommandCounts})
            {
                auto used = a_builder.use(buffers[buffer], FrameGraphAccess::Read,
                                          FrameGraphResourceState::IndirectArgument);
                if (!used.has_value())
                {
                    return used;
                }
            }
            // Build が書いた同じ View の Pyramid と、選択中や Occluder 自体を保護する Bounds を AS で読む
            for (const auto handle : {targets.hiZ, buffers[HiZBounds]})
            {
                auto used = a_builder.use(handle, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
                if (!used.has_value())
                {
                    return used;
                }
            }
        }
        if (m_view != 0)
        {
            return a_builder.use(m_graph->buffers[0][Candidates], FrameGraphAccess::Read, sceneInputState);
        }
        return Result<void>::success();
    }

    /// @brief バッチの先頭と描画インスタンス件数を GPU 生成の引数・Count Buffer から取得する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        // 非表示の View には Clear / Draw を記録せず、次の表示 Frame で初期化する
        if (!m_graph->is_visible(m_view))
        {
            return Result<void>::success();
        }
        const auto &targets = m_graph->targets[m_view];
        const auto &views = m_graph->scene->active->views;
        const bool isDeferred = views.lightingMode == SceneLightingMode::Deferred;
        const bool isModern = views.meshMode == SceneMeshMode::Modern;
        if (isDeferred && !m_graph->options.enableDeferred)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.deferred_disabled"});
        }
        if (isModern && !m_graph->options.enableModern)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.modern_disabled"});
        }
        if (m_view != 0 || m_graph->options.shouldClearPrimaryColor)
        {
            auto color = a_context.clear_render_target(targets.color, m_clearColor);
            if (!color.has_value())
            {
                return color;
            }
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshPass.context"});
        const auto &frame = m_graph->frames[a_context.frame_index()];
        auto wireframe = isDeferred ? m_deferredWireframe : m_wireframe;
        auto solid = isDeferred ? m_deferred : m_pipeline;
        if (isModern)
        {
            wireframe = m_visibilityWireframe;
            solid = m_visibility;
        }
        const auto pipelineHandle = wireframe.is_valid() && views.isWireframe ? wireframe : solid;
        auto pipeline = a_context.set_graphics_pipeline(pipelineHandle);
        if (!pipeline.has_value())
            return pipeline;
        const auto colorTarget = isModern ? targets.visibility : targets.color;
        auto boundTargets = isDeferred && !isModern ? a_context.set_render_targets(targets.gBuffer, targets.depth)
                                                     : a_context.set_render_targets(colorTarget, targets.depth);
        if (!boundTargets.has_value())
        {
            return boundTargets;
        }
        if (isModern)
        {
            // ID が 0 の Pixel を背景にし、GPU 枠を再使用しても前 Frame の ID を残さない
            auto initialized = a_context.clear_render_target(targets.visibility, {});
            if (!initialized.has_value())
            {
                return initialized;
            }
        }
        else if (isDeferred)
        {
            // メモリを Alias した直後も両 RTV を初期化し、背景の材質モデルを 0 に戻す
            for (const auto gBuffer : targets.gBuffer)
            {
                auto initialized = a_context.clear_render_target(gBuffer, {});
                if (!initialized.has_value())
                {
                    return initialized;
                }
            }
        }
        auto clear = a_context.clear_depth(targets.depth, 1.0f);
        const auto *camera = m_graph->camera(m_view);
        if (!clear.has_value() || frame.candidateCounts[m_view] == 0 || !camera)
            return clear;
        auto inputs = bind_scene_inputs(a_context, frame, *camera);
        if (!inputs.has_value())
        {
            return inputs;
        }
        const auto &buffers = m_graph->buffers[m_view];
        auto *arguments = native->indirect_buffer(buffers[Arguments]);
        auto *counts = native->indirect_buffer(buffers[CommandCounts]);
        if (!arguments || !counts)
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.indirect_buffers"});
        auto outputFormat = isDeferred ? k_gBufferFormat : m_format;
        if (isModern)
        {
            outputFormat = k_visibilityFormat;
        }
        auto indexed = native->record_external_graphics(
            outputFormat,
            [&](ID3D12GraphicsCommandList &a_list)
            {
                // Copy の完了後に公開した不変資源を Frame が保持し、COMMON は読取時に昇格する
                if (!isModern)
                {
                    bind_materials(a_list, frame, true);
                }
                a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                for (std::size_t index = 0; index < frame.pages.size(); ++index)
                {
                    const auto &page = frame.pages[index];
                    if (frame.usesMeshShader && !page.hasIndexedFallback)
                    {
                        // この Page は Mesh Signature だけを使う
                        continue;
                    }
                    const auto &draw = frame.meshes[page.meshLeaseIndex]->draw_range();
                    std::array<D3D12_VERTEX_BUFFER_VIEW, 3> vertices{};
                    for (std::size_t stream = 0; stream < vertices.size(); ++stream)
                    {
                        auto *buffer = dynamic_cast<dx12::DX12GpuResource *>(draw.vertices[stream].resource);
                        if (!buffer)
                            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.vertex_stream"});
                        vertices[stream] = {buffer->resource()->GetGPUVirtualAddress(), draw.vertices[stream].byteSize,
                                            draw.vertices[stream].stride};
                    }
                    auto *indexBuffer = dynamic_cast<dx12::DX12GpuResource *>(draw.indices.resource);
                    if (!indexBuffer)
                        return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.index_stream"});
                    const D3D12_INDEX_BUFFER_VIEW indexView{
                        indexBuffer->resource()->GetGPUVirtualAddress(), draw.indices.byteSize,
                        draw.indexFormat == MeshIndexFormat::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
                    a_list.IASetVertexBuffers(0, static_cast<UINT>(vertices.size()), vertices.data());
                    a_list.IASetIndexBuffer(&indexView);
                    a_list.ExecuteIndirect(m_signature.Get(), page.maxCommands, arguments,
                                           page.gpu.firstCommand * sizeof(IndirectDraw), counts,
                                           index * sizeof(std::uint32_t));
                }
                return Result<void>::success();
            });
        if (!indexed.has_value() || !frame.usesMeshShader)
        {
            return indexed;
        }

        const bool useAmplification = frame.meshletCullFlags != 0;
        const bool cullTriangles = views.gpuMeshletTriangleCulling;
        const auto &meshPipelines = useAmplification ? m_meshCullPipelines : m_meshPipelines;
        auto meshPipeline = a_context.set_graphics_pipeline(meshPipelines[cullTriangles]);
        if (!meshPipeline.has_value())
        {
            return meshPipeline;
        }
        auto meshTargets = a_context.set_render_targets(targets.color, targets.depth);
        if (!meshTargets.has_value())
        {
            return meshTargets;
        }
        inputs = bind_scene_inputs(a_context, frame, *camera, useAmplification, cullTriangles);
        if (!inputs.has_value())
        {
            return inputs;
        }
        return dispatch_meshes(*native, frame);
    }

  private:
    /// @brief Forward の深度・ラスタライズ設定を引き継ぎ、Mesh 専用の入出力で PSO を作る
    Result<void> setup_mesh_shader(FrameGraphBuilder &a_builder, RootSignatureDesc a_root,
                                   GraphicsPipelineStateDesc a_pipeline)
    {
        a_root.name = std::string(name()) + ".MeshRoot";
        a_root.isInputAssemblerAllowed = false;
        // AS と MS のどちらも同じ間接コマンドの b4 を受け取る
        a_root.parameters[0] = {RootParameterType::Constants, ShaderVisibility::All, 4, 0, k_meshDispatchConstants};
        // AS と MS が使う SRV を共用し、PS も MS から受け取った ID で同じ候補を引く
        for (const auto index : {1u, 2u, 3u})
        {
            a_root.parameters[index].visibility = ShaderVisibility::All;
        }
        a_root.parameters[k_lightingTransformsRootIndex].visibility = ShaderVisibility::Mesh;
        a_root.parameters.resize(k_meshSrvsRootIndex);
        for (std::uint32_t shaderRegister = 4; shaderRegister <= 9; ++shaderRegister)
        {
            a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Mesh, shaderRegister});
        }
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 10});
        // AS の Hi-Z と MS の面判定で同じ View の幅と高さを使う
        a_root.parameters.push_back({RootParameterType::Constants, ShaderVisibility::All, 5, 0, 4});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 11});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 12});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 13});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 14});
        auto root = a_builder.create_root_signature(std::move(a_root));
        if (!root.has_value())
        {
            return Result<void>::failure(*root.try_error());
        }
        auto amplification = a_builder.create_shader_blob({"Scene.MeshShader.Cull.AS", "Hlsl/MeshShaderForward.hlsl",
                                                            "as_frustum", ShaderStage::Amplification, "as_6_5"});
        if (!amplification.has_value())
        {
            return Result<void>::failure(*amplification.try_error());
        }
        // 同じ Texture Table 枠数で、候補 ID を受け取る Mesh 専用の Forward PS を選ぶ
        auto pixelDesc = mesh_pixel_shader(m_graph->scene->texturePool.slot_count());
        pixelDesc.name = "Scene.MeshShader.PS";
        pixelDesc.entryPoint = "ps_mesh_slim";
        auto pixel = a_builder.create_shader_blob(std::move(pixelDesc));
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        a_pipeline.rootSignature = root.take_value();
        a_pipeline.vertexShader = {};
        a_pipeline.pixelShader = pixel.take_value();
        a_pipeline.inputElements.clear();
        const auto amplificationShader = amplification.take_value();
        const auto pipelineName = std::string(name()) + ".MeshShader";
        // Mesh Shader を使える GPU でも WaveOps がない場合は共有メモリだけで面を詰める
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
        const bool hasWaveOps = SUCCEEDED(m_graph->scene->resources->device.device()->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS1, &options, sizeof(options))) && options.WaveOps;
        // 通常描画と面カリングで異なる Thread Group を使えるよう Variant を分ける
        for (const bool useAmplification : {false, true})
        {
            auto &pipelines = useAmplification ? m_meshCullPipelines : m_meshPipelines;
            const auto suffix = useAmplification ? ".Cull" : "";
            a_pipeline.amplificationShader = {};
            if (useAmplification)
            {
                a_pipeline.amplificationShader = amplificationShader;
            }
            for (const bool cullTriangles : {false, true})
            {
                const auto triangleSuffix = cullTriangles ? ".TriangleCull" : "";
                ShaderCompileDesc desc{std::string("Scene.MeshShader") + suffix + triangleSuffix + ".MS",
                    "Hlsl/MeshShaderForward.hlsl", useAmplification ? "ms_culled" : "ms_main", ShaderStage::Mesh,
                    "ms_6_5"};
                if (cullTriangles)
                {
                    desc.defines.emplace_back("CUE_MESH_TRIANGLE_CULL=1");
                    if (!hasWaveOps)
                    {
                        desc.defines.emplace_back("CUE_MESH_TRIANGLE_SHARED_MASKS=1");
                    }
                }
                auto shader = a_builder.create_shader_blob(std::move(desc));
                if (!shader.has_value())
                {
                    return Result<void>::failure(*shader.try_error());
                }
                a_pipeline.name = pipelineName + suffix + triangleSuffix;
                a_pipeline.meshShader = shader.take_value();
                auto pipeline = a_builder.create_graphics_pipeline(a_pipeline);
                if (!pipeline.has_value())
                {
                    return Result<void>::failure(*pipeline.try_error());
                }
                pipelines[cullTriangles] = pipeline.take_value();
            }
        }
        // 全 Variant の Root に合わせた Command Signature を、間接描画のレイアウトを変えずに使う
        auto signature = m_graph->scene->resources->pipelines.create_mesh_dispatch_command_signature(
            m_meshPipelines.front(), 0, k_meshDispatchConstants);
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        m_meshSignature = signature.take_value();
        return Result<void>::success();
    }

    /// @brief Geometry の方式に関係なく同じ Frame の変換、候補、ライトを渡す
    Result<void> bind_scene_inputs(FrameGraphContext &a_context, const MeshFrame &a_frame,
                                   const RenderCameraData &a_camera, bool a_bindMeshCullInputs = false,
                                   bool a_cullTriangles = false)
    {
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
            return viewport;
        const auto &buffers = m_graph->buffers[m_view];
        const std::array srvs = {buffers[Transforms], m_graph->candidate_buffer(a_frame, m_view), buffers[Instances]};
        for (std::uint32_t index = 0; index < srvs.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(srvs[index], index + 1);
            if (!bound.has_value())
                return bound;
        }
        if (a_bindMeshCullInputs)
        {
            auto eyes = a_context.bind_buffer_srv(buffers[MeshletLocalEyes], k_meshCullEyesRootIndex);
            if (!eyes.has_value())
            {
                return eyes;
            }
            const auto &targets = m_graph->targets[m_view];
            auto hiZ = a_context.bind_buffer_srv(targets.hiZ, k_meshCullHiZRootIndex);
            if (!hiZ.has_value())
            {
                return hiZ;
            }
            auto bounds = a_context.bind_buffer_srv(buffers[HiZBounds], k_meshCullCandidatesRootIndex);
            if (!bounds.has_value())
            {
                return bounds;
            }
        }
        if (a_bindMeshCullInputs || a_cullTriangles)
        {
            const auto &targets = m_graph->targets[m_view];
            // Occluder がいない View は Build も実行されず、この Frame に有効な Depth が存在しない
            const auto flags = a_frame.occluders[m_view].empty()
                ? a_frame.meshletCullFlags & ~k_meshletOcclusionCull : a_frame.meshletCullFlags;
            const std::array constants{flags, a_context.width(), a_context.height(),
                                       static_cast<std::uint32_t>(targets.hiZLevels.size())};
            auto cullFlags = a_context.set_root_constants(k_meshCullFlagsRootIndex, constants);
            if (!cullFlags.has_value())
            {
                return cullFlags;
            }
        }
        // Root Signature は空のライト一覧でも有効なアドレスを受け取る
        auto bound = a_context.bind_buffer_srv(buffers[LightingTransforms], k_lightingTransformsRootIndex);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = a_context.bind_buffer_srv(buffers[Lights], k_lightsRootIndex);
        if (!bound.has_value())
        {
            return bound;
        }
        const auto &clusters = m_graph->clusters[m_view];
        bound = a_context.bind_buffer_srv(clusters.ranges, k_clusterRangesRootIndex);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = a_context.bind_buffer_srv(clusters.indices, k_clusterLightIndicesRootIndex);
        if (!bound.has_value())
        {
            return bound;
        }
        const auto lighting = lighting_for_view(a_frame, a_camera, clusters.parameters[a_context.frame_index()]);
        const auto packed = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(lighting);
        return a_context.set_root_constants(k_lightingRootIndex, packed);
    }

    /// @brief 両 PSO が同じ Material と Texture の公開世代を参照する
    void bind_materials(ID3D12GraphicsCommandList &a_list, const MeshFrame &a_frame, bool a_bindsSpecular = false)
    {
        const auto &materials = *a_frame.materials;
        auto *heap = (a_frame.lighting.flags & k_shadowEnabledMask) != 0 || a_frame.specularIbl[2] > 0.0f
            ? a_frame.shadowTextureHeap.Get() : materials.textures->heap.Get();
        ID3D12DescriptorHeap *heaps[] = {heap};
        a_list.SetDescriptorHeaps(1, heaps);
        a_list.SetGraphicsRootShaderResourceView(4, materials.records->resource()->GetGPUVirtualAddress());
        a_list.SetGraphicsRootDescriptorTable(5, heap->GetGPUDescriptorHandleForHeapStart());
        if (a_bindsSpecular)
        {
            const auto stride = m_graph->scene->resources->device.device()->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            bind_specular_environment(a_list, *heap, a_frame, k_meshSrvsRootIndex, stride);
        }
    }

    /// @brief Page と Meshlet の資源を一度 Bind し、Batch の GPU Grid を間接実行する
    Result<void> dispatch_meshes(dx12::DX12FrameGraphContext &a_context, const MeshFrame &a_frame)
    {
        const auto &buffers = m_graph->buffers[m_view];
        auto *arguments = a_context.indirect_buffer(buffers[MeshArguments]);
        auto *counts = a_context.indirect_buffer(buffers[MeshCommandCounts]);
        if (!arguments || !counts)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.mesh_dispatch_buffers"});
        }
        const bool usesMeshletCulling = a_frame.meshletCullFlags != 0;
        TimingTraceScope scope(usesMeshletCulling ? "Scene.MeshShader.CullSubmit" : "Scene.MeshShader.Submit");
        return a_context.record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
#if !defined(CUE_SHIPPING)
            PIXScopedEvent(&a_list, PIX_COLOR_DEFAULT, "%s",
                           usesMeshletCulling ? "Scene.MeshShader.CullDispatch" : "Scene.MeshShader.Dispatch");
#endif
            bind_materials(a_list, a_frame);
            for (std::size_t index = 0; index < a_frame.pages.size(); ++index)
            {
                const auto &page = a_frame.pages[index];
                if (!page.meshlets)
                {
                    continue;
                }
                const auto address = page.meshlets->data->resource()->GetGPUVirtualAddress();
                for (std::uint32_t stream = 0; stream < page.meshlets->geometryOffsets.size(); ++stream)
                {
                    a_list.SetGraphicsRootShaderResourceView(k_meshSrvsRootIndex + stream,
                        address + page.meshlets->geometryOffsets[stream]);
                }
                if (usesMeshletCulling)
                {
                    a_list.SetGraphicsRootShaderResourceView(k_meshCullBoundsRootIndex,
                                                             address + page.meshlets->boundsOffset);
                    a_list.SetGraphicsRootShaderResourceView(k_meshCullConesRootIndex,
                                                             address + page.meshlets->conesOffset);
                }
                const auto &draw = a_frame.meshes[page.meshLeaseIndex]->draw_range();
                for (std::uint32_t stream = 0; stream < draw.vertices.size(); ++stream)
                {
                    const auto *resource = dynamic_cast<dx12::DX12GpuResource *>(draw.vertices[stream].resource);
                    if (!resource)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.mesh_vertex_stream"});
                    }
                    a_list.SetGraphicsRootShaderResourceView(k_meshSrvsRootIndex + 3 + stream,
                        resource->resource()->GetGPUVirtualAddress());
                }
                a_list.ExecuteIndirect(m_meshSignature.Get(), page.maxCommands, arguments,
                    page.gpu.firstCommand * sizeof(IndirectMeshDispatch), counts, index * sizeof(std::uint32_t));
            }
            return Result<void>::success();
        });
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_wireframe;
    std::array<PipelineStateHandle, 2> m_meshPipelines;
    std::array<PipelineStateHandle, 2> m_meshCullPipelines;
    PipelineStateHandle m_deferred;
    PipelineStateHandle m_deferredWireframe;
    PipelineStateHandle m_visibility;
    PipelineStateHandle m_visibilityWireframe;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
    std::array<float, 4> m_clearColor{};
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_signature;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_meshSignature;
};

/// @brief 骨格 Mesh と半透明 Mesh を共通の Forward 材質・照明契約で描く
class DirectMeshPass final : public FrameGraphPass
{
  public:
    /// @brief Frame の Bone Palette と View の描画先を MeshPass と共有する
    DirectMeshPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view, bool a_isTranslucent = false)
        : m_graph(std::move(a_graph)), m_view(a_view), m_isTranslucent(a_isTranslucent)
    {
    }

    /// @brief GPU 計測で静的描画と骨格描画を区別する
    const char *name() const noexcept override
    {
        if (m_isTranslucent)
        {
            return m_view == 0 ? "Scene.TranslucentMesh" : "Secondary.TranslucentMesh";
        }
        return m_view == 0 ? "Scene.SkinnedMesh" : "Secondary.SkinnedMesh";
    }

    /// @brief Opaque の続きに同じ Queue で深度を書き込む
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 既存の材質評価と同じ Pixel Shader を変形用 Vertex Shader へ接続する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.texture_desc(m_graph->targets[m_view].color);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_format = color.try_value()->format;
        const auto textureSlots = m_graph->scene->texturePool.slot_count();
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 2, 0, 2},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, k_lightingDwordCount},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots - 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 69},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 70},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 71},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 72},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 73},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 74},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 2},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0, 4}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({std::string(name()) + ".VS", "Hlsl/StaticMesh.hlsl",
                                                   m_isTranslucent ? "vs_translucent" : "vs_skinned", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixelDesc = mesh_pixel_shader(textureSlots);
        if (m_isTranslucent)
        {
            pixelDesc.name = std::string(name()) + ".PS";
            pixelDesc.entryPoint = "ps_translucent";
        }
        auto pixel = a_builder.create_shader_blob(std::move(pixelDesc));
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }

        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        pipeline.isDepthEnabled = true;
        pipeline.isDepthWriteEnabled = !m_isTranslucent;
        pipeline.isAlphaBlendEnabled = m_isTranslucent;
        pipeline.cullMode = CullMode::Back;
        pipeline.isFrontCounterClockwise = true;
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3},
                                  {"NORMAL", 0, 1, 0, VertexElementFormat::Float3},
                                  {"TEXCOORD", 0, 2, 0, VertexElementFormat::Float2}};
        auto created = a_builder.create_graphics_pipeline(pipeline);
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        if (m_view == 0 && m_graph->options.enablePrimaryDebug)
        {
            pipeline.name += ".Wireframe";
            pipeline.isWireframe = true;
            auto wireframe = a_builder.create_graphics_pipeline(std::move(pipeline));
            if (!wireframe.has_value())
            {
                return Result<void>::failure(*wireframe.try_error());
            }
            m_wireframe = wireframe.take_value();
        }
        return Result<void>::success();
    }

    /// @brief 静的描画後の色と深度を使い、粒子にも変形後の深度を渡す
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &targets = m_graph->targets[m_view];
        const auto &clusters = m_graph->clusters[m_view];
        const std::array uses{
            FrameGraphUse{targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget},
            FrameGraphUse{targets.depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite},
            FrameGraphUse{m_graph->buffers[m_view][Lights], FrameGraphAccess::Read,
                          FrameGraphResourceState::PixelShaderRead},
            FrameGraphUse{m_graph->shadowAtlas, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead},
            FrameGraphUse{clusters.ranges, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead},
            FrameGraphUse{clusters.indices, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead}};
        for (const auto &use : uses)
        {
            auto used = a_builder.use(use.resource, use.access, use.state);
            if (!used.has_value())
            {
                return used;
            }
        }
        return Result<void>::success();
    }

    /// @brief 同じ骨格を複数の View から読み、各 View の Camera 行列で描画する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(m_view);
        const auto &frame = m_graph->frames[a_context.frame_index()];
        if (!camera || (!m_isTranslucent && frame.skinnedDraws.empty()) ||
            (m_isTranslucent && !m_graph->scene->active->hasTranslucentMaterials))
        {
            return Result<void>::success();
        }
        std::vector<SortedDraw> sorted;
        auto &upload = m_uploads[a_context.frame_index()];
        if (m_isTranslucent)
        {
            auto prepared = prepare_translucent(frame, *camera, sorted, upload);
            if (!prepared.has_value() || sorted.empty())
            {
                return prepared;
            }
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.SkinnedMesh.context"});
        }
        const auto &views = m_graph->scene->active->views;
        auto selected = a_context.set_graphics_pipeline(views.isWireframe && m_wireframe.is_valid()
                                                                ? m_wireframe : m_pipeline);
        if (!selected.has_value())
        {
            return selected;
        }
        const auto &targets = m_graph->targets[m_view];
        auto bound = a_context.set_render_targets(targets.color, targets.depth);
        if (!bound.has_value())
        {
            return bound;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        const auto &clusters = m_graph->clusters[m_view];
        const std::array reads{m_graph->buffers[m_view][Lights], clusters.ranges, clusters.indices};
        for (std::uint32_t index = 0; index < reads.size(); ++index)
        {
            bound = a_context.bind_buffer_srv(reads[index], 4u + index);
            if (!bound.has_value())
            {
                return bound;
            }
        }
        const auto lighting = lighting_for_view(frame, *camera, clusters.parameters[a_context.frame_index()]);
        const auto packed = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(lighting);
        auto constants = a_context.set_root_constants(1, packed);
        if (!constants.has_value())
        {
            return constants;
        }
        return native->record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            return m_isTranslucent ? record_translucent(a_list, frame, sorted, upload.get())
                                   : record_draws(a_list, frame);
        });
    }

  private:
    struct SortedDraw final
    {
        float depth;
        std::size_t index;
        bool isSkinned;
    };

    /// @brief 現在の View 奥行きで競合する静的・骨格 Mesh を一つの順序へ並べる
    Result<void> prepare_translucent(const MeshFrame &a_frame, const RenderCameraData &a_camera,
                                    std::vector<SortedDraw> &a_draws,
                                    std::unique_ptr<dx12::DX12GpuResource> &a_upload) const
    {
        const auto depth = [&](const math::float3 &a_center)
        {
            auto position = math::transform_point(a_center, a_camera.view);
            return position.has_value() ? -position.try_value()->z : 0.0f;
        };
        for (std::size_t index = 0; index < a_frame.skinnedDraws.size(); ++index)
        {
            const auto &draw = a_frame.skinnedDraws[index];
            if (is_translucent(a_frame, draw.materialId))
            {
                a_draws.push_back({depth(draw.worldCenter), index, true});
            }
        }
        std::vector<SkinnedObjectRecord> objects;
        for (std::size_t index = 0; index < a_frame.translucentDraws.size(); ++index)
        {
            const auto &draw = a_frame.translucentDraws[index];
            if ((draw.viewMask & (1u << m_view)) == 0)
            {
                continue;
            }
            if (objects.empty())
            {
                objects.resize(a_frame.translucentDraws.size());
            }
            const auto wvp = draw.world * a_camera.view * a_frame.projections[m_view];
            objects[index] = {pack_scene_matrix(wvp), make_lighting_transform(draw.world), draw.baseColorOverride};
            a_draws.push_back({depth(draw.worldCenter), index, false});
        }
        std::stable_sort(a_draws.begin(), a_draws.end(),
            [](const SortedDraw &a_left, const SortedDraw &a_right)
            {
                return a_left.depth > a_right.depth;
            });
        if (objects.empty())
        {
            return Result<void>::success();
        }
        const auto bytes = std::as_bytes(std::span{objects});
        if (!a_upload || a_upload->buffer_size() < bytes.size())
        {
            auto replacement = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {bytes.size(), GpuMemoryUsage::Upload}, L"CueEngine Translucent Object Upload");
            if (!replacement.has_value())
            {
                return Result<void>::failure(*replacement.try_error());
            }
            a_upload = replacement.take_value();
        }
        return a_upload->write(0, bytes);
    }

    /// @brief 公開済み Material 世代が選ぶ描画キューを参照する
    [[nodiscard]] static bool is_translucent(const MeshFrame &a_frame, std::uint32_t a_material) noexcept
    {
        return a_frame.materials->values[a_material].alphaMode ==
            static_cast<std::uint32_t>(MaterialAlphaMode::Translucent);
    }

    /// @brief 静的描画と骨格描画で同一の VB 原点を選び、Index は Page 全体を使う
    static Result<void> bind_geometry(ID3D12GraphicsCommandList &a_list, const MeshDrawRange &a_range)
    {
        std::array<D3D12_VERTEX_BUFFER_VIEW, 3> vertices{};
        for (std::size_t stream = 0; stream < vertices.size(); ++stream)
        {
            const auto &source = a_range.vertices[stream];
            auto *buffer = dynamic_cast<dx12::DX12GpuResource *>(source.resource);
            const auto offset = static_cast<std::uint64_t>(a_range.baseVertex) * source.stride;
            if (!buffer || offset >= source.byteSize)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Scene.DirectMesh.vertices"});
            }
            vertices[stream] = {buffer->resource()->GetGPUVirtualAddress() + offset,
                                source.byteSize - static_cast<std::uint32_t>(offset), source.stride};
        }
        auto *indexBuffer = dynamic_cast<dx12::DX12GpuResource *>(a_range.indices.resource);
        if (!indexBuffer)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Scene.DirectMesh.indices"});
        }
        const D3D12_INDEX_BUFFER_VIEW indices{indexBuffer->resource()->GetGPUVirtualAddress(), a_range.indices.byteSize,
            a_range.indexFormat == MeshIndexFormat::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
        a_list.IASetVertexBuffers(0, static_cast<UINT>(vertices.size()), vertices.data());
        a_list.IASetIndexBuffer(&indices);
        return Result<void>::success();
    }

    /// @brief Lighting と Material を共有し、Native で使う Texture 世代を GPU 枠に固定する
    void bind_materials(ID3D12GraphicsCommandList &a_list, const MeshFrame &a_frame) const
    {
        const auto &materials = *a_frame.materials;
        auto *heap = (a_frame.lighting.flags & k_shadowEnabledMask) != 0 || a_frame.specularIbl[2] > 0.0f
            ? a_frame.shadowTextureHeap.Get() : materials.textures->heap.Get();
        ID3D12DescriptorHeap *heaps[]{heap};
        a_list.SetDescriptorHeaps(1, heaps);
        a_list.SetGraphicsRootShaderResourceView(2, materials.records->resource()->GetGPUVirtualAddress());
        a_list.SetGraphicsRootDescriptorTable(3, heap->GetGPUDescriptorHandleForHeapStart());
        const auto stride = m_graph->scene->resources->device.device()->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        bind_specular_environment(a_list, *heap, a_frame, 10, stride);
        a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }

    /// @brief 透明な区画だけを Depth Write を無効にした PSO で遠方から記録する
    Result<void> record_translucent(ID3D12GraphicsCommandList &a_list, const MeshFrame &a_frame,
                                    std::span<const SortedDraw> a_draws,
                                    const dx12::DX12GpuResource *a_staticUpload) const
    {
        bind_materials(a_list, a_frame);
        const MeshDrawRange *previous = nullptr;
        for (const auto &item : a_draws)
        {
            const auto *skin = item.isSkinned ? &a_frame.skinnedDraws[item.index] : nullptr;
            const auto *draw = item.isSkinned ? nullptr : &a_frame.translucentDraws[item.index];
            const auto *geometry = skin ? &a_frame.skinnedGeometries[skin->geometryIndex] : nullptr;
            const auto &range = skin ? geometry->mesh->draw_range() : a_frame.meshes[draw->meshIndex]->draw_range();
            if (previous != &range)
            {
                auto bound = bind_geometry(a_list, range);
                if (!bound.has_value())
                {
                    return bound;
                }
                previous = &range;
            }
            const auto upload = skin ? a_frame.skinnedUpload->resource()->GetGPUVirtualAddress()
                                     : a_staticUpload->resource()->GetGPUVirtualAddress();
            const auto objectOffset = skin ? skin->objectOffset + m_view * sizeof(SkinnedObjectRecord)
                                           : item.index * sizeof(SkinnedObjectRecord);
            const auto influences = skin ? geometry->asset->skin.influences->resource()->GetGPUVirtualAddress() : upload;
            a_list.SetGraphicsRootShaderResourceView(7, influences);
            a_list.SetGraphicsRootShaderResourceView(8, upload + (skin ? skin->paletteOffset : 0u));
            a_list.SetGraphicsRootShaderResourceView(9, upload + objectOffset);
            const std::array constants{skin ? skin->materialId : draw->materialId, skin ? 1u : 0u};
            a_list.SetGraphicsRoot32BitConstants(0, static_cast<UINT>(constants.size()), constants.data(), 0);
            const auto &indices = skin ? skin->indices : draw->indices;
            a_list.DrawIndexedInstanced(indices.indexCount, 1, indices.firstIndex, 0, 0);
        }
        return Result<void>::success();
    }

    /// @brief Page の位置を頂点 Buffer View へ吸収し、Vertex ID と重みの Index を揃える
    Result<void> record_draws(ID3D12GraphicsCommandList &a_list, const MeshFrame &a_frame) const
    {
        bind_materials(a_list, a_frame);
        const auto upload = a_frame.skinnedUpload->resource()->GetGPUVirtualAddress();
        std::optional<std::size_t> previousGeometry;
        for (const auto &draw : a_frame.skinnedDraws)
        {
            if (is_translucent(a_frame, draw.materialId))
            {
                continue;
            }
            if (previousGeometry != draw.geometryIndex)
            {
                const auto &geometry = a_frame.skinnedGeometries[draw.geometryIndex];
                auto bound = bind_geometry(a_list, geometry.mesh->draw_range());
                if (!bound.has_value())
                {
                    return bound;
                }
                auto *influences = geometry.asset->skin.influences->resource();
                a_list.SetGraphicsRootShaderResourceView(7, influences->GetGPUVirtualAddress());
                previousGeometry = draw.geometryIndex;
            }
            a_list.SetGraphicsRootShaderResourceView(8, upload + draw.paletteOffset);
            const std::array constants{draw.materialId, 0u};
            a_list.SetGraphicsRoot32BitConstants(0, static_cast<UINT>(constants.size()), constants.data(), 0);
            a_list.SetGraphicsRootShaderResourceView(
                9, upload + draw.objectOffset + m_view * sizeof(SkinnedObjectRecord));
            a_list.DrawIndexedInstanced(draw.indices.indexCount, 1, draw.indices.firstIndex, 0, 0);
        }
        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    bool m_isTranslucent;
    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_uploads;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_wireframe;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
};

/// @brief 可視 Primitive の Page と Material から、Deferred が読む GBuffer を作る
class MaterialResolvePass final : public FrameGraphPass
{
  public:
    /// @brief 可視 ID と GBuffer を同じ View の Pass 間で共有する
    MaterialResolvePass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief 可視描画と照明から Material 評価の GPU 時間を分ける
    const char *name() const noexcept override
    {
        return m_view == 0 ? "MaterialResolve" : "Secondary.MaterialResolve";
    }

    /// @brief 可視 ID の RTV 書き込みと同じ Queue で読む
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 可視 ID のある画素を評価する全画面 PSO を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::ShaderResource, ShaderVisibility::Pixel, 0},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 8},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 68},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, k_lightingDwordCount},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0, 4}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        root.isDirectResourceHeapIndexingEnabled = true;
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob(
            {"MaterialResolve.VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob(
            {"MaterialResolve.PS", "Hlsl/ModernVisibility.hlsl", "ps_resolve", ShaderStage::Pixel, "ps_6_6"});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = name();
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = k_gBufferFormat;
        pipeline.additionalRenderTargetFormats = {k_gBufferFormat};
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Visibility の書き込みと Deferred の読み込みの間に Resource Barrier を置く
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &targets = m_graph->targets[m_view];
        const auto &buffers = m_graph->buffers[m_view];
        const std::array reads = {targets.visibility, buffers[Transforms], buffers[Candidates], buffers[MeshRanges],
                                  buffers[LightingTransforms]};
        for (const auto handle : reads)
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        if (m_view != 0)
        {
            auto used = a_builder.use(m_graph->buffers[0][Candidates], FrameGraphAccess::Read,
                                      FrameGraphResourceState::PixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        for (const auto handle : targets.gBuffer)
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
            if (!used.has_value())
            {
                return used;
            }
        }
        return Result<void>::success();
    }

    /// @brief Fence 回収済みの枠だけを更新し、Classic と共通の GBuffer へ描画する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!m_graph->is_visible(m_view) || m_graph->scene->active->views.meshMode != SceneMeshMode::Modern)
        {
            return Result<void>::success();
        }
        const auto &targets = m_graph->targets[m_view];
        for (const auto handle : targets.gBuffer)
        {
            auto cleared = a_context.clear_render_target(handle, {});
            if (!cleared.has_value())
            {
                return cleared;
            }
        }
        const auto frameIndex = a_context.frame_index();
        const auto &frame = m_graph->frames[frameIndex];
        if (frame.candidateCounts[m_view] == 0)
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        auto *visibility = native ? native->resource(targets.visibility) : nullptr;
        if (!visibility)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MaterialResolve.visibility"});
        }
        auto &descriptors = m_descriptors[frameIndex];
        auto prepared = prepare_descriptors(descriptors, frame, *visibility);
        if (!prepared.has_value())
        {
            return prepared;
        }
        auto pipeline = native->set_graphics_pipeline(m_pipeline, *descriptors.heap.Get());
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto bound = native->set_render_targets(targets.gBuffer);
        if (!bound.has_value())
        {
            return bound;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        const auto &buffers = m_graph->buffers[m_view];
        const std::array reads = {buffers[Transforms], m_graph->candidate_buffer(frame, m_view), buffers[MeshRanges],
                                  buffers[LightingTransforms]};
        for (std::uint32_t index = 0; index < reads.size(); ++index)
        {
            auto result = a_context.bind_buffer_srv(reads[index], index);
            if (!result.has_value())
            {
                return result;
            }
        }
        auto materials = native->bind_external_graphics_srv(*frame.materials->records, 4);
        if (!materials.has_value())
        {
            return materials;
        }
        const auto lighting = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(frame.lighting);
        auto lightConstants = a_context.set_root_constants(5, lighting);
        if (!lightConstants.has_value())
        {
            return lightConstants;
        }
        const auto slot = frame.materials->textures->slotCount;
        const std::array viewportConstants = {std::bit_cast<std::uint32_t>(1.0f / float(a_context.width())),
                                              std::bit_cast<std::uint32_t>(1.0f / float(a_context.height())),
                                              slot, slot + 1u};
        auto constants = a_context.set_root_constants(6, viewportConstants);
        if (!constants.has_value())
        {
            return constants;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    struct ViewDescriptors final
    {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        std::weak_ptr<const dx12::DX12TextureTable> textures;
        std::uint32_t capacity = 0;
    };

    /// @brief 同じ Heap に Material の Slot と Page ごとの RAW SRV を並べる
    Result<void> prepare_descriptors(ViewDescriptors &a_descriptors, const MeshFrame &a_frame,
                                     ID3D12Resource &a_visibility)
    {
        const auto &textures = a_frame.materials->textures;
        const auto pageBase = textures->slotCount + 1u;
        if (a_frame.pages.size() >
            (D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2 - pageBase) / k_visibilityDescriptorsPerPage)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialResolve.descriptor_capacity"});
        }
        const auto count = pageBase + static_cast<std::uint32_t>(a_frame.pages.size()) * k_visibilityDescriptorsPerPage;
        auto &device = *m_graph->scene->resources->device.device();
        if (a_descriptors.capacity < count)
        {
            D3D12_DESCRIPTOR_HEAP_DESC desc{};
            desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            desc.NumDescriptors = count;
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
            const auto created = device.CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
            if (FAILED(created))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "MaterialResolve.descriptor_heap", created});
            }
            heap->SetName(L"CueEngine Material Resolve Descriptors");
            a_descriptors = {std::move(heap), {}, count};
        }
        auto handle = a_descriptors.heap->GetCPUDescriptorHandleForHeapStart();
        if (a_descriptors.textures.lock() != textures)
        {
            dx12::write_scene_texture_descriptors(device, *textures, handle);
            a_descriptors.textures = textures;
        }
        const auto stride = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        handle.ptr += SIZE_T{stride} * textures->slotCount;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32G32_UINT;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device.CreateShaderResourceView(&a_visibility, &view, handle);
        handle.ptr += stride;

        // Page は MeshFrame の Lease が GPU 完了まで保つので、IA と同じ資源へ RAW View を張れる
        D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        for (const auto &page : a_frame.pages)
        {
            const auto &draw = a_frame.meshes[page.meshLeaseIndex]->draw_range();
            const std::array resources = {draw.vertices[0].resource, draw.vertices[1].resource,
                                          draw.vertices[2].resource, draw.indices.resource};
            for (auto *resource : resources)
            {
                auto *buffer = dynamic_cast<dx12::DX12GpuResource *>(resource);
                if (!buffer || buffer->buffer_size() < 4 || buffer->buffer_size() / 4 > UINT_MAX)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "MaterialResolve.page_buffer"});
                }
                raw.Buffer.NumElements = static_cast<UINT>(buffer->buffer_size() / 4);
                device.CreateShaderResourceView(buffer->resource(), &raw, handle);
                handle.ptr += stride;
            }
        }
        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
    std::array<ViewDescriptors, k_maxFrames> m_descriptors;
};

/// @brief Geometry の出力を、Forward と同じライト一覧で View の色へ解決する
class DeferredLightingPass final : public FrameGraphPass
{
  public:
    /// @brief GBuffer とライトの借用を同じ View の Pass 群で共有する
    DeferredLightingPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief Geometry と後段の照明を GPU 計測で区別する
    const char *name() const noexcept override
    {
        return m_view == 0 ? "DeferredLighting" : "Secondary.DeferredLighting";
    }

    /// @brief GBuffer と同じ Graphics Queue で解決する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief GBuffer と照明一覧を読み、View の色へ書く全画面 PSO を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.texture_desc(m_graph->targets[m_view].color);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 4},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 5},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 6},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 69},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 70},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 71},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, k_lightingDwordCount},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 2, 0, k_deferredCameraDwordCount}};
        auto rootHandle = a_builder.create_root_signature(std::move(root));
        if (!rootHandle.has_value())
        {
            return Result<void>::failure(*rootHandle.try_error());
        }
        auto vertex = a_builder.create_shader_blob(
            {"DeferredLighting.VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob(
            {"DeferredLighting.PS", "Hlsl/StaticMesh.hlsl", "ps_deferred", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = name();
        pipeline.rootSignature = rootHandle.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = color.try_value()->format;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Geometry とライトの転送から、照明と後続の合成へ続く依存を宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &targets = m_graph->targets[m_view];
        const auto &clusters = m_graph->clusters[m_view];
        const std::array reads = {targets.gBuffer[0], targets.gBuffer[1], targets.depth,
                                  m_graph->buffers[m_view][Lights], clusters.ranges, clusters.indices};
        for (const auto handle : reads)
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        return a_builder.use(targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief Frame に固定された照明方式と Camera で可視 Pixel を解決する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(m_view);
        const auto frameIndex = a_context.frame_index();
        const auto &frame = m_graph->frames[frameIndex];
        if (!camera || m_graph->scene->active->views.lightingMode != SceneLightingMode::Deferred ||
            frame.candidateCounts[m_view] == 0)
        {
            return Result<void>::success();
        }

        const auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                          float(a_context.width()) / float(a_context.height()),
                                                          camera->nearClip, camera->farClip);
        if (!projection.has_value())
        {
            return Result<void>::failure(*projection.try_error());
        }
        // 深度の逆射影と View から World への変換を分け、Camera の平行移動を射影誤差に含めない
        const auto inverseBasis = inverse_view_basis(camera->view);
        if (!inverseBasis.has_value())
        {
            return Result<void>::failure(*inverseBasis.try_error());
        }
        const auto &translation = camera->view.values[3];
        const auto inverseView = math::translation_matrix(math::double3{-translation[0], -translation[1],
                                                                        -translation[2]}) * *inverseBasis.try_value();
        DeferredCameraConstants cameraConstants{};
        for (std::size_t row = 0; row < 4; ++row)
        {
            for (std::size_t column = 0; column < 4; ++column)
            {
                cameraConstants.inverseView[row * 4 + column] = static_cast<float>(inverseView.values[row][column]);
            }
        }
        const auto &perspective = projection.try_value()->values;
        cameraConstants.projection = {perspective[0][0], perspective[1][1], perspective[2][2], perspective[3][2]};

        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const auto &targets = m_graph->targets[m_view];
        auto target = a_context.set_render_target(targets.color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        const std::array textures = {targets.gBuffer[0], targets.gBuffer[1], targets.depth};
        for (std::uint32_t index = 0; index < textures.size(); ++index)
        {
            auto result = a_context.bind_texture2d(textures[index], index);
            if (!result.has_value())
            {
                return result;
            }
        }
        const auto &clusters = m_graph->clusters[m_view];
        const std::array lights = {m_graph->buffers[m_view][Lights], clusters.ranges, clusters.indices};
        for (std::uint32_t index = 0; index < lights.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(lights[index], 3 + index);
            if (!bound.has_value())
            {
                return bound;
            }
        }
        const auto lighting = lighting_for_view(frame, *camera, clusters.parameters[frameIndex]);
        const auto packedLighting = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(lighting);
        auto constants = a_context.set_root_constants(6, packedLighting);
        if (!constants.has_value())
        {
            return constants;
        }
        const auto packedCamera =
            std::bit_cast<std::array<std::uint32_t, k_deferredCameraDwordCount>>(cameraConstants);
        auto reconstructed = a_context.set_root_constants(7, packedCamera);
        if (!reconstructed.has_value())
        {
            return reconstructed;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
};

/// @brief 不透明描画後の未被覆 Pixel に、同じ Cubemap を各 Camera の向きから描く
class SceneSkyboxPass final : public FrameGraphPass
{
  public:
    /// @brief Scene / Game の描画枠を共有し、出力先だけを選ぶ
    SceneSkyboxPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief GPU 計測で各 View の背景描画を識別する
    const char *name() const noexcept override { return m_view == 0 ? "Scene.Skybox" : "Secondary.Skybox"; }

    /// @brief Cube の初回転送と参照を同じ Graphics Queue に提出する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 最遠 Depth だけを通す PSO と専用の Cubemap SRV を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        const auto color = a_builder.texture_desc(m_graph->targets[m_view].color);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_format = color.try_value()->format;
        RootSignatureDesc root;
        root.name = "Scene.Skybox.Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Pixel, 0, 0, k_constantCount},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 0, 1}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({"Skybox.VS", "Hlsl/Skybox.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob({"Skybox.PS", "Hlsl/Skybox.hlsl", "ps_main", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = "Scene.Skybox.Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        pipeline.isDepthEnabled = true;
        pipeline.isDepthWriteEnabled = false;
        pipeline.isDepthEqualAccepted = true;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief 不透明物体の後に背景色を更新し、粒子や UI が合成する前に公開する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &targets = m_graph->targets[m_view];
        auto color = a_builder.use(targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
        if (!color.has_value())
        {
            return color;
        }
        // D3D12 Context の DSV は DepthWrite 宣言を使う。PSO 側で Depth の更新を禁止する
        return a_builder.use(targets.depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite);
    }

    /// @brief 実際に提出された転送だけを次の Frame の参照先にする
    void on_frame_submitted(std::uint32_t a_frameIndex) noexcept override
    {
        const auto &frame = m_graph->frames[a_frameIndex];
        if (frame.skyboxUpload)
        {
            m_graph->submittedSkybox = frame.skybox;
        }
    }

    /// @brief Camera の位置を含めず、Pixel の視線と背景の回転から Cube を参照する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(m_view);
        if (!camera || !m_graph->scene->active->views.skybox)
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native || a_context.frame_index() >= m_graph->frames.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Skybox.context"});
        }
        const auto &views = m_graph->scene->active->views;
        const auto inverse = inverse_view_basis(camera->view);
        if (!inverse.has_value())
        {
            return Result<void>::failure(*inverse.try_error());
        }
        const auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
            float(a_context.width()) / float(a_context.height()), camera->nearClip, camera->farClip);
        if (!projection.has_value())
        {
            return Result<void>::failure(*projection.try_error());
        }
        const auto &p = projection.try_value()->values;
        std::array<float, k_constantCount> constants{};
        for (std::size_t row = 0; row < 3; ++row)
        {
            for (std::size_t column = 0; column < 3; ++column)
            {
                constants[row * 4 + column] = static_cast<float>(inverse.try_value()->values[row][column]);
            }
        }
        constants[12] = 1.0f / p[0][0];
        constants[13] = 1.0f / p[1][1];
        constants[14] = std::cos(views.skyboxRotationRadians);
        constants[15] = std::sin(views.skyboxRotationRadians);
        constants[16] = views.skyboxIntensity;
        constants[17] = views.hasPrefilteredSkybox ? 1.0f : 0.0f;

        auto &frame = m_graph->frames[a_context.frame_index()];
        auto prepared = prepare_skybox(*m_graph, *native, frame, views.skybox);
        if (!prepared.has_value() || !frame.skybox)
        {
            return prepared;
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const auto &targets = m_graph->targets[m_view];
        auto target = a_context.set_render_targets(targets.color, targets.depth);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        auto bound = a_context.set_root_constants(0, std::bit_cast<std::array<std::uint32_t, k_constantCount>>(constants));
        if (!bound.has_value())
        {
            return bound;
        }
        return native->record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            ID3D12DescriptorHeap *heaps[]{frame.skybox->heap.Get()};
            a_list.SetDescriptorHeaps(1, heaps);
            a_list.SetGraphicsRootDescriptorTable(1, frame.skybox->heap->GetGPUDescriptorHandleForHeapStart());
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            a_list.DrawInstanced(3, 1, 0, 0);
            return Result<void>::success();
        });
    }

  private:
    static constexpr std::uint32_t k_constantCount = 18;
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
    PipelineStateHandle m_pipeline;
};

/// @brief 一回再生の経過時間から粒子の位置と生存率を GPU Buffer へ再構成する
class SceneParticleComputePass final : public FrameGraphPass
{
  public:
    /// @brief Scene/Game 用の共有列と独立 Preview 用の列を区別する
    SceneParticleComputePass(std::shared_ptr<ParticleGraph> a_graph, bool a_preview)
        : m_graph(std::move(a_graph)), m_preview(a_preview)
    {
    }

    /// @brief GPU 計測で入力系列を識別する
    const char *name() const noexcept override
    {
        return m_preview ? "EffectPreview.Compute" : "Scene.Particles.Compute";
    }

    /// @brief 後続 Graphics と同じ Queue で順序付ける
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Frame Slot ごとの Default Buffer と Compute PSO を生成する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto buffer = a_builder.create_transient_buffer(std::string(name()) + ".States",
            {std::uint64_t{k_maxEffectParticles} * k_effectParticleStride, GpuMemoryUsage::Default, true}, false);
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        m_graph->particles[m_preview ? 1 : 0] = buffer.take_value();
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, k_effectComputeConstants},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 0}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob(
            {std::string(name()) + ".CS", "Hlsl/SceneParticles.hlsl", "cs_particles", ShaderStage::Compute});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief Draw の SRV 遷移まで粒子列の UAV 書込を宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_graph->particles[m_preview ? 1 : 0], FrameGraphAccess::Write,
                             FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief Emitter 単位に Root Constants を渡し、個々の粒子値は Shader で求める
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &active = *m_graph->scene->scene->active;
        m_graph->materials[a_context.frame_index()] = active.materials;
        const auto emitters = effect_emitters(*m_graph, m_preview);
        if (emitters.empty() || (m_preview && !effect_camera(*m_graph, k_effectPreviewIndex)))
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto buffer = a_context.bind_buffer_uav(m_graph->particles[m_preview ? 1 : 0], 1);
        if (!buffer.has_value())
        {
            return buffer;
        }
        std::uint32_t first = 0;
        for (const auto &emitter : emitters)
        {
            std::uint32_t texture = 0;
            if (emitter.textureAssetId)
            {
                const auto id = active.materials->ids.find(*emitter.textureAssetId)->second;
                texture = active.materials->values[id].textureIndex;
            }
            const auto &playback = emitter.playback;
            double age = double(emitter.ageSeconds) - playback.startDelay;
            std::uint32_t birthsPerPattern = 0;
            std::uint32_t availableBirths = 0;
            std::uint32_t newestSequence = 0;
            if (age >= 0.0 && playback.emissionRate != 0)
            {
                // Loop でも放出時刻を再生開始から数え、秒間放出数に合わない周期境界で追加発生させない
                birthsPerPattern = effect_emission_count(playback);
                const double rate = playback.emissionRate;
                const double elapsedBirths = age * rate;
                const double latest = std::floor(elapsedBirths);
                const double newest = playback.isLooping ? latest :
                    (std::min)(latest, double(birthsPerPattern - 1));
                availableBirths = static_cast<std::uint32_t>((std::min)(newest + 1.0, double(emitter.count)));
                newestSequence = static_cast<std::uint32_t>(
                    playback.isLooping ? std::fmod(newest, double(birthsPerPattern)) : newest);
                // 個々の粒子の経過時間は GPU が放出間隔を使って復元する
                age = (elapsedBirths - newest) / rate;
            }
            else if (playback.isLooping && age >= playback.emissionDuration)
            {
                age = std::fmod(age, double(playback.emissionDuration));
            }
            const auto word = [](float a_value) { return std::bit_cast<std::uint32_t>(a_value); };
            const std::array<std::uint32_t, k_effectComputeConstants> values{
                word(emitter.origin.x), word(emitter.origin.y), word(emitter.origin.z), word(static_cast<float>(age)),
                word(emitter.direction.x), word(emitter.direction.y), word(emitter.direction.z),
                word(emitter.lifetimeSeconds), word(emitter.speed), word(emitter.size), emitter.count, emitter.seed,
                word(emitter.color[0]), word(emitter.color[1]), word(emitter.color[2]), word(emitter.color[3]),
                first, texture, playback.emissionRate, birthsPerPattern, availableBirths, newestSequence,
                static_cast<std::uint32_t>(emitter.blendMode), static_cast<std::uint32_t>(emitter.renderMode),
                word(emitter.motion.drag), word(emitter.motion.noise), word(emitter.motion.attractor), 0u};
            auto constants = a_context.set_root_constants(0, values);
            if (!constants.has_value())
            {
                return constants;
            }
            if (emitter.count != 0)
            {
                auto dispatched = a_context.dispatch((emitter.count + 63) / 64, 1, 1);
                if (!dispatched.has_value())
                {
                    return dispatched;
                }
            }
            first += emitter.count;
        }
        return Result<void>::success();
    }

  private:
    std::shared_ptr<ParticleGraph> m_graph;
    bool m_preview;
    PipelineStateHandle m_pipeline;
};

/// @brief 粒子の状態を共有したまま、各 Camera からの奥行き順で粒子 Index を作る
class SceneParticleSortPass final : public FrameGraphPass
{
  public:
    /// @brief Scene、Game、Effect Preview のいずれかに整列結果を渡す
    SceneParticleSortPass(std::shared_ptr<ParticleGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief 描画先ごとに Compute の所要時間を確認できるよう計測名を分ける
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.Particles.Sort" :
               m_view == 1 ? "Secondary.Particles.Sort" : "EffectPreview.Sort";
    }

    /// @brief 粒子を生成・描画する Graphics Queue 内で整列する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief View 専用の Index Buffer と整列用 Compute PSO を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto order = a_builder.create_transient_buffer(std::string(name()) + ".Order",
            {std::bit_ceil(k_maxEffectParticles) * k_effectOrderEntryBytes, GpuMemoryUsage::Default, true}, false);
        if (!order.has_value())
        {
            return Result<void>::failure(*order.try_error());
        }
        m_graph->order[m_view] = order.take_value();

        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 4, 0, k_effectOrderConstants},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 0},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 1}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob(
            {std::string(name()) + ".CS", "Hlsl/SceneParticles.hlsl", "cs_particle_order", ShaderStage::Compute});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief Simulation から粒子を読み、Draw が整列結果を読むまで UAV を書き込む
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto particles = a_builder.use(m_graph->particles[m_view == k_effectPreviewIndex ? 1 : 0],
            FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
        if (!particles.has_value())
        {
            return particles;
        }
        return a_builder.use(m_graph->order[m_view], FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief 画面に出る View の粒子順を、GPU 内のブロック整列と段階的なマージで求める
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const bool isPreview = m_view == k_effectPreviewIndex;
        if (!isPreview && !m_graph->scene->is_visible(m_view))
        {
            return Result<void>::success();
        }
        const auto *camera = effect_camera(*m_graph, m_view);
        const auto emitters = effect_emitters(*m_graph, isPreview);
        const auto count = effect_particle_count(emitters);
        if (!camera || !effect_requires_depth_sort(emitters, count))
        {
            return Result<void>::success();
        }

        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto particles = a_context.bind_buffer_srv(m_graph->particles[isPreview ? 1 : 0], 1);
        if (!particles.has_value())
        {
            return particles;
        }
        const auto orderHandle = m_graph->order[m_view];
        auto order = a_context.bind_buffer_uav(orderHandle, 2);
        if (!order.has_value())
        {
            return order;
        }

        const auto paddedCount = std::bit_ceil(count);
        const auto groups = (paddedCount + k_effectOrderGroupSize - 1) / k_effectOrderGroupSize;
        const auto view = std::bit_cast<std::array<std::uint32_t, 16>>(pack_scene_matrix(camera->view));
        std::array<std::uint32_t, k_effectOrderConstants> values{};
        std::ranges::copy(view, values.begin());
        values[16] = count;
        values[17] = paddedCount;
        const auto dispatch_sort = [&](std::uint32_t a_width, std::uint32_t a_stride)
        {
            values[18] = a_width;
            values[19] = a_stride;
            auto constants = a_context.set_root_constants(0, values);
            if (!constants.has_value())
            {
                return constants;
            }
            return a_context.dispatch(groups, 1, 1);
        };
        auto dispatched = dispatch_sort(0, 0);
        if (!dispatched.has_value())
        {
            return dispatched;
        }

        // Group をまたぐマージだけを Dispatch で分け、同一 Group 内の残りは Shader の共有メモリで処理する
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = native.resource(orderHandle);
        for (std::uint32_t width = 2 * k_effectOrderGroupSize; width <= paddedCount; width *= 2)
        {
            for (std::uint32_t stride = width / 2; stride >= k_effectOrderGroupSize; stride /= 2)
            {
                native.command_list().ResourceBarrier(1, &barrier);
                dispatched = dispatch_sort(width, stride);
                if (!dispatched.has_value())
                {
                    return dispatched;
                }
            }
            native.command_list().ResourceBarrier(1, &barrier);
            dispatched = dispatch_sort(width, 0);
            if (!dispatched.has_value())
            {
                return dispatched;
            }
        }
        return Result<void>::success();
    }

  private:
    std::shared_ptr<ParticleGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
};

/// @brief GPU 粒子列を各 Camera に向く Quad として線形 FP16 Target へ合成する
class SceneParticleDrawPass final : public FrameGraphPass
{
  public:
    /// @brief 0/1 は Scene/Game、2 は独立 Effect Preview を表す
    SceneParticleDrawPass(std::shared_ptr<ParticleGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief 各描画先の GPU 計測名を返す
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.Particles.Draw" :
               m_view == 1 ? "Secondary.Particles.Draw" : "EffectPreview.Draw";
    }

    /// @brief Scene Depth と同じ Graphics Queue で粒子を描く
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 線形合成用 Target と Premultiplied Alpha の Billboard PSO を生成する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.texture_desc(m_graph->scene->targets[0].color);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        if (m_view == k_effectPreviewIndex)
        {
            auto preview = *color.try_value();
            preview.isRenderTarget = true;
            preview.isShaderReadable = true;
            auto output = a_builder.create_transient_texture2d("EffectPreviewColor", preview);
            if (!output.has_value())
            {
                return Result<void>::failure(*output.try_error());
            }
            m_graph->previewColor = output.take_value();
        }
        GpuTexture2DDesc accumulation;
        accumulation.width = color.try_value()->width;
        accumulation.height = color.try_value()->height;
        accumulation.format = GpuTextureFormat::Rgba16Float;
        accumulation.isRenderTarget = true;
        accumulation.isShaderReadable = true;
        accumulation.clearColor = {0, 0, 0, 0};
        auto target = a_builder.create_transient_texture2d(std::string(name()) + ".Linear", accumulation);
        if (!target.has_value())
        {
            return Result<void>::failure(*target.try_error());
        }
        m_graph->accumulation[m_view] = target.take_value();
        const auto textureSlots = m_graph->scene->scene->texturePool.slot_count();
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 1, 0, k_effectDrawConstants},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 3}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob(
            {std::string(name()) + ".VS", "Hlsl/SceneParticles.hlsl", "vs_particles", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        ShaderCompileDesc pixelDesc{std::string(name()) + ".PS", "Hlsl/SceneParticles.hlsl",
                                    "ps_particles", ShaderStage::Pixel};
        if (textureSlots != dx12::k_sceneTextureCount)
        {
            pixelDesc.defines.push_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(textureSlots));
        }
        auto pixel = a_builder.create_shader_blob(std::move(pixelDesc));
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = accumulation.format;
        pipeline.isPremultipliedAlphaBlendEnabled = true;
        pipeline.isDepthEnabled = m_view != k_effectPreviewIndex;
        pipeline.isDepthWriteEnabled = false;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Compute 書込と Scene Depth の後に線形 Target を初期化して描画する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto states = a_builder.use(m_graph->particles[m_view == k_effectPreviewIndex ? 1 : 0],
            FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
        if (!states.has_value())
        {
            return states;
        }
        auto order = a_builder.use(m_graph->order[m_view], FrameGraphAccess::Read,
                                   FrameGraphResourceState::NonPixelShaderRead);
        if (!order.has_value())
        {
            return order;
        }
        auto color = a_builder.use(m_graph->accumulation[m_view], FrameGraphAccess::Write,
                                   FrameGraphResourceState::RenderTarget);
        if (!color.has_value() || m_view == k_effectPreviewIndex)
        {
            return color;
        }
        return a_builder.use(m_graph->scene->targets[m_view].depth, FrameGraphAccess::Write,
                             FrameGraphResourceState::DepthWrite);
    }

    /// @brief 不透明 Mesh の深度を読みながら、全 View で同じ粒子を Instance 描画する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const bool isPreview = m_view == k_effectPreviewIndex;
        if (!isPreview && !m_graph->scene->is_visible(m_view))
        {
            return Result<void>::success();
        }
        const auto emitters = effect_emitters(*m_graph, isPreview);
        if (!isPreview && emitters.empty())
        {
            return Result<void>::success();
        }
        const auto *camera = effect_camera(*m_graph, m_view);
        if (isPreview && !camera)
        {
            return Result<void>::success();
        }
        auto cleared = a_context.clear_render_target(m_graph->accumulation[m_view], {0, 0, 0, 0});
        if (!cleared.has_value())
        {
            return cleared;
        }
        const auto count = effect_particle_count(emitters);
        if (!camera || count == 0)
        {
            return Result<void>::success();
        }
        // Sprite と直線 Trail だけなら従来の 2 Triangle で打ち切る
        const auto vertexCount = std::ranges::any_of(emitters, [](const RenderEffectEmitter &a_emitter)
        {
            return a_emitter.renderMode == EffectRenderMode::Mesh || a_emitter.renderMode == EffectRenderMode::Ribbon;
        }) ? 12u : 6u;
        auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
            float(a_context.width()) / float(a_context.height()), camera->nearClip, camera->farClip);
        if (!projection.has_value())
        {
            return Result<void>::failure(*projection.try_error());
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const auto target = m_graph->accumulation[m_view];
        auto bound = isPreview ? a_context.set_render_target(target) :
            a_context.set_render_targets(target, m_graph->scene->targets[m_view].depth);
        if (!bound.has_value())
        {
            return bound;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        const auto view = std::bit_cast<std::array<std::uint32_t, 16>>(pack_scene_matrix(camera->view));
        const auto projected = std::bit_cast<std::array<std::uint32_t, 16>>(pack_scene_matrix(*projection.try_value()));
        std::array<std::uint32_t, k_effectDrawConstants> values{};
        std::ranges::copy(view, values.begin());
        std::ranges::copy(projected, values.begin() + 16);
        values[32] = effect_requires_depth_sort(emitters, count) ? 1u : 0u;
        auto constants = a_context.set_root_constants(0, values);
        if (!constants.has_value())
        {
            return constants;
        }
        auto states = a_context.bind_buffer_srv(m_graph->particles[isPreview ? 1 : 0], 1);
        if (!states.has_value())
        {
            return states;
        }
        // 加算合成だけの Frame も Root は設定し、Shader は元の粒子 Index を直接参照する
        auto order = a_context.bind_buffer_srv(m_graph->order[m_view], 3);
        if (!order.has_value())
        {
            return order;
        }
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        return native.record_external_graphics(GpuTextureFormat::Rgba16Float,
            [&](ID3D12GraphicsCommandList &a_list)
            {
                auto *heap = m_graph->materials[a_context.frame_index()]->textures->heap.Get();
                ID3D12DescriptorHeap *heaps[] = {heap};
                a_list.SetDescriptorHeaps(1, heaps);
                a_list.SetGraphicsRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
                a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                a_list.DrawInstanced(vertexCount, count, 0, 0);
                return Result<void>::success();
            });
    }

  private:
    std::shared_ptr<ParticleGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
};

/// @brief 既存の sRGB 表示色を別 Texture へ固定し、線形合成時の同時読み書きを避ける
class SceneParticleCopyPass final : public FrameGraphPass
{
  public:
    /// @brief Scene/Game の元色と Copy 先を対にする
    SceneParticleCopyPass(std::shared_ptr<ParticleGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief Copy の GPU 計測名を返す
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.Particles.CopyColor" : "Secondary.Particles.CopyColor";
    }

    /// @brief 描画後の Color と同じ Queue で Copy する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 後続 Fullscreen 合成が読む同形式の Texture を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto desc = a_builder.texture_desc(m_graph->scene->targets[m_view].color);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }
        auto copy = *desc.try_value();
        copy.isRenderTarget = false;
        copy.isShaderReadable = true;
        auto created = a_builder.create_transient_texture2d(std::string(name()) + ".Base", copy);
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_graph->baseColor[m_view] = created.take_value();
        return Result<void>::success();
    }

    /// @brief Mesh と Deferred の表示色が完成してから複写する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto source = a_builder.use(m_graph->scene->targets[m_view].color, FrameGraphAccess::Read,
                                    FrameGraphResourceState::CopySource);
        if (!source.has_value())
        {
            return source;
        }
        return a_builder.use(m_graph->baseColor[m_view], FrameGraphAccess::Write,
                             FrameGraphResourceState::CopyDestination);
    }

    /// @brief 粒子が存在する Frame だけ色を複写する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!effect_camera(*m_graph, m_view) || effect_emitters(*m_graph, false).empty())
        {
            return Result<void>::success();
        }
        return a_context.copy_texture2d(m_graph->scene->targets[m_view].color, m_graph->baseColor[m_view]);
    }

  private:
    std::shared_ptr<ParticleGraph> m_graph;
    std::size_t m_view;
};

/// @brief 表示色を線形へ戻し粒子光を足してから、Scene/Game/Preview の出力へ再符号化する
class SceneParticleCompositePass final : public FrameGraphPass
{
  public:
    /// @brief Effect Preview では独立 Camera と背景色だけを使用する
    SceneParticleCompositePass(std::shared_ptr<ParticleGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief Fullscreen 合成の GPU 計測名を返す
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.Particles.Composite" :
               m_view == 1 ? "Secondary.Particles.Composite" : "EffectPreview.Composite";
    }

    /// @brief Color の更新と Game UI を同じ Queue に順序付ける
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 既存表示色と線形蓄積を読む Fullscreen PSO を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        const auto output = m_view == k_effectPreviewIndex ? m_graph->previewColor :
            m_graph->scene->targets[m_view].color;
        auto format = a_builder.texture_desc(output);
        if (!format.has_value())
        {
            return Result<void>::failure(*format.try_error());
        }
        m_clearColor = format.try_value()->clearColor;
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 1},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 2},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 2, 0, 4},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0, 16}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({std::string(name()) + ".VS",
            "Hlsl/SceneParticles.hlsl", "vs_particle_compose", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob({std::string(name()) + ".PS",
            "Hlsl/SceneParticles.hlsl", "ps_particle_compose", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = format.try_value()->format;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Copy と粒子蓄積の完了後だけ元の View Color へ書く
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto accumulation = a_builder.use(m_graph->accumulation[m_view], FrameGraphAccess::Read,
                                           FrameGraphResourceState::PixelShaderRead);
        if (!accumulation.has_value())
        {
            return accumulation;
        }
        if (m_view != k_effectPreviewIndex)
        {
            auto base = a_builder.use(m_graph->baseColor[m_view], FrameGraphAccess::Read,
                                       FrameGraphResourceState::PixelShaderRead);
            if (!base.has_value())
            {
                return base;
            }
        }
        const auto output = m_view == k_effectPreviewIndex ? m_graph->previewColor :
            m_graph->scene->targets[m_view].color;
        return a_builder.use(output, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief Preview は空粒子でも背景色を初期化し、Scene/Game は色を変えない
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const bool isPreview = m_view == k_effectPreviewIndex;
        if (isPreview && !effect_camera(*m_graph, m_view))
        {
            return Result<void>::success();
        }
        if (!isPreview && (!effect_camera(*m_graph, m_view) || effect_emitters(*m_graph, false).empty()))
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const auto output = isPreview ? m_graph->previewColor : m_graph->scene->targets[m_view].color;
        if (isPreview)
        {
            auto initialized = a_context.clear_render_target(output, m_clearColor);
            if (!initialized.has_value())
            {
                return initialized;
            }
        }
        auto target = a_context.set_render_target(output);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        const auto base = isPreview ? m_graph->accumulation[m_view] : m_graph->baseColor[m_view];
        auto bound = a_context.bind_texture2d(base, 0);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = a_context.bind_texture2d(m_graph->accumulation[m_view], 1);
        if (!bound.has_value())
        {
            return bound;
        }
        const std::array compose = {isPreview ? 0u : 1u,
            std::bit_cast<std::uint32_t>(1.0f / float(a_context.width())),
            std::bit_cast<std::uint32_t>(1.0f / float(a_context.height())), 0u};
        auto constants = a_context.set_root_constants(2, compose);
        if (!constants.has_value())
        {
            return constants;
        }
        matrixRecord inverseMatrix = pack_scene_matrix(math::float4x4::identity());
        if (isPreview)
        {
            const auto &camera = *effect_camera(*m_graph, m_view);
            auto projection = math::perspective_rh_zo(camera.verticalFovRadians,
                float(a_context.width()) / float(a_context.height()), camera.nearClip, camera.farClip);
            if (!projection.has_value())
            {
                return Result<void>::failure(*projection.try_error());
            }
            auto inverse = math::inverse(camera.view * *projection.try_value());
            if (!inverse.has_value())
            {
                return Result<void>::failure(*inverse.try_error());
            }
            inverseMatrix = pack_scene_matrix(*inverse.try_value());
        }
        constants = a_context.set_root_constants(3,
            std::bit_cast<std::array<std::uint32_t, 16>>(inverseMatrix));
        if (!constants.has_value())
        {
            return constants;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    std::shared_ptr<ParticleGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
    std::array<float, 4> m_clearColor{};
};

/// @brief View Color の周辺だけを暗くする全画面 Pass
class SceneVignettePass final : public FrameGraphPass
{
  public:
    /// @brief Mesh と粒子が描いた View Color を同じ Graph から借用する
    SceneVignettePass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief GPU 計測で Scene と Game の処理を区別する
    const char *name() const noexcept override { return m_view == 0 ? "Scene.Vignette" : "Secondary.Vignette"; }

    /// @brief 直前の描画色へのアルファ合成を Graphics Queue に記録する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Texture と Depth を参照せず、描画先と同じ Format の PSO を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto desc = a_builder.texture_desc(m_graph->targets[m_view].color);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({std::string(name()) + ".VS",
            "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob({std::string(name()) + ".PS",
            "Hlsl/Vignette.hlsl", "ps_main", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = desc.try_value()->format;
        pipeline.isAlphaBlendEnabled = true;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief 同じ描画先への書込みで粒子合成の後、UI と Debug 表示の前に順序付ける
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_graph->targets[m_view].color, FrameGraphAccess::Write,
                             FrameGraphResourceState::RenderTarget);
    }

    /// @brief Frame の設定に従い、無効時は Draw を記録しない
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!m_graph->is_visible(m_view) || !m_graph->scene->active->views.isVignetteEnabled)
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_context.set_render_target(m_graph->targets[m_view].color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
};

constexpr std::string_view k_selectionMask = "SceneDebug.SelectionMask";

/// @brief Scene View 専用 Shader の依存と PSO を Graph に登録する
[[nodiscard]] Result<PipelineStateHandle> create_debug_pipeline(FrameGraphBuilder &a_builder,
                                                                GraphicsPipelineStateDesc a_pipeline,
                                                                RootSignatureDesc a_root, const char *a_vertex,
                                                                const char *a_pixel)
{
    using pipelineResult = Result<PipelineStateHandle>;
    a_root.name = a_pipeline.name + ".Root";
    auto root = a_builder.create_root_signature(std::move(a_root));
    if (!root.has_value())
    {
        return pipelineResult::failure(*root.try_error());
    }
    auto vertex = a_builder.create_shader_blob(
        {a_pipeline.name + ".VS", "Hlsl/SceneDebug.hlsl", a_vertex, ShaderStage::Vertex});
    if (!vertex.has_value())
    {
        return pipelineResult::failure(*vertex.try_error());
    }
    auto pixel = a_builder.create_shader_blob(
        {a_pipeline.name + ".PS", "Hlsl/SceneDebug.hlsl", a_pixel, ShaderStage::Pixel});
    if (!pixel.has_value())
    {
        return pipelineResult::failure(*pixel.try_error());
    }
    a_pipeline.rootSignature = root.take_value();
    a_pipeline.vertexShader = vertex.take_value();
    a_pipeline.pixelShader = pixel.take_value();
    return a_builder.create_graphics_pipeline(std::move(a_pipeline));
}

/// @brief Debug 対応の Scene View だけに当該 Frame の影の深度を表示する
class SceneShadowAtlasPreviewPass final : public FrameGraphPass
{
  public:
    /// @brief 影 Pass が作った Atlas と Scene View Color を同じ Graph から借りる
    explicit SceneShadowAtlasPreviewPass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph))
    {
    }

    /// @brief GPU Capture で照明本体と表示を区別する
    const char *name() const noexcept override { return "SceneDebug.ShadowAtlas"; }

    /// @brief Scene の色へ Preview を合成する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 深度 SRV と Scene View の形式だけに依存する PSO を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture("FinalColorTexture");
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        auto desc = a_builder.texture_desc(m_color);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }
        RootSignatureDesc root;
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 2},
                           {RootParameterType::Constants, ShaderVisibility::Vertex, 2, 0, 4}};
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = name();
        pipeline.renderTargetFormat = desc.try_value()->format;
        auto created = create_debug_pipeline(a_builder, std::move(pipeline), std::move(root),
                                              "vs_shadow_atlas", "ps_shadow_atlas");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Atlas を書いた影 Pass の後に同じ深度を SRV として読む
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto depth = a_builder.use(m_graph->shadowAtlas, FrameGraphAccess::Read,
                                   FrameGraphResourceState::PixelShaderRead);
        if (!depth.has_value())
        {
            return depth;
        }
        return a_builder.use(m_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief 未初期化の深度を避け、有効な影のある Frame だけ右下に小さく描く
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!m_graph->is_visible(0) || !m_graph->scene->active->views.showShadowAtlas ||
            (m_graph->frames[a_context.frame_index()].lighting.flags & k_shadowEnabledMask) == 0)
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_context.set_render_target(m_color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        auto texture = a_context.bind_texture2d(m_graph->shadowAtlas, 0);
        if (!texture.has_value())
        {
            return texture;
        }
        constexpr auto atlasAspect = float(k_shadowAtlasWidth) / float(k_shadowTileSize + k_pointShadowTileSize);
        const auto aspect = float(a_context.width()) / float(a_context.height());
        const auto size = (std::min)(0.60f, 0.60f * atlasAspect / aspect);
        const auto height = size * aspect / atlasAspect;
        const std::array rect{0.96f - size, -0.96f + height, size, height};
        auto placed = a_context.set_root_constants(1, std::bit_cast<std::array<std::uint32_t, 4>>(rect));
        if (!placed.has_value())
        {
            return placed;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    FrameGraphResourceHandle m_color;
    PipelineStateHandle m_pipeline;
};

/// @brief 同じ Scene Depth を使い、深度の読み取りだけを行う Pass の設定を作る
[[nodiscard]] GraphicsPipelineStateDesc scene_debug_depth_pipeline(const char *a_name, GpuTextureFormat a_format)
{
    GraphicsPipelineStateDesc pipeline;
    pipeline.name = a_name;
    pipeline.renderTargetFormat = a_format;
    pipeline.isDepthEnabled = true;
    pipeline.isDepthWriteEnabled = false;
    pipeline.isDepthEqualAccepted = true;
    return pipeline;
}

/// @brief Graph の DSV は書込用を共有するが、各 Debug PSO は Depth Write Mask を無効にする
[[nodiscard]] Result<void> describe_debug_depth(FrameGraphBuilder &a_builder, FrameGraphResourceHandle a_color,
                                               FrameGraphResourceHandle a_depth)
{
    auto color = a_builder.use(a_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    if (!color.has_value())
    {
        return color;
    }
    return a_builder.use(a_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite);
}

/// @brief 同じ Scene View の深度と寸法を使って Debug 描画を設定する
[[nodiscard]] Result<void> bind_debug_depth(FrameGraphContext &a_context, PipelineStateHandle a_pipeline,
                                           FrameGraphResourceHandle a_color, FrameGraphResourceHandle a_depth)
{
    auto pipeline = a_context.set_graphics_pipeline(a_pipeline);
    if (!pipeline.has_value())
    {
        return pipeline;
    }
    auto targets = a_context.set_render_targets(a_color, a_depth);
    if (!targets.has_value())
    {
        return targets;
    }
    return a_context.set_viewport_scissor(a_context.width(), a_context.height());
}

/// @brief 可視な選択 Mesh を同じ Scene Depth で Mask に記録する
class SceneSelectionMaskPass final : public FrameGraphPass
{
  public:
    /// @brief 対象 Mesh は通常描画と同じ GPU 枠の Lease を借用する
    explicit SceneSelectionMaskPass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph))
    {
    }
    /// @brief GPU Capture に輪郭用 Mask を識別できる名前を出す
    const char *name() const noexcept override { return "SceneDebug.SelectionMask"; }
    /// @brief Scene Depth を使うため Graphics Queue で記録する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Scene View と同じ寸法の単一チャンネル Mask を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto depth = a_builder.get_texture("SceneDepth");
        if (!depth.has_value())
        {
            return Result<void>::failure(*depth.try_error());
        }
        m_depth = depth.take_value();
        auto depthDesc = a_builder.texture_desc(m_depth);
        if (!depthDesc.has_value())
        {
            return Result<void>::failure(*depthDesc.try_error());
        }
        GpuTexture2DDesc mask;
        mask.width = depthDesc.try_value()->width;
        mask.height = depthDesc.try_value()->height;
        mask.format = GpuTextureFormat::R32Float;
        mask.isRenderTarget = true;
        mask.isShaderReadable = true;
        mask.clearColor = k_clear;
        auto target = a_builder.create_transient_texture2d(std::string{k_selectionMask}, mask);
        if (!target.has_value())
        {
            return Result<void>::failure(*target.try_error());
        }
        m_mask = target.take_value();

        RootSignatureDesc root;
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 16},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, 4},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, 1}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto pipeline = scene_debug_depth_pipeline(name(), mask.format);
        pipeline.cullMode = CullMode::Back;
        pipeline.isFrontCounterClockwise = true;
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3},
                                  {"TEXCOORD", 0, 2, 0, VertexElementFormat::Float2}};
        auto created = create_debug_pipeline(a_builder, std::move(pipeline), std::move(root), "vs_mask", "ps_mask");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Mask と Scene Depth の順序と State を Graph に宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return describe_debug_depth(a_builder, m_mask, m_depth);
    }

    /// @brief 全 Section が覆う選択 Mesh の Index 列を一度に描画する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        if (!frame.selected)
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        const auto &selected = *frame.selected;
        const auto &range = frame.meshes[selected.leaseIndex]->draw_range();
        const auto &position = range.vertices[0];
        const auto &uv = range.vertices[2];
        auto *positions = dynamic_cast<dx12::DX12GpuResource *>(position.resource);
        auto *uvs = dynamic_cast<dx12::DX12GpuResource *>(uv.resource);
        auto *indices = dynamic_cast<dx12::DX12GpuResource *>(range.indices.resource);
        if (!native || !positions || !uvs || !indices)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneDebug.mask_context"});
        }
        auto cleared = a_context.clear_render_target(m_mask, k_clear);
        if (!cleared.has_value())
        {
            return cleared;
        }
        auto bound = bind_debug_depth(a_context, m_pipeline, m_mask, m_depth);
        if (!bound.has_value())
        {
            return bound;
        }
        return native->record_external_graphics(GpuTextureFormat::R32Float, [&](ID3D12GraphicsCommandList &a_list)
        {
            const D3D12_VERTEX_BUFFER_VIEW vertexView{positions->resource()->GetGPUVirtualAddress(),
                                                      position.byteSize, position.stride};
            const D3D12_VERTEX_BUFFER_VIEW uvView{uvs->resource()->GetGPUVirtualAddress(), uv.byteSize, uv.stride};
            const D3D12_INDEX_BUFFER_VIEW indexView{
                indices->resource()->GetGPUVirtualAddress(), range.indices.byteSize,
                range.indexFormat == MeshIndexFormat::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
            a_list.SetGraphicsRoot32BitConstants(0, 16, selected.worldViewProjection.data(), 0);
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            a_list.IASetVertexBuffers(0, 1, &vertexView);
            a_list.IASetVertexBuffers(2, 1, &uvView);
            a_list.IASetIndexBuffer(&indexView);
            auto *heap = frame.materials->textures->heap.Get();
            ID3D12DescriptorHeap *heaps[] = {heap};
            a_list.SetDescriptorHeaps(1, heaps);
            const auto first = heap->GetGPUDescriptorHandleForHeapStart();
            const auto increment = m_graph->scene->resources->device.device()->
                GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (const auto &draw : selected.draws)
            {
                const auto &material = frame.materials->values[draw.materialId];
                const std::array alpha = {std::bit_cast<std::uint32_t>(draw.alphaFactor),
                                          std::bit_cast<std::uint32_t>(material.alphaCutoff), material.alphaMode,
                                          material.textureIndex};
                a_list.SetGraphicsRoot32BitConstants(1, static_cast<UINT>(alpha.size()), alpha.data(), 0);
                auto texture = first;
                texture.ptr += static_cast<UINT64>(material.textureIndex) * increment;
                a_list.SetGraphicsRootDescriptorTable(2, texture);
                a_list.DrawIndexedInstanced(draw.indices.indexCount, 1, draw.indices.firstIndex, range.baseVertex, 0);
            }
            return Result<void>::success();
        });
    }

  private:
    static constexpr std::array k_clear{0.0f, 0.0f, 0.0f, 0.0f};
    std::shared_ptr<MeshGraph> m_graph;
    FrameGraphResourceHandle m_depth;
    FrameGraphResourceHandle m_mask;
    PipelineStateHandle m_pipeline;
};

/// @brief 可視 Mask の輪郭だけを Scene View の既存色に重ねる
class SceneSelectionOutlinePass final : public FrameGraphPass
{
  public:
    /// @brief Mask の有効性判定を選択 Mesh の GPU 枠と共有する
    explicit SceneSelectionOutlinePass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph))
    {
    }
    /// @brief GPU Capture に輪郭の合成を識別できる名前を出す
    const char *name() const noexcept override { return "SceneDebug.SelectionOutline"; }
    /// @brief Scene View の色へ描画する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Mask と Scene View の色を参照する全画面 PSO を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture("FinalColorTexture");
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        auto mask = a_builder.get_texture(k_selectionMask);
        if (!mask.has_value())
        {
            return Result<void>::failure(*mask.try_error());
        }
        m_mask = mask.take_value();
        auto desc = a_builder.texture_desc(m_color);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }

        RootSignatureDesc root;
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 1}};
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = name();
        pipeline.renderTargetFormat = desc.try_value()->format;
        auto created = create_debug_pipeline(a_builder, std::move(pipeline), std::move(root), "vs_outline",
                                             "ps_outline");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Mask 書込みから Pixel Shader の読取りに必要な遷移を Graph に委譲する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto mask = a_builder.use(m_mask, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
        if (!mask.has_value())
        {
            return mask;
        }
        return a_builder.use(m_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief 同じ Frame に有効な選択 Mesh がある時だけ輪郭を重ねる
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!m_graph->frames[a_context.frame_index()].selected)
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_context.set_render_target(m_color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        auto texture = a_context.bind_texture2d(m_mask, 0);
        if (!texture.has_value())
        {
            return texture;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    FrameGraphResourceHandle m_color;
    FrameGraphResourceHandle m_mask;
    PipelineStateHandle m_pipeline;
};

/// @brief View に World の線または Editor の補助線を一括描画する
class SceneDebugLinesPass final : public FrameGraphPass
{
  public:
    /// @brief 指定 View の Camera と同じ Frame の線を所有 Snapshot から借用する
    explicit SceneDebugLinesPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view = 0, bool a_isDebug = true)
        : m_graph(std::move(a_graph)), m_view(a_view), m_isDebug(a_isDebug)
    {
    }
    /// @brief GPU Capture に Scene View の補助線を識別できる名前を出す
    const char *name() const noexcept override
    {
        return m_isDebug ? "SceneDebug.Lines" : (m_view == 0 ? "Scene.WorldLines" : "Secondary.WorldLines");
    }
    /// @brief Scene View の Mesh と同じ Graphics Queue で記録する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Scene View の既存 Color / Depth と線描画 PSO を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture(m_view == 0 ? "FinalColorTexture" : k_secondaryViewColor);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        auto depth = a_builder.get_texture(m_view == 0 ? "SceneDepth" : "SecondaryViewDepth");
        if (!depth.has_value())
        {
            return Result<void>::failure(*depth.try_error());
        }
        m_depth = depth.take_value();
        auto desc = a_builder.texture_desc(m_color);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }
        m_format = desc.try_value()->format;

        RootSignatureDesc root;
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 16},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0}};
        auto pipeline = scene_debug_depth_pipeline(name(), m_format);
        pipeline.topology = PrimitiveTopology::Line;
        pipeline.isAlphaBlendEnabled = true;
        pipeline.isLineAntialiasingEnabled = true;
        auto created = create_debug_pipeline(a_builder, pipeline, root, "vs_lines", "ps_lines");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        if (!m_isDebug)
        {
            return Result<void>::success();
        }
        // 関節は Mesh の内側にあるので、骨格だけは Scene の深度に遮られずに重ねる
        pipeline.name = "SceneDebug.Bones";
        pipeline.isDepthEnabled = false;
        auto bones = create_debug_pipeline(a_builder, std::move(pipeline), std::move(root), "vs_lines", "ps_lines");
        if (!bones.has_value())
        {
            return Result<void>::failure(*bones.try_error());
        }
        m_bonePipeline = bones.take_value();
        return Result<void>::success();
    }

    /// @brief Scene View の Color と Depth を同じ描画先として宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return describe_debug_depth(a_builder, m_color, m_depth);
    }

    /// @brief Scene のガイドに続いて同じ Camera で選択中の骨格を描く
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(m_view);
        if (!camera)
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        const auto frameIndex = a_context.frame_index();
        if (!native || frameIndex >= m_uploads.size() || frameIndex >= m_graph->frames.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneDebug.lines_context"});
        }
        const auto &active = *m_graph->scene->active;
        const auto &lines = m_isDebug ? active.views.debugLines : active.snapshot.lines;
        const auto bones = m_isDebug ? std::span<const RenderLine>{m_graph->frames[frameIndex].boneDebugLines}
                                     : std::span<const RenderLine>{};
        if (lines.empty() && bones.empty())
        {
            return Result<void>::success();
        }
        auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                  float(a_context.width()) / float(a_context.height()),
                                                  camera->nearClip, camera->farClip);
        if (!projection.has_value())
        {
            return Result<void>::failure(*projection.try_error());
        }
        const auto viewProjection = camera->view * *projection.try_value();
        if (!lines.empty())
        {
            auto drawn = draw_lines(*native, lines, viewProjection, m_uploads[frameIndex], m_pipeline, true);
            if (!drawn.has_value())
            {
                return drawn;
            }
        }
        if (!bones.empty())
        {
            return draw_lines(*native, bones, viewProjection, m_boneUploads[frameIndex], m_bonePipeline, false);
        }
        return Result<void>::success();
    }

  private:
    /// @brief Fence が完了した枠だけを書き換え、骨格用 Buffer は最初の表示で確保する
    Result<void> draw_lines(dx12::DX12FrameGraphContext &a_context, std::span<const SceneDebugLine> a_lines,
                            const math::float4x4 &a_viewProjection, std::unique_ptr<dx12::DX12GpuResource> &a_upload,
                            PipelineStateHandle a_pipeline, bool a_testsDepth)
    {
        if (!a_upload)
        {
            auto created = dx12::DX12GpuResource::create_buffer(
                *m_graph->scene->resources->device.device(),
                {(m_isDebug ? k_maxSceneDebugLines : k_maxRenderLines) * sizeof(SceneDebugLine), GpuMemoryUsage::Upload},
                m_isDebug ? (a_testsDepth ? L"CueEngine Scene Debug Lines" : L"CueEngine Scene Debug Bones")
                          : L"CueEngine Scene World Lines");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            a_upload = created.take_value();
        }
        auto written = a_upload->write(0, std::as_bytes(a_lines));
        if (!written.has_value())
        {
            return written;
        }
        auto pipeline = a_context.set_graphics_pipeline(a_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_testsDepth ? a_context.set_render_targets(m_color, m_depth)
                                   : a_context.set_render_target(m_color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        return a_context.record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            a_list.SetGraphicsRoot32BitConstants(0, 16, &a_viewProjection.values[0][0], 0);
            a_list.SetGraphicsRootShaderResourceView(1, a_upload->resource()->GetGPUVirtualAddress());
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
            a_list.DrawInstanced(static_cast<UINT>(a_lines.size() * 2), 1, 0, 0);
            return Result<void>::success();
        });
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    bool m_isDebug;
    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_uploads;
    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_boneUploads;
    FrameGraphResourceHandle m_color;
    FrameGraphResourceHandle m_depth;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_bonePipeline;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
};

class SceneRenderer final : public ISceneRenderer
{
  public:
    /// @brief Factory が準備した初期 Cube と Frame 転送状態を所有する
    explicit SceneRenderer(std::shared_ptr<SceneRendererState> a_state) : m_state(std::move(a_state))
    {
    }
    /// @brief Graph は呼出側で先に破棄し、未停止の Mesh を退役させる
    ~SceneRenderer() override
    {
        auto result = shutdown();
        if (!result.has_value())
            report_log_error("SceneRenderer.shutdown", *result.try_error(), LogLevel::Error);
    }
    /// @brief 生成時に照会した Device の機能をロックなしで返す
    bool supports_modern() const noexcept override
    {
        return m_state->supportsModern;
    }
    /// @brief 切替に必要な DX12 の機能を生成時に検証して保持する
    bool supports_mesh_shader() const noexcept override
    {
        return m_state->supportsMeshShader;
    }
    /// @brief Copy Fence 完了済みの世代を、これから公開する Frame にだけ使用する
    Result<void> set_materials(std::span<const SceneMaterialDesc> a_materials) override
    {
        return replace_assets(std::nullopt, a_materials);
    }
    /// @brief Material を保持して Project Mesh の世代だけ置き換える
    Result<void> set_meshes(std::span<const SceneMeshDesc> a_meshes) override
    {
        return replace_assets(a_meshes, std::nullopt);
    }
    /// @brief Mesh と Material を一つの公開境界で置き換える
    Result<void> set_assets(std::span<const SceneMeshDesc> a_meshes,
                            std::span<const SceneMaterialDesc> a_materials) override
    {
        return replace_assets(a_meshes, a_materials);
    }
    /// @brief LOD が必要になった世代だけを Worker で準備し、Fence 完了までは旧 Mesh を使う
    Result<bool> update_mesh_lods(bool a_enabled, JobSystem *a_jobs) override
    {
        using R = Result<bool>;
        if (!a_enabled)
        {
            discard_lod_update();
            m_lodChecked.reset();
            return R::success(true);
        }
        if (m_assetUpdate)
        {
            if (!m_assetUpdate->isLodOnly)
            {
                return R::success(false);
            }
            auto ready = poll_asset_update();
            if (!ready.has_value())
            {
                auto error = std::move(*ready.try_error());
                discard_lod_update();
                const std::lock_guard lock(m_state->mutex);
                // 同じ Asset で失敗を毎 Frame 繰り返さず、次の世代で再試行できるようにする
                m_lodChecked = m_state->meshAssets;
                return R::failure(std::move(error));
            }
            if (!*ready.try_value())
            {
                return R::success(false);
            }
            auto committed = commit_asset_update();
            if (!committed.has_value())
            {
                discard_lod_update();
                return R::failure(*committed.try_error());
            }
            const std::lock_guard lock(m_state->mutex);
            m_lodChecked = m_state->meshAssets;
            return R::success(true);
        }
        return begin_lod_update(a_jobs);
    }
    /// @brief 現在の Mesh と Material を共有し、変更分だけを次の公開候補として保持する
    Result<void> begin_asset_update(std::span<const SceneMeshDesc> a_meshes,
                                    std::span<const SceneMaterialDesc> a_materials, JobSystem *a_jobs) override
    {
        using R = Result<void>;
        discard_lod_update();
        std::shared_ptr<const sceneMeshSet> currentMeshes;
        std::shared_ptr<const dx12::SceneMaterialSet> currentMaterials;
        {
            const std::lock_guard lock(m_state->mutex);
            if (m_state->isStopped || m_assetUpdate || m_state->materialUpdate)
            {
                return R::failure({ErrorCategory::InvalidState, "SceneRenderer.begin_asset_update"});
            }
            currentMeshes = m_state->meshAssets;
            currentMaterials = m_state->materials;
        }
        // 前の候補から残った回収予約を、次の Texture 準備を開始する前に返却させる
        if (upload_usage().reservedBytes != 0)
        {
            return R::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
        }
        auto meshes = prepare_mesh_update(*m_state->meshes, *currentMeshes, a_meshes);
        if (!meshes.has_value())
        {
            return R::failure(std::move(*meshes.try_error()));
        }
        SceneAssetUpdate update;
        update.meshes = meshes.take_value();
        auto &device = *m_state->resources->device.device();
        if (a_jobs && a_jobs->worker_count() != 0)
        {
            try
            {
                update.jobs = a_jobs;
                // 現行 Table は不変値として借用する。Worker は Renderer や Backend の寿命に依存しない
                auto submitted = start_scene_preparation<dx12::SceneMaterialUpdate>(*a_jobs,
                    [deviceRef = Microsoft::WRL::ComPtr<ID3D12Device>(&device), texturePool = m_state->texturePool,
                     previous = std::move(currentMaterials),
                     definitions = std::vector<SceneMaterialDesc>(a_materials.begin(), a_materials.end()),
                     keepUnused = m_state->keepUnusedTextures, budget = m_state->uploadBudget](std::stop_token a_stop)
                    {
                        return dx12::prepare_scene_materials(*deviceRef.Get(), texturePool, previous,
                                                             definitions, keepUnused, a_stop, budget);
                    });
                if (!submitted.has_value())
                {
                    return R::failure(std::move(*submitted.try_error()));
                }
                update.materialPreparation.emplace(submitted.take_value());
            }
            catch (const std::bad_alloc &)
            {
                return R::failure({ErrorCategory::PlatformFailure, "SceneRenderer.prepare_materials.allocation"});
            }
        }
        else
        {
            auto prepared = dx12::prepare_scene_materials(device, m_state->texturePool, currentMaterials,
                                                          a_materials, m_state->keepUnusedTextures, {},
                                                          m_state->uploadBudget);
            if (!prepared.has_value())
            {
                return R::failure(std::move(*prepared.try_error()));
            }
            update.materials = prepared.take_value();
            auto submitted = submit_asset_materials(update.materials);
            if (!submitted.has_value())
            {
                return submitted;
            }
        }
        m_assetUpdate.emplace(std::move(update));
        return R::success();
    }
    /// @brief 完了済み転送を回収し、同時に次の Mesh 一件の CPU 準備を進める
    Result<bool> poll_asset_update() override
    {
        using R = Result<bool>;
        if (!m_assetUpdate)
        {
            return R::success(true);
        }
        auto &update = *m_assetUpdate;
        if (update.materialPreparation)
        {
            auto &preparation = *update.materialPreparation;
            auto finished = is_preparation_finished(*update.jobs, preparation.job);
            if (!finished.has_value() || !*finished.try_value())
            {
                return finished;
            }
            if (update.isCancelled)
            {
                m_assetUpdate.reset();
                return R::success(true);
            }
            // 終端状態の Job からだけ結果を取得し、予算超過などの元の診断を返す
            auto prepared = update.jobs->wait(preparation.job);
            if (!prepared.has_value())
            {
                m_assetUpdate.reset();
                return R::failure(std::move(*prepared.try_error()));
            }
            update.materials = std::move(*preparation.output);
            update.materialPreparation.reset();
            auto submitted = submit_asset_materials(update.materials);
            if (!submitted.has_value())
            {
                // 提出できなかった資源を、次回の poll で転送済みとして扱わない
                m_assetUpdate.reset();
                return R::failure(std::move(*submitted.try_error()));
            }
        }
        if (update.materials.completion)
        {
            auto status = update.materials.completion->completion_status();
            if (!status.has_value() || !*status.try_value())
            {
                return status;
            }
            auto retired = retire_asset_staging(update.materials, update.jobs);
            if (!retired.has_value() || !*retired.try_value())
            {
                return retired;
            }
            update.materials.completion.reset();
        }
        auto &meshes = update.meshes;
        bool isMeshCopyPending = false;
        if (meshes.nextUpload != 0)
        {
            const auto status = m_state->meshes->status(meshes.uploads[meshes.nextUpload - 1]->handle);
            if (!status.has_value())
            {
                return R::failure(*status.try_error());
            }
            isMeshCopyPending = *status.try_value() == MeshStatus::Uploading;
        }
        if (isMeshCopyPending && (update.isCancelled || update.meshPreparation || !update.jobs))
        {
            // 拒否された予算の再試行と新しい Copy の提出は、前の転送元を回収できるまで待つ
            return R::success(false);
        }
        if (update.meshPreparation)
        {
            auto &preparation = *update.meshPreparation;
            auto finished = is_preparation_finished(*update.jobs, preparation.job);
            if (!finished.has_value() || !*finished.try_value())
            {
                return finished;
            }
            if (update.isCancelled)
            {
                m_assetUpdate.reset();
                return R::success(true);
            }
            auto prepared = update.jobs->wait(preparation.job);
            if (!prepared.has_value())
            {
                if (prepared.try_error()->operation == dx12::k_sceneUploadBudgetBusy)
                {
                    // 転送元の回収が進み次第、同じ Mesh の準備をやり直す
                    update.meshPreparation.reset();
                    return R::success(false);
                }
                m_assetUpdate.reset();
                return R::failure(std::move(*prepared.try_error()));
            }
            auto mesh = std::move(*preparation.output);
            update.meshPreparation.reset();
            auto handle = m_state->meshes->upload_unpublished(std::move(mesh.upload));
            if (!handle.has_value())
            {
                m_assetUpdate.reset();
                return R::failure(std::move(*handle.try_error()));
            }
            auto &registered = *meshes.uploads[meshes.nextUpload++];
            registered.handle = handle.take_value();
            registered.bounds = mesh.bounds;
            registered.billboardRadius = mesh.billboardRadius;
            registered.lods = std::move(mesh.lods);
            registered.skin = std::move(mesh.skin);
            if (!update.isLodOnly)
            {
                registered.meshletBounds = std::move(mesh.meshletBounds);
                registered.meshlets = std::move(mesh.meshlets);
            }
            registered.lodPrepared = update.isLodOnly || !registered.lodLevels.empty();
            // 次の照会より先に Copy が完了する場合もあるため、提出した Frame で一件だけ先行する
            return queue_mesh_preparation(update);
        }
        if (update.isCancelled)
        {
            m_assetUpdate.reset();
            return R::success(true);
        }
        if (meshes.nextUpload < meshes.uploads.size())
        {
            if (update.jobs)
            {
                return queue_mesh_preparation(update);
            }
            auto &mesh = *meshes.uploads[meshes.nextUpload];
            auto prepared = prepare_scene_mesh(*m_state->resources->device.device(), *mesh.source, mesh.ranges,
                                               update.isLodOnly, m_state->supportsMeshShader, {}, m_state->uploadBudget,
                                               mesh.lodLevels);
            if (!prepared.has_value())
            {
                if (prepared.try_error()->operation == dx12::k_sceneUploadBudgetBusy)
                {
                    return R::success(false);
                }
                return R::failure(std::move(*prepared.try_error()));
            }
            auto upload = prepared.take_value();
            auto handle = m_state->meshes->upload_unpublished(std::move(upload.upload));
            if (!handle.has_value())
            {
                return R::failure(std::move(*handle.try_error()));
            }
            mesh.handle = handle.take_value();
            mesh.bounds = upload.bounds;
            mesh.billboardRadius = upload.billboardRadius;
            mesh.lods = std::move(upload.lods);
            mesh.skin = std::move(upload.skin);
            if (!update.isLodOnly)
            {
                mesh.meshletBounds = std::move(upload.meshletBounds);
                mesh.meshlets = std::move(upload.meshlets);
            }
            mesh.lodPrepared = update.isLodOnly || !mesh.lodLevels.empty();
            ++meshes.nextUpload;
            return R::success(false);
        }
        if (isMeshCopyPending)
        {
            return R::success(false);
        }
        update.isReady = true;
        return R::success(true);
    }
    /// @brief 両方の資源を同時に採用し、既存 Frame が借用している世代を残す
    Result<void> commit_asset_update() override
    {
        if (!m_assetUpdate || m_assetUpdate->isCancelled || !m_assetUpdate->isReady)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.commit_asset_update"});
        }
        m_state->meshes->publish_upload_pages();
        const std::lock_guard lock(m_state->mutex);
        m_state->texturePool.publish(m_assetUpdate->materials.materials->textures);
        m_state->materials = std::move(m_assetUpdate->materials.materials);
        m_state->meshAssets = std::move(m_assetUpdate->meshes.meshes);
        m_assetUpdate.reset();
        return Result<void>::success();
    }
    /// @brief 提出済みのうち GPU がまだ参照し得る資源だけを完了まで維持する
    void cancel_asset_update() noexcept override
    {
        if (m_assetUpdate)
        {
            // 準備中は停止を要求し、提出済みの Copy は Fence 完了まで保持する
            m_assetUpdate->isCancelled = true;
            m_assetUpdate->stop_preparation();
            auto &meshes = m_assetUpdate->meshes;
            meshes.meshes.reset();
            if (meshes.nextUpload == 0)
            {
                meshes.uploads.clear();
            }
            else
            {
                auto inFlight = std::move(meshes.uploads[meshes.nextUpload - 1]);
                meshes.uploads.clear();
                meshes.uploads.push_back(std::move(inFlight));
                meshes.nextUpload = 1;
            }
        }
    }
    /// @brief 旧世代を描画に残し、新しい Texture と Material を Copy Queue へ提出する
    Result<void> begin_material_update(std::span<const SceneMaterialDesc> a_materials, JobSystem *a_jobs) override
    {
        using R = Result<void>;
        discard_lod_update();
        std::shared_ptr<const dx12::SceneMaterialSet> current;
        {
            const std::lock_guard lock(m_state->mutex);
            if (m_state->isStopped || m_state->materialUpdate || (m_assetUpdate && !m_assetUpdate->isCancelled))
                return R::failure({ErrorCategory::InvalidState, "SceneRenderer.begin_material_update"});
            current = m_state->materials;
        }
        if (m_assetUpdate || upload_usage().reservedBytes != 0)
        {
            return R::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
        }

        // Owner Thread が一件ずつ提出し、Render Thread の旧世代の借用とは交差できる
        dx12::SceneAssetTransferCounts transfers;
        auto submitted = dx12::submit_scene_materials(*m_state->backend, m_state->texturePool, current, a_materials,
                                                      transfers, false, m_state->uploadBudget);
        const std::lock_guard lock(m_state->mutex);
        m_state->assetTransfers.textures += transfers.textures;
        m_state->assetTransfers.materialBuffers += transfers.materialBuffers;
        if (!submitted.has_value())
            return R::failure(std::move(*submitted.try_error()));
        m_state->materialUpdate.emplace(submitted.take_value());
        m_materialJobs = a_jobs && a_jobs->worker_count() != 0 ? a_jobs : nullptr;
        return R::success();
    }
    /// @brief 正常完了した Copy の世代だけを次の publish_frame に引き渡す
    Result<bool> poll_material_update() override
    {
        using R = Result<bool>;
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
            return R::failure({ErrorCategory::InvalidState, "SceneRenderer.poll_material_update"});
        if (!m_state->materialUpdate)
            return R::success(true);
        auto &update = *m_state->materialUpdate;
        if (update.completion)
        {
            auto status = update.completion->completion_status();
            if (!status.has_value() || !*status.try_value())
                return status;
            auto retired = retire_asset_staging(update, m_materialJobs);
            if (!retired.has_value() || !*retired.try_value())
            {
                return retired;
            }
        }
        // 古い Heap と Texture は、すでに公開・記録した Frame 側の所有参照が維持する
        m_state->texturePool.publish(update.materials->textures);
        m_state->materials = std::move(update.materials);
        m_state->materialUpdate.reset();
        m_materialJobs = nullptr;
        return R::success(true);
    }
    /// @brief 採用済み Table の GPU Allocation Size を集計し、検証側に値を渡す
    [[nodiscard]] SceneTextureUsage texture_usage() const override
    {
        const std::lock_guard lock(m_state->mutex);
        SceneTextureUsage usage{.tableSlots = m_state->texturePool.slot_count()};
        if (m_state->materials && m_state->materials->textures)
        {
            const auto &table = *m_state->materials->textures;
            for (std::uint32_t index = 1; index < table.slotCount; ++index)
            {
                if (const auto &texture = table.slots[index])
                {
                    ++usage.residentCount;
                    usage.residentBytes += texture->residentBytes;
                }
            }
        }
        return usage;
    }
    /// @brief 検証用に、Copy Queue へ提出済みの転送回数を返す
    [[nodiscard]] dx12::SceneAssetTransferCounts asset_transfer_counts() const
    {
        const std::lock_guard lock(m_state->mutex);
        return m_state->assetTransfers;
    }
    /// @brief Worker が回収中の転送元も含め、予算と現在値を同じ Lock で取得する
    [[nodiscard]] dx12::SceneAssetUploadUsage upload_usage() const
    {
        const auto &budget = *m_state->uploadBudget;
        const std::lock_guard lock(m_state->uploadBudget->mutex);
        return {budget.limit, budget.used, budget.peak};
    }
    /// @brief 非消費 Frame の容量と値を検証して公開する
    Result<void> publish_frame(std::uint64_t a_frame, SceneRenderSnapshot a_snapshot, SceneRenderViews a_views) override
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped || !m_state->materials || !m_state->meshAssets || m_state->pending.size() >= k_maxFrames ||
            (m_state->lastPublished && a_frame <= *m_state->lastPublished))
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.publish_frame"});
        try
        {
            if (a_views.frustumCulling != SceneFrustumCulling::Off &&
                a_views.frustumCulling != SceneFrustumCulling::Cpu &&
                a_views.frustumCulling != SceneFrustumCulling::CpuSection &&
                a_views.frustumCulling != SceneFrustumCulling::CpuMeshlet &&
                a_views.frustumCulling != SceneFrustumCulling::GpuSection)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.frustum_culling"});
            }
            if (!a_views.clusterGrid.is_valid())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.cluster_grid"});
            }
            if ((a_views.indirectBuild != SceneIndirectBuild::Gpu && a_views.indirectBuild != SceneIndirectBuild::Cpu) ||
                (a_views.geometryMode != SceneGeometryMode::VertexShader &&
                 a_views.geometryMode != SceneGeometryMode::MeshShader) ||
                (a_views.lightingMode != SceneLightingMode::Forward &&
                 a_views.lightingMode != SceneLightingMode::ClusteredForward &&
                 a_views.lightingMode != SceneLightingMode::Deferred) ||
                !std::isfinite(a_views.lodBias) || !std::isfinite(a_views.animationTimeSeconds) ||
                !std::isfinite(a_views.gpuOcclusionCellSize) || a_views.gpuOcclusionCellSize <= 0.0f ||
                a_views.animationTimeSeconds < 0.0)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.render_settings"});
            }
            if (a_views.diffuseModel != SceneDiffuseModel::Lambert &&
                a_views.diffuseModel != SceneDiffuseModel::HalfLambert)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.diffuse_model"});
            }
            if (a_views.skybox && (!a_views.skybox->data.isCube || !std::isfinite(a_views.skyboxRotationRadians) ||
                !std::isfinite(a_views.skyboxIntensity) || a_views.skyboxIntensity < 0.0f))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.skybox"});
            }
            if (a_views.diffuseIbl && (!std::isfinite(a_views.skyboxRotationRadians) ||
                !std::isfinite(a_views.diffuseIblIntensity) || a_views.diffuseIblIntensity < 0.0f ||
                !std::ranges::all_of(*a_views.diffuseIbl, math::is_finite<math::float3>)))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.diffuse_ibl"});
            }
            if (!std::isfinite(a_views.specularIblIntensity) || a_views.specularIblIntensity < 0.0f ||
                (a_views.specularIblIntensity > 0.0f && !a_views.hasPrefilteredSkybox) ||
                (a_views.hasPrefilteredSkybox && (!a_views.skybox || a_views.skybox->data.mipCount < 2 ||
                    a_views.skybox->data.format != TextureFormat::Rgba16Float)))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.specular_ibl"});
            }
            if (a_views.meshMode != SceneMeshMode::Classic &&
                (a_views.meshMode != SceneMeshMode::Modern || !supports_modern() ||
                 a_views.lightingMode != SceneLightingMode::Deferred))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.modern_visibility"});
            }
            if (a_views.debugLines.size() > k_maxSceneDebugLines ||
                (a_views.outlinedObject && *a_views.outlinedObject >= a_snapshot.objects.size()) ||
                (a_views.boneDebugObject && *a_views.boneDebugObject >= a_snapshot.objects.size()))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_size"});
            }
            if (a_snapshot.lines.size() > k_maxRenderLines ||
                !std::ranges::all_of(a_snapshot.lines, is_valid_render_line))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.world_lines"});
            }
            if (a_snapshot.gameUi.size() > k_maxGameUiWidgets ||
                !std::ranges::all_of(a_snapshot.gameUi, [](const GameUiWidget &a_widget)
                {
                    return a_widget.kind <= GameUiKind::Image && valid_game_ui_rect(a_widget.rect) &&
                           a_widget.fraction >= 0.0f && a_widget.fraction <= 1.0f &&
                           a_widget.text.size() <= k_maxGameUiTextBytes;
                }))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.game_ui"});
            }
            if (local_light_count(a_snapshot) > k_maxRenderPointLights ||
                a_snapshot.spotLights.size() > k_maxRenderSpotLights ||
                a_snapshot.directionalLights.size() > k_maxRenderDirectionalLights ||
                !std::ranges::all_of(a_snapshot.directionalLights, is_valid_render_directional_light) ||
                !std::ranges::all_of(a_snapshot.spotLights, is_valid_render_spot_light) ||
                (a_snapshot.ambientLight &&
                 !valid_light_color(a_snapshot.ambientLight->color, a_snapshot.ambientLight->intensity)) ||
                !std::ranges::all_of(a_snapshot.pointLights, is_valid_render_point_light))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.lights"});
            }
            const auto validateEmitters = [&](std::span<const RenderEffectEmitter> a_emitters)
            {
                if (a_emitters.size() > k_maxEffectEmitters)
                {
                    return false;
                }
                std::uint64_t particles = 0;
                for (const auto &emitter : a_emitters)
                {
                    particles += emitter.count;
                    if (!is_valid_effect_emitter(emitter) || particles > k_maxEffectParticles ||
                        (emitter.textureAssetId &&
                         !m_state->materials->ids.contains(*emitter.textureAssetId)))
                    {
                        return false;
                    }
                }
                return true;
            };
            if (!validateEmitters(a_snapshot.effectEmitters) ||
                !validateEmitters(a_views.effectPreviewEmitters))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.effect_emitters"});
            }
            for (const auto &line : a_views.debugLines)
            {
                if (!math::is_finite(line.start) || !math::is_finite(line.end) || !math::is_finite(line.color))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_line"});
                }
            }
            bool hasTranslucentMaterials = false;
            const auto validateMaterial = [&](const RenderObjectData &a_object, const SceneMeshSection *a_section)
            {
                const auto material = resolve_material(a_object, a_section);
                const auto found = material ? m_state->materials->ids.find(*material) : m_state->materials->ids.end();
                if (material && found == m_state->materials->ids.end())
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.material_id:" + std::string(*material)});
                }
                // Visibility Buffer は alpha を書き込み前に判定できないため、この Frame だけ Classic を使う
                if (a_views.meshMode == SceneMeshMode::Modern && found != m_state->materials->ids.end() &&
                    m_state->materials->values[found->second].alphaMode ==
                        static_cast<std::uint32_t>(MaterialAlphaMode::Masked))
                {
                    a_views.meshMode = SceneMeshMode::Classic;
                }
                hasTranslucentMaterials |= found != m_state->materials->ids.end() &&
                    m_state->materials->values[found->second].alphaMode ==
                        static_cast<std::uint32_t>(MaterialAlphaMode::Translucent);
                return Result<void>::success();
            };
            std::uint32_t drawCount = 0;
            std::uint32_t drawCapacity = 0;
            bool hasSkinnedMeshes = false;
            const bool hasTwoViews = a_views.isPrimaryVisible && a_views.isSecondaryVisible;
            for (const auto &object : a_snapshot.objects)
            {
                if (!math::is_finite(object.world) ||
                    (object.baseColorOverride && !std::ranges::all_of(*object.baseColorOverride, [](float a_value)
                        { return 0.0f <= a_value && a_value <= 1.0f; })))
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.object"});
                std::span<const SceneMeshSection> sections;
                bool hasMesh = m_state->cube.is_valid();
                bool canSplitLod = false;
                if (object.meshId != k_cubeMeshId)
                {
                    const auto asset = m_state->meshAssets->find(object.meshId);
                    hasMesh = asset != m_state->meshAssets->end();
                    if (hasMesh)
                    {
                        if (object.modelMeshIndex && *object.modelMeshIndex >= asset->second.modelMeshes.size())
                        {
                            return Result<void>::failure(
                                {ErrorCategory::InvalidArgument, "SceneRenderer.model_mesh_index:" + object.meshId});
                        }
                        sections = object_sections(asset->second, object.modelMeshIndex);
                        const auto &geometry = *asset->second.geometry;
                        hasSkinnedMeshes |= geometry.skin.animation != nullptr;
                        canSplitLod = hasTwoViews && (a_views.useBillboardLod ||
                            (!geometry.lods.empty() &&
                             (geometry.lodLevels.empty() ? a_views.lod : a_views.useAuthoredLods)));
                    }
                }
                else if (object.modelMeshIndex)
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.model_mesh_index:" + object.meshId});
                }
                if (!hasMesh)
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.mesh_id:" + object.meshId});
                const auto sectionCount = (std::max)(sections.size(), std::size_t{1});
                // View ごとに LOD が異なるとき、同じ区画を二つの Group に分けられる容量を予約する
                if (sectionCount > (k_maxDraws - drawCapacity) / (canSplitLod ? 2u : 1u))
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.draw_capacity"});
                }
                const auto count = static_cast<std::uint32_t>(sectionCount);
                drawCount += count;
                drawCapacity += count * (canSplitLod ? 2u : 1u);
                if (sections.empty())
                {
                    auto material = validateMaterial(object, nullptr);
                    if (!material.has_value())
                    {
                        return material;
                    }
                }
                else
                {
                    for (const auto &section : sections)
                    {
                        auto material = validateMaterial(object, &section);
                        if (!material.has_value())
                        {
                            return material;
                        }
                    }
                }
            }
            m_state->pending.emplace(
                a_frame, SceneRendererState::PublishedFrame{a_frame, drawCount, drawCapacity, std::move(a_snapshot),
                                                            std::move(a_views), m_state->meshAssets, m_state->materials,
                                                            hasSkinnedMeshes, hasTranslucentMaterials});
            m_state->lastPublished = a_frame;
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "SceneRenderer.publish_allocation"});
        }
    }
    /// @brief 同 Frame の Snapshot を固定し、成功・取消・失敗のどの場合も借用を終える
    Result<void> render_frame(std::uint64_t a_frame, const std::function<Result<void>()> &a_record) override
    {
        {
            const std::lock_guard lock(m_state->mutex);
            auto found = m_state->pending.find(a_frame);
            if (m_state->isStopped || m_state->isRendering || !a_record || found == m_state->pending.end())
                return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.render_frame"});
            m_state->active = std::move(found->second);
            m_state->pending.erase(m_state->pending.begin(), std::next(found));
            m_state->isRendering = true;
        }
        auto result = Result<void>::success();
        try
        {
            result = a_record();
        }
        catch (...)
        {
            result = Result<void>::failure({ErrorCategory::PlatformFailure, "SceneRenderer.record_exception"});
        }
        {
            const std::lock_guard lock(m_state->mutex);
            m_state->active.reset();
            m_state->isRendering = false;
        }
        return result;
    }
    /// @brief Resize 後にも新しい論理 Handle と Frame 資源を使う Pass 群を登録する
    Result<void> add_passes(FrameGraph &a_graph, SceneRenderPassOptions a_options) override
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.add_passes"});
        if (a_options.enableModern && (!a_options.enableDeferred || !supports_modern()))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.modern_graph"});
        }
        if (a_options.enableMeshShader && !supports_mesh_shader())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.mesh_shader_graph"});
        }
        try
        {
            auto graph = std::make_shared<MeshGraph>();
            graph->scene = m_state;
            graph->options = a_options;
            auto added = a_graph.add_pass(std::make_unique<MeshUploadPass>(graph));
            if (!added.has_value())
                return added;
            added = a_graph.add_pass(std::make_unique<SceneShadowPass>(graph));
            if (!added.has_value())
            {
                return added;
            }
            for (std::size_t view = 0; view < graph->view_count(); ++view)
            {
                added = a_graph.add_pass(std::make_unique<GpuTransformsPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<GpuVisibilityPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<GpuHiZOccluderPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<GpuHiZBuildPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<GpuHiZCellPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<GpuHiZCullPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                for (const auto &stage : k_computeStages)
                {
                    added = a_graph.add_pass(std::make_unique<MeshComputePass>(graph, stage, view));
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
                if (a_options.enableMeshShader)
                {
                    added = a_graph.add_pass(std::make_unique<MeshComputePass>(graph, k_meshEmitStage, view));
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
                added = a_graph.add_pass(std::make_unique<ClusterLightsPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<MeshPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<DirectMeshPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                if (a_options.enableModern)
                {
                    added = a_graph.add_pass(std::make_unique<MaterialResolvePass>(graph, view));
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
                if (a_options.enableDeferred)
                {
                    added = a_graph.add_pass(std::make_unique<DeferredLightingPass>(graph, view));
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
                added = a_graph.add_pass(std::make_unique<SceneSkyboxPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<DirectMeshPass>(graph, view, true));
                if (!added.has_value())
                {
                    return added;
                }
            }
            auto particles = std::make_shared<ParticleGraph>();
            particles->scene = graph;
            added = a_graph.add_pass(std::make_unique<SceneParticleComputePass>(particles, false));
            if (!added.has_value())
            {
                return added;
            }
            for (std::size_t view = 0; view < graph->view_count(); ++view)
            {
                added = a_graph.add_pass(std::make_unique<SceneDebugLinesPass>(graph, view, false));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleSortPass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleDrawPass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleCopyPass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleCompositePass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneVignettePass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
            }
            if (a_options.enableEffectPreview)
            {
                added = a_graph.add_pass(std::make_unique<SceneParticleComputePass>(particles, true));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleSortPass>(particles, k_effectPreviewIndex));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleDrawPass>(particles, k_effectPreviewIndex));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleCompositePass>(particles, k_effectPreviewIndex));
                if (!added.has_value())
                {
                    return added;
                }
            }
            const std::size_t gameView = a_options.hasSecondaryView ? 1u : 0u;
            added = a_graph.add_pass(dx12::make_game_ui_pass(
                *m_state->resources->device.device(), a_options.hasSecondaryView ? k_secondaryViewColor
                                                                                : "FinalColorTexture",
                [graph, gameView]() -> std::span<const GameUiWidget>
                {
                    // Scene View には重ねず、同じ Frame の可視 Game View だけに表示する
                    return graph->is_visible(gameView) ? std::span{graph->scene->active->snapshot.gameUi}
                                                       : std::span<const GameUiWidget>{};
                }, [graph]
                {
                    return graph->scene->active->materials.get();
                }));
            if (!added.has_value())
            {
                return added;
            }
            if (a_options.enablePrimaryDebug)
            {
                added = a_graph.add_pass(std::make_unique<SceneSelectionMaskPass>(graph));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneSelectionOutlinePass>(graph));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneDebugLinesPass>(graph));
                if (!added.has_value())
                {
                    return added;
                }
                return a_graph.add_pass(std::make_unique<SceneShadowAtlasPreviewPass>(graph));
            }
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "SceneRenderer.pass_allocation"});
        }
    }
    /// @brief 静止境界で未描画 Frame を捨て、単調な Frame ID は維持する
    Result<void> discard_pending() override
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isRendering)
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.discard_rendering"});
        m_state->pending.clear();
        return Result<void>::success();
    }
    /// @brief Graph の全 CPU / GPU 参照が消えた後で Mesh と Material の公開を止める
    Result<void> shutdown() override
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
            return Result<void>::success();
        if (m_state->isRendering)
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.shutdown_rendering"});
        std::optional<Error> failure;
        // 未公開 Mesh は退役させる。提出済み Copy は MeshPool / CommandPool が回収する
        if (m_assetUpdate)
        {
            m_assetUpdate->stop_preparation();
        }
        m_assetUpdate.reset();
        if (m_state->materialUpdate)
        {
            auto &update = *m_state->materialUpdate;
            auto waited = update.completion ? update.completion->wait() : Result<void>::success();
            if (waited.has_value())
                update.release_staging();
            else
                failure.emplace(std::move(*waited.try_error()));
            // 正常完了を証明できない Copy は Command Pool の停止まで所有権を維持する
            m_state->materialUpdate.reset();
        }
        for (auto *mesh : {&m_state->cube, &m_state->billboard})
        {
            if (mesh->is_valid())
            {
                auto retired = m_state->meshes->retire(*mesh);
                if (!retired.has_value())
                {
                    return retired;
                }
                *mesh = {};
            }
        }
        m_state->isStopped = true;
        m_state->pending.clear();
        m_state->meshAssets.reset();
        m_state->materials.reset();
        m_state->texturePool.publish(nullptr);
        auto collected = m_state->meshes->collect();
        if (failure)
            return Result<void>::failure(std::move(*failure));
        return collected.has_value() ? Result<void>::success() : Result<void>::failure(*collected.try_error());
    }

  private:
    /// @brief Worker を止め、提出済み Copy は MeshPool の退役処理に引き継ぐ
    void discard_lod_update() noexcept
    {
        if (m_assetUpdate && m_assetUpdate->isLodOnly)
        {
            m_assetUpdate->stop_preparation();
            m_assetUpdate.reset();
        }
    }

    /// @brief まだ LOD を処理していない Mesh だけを、現在の Material と組み合わせた候補にする
    [[nodiscard]] Result<bool> begin_lod_update(JobSystem *a_jobs)
    {
        using R = Result<bool>;
        std::shared_ptr<const sceneMeshSet> meshes;
        std::shared_ptr<const dx12::SceneMaterialSet> materials;
        {
            const std::lock_guard lock(m_state->mutex);
            if (m_state->isStopped || !m_state->meshAssets || !m_state->materials)
            {
                return R::failure({ErrorCategory::InvalidState, "SceneRenderer.update_mesh_lods"});
            }
            if (m_state->materialUpdate)
            {
                return R::success(false);
            }
            meshes = m_state->meshAssets;
            materials = m_state->materials;
        }
        if (m_lodChecked.lock() == meshes)
        {
            return R::success(true);
        }
        try
        {
            SceneAssetUpdate update;
            update.materials.materials = std::move(materials);
            update.isLodOnly = true;
            update.jobs = a_jobs && a_jobs->worker_count() != 0 ? a_jobs : nullptr;
            for (const auto &[id, entry] : *meshes)
            {
                const auto &geometry = *entry.geometry;
                const bool hasLargeRange = geometry.ranges.empty()
                    ? geometry.source->index_count() >= k_meshLodMinimumIndexCount
                    : std::ranges::any_of(geometry.ranges, [](const auto &a_range)
                    {
                        return a_range.indexCount >= k_meshLodMinimumIndexCount;
                    });
                if (geometry.skin.animation || geometry.lodPrepared || !hasLargeRange)
                {
                    continue;
                }
                if (!update.meshes.meshes)
                {
                    update.meshes.meshes = std::make_shared<sceneMeshSet>(*meshes);
                }
                auto replacement = std::make_shared<RegisteredMesh>(*m_state->meshes, geometry.source, entry.sections);
                replacement->meshletBounds = geometry.meshletBounds;
                replacement->meshlets = geometry.meshlets;
                update.meshes.meshes->at(id).geometry = replacement;
                update.meshes.uploads.push_back(std::move(replacement));
            }
            if (update.meshes.uploads.empty())
            {
                m_lodChecked = meshes;
                return R::success(true);
            }
            m_assetUpdate.emplace(std::move(update));
            return R::success(false);
        }
        catch (const std::bad_alloc &)
        {
            m_lodChecked = meshes;
            return R::failure({ErrorCategory::PlatformFailure, "SceneRenderer.update_mesh_lods.allocation"});
        }
    }

    /// @brief 次の一件だけを準備する。GPU への提出と候補の公開は Owner が行う
    [[nodiscard]] Result<bool> queue_mesh_preparation(SceneAssetUpdate &a_update)
    {
        using R = Result<bool>;
        const auto &meshes = a_update.meshes;
        if (meshes.nextUpload < meshes.uploads.size())
        {
            try
            {
                const auto &mesh = *meshes.uploads[meshes.nextUpload];
                auto submitted = start_scene_preparation<PreparedSceneMesh>(*a_update.jobs,
                    [device = Microsoft::WRL::ComPtr<ID3D12Device>(m_state->resources->device.device()),
                     source = mesh.source, ranges = mesh.ranges, levels = mesh.lodLevels,
                     withLod = a_update.isLodOnly, withMeshlets = m_state->supportsMeshShader,
                     budget = m_state->uploadBudget](std::stop_token a_stop)
                    {
                        return prepare_scene_mesh(*device.Get(), *source, ranges, withLod, withMeshlets, a_stop, budget,
                                                  levels);
                    });
                if (submitted.has_value())
                {
                    a_update.meshPreparation.emplace(submitted.take_value());
                }
                else if (submitted.try_error()->operation != "JobSystem.submit.full")
                {
                    return R::failure(std::move(*submitted.try_error()));
                }
            }
            catch (const std::bad_alloc &)
            {
                return R::failure({ErrorCategory::PlatformFailure, "SceneRenderer.prepare_mesh.allocation"});
            }
        }
        return R::success(false);
    }

    /// @brief 完了済み Copy の転送元だけを Worker に渡す
    [[nodiscard]] static Result<bool> retire_asset_staging(dx12::SceneMaterialUpdate &a_update, JobSystem *a_jobs)
    {
        if (a_jobs)
        {
            return a_update.retire_staging(*a_jobs);
        }
        a_update.release_staging();
        return Result<bool>::success(true);
    }

    /// @brief CPU 準備後の資源を Owner Thread で提出し、成功分の転送統計を公開する
    Result<void> submit_asset_materials(dx12::SceneMaterialUpdate &a_update)
    {
        dx12::SceneAssetTransferCounts transfers;
        auto submitted = dx12::submit_scene_materials(*m_state->backend, a_update, transfers);
        const std::lock_guard lock(m_state->mutex);
        m_state->assetTransfers.textures += transfers.textures;
        m_state->assetTransfers.materialBuffers += transfers.materialBuffers;
        return submitted;
    }

    /// @brief Owner の準備中も Render は前の世代を借用できる。成功後にだけ一括公開する
    Result<void> replace_assets(std::optional<std::span<const SceneMeshDesc>> a_meshes,
                                std::optional<std::span<const SceneMaterialDesc>> a_materials)
    {
        discard_lod_update();
        std::shared_ptr<const sceneMeshSet> meshes;
        std::shared_ptr<const dx12::SceneMaterialSet> materials;
        {
            const std::lock_guard lock(m_state->mutex);
            if (m_state->isStopped || m_state->materialUpdate || (m_assetUpdate && !m_assetUpdate->isCancelled))
                return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.set_assets"});
            meshes = m_state->meshAssets;
            materials = m_state->materials;
        }
        if (a_materials && (!a_materials->empty() || !materials || !materials->ids.empty()))
        {
            // Texture 予算を満たす世代だけ Mesh の転送へ進め、超過した要求の Upload を避ける
            dx12::SceneAssetTransferCounts transfers;
            auto created = dx12::create_scene_materials(*m_state->backend, m_state->texturePool, materials,
                                                        *a_materials, transfers, m_state->keepUnusedTextures);
            {
                const std::lock_guard lock(m_state->mutex);
                m_state->assetTransfers.textures += transfers.textures;
                m_state->assetTransfers.materialBuffers += transfers.materialBuffers;
            }
            if (!created.has_value())
                return Result<void>::failure(*created.try_error());
            materials = created.take_value();
        }
        if (a_meshes && (!a_meshes->empty() || !meshes->empty()))
        {
            auto created = prepare_meshes(*m_state->meshes, *meshes, *a_meshes,
                                          *m_state->resources->device.device(), m_state->supportsMeshShader);
            if (!created.has_value())
                return Result<void>::failure(*created.try_error());
            meshes = created.take_value();
        }
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.set_assets"});
        // Copy Fence 完了済みの資源だけを、以後公開する Frame と Texture Pool へまとめて反映する
        if (a_materials)
            m_state->texturePool.publish(materials->textures);
        m_state->meshAssets = std::move(meshes);
        m_state->materials = std::move(materials);
        return Result<void>::success();
    }

    std::shared_ptr<SceneRendererState> m_state;
    // World / Frame を公開する Owner のみが操作する
    std::optional<SceneAssetUpdate> m_assetUpdate;
    std::weak_ptr<const sceneMeshSet> m_lodChecked;
    JobSystem *m_materialJobs = nullptr;
};

enum class SceneRendererMode
{
    Standard,
    Editor,
    Product
};

/// @brief Cube の取得元に応じて初期登録を行い、共通の GPU 初期化・回収順を保つ
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_renderer(IBackend &a_backend,
                                                                    const MeshData *a_builtinCube,
                                                                     bool a_useDefaultCube,
                                                                     std::uint64_t a_textureBudgetBytes,
                                                                     SceneRendererMode a_mode = SceneRendererMode::Standard)
{
    using RendererResult = Result<std::unique_ptr<ISceneRenderer>>;
    auto *native = dynamic_cast<dx12::DX12Backend *>(&a_backend);
    auto *meshes = native ? dynamic_cast<dx12::DX12MeshPool *>(native->get_mesh_pool()) : nullptr;
    if (!native || !meshes || !native->get_resource_context() || !native->get_queue_pool() ||
        !native->get_command_pool())
        return RendererResult::failure({ErrorCategory::InvalidArgument, "SceneRenderer.backend"});
    try
    {
        bool useExtendedTextureTable = false;
        if (a_mode != SceneRendererMode::Standard)
        {
            auto &resources = *native->get_resource_context();
            auto &device = resources.get_render_device();
            D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
            useExtendedTextureTable =
                SUCCEEDED(device.device()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options,
                                                               sizeof(options))) &&
                options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2;
            if (useExtendedTextureTable && a_mode == SceneRendererMode::Product)
            {
                // 旧 Pack は既定の Pixel Shader だけを含むため、同じ 128 枠の設定で起動する
                const auto cooked = resources.get_pipeline_manager().has_cooked_shader(
                    mesh_pixel_shader(dx12::k_extendedSceneTextureCount));
                if (!cooked.has_value())
                {
                    return RendererResult::failure(*cooked.try_error());
                }
                useExtendedTextureTable = *cooked.try_value();
            }
        }
        // 製品では読み込まれている Scene の参照を常駐対象とし、旧 Frame には旧世代を保持させる
        const auto info = native->get_render_device()->query_info();
        const auto shaderModel = info.has_value() ? info.try_value()->shaderModel.value_or(GraphicsVersion{})
                                                  : GraphicsVersion{};
        const bool supportsModern = info.has_value() && info.try_value()->resourceBindingTier == 3u &&
            (shaderModel.major > 6 || (shaderModel.major == 6 && shaderModel.minor >= 6));
        const bool supportsMeshShader = a_mode != SceneRendererMode::Product && info.has_value() &&
            info.try_value()->hasMeshShaders.value_or(false) &&
            (shaderModel.major > 6 || (shaderModel.major == 6 && shaderModel.minor >= 5));
        auto state = std::make_shared<SceneRendererState>(a_textureBudgetBytes, useExtendedTextureTable,
                                                          a_mode != SceneRendererMode::Product, supportsModern,
                                                          supportsMeshShader);
        state->resources = native->get_resource_context();
        state->meshes = meshes;
        state->backend = native;
        state->meshAssets = std::make_shared<const sceneMeshSet>();
        auto renderer = std::make_unique<SceneRenderer>(state);
        std::shared_ptr<const MeshData> defaultCube;
        const MeshData *cubeMesh = a_builtinCube;
        if (a_useDefaultCube)
        {
            // 編集・Play は Project の選択前にも組み込み ID を共通 Model Loader で解決する
            auto assets = ResourceManager::create_builtin();
            if (!assets.has_value())
                return RendererResult::failure(*assets.try_error());
            const auto cubeId = AssetId::parse(k_cubeMeshId, AssetKind::Model);
            if (!cubeId.has_value())
                return RendererResult::failure(*cubeId.try_error());
            const auto cube = (*assets.try_value())->load_model(*cubeId.try_value());
            if (!cube.has_value())
                return RendererResult::failure(*cube.try_error());
            defaultCube = (*cube.try_value())->mesh;
            cubeMesh = defaultCube.get();
        }
        if (cubeMesh)
        {
            if (!has_geometry(*cubeMesh))
                return RendererResult::failure(
                    {ErrorCategory::InvalidArgument, "SceneRenderer.mesh_definition:" + std::string(k_cubeMeshId)});
            state->cubeBounds = make_mesh_sphere(cubeMesh->positions());
            state->cubeOccluders = dx12::select_scene_occluders(*cubeMesh);
            // 登録後に待機や初期化が失敗した場合も、Renderer の停止処理が GPU 資源を回収する
            auto prepared = prepare_scene_mesh(*state->resources->device.device(), *cubeMesh, {}, false,
                                               supportsMeshShader);
            if (!prepared.has_value())
            {
                return RendererResult::failure(*prepared.try_error());
            }
            auto preparedCube = prepared.take_value();
            state->cubeMeshlets = std::move(preparedCube.meshlets);
            auto uploaded = state->meshes->upload_unpublished(std::move(preparedCube.upload));
            if (!uploaded.has_value())
                return RendererResult::failure(*uploaded.try_error());
            state->cube = uploaded.take_value();
            auto ready = state->meshes->wait_ready(state->cube);
            if (!ready.has_value())
            {
                return RendererResult::failure(*ready.try_error());
            }
            state->meshes->publish_upload_pages();
        }
        // すべての Model が同じ 2 Triangle を使い、View ごとの Instance Transform だけを変える
        MeshDescriptor quad;
        quad.positions = {{-1.0f, -1.0f, 0.0f}, {1.0f, -1.0f, 0.0f}, {1.0f, 1.0f, 0.0f}, {-1.0f, 1.0f, 0.0f}};
        quad.normals.assign(quad.positions.size(), {0.0f, 0.0f, 1.0f});
        quad.uv0 = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};
        quad.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 2, 3};
        auto billboard = MeshData::create(std::move(quad));
        if (!billboard.has_value())
        {
            return RendererResult::failure(*billboard.try_error());
        }
        auto prepared = prepare_scene_mesh(*state->resources->device.device(), *billboard.try_value(), {}, false,
                                           supportsMeshShader);
        if (!prepared.has_value())
        {
            return RendererResult::failure(*prepared.try_error());
        }
        auto quadMesh = prepared.take_value();
        state->billboardBounds = quadMesh.bounds;
        state->billboardMeshlets = std::move(quadMesh.meshlets);
        auto uploaded = state->meshes->upload_unpublished(std::move(quadMesh.upload));
        if (!uploaded.has_value())
        {
            return RendererResult::failure(*uploaded.try_error());
        }
        state->billboard = uploaded.take_value();
        auto ready = state->meshes->wait_ready(state->billboard);
        if (!ready.has_value())
        {
            return RendererResult::failure(*ready.try_error());
        }
        state->meshes->publish_upload_pages();
        auto material = renderer->set_materials({});
        if (!material.has_value())
            return RendererResult::failure(*material.try_error());
        return RendererResult::success(std::move(renderer));
    }
    catch (const std::bad_alloc &)
    {
        return RendererResult::failure({ErrorCategory::PlatformFailure, "SceneRenderer.create_allocation"});
    }
}
} // namespace

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend)
{
    return create_renderer(a_backend, nullptr, true, k_textureDataByteLimit);
}

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, std::uint64_t a_textureBudgetBytes)
{
    // Editor の Shader は起動時に Compile されるため、GPU が対応する場合は Table を拡張できる
    return create_renderer(a_backend, nullptr, true, a_textureBudgetBytes, SceneRendererMode::Editor);
}

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, const MeshData *a_builtinCube)
{
    return create_renderer(a_backend, a_builtinCube, false, k_textureDataByteLimit);
}

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, const MeshData *a_builtinCube,
                                                              std::uint64_t a_textureBudgetBytes)
{
    return create_renderer(a_backend, a_builtinCube, false, a_textureBudgetBytes, SceneRendererMode::Product);
}
} // namespace cue

namespace cue::dx12
{
SceneAssetTransferCounts scene_asset_transfer_counts(const ISceneRenderer &a_renderer)
{
    const auto *native = dynamic_cast<const SceneRenderer *>(&a_renderer);
    return native ? native->asset_transfer_counts() : SceneAssetTransferCounts{};
}

SceneAssetUploadUsage scene_asset_upload_usage(const ISceneRenderer &a_renderer)
{
    const auto *native = dynamic_cast<const SceneRenderer *>(&a_renderer);
    return native ? native->upload_usage() : SceneAssetUploadUsage{};
}
} // namespace cue::dx12
