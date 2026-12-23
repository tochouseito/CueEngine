#include <SceneRender/SceneRenderer.h>
#include <SceneRender/SceneHardware.h>

#include "DX12ClusteredLights.h"
#include "DX12GameUiPass.h"
#include "DX12MeshUpload.h"
#include "DX12SceneHiZ.h"
#include "DX12SceneMaterials.h"
#include "DX12SceneMeshLod.h"
#include "DX12ScenePicking.h"
#include "DX12SceneShadingRate.h"
#include "DX12ScenePostProcess.h"
#include "DX12SceneWeather.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdio>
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
#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12MainFrameGraph.h>
#include <DX12/DX12MeshPool.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RayScene.h>
#include <DX12/DX12RenderDevice.h>
#include <Jobs/JobSystem.h>
#include <Math/Projection.h>
#include <Math/VectorOperations.h>
#include <Platform/Diagnostics.h>
#include <Profiler/TimingTrace.h>
#include <Profiler/TracyProfiling.h>
#include <RHI/MeshPool.h>
#include <RenderData/EffectBlendMode.h>
#include <RenderData/EffectParticleSettings.h>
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

/// @brief 材質だけで確定する表示と、後段で深度・法線・速度から色を決める表示を判定する
[[nodiscard]] bool is_material_display(SceneDisplay a_display, bool a_hasPostProcess) noexcept
{
    if (a_hasPostProcess && (a_display == SceneDisplay::Depth || a_display == SceneDisplay::Occlusion ||
                             a_display == SceneDisplay::Motion))
    {
        return true;
    }
    return a_display == SceneDisplay::BaseColor || a_display == SceneDisplay::Normal ||
           a_display == SceneDisplay::Roughness || a_display == SceneDisplay::Metallic ||
           a_display == SceneDisplay::MaterialId || a_display == SceneDisplay::ClusterLights ||
           a_display == SceneDisplay::Mip || a_display == SceneDisplay::Emission ||
           a_display == SceneDisplay::MaterialOcclusion || a_display == SceneDisplay::ShadingModel ||
           a_display == SceneDisplay::Tangent || a_display == SceneDisplay::Anisotropy ||
           a_display == SceneDisplay::ClearCoat || a_display == SceneDisplay::CoatRoughness ||
           a_display == SceneDisplay::Sheen || a_display == SceneDisplay::EntityId ||
           a_display == SceneDisplay::MeshletId;
}

/// @brief 元の Root、描画先、深度、ブレンド設定を保ったまま WARP 用の PS に差し替える
[[nodiscard]] Result<PipelineStateHandle> create_warp_pipeline(FrameGraphBuilder &a_builder,
                                                               GraphicsPipelineStateDesc a_pipeline,
                                                               ShaderCompileDesc a_shader, const char *a_suffix,
                                                               std::initializer_list<const char *> a_defines)
{
    a_shader.name += a_suffix;
    a_shader.defines.insert(a_shader.defines.end(), a_defines.begin(), a_defines.end());
    auto shader = a_builder.create_shader_blob(std::move(a_shader));
    if (!shader.has_value())
    {
        return Result<PipelineStateHandle>::failure(*shader.try_error());
    }
    a_pipeline.name += a_suffix;
    a_pipeline.pixelShader = shader.take_value();
    return a_builder.create_graphics_pipeline(std::move(a_pipeline));
}

/// @brief Root Signature の Texture Table と同じ枠数の Pixel Shader を選ぶ
ShaderCompileDesc mesh_pixel_shader(std::uint32_t a_textureSlots, bool a_isDeferred = false, bool a_motion = false)
{
    ShaderCompileDesc desc{a_isDeferred ? "MeshPass.GBuffer.PS" : "MeshPass.PS", "Hlsl/StaticMesh.hlsl",
                           a_isDeferred ? "ps_gbuffer" : "ps_main", ShaderStage::Pixel};
    if (a_textureSlots != dx12::k_sceneTextureCount)
    {
        desc.defines.push_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(a_textureSlots));
    }
    // 速度用の MRT がない経路では PS の出力署名からも外す
    if (a_motion)
    {
        desc.defines.push_back("CUE_SCENE_MOTION=1");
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

/// @brief IBL の入力を実際にバインドする経路。スキンの対応条件とは独立に判定する
[[nodiscard]] bool supports_scene_ibl(const SceneRenderViews &a_views) noexcept
{
    return a_views.meshMode == SceneMeshMode::Classic && a_views.lightingMode != SceneLightingMode::Deferred &&
           a_views.geometryMode == SceneGeometryMode::VertexShader;
}

/// @brief Vertex Shader を使う Classic Forward の照明で拡散 IBL を評価する
[[nodiscard]] bool uses_diffuse_ibl(const SceneRenderViews &a_views) noexcept
{
    return a_views.diffuseIbl.has_value() && supports_scene_ibl(a_views);
}

/// @brief 鏡面 IBL を固定の Classic Vertex／Forward 経路で評価する
[[nodiscard]] bool uses_specular_ibl(const SceneRenderViews &a_views) noexcept
{
    return a_views.hasPrefilteredSkybox && a_views.specularIblIntensity > 0.0f && supports_scene_ibl(a_views);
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
constexpr std::uint32_t k_meshletCaptureOutput = 8u;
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
    std::uint32_t displayAndFilter = 0;
};

/// @brief Mesh Shader の Root は 64 DWORD を使用するため、既存の表示モードと同じ DWORD に収める
[[nodiscard]] std::uint32_t pack_display_and_filter(const SceneRenderViews &a_views, std::size_t a_view,
                                                    std::uint32_t a_previous = 0)
{
    static_assert(static_cast<std::uint32_t>(SceneDisplay::ShadingModel) == 15 &&
                  static_cast<std::uint32_t>(SceneDisplay::EntityId) == 21 &&
                  static_cast<std::uint32_t>(SceneDisplay::MeshletId) == 22 &&
                  static_cast<std::uint32_t>(SceneDisplay::Overdraw) == 23 &&
                  static_cast<std::uint32_t>(SceneDisplay::ShadingRate) == 24 &&
                  static_cast<std::uint32_t>(SceneDisplay::GBuffer) == 25 &&
                  static_cast<std::uint32_t>(SceneDisplay::Count) <= 32 &&
                  static_cast<std::uint32_t>(SceneTextureFilter::Count) <= 8 && k_maxDraws * 2u < (1u << 24));
    // レート表示の下地には実際に VRS を適用した通常の描画を使う
    const auto display = a_view == 0 && a_views.primaryDisplay != SceneDisplay::ShadingRate
        ? a_views.primaryDisplay : SceneDisplay::Lit;
    // 下位 5 bit は表示、続く 3 bit は Filter、残りは前回 WVP の先頭 Record
    return static_cast<std::uint32_t>(display) | (static_cast<std::uint32_t>(a_views.textureFilter) << 5) |
           (a_previous << 8);
}

/// @brief 静的 Sampler を一度に登録し、実行中の切り替えで PSO や間接描画の署名を再生成しない
[[nodiscard]] std::vector<StaticSamplerDesc> material_samplers()
{
    // MaterialSampling.hlsli と同じ順序に固定し、環境マップ用の s0 は常に Linear とする
    constexpr auto pixel = ShaderVisibility::Pixel;
    constexpr auto clamp = SamplerAddressMode::Clamp;
    static_assert(static_cast<std::uint32_t>(SceneTextureFilter::Count) == 6);
    return {{0, 0, pixel, SamplerFilter::Linear, clamp},
            {1, 0, pixel, SamplerFilter::Point, clamp},
            {2, 0, pixel, SamplerFilter::Anisotropic, clamp, 2},
            {3, 0, pixel, SamplerFilter::Anisotropic, clamp, 4},
            {4, 0, pixel, SamplerFilter::Anisotropic, clamp, 8},
            {5, 0, pixel, SamplerFilter::Anisotropic, clamp, 16}};
}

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
constexpr std::uint32_t k_softShadowFilter = 1u << 8;
constexpr std::uint32_t k_decalsEnabled = 1u << 9;
constexpr std::uint32_t k_screenBasis = 1u << 10;
constexpr std::size_t k_decalRecords = 2;
constexpr std::uint32_t k_spotLightCountShift = 16u;
constexpr std::uint32_t k_shadowTileSize = 2048;
constexpr std::uint32_t k_pointShadowTileSize = 512;
constexpr std::uint32_t k_pointShadowFaceCount = 6;
constexpr std::uint32_t k_shadowAtlasWidth = k_shadowTileSize * 2;
constexpr std::uint32_t k_shadowMatrixRecords = 2;
constexpr std::uint32_t k_cascadeCount = 4;
// 最高品質での最小辺から固定 Atlas の予算を算出する。超過した光源も直接照明には残す
constexpr std::uint32_t k_spotGridLimit = k_shadowTileSize / 256;
constexpr std::uint32_t k_pointGridLimit = k_pointShadowTileSize / 128;
constexpr std::size_t k_maxSpotShadowCount = k_spotGridLimit * k_spotGridLimit;
constexpr std::size_t k_maxPointShadowCount = k_pointGridLimit * k_pointGridLimit;
constexpr std::uint32_t k_diffuseIblRecords = 5;
constexpr std::uint32_t k_lightingDwordCount = sizeof(LightingConstants) / sizeof(std::uint32_t);

static_assert(sizeof(Candidate) == 28 && offsetof(Candidate, baseColorOverride) == 12);
static_assert(sizeof(MeshRange) == 16 && sizeof(Page) == 12 && sizeof(Batch) == 12);
static_assert(sizeof(IndirectDraw) == 24 && offsetof(IndirectDraw, arguments) == 4);
static_assert(sizeof(SceneDebugLine) == 40 && offsetof(SceneDebugLine, color) == 24);
static_assert(sizeof(LightingTransform) == 112 && offsetof(LightingTransform, normalRows) == 64);
static_assert(sizeof(LightingConstants) == 68 && offsetof(LightingConstants, localLightCount) == 12 &&
              offsetof(LightingConstants, viewPosition) == 16 && offsetof(LightingConstants, flags) == 28 &&
              offsetof(LightingConstants, clusters) == 32 &&
              offsetof(LightingConstants, directionalLightCount) == 60);
static_assert(sizeof(dx12::ClusterLightRange) == 8 && sizeof(dx12::ClusterLightParameters) == 28 &&
              sizeof(SceneClusterGrid) == 12 && offsetof(dx12::ClusterLightParameters, grid) == 16);
static_assert(sizeof(LightRecord) == 32 && offsetof(LightRecord, range) == 12 &&
              offsetof(LightRecord, color) == 16 && offsetof(LightRecord, intensity) == 28);
static_assert(sizeof(matrixRecord) == k_shadowMatrixRecords * sizeof(LightRecord));
static_assert(k_pointShadowFaceCount * k_pointShadowTileSize <= k_shadowAtlasWidth);
static_assert(k_maxRenderSpotLights < (1u << (32u - k_spotLightCountShift)));

/// @brief 距離のある光源を GPU の同じ一覧に並べ、クラスタもその Index を使う
[[nodiscard]] std::size_t local_light_count(const SceneRenderSnapshot &a_snapshot) noexcept
{
    return a_snapshot.pointLights.size() + a_snapshot.spotLights.size();
}

/// @brief スポットの補助レコードを含む光源一覧の長さを返す
[[nodiscard]] std::size_t light_record_count(const SceneRenderSnapshot &a_snapshot) noexcept
{
    return local_light_count(a_snapshot) + a_snapshot.directionalLights.size() + a_snapshot.spotLights.size();
}

/// @brief 平行光源の影を描く条件を判定する
[[nodiscard]] bool casts_directional_shadow(const RenderDirectionalLight &a_light) noexcept
{
    return a_light.castsShadow != 0 && a_light.intensity > 0.0f;
}

/// @brief 光量があるスポットライトだけを影の候補とする
[[nodiscard]] bool casts_spot_shadow(const RenderSpotLight &a_light) noexcept
{
    return a_light.castsShadow != 0 && a_light.intensity > 0.0f;
}

/// @brief 光量がある点光源だけに 6 面の深度領域を割り当てる
[[nodiscard]] bool casts_point_shadow(const RenderPointLight &a_light) noexcept
{
    return a_light.castsShadow != 0 && a_light.intensity > 0.0f;
}

/// @brief 非対応 GPU や全項目が無効な Frame では加速構造と間接光の履歴を保持しない
[[nodiscard]] bool uses_ray_lighting(const SceneRayLighting &a_mode) noexcept
{
    return a_mode.shadows || a_mode.occlusion || a_mode.reflections || a_mode.pathTracing || a_mode.diffuseGi;
}

/// @brief 非表示化や LOD 変更で描画順が変わっても同じ色を使うため、元の Object ID を色に変換する
void set_entity_color(LightingTransform &a_transform, const SceneRenderSnapshot &a_snapshot, std::size_t a_object)
{
    // ID を持たない手動の Snapshot だけ元の配列位置を使う
    std::uint32_t key = static_cast<std::uint32_t>(a_object + 1);
    if (a_object < a_snapshot.objectIds.size() && !a_snapshot.objectIds[a_object].empty())
    {
        key = 2166136261u;
        for (const unsigned char byte : a_snapshot.objectIds[a_object])
        {
            key = (key ^ byte) * 16777619u;
        }
    }
    // normal の XYZ と異なる未使用の W を使い、既存の GPU レコードの大きさを維持する
    key = (key ^ (key >> 16)) * 0x7feb352du;
    key = (key ^ (key >> 15)) * 0x846ca68bu;
    key ^= key >> 16;
    for (auto &row : a_transform.normalRows)
    {
        row[3] = static_cast<float>(32u + (key & 0xdfu)) / 255.0f;
        key >>= 8;
    }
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
    std::array<std::uint64_t, 2> geometryOffsets{};
    std::uint64_t boundsOffset = 0;
    std::uint64_t conesOffset = 0;
    std::vector<MeshletRange> sections;
};

/// @brief Project Mesh の Pool Handle を複数の公開世代で共有する
/// Backend が Pool を所有し、記録済み GPU Frame の Lease は退役後も転送・描画完了まで有効
/// @brief 各 Joint が動かす基準頂点を保守的に包み、姿勢ごとの合成範囲を求める
struct SkinBounds final
{
    math::double3 lower{};
    math::double3 upper{};
    bool hasPoint = false;

    /// @brief 初回は原点を含めず、以降は全軸で範囲を広げる
    void include(math::double3 a_point) noexcept
    {
        if (!hasPoint)
        {
            lower = upper = a_point;
            hasPoint = true;
            return;
        }
        lower.x = (std::min)(lower.x, a_point.x);
        lower.y = (std::min)(lower.y, a_point.y);
        lower.z = (std::min)(lower.z, a_point.z);
        upper.x = (std::max)(upper.x, a_point.x);
        upper.y = (std::max)(upper.y, a_point.y);
        upper.z = (std::max)(upper.z, a_point.z);
    }

    /// @brief 非一様 Scale と負 Scale を含めて Joint の変形後の全頂点を包む
    void extend(const SkinBounds &a_bounds, const math::float4x4 &a_deform) noexcept
    {
        if (!a_bounds.hasPoint)
        {
            return;
        }
        const auto &matrix = a_deform.values;
        for (unsigned corner = 0; corner < 8; ++corner)
        {
            const double x = (corner & 1) ? a_bounds.upper.x : a_bounds.lower.x;
            const double y = (corner & 2) ? a_bounds.upper.y : a_bounds.lower.y;
            const double z = (corner & 4) ? a_bounds.upper.z : a_bounds.lower.z;
            const auto coordinate = [&](unsigned a_axis)
            {
                return x * matrix[0][a_axis] + y * matrix[1][a_axis] + z * matrix[2][a_axis] + matrix[3][a_axis];
            };
            include({coordinate(0), coordinate(1), coordinate(2)});
        }
    }

    /// @brief 非負 Weight の正規化加重和は合成 AABB 内にある。GPU 演算の丸め分も確保する
    [[nodiscard]] MeshSphere sphere() const noexcept
    {
        auto result = make_mesh_sphere(std::array{lower, upper});
        result.radius += 32.0 * std::numeric_limits<float>::epsilon() *
                         (1.0 + result.radius + math::length(result.center));
        return result;
    }
};

/// @brief Model 世代が保持する元頂点の重みと Render Thread 専用の姿勢計算
struct SceneSkin final
{
    std::unique_ptr<SkeletalAnimation> animation;
    std::unique_ptr<dx12::DX12GpuResource> influences;
    std::vector<SkinBounds> jointBounds;
    SkinBounds unweighted;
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
            {
                report_log_error("SceneRenderer.retire_mesh", *retired.try_error(), LogLevel::Error);
            }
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
    // Joint ごとの範囲は Asset 世代ごとに一度だけ作り、毎 Frame の全頂点走査を避ける
    SceneSkin result{animation.take_value(), buffer.take_value()};
    result.jointBounds.resize(skin->joints.size());
    for (std::size_t vertex = 0; vertex < skin->vertices.size(); ++vertex)
    {
        const auto &influence = skin->vertices[vertex];
        const auto &position = a_mesh.positions()[vertex];
        bool weighted = false;
        for (std::size_t i = 0; i < influence.weights.size(); ++i)
        {
            if (influence.weights[i] > 0.0f)
            {
                result.jointBounds[influence.joints[i]].include({position.x, position.y, position.z});
                weighted = true;
            }
        }
        if (!weighted)
        {
            result.unweighted.include({position.x, position.y, position.z});
        }
    }
    return skinResult::success(std::move(result));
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
            // 各配列の先頭を揃え、頂点 Index と三角形だけは共通の Root SRV から参照する
            bytes = (bytes + 15u) & ~std::uint64_t{15};
            offsets[index] = bytes;
            bytes += payloads[index].size();
        }
        // Root の 64 DWORD を維持するため、GPU 転送用の三角形位置を頂点 Index 配列の先頭基準に直す
        const auto triangleBase = (offsets[2] - offsets[1]) / sizeof(std::uint32_t);
        if (triangleBase + geometry.triangles.size() > UINT32_MAX)
        {
            return R::failure({ErrorCategory::InvalidArgument, "SceneMeshlets.index_range"});
        }
        for (auto &meshlet : geometry.meshlets)
        {
            meshlet.triangleOffset += static_cast<std::uint32_t>(triangleBase);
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

/// @brief PrimitiveIndex 順に幾何法線と頂点 UV を持ち、同じ区画の全配置で共有する
struct RayTriangle final
{
    math::float3 normal;
    std::array<math::float2, 3> uv;
};

/// @brief DXR の InstanceIndex で引く。色は 24 bit に丸めず、発光と粗さも保持する
struct RaySurface final
{
    std::uint32_t offset;
    std::uint32_t texture;
    float cutoff;
    float metallic;
    std::array<float, 4> color;
    math::float3 emissive;
    float roughness;
    std::uint32_t emissionTexture;
    std::uint32_t metallicRoughnessTexture;
};
static_assert(sizeof(RayTriangle) == 36 && sizeof(RaySurface) == 56 &&
              offsetof(RaySurface, color) == 16 && offsetof(RaySurface, emissionTexture) == 48);

/// @brief 通常の描画経路を残したまま停止できる Pipeline の種類
enum class OptionalPipeline
{
    Modern,
    MeshShader,
    InlineRayTracing
};

struct RejectedPipeline final
{
    OptionalPipeline feature;
    Error error;
};

/// @brief 描画経路が対応できない要求を、状態が切り替わったときだけ通知する
struct SceneWarnings final
{
    std::size_t skippedEffects = 0;
    bool noSkinning = false;
    bool invalidClip = false;
    bool noIbl = false;
    bool shadowCapacity = false;

    /// @brief 公開処理の Lock を解放してから Logger を呼び、継続中の制約は毎 Frame 報告しない
    void report_changes(const SceneWarnings &a_previous) const noexcept
    {
        if (skippedEffects && !a_previous.skippedEffects)
        {
            char message[240]{};
            std::snprintf(message, sizeof(message), "Effect の描画上限（発生器 %zu 件、粒子 %u 個）を超えたため、"
                          "発生器を %zu 件省略しました。", k_maxViewEffectEmitters,
                          static_cast<unsigned>(k_maxViewEffectParticles), skippedEffects);
            report_log("SceneRenderer", message, LogLevel::Warning);
        }
        if (invalidClip && !a_previous.invalidClip)
        {
            report_log("SceneRenderer", "アニメーションの Clip が範囲外です。再生先が無効なら先頭を再生し、"
                                        "遷移元が無効ならブレンドを省略します。", LogLevel::Warning);
        }
        if (noSkinning && !a_previous.noSkinning)
        {
            report_log("SceneRenderer", "スキン変形には Classic の Forward または Clustered Forward が必要です。"
                                        "現在は基準姿勢を描画します。", LogLevel::Warning);
        }
        if (noIbl && !a_previous.noIbl)
        {
            report_log("SceneRenderer", "現在の経路では環境マップの IBL を適用できません。"
                                        "Classic の Forward 系と Vertex Shader を選択してください。",
                       LogLevel::Warning);
        }
        if (shadowCapacity && !a_previous.shadowCapacity)
        {
            report_log("SceneRenderer", "Shadow Atlas に収まらないライトは影なしで描画します。",
                       LogLevel::Warning);
        }
    }
};

/// @brief Frame 公開と GPU 記録の間で寿命を管理する共有状態
struct SceneRendererState final
{
    /// @brief Renderer の生成時に Texture の常駐予算と未使用資源の保持方針を固定する
    explicit SceneRendererState(std::uint64_t a_textureBudgetBytes, bool a_useExtendedTextureTable,
                                bool a_keepUnusedTextures, bool a_supportsModern, bool a_supportsMeshShader,
                                std::optional<std::uint64_t> a_uploadBytes)
        : texturePool(a_textureBudgetBytes, a_useExtendedTextureTable),
          uploadBudget(std::make_shared<dx12::SceneUploadBudget>(
              a_uploadBytes.value_or(scene_upload_limit(a_textureBudgetBytes)))),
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
    // Graph を再構築する Thread で拒否された機能は、UI と転送準備でも選択しない
    std::atomic<bool> supportsModern;
    std::atomic<bool> supportsMeshShader;
    std::uint32_t shadingRateTier = 0;
    std::uint32_t shadingRateTile = 0;
    std::atomic<bool> supportsInlineRayTracing = false;
    std::optional<RejectedPipeline> rejectedPipeline;
    std::vector<RayTriangle> cubeRayTriangles;
    std::optional<dx12::SceneMaterialUpdate> materialUpdate;
    dx12::SceneAssetTransferCounts assetTransfers;
    std::map<std::uint64_t, PublishedFrame> pending;
    std::optional<PublishedFrame> active;
    std::optional<std::uint64_t> lastPublished;
    SceneWarnings warnings;
    std::atomic<bool> hasMaskedDraws = false;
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
    MeshletOutput,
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
    {"Scene.MeshletOutput", {sizeof(std::uint64_t), GpuMemoryUsage::Default, true}},
}};
constexpr std::size_t k_viewCount = 2;
constexpr std::array k_sharedUploadBuffers = {MeshRanges, Pages, LightingTransforms, Lights};
constexpr std::uint32_t k_lightingRootIndex = 6;
constexpr std::uint32_t k_lightingTransformsRootIndex = 7;
constexpr std::uint32_t k_lightsRootIndex = 8;
constexpr std::uint32_t k_clusterRangesRootIndex = 9;
constexpr std::uint32_t k_clusterLightIndicesRootIndex = 10;
constexpr std::uint32_t k_meshSrvsRootIndex = 11;
constexpr std::uint32_t k_meshletOutputRootIndex = k_meshSrvsRootIndex + 2;
constexpr std::uint32_t k_meshCullBoundsRootIndex = 17;
constexpr std::uint32_t k_meshCullFlagsRootIndex = 18;
constexpr std::uint32_t k_meshCullConesRootIndex = 19;
constexpr std::uint32_t k_meshCullEyesRootIndex = 20;
constexpr std::uint32_t k_meshCullHiZRootIndex = 21;
constexpr std::uint32_t k_meshCullCandidatesRootIndex = 22;

/// @brief SH の後ろに件数と投影行列を置き、影の書き込み位置も同じ規則で決める
[[nodiscard]] std::size_t decal_record_count(const SceneRenderSnapshot &a_snapshot) noexcept
{
    return a_snapshot.decals.empty() ? 0 : 1 + a_snapshot.decals.size() * k_decalRecords;
}

/// @brief 逆行列の各列を連続させ、余った列に Material 番号を格納する
void append_decal(std::vector<LightRecord> &a_records, const RenderDecalData &a_decal, std::uint32_t a_material)
{
    const auto inverse = math::inverse(a_decal.world);
    if (!inverse.has_value())
    {
        // Scale が 0 の編集中も後続の投影と Shadow の開始位置を維持する
        a_records.resize(a_records.size() + k_decalRecords);
        return;
    }
    const auto &m = inverse.try_value()->values;
    a_records.push_back({{m[0][0], m[1][0], m[2][0]}, m[3][0], {m[0][1], m[1][1], m[2][1]}, m[3][1]});
    a_records.push_back({{m[0][2], m[1][2], m[2][2]}, m[3][2], {}, static_cast<float>(a_material)});
}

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
    if (a_buffer == MeshletOutput || (a_buffer == MeshletLocalEyes && !frame.views.gpuMeshletConeCulling))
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
        records = light_record_count(frame.snapshot) + decal_record_count(frame.snapshot);
        if (uses_diffuse_ibl(frame.views))
        {
            records += k_diffuseIblRecords;
        }
        if (std::ranges::any_of(frame.snapshot.directionalLights, casts_directional_shadow) ||
            std::ranges::any_of(frame.snapshot.spotLights, casts_spot_shadow) ||
            std::ranges::any_of(frame.snapshot.pointLights, casts_point_shadow))
        {
            // 光源別の Tile 情報と行列を SH の後ろへ追記する。点光源は深度係数だけで復元できる
            const auto suns = frame.snapshot.directionalLights.size();
            const auto spots = (std::min)(frame.snapshot.spotLights.size(), k_maxSpotShadowCount);
            records += local_light_count(frame.snapshot) + suns;
            records += (suns * (frame.views.shadows.useCascades ? k_cascadeCount : 1u) + spots) * k_shadowMatrixRecords;
        }
    }
    else if (a_buffer == Transforms || a_buffer == LightingTransforms || a_buffer == Pages ||
             a_buffer == CommandCounts || a_buffer == MeshCommandCounts || a_buffer == MeshletLocalEyes)
    {
        // 一つの Model が View ごとに異なる姿勢で Billboard に切り替わる場合も格納する
        const bool canSplitBillboard = frame.views.useBillboardLod &&
            frame.views.isPrimaryVisible && frame.views.isSecondaryVisible;
        records = frame.snapshot.objects.size() * (canSplitBillboard ? k_viewCount : 1u);
        if (a_buffer == LightingTransforms && (frame.views.postProcess.needs_motion() ||
                                               frame.views.primaryDisplay == SceneDisplay::Motion))
        {
            records *= 1u + static_cast<unsigned>(frame.views.isPrimaryVisible) +
                       static_cast<unsigned>(frame.views.isSecondaryVisible);
        }
    }
    // CommandCounts の先頭は既存の間接引数のまま。末尾を View ごとの Page 統計に予約する
    return (std::max)(std::uint64_t{1}, records) * stride * (a_buffer == CommandCounts ? 5u : 1u);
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
    std::optional<std::size_t> skinnedGeometry;
    std::uint64_t paletteOffset = 0;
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
    const auto &budget = a_views.hiZBudget;
    if (!budget.maxOccluders || !budget.maxTriangles)
    {
        return;
    }
    a_draws.reserve((std::min)(std::size_t{budget.maxOccluders}, a_candidates.size()));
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
        if (bound[3] <= 0.0f || (a_gpuInputs.empty() && a_ranges[groupIndex].indexCount / 3 > budget.maxTriangles))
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
        if (radius < budget.minimumProjectedRadius ||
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
        if (triangles > budget.maxTriangles)
        {
            continue;
        }
        const auto screenRadius = (std::min)(radius, 1.0);
        const auto score = screenRadius * screenRadius / (1.0 + double(triangles) / 4096.0);
        if (a_draws.size() == budget.maxOccluders)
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
    std::uint32_t remaining = budget.maxTriangles;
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
    bool usesSkinning;
    std::optional<std::size_t> outlinedObject;

    /// @brief 候補や描画 Page の構造を変更する条件の一致を確認する
    [[nodiscard]] bool operator==(const ResidentMeshKey &) const noexcept = default;
};

struct BillboardLodInput final
{
    MeshSphere bounds;
    float minimumDistance = 0;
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
    std::size_t objectIndex;
    math::float3 localCenter;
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
    std::vector<TranslucentDraw> translucentDraws;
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
    std::size_t objectIndex = 0;
    MeshSphere bounds;
    std::uint32_t viewMask = 0;
};

/// @brief 同じ GPU 枠では両 View が TLAS を共有し、資源や配置に変更がなければ次の利用時にも再利用する
struct RayFrame final
{
    std::shared_ptr<const dx12::DX12RayScene> scene;
    std::shared_ptr<const sceneMeshSet> meshes;
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    std::shared_ptr<const std::vector<RenderObjectData>> objects;
    std::unique_ptr<dx12::DX12GpuResource> surfaces;
    std::unique_ptr<dx12::DX12GpuResource> surfaceUpload;
    std::vector<dx12::DX12RayInstance> instances;
    std::vector<std::size_t> objectIndices;
    bool skipsSkin = false;
    // 光源と設定は GPU 枠ごと、Probe は全枠・両 View 共通で同じ Graphics Queue 上に置く
    std::unique_ptr<dx12::DX12GpuResource> world;
    std::vector<std::array<float, 4>> parameters;
    std::shared_ptr<dx12::DX12GpuResource> probes;
    std::shared_ptr<const dx12::DX12SceneSkybox> sky;
    bool shade = false;
    std::vector<meshLease> leases;
    bool prepared = false;
    bool canReuse = false;
    bool submitted = false;
};

/// @brief Material と深度／GBuffer を一つの Heap へ並べ、Heap 切替による先行 Table の失効を防ぐ
struct SceneTextureDescriptors final
{
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    std::weak_ptr<const dx12::DX12TextureTable> textures;
    UINT capacity = 0;
    UINT stride = 0;

    /// @brief 当該 GPU 枠の Fence 待機後にだけ、View 固有の一時 Texture を書き換える
    Result<void> prepare(dx12::DX12FrameGraphContext &a_context, const RayFrame &a_frame,
                         std::span<const FrameGraphResourceHandle> a_targets, std::size_t a_colorCount)
    {
        return prepare_table(a_context, a_frame.materials->textures, a_targets, a_colorCount,
                             a_frame.sky ? a_frame.sky->texture->resource.Get() : nullptr);
    }

    /// @brief 粒子でも Scene と同じ Material Table、背景色と深度を一つの Heap から参照する
    Result<void> prepare_table(dx12::DX12FrameGraphContext &a_context,
                               const std::shared_ptr<const dx12::DX12TextureTable> &table,
                               std::span<const FrameGraphResourceHandle> a_targets, std::size_t a_colorCount,
                               ID3D12Resource *a_sky = nullptr)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        if (FAILED(a_context.command_list().GetDevice(IID_PPV_ARGS(&owner))))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "RayDescriptors.device"});
        }
        auto &device = *owner.Get();
        const auto count = table->slotCount + static_cast<UINT>(a_targets.size());
        if (capacity < count)
        {
            D3D12_DESCRIPTOR_HEAP_DESC desc{};
            desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            desc.NumDescriptors = count;
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            const auto hr = device.CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.ReleaseAndGetAddressOf()));
            if (FAILED(hr))
            {
                capacity = 0;
                return Result<void>::failure({ErrorCategory::PlatformFailure, "RayDescriptors.heap", hr});
            }
            heap->SetName(L"CueEngine Ray View Descriptors");
            capacity = count;
            stride = device.GetDescriptorHandleIncrementSize(desc.Type);
            textures.reset();
        }
        auto handle = heap->GetCPUDescriptorHandleForHeapStart();
        if (textures.lock() != table)
        {
            dx12::write_scene_texture_descriptors(device, *table, handle);
            textures = table;
        }
        handle.ptr += SIZE_T{stride} * (table->slotCount - 1u);
        dx12::write_scene_environment_descriptor(device, a_sky, handle);
        handle.ptr += stride;
        for (std::size_t i = 0; i < a_targets.size(); ++i)
        {
            auto *target = a_targets[i].is_valid() ? a_context.resource(a_targets[i]) : nullptr;
            if (!target && a_targets[i].is_valid())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "RayDescriptors.texture"});
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = i < a_colorCount && target ? target->GetDesc().Format : DXGI_FORMAT_R32_FLOAT;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = 1;
            device.CreateShaderResourceView(target, &view, handle);
            handle.ptr += stride;
        }
        return Result<void>::success();
    }

    /// @brief Heap 先頭を Material Table、後続の各要素を画面入力の Table として参照する
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(UINT a_slot = 0) const noexcept
    {
        auto handle = heap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64{stride} * a_slot;
        return handle;
    }
};

/// @brief RayScene.hlsli の TLAS・三角形・光源と設定・間接光の順を全経路で共用する
void append_ray_inputs(RootSignatureDesc &a_root, ShaderVisibility a_visibility, bool a_probes)
{
    for (UINT slot = 75; slot < (a_probes ? 79u : 78u); ++slot)
    {
        a_root.parameters.push_back({RootParameterType::ShaderResource, a_visibility, slot});
    }
}

/// @brief 無効な Probe は読み出さない。未設定 Root を残さないよう同じ枠の有効な SRV を渡す
void bind_ray_inputs(ID3D12GraphicsCommandList &a_list, const RayFrame &a_frame, UINT a_first, bool a_compute,
                     bool a_probes = true)
{
    const auto *probes = a_frame.probes ? a_frame.probes.get() : a_frame.surfaces.get();
    const std::array<const dx12::DX12GpuResource *, 4> inputs{
        &a_frame.scene->top_level(), a_frame.surfaces.get(), a_frame.world.get(), probes};
    for (UINT i = 0; i < (a_probes ? 4u : 3u); ++i)
    {
        const auto address = inputs[i]->resource()->GetGPUVirtualAddress();
        if (a_compute)
        {
            a_list.SetComputeRootShaderResourceView(a_first + i, address);
        }
        else
        {
            a_list.SetGraphicsRootShaderResourceView(a_first + i, address);
        }
    }
}

/// @brief 履歴は光源と物体の配置が同じ場合だけ再利用する。カメラは画面履歴だけが比較する
struct RayHistoryKey final
{
    std::shared_ptr<const std::vector<RenderObjectData>> objects;
    std::weak_ptr<const sceneMeshSet> meshes;
    std::weak_ptr<const dx12::SceneMaterialSet> materials;
    std::vector<std::array<float, 4>> parameters;
    std::weak_ptr<const dx12::DX12SceneSkybox> sky;
    bool skipsSkin;
    std::uint64_t frame;
    std::uint32_t revision;
    std::uint32_t count;

    /// @brief GPU 枠が変わっても、直前に提出した入力の内容を照合する
    bool matches(const RayFrame &a_frame, std::uint64_t a_number, std::uint32_t a_revision) const
    {
        return a_frame.canReuse && frame + 1 == a_number && revision == a_revision &&
               meshes.lock() == a_frame.meshes && materials.lock() == a_frame.materials &&
               parameters == a_frame.parameters && sky.lock() == a_frame.sky && skipsSkin == a_frame.skipsSkin &&
               std::ranges::equal(*objects, *a_frame.objects, [](const RenderObjectData &a_left, const RenderObjectData &a_right)
               {
                   return a_left.world == a_right.world && has_same_draw_binding(a_left, a_right);
               });
    }
};

/// @brief 破棄された記録を次の履歴に含めないため、提出時にだけ採用する候補を作る
RayHistoryKey ray_history_key(const RayFrame &a_frame, std::uint64_t a_number, UINT a_revision, UINT a_count)
{
    return {a_frame.objects, a_frame.meshes, a_frame.materials, a_frame.parameters, a_frame.sky, a_frame.skipsSkin,
            a_number, a_revision, a_count};
}

/// @brief GPU 枠の完了まで Upload と Page の借用を保持する
struct MeshFrame final
{
    // 雨の遮蔽用は照明と別の領域に描く。投影物がない枠では前回の深度を使わない
    std::array<dx12::RainProjection, k_viewCount> rain{};
    std::unique_ptr<dx12::DX12GpuResource> upload;
    std::array<std::array<BufferUploadHistory, BufferCount>, k_viewCount> uploadHistory;
    bool hasPendingUploadHistory = false;
    bool hasSubmittedUploadHistory = false;
    std::vector<meshLease> meshes;
    std::vector<DrawPage> pages;
    std::unique_ptr<dx12::DX12GpuResource> skinnedUpload;
    std::vector<SkinnedGeometry> skinnedGeometries;
    std::vector<SkinnedDraw> skinnedDraws;
    // GPU の Transform 番号から Snapshot の物体へ戻す。常駐候補では両者が一致する
    std::vector<std::size_t> transformObjects;
    std::array<std::uint32_t, k_viewCount> motionOffsets{};
    std::vector<TranslucentDraw> translucentDraws;
    std::vector<SceneDebugLine> boneDebugLines;
    std::optional<dx12::DX12SkyboxUpload> skyboxUpload;
    std::shared_ptr<const dx12::DX12SceneSkybox> skybox;
    // cos、sin、鏡面強度、最大 Mip。強度 0 で Shader の Cube 参照を省く
    std::array<float, 4> specularIbl{};
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    std::optional<SelectedMesh> selected;
    LightingConstants lighting;
    std::array<std::uint32_t, k_viewCount> candidateCounts{};
    std::array<dx12::SceneRateImage, k_viewCount> shadingRateImages;
    RayFrame rays;
    SceneTextureDescriptors rayProbe;
    std::array<SceneTextureDescriptors, k_viewCount> rayDeferred;
    std::array<SceneTextureDescriptors, k_viewCount> rayPost;
    std::array<std::vector<HiZOccluder>, k_viewCount> occluders;
    std::array<std::uint32_t, k_viewCount> occlusionCellCounts{};
    std::array<math::float4x4, k_viewCount> projections;
    std::uint32_t gpuTransformCount = 0;
    std::uint32_t groupCount = 0;
    bool hasSeparateCandidates = false;
    bool usesMeshShader = false;
    bool usesDefaultMaterialOnly = false;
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
constexpr auto k_postSurfaceFormat = GpuTextureFormat::Rgba16Float;
constexpr auto k_shareFormat = GpuTextureFormat::Rgba8Unorm;
constexpr auto k_visibilityFormat = GpuTextureFormat::Rg32Uint;
constexpr std::uint32_t k_visibilityDescriptorsPerPage = 4;

struct ViewTargets final
{
    FrameGraphResourceHandle color;
    FrameGraphResourceHandle output;
    FrameGraphResourceHandle depth;
    FrameGraphResourceHandle motion;
    FrameGraphResourceHandle postSurface;
    FrameGraphResourceHandle indirectShare;
    FrameGraphResourceHandle hiZ;
    std::vector<HiZLevel> hiZLevels;
    // 前回の階層と行列を今の階層の後ろへ連結したときだけ AS に先頭位置を渡す
    std::uint32_t previousDepthOffset = 0;
    static constexpr std::size_t k_surfaceTargetCount = 6;
    std::array<FrameGraphResourceHandle, k_surfaceTargetCount + 1> gBuffer{};

    /// @brief Material Resolve と Classic で同じ順に速度を最後の出力へ追加する
    [[nodiscard]] std::span<const FrameGraphResourceHandle> geometry_targets() const noexcept
    {
        return std::span{gBuffer}.first(k_surfaceTargetCount + (motion.is_valid() ? 1 : 0));
    }

    /// @brief 照明用の材質と法線の出力先だけを列挙する
    [[nodiscard]] std::span<const FrameGraphResourceHandle> surface_targets() const noexcept
    {
        return std::span{gBuffer}.first<k_surfaceTargetCount>();
    }

    /// @brief 不透明面の法線・粗さと間接光の割合は照明結果と同じ画素を更新する
    [[nodiscard]] Result<void> describe_post_surfaces(FrameGraphBuilder &a_builder) const
    {
        if (postSurface.is_valid())
        {
            for (const auto target : {postSurface, indirectShare})
            {
                auto used = a_builder.use(target, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
                if (!used.has_value())
                {
                    return used;
                }
            }
        }
        return Result<void>::success();
    }

    /// @brief Forward は深度を書き込む面だけが同じ位置の速度を更新する
    [[nodiscard]] Result<void> bind_forward(FrameGraphContext &a_context) const
    {
        if (motion.is_valid())
        {
            return a_context.set_render_targets(std::array{color, motion, postSurface, indirectShare}, depth);
        }
        return a_context.set_render_targets(color, depth);
    }
    FrameGraphResourceHandle visibility;
};

struct DeferredCameraConstants final
{
    matrixRecord inverseView;
    std::array<float, 4> projection;
};
constexpr std::uint32_t k_deferredCameraDwordCount = sizeof(DeferredCameraConstants) / sizeof(std::uint32_t);
static_assert(k_deferredCameraDwordCount == 20);

/// @brief WARP の材質用 Sampler は Graph の全 Frame で共有し、記録開始後は書き換えない
struct MaterialFilterTable final
{
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride = 0;

    /// @brief 環境マップ用の固定 s0 を維持し、材質用には同じ定義から選択可能な 6 枠を作る
    [[nodiscard]] Result<void> create(ID3D12Device &a_device)
    {
        const auto samplers = material_samplers();
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        desc.NumDescriptors = static_cast<UINT>(samplers.size());
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        const auto hr = a_device.CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
        if (FAILED(hr))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MaterialFilterTable.heap", hr});
        }
        heap->SetName(L"CueEngine WARP Material Samplers");
        stride = a_device.GetDescriptorHandleIncrementSize(desc.Type);
        auto handle = heap->GetCPUDescriptorHandleForHeapStart();
        for (const auto &source : samplers)
        {
            D3D12_SAMPLER_DESC sampler{};
            sampler.Filter = source.filter == SamplerFilter::Anisotropic ? D3D12_FILTER_ANISOTROPIC :
                             source.filter == SamplerFilter::Linear ? D3D12_FILTER_MIN_MAG_MIP_LINEAR :
                                                                     D3D12_FILTER_MIN_MAG_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxAnisotropy = source.maxAnisotropy;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            a_device.CreateSampler(&sampler, handle);
            handle.ptr += stride;
        }
        return Result<void>::success();
    }

    /// @brief 既存の Root 番号は変更せずに WARP 用の s6 を末尾へ追加する
    void append(RootSignatureDesc &a_root) const
    {
        if (heap)
        {
            a_root.parameters.push_back({RootParameterType::SamplerTable, ShaderVisibility::Pixel, 6});
        }
    }

    /// @brief Heap 変更で以前の Table が失効するため、SRV と Sampler を同時に設定する
    void bind(ID3D12GraphicsCommandList &a_list, ID3D12DescriptorHeap *a_resources, UINT a_index,
              SceneTextureFilter a_filter) const
    {
        ID3D12DescriptorHeap *heaps[] = {a_resources, heap.Get()};
        a_list.SetDescriptorHeaps(heap ? 2 : 1, heaps);
        if (heap)
        {
            auto sampler = heap->GetGPUDescriptorHandleForHeapStart();
            sampler.ptr += static_cast<UINT64>(a_filter) * stride;
            a_list.SetGraphicsRootDescriptorTable(a_index, sampler);
        }
    }
};

/// @brief 描画 Pass 群が同じ Graph の資源と記録中の GPU 枠を参照する
struct MeshGraph final
{
    MaterialFilterTable materialFilters;
    std::shared_ptr<SceneRendererState> scene;
    // Graph が所有する後続の Readback Pass を同じ Graph の実行中だけ借用する
    dx12::DX12ScenePicking *picking = nullptr;
    std::array<std::array<FrameGraphResourceHandle, BufferCount>, k_viewCount> buffers{};
    std::array<MeshFrame, k_maxFrames> frames{};
    std::array<ViewClusters, k_viewCount> clusters{};
    std::array<ViewTargets, k_viewCount> targets{};
    FrameGraphResourceHandle shadowAtlas;
    FrameGraphResourceHandle diagnosticMask;
    SceneRenderPassOptions options;
    std::unique_ptr<ResidentMeshDraws> residentDraws;
    std::shared_ptr<const dx12::DX12SceneSkybox> submittedSkybox;
    std::uint64_t nextTopologyRevision = 0;
    dx12::SceneHistory previous;
    dx12::SceneHistory current;

    /// @brief 任意機能の生成を拒否した Device の失敗だけを、Graph の破棄後まで保持する
    [[nodiscard]] Result<void> setup_failure(OptionalPipeline a_feature, const Error &a_error)
    {
        // Shader のコンパイル失敗やリソース定義の誤りを、機器の非対応と誤認しない
        if (dx12::can_retry_graph_setup(a_error) &&
            (a_error.operation == "ID3D12Device.CreateRootSignature" ||
             a_error.operation == "ID3D12Device.CreateCommandSignature" ||
             a_error.operation == "ID3D12Device.CreateGraphicsPipelineState" ||
             a_error.operation == "ID3D12Device.CreateComputePipelineState" ||
             a_error.operation == "ID3D12Device2.CreatePipelineState"))
        {
            const std::lock_guard lock(scene->mutex);
            scene->rejectedPipeline = RejectedPipeline{a_feature, a_error};
        }
        return Result<void>::failure(a_error);
    }

    /// @brief Game View の投影だけをプレビューの出力比率に合わせる
    [[nodiscard]] float view_aspect(std::size_t a_view, const FrameGraphContext &a_context) const noexcept
    {
        const auto &views = scene->active->views;
        if (a_view == 1 && views.gameWidth && views.gameHeight)
        {
            return float(views.gameWidth) / views.gameHeight;
        }
        return float(a_context.width()) / a_context.height();
    }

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

    /// @brief 参照用の画面にはラスタ用の合成やジッターを入れず、Editor の診断表示とは独立に扱う
    [[nodiscard]] bool is_reference(std::size_t a_view) const noexcept
    {
        return options.enableRayLighting && is_visible(a_view) && scene->active->views.rayLighting.pathTracing &&
               !scene->active->views.isWireframe && (a_view != 0 || scene->active->views.primaryDisplay == SceneDisplay::Lit);
    }

    /// @brief 主 View の診断色を、後続の空や粒子などの通常描画で上書きしない
    [[nodiscard]] bool shows_mesh_data(std::size_t a_view) const noexcept
    {
        if (a_view != 0 || !is_visible(a_view))
        {
            return false;
        }
        const auto display = scene->active->views.primaryDisplay;
        return display == SceneDisplay::GBuffer || display == SceneDisplay::EntityId ||
               display == SceneDisplay::MeshletId || display == SceneDisplay::MaterialId ||
               display == SceneDisplay::Overdraw;
    }

    /// @brief Editor の選択用 Mask は重複回数の表示と排他で使用する
    [[nodiscard]] bool counts_coverage(std::size_t a_view) const noexcept
    {
        return a_view == 0 && options.enablePrimaryDebug && is_visible(a_view) &&
               scene->active->views.primaryDisplay == SceneDisplay::Overdraw;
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
    transition.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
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

/// @brief 共通の描画 API へ Material の公開世代と、同じ Frame が所有する Heap を渡す
enum class MeshBindingLayout
{
    Indexed,
    MeshShader,
    Direct,
};

/// @brief 各 PSO の Root 配置に合わせ、Texture と環境 Cube を同じ Heap から参照する
[[nodiscard]] Result<void> bind_mesh_materials(FrameGraphContext &a_context, const MeshGraph &a_graph,
                                               const MeshFrame &a_frame, MeshBindingLayout a_layout)
{
    auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
    const auto &materials = *a_frame.materials;
    auto *heap = (a_frame.lighting.flags & k_shadowEnabledMask) != 0 || a_frame.specularIbl[2] > 0.0f
        ? a_frame.shadowTextureHeap.Get() : materials.textures->heap.Get();
    if (!native || !heap || !materials.records || materials.textures->slotCount < 2)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Mesh.materials"});
    }
    const bool direct = a_layout == MeshBindingLayout::Direct;
    const bool withCube = a_layout != MeshBindingLayout::MeshShader;
    const auto materialRoot = direct ? 2u : 4u;
    const auto cubeRoot = direct ? 10u : k_meshSrvsRootIndex;
    const auto samplerRoot = withCube ? cubeRoot + 2 : k_meshCullCandidatesRootIndex + 1;
    auto result = a_context.bind_external_buffer_srv(*materials.records, materialRoot);
    if (!result.has_value())
    {
        return result;
    }

    const auto textures = materials.textures->slotCount - 1u;
    const std::array<dx12::DX12GraphicsTable, 2> tables{{
        {materialRoot + 1, 0, textures}, {cubeRoot, textures, 1}}};
    std::optional<dx12::DX12SamplerBinding> sampler;
    if (a_graph.materialFilters.heap)
    {
        sampler.emplace(*a_graph.materialFilters.heap.Get(), samplerRoot,
                        static_cast<std::uint32_t>(a_graph.scene->active->views.textureFilter));
    }
    result = native->bind_graphics_tables(*heap, std::span(tables).first(withCube ? 2 : 1),
                                           sampler ? &*sampler : nullptr);
    if (result.has_value() && withCube)
    {
        const auto parameters = std::bit_cast<std::array<std::uint32_t, 4>>(a_frame.specularIbl);
        result = a_context.set_root_constants(cubeRoot + 1, parameters);
    }
    return result;
}

/// @brief PIX の範囲は Page ごとに分割せず、同じ View の全 Mesh Dispatch を囲む
class MeshDispatchMarker final
{
  public:
    /// @brief 記録する Dispatch の種類を GPU マーカーに残す
    MeshDispatchMarker(dx12::DX12FrameGraphContext &a_context, bool a_culls) : m_context(a_context)
    {
#if !defined(CUE_SHIPPING)
        PIXBeginEvent(&m_context.command_list(), PIX_COLOR_DEFAULT, "%s",
                      a_culls ? "Scene.MeshShader.CullDispatch" : "Scene.MeshShader.Dispatch");
#else
        (void)a_culls;
#endif
    }
    /// @brief 記録途中で失敗した場合もマーカーを閉じる
    ~MeshDispatchMarker()
    {
#if !defined(CUE_SHIPPING)
        PIXEndEvent(&m_context.command_list());
#endif
    }
    /// @brief 同じマーカーを複数回閉じないようにする
    MeshDispatchMarker(const MeshDispatchMarker &) = delete;
    /// @brief 記録先の差し替えを禁止する
    MeshDispatchMarker &operator=(const MeshDispatchMarker &) = delete;

  private:
    dx12::DX12FrameGraphContext &m_context;
};

// ParticleRecord の描画用 6 行、イベント用 2 行。寿命テーブルは別の SRV へ置く
inline constexpr std::uint32_t k_effectParticleStride = 128;
inline constexpr std::uint32_t k_effectComputeConstants = 41;
// 形状は下位 16 bit に置き、同じ定数の上位に挙動の Flag を渡す。Root UAV を含めて 64 DWORD 以内に収める
inline constexpr std::uint32_t k_effectFloorCollision = 1u << 16;
static_assert(k_effectComputeConstants + 2 <= 64);
inline constexpr std::uint32_t k_effectOrderConstants = 20;
inline constexpr std::uint64_t k_effectOrderEntryBytes = 2 * sizeof(std::uint32_t);
inline constexpr std::uint32_t k_effectOrderGroupSize = 256;
inline constexpr std::uint32_t k_effectDrawConstants = 36;
inline constexpr std::size_t k_effectPreviewIndex = 2;
inline constexpr std::uint32_t k_effectPreviewConstants = 28;
// 各 Spot は位置と照射角で 2 Record を使う。Scene の Light Buffer とは別に所有する
inline constexpr std::size_t k_effectPreviewLightRecords = k_maxViewEffectEmitters * 2;

#include "DX12EffectGeometry.inl"
struct EffectInputs;

/// @brief Scene/Game View は同じ粒子列を参照し、透過描画の粒子順は各 View が個別に保持する
struct ParticleGraph final
{
    std::array<std::array<std::shared_ptr<EffectInputs>, k_maxFrames>, 2> inputs{};
    std::array<std::vector<RenderEffectEmitter>, 2> visible;
    std::shared_ptr<MeshGraph> scene;
    std::array<FrameGraphResourceHandle, 2> particles{};
    std::array<FrameGraphResourceHandle, 3> order{};
    std::array<FrameGraphResourceHandle, 3> accumulation{};
    std::array<FrameGraphResourceHandle, 2> baseColor{};
    FrameGraphResourceHandle previewColor;
    FrameGraphResourceHandle previewLights;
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

/// @brief GPU 枠の確保時点では距離選別前のため、発生総数と View 予算の小さい方を上限にする
[[nodiscard]] std::uint32_t effect_buffer_capacity(const ParticleGraph &a_graph, bool a_preview) noexcept
{
    const auto &views = a_graph.scene->scene->active->views;
    if (a_preview && !views.effectPreviewCamera)
    {
        return 0;
    }
    const auto count = effect_particle_count(effect_emitters(a_graph, a_preview));
    return a_preview ? count : (std::min)(count, views.effectParticleBudget);
}

/// @brief GPU の解析入力を有限値に限定し、粒子速度・経過時間の積も Float 範囲に収める
[[nodiscard]] bool is_valid_effect_emitter(const RenderEffectEmitter &a_emitter) noexcept
{
    const auto directionLength = math::dot(a_emitter.direction, a_emitter.direction);
    return math::is_finite(a_emitter.origin) && math::is_finite(a_emitter.direction) &&
           std::isfinite(directionLength) && directionLength > 1.0e-8f &&
           std::isfinite(a_emitter.ageSeconds) && a_emitter.ageSeconds >= 0.0f &&
           std::isfinite(a_emitter.elapsedSeconds) &&
           std::abs(a_emitter.elapsedSeconds) <= (std::numeric_limits<float>::max)() &&
           std::isfinite(a_emitter.lifetimeSeconds) && a_emitter.lifetimeSeconds > 0.0f &&
           a_emitter.lifetimeSeconds <= 3600.0f &&
           std::isfinite(a_emitter.speed) && a_emitter.speed >= 0.0f &&
           std::isfinite(a_emitter.size) && a_emitter.size > 0.0f &&
           is_valid_effect_playback(a_emitter.playback) && is_valid_effect_motion(a_emitter.motion) &&
           is_valid_effect_particle_settings(a_emitter.particles) &&
           is_valid_effect_advanced_settings(a_emitter.advanced) && is_valid_effect_table(a_emitter) &&
           std::ranges::all_of(a_emitter.particleSizeCurve, [](float a_value)
           {
               return a_value >= 0.0f && a_value <= 100.0f;
           }) &&
           std::ranges::all_of(a_emitter.particleGradient, [](const auto &a_tint)
           {
               return std::ranges::all_of(a_tint, [](float a_value)
               {
                   return a_value >= 0.0f && a_value <= 1.0f;
               });
           }) &&
           is_valid_effect_blend_mode(a_emitter.blendMode) &&
           is_valid_effect_render_mode(a_emitter.renderMode) &&
           double(a_emitter.speed) * a_emitter.lifetimeSeconds < (std::numeric_limits<float>::max)() / 4.0 &&
           std::ranges::all_of(a_emitter.color, [](float a_value)
           {
               return std::isfinite(a_value) && a_value >= 0.0f && a_value <= 1.0f;
           });
}

/// @brief Preview の照明係数はゲームの設定から独立しており、空の粒子列でも検査する
[[nodiscard]] bool is_valid_effect_preview(const SceneRenderViews &a_views) noexcept
{
    const auto &preview = a_views.effectPreview;
    const auto validColor = [](float a_value) { return a_value >= 0.0f && a_value <= 1.0f; };
    return preview.floorMode < 4 && std::ranges::all_of(preview.background, validColor) &&
           std::ranges::all_of(preview.floorColor, validColor) &&
           preview.gridSpacing >= 0.001f && preview.gridSpacing <= 10000.0f &&
           preview.bloom >= 0.0f && preview.bloom <= 1000.0f &&
           preview.ambient >= 0.0f && preview.ambient <= 1000.0f &&
           a_views.effectPreviewLights.size() + a_views.effectPreviewSpotLights.size() <= k_maxViewEffectEmitters &&
           std::ranges::all_of(a_views.effectPreviewLights, is_valid_render_point_light) &&
           std::ranges::all_of(a_views.effectPreviewSpotLights, is_valid_render_spot_light);
}

/// @brief Preview Camera を Scene/Game の Camera と独立して選ぶ
[[nodiscard]] const RenderCameraData *effect_camera(const ParticleGraph &a_graph, std::size_t a_view) noexcept
{
    if (a_view != k_effectPreviewIndex)
    {
        return a_graph.scene->is_reference(a_view) ? nullptr : a_graph.scene->camera(a_view);
    }
    const auto &camera = a_graph.scene->scene->active->views.effectPreviewCamera;
    return camera ? &*camera : nullptr;
}

#include "DX12EffectBudget.inl"
#include "DX12EffectInputs.inl"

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
    {
        return Result<meshLease>::failure(*status.try_error());
    }
    if (*status.try_value() == MeshStatus::Uploading)
    {
        return Result<meshLease>::success(nullptr);
    }
    auto lease = a_pool.acquire(a_handle);
    if (!lease.has_value())
    {
        status = a_pool.status(a_handle);
        if (status.has_value() && *status.try_value() == MeshStatus::Uploading)
        {
            return Result<meshLease>::success(nullptr);
        }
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

/// @brief 奥行きを対数分割し、CPU と GPU が同じ浮動小数点の境界で判定できるようにする
[[nodiscard]] std::array<float, k_depthBins - 1> depth_batch_limits(const RenderCameraData *a_camera, bool a_enabled)
{
    std::array<float, k_depthBins - 1> limits{};
    if (a_enabled && a_camera && a_camera->nearClip > 0 && a_camera->nearClip < a_camera->farClip)
    {
        const auto ratio = static_cast<double>(a_camera->farClip) / a_camera->nearClip;
        for (std::size_t index = 0; index < limits.size(); ++index)
        {
            const auto exponent = static_cast<double>(index + 1) / k_depthBins;
            limits[index] = static_cast<float>(a_camera->nearClip * std::pow(ratio, exponent));
        }
    }
    return limits;
}

/// @brief GPU と同じ Page・深度順で Batch を展開し、一つのコマンドで同じ Mesh を描く
[[nodiscard]] CpuIndirectDraws build_cpu_indirect_draws(std::span<const Candidate> a_candidates,
                                                       std::span<const matrixRecord> a_transforms,
                                                       std::span<const MeshRange> a_ranges,
                                                       std::span<const DrawPage> a_pages,
                                                       std::span<const MeshletRange> a_meshletRanges,
                                                       bool a_cullsMeshletsOnGpu,
                                                       const std::array<float, k_depthBins - 1> &a_limits,
                                                       bool a_collectStatistics)
{
    const auto batch_index = [&](const Candidate &a_candidate)
    {
        const auto &matrix = a_transforms[a_candidate.transformIndex];
        if (a_limits.front() > 0.0f)
        {
            const auto end = std::upper_bound(a_limits.begin(), a_limits.end(), matrix[15]);
            return a_candidate.groupIndex * k_depthBins + static_cast<std::uint32_t>(end - a_limits.begin());
        }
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
    draws.commandCounts.resize(a_pages.size() * (a_collectStatistics ? 5u : 1u));
    if (!a_meshletRanges.empty())
    {
        draws.meshArguments.resize(reservedCount);
        draws.meshCommandCounts.reserve(a_pages.size());
    }
    std::size_t pageIndex = 0;
    for (const auto &page : a_pages)
    {
        std::uint64_t triangles = 0;
        std::uint64_t submittedMeshlets = 0;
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
                if (a_collectStatistics)
                {
                    triangles += std::uint64_t{range.indexCount / 3u} * batch.count;
                }
                const auto meshlets = a_meshletRanges.empty() ? MeshletRange{} : a_meshletRanges[groupIndex];
                // 既存の Batch ごとに一つ生成し、GPU の Grid 上限を超える Batch は Indexed Draw に渡す
                if (meshlets.meshletCount != 0 && batch.count <= k_maxMeshDispatchGroups / meshlets.meshletCount)
                {
                    const auto groups = batch.count * meshlets.meshletCount;
                    submittedMeshlets += groups;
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
        draws.commandCounts[pageIndex] = commandCount;
        if (a_collectStatistics)
        {
            const auto offset = a_pages.size() + pageIndex * 4;
            draws.commandCounts[offset] = instanceOffset - page.gpu.firstCommand;
            draws.commandCounts[offset + 1] = static_cast<std::uint32_t>((std::min<std::uint64_t>)(submittedMeshlets, UINT32_MAX));
            draws.commandCounts[offset + 2] = static_cast<std::uint32_t>((std::min<std::uint64_t>)(triangles, UINT32_MAX));
            draws.commandCounts[offset + 3] = commandCount + meshCommandCount;
        }
        ++pageIndex;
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
    std::shared_ptr<const AnimationLayers> layers;
    double layerSeconds = 0.0;
    std::shared_ptr<const AnimationPoseSequence> interruptedPose;
    AnimationMotion motion;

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
    result.motion = a_frame->motion;
    if (playback.layers)
    {
        result.layers = playback.layers;
        result.layerSeconds = a_frame->layerOffsetSeconds + elapsed;
    }
    if (playback.fromClip && *playback.fromClip < a_skin.clips.size() &&
        elapsed < playback.transitionSeconds)
    {
        result.interruptedPose = a_frame->interruptedPose;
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
    struct PoseRecord final
    {
        std::uint64_t offset;
        MeshSphere bounds;
    };
    std::map<SkinPoseKey, PoseRecord> paletteOffsets;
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
        const auto [palette, isNewPose] =
            paletteOffsets.try_emplace(key, PoseRecord{palettes.size() * sizeof(LightingTransform), {}});
        if (isNewPose || boneObject == &object)
        {
            pose.resize(skin.joints.size());
            std::optional<AnimationTransitionSample> transition;
            if (key.weight < 1.0f)
            {
                transition = AnimationTransitionSample{key.fromClip, key.fromSeconds, key.weight};
                if (key.interruptedPose)
                {
                    transition->interruptedPose = *key.interruptedPose;
                }
            }
            const auto layers = key.layers ? std::span<const AnimationLayer>(*key.layers) : std::span<const AnimationLayer>{};
            auto sampled = asset->skin.animation->sample(key.clip, key.seconds, pose, transition, layers, key.layerSeconds, key.motion);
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
                auto bounds = asset->skin.unweighted;
                for (std::size_t index = 0; index < pose.size(); ++index)
                {
                    // Cue は行 Vector を使い、基準頂点を Joint 座標へ戻してからその姿勢を適用する
                    const auto deform = skin.joints[index].inverseBind * pose[index];
                    if (!math::is_finite(deform))
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Skin.palette"});
                    }
                    palettes.push_back(make_lighting_transform(deform));
                    bounds.extend(asset->skin.jointBounds[index], deform);
                }
                palette->second.bounds = bounds.sphere();
            }
        }
        const auto offset = objects.size() * sizeof(std::array<SkinnedObjectRecord, k_viewCount>);
        auto &records = objects.emplace_back();
        auto world = make_lighting_transform(object.world);
        if (active.views.primaryDisplay == SceneDisplay::EntityId)
        {
            set_entity_color(world, active.snapshot, static_cast<std::size_t>(&object - active.snapshot.objects.data()));
        }
        std::uint32_t viewMask = 0;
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
                // カメラで除外した個体も投影元になれるため、Draw を残して表示対象 View だけを絞る
                if (active.views.frustumCulling == SceneFrustumCulling::Off ||
                    !outside_frustum(palette->second.bounds, wvp))
                {
                    viewMask |= 1u << view;
                }
            }
        }
        const auto &range = lease->draw_range();
        const auto append = [&](MeshIndexRange a_indices, const SceneMeshSection *a_section)
        {
            const auto material = resolve_material(object, a_section);
            const auto materialId = material ? a_frame.materials->ids.find(*material)->second : 0u;
            const auto &origin = object.world.values[3];
            a_frame.skinnedDraws.push_back({entry->second, a_indices, materialId, offset, palette->second.offset,
                {origin[0], origin[1], origin[2]}, static_cast<std::size_t>(&object - active.snapshot.objects.data()),
                palette->second.bounds, viewMask});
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
                // 全件作り直す出力だけを再利用する。部分更新する Transform や入力表は対象外
                const bool scratch = spec.desc.isUnorderedAccess && index != Transforms;
                // 別 View の GPU アドレスを維持して、GPU 枠ごとに必要な分だけ確保する
                auto created = a_builder.create_growing_buffer(name, spec.desc,
                    [scene = m_graph->scene, buffer = static_cast<Buffer>(index)]() noexcept
                    {
                        return required_buffer_size(*scene, buffer);
                    }, scratch);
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
            {
                return used;
            }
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
                for (const auto buffer : {MeshletRanges, MeshArguments, MeshCommandCounts, MeshletLocalEyes, MeshletOutput})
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
        // 記録後に別の Pass が失敗した場合は、前回提出した姿勢を維持する
        m_graph->previous = std::move(m_graph->current);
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
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.context"});
        }
        auto &frame = m_graph->frames[a_context.frame_index()];
        frame.hasPendingUploadHistory = false;
        // Graph が同じ GPU 枠の Fence を待った後なので、前回の Page を返せる
        if (m_graph->picking)
        {
            m_graph->picking->collect(a_context.frame_index());
        }
        frame.transformObjects.clear();
        frame.motionOffsets = {};
        m_graph->current = {};
        frame.rays.leases.clear();
        frame.rays.surfaceUpload.reset();
        frame.rays.shade = false;
        frame.rays.sky.reset();
        frame.rays.probes.reset();
        frame.rays.prepared = false;
        const auto &activeFrame = m_graph->scene->active;
        if (!activeFrame || !frame.rays.submitted || !uses_ray_lighting(activeFrame->views.rayLighting))
        {
            frame.rays = {};
        }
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
        if (!scene.active)
        {
            m_graph->residentDraws.reset();
            return Result<void>::success();
        }
        const auto &views = scene.active->views;
        auto &current = m_graph->current;
        current.number = scene.active->frameNumber;
        current.settings = views.postProcess;
        current.lighting = views.lightingMode;
        current.mesh = views.meshMode;
        current.geometry = views.geometryMode;
        const bool usesGpuSelection = uses_gpu_selection(views);
        // Page と Material は共有する。Camera と視錐台判定は View ごとに独立させる
        MeshViewInputs viewInputs;
        auto &[cameras, projections, billboardBases, activeViewMask] = viewInputs;
        // 常駐 Transform の比較対象には Object ID が含まれないため、識別色の表示中は毎回詰める
        bool canUseGpuTransforms = usesGpuSelection && views.primaryDisplay != SceneDisplay::EntityId;
        const bool post = m_graph->options.enablePostProcessing;
        const auto &settings = views.postProcess;
        const float scale = settings.dynamicResolution
            ? std::clamp(views.dynamicScale, settings.minimumRenderScale, settings.renderScale) : settings.renderScale;
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            auto &sample = current.views[view];
            sample.display = view == 0 ? views.primaryDisplay : SceneDisplay::Lit;
            // 診断用の ID や重複回数を拡大補間しない。速度だけは内部画素の移動を確認できる
            const bool scaled = post && (sample.display == SceneDisplay::Lit || sample.display == SceneDisplay::Motion);
            const auto pixels = [&](std::uint32_t a_size)
            {
                return scaled ? (std::max)(1u, static_cast<std::uint32_t>(std::round(a_size * scale))) : a_size;
            };
            sample.width = pixels(a_context.width());
            sample.height = pixels(a_context.height());
            // 共通の最大寸法を超えた分はプレビューとして縮小し、製品 App では実解像度で描画する
            if (view == 1 && scaled && views.gameWidth && views.gameHeight)
            {
                const auto limit = (std::min)({1.0f, float(a_context.width()) / views.gameWidth,
                                                float(a_context.height()) / views.gameHeight});
                sample.width = pixels((std::max)(1u, std::uint32_t(views.gameWidth * limit)));
                sample.height = pixels((std::max)(1u, std::uint32_t(views.gameHeight * limit)));
            }
            // Mesh がなくても空や霧を再構成できるように View の投影を先に確定する
            const auto *camera = m_graph->camera(view);
            if (camera)
            {
                auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                          m_graph->view_aspect(view, a_context),
                                                          camera->nearClip, camera->farClip);
                if (!projection.has_value())
                {
                    return Result<void>::failure(*projection.try_error());
                }
                cameras[view] = camera;
                projections[view] = projection.take_value();
                if (post && !m_graph->is_reference(view) && settings.temporalSmoothing && settings.distortion == 0 &&
                    settings.rain == 0 &&
                    sample.display == SceneDisplay::Lit)
                {
                    sample.jitter = dx12::scene_jitter(current.number, sample.width, sample.height);
                    dx12::jitter_projection(projections[view], sample.jitter);
                }
                current.begin_view(view, m_graph->previous, views, *camera, projections[view], post);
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
        if (scene.active->snapshot.objects.empty())
        {
            m_graph->residentDraws.reset();
            return Result<void>::success();
        }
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
            frame.specularIbl[2] > 0.0f || (m_graph->options.enableRayLighting && views.rayLighting.diffuseGi))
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
        if (activeViewMask == 0)
        {
            return Result<void>::success();
        }
        if (!snapshot.decals.empty())
        {
            frame.lighting.flags |= k_decalsEnabled;
        }
        // ライトなしでも遮蔽の診断と反射にはワールド法線が要る
        if (post && (settings.ambientOcclusion > 0 || settings.reflections > 0 || settings.weather.rainfall > 0 ||
                     views.primaryDisplay == SceneDisplay::Occlusion))
        {
            frame.lighting.flags |= k_screenBasis;
        }
        const bool tracksMotion = current.views[0].hasMotion || current.views[1].hasMotion;
        if (tracksMotion)
        {
            current.capture(snapshot);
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
        // スキンの姿勢は毎 Frame 別途更新し、静的区画と透明区画の入力だけを再利用する
        const ResidentMeshKey residentKey{activeViewMask, frame.meshletCullFlags, requestsMeshShader, buildsHiZ,
            views.useBillboardLod, views.useAuthoredLods, views.lod, hasSkinnedMeshes,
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
                prepared.lightingTransforms.size() == snapshot.objects.size() &&
                prepared.billboards.size() == snapshot.objects.size() && !prepared.draws.candidates.empty())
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
                next->translucentDraws = frame.translucentDraws;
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
                frame.translucentDraws = resident->translucentDraws;
                // 深度ソートの中心は毎回、現在の Object 姿勢で計算する。View ごとの順序は透明 Pass が決める
                for (auto &draw : frame.translucentDraws)
                {
                    draw.world = snapshot.objects[draw.objectIndex].world;
                    const auto center = math::transform_point(draw.localCenter, draw.world);
                    draw.worldCenter = center.has_value() ? *center.try_value() : math::float3{};
                }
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

        // 骨格の Palette Offset は毎 Frame 作り直すため、常駐する静的 Draw に含めない
        if (hasSkinnedMeshes && residentKey.outlinedObject && cameras[0])
        {
            for (const auto &draw : frame.skinnedDraws)
            {
                if (draw.objectIndex != *residentKey.outlinedObject || (draw.viewMask & 1u) == 0)
                {
                    continue;
                }
                const auto &object = snapshot.objects[draw.objectIndex];
                if (!frame.selected)
                {
                    const auto wvp = object.world * cameras[0]->view * projections[0];
                    frame.selected = SelectedMesh{0, pack_scene_matrix(wvp), {}, draw.geometryIndex, draw.paletteOffset};
                }
                const auto alpha = object.baseColorOverride
                    ? (*object.baseColorOverride)[3] : frame.materials->values[draw.materialId].baseColor[3];
                frame.selected->draws.push_back({draw.indices, draw.materialId, alpha});
            }
        }
        const auto &draws = resident ? resident->draws : prepared.draws;
        const auto &[candidates, candidateBounds, meshRanges, meshletRanges, sortedGpuInputs, pages] = draws;
        // 登録済みでも使われない材質があるので、常駐候補を再利用した場合も今回の描画対象で判定する
        frame.usesDefaultMaterialOnly = scene.resources->device.is_warp() &&
            std::ranges::all_of(candidates, [](const Candidate &a_candidate) { return a_candidate.materialId == 0; });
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
        lights.reserve(light_record_count(snapshot) + decal_record_count(snapshot) + (hasDiffuseIbl ? k_diffuseIblRecords : 0u));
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
        for (const auto &light : snapshot.spotLights)
        {
            lights.push_back({light.direction, light.cosOuterAngle, {light.cosInnerAngle, 0.0f, 0.0f}, 0.0f});
        }
        if (hasDiffuseIbl)
        {
            // 差分転送する光源と SH の後ろに別の Pass が影データを書き込む
            const auto &sh = *views.diffuseIbl;
            for (std::size_t index = 0; index + 1 < sh.size(); index += 2)
            {
                lights.push_back({sh[index], 0.0f, sh[index + 1], 0.0f});
            }
            lights.push_back({sh.back(), 0.0f,
                              {std::cos(views.skyboxRotationRadians), std::sin(views.skyboxRotationRadians),
                               views.diffuseIblIntensity}, 0.0f});
        }
        if (!snapshot.decals.empty())
        {
            lights.push_back({{}, static_cast<float>(snapshot.decals.size()), {}, 0.0f});
            for (const auto &decal : snapshot.decals)
            {
                append_decal(lights, decal, frame.materials->ids.find(decal.materialId)->second);
            }
        }
        // 既存の SRV の末尾へ前回の WVP を連結し、MS の Root Signature は 64 DWORD 内に保つ
        std::vector<LightingTransform> withMotion;
        std::span<const LightingTransform> shaderTransforms{lightingTransforms};
        if (tracksMotion && !lightingTransforms.empty())
        {
            withMotion.reserve(lightingTransforms.size() * (1 + m_graph->view_count()));
            withMotion.assign(lightingTransforms.begin(), lightingTransforms.end());
            for (std::size_t view = 0; view < m_graph->view_count(); ++view)
            {
                if (!current.views[view].canReproject)
                {
                    continue;
                }
                frame.motionOffsets[view] = static_cast<std::uint32_t>(withMotion.size());
                for (std::size_t i = 0; i < lightingTransforms.size(); ++i)
                {
                    const auto object = resident ? i : frame.transformObjects[i];
                    const auto *last = current.previous_object(m_graph->previous, snapshot, object);
                    LightingTransform prior{math::float4x4::zero()};
                    // Billboard へ差し替えた Quad や新規物体では前の形状を対応付けない
                    if (last && snapshot.objects[object].world == lightingTransforms[i].world)
                    {
                        prior.world = last->world * m_graph->previous.views[view].viewProjection;
                    }
                    withMotion.push_back(prior);
                }
            }
            shaderTransforms = withMotion;
        }
        const std::array payloads = {std::as_bytes(std::span<const MeshRange>{meshRanges}),
                                     std::as_bytes(std::span<const Page>{pages}),
                                     std::as_bytes(shaderTransforms),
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
            capacity += m_graph->view_count() * (required_buffer_size(scene, MeshletLocalEyes) +
                                                 required_buffer_size(scene, MeshletOutput));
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
            {
                return Result<void>::failure(*created.try_error());
            }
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
            auto copied = a_context.copy_upload_buffer(*frame.upload, a_target, a_payload.size(), offset,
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
                if (native->captures_statistics())
                {
                    // GPU が加算した値は差分転送の比較対象にせず、計測する View ごとに必ずゼロへ戻す
                    constexpr std::array<std::uint32_t, 2> zero{};
                    copied = upload(view, MeshletOutput, std::as_bytes(std::span{zero}), false);
                    if (!copied.has_value())
                    {
                        return copied;
                    }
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
                const auto limits = depth_batch_limits(cameras[view], views.useLogDepthBatches);
                const auto draws = build_cpu_indirect_draws(viewCandidates, transforms[view], meshRanges, frame.pages,
                                                           meshletRanges, frame.meshletCullFlags != 0, limits,
                                                           native->captures_statistics());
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
        const bool tracksMotion = m_graph->current.views[0].hasMotion || m_graph->current.views[1].hasMotion;
        const bool keepsWorldTransforms = tracksMotion || !snapshot.decals.empty() || usesGpuSelection || uses_gpu_cells(views) ||
                                          (views.useTemporalHiZ && uses_gpu_hiz(views)) ||
                                          views.primaryDisplay == SceneDisplay::Normal ||
                                          views.primaryDisplay == SceneDisplay::EntityId ||
                                          views.primaryDisplay == SceneDisplay::Tangent ||
                                          views.primaryDisplay == SceneDisplay::GBuffer ||
            (frame.lighting.flags & (k_lightingEnabled | k_screenBasis)) != 0;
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
        const auto addTransforms = [&](std::size_t a_object, const math::float4x4 &a_world,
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
                if (views.primaryDisplay == SceneDisplay::EntityId)
                {
                    set_entity_color(lightingTransforms.back(), snapshot, a_object);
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
                    // GPU 選別時だけ未使用の Transform 枠を残し、常駐候補の添字と Object の添字を一致させる
                    if (a_prepared.canStayResident)
                    {
                        std::array<math::float4x4, k_viewCount> matrices{};
                        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
                        {
                            if (cameras[view])
                            {
                                matrices[view] = object.world * cameras[view]->view * projections[view];
                            }
                        }
                        a_prepared.billboards.emplace_back();
                        addTransforms(objectIndex, object.world, matrices);
                        if (views.primaryPick || tracksMotion)
                        {
                            frame.transformObjects.push_back(objectIndex);
                        }
                    }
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
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.mesh_id"});
                    }
                    handle = asset->second.geometry->handle;
                    entry->second.asset = &asset->second;
                }
                auto acquired = acquire_ready(*scene.meshes, handle);
                if (!acquired.has_value())
                {
                    return Result<void>::failure(*acquired.try_error());
                }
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
            {
                continue;
            }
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
                                const auto transform = addTransforms(objectIndex, *world, quadMatrices);
                                if (views.primaryPick || tracksMotion)
                                {
                                    frame.transformObjects.push_back(objectIndex);
                                }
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
            const auto transformIndex = addTransforms(objectIndex, object.world, matrices);
            if (views.primaryPick || tracksMotion)
            {
                frame.transformObjects.push_back(objectIndex);
            }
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
                        worldCenter.has_value() ? *worldCenter.try_value() : math::float3{}, objectIndex, center});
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
            report_log("SceneRenderer", "LOD を含む描画グループ数が 1D Dispatch の上限を超えました。"
                                        "複数回への分割は未対応です。", LogLevel::Warning);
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
        {
            pages.push_back(page.gpu);
        }
        for (auto &candidate : candidates)
        {
            candidate.groupIndex = remap[candidate.groupIndex];
        }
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
    [[nodiscard]] math::float4x4 projection(std::uint32_t a_tileSize) const noexcept
    {
        constexpr double k_minExtent = 0.01;
        auto result = math::float4x4::zero();
        for (std::size_t axis = 0; axis < m_axes.size(); ++axis)
        {
            const auto center = std::midpoint(m_lower[axis], m_upper[axis]);
            const auto extent = (std::max)(m_upper[axis] - m_lower[axis], k_minExtent);
            // PCF の周辺サンプルが Map 内に収まり、深度端でも丸めによる欠けが出ない余白を取る
            const auto padded = extent * (1.0 + 4.0 / a_tileSize);
            const auto scale = (axis == 2 ? 1.0 : 2.0) / padded;
            result.values[0][axis] = static_cast<float>(m_axes[axis].x * scale);
            result.values[1][axis] = static_cast<float>(m_axes[axis].y * scale);
            result.values[2][axis] = static_cast<float>(m_axes[axis].z * scale);
            result.values[3][axis] = static_cast<float>((axis == 2 ? 0.5 : 0.0) - center * scale);
        }
        result.values[3][3] = 1.0f;
        return result;
    }

    /// @brief カメラから分割距離までの視錐台を球で囲み、XY のみを Texel 境界に揃える
    /// 画面外の投影物も含めるため、光の進行方向には全体の範囲を使う
    [[nodiscard]] math::float4x4 cascade(const math::float4x4 &a_cameraWorld, double a_extent,
                                          double a_distance, std::uint32_t a_size) const noexcept
    {
        auto result = projection(a_size);
        const auto &world = a_cameraWorld.values;
        const auto reach = a_distance * 0.5;
        const math::double3 center{world[3][0] - reach * world[2][0], world[3][1] - reach * world[2][1],
                                   world[3][2] - reach * world[2][2]};
        const auto radius = a_extent * (1.0 + 4.0 / a_size);
        const auto texel = radius * 2.0 / a_size;
        for (std::size_t axis = 0; axis < 2; ++axis)
        {
            const auto &basis = m_axes[axis];
            const auto snapped = std::round(math::dot(basis, center) / texel) * texel;
            result.values[0][axis] = static_cast<float>(basis.x / radius);
            result.values[1][axis] = static_cast<float>(basis.y / radius);
            result.values[2][axis] = static_cast<float>(basis.z / radius);
            result.values[3][axis] = static_cast<float>(-snapped / radius);
        }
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

/// @brief 影と選択 Mask の追加 Root Parameter に Forward と同じ重み・同じ GPU 枠の姿勢を接続する
void add_skin_parameters(RootSignatureDesc &a_root)
{
    a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Vertex, 72});
    a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Vertex, 73});
}

/// @brief 補助 Pass でも元 Mesh を VB の先頭とし、SV_VertexID と Influence の番号を一致させる
Result<void> bind_skin_depth(FrameGraphContext &a_context, const MeshFrame &a_frame,
                             std::size_t a_geometry, std::uint64_t a_paletteOffset)
{
    const auto &geometry = a_frame.skinnedGeometries[a_geometry];
    auto bound = a_context.bind_mesh(geometry.mesh->draw_range(), MeshVertexOrigin::Mesh);
    if (!bound.has_value())
    {
        return bound;
    }
    bound = a_context.bind_external_buffer_srv(*geometry.asset->skin.influences, 3);
    if (!bound.has_value())
    {
        return bound;
    }
    return a_context.bind_external_buffer_srv(*a_frame.skinnedUpload, 4, a_paletteOffset);
}

/// @brief アトラスの深度を光源ごとの Tile に描き、両 View の Forward と Deferred で共有する
class SceneShadowPass final : public FrameGraphPass
{
    friend class SceneRayPreparePass;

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
        // DSV と SRV の両方を張り、深度パスから照明へ FrameGraph の Barrier で受け渡す
        GpuTexture2DDesc depth;
        // 他の Pass の SRV 契約を維持し、影なし専用 Graph は 1 画素の白深度を使用する
        depth.width = m_graph->options.enableShadowAtlas ? k_shadowAtlasWidth : 1;
        depth.height = m_graph->options.enableShadowAtlas ? k_shadowTileSize + k_pointShadowTileSize : 1;
        depth.format = GpuTextureFormat::D32Float;
        depth.isDepthStencil = true;
        depth.isShaderReadable = true;
        auto texture = a_builder.create_transient_texture2d("Scene.Shadows.Atlas", depth);
        if (!texture.has_value())
        {
            return Result<void>::failure(*texture.try_error());
        }
        m_graph->shadowAtlas = texture.take_value();
        if (!m_graph->options.enableShadowAtlas)
        {
            return Result<void>::success();
        }

        RootSignatureDesc signature;
        signature.name = "Scene.Shadows.Root";
        const auto textureSlots = m_graph->scene->texturePool.slot_count();
        signature.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 16},
                                {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, 5},
                                {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots}};
        signature.samplers = material_samplers();
        auto skinSignature = signature;
        skinSignature.name = "Scene.Shadows.Skin.Root";
        add_skin_parameters(skinSignature);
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
        auto skinPipeline = pipeline;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        auto skinRoot = a_builder.create_root_signature(std::move(skinSignature));
        auto skinVertex = a_builder.create_shader_blob({"Scene.Shadows.Skin.Vertex", "Hlsl/DirectionalShadow.hlsl",
                                                       "vs_skin_shadow", ShaderStage::Vertex});
        if (!skinRoot.has_value() || !skinVertex.has_value())
        {
            return Result<void>::failure(!skinRoot.has_value() ? *skinRoot.try_error() : *skinVertex.try_error());
        }
        skinPipeline.name = "Scene.Shadows.Skin.Pipeline";
        skinPipeline.rootSignature = skinRoot.take_value();
        skinPipeline.vertexShader = skinVertex.take_value();
        auto skinned = a_builder.create_graphics_pipeline(std::move(skinPipeline));
        if (!skinned.has_value())
        {
            return Result<void>::failure(*skinned.try_error());
        }
        m_skinPipeline = skinned.take_value();
        return Result<void>::success();
    }

    /// @brief Scene.Upload が書いた光源と SH の後ろに影の一覧を追記し、両 View の照明へ渡す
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
        frame.rain = {};
        const bool rain = scene.active && m_graph->options.enablePostProcessing &&
                          scene.active->views.postProcess.weather.rainfall > 0.0f;
        if (!m_graph->options.enableShadowAtlas)
        {
            const bool requested = rain || (scene.active &&
                (scene.active->views.showShadowAtlas ||
                 std::ranges::any_of(scene.active->snapshot.directionalLights, casts_directional_shadow) ||
                 std::ranges::any_of(scene.active->snapshot.spotLights, casts_spot_shadow) ||
                 std::ranges::any_of(scene.active->snapshot.pointLights, casts_point_shadow)));
            if (requested && !m_warnedDisabled)
            {
                report_log("SceneRenderer", "Shadow Atlas を省略したため、影・雨の遮蔽・Atlas 表示は無効です。"
                                            "有効にするには Graph の再構成が必要です。", LogLevel::Warning);
            }
            m_warnedDisabled = requested;
            return a_context.clear_depth(m_graph->shadowAtlas, 1.0f);
        }
        // 半透明やスキニングの受光面が残るときは、画面外にある静的 Mesh の影も必要になる
        if (!scene.active || !frame.materials ||
            (!rain && frame.skinnedDraws.empty() && frame.translucentDraws.empty() &&
             std::ranges::all_of(frame.candidateCounts, [](std::uint32_t a_count) { return a_count == 0; })))
        {
            return Result<void>::success();
        }
        const auto &snapshot = scene.active->snapshot;
        const auto &views = scene.active->views;
        const auto &settings = views.shadows;
        // 半透明やスキン等の通常経路には従来の Atlas を残す
        const auto sunCount =
            static_cast<std::size_t>(std::ranges::count_if(snapshot.directionalLights, casts_directional_shadow));
        const auto spotCount = (std::min)(k_maxSpotShadowCount,
            static_cast<std::size_t>(std::ranges::count_if(snapshot.spotLights, casts_spot_shadow)));
        const auto pointCount = (std::min)(k_maxPointShadowCount,
            static_cast<std::size_t>(std::ranges::count_if(snapshot.pointLights, casts_point_shadow)));
        if (!rain && sunCount == 0 && spotCount == 0 && pointCount == 0)
        {
            return Result<void>::success();
        }

        // 画面外の物体も含めて Mesh を一度だけ借り、平行光ごとに異なる投影範囲を求める
        std::vector<DirectionalShadowBounds> bounds;
        if (sunCount > 0)
        {
            bounds.reserve(sunCount);
            for (const auto &sun : snapshot.directionalLights)
            {
                if (casts_directional_shadow(sun))
                {
                    bounds.emplace_back(sun.direction);
                }
            }
        }
        // 光源がない屋内でも、画面外の屋根を含む全メッシュで雨の奥行き範囲を決める
        if (rain)
        {
            bounds.emplace_back(dx12::rain_direction(views.postProcess.weather));
        }
        std::vector<Draw> draws;
        auto gathered = gather_draws(scene, *frame.materials, shadow, bounds, draws);
        if (!gathered.has_value())
        {
            return gathered;
        }
        // Ray 用の静的 Geometry と区別する。画面外でも遮蔽物になるため Camera の判定は使わない
        for (const auto &skin : frame.skinnedDraws)
        {
            const auto &material = frame.materials->values[skin.materialId];
            if (material.alphaMode == static_cast<std::uint32_t>(MaterialAlphaMode::Translucent))
            {
                continue;
            }
            const auto &object = snapshot.objects[skin.objectIndex];
            for (auto &directional : bounds)
            {
                directional.include(skin.bounds, object.world);
            }
            const auto color = object.baseColorOverride.value_or(material.baseColor);
            draws.push_back({0, skin.indices, skin.materialId, color[3], &object.world, &skin.bounds, color,
                             nullptr, skin.objectIndex, &skin});
        }
        if (draws.empty())
        {
            return Result<void>::success();
        }

        // 深度は一度だけクリアする。Shadow Record は光源一覧と同じ順で、未割り当ては辺長 0 とする
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        auto initialized = begin_depth(native, frame);
        if (!initialized.has_value())
        {
            return initialized;
        }
        if (rain)
        {
            // 点光源 6 面の右端から先を各 View に割り当てる。光源の区画数には含めない
            constexpr auto size = k_pointShadowTileSize;
            static_assert((k_pointShadowFaceCount + k_viewCount) * size <= k_shadowAtlasWidth);
            for (std::size_t view = 0; view < m_graph->view_count(); ++view)
            {
                const auto *camera = m_graph->camera(view);
                if (!camera || (view == 0 && views.primaryDisplay != SceneDisplay::Lit))
                {
                    continue;
                }
                // 雨の正射影の中心だけを使う。大きな平行移動を含む View 全体の逆行列は不要
                const auto eye = make_view_lighting({}, camera->view);
                if ((eye.flags & k_viewPositionValid) == 0)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Rain.camera"});
                }
                const ShadowTile tile{static_cast<std::uint32_t>(k_pointShadowFaceCount + view) * size,
                                      k_shadowTileSize, size};
                const auto projection = bounds.back().cascade(math::translation_matrix(eye.viewPosition), 48.0, 0.0, size);
                auto recorded = record_depth(native, draws, shadow, projection, tile, false);
                if (!recorded.has_value())
                {
                    return recorded;
                }
                frame.rain[view] = {projection, tile.x, tile.y, size};
            }
            bounds.pop_back();
            if (sunCount == 0 && spotCount == 0 && pointCount == 0)
            {
                return Result<void>::success();
            }
        }
        const auto localCount = local_light_count(snapshot);
        const auto headerCount = localCount + snapshot.directionalLights.size();
        std::vector<LightRecord> records(headerCount);
        records.reserve(headerCount + (bounds.size() * k_cascadeCount + spotCount) * k_shadowMatrixRecords);
        std::uint32_t shadowFlags = 0;
        const ShadowGrid suns(bounds.size(), k_shadowTileSize, settings.directionalReduction);
        std::size_t sunSlot = 0;
        for (std::size_t index = 0; index < snapshot.directionalLights.size() && sunSlot < bounds.size(); ++index)
        {
            if (!casts_directional_shadow(snapshot.directionalLights[index]))
            {
                continue;
            }
            const auto tile = suns.tile(sunSlot);
            auto result = record_sun(native, draws, shadow, bounds[sunSlot], tile, settings, localCount + index, records);
            if (!result.has_value())
            {
                return result;
            }
            ++sunSlot;
            shadowFlags |= k_directionalShadowEnabled;
        }

        // 右上の正方形はスポットライト専用。縁の PCF は各 Tile の内側に制限する
        const ShadowGrid spots(spotCount, k_shadowTileSize, settings.spotReduction);
        std::size_t spotSlot = 0;
        for (std::size_t index = 0; index < snapshot.spotLights.size() && spotSlot < spotCount; ++index)
        {
            const auto &light = snapshot.spotLights[index];
            if (!casts_spot_shadow(light))
            {
                continue;
            }
            const auto projection = spot_shadow_projection(light);
            if (!projection)
            {
                continue;
            }
            auto tile = spots.tile(spotSlot++);
            tile.x += k_shadowTileSize;
            records[snapshot.pointLights.size() + index] = tile.header(records.size());
            append_matrix(records, *projection);
            auto result = record_depth(native, draws, shadow, *projection, tile, true);
            if (!result.has_value())
            {
                return result;
            }
            shadowFlags |= k_spotShadowEnabled;
        }

        // 6 面を連続させた長方形を一つの単位として並べ、面境界をまたぐ Tap を同じ光源に留める
        const ShadowGrid points(pointCount, k_pointShadowTileSize, settings.pointReduction);
        std::size_t pointSlot = 0;
        for (std::size_t index = 0; index < snapshot.pointLights.size() && pointSlot < pointCount; ++index)
        {
            const auto &light = snapshot.pointLights[index];
            if (!casts_point_shadow(light))
            {
                continue;
            }
            const auto projection = point_shadow_projection(light);
            if (!projection)
            {
                continue;
            }
            auto tile = points.tile(pointSlot++);
            tile.x *= k_pointShadowFaceCount;
            tile.y += k_shadowTileSize;
            records[index] = tile.header(0);
            records[index].color = {projection->depthScale, projection->depthOffset, projection->nearClip};
            for (const auto &face : projection->faces)
            {
                auto result = record_depth(native, draws, shadow, face, tile, true);
                if (!result.has_value())
                {
                    return result;
                }
                tile.x += tile.size;
            }
            shadowFlags |= k_pointShadowEnabled;
        }

        // 同じ Frame の光源・SH の直後に追記し、全ての記録が成功してから照明へ公開する
        const auto offset = light_record_count(snapshot) + decal_record_count(snapshot) +
                            (uses_diffuse_ibl(views) ? k_diffuseIblRecords : 0u);
        auto uploaded = upload_shadow_records(native, shadow, records, offset * sizeof(LightRecord));
        if (!uploaded.has_value())
        {
            return uploaded;
        }
        // 同じフレームに含まれる Forward の半透明描画にも共通の Atlas を渡す
        auto descriptors = update_descriptors(native, frame);
        if (!descriptors.has_value())
        {
            return descriptors;
        }
        frame.lighting.flags |= shadowFlags | (settings.softFilter ? k_softShadowFilter : 0u);
        return Result<void>::success();
    }

  private:
    struct ShadowTile final
    {
        std::uint32_t x;
        std::uint32_t y;
        std::uint32_t size;

        /// @brief 位置と辺長、影データ先頭からの相対行列位置を正確に表せる整数範囲で渡す
        [[nodiscard]] LightRecord header(std::size_t a_matrix) const noexcept
        {
            return {{float(x), float(y), float(size)}, static_cast<float>(a_matrix), {}, 0.0f};
        }
    };

    bool m_warnedDisabled = false;

    struct ShadowGrid final
    {
        /// @brief 指定数が収まる最小の正方格子を使い、設定の縮小率は各灯に適用する
        ShadowGrid(std::size_t a_count, std::uint32_t a_extent, unsigned a_reduction)
        {
            while (columns * columns < a_count)
            {
                ++columns;
            }
            size = (a_extent / columns) >> a_reduction;
        }

        /// @brief 各光源種別の割り当て領域を原点とする相対位置を返す
        [[nodiscard]] ShadowTile tile(std::size_t a_slot) const noexcept
        {
            const auto slot = static_cast<std::uint32_t>(a_slot);
            return {(slot % columns) * size, (slot / columns) * size, size};
        }

        std::uint32_t columns = 1;
        std::uint32_t size = 0;
    };

    /// @brief 行列を既存の LightRecord と同じ Stride で並べる
    static void append_matrix(std::vector<LightRecord> &a_records, const math::float4x4 &a_matrix)
    {
        const auto rows = std::bit_cast<std::array<LightRecord, k_shadowMatrixRecords>>(pack_scene_matrix(a_matrix));
        a_records.insert(a_records.end(), rows.begin(), rows.end());
    }

    struct Draw final
    {
        std::size_t leaseIndex;
        MeshIndexRange indices;
        std::uint32_t materialId;
        float alphaFactor;
        // 当該 Pass の記録中だけ公開 Snapshot から借用する
        const math::float4x4 *world;
        const MeshSphere *bounds;
        std::array<float, 4> color;
        const MeshData *source;
        std::size_t objectIndex;
        const SkinnedDraw *skin = nullptr;
    };

    struct ShadowFrame final
    {
        std::unique_ptr<dx12::DX12GpuResource> upload;
        std::vector<meshLease> meshes;
        bool allReady = true;
    };

    /// @brief 各平行光の Tile 内で近距離 3 区間と両 View を覆う全域を分割する
    Result<void> record_sun(dx12::DX12FrameGraphContext &a_context, std::span<const Draw> a_draws,
                            const ShadowFrame &a_shadow, const DirectionalShadowBounds &a_bounds, ShadowTile a_tile,
                            const SceneShadowSettings &a_settings, std::size_t a_light, std::vector<LightRecord> &a_records)
    {
        std::array<math::float4x4, k_cascadeCount> cascades{};
        std::uint32_t count = 1;
        const auto cameraView = m_graph->camera(0) ? 0u : 1u;
        const auto *camera = m_graph->camera(cameraView);
        if (a_settings.useCascades && camera)
        {
            const auto viewInverse = math::inverse(camera->view);
            if (viewInverse.has_value())
            {
                const double aspect = m_graph->view_aspect(cameraView, a_context);
                const double tangent = std::tan(camera->verticalFovRadians * 0.5);
                const double radius = std::sqrt(0.25 + tangent * tangent * (1.0 + aspect * aspect));
                const double extent = (std::min)(camera->farClip, a_settings.cascadeDistance);
                count = k_cascadeCount;
                a_tile.size /= 2;
                for (std::uint32_t index = 0; index + 1 < count; ++index)
                {
                    const auto distance = extent / double(1u << ((count - 2u - index) * 2u));
                    cascades[index] = a_bounds.cascade(*viewInverse.try_value(), radius * distance, distance, a_tile.size);
                }
            }
        }
        cascades[count - 1] = a_bounds.projection(a_tile.size);
        a_records[a_light] = a_tile.header(a_records.size());
        a_records[a_light].intensity = static_cast<float>(count);
        // 平行光の影専用 Header で未使用の 2 成分を使う。実際の光源色・強度とは別の領域
        if (a_settings.contactShadows)
        {
            a_records[a_light].color = {a_settings.contactDistance, a_settings.contactStrength, 0.0f};
        }
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (!math::is_finite(cascades[index]))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.DirectionalShadow.projection"});
            }
            append_matrix(a_records, cascades[index]);
            const ShadowTile tile{a_tile.x + (index % 2) * a_tile.size, a_tile.y + (index / 2) * a_tile.size,
                                  a_tile.size};
            auto recorded = record_depth(a_context, a_draws, a_shadow, cascades[index], tile, false);
            if (!recorded.has_value())
            {
                return recorded;
            }
        }
        return Result<void>::success();
    }

    /// @brief 元のモデル形状を借用し、個別インポートでは選択した Model Mesh の区画だけを使う
    static Result<void> gather_draws(const SceneRendererState &a_scene, const dx12::SceneMaterialSet &a_materials,
                                     ShadowFrame &a_shadow, std::span<DirectionalShadowBounds> a_directionalBounds,
                                     std::vector<Draw> &a_draws)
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
                    // 静的な Ray と影の入力を集める。骨格の投影元は Shadow 側で当該 Frame から追加する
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
                else
                {
                    a_shadow.allReady = false;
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
            for (auto &directional : a_directionalBounds)
            {
                directional.include(*bounds, object.world);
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
                a_draws.push_back({*source.leaseIndex, a_indices, materialId, alphaFactor, &object.world, bounds,
                                   object.baseColorOverride.value_or(a_materials.values[materialId].baseColor),
                                   source.asset ? source.asset->geometry->source.get() : nullptr,
                                   static_cast<std::size_t>(&object - active.snapshot.objects.data())});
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
        if (!a_shadow.upload || a_shadow.upload->buffer_size() < a_records.size_bytes())
        {
            auto upload = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {a_records.size_bytes(), GpuMemoryUsage::Upload}, L"CueEngine Shadow Records Upload");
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

    /// @brief Atlas を一度だけ初期化する。PSO 切替時は DSV と Texture Table を張り直す
    Result<void> begin_depth(dx12::DX12FrameGraphContext &a_context, const MeshFrame &a_frame,
                             bool a_skinned = false, bool a_clear = true)
    {
        auto pipeline = a_context.set_graphics_pipeline(a_skinned ? m_skinPipeline : m_pipeline);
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
        if (a_clear)
        {
            auto cleared = a_context.clear_depth(depth, 1.0f);
            if (!cleared.has_value())
            {
                return cleared;
            }
        }
        const auto &textures = *a_frame.materials->textures;
        const std::array tables{dx12::DX12GraphicsTable{2, 0, textures.slotCount}};
        return a_context.bind_graphics_tables(*textures.heap.Get(), tables, nullptr);
    }

    /// @brief 位置だけを用い、指定 Tile 内にライトから最初に見える不透明な面の深度を記録する
    Result<void> record_depth(dx12::DX12FrameGraphContext &a_context, std::span<const Draw> a_draws,
                              const ShadowFrame &a_shadow, const math::float4x4 &a_projection, ShadowTile a_tile,
                              bool a_usesFrustumCulling)
    {
        // 各ライトの深度を割り当て済みの Atlas 領域に限定する
        auto viewport = a_context.set_output_viewport(m_graph->shadowAtlas, a_tile.x, a_tile.y, a_tile.size, a_tile.size);
        if (!viewport.has_value())
        {
            return viewport;
        }
        bool usingSkin = false;
        const auto &frame = m_graph->frames[a_context.frame_index()];
        for (const auto &draw : a_draws)
        {
            const auto worldProjection = *draw.world * a_projection;
            // Camera の可視性は使わず、ライトの投影範囲と合成行列を検証する
            if (a_usesFrustumCulling &&
                (!math::is_finite(worldProjection) || outside_frustum(*draw.bounds, worldProjection)))
            {
                continue;
            }
            // 静的 Draw の後にのみ骨格 Draw が並ぶ。切替後も割当済みの Tile だけに限定する
            if (draw.skin && !usingSkin)
            {
                auto switched = begin_depth(a_context, frame, true, false);
                if (!switched.has_value())
                {
                    return switched;
                }
                auto tile = a_context.set_output_viewport(m_graph->shadowAtlas, a_tile.x, a_tile.y, a_tile.size, a_tile.size);
                if (!tile.has_value())
                {
                    return tile;
                }
                usingSkin = true;
            }
            const auto *range = draw.skin ? nullptr : &a_shadow.meshes[draw.leaseIndex]->draw_range();
            auto bound = draw.skin
                ? bind_skin_depth(a_context, frame, draw.skin->geometryIndex, draw.skin->paletteOffset)
                : a_context.bind_mesh(*range, MeshVertexOrigin::Page);
            if (!bound.has_value())
            {
                return bound;
            }
            const auto projected = pack_scene_matrix(worldProjection);
            auto constants = a_context.set_root_constants(0, std::bit_cast<std::array<std::uint32_t, 16>>(projected));
            if (!constants.has_value())
            {
                return constants;
            }
            const auto &material = m_graph->frames[a_context.frame_index()].materials->values[draw.materialId];
            const std::array alpha = {std::bit_cast<std::uint32_t>(draw.alphaFactor),
                                      std::bit_cast<std::uint32_t>(material.alphaCutoff), material.alphaMode,
                                      material.textureIndex,
                                      static_cast<std::uint32_t>(m_graph->scene->active->views.textureFilter)};
            constants = a_context.set_root_constants(1, alpha);
            if (!constants.has_value())
            {
                return constants;
            }
            auto recorded = a_context.draw_indexed_instanced(draw.indices.indexCount, 1,
                (range ? range->firstIndex : 0u) + draw.indices.firstIndex, range ? range->baseVertex : 0, 0);
            if (!recorded.has_value())
            {
                return recorded;
            }
        }
        // 次の光源・Tile は静的 Mesh から開始できる状態に戻す
        return usingSkin ? begin_depth(a_context, frame, false, false) : Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::array<ShadowFrame, k_maxFrames> m_frames{};
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_skinPipeline;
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
        for (const auto &occluder : frame.occluders[m_view])
        {
            const auto &draw = frame.meshes[occluder.meshLeaseIndex]->draw_range();
            auto bound = a_context.bind_mesh(draw, MeshVertexOrigin::Page);
            if (!bound.has_value())
            {
                return bound;
            }
            const std::array input = {usesGpuSelection ? 1u : 0u, static_cast<std::uint32_t>(occluder.candidate),
                                      occluder.groupIndex, occluder.transformIndex};
            auto constants = a_context.set_root_constants(0, input);
            if (!constants.has_value())
            {
                return constants;
            }
            auto recorded = a_context.draw_indexed_instanced(occluder.range.indexCount, 1,
                occluder.range.firstIndex, occluder.range.baseVertex, 0);
            if (!recorded.has_value())
            {
                return recorded;
            }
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
        // 時間方向の遮蔽でのみ階層に VP を添え、AS へ渡す場合は前回の組も後ろに並べる
        const auto bytes = std::uint64_t{elements} * sizeof(float);
        auto buffer = a_builder.create_growing_buffer(m_name + ".Levels",
            {bytes, GpuMemoryUsage::Default, true}, [graph = m_graph, bytes]() noexcept
            {
                const auto &views = graph->scene->active->views;
                if (!views.useTemporalHiZ || !uses_gpu_hiz(views))
                {
                    return bytes;
                }
                const auto layers = graph->options.enableMeshShader && uses_meshlet_hiz(views) ? 2u : 1u;
                return (bytes + sizeof(matrixRecord)) * layers;
            });
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        targets.hiZ = buffer.take_value();
        const RootParameterDesc constants{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 4};
        const RootParameterDesc levels{RootParameterType::UnorderedAccess, ShaderVisibility::All, 0};
        auto build = create_hiz_compute(a_builder, m_name + ".Tiles", "build_tiles",
            {constants, {RootParameterType::SrvTable, ShaderVisibility::All, 0}, levels,
             {RootParameterType::Constants, ShaderVisibility::All, 1, 0, 16}});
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

    /// @brief 8×8 スレッドが共有メモリで最大 4 段を作り、次の Dispatch へ UAV Barrier で公開する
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
        // 末尾の行列を履歴に含め、次の AS でカメラ移動前の投影を復元する
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto &views = m_graph->scene->active->views;
        const bool retainsProjection = views.useTemporalHiZ && uses_gpu_hiz(views);
        const auto projection = retainsProjection
            ? pack_scene_matrix(m_graph->camera(m_view)->view * frame.projections[m_view]) : matrixRecord{};
        auto constants = a_context.set_root_constants(3, std::bit_cast<std::array<std::uint32_t, 16>>(projection));
        if (!constants.has_value())
        {
            return constants;
        }
        const auto projectionOffset = retainsProjection ? targets.hiZLevels.back().offset + 1u : 0u;
        constants = a_context.set_root_constants(0,
            std::array{a_context.width(), a_context.height(), projectionOffset, 0u});
        if (!constants.has_value())
        {
            return constants;
        }
        const auto &first = targets.hiZLevels.front();
        auto dispatched = a_context.dispatch((first.width + 7) / 8, (first.height + 7) / 8, 1);
        constexpr std::size_t k_levelsPerDispatch = 4;
        if (!dispatched.has_value() || targets.hiZLevels.size() <= k_levelsPerDispatch)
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
        for (std::size_t index = k_levelsPerDispatch; index < targets.hiZLevels.size(); index += k_levelsPerDispatch)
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
            {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 6},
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
            static_cast<std::uint32_t>(targets.hiZLevels.size()), 0u, 0u});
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
            {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 6},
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
        auto previous = create_hiz_compute(a_builder, m_name + ".Previous", "test_previous",
            {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 6},
             {RootParameterType::Constants, ShaderVisibility::All, 1, 0, 16},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 1},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 2},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 8},
             {RootParameterType::ShaderResource, ShaderVisibility::All, 4},
             {RootParameterType::UnorderedAccess, ShaderVisibility::All, 1}}, true);
        if (!previous.has_value())
        {
            return Result<void>::failure(*previous.try_error());
        }
        m_previousPipeline = previous.take_value();
        return Result<void>::success();
    }

    /// @brief MeshCompute に渡す可視性だけを UAV で書き、候補を保持する Buffer は変更しない
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &view = m_graph->buffers[m_view];
        const std::array inputs = {view[HiZBounds], view[Candidates], view[Transforms], m_graph->targets[m_view].hiZ,
                                  view[HiZCellIndices], view[HiZCellVisibility], view[LightingTransforms]};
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
        const auto *camera = m_graph->camera(m_view);
        m_recorded = false;
        m_graph->targets[m_view].previousDepthOffset = 0;
        if (!camera || frame.occluders[m_view].empty() || !uses_gpu_hiz(m_graph->scene->active->views))
        {
            return Result<void>::success();
        }
        const auto &view = m_graph->buffers[m_view];
        const auto &targets = m_graph->targets[m_view];
        const auto count = frame.candidateCounts[m_view];
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        const bool temporal = m_graph->scene->active->views.useTemporalHiZ;
        const bool hasHistory = temporal && m_valid;
        const std::array dimensions = {a_context.width(), a_context.height(), count,
            static_cast<std::uint32_t>(targets.hiZLevels.size()), frame.occlusionCellCounts[m_view],
            hasHistory ? 1u : 0u};
        if (hasHistory)
        {
            auto first = test_previous(native, dimensions);
            if (!first.has_value())
            {
                return first;
            }
        }
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto constants = a_context.set_root_constants(0, dimensions);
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
        auto current = a_context.dispatch((count + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
        if (!current.has_value() || !temporal)
        {
            return current;
        }
        // 前回の格納先は View 専用。Graphics Queue 内の先行読み取りの完了後にのみ同じ領域を上書きする
        const auto bytes = sizeof(float) * (std::uint64_t{targets.hiZLevels.back().offset} + 1) + sizeof(matrixRecord);
        if (!m_history)
        {
            auto created = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {bytes}, L"Scene Previous Hi-Z");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            m_history = created.take_value();
        }
        auto &list = native.command_list();
        auto *source = native.resource(targets.hiZ);
        std::array<D3D12_RESOURCE_BARRIER, 2> barriers{};
        barriers[0].Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barriers[1].Transition = {m_history->resource(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        if (hasHistory && frame.usesMeshShader && (frame.meshletCullFlags & k_meshletOcclusionCull) != 0u)
        {
            // 前回の階層を上書きする前に同じ Frame の AS 用に退避する。Root SRV は一つのままにする
            auto append = barriers;
            append[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            append[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list.ResourceBarrier(2, append.data());
            list.CopyBufferRegion(source, bytes, m_history->resource(), 0, bytes);
            auto prepareSave = barriers;
            prepareSave[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            prepareSave[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list.ResourceBarrier(2, prepareSave.data());
            m_graph->targets[m_view].previousDepthOffset = static_cast<std::uint32_t>(bytes / sizeof(float));
        }
        else
        {
            list.ResourceBarrier(2, barriers.data());
        }
        list.CopyBufferRegion(m_history->resource(), 0, source, 0, bytes);
        for (auto &barrier : barriers)
        {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        }
        list.ResourceBarrier(2, barriers.data());
        m_recordedProjection = pack_scene_matrix(camera->view * frame.projections[m_view]);
        m_recorded = true;
        return Result<void>::success();
    }

    /// @brief 記録の取り消しや失敗では前回の投影を公開したままにする
    void on_frame_submitted(std::uint32_t) noexcept override
    {
        m_valid = m_recorded;
        m_previousProjection = m_recordedProjection;
    }

  private:
    /// @brief 前回の投影で再判定候補を求め、同じ可視性 UAV を今回の判定へ渡す
    Result<void> test_previous(dx12::DX12FrameGraphContext &a_context,
                               const std::array<std::uint32_t, 6> &a_dimensions)
    {
        const auto &view = m_graph->buffers[m_view];
        const auto &frame = m_graph->frames[a_context.frame_index()];
        auto result = a_context.set_compute_pipeline(m_previousPipeline);
        if (result.has_value())
        {
            result = a_context.set_root_constants(0, a_dimensions);
        }
        if (result.has_value())
        {
            result = a_context.set_root_constants(1, std::bit_cast<std::array<std::uint32_t, 16>>(m_previousProjection));
        }
        const std::array inputs = {view[HiZBounds], m_graph->candidate_buffer(frame, m_view), view[LightingTransforms]};
        for (std::uint32_t index = 0; index < inputs.size() && result.has_value(); ++index)
        {
            result = a_context.bind_buffer_srv(inputs[index], 2 + index);
        }
        if (result.has_value())
        {
            result = a_context.bind_buffer_uav(view[HiZVisibility], 6);
        }
        if (!result.has_value())
        {
            return result;
        }
        auto &list = a_context.command_list();
        D3D12_RESOURCE_BARRIER read{};
        read.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        read.Transition = {m_history->resource(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        list.ResourceBarrier(1, &read);
        result = a_context.bind_external_buffer_srv(*m_history, 5);
        if (result.has_value())
        {
            result = a_context.dispatch((a_dimensions[2] + k_computeGroupSize - 1) / k_computeGroupSize, 1, 1);
        }
        std::swap(read.Transition.StateBefore, read.Transition.StateAfter);
        list.ResourceBarrier(1, &read);
        D3D12_RESOURCE_BARRIER ready{};
        ready.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ready.UAV.pResource = a_context.resource(view[HiZVisibility]);
        list.ResourceBarrier(1, &ready);
        return result;
    }

    PipelineStateHandle m_previousPipeline;
    std::unique_ptr<dx12::DX12GpuResource> m_history;
    matrixRecord m_previousProjection{};
    matrixRecord m_recordedProjection{};
    bool m_valid = false;
    bool m_recorded = false;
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
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 16}};
        for (const auto &binding : m_stage.bindings)
        {
            root.parameters.push_back({binding.type, ShaderVisibility::All, binding.shaderRegister});
        }
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            if (m_stage.meshShader.value_or(false))
            {
                return m_graph->setup_failure(OptionalPipeline::MeshShader, *signature.try_error());
            }
            return Result<void>::failure(*signature.try_error());
        }
        auto shader =
            a_builder.create_shader_blob({name(), "Hlsl/IndirectStaticMesh.hlsl", m_stage.entry, ShaderStage::Compute});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            if (m_stage.meshShader.value_or(false))
            {
                return m_graph->setup_failure(OptionalPipeline::MeshShader, *pipeline.try_error());
            }
            return Result<void>::failure(*pipeline.try_error());
        }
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
            {
                return used;
            }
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
        {
            return pipeline;
        }
        const auto pageCount = static_cast<std::uint32_t>(frame.pages.size());
        const auto &views = m_graph->scene->active->views;
        std::array<std::uint32_t, 16> counts = {candidateCount, frame.groupCount, pageCount, frame.meshletCullFlags,
                                               uses_gpu_hiz(views) && !frame.occluders[m_view].empty() ? 1u : 0u,
                                               uses_gpu_selection(views) ? 1u : 0u};
        counts[6] = static_cast<dx12::DX12FrameGraphContext &>(a_context).captures_statistics() ? 1u : 0u;
        if (views.useLogDepthBatches)
        {
            const auto limits = depth_batch_limits(m_graph->camera(m_view), true);
            for (std::size_t index = 0; index < limits.size(); ++index)
            {
                counts[8 + index] = std::bit_cast<std::uint32_t>(limits[index]);
            }
        }
        auto constants = a_context.set_root_constants(0, counts);
        if (!constants.has_value())
        {
            return constants;
        }
        for (std::uint32_t index = 0; index < m_stage.bindings.size(); ++index)
        {
            const auto &binding = m_stage.bindings[index];
            const auto handle = binding.buffer == Candidates ? m_graph->candidate_buffer(frame, m_view)
                                                             : m_graph->buffers[m_view][binding.buffer];
            auto bound = binding.type == RootParameterType::UnorderedAccess
                             ? a_context.bind_buffer_uav(handle, index + 1)
                             : a_context.bind_buffer_srv(handle, index + 1);
            if (!bound.has_value())
            {
                return bound;
            }
        }
        std::uint32_t workCount = candidateCount;
        if (m_stage.work == Work::Batch)
        {
            workCount = frame.groupCount * k_depthBins;
        }
        else if (m_stage.work == Work::Page)
        {
            workCount = pageCount;
        }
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
            return a_builder.create_growing_buffer(std::string(name()) + a_suffix,
                {a_stride, GpuMemoryUsage::Default, true},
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
                    auto grid = active->views.clusterGrid;
                    if (active->views.lightList == SceneLightList::GpuTiles)
                    {
                        grid.depthSlices = 1;
                    }
                    return stride * (isIndex ? dx12::cluster_light_index_capacity(lightCount, grid) : grid.count());
                }, true);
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
        if (!camera || m_graph->scene->active->views.lightList != SceneLightList::CpuClusters)
        {
            return Result<void>::success();
        }
        const auto &active = *m_graph->scene->active;
        if (active.views.lightingMode == SceneLightingMode::Forward)
        {
            return Result<void>::success();
        }
        const auto lightCount = local_light_count(active.snapshot);
        dx12::ClusterLightParameters parameters;
        if (lightCount == 0 || !dx12::get_cluster_parameters(*camera, m_graph->current.views[m_view].width, m_graph->current.views[m_view].height,
                                                            active.views.clusterGrid, parameters))
        {
            return Result<void>::success();
        }
        TimingTraceScope build(m_view == 0 ? "Scene.ClusterLights.Build" : "Secondary.Scene.ClusterLights.Build",
                               lightCount);
        const auto aspect = m_graph->view_aspect(m_view, a_context);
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
            return written.has_value() ? a_context.copy_upload_buffer(*upload, a_buffer, a_data.size(), a_offset)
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

/// @brief 同じ Frame の Light Buffer を使い、CPU への読み戻しなしで照明候補を列挙する
class GpuClusterLightsPass final : public FrameGraphPass
{
  public:
    /// @brief CPU 経路と同じ View の出力先を共有する
    GpuClusterLightsPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view, bool a_tiles = false)
        : m_graph(std::move(a_graph)), m_view(a_view), m_tiles(a_tiles)
    {
    }

    /// @brief PIX と GPU 時間を View ごとに識別する
    const char *name() const noexcept override
    {
        if (m_tiles)
        {
            return m_view == 0 ? "Scene.GpuTileLights" : "Secondary.Scene.GpuTileLights";
        }
        return m_view == 0 ? "Scene.GpuClusterLights" : "Secondary.Scene.GpuClusterLights";
    }

    /// @brief Light Buffer 転送と同じキューで処理する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief Light SRV と Range、Index の UAV を Root に直接割り当てる
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 32},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 0},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 0},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 1}};
        if (m_tiles)
        {
            root.parameters.push_back({RootParameterType::SrvTable, ShaderVisibility::All, 1});
        }
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob(
            {name(), "Hlsl/ClusterLights.hlsl", m_tiles ? "build_tile_lists" : "build_light_lists", ShaderStage::Compute});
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

    /// @brief CPU 転送、GPU 書き込み、照明の順に遷移させる
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto used = a_builder.use(m_graph->buffers[m_view][Lights], FrameGraphAccess::Read,
                                  FrameGraphResourceState::NonPixelShaderRead);
        const auto &clusters = m_graph->clusters[m_view];
        for (auto handle : {clusters.ranges, clusters.indices})
        {
            if (!used.has_value())
            {
                return used;
            }
            used = a_builder.use(handle, FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
        }
        if (used.has_value() && m_tiles)
        {
            // GBuffer の全描画後にこのビューの深度だけを読む
            used = a_builder.use(m_graph->targets[m_view].depth, FrameGraphAccess::Read,
                                 FrameGraphResourceState::NonPixelShaderRead);
        }
        return used;
    }

    /// @brief GPU での構築に成功したときだけ Pixel Shader へ分割数を公開する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(m_view);
        const auto frameIndex = a_context.frame_index();
        const auto &frame = m_graph->frames[frameIndex];
        const auto count = frame.lighting.localLightCount;
        if (!camera || !frame.materials || count == 0 ||
            (frame.candidateCounts[m_view] == 0 && frame.skinnedDraws.empty() && frame.translucentDraws.empty()))
        {
            return Result<void>::success();
        }
        const auto &views = m_graph->scene->active->views;
        if (views.lightList == SceneLightList::CpuClusters || views.lightingMode == SceneLightingMode::Forward ||
            (views.lightList == SceneLightList::GpuTiles) != m_tiles)
        {
            return Result<void>::success();
        }
        auto grid = views.clusterGrid;
        if (views.lightList == SceneLightList::GpuTiles)
        {
            grid.depthSlices = 1;
        }
        dx12::ClusterLightParameters parameters;
        if (!dx12::get_cluster_parameters(*camera, m_graph->current.views[m_view].width, m_graph->current.views[m_view].height, grid, parameters))
        {
            return Result<void>::success();
        }
        // 予算を各セルに等分し、一つのセルが他のセルの領域へ書き込めないようにする
        const auto capacity = dx12::cluster_light_index_capacity(count, grid) / grid.count();
        const auto &projection = frame.projections[m_view].values;
        struct Constants final
        {
            math::float4x4 view;
            SceneClusterGrid divisions;
            std::uint32_t lightCount;
            float inverseWidth, inverseHeight, logNear, logStep;
            float projectionX, projectionY, radiusScale, nearClip;
            float farClip, depthScale, depthOffset;
            std::uint32_t capacity;
        };
        const Constants data{camera->view, grid, count, parameters.inverseWidth, parameters.inverseHeight,
                             parameters.logNear, 1.0f / parameters.logDepthScale, projection[0][0], -projection[1][1],
                             static_cast<float>(dx12::cluster_light_radius_scale(camera->view)), camera->nearClip,
                             camera->farClip, -projection[2][2], -projection[3][2], static_cast<std::uint32_t>(capacity)};
        auto &clusters = m_graph->clusters[m_view];
        auto result = a_context.set_compute_pipeline(m_pipeline);
        if (result.has_value())
        {
            result = a_context.set_root_constants(0, std::bit_cast<std::array<std::uint32_t, 32>>(data));
        }
        if (result.has_value())
        {
            result = a_context.bind_buffer_srv(m_graph->buffers[m_view][Lights], 1);
        }
        if (result.has_value())
        {
            result = a_context.bind_buffer_uav(clusters.ranges, 2);
        }
        if (result.has_value())
        {
            result = a_context.bind_buffer_uav(clusters.indices, 3);
        }
        if (result.has_value())
        {
            if (m_tiles)
            {
                result = a_context.bind_texture2d(m_graph->targets[m_view].depth, 4);
                if (!result.has_value())
                {
                    return result;
                }
            }
            result = a_context.dispatch(grid.columns, grid.rows, grid.depthSlices);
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
    PipelineStateHandle m_pipeline;
    bool m_tiles;
};

constexpr std::string_view k_selectionMask = "SceneDebug.SelectionMask";
constexpr auto k_coverageFormat = GpuTextureFormat::R32Float;

/// @brief 同じ VS または MS と入力レイアウトで、深度を更新せず前向きの面を 1 ずつ加算する
[[nodiscard]] Result<PipelineStateHandle> create_coverage_pipeline(FrameGraphBuilder &a_builder,
    GraphicsPipelineStateDesc a_pipeline, std::uint32_t a_textureSlots, bool a_usesMeshShader = false)
{
    auto desc = mesh_pixel_shader(a_textureSlots);
    desc.name = a_pipeline.name + ".Overdraw.PS";
    desc.entryPoint = a_usesMeshShader ? "ps_mesh_overdraw" : "ps_overdraw";
    auto pixel = a_builder.create_shader_blob(std::move(desc));
    if (!pixel.has_value())
    {
        return Result<PipelineStateHandle>::failure(*pixel.try_error());
    }
    a_pipeline.name += ".Overdraw";
    a_pipeline.pixelShader = pixel.take_value();
    a_pipeline.additionalRenderTargetFormats.clear();
    a_pipeline.isDepthEnabled = false;
    a_pipeline.isDepthWriteEnabled = false;
    a_pipeline.isAlphaBlendEnabled = false;
    a_pipeline.isAdditiveBlendEnabled = true;
    a_pipeline.renderTargetFormat = k_coverageFormat;
    return a_builder.create_graphics_pipeline(std::move(a_pipeline));
}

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
        {
            return Result<void>::failure(*color.try_error());
        }
        targets.color = color.take_value();
        auto colorDesc = a_builder.texture_desc(targets.color);
        if (!colorDesc.has_value())
        {
            return Result<void>::failure(*colorDesc.try_error());
        }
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
        targets.output = targets.color;
        if (m_graph->options.enablePostProcessing)
        {
            // 既存の表示色の伝達関数を保ちつつ 1 を超える輝度も合成終了まで残す
            auto hdr = colorFormat;
            hdr.format = GpuTextureFormat::Rgba16Float;
            hdr.isShaderReadable = true;
            hdr.isRenderTarget = true;
            auto texture = a_builder.create_transient_texture2d(m_view == 0 ? "Scene.Hdr" : "Secondary.Hdr", hdr);
            if (!texture.has_value())
            {
                return Result<void>::failure(*texture.try_error());
            }
            targets.color = texture.take_value();
            m_format = hdr.format;

            /// @brief 補助描画先は HDR の背景色を引き継がず、描画時のゼロクリアと同じ値で登録する
            const auto auxiliaryDesc = [&colorFormat](GpuTextureFormat a_format)
            {
                return GpuTexture2DDesc{.width = colorFormat.width,
                                        .height = colorFormat.height,
                                        .format = a_format,
                                        .isRenderTarget = true,
                                        .isShaderReadable = true,
                                        .clearColor = {}};
            };
            // XY は UV 差、Z は前回 View の正の奥行き、W は再投影の有効性
            auto motion = a_builder.create_transient_texture2d(m_view == 0 ? "Scene.Motion" : "Secondary.Motion",
                                                               auxiliaryDesc(k_gBufferFormat));
            if (!motion.has_value())
            {
                return Result<void>::failure(*motion.try_error());
            }
            targets.motion = motion.take_value();
            targets.gBuffer.back() = targets.motion;
            // Forward と Deferred の後段を共通にし、Forward のスキンも同じ入力を残す
            auto surface = a_builder.create_transient_texture2d(
                m_view == 0 ? "Scene.PostSurface" : "Secondary.PostSurface", auxiliaryDesc(k_postSurfaceFormat));
            if (!surface.has_value())
            {
                return Result<void>::failure(*surface.try_error());
            }
            targets.postSurface = surface.take_value();
            auto share = a_builder.create_transient_texture2d(
                m_view == 0 ? "Scene.IndirectShare" : "Secondary.IndirectShare", auxiliaryDesc(k_shareFormat));
            if (!share.has_value())
            {
                return Result<void>::failure(*share.try_error());
            }
            targets.indirectShare = share.take_value();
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
            const std::array<std::string_view, 6> names = {
                k_gBufferBaseColor, k_gBufferNormal, "GBuffer.EmissionOcclusion", "GBuffer.Layers", "GBuffer.TangentCoat",
                "GBuffer.Sheen"};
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
        root.samplers = material_samplers();
        m_graph->materialFilters.append(root);
        auto rootResult = a_builder.create_root_signature(root);
        if (!rootResult.has_value())
        {
            return Result<void>::failure(*rootResult.try_error());
        }
        auto vertex =
            a_builder.create_shader_blob({"MeshPass.VS", "Hlsl/StaticMesh.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob(mesh_pixel_shader(textureSlots, false, targets.motion.is_valid()));
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = rootResult.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        if (targets.motion.is_valid())
        {
            pipeline.additionalRenderTargetFormats = {k_gBufferFormat, k_postSurfaceFormat, k_shareFormat};
        }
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
        if (m_view == 0 && m_graph->options.enablePrimaryDebug)
        {
            // 選択輪郭の Mask を最初の書き込み Pass で確保し、Game View と製品には追加しない
            GpuTexture2DDesc mask;
            mask.width = colorFormat.width;
            mask.height = colorFormat.height;
            mask.format = k_coverageFormat;
            mask.isRenderTarget = true;
            mask.isShaderReadable = true;
            mask.clearColor = {};
            auto target = a_builder.create_transient_texture2d(std::string{k_selectionMask}, mask);
            if (!target.has_value())
            {
                return Result<void>::failure(*target.try_error());
            }
            m_graph->diagnosticMask = target.take_value();
            auto coverage = create_coverage_pipeline(a_builder, pipeline, textureSlots);
            if (!coverage.has_value())
            {
                return Result<void>::failure(*coverage.try_error());
            }
            m_coverage = coverage.take_value();
        }
        // GPU 検証で増える未使用の分岐を WARP の初回 JIT に渡さず、通常と同じ Root と描画先を使う
        const auto createWarpVariant = [&](const char *a_suffix, const char *a_entry, WarpPipelines &a_pipelines,
                                           const char *a_mode = nullptr) -> Result<void>
        {
            auto desc = mesh_pixel_shader(textureSlots, false, targets.motion.is_valid());
            desc.name = std::string("MeshPass.") + a_suffix + ".PS";
            desc.entryPoint = a_entry;
            if (a_mode)
            {
                desc.defines.push_back("CUE_WARP_MATERIAL_SAMPLER=1");
                desc.defines.push_back(a_mode);
            }
            auto shader = a_builder.create_shader_blob(std::move(desc));
            if (!shader.has_value())
            {
                return Result<void>::failure(*shader.try_error());
            }
            auto variant = pipeline;
            variant.name += std::string(".") + a_suffix;
            variant.pixelShader = shader.take_value();
            return createPipelines(variant, a_pipelines.solid, a_pipelines.wireframe);
        };
        if (scene.resources->device.is_warp())
        {
            auto result = createWarpVariant("WithoutShadows", "ps_without_shadows", m_withoutShadows);
            if (!result.has_value())
            {
                return result;
            }
            result = createWarpVariant("DefaultMaterial", "ps_default_material", m_defaultMaterial);
            if (!result.has_value())
            {
                return result;
            }
            result = createWarpVariant("DefaultMaterialWithoutShadows", "ps_default_material_without_shadows",
                                       m_defaultMaterialWithoutShadows);
            if (!result.has_value())
            {
                return result;
            }
            result = createWarpVariant("Lit", "ps_main", m_warpLit, "CUE_WARP_LIT=1");
            if (!result.has_value())
            {
                return result;
            }
            result = createWarpVariant("LitWithoutShadows", "ps_without_shadows", m_warpLitWithoutShadows,
                                       "CUE_WARP_LIT=1");
            if (!result.has_value())
            {
                return result;
            }
            // 診断表示自体は Wireframe や輪郭用の描画先を持たない Graph でも選択できる
            if (m_view == 0)
            {
                result = createWarpVariant("LightView", "ps_main", m_warpLightView, "CUE_WARP_LIGHT_VIEW=1");
                if (!result.has_value())
                {
                    return result;
                }
                result = createWarpVariant("LightViewWithoutShadows", "ps_without_shadows",
                                           m_warpLightViewWithoutShadows, "CUE_WARP_LIGHT_VIEW=1");
                if (!result.has_value())
                {
                    return result;
                }
                result = createWarpVariant("MaterialView", "ps_without_shadows", m_warpMaterialView,
                                           "CUE_WARP_MATERIAL_VIEW=1");
                if (!result.has_value())
                {
                    return result;
                }
            }
        }
        if (m_view == 0 && m_graph->picking)
        {
            auto picking = m_graph->picking->setup_targets(a_builder, pipeline, mesh_pixel_shader(textureSlots));
            if (!picking.has_value())
            {
                return picking;
            }
        }
        if (m_graph->options.enableRayLighting)
        {
            // DXR 専用の Root を使う場合だけ、対応する間接描画署名を選ぶ
            auto rayRoot = root;
            rayRoot.name += ".DXR";
            append_ray_inputs(rayRoot, ShaderVisibility::Pixel, true);
            auto signature = a_builder.create_root_signature(std::move(rayRoot));
            auto desc = mesh_pixel_shader(textureSlots, false, targets.motion.is_valid());
            desc.name += ".DXR";
            desc.targetProfile = "ps_6_5";
            desc.defines.emplace_back("CUE_RAY_LIGHTING=1");
            auto shader = a_builder.create_shader_blob(std::move(desc));
            if (!signature.has_value() || !shader.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::InlineRayTracing,
                                              signature.has_value() ? *shader.try_error() : *signature.try_error());
            }
            auto ray = pipeline;
            ray.name += ".DXR";
            ray.rootSignature = signature.take_value();
            ray.pixelShader = shader.take_value();
            auto created = a_builder.create_graphics_pipeline(std::move(ray));
            if (!created.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::InlineRayTracing, *created.try_error());
            }
            m_ray = created.take_value();
            auto indirect = scene.resources->pipelines.create_mesh_command_signature(m_ray, 0);
            if (!indirect.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::InlineRayTracing, *indirect.try_error());
            }
        }
        // Masked が同じテーブルに含まれる場合は元の PS を使い、透明部分の深度書き込みを防ぐ
        auto opaqueDesc = mesh_pixel_shader(textureSlots, false, targets.motion.is_valid());
        opaqueDesc.name = "MeshPass.Opaque.PS";
        opaqueDesc.entryPoint = "ps_opaque";
        auto opaqueShader = a_builder.create_shader_blob(std::move(opaqueDesc));
        if (!opaqueShader.has_value())
        {
            return Result<void>::failure(*opaqueShader.try_error());
        }
        auto opaquePipeline = pipeline;
        opaquePipeline.name += ".EarlyDepth";
        opaquePipeline.pixelShader = opaqueShader.take_value();
        auto opaque = a_builder.create_graphics_pipeline(std::move(opaquePipeline));
        if (!opaque.has_value())
        {
            return Result<void>::failure(*opaque.try_error());
        }
        m_opaque = opaque.take_value();
        if (m_graph->options.enableMeshShader)
        {
            auto meshPipeline = setup_mesh_shader(a_builder, std::move(root), pipeline);
            if (!meshPipeline.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::MeshShader, *meshPipeline.try_error());
            }
        }
        if (m_graph->options.enableDeferred)
        {
            auto geometry = a_builder.create_shader_blob(mesh_pixel_shader(textureSlots, true, targets.motion.is_valid()));
            if (!geometry.has_value())
            {
                return Result<void>::failure(*geometry.try_error());
            }
            pipeline.name += ".GBuffer";
            pipeline.pixelShader = geometry.take_value();
            pipeline.renderTargetFormat = k_gBufferFormat;
            pipeline.additionalRenderTargetFormats = {
                k_gBufferFormat, k_gBufferFormat, k_gBufferFormat, k_gBufferFormat, k_gBufferFormat};
            if (targets.motion.is_valid())
            {
                pipeline.additionalRenderTargetFormats.push_back(k_gBufferFormat);
            }
            auto deferred = createPipelines(pipeline, m_deferred, m_deferredWireframe);
            if (!deferred.has_value())
            {
                return deferred;
            }
            if (scene.resources->device.is_warp())
            {
                auto desc = mesh_pixel_shader(textureSlots, true, targets.motion.is_valid());
                desc.defines.push_back("CUE_WARP_MATERIAL_SAMPLER=1");
                auto shader = a_builder.create_shader_blob(std::move(desc));
                if (!shader.has_value())
                {
                    return Result<void>::failure(*shader.try_error());
                }
                auto variant = pipeline;
                variant.name += ".WarpFilter";
                variant.pixelShader = shader.take_value();
                auto result = createPipelines(variant, m_warpGBuffer.solid, m_warpGBuffer.wireframe);
                if (!result.has_value())
                {
                    return result;
                }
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
                return m_graph->setup_failure(OptionalPipeline::Modern, *modern.try_error());
            }
        }
        // Forward と GBuffer の Root Layout は共通なので、同じ間接 Command Signature を使う
        auto signature = scene.resources->pipelines.create_mesh_command_signature(m_pipeline, 0);
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        return Result<void>::success();
    }

    /// @brief 描画先と Compute の書き込み結果を Graph に宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        if (m_coverage.is_valid())
        {
            auto mask = a_builder.use(m_graph->diagnosticMask, FrameGraphAccess::Write,
                                      FrameGraphResourceState::RenderTarget);
            if (!mask.has_value())
            {
                return mask;
            }
        }
        const auto &buffers = m_graph->buffers[m_view];
        const auto &clusters = m_graph->clusters[m_view];
        const auto &targets = m_graph->targets[m_view];
        if (targets.motion.is_valid())
        {
            auto written = a_builder.use(targets.motion, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
            if (!written.has_value())
            {
                return written;
            }
            auto surfaces = targets.describe_post_surfaces(a_builder);
            if (!surfaces.has_value())
            {
                return surfaces;
            }
        }
        const auto sceneInputState = m_graph->options.enableMeshShader ? FrameGraphResourceState::ShaderRead
                                                                      : FrameGraphResourceState::NonPixelShaderRead;
        const std::array uses = {
            FrameGraphUse{targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget},
            FrameGraphUse{targets.depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite},
            FrameGraphUse{buffers[Transforms], FrameGraphAccess::Read, sceneInputState},
            FrameGraphUse{buffers[Candidates], FrameGraphAccess::Read, sceneInputState},
            FrameGraphUse{buffers[Instances], FrameGraphAccess::Read, sceneInputState},
            FrameGraphUse{buffers[LightingTransforms], FrameGraphAccess::Read, sceneInputState},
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
            {
                return used;
            }
        }
        auto shadow = a_builder.use(m_graph->shadowAtlas, FrameGraphAccess::Read,
                                    FrameGraphResourceState::PixelShaderRead);
        if (!shadow.has_value())
        {
            return shadow;
        }
        if (m_graph->options.enableDeferred)
        {
            for (const auto target : targets.surface_targets())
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
            auto output = a_builder.use(buffers[MeshletOutput], FrameGraphAccess::Write,
                                        FrameGraphResourceState::UnorderedAccess);
            if (!output.has_value())
            {
                return output;
            }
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
        if (m_graph->picking)
        {
            return m_graph->picking->describe_targets(a_builder);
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
        if (m_view != 0 || m_graph->options.shouldClearPrimaryColor || m_graph->options.enablePostProcessing)
        {
            auto color = a_context.clear_render_target(targets.color, m_clearColor);
            if (!color.has_value())
            {
                return color;
            }
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshPass.context"});
        }
        auto &frame = m_graph->frames[a_context.frame_index()];
        // 非対応時や描画候補がない場合に、前回のレート画像を表示しない
        frame.shadingRateImages[m_view].appliedRate = SceneShadingRate::Full;
        frame.shadingRateImages[m_view].appliedRect = {};
        auto wireframe = isDeferred ? m_deferredWireframe : m_wireframe;
        auto solid = isDeferred ? m_deferred : m_pipeline;
        if (!isModern && (!frame.usesMeshShader || m_graph->materialFilters.heap))
        {
            const bool useOpaque =
                !isDeferred && views.useLogDepthBatches && frame.materials && !frame.materials->hasMasked;
            if (useOpaque)
            {
                solid = m_opaque;
            }
            // 毎フレーム View ごとに選び直し、特殊化できない組み合わせは通常の PS に戻す
            if (m_withoutShadows.solid.is_valid())
            {
                const bool shadows = (frame.lighting.flags & k_shadowEnabledMask) != 0;
                const auto display = m_view == 0 ? views.primaryDisplay : SceneDisplay::Lit;
                const WarpPipelines *selected = nullptr;
                if (isDeferred)
                {
                    selected = &m_warpGBuffer;
                }
                else if (frame.usesDefaultMaterialOnly && (frame.lighting.flags & k_decalsEnabled) == 0)
                {
                    selected = shadows ? &m_defaultMaterial : &m_defaultMaterialWithoutShadows;
                }
                else if (display == SceneDisplay::Lit || display == SceneDisplay::ShadingRate)
                {
                    selected = shadows ? &m_warpLit : &m_warpLitWithoutShadows;
                }
                else if (display == SceneDisplay::DirectLight || display == SceneDisplay::IndirectLight)
                {
                    selected = shadows ? &m_warpLightView : &m_warpLightViewWithoutShadows;
                }
                else if (is_material_display(display, m_graph->options.enablePostProcessing))
                {
                    selected = &m_warpMaterialView;
                }
                else if (!shadows && !useOpaque)
                {
                    selected = &m_withoutShadows;
                }
                if (selected && selected->solid.is_valid())
                {
                    solid = selected->solid;
                    wireframe = selected->wireframe;
                }
            }
        }
        if (isModern)
        {
            wireframe = m_visibilityWireframe;
            solid = m_visibility;
        }
        // 重複表示は通常の間接コマンドを使い、深度テスト前の重なりを Mask に記録する
        const bool coverage = m_graph->counts_coverage(m_view);
        if (coverage)
        {
            auto cleared = a_context.clear_render_target(m_graph->diagnosticMask, {});
            if (!cleared.has_value())
            {
                return cleared;
            }
        }
        const bool trace = frame.rays.shade && !coverage && !isDeferred && !isModern && !frame.usesMeshShader &&
                           !views.isWireframe && (m_view != 0 || views.primaryDisplay == SceneDisplay::Lit);
        if (trace)
        {
            solid = m_ray;
        }
        const auto pipelineHandle = coverage ? m_coverage :
            (wireframe.is_valid() && views.isWireframe ? wireframe : solid);
        auto pipeline = a_context.set_graphics_pipeline(pipelineHandle);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        if (targets.motion.is_valid())
        {
            for (const auto image : {targets.motion, targets.postSurface, targets.indirectShare})
            {
                auto cleared = a_context.clear_render_target(image, {});
                if (!cleared.has_value())
                {
                    return cleared;
                }
            }
        }
        auto boundTargets = coverage ? a_context.set_render_target(m_graph->diagnosticMask) :
            isModern ? a_context.set_render_targets(targets.visibility, targets.depth) :
            isDeferred ? a_context.set_render_targets(targets.geometry_targets(), targets.depth) :
                         targets.bind_forward(a_context);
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
            for (const auto gBuffer : targets.surface_targets())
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
        {
            return clear;
        }
        auto inputs = bind_scene_inputs(a_context, frame, *camera);
        if (!inputs.has_value())
        {
            return inputs;
        }
        const auto &buffers = m_graph->buffers[m_view];
        if (native->captures_statistics() && !frame.pages.empty())
        {
            const auto *output = frame.usesMeshShader && frame.meshletCullFlags != 0 ? &buffers[MeshletOutput] : nullptr;
            auto capture = native->capture_draws(buffers[CommandCounts], static_cast<std::uint32_t>(frame.pages.size()),
                                                  frame.candidateCounts[m_view], output);
            if (!capture.has_value())
            {
                return capture;
            }
        }
        // Visibility ID や GBuffer、デバッグ表示を粗くしない。UI 前には Scope が通常レートを復帰する
        std::optional<dx12::SceneRateScope> shadingRate;
        if (!isModern && !isDeferred && !views.isWireframe &&
            (m_view != 0 || views.primaryDisplay == SceneDisplay::Lit || views.primaryDisplay == SceneDisplay::ShadingRate))
        {
            auto applied = shadingRate.emplace().apply(*m_graph->scene->resources->device.device(), *native,
                                             views.shadingRate, m_graph->scene->shadingRateTier,
                                             m_graph->scene->shadingRateTile, m_graph->current.views[m_view].width,
                                             m_graph->current.views[m_view].height,
                                             frame.shadingRateImages[m_view]);
            if (!applied.has_value())
            {
                return applied;
            }
        }
        const auto recordIndexed = [&](bool a_picking) -> Result<void>
        {
            if (a_picking)
            {
                m_graph->picking->set_viewport(*native);
            }
            auto bound = bind_mesh_materials(a_context, *m_graph, frame, MeshBindingLayout::Indexed);
            if (!bound.has_value())
            {
                return bound;
            }
            if (trace && !a_picking)
            {
                const auto &rays = frame.rays;
                const auto first = m_graph->materialFilters.heap ? 14u : 13u;
                const std::array<const IGpuResource *, 4> inputs{
                    &rays.scene->top_level(), rays.surfaces.get(), rays.world.get(),
                    rays.probes ? rays.probes.get() : rays.surfaces.get()};
                for (std::uint32_t i = 0; i < inputs.size(); ++i)
                {
                    bound = a_context.bind_external_buffer_srv(*inputs[i], first + i);
                    if (!bound.has_value())
                    {
                        return bound;
                    }
                }
            }

            // GPU が決めた BaseVertex と FirstIndex はいずれも Page 先頭からの位置
            for (std::size_t index = 0; index < frame.pages.size(); ++index)
            {
                const auto &page = frame.pages[index];
                if (frame.usesMeshShader && !page.hasIndexedFallback)
                {
                    continue;
                }
                const auto &draw = frame.meshes[page.meshLeaseIndex]->draw_range();
                bound = a_context.bind_mesh(draw, MeshVertexOrigin::Page);
                if (!bound.has_value())
                {
                    return bound;
                }
                auto recorded = a_context.execute_indirect({buffers[Arguments], buffers[CommandCounts],
                    page.gpu.firstCommand * sizeof(IndirectDraw), index * sizeof(std::uint32_t),
                    page.maxCommands, sizeof(IndirectDraw)});
                if (!recorded.has_value())
                {
                    return recorded;
                }
            }
            return Result<void>::success();
        };
        auto indexed = recordIndexed(false);
        // 選択要求時だけ同じ間接引数とマスクを再使用する。専用描画を使う形状は CPU 側へ戻す
        if (indexed.has_value() && m_view == 0 && m_graph->picking && views.primaryPick &&
            !frame.usesMeshShader && frame.skinnedDraws.empty() && frame.translucentDraws.empty() &&
            !views.isWireframe)
        {
            shadingRate.reset();
            auto pick = m_graph->picking->bind(a_context, *m_graph->scene->resources->device.device(),
                views.primaryPick, frame.transformObjects, m_graph->scene->active->snapshot.objects.size());
            if (!pick.has_value())
            {
                return pick;
            }
            pick = bind_scene_inputs(a_context, frame, *camera);
            if (!pick.has_value())
            {
                return pick;
            }
            return recordIndexed(true);
        }
        if (!indexed.has_value() || !frame.usesMeshShader)
        {
            return indexed;
        }

        const bool useAmplification = frame.meshletCullFlags != 0;
        const bool cullTriangles = views.gpuMeshletTriangleCulling;
        const auto &meshPipelines = useAmplification ? m_meshCullPipelines : m_meshPipelines;
        auto selectedMesh = meshPipelines[cullTriangles];
        if (coverage)
        {
            selectedMesh = m_meshCoverage[useAmplification][cullTriangles];
        }
        else if (m_graph->materialFilters.heap)
        {
            // 材質診断では影を評価しない。通常表示と照明診断はそのフレームで影を使う場合だけ影付き版を選ぶ
            const bool shadows = (frame.lighting.flags & k_shadowEnabledMask) != 0;
            const auto display = m_view == 0 ? views.primaryDisplay : SceneDisplay::Lit;
            if (display == SceneDisplay::DirectLight || display == SceneDisplay::IndirectLight)
            {
                const auto &lights = shadows ? m_meshLightView : m_meshLightViewWithoutShadows;
                selectedMesh = lights[useAmplification][cullTriangles];
            }
            else if (is_material_display(display, m_graph->options.enablePostProcessing))
            {
                selectedMesh = m_meshMaterialView[useAmplification][cullTriangles];
            }
            else if (!shadows)
            {
                selectedMesh = m_meshWithoutShadows[useAmplification][cullTriangles];
            }
        }
        auto meshPipeline = a_context.set_graphics_pipeline(selectedMesh);
        if (!meshPipeline.has_value())
        {
            return meshPipeline;
        }
        auto meshTargets = coverage ? a_context.set_render_target(m_graph->diagnosticMask)
                                    : targets.bind_forward(a_context);
        if (!meshTargets.has_value())
        {
            return meshTargets;
        }
        inputs = bind_scene_inputs(a_context, frame, *camera, useAmplification, true);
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
        a_root.parameters[k_lightingTransformsRootIndex].visibility = ShaderVisibility::All;
        a_root.parameters.resize(k_meshSrvsRootIndex);
        for (std::uint32_t shaderRegister = 4; shaderRegister <= 9; ++shaderRegister)
        {
            // 頂点と三角形の Index を t5 にまとめた分を AS の出力カウンターに割り当てる
            if (a_root.parameters.size() == k_meshletOutputRootIndex)
            {
                a_root.parameters.push_back({RootParameterType::UnorderedAccess, ShaderVisibility::Amplification, 0});
                continue;
            }
            a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Mesh, shaderRegister});
        }
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 10});
        // カリングの入力を 2 DWORD にまとめ、Sampler Table を含めて Root を 64 DWORD 以内に収める
        a_root.parameters.push_back({RootParameterType::Constants, ShaderVisibility::All, 5, 0, 2});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 11});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 12});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 13});
        a_root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Amplification, 14});
        m_graph->materialFilters.append(a_root);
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
        auto pixelDesc = mesh_pixel_shader(m_graph->scene->texturePool.slot_count(), false,
                                           m_graph->options.enablePostProcessing);
        pixelDesc.name = "Scene.MeshShader.PS";
        pixelDesc.entryPoint = "ps_mesh_slim";
        // PS は各モードで一度だけ作成し、AS の有無と面カリングの全組み合わせで使い回す
        struct WarpMeshVariant final
        {
            const char *suffix;
            const char *entry;
            const char *mode;
            meshVariants &pipelines;
            ShaderBlobHandle shader{};
        };
        std::array variants{
            WarpMeshVariant{".WithoutShadows", "ps_mesh_without_shadows", "CUE_WARP_LIT=1", m_meshWithoutShadows},
            WarpMeshVariant{".LightView", "ps_mesh_slim", "CUE_WARP_LIGHT_VIEW=1", m_meshLightView},
            WarpMeshVariant{".LightViewWithoutShadows", "ps_mesh_without_shadows", "CUE_WARP_LIGHT_VIEW=1",
                            m_meshLightViewWithoutShadows},
            WarpMeshVariant{".MaterialView", "ps_mesh_slim", "CUE_WARP_MATERIAL_VIEW=1", m_meshMaterialView}};
        if (m_graph->materialFilters.heap)
        {
            pixelDesc.defines.emplace_back("CUE_WARP_MATERIAL_SAMPLER=1");
            for (auto &variant : variants)
            {
                // 副 View は通常表示だけを使う
                if (m_view != 0 && &variant.pipelines != &m_meshWithoutShadows)
                {
                    continue;
                }
                auto desc = pixelDesc;
                desc.name += variant.suffix;
                desc.entryPoint = variant.entry;
                desc.defines.emplace_back(variant.mode);
                auto shader = a_builder.create_shader_blob(std::move(desc));
                if (!shader.has_value())
                {
                    return Result<void>::failure(*shader.try_error());
                }
                variant.shader = shader.take_value();
            }
            pixelDesc.defines.emplace_back("CUE_WARP_LIT=1");
        }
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
                for (auto &variant : variants)
                {
                    if (!variant.shader.is_valid())
                    {
                        continue;
                    }
                    auto desc = a_pipeline;
                    desc.name += variant.suffix;
                    desc.pixelShader = variant.shader;
                    auto result = a_builder.create_graphics_pipeline(std::move(desc));
                    if (!result.has_value())
                    {
                        return Result<void>::failure(*result.try_error());
                    }
                    variant.pipelines[useAmplification][cullTriangles] = result.take_value();
                }
                if (m_coverage.is_valid())
                {
                    auto count = create_coverage_pipeline(a_builder, a_pipeline,
                        m_graph->scene->texturePool.slot_count(), true);
                    if (!count.has_value())
                    {
                        return Result<void>::failure(*count.try_error());
                    }
                    m_meshCoverage[useAmplification][cullTriangles] = count.take_value();
                }
            }
        }
        // 全 Variant の Root に合わせた Command Signature を、間接描画のレイアウトを変えずに使う
        auto signature = m_graph->scene->resources->pipelines.create_mesh_dispatch_command_signature(
            m_meshPipelines.front(), 0, k_meshDispatchConstants);
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        return Result<void>::success();
    }

    /// @brief Geometry の方式に関係なく同じ Frame の変換、候補、ライトを渡す
    Result<void> bind_scene_inputs(FrameGraphContext &a_context, const MeshFrame &a_frame,
                                   const RenderCameraData &a_camera, bool a_bindMeshCullInputs = false,
                                   bool a_isMeshShader = false)
    {
        auto viewport = a_context.set_viewport_scissor(m_graph->current.views[m_view].width, m_graph->current.views[m_view].height);
        if (!viewport.has_value())
        {
            return viewport;
        }
        const auto &buffers = m_graph->buffers[m_view];
        const std::array srvs = {buffers[Transforms], m_graph->candidate_buffer(a_frame, m_view), buffers[Instances]};
        for (std::uint32_t index = 0; index < srvs.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(srvs[index], index + 1);
            if (!bound.has_value())
            {
                return bound;
            }
        }
        if (a_bindMeshCullInputs)
        {
            auto output = a_context.bind_buffer_uav(buffers[MeshletOutput], k_meshletOutputRootIndex);
            if (!output.has_value())
            {
                return output;
            }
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
        if (a_isMeshShader)
        {
            const auto &targets = m_graph->targets[m_view];
            // Occluder がいない View は Build も実行されず、この Frame に有効な Depth が存在しない
            auto flags = a_frame.occluders[m_view].empty()
                ? a_frame.meshletCullFlags & ~k_meshletOcclusionCull : a_frame.meshletCullFlags;
            if (a_bindMeshCullInputs && static_cast<dx12::DX12FrameGraphContext &>(a_context).captures_statistics())
            {
                flags |= k_meshletCaptureOutput;
            }
            // D3D12 の最大 16384² でも先頭段は 4096²、階層の全要素数は 27 bit に収まる
            // 1～16384 の各辺を 0 起点の 14 bit とし、上位 4 bit に判定フラグを格納する
            static_assert((k_meshletFrustumCull | k_meshletConeCull | k_meshletOcclusionCull | k_meshletCaptureOutput) < 16u);
            const auto dimensions = (a_context.width() - 1u) | ((a_context.height() - 1u) << 14u);
            const std::array constants{dimensions | (flags << 28u),
                static_cast<std::uint32_t>(targets.hiZLevels.size()) | (targets.previousDepthOffset << 5)};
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
        auto lighting = lighting_for_view(a_frame, a_camera, clusters.parameters[a_context.frame_index()]);
        lighting.displayAndFilter = pack_display_and_filter(m_graph->scene->active->views, m_view,
                                                            a_frame.motionOffsets[m_view]);
        const auto packed = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(lighting);
        return a_context.set_root_constants(k_lightingRootIndex, packed);
    }

    /// @brief Page 単位の Meshlet と属性を渡し、共通経路から間接 Dispatch を記録する
    Result<void> dispatch_meshes(dx12::DX12FrameGraphContext &a_context, const MeshFrame &a_frame)
    {
        const auto &buffers = m_graph->buffers[m_view];
        const bool cull = a_frame.meshletCullFlags != 0;
        TimingTraceScope scope(cull ? "Scene.MeshShader.CullSubmit" : "Scene.MeshShader.Submit");
        MeshDispatchMarker marker(a_context, cull);
        auto bound = bind_mesh_materials(a_context, *m_graph, a_frame, MeshBindingLayout::MeshShader);
        if (!bound.has_value())
        {
            return bound;
        }
        for (std::size_t index = 0; index < a_frame.pages.size(); ++index)
        {
            const auto &page = a_frame.pages[index];
            if (!page.meshlets)
            {
                continue;
            }
            const auto &data = *page.meshlets->data;
            for (std::uint32_t stream = 0; stream < page.meshlets->geometryOffsets.size(); ++stream)
            {
                bound = a_context.bind_external_buffer_srv(data, k_meshSrvsRootIndex + stream,
                                                           page.meshlets->geometryOffsets[stream]);
                if (!bound.has_value())
                {
                    return bound;
                }
            }
            if (cull)
            {
                bound = a_context.bind_external_buffer_srv(data, k_meshCullBoundsRootIndex, page.meshlets->boundsOffset);
                if (!bound.has_value())
                {
                    return bound;
                }
                bound = a_context.bind_external_buffer_srv(data, k_meshCullConesRootIndex, page.meshlets->conesOffset);
                if (!bound.has_value())
                {
                    return bound;
                }
            }
            const auto &draw = a_frame.meshes[page.meshLeaseIndex]->draw_range();
            for (std::uint32_t stream = 0; stream < draw.vertices.size(); ++stream)
            {
                const auto *resource = draw.vertices[stream].resource;
                if (!resource)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.mesh_stream"});
                }
                bound = a_context.bind_external_buffer_srv(*resource, k_meshSrvsRootIndex + 3 + stream);
                if (!bound.has_value())
                {
                    return bound;
                }
            }
            auto recorded = a_context.execute_indirect({buffers[MeshArguments], buffers[MeshCommandCounts],
                page.gpu.firstCommand * sizeof(IndirectMeshDispatch), index * sizeof(std::uint32_t),
                page.maxCommands, sizeof(IndirectMeshDispatch), MeshIndirectKind::DispatchMesh, k_meshDispatchConstants});
            if (!recorded.has_value())
            {
                return recorded;
            }
        }
        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_wireframe;
    PipelineStateHandle m_coverage;
    PipelineStateHandle m_ray;
    PipelineStateHandle m_opaque;
    struct WarpPipelines final
    {
        PipelineStateHandle solid;
        PipelineStateHandle wireframe;
    };
    WarpPipelines m_withoutShadows;
    WarpPipelines m_defaultMaterial;
    WarpPipelines m_defaultMaterialWithoutShadows;
    WarpPipelines m_warpLit;
    WarpPipelines m_warpLitWithoutShadows;
    WarpPipelines m_warpLightView;
    WarpPipelines m_warpLightViewWithoutShadows;
    WarpPipelines m_warpMaterialView;
    WarpPipelines m_warpGBuffer;
    std::array<PipelineStateHandle, 2> m_meshPipelines;
    std::array<PipelineStateHandle, 2> m_meshCullPipelines;
    using meshVariants = std::array<std::array<PipelineStateHandle, 2>, 2>;
    meshVariants m_meshCoverage{};
    meshVariants m_meshMaterialView{};
    meshVariants m_meshLightView{};
    meshVariants m_meshWithoutShadows{};
    meshVariants m_meshLightViewWithoutShadows{};
    PipelineStateHandle m_deferred;
    PipelineStateHandle m_deferredWireframe;
    PipelineStateHandle m_visibility;
    PipelineStateHandle m_visibilityWireframe;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
    std::array<float, 4> m_clearColor{};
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
                           {RootParameterType::Constants, ShaderVisibility::All, 1, 0, k_lightingDwordCount},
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
        root.samplers = material_samplers();
        m_graph->materialFilters.append(root);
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
        auto pixelDesc = mesh_pixel_shader(textureSlots, false,
                                           !m_isTranslucent && m_graph->options.enablePostProcessing);
        if (m_isTranslucent)
        {
            pixelDesc.name = std::string(name()) + ".PS";
            pixelDesc.entryPoint = "ps_translucent";
            if (m_graph->options.enablePostProcessing)
            {
                pixelDesc.defines.emplace_back("CUE_POST_SURFACES=1");
            }
        }
        auto pixel = a_builder.create_shader_blob(pixelDesc);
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
        if (m_graph->options.enablePostProcessing)
        {
            if (!m_isTranslucent)
            {
                pipeline.additionalRenderTargetFormats.push_back(k_gBufferFormat);
            }
            pipeline.additionalRenderTargetFormats.push_back(k_postSurfaceFormat);
            pipeline.additionalRenderTargetFormats.push_back(k_shareFormat);
        }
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
        if (m_graph->scene->resources->device.is_warp())
        {
            auto lit = create_warp_pipeline(a_builder, pipeline, std::move(pixelDesc), ".WarpLit",
                                            {"CUE_WARP_MATERIAL_SAMPLER=1", "CUE_WARP_LIT=1"});
            if (!lit.has_value())
            {
                return Result<void>::failure(*lit.try_error());
            }
            m_warpLit = lit.take_value();
        }
        m_pipeline = created.take_value();
        if (m_view == 0 && m_graph->options.enablePrimaryDebug)
        {
            auto coverage = create_coverage_pipeline(a_builder, pipeline, textureSlots);
            if (!coverage.has_value())
            {
                return Result<void>::failure(*coverage.try_error());
            }
            m_coverage = coverage.take_value();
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
        if (m_coverage.is_valid())
        {
            auto mask = a_builder.use(m_graph->diagnosticMask, FrameGraphAccess::Write,
                                      FrameGraphResourceState::RenderTarget);
            if (!mask.has_value())
            {
                return mask;
            }
        }
        const auto &targets = m_graph->targets[m_view];
        if (targets.motion.is_valid())
        {
            if (!m_isTranslucent)
            {
                auto written = a_builder.use(targets.motion, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
                if (!written.has_value())
                {
                    return written;
                }
            }
            auto surfaces = targets.describe_post_surfaces(a_builder);
            if (!surfaces.has_value())
            {
                return surfaces;
            }
        }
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
        // 6 分割の GBuffer に、通常の画角で描くスキンや半透明を重ねない
        if (!camera || (m_view == 0 && m_graph->scene->active->views.primaryDisplay == SceneDisplay::GBuffer) ||
            (!m_isTranslucent && frame.skinnedDraws.empty()) ||
            (m_isTranslucent && (m_graph->is_reference(m_view) || !m_graph->scene->active->hasTranslucentMaterials)))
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
        const auto &views = m_graph->scene->active->views;
        const bool coverage = m_graph->counts_coverage(m_view);
        const bool warpLit = m_warpLit.is_valid() && (m_view != 0 || views.primaryDisplay == SceneDisplay::Lit);
        auto selected = a_context.set_graphics_pipeline(coverage ? m_coverage :
            (views.isWireframe && m_wireframe.is_valid() ? m_wireframe : (warpLit ? m_warpLit : m_pipeline)));
        if (!selected.has_value())
        {
            return selected;
        }
        const auto &targets = m_graph->targets[m_view];
        // 半透明は不透明の Depth と Motion を維持し、最後に合成した反射面の情報だけを残す
        const auto bind = [&]() -> Result<void>
        {
            if (coverage)
            {
                return a_context.set_render_target(m_graph->diagnosticMask);
            }
            if (!m_isTranslucent)
            {
                return targets.bind_forward(a_context);
            }
            if (targets.postSurface.is_valid())
            {
                return a_context.set_render_targets(
                    std::array{targets.color, targets.postSurface, targets.indirectShare}, targets.depth);
            }
            return a_context.set_render_targets(targets.color, targets.depth);
        };
        auto bound = bind();
        if (!bound.has_value())
        {
            return bound;
        }
        auto viewport = a_context.set_viewport_scissor(m_graph->current.views[m_view].width, m_graph->current.views[m_view].height);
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
        // 半透明面は不透明の深度区間外にも存在するので、狭めたリストを使用しない
        const bool useAll = m_isTranslucent && m_graph->scene->active->views.lightList == SceneLightList::GpuTiles;
        auto lighting = lighting_for_view(frame, *camera, useAll ? dx12::ClusterLightParameters{}
                                                               : clusters.parameters[a_context.frame_index()]);
        lighting.displayAndFilter = pack_display_and_filter(m_graph->scene->active->views, m_view);
        const auto packed = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(lighting);
        auto constants = a_context.set_root_constants(1, packed);
        if (!constants.has_value())
        {
            return constants;
        }
        auto materials = bind_mesh_materials(a_context, *m_graph, frame, MeshBindingLayout::Direct);
        if (!materials.has_value())
        {
            return materials;
        }
        return m_isTranslucent ? record_translucent(a_context, frame, sorted, upload.get())
                               : record_draws(a_context, frame);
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
            if ((draw.viewMask & (1u << m_view)) != 0 && is_translucent(a_frame, draw.materialId))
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
            const auto &active = *m_graph->scene->active;
            if (m_view == 0 && active.views.primaryDisplay == SceneDisplay::EntityId)
            {
                set_entity_color(objects[index].world, active.snapshot, draw.objectIndex);
            }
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

    /// @brief Material と各区画の Object・Palette を設定し、Mesh 内の頂点番号で描画する
    static Result<void> draw_section(FrameGraphContext &a_context, const IGpuResource &a_upload,
                                     std::uint64_t a_paletteOffset, std::uint64_t a_objectOffset,
                                     const std::array<std::uint32_t, 2> &a_constants, MeshIndexRange a_indices)
    {
        auto bound = a_context.bind_external_buffer_srv(a_upload, 8, a_paletteOffset);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = a_context.bind_external_buffer_srv(a_upload, 9, a_objectOffset);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = a_context.set_root_constants(0, a_constants);
        if (!bound.has_value())
        {
            return bound;
        }
        return a_context.draw_indexed_instanced(a_indices.indexCount, 1, a_indices.firstIndex, 0, 0);
    }

    /// @brief 透明な区画だけを Depth Write を無効にした PSO で遠方から記録する
    Result<void> record_translucent(FrameGraphContext &a_context, const MeshFrame &a_frame,
                                    std::span<const SortedDraw> a_draws,
                                    const dx12::DX12GpuResource *a_staticUpload) const
    {
        const MeshDrawRange *previous = nullptr;
        for (const auto &item : a_draws)
        {
            const auto *skin = item.isSkinned ? &a_frame.skinnedDraws[item.index] : nullptr;
            const auto *draw = item.isSkinned ? nullptr : &a_frame.translucentDraws[item.index];
            const auto *geometry = skin ? &a_frame.skinnedGeometries[skin->geometryIndex] : nullptr;
            const auto &range = skin ? geometry->mesh->draw_range() : a_frame.meshes[draw->meshIndex]->draw_range();
            if (previous != &range)
            {
                auto bound = a_context.bind_mesh(range, MeshVertexOrigin::Mesh);
                if (!bound.has_value())
                {
                    return bound;
                }
                previous = &range;
            }
            const auto &upload = skin ? *a_frame.skinnedUpload : *a_staticUpload;
            const auto objectOffset = skin ? skin->objectOffset + m_view * sizeof(SkinnedObjectRecord)
                                           : item.index * sizeof(SkinnedObjectRecord);
            // 静的な透明形状では未使用の重み入力にも有効な Buffer を設定する
            const auto &influences = skin ? *geometry->asset->skin.influences : upload;
            auto bound = a_context.bind_external_buffer_srv(influences, 7);
            if (!bound.has_value())
            {
                return bound;
            }
            auto result = draw_section(a_context, upload, skin ? skin->paletteOffset : 0u, objectOffset,
                                       {skin ? skin->materialId : draw->materialId, skin ? 1u : 0u},
                                       skin ? skin->indices : draw->indices);
            if (!result.has_value())
            {
                return result;
            }
        }
        return Result<void>::success();
    }

    /// @brief Page の位置を頂点 Buffer View へ吸収し、Vertex ID と重みの Index を揃える
    Result<void> record_draws(FrameGraphContext &a_context, const MeshFrame &a_frame) const
    {
        std::optional<std::size_t> previousGeometry;
        for (const auto &draw : a_frame.skinnedDraws)
        {
            if ((draw.viewMask & (1u << m_view)) == 0 || is_translucent(a_frame, draw.materialId))
            {
                continue;
            }
            if (previousGeometry != draw.geometryIndex)
            {
                const auto &geometry = a_frame.skinnedGeometries[draw.geometryIndex];
                auto bound = a_context.bind_mesh(geometry.mesh->draw_range(), MeshVertexOrigin::Mesh);
                if (!bound.has_value())
                {
                    return bound;
                }
                bound = a_context.bind_external_buffer_srv(*geometry.asset->skin.influences, 7);
                if (!bound.has_value())
                {
                    return bound;
                }
                previousGeometry = draw.geometryIndex;
            }
            auto result = draw_section(a_context, *a_frame.skinnedUpload, draw.paletteOffset,
                                       draw.objectOffset + m_view * sizeof(SkinnedObjectRecord),
                                       {draw.materialId, 0u}, draw.indices);
            if (!result.has_value())
            {
                return result;
            }
        }
        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    bool m_isTranslucent;
    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_uploads;
    PipelineStateHandle m_warpLit;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_wireframe;
    PipelineStateHandle m_coverage;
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
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0, 4},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 69}};
        root.samplers = material_samplers();
        m_graph->materialFilters.append(root);
        root.isDirectResourceHeapIndexingEnabled = true;
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::Modern, *signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob(
            {"MaterialResolve.VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        ShaderCompileDesc resolve{"MaterialResolve.PS", "Hlsl/ModernVisibility.hlsl", "ps_resolve",
                                  ShaderStage::Pixel, "ps_6_6"};
        if (m_graph->options.enablePostProcessing)
        {
            resolve.defines.push_back("CUE_SCENE_MOTION=1");
        }
        auto pixel = a_builder.create_shader_blob(resolve);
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
        pipeline.additionalRenderTargetFormats = {
                k_gBufferFormat, k_gBufferFormat, k_gBufferFormat, k_gBufferFormat, k_gBufferFormat};
        if (m_graph->options.enablePostProcessing)
        {
            pipeline.additionalRenderTargetFormats.push_back(k_gBufferFormat);
        }
        if (m_graph->scene->resources->device.is_warp())
        {
            auto variant = create_warp_pipeline(a_builder, pipeline, std::move(resolve), ".WarpFilter",
                                                {"CUE_WARP_MATERIAL_SAMPLER=1"});
            if (!variant.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::Modern, *variant.try_error());
            }
            m_warpFilter = variant.take_value();
        }
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::Modern, *created.try_error());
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
                                  buffers[LightingTransforms], buffers[Lights]};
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
        for (const auto handle : targets.geometry_targets())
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
        if (!m_graph->is_visible(m_view) || m_graph->counts_coverage(m_view) ||
            m_graph->scene->active->views.meshMode != SceneMeshMode::Modern)
        {
            return Result<void>::success();
        }
        const auto &targets = m_graph->targets[m_view];
        for (const auto handle : targets.geometry_targets())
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
        std::optional<dx12::DX12SamplerBinding> sampler;
        if (m_graph->materialFilters.heap)
        {
            const auto filter = m_graph->scene->active->views.textureFilter;
            sampler.emplace(*m_graph->materialFilters.heap.Get(), 8u, static_cast<std::uint32_t>(filter));
        }
        auto pipeline = native->set_graphics_pipeline(sampler ? m_warpFilter : m_pipeline, *descriptors.heap.Get(),
                                                      sampler ? &*sampler : nullptr);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto bound = native->set_render_targets(targets.geometry_targets());
        if (!bound.has_value())
        {
            return bound;
        }
        auto viewport = a_context.set_viewport_scissor(m_graph->current.views[m_view].width, m_graph->current.views[m_view].height);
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
        auto lights = a_context.bind_buffer_srv(buffers[Lights], 7);
        if (!lights.has_value())
        {
            return lights;
        }
        auto materials = native->bind_external_graphics_srv(*frame.materials->records, 4);
        if (!materials.has_value())
        {
            return materials;
        }
        auto settings = frame.lighting;
        settings.displayAndFilter = pack_display_and_filter(m_graph->scene->active->views, m_view, frame.motionOffsets[m_view]);
        const auto lighting = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(settings);
        auto lightConstants = a_context.set_root_constants(5, lighting);
        if (!lightConstants.has_value())
        {
            return lightConstants;
        }
        const auto slot = frame.materials->textures->slotCount;
        const std::array viewportConstants = {std::bit_cast<std::uint32_t>(1.0f / float(m_graph->current.views[m_view].width)),
                                              std::bit_cast<std::uint32_t>(1.0f / float(m_graph->current.views[m_view].height)),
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
    PipelineStateHandle m_warpFilter;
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
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 2, 0, k_deferredCameraDwordCount},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 10},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 11},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 12},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 14},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 13}};
        auto rootHandle = a_builder.create_root_signature(root);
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
        // GBuffer の Heap を維持し、Forward の Material Table とは独立した 1 枚の SRV を使う
        ShaderCompileDesc lighting{"DeferredLighting.PS", "Hlsl/StaticMesh.hlsl", "ps_deferred", ShaderStage::Pixel};
        lighting.defines.emplace_back("CUE_DEFERRED_LIGHTING=1");
        if (m_graph->options.enablePostProcessing)
        {
            lighting.defines.emplace_back("CUE_POST_SURFACES=1");
        }
        auto pixel = a_builder.create_shader_blob(lighting);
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
        if (m_graph->options.enablePostProcessing)
        {
            pipeline.additionalRenderTargetFormats = {k_postSurfaceFormat, k_shareFormat};
        }
        // Deferred では Geometry と独立して照明のシェーダーも分離する
        if (m_graph->scene->resources->device.is_warp())
        {
            auto lit = create_warp_pipeline(a_builder, pipeline, lighting, ".WarpLit", {"CUE_WARP_LIT=1"});
            if (!lit.has_value())
            {
                return Result<void>::failure(*lit.try_error());
            }
            m_warpLit = lit.take_value();
            if (m_view == 0)
            {
                auto light = create_warp_pipeline(a_builder, pipeline, lighting, ".LightView",
                                                  {"CUE_WARP_LIGHT_VIEW=1"});
                if (!light.has_value())
                {
                    return Result<void>::failure(*light.try_error());
                }
                m_warpLightView = light.take_value();
                auto diagnostic = create_warp_pipeline(a_builder, pipeline, lighting, ".MaterialView",
                                                       {"CUE_WARP_MATERIAL_VIEW=1"});
                if (!diagnostic.has_value())
                {
                    return Result<void>::failure(*diagnostic.try_error());
                }
                m_warpMaterialView = diagnostic.take_value();
            }
        }
        m_format = pipeline.renderTargetFormat;
        if (m_graph->options.enableRayLighting)
        {
            const auto slots = m_graph->scene->texturePool.slot_count();
            root.name += ".DXR";
            root.parameters.push_back({RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, slots - 1});
            append_ray_inputs(root, ShaderVisibility::Pixel, true);
            root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
            auto signature = a_builder.create_root_signature(std::move(root));
            lighting.name += ".DXR";
            lighting.targetProfile = "ps_6_5";
            lighting.defines.emplace_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(slots));
            lighting.defines.emplace_back("CUE_RAY_LIGHTING=1");
            auto shader = a_builder.create_shader_blob(std::move(lighting));
            if (!signature.has_value() || !shader.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::InlineRayTracing,
                                              signature.has_value() ? *shader.try_error() : *signature.try_error());
            }
            auto ray = pipeline;
            ray.name += ".DXR";
            ray.rootSignature = signature.take_value();
            ray.pixelShader = shader.take_value();
            auto created = a_builder.create_graphics_pipeline(std::move(ray));
            if (!created.has_value())
            {
                return m_graph->setup_failure(OptionalPipeline::InlineRayTracing, *created.try_error());
            }
            m_ray = created.take_value();
        }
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
                                  targets.gBuffer[2], targets.gBuffer[3], targets.gBuffer[4], targets.gBuffer[5],
                                  m_graph->shadowAtlas,
                                  m_graph->buffers[m_view][Lights], clusters.ranges, clusters.indices};
        for (const auto handle : reads)
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        auto surfaces = targets.describe_post_surfaces(a_builder);
        if (!surfaces.has_value())
        {
            return surfaces;
        }
        return a_builder.use(targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief Frame に固定された照明方式と Camera で可視 Pixel を解決する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(m_view);
        const auto frameIndex = a_context.frame_index();
        auto &frame = m_graph->frames[frameIndex];
        if (!camera || m_graph->counts_coverage(m_view) ||
            m_graph->scene->active->views.lightingMode != SceneLightingMode::Deferred ||
            frame.candidateCounts[m_view] == 0)
        {
            return Result<void>::success();
        }

        const auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                          m_graph->view_aspect(m_view, a_context),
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
        // 逆射影用の定数で使用しないアフィン行列の最終列に、サンプル位置を渡す
        cameraConstants.inverseView[3] = frame.projections[m_view].values[2][0];
        cameraConstants.inverseView[7] = frame.projections[m_view].values[2][1];

        const bool trace = frame.rays.shade &&
            (m_view != 0 || m_graph->scene->active->views.primaryDisplay == SceneDisplay::Lit);
        auto selected = m_pipeline;
        if (m_warpLit.is_valid())
        {
            const auto display = m_view == 0 ? m_graph->scene->active->views.primaryDisplay : SceneDisplay::Lit;
            if (display == SceneDisplay::Lit || display == SceneDisplay::ShadingRate)
            {
                selected = m_warpLit;
            }
            else if (display == SceneDisplay::DirectLight || display == SceneDisplay::IndirectLight)
            {
                selected = m_warpLightView;
            }
            else if (is_material_display(display, m_graph->options.enablePostProcessing) ||
                     display == SceneDisplay::GBuffer)
            {
                selected = m_warpMaterialView;
            }
        }
        auto pipeline = a_context.set_graphics_pipeline(trace ? m_ray : selected);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        const auto &targets = m_graph->targets[m_view];
        auto target = targets.postSurface.is_valid()
            ? static_cast<dx12::DX12FrameGraphContext &>(a_context).set_render_targets(
                  std::array{targets.color, targets.postSurface, targets.indirectShare})
            : a_context.set_render_target(targets.color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(m_graph->current.views[m_view].width, m_graph->current.views[m_view].height);
        if (!viewport.has_value())
        {
            return viewport;
        }
        // 追加の材質値は既存のライト用 Root Parameter の後ろへ束縛する
        for (std::uint32_t index = 2; index < targets.surface_targets().size(); ++index)
        {
            auto result = a_context.bind_texture2d(targets.gBuffer[index], 8 + index - 2);
            if (!result.has_value())
            {
                return result;
            }
        }
        // 影がない Frame も有効な SRV を束縛する。実際の読み出しは光源別フラグで制御する
        auto atlas = a_context.bind_texture2d(m_graph->shadowAtlas, 12);
        if (!atlas.has_value())
        {
            return atlas;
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
        auto lighting = lighting_for_view(frame, *camera, clusters.parameters[frameIndex]);
        lighting.displayAndFilter = pack_display_and_filter(m_graph->scene->active->views, m_view);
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
        if (!trace)
        {
            return a_context.draw_instanced(3, 1);
        }
        // 新しい Heap 上で GBuffer・深度・影と Material を同時に参照する
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        auto &descriptors = frame.rayDeferred[m_view];
        const auto &g = targets.gBuffer;
        const std::array inputs{g[0], g[1], g[2], g[3], g[4], g[5], targets.depth, m_graph->shadowAtlas};
        auto ready = descriptors.prepare(native, frame.rays, inputs, targets.surface_targets().size());
        if (!ready.has_value())
        {
            return ready;
        }
        return native.record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            ID3D12DescriptorHeap *heaps[] = {descriptors.heap.Get()};
            a_list.SetDescriptorHeaps(1, heaps);
            constexpr std::array roots{0u, 1u, 8u, 9u, 10u, 11u, 2u, 12u};
            for (UINT index = 0; index < roots.size(); ++index)
            {
                a_list.SetGraphicsRootDescriptorTable(roots[index], descriptors.gpu(frame.materials->textures->slotCount + index));
            }
            a_list.SetGraphicsRootDescriptorTable(13, descriptors.gpu());
            bind_ray_inputs(a_list, frame.rays, 14, false);
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            a_list.DrawInstanced(3, 1, 0, 0);
            return Result<void>::success();
        });
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    PipelineStateHandle m_warpLit;
    PipelineStateHandle m_warpLightView;
    PipelineStateHandle m_warpMaterialView;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_ray;
    GpuTextureFormat m_format{};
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
        if (!camera || !m_graph->scene->active->views.skybox || m_graph->shows_mesh_data(m_view))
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
            m_graph->view_aspect(m_view, a_context), camera->nearClip, camera->farClip);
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
        auto viewport = a_context.set_viewport_scissor(m_graph->current.views[m_view].width, m_graph->current.views[m_view].height);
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

/// @brief DXR 1.1 では交差した頂点列を直接取得できないため、元の三角形順で面法線を保持する
void append_ray_triangles(const MeshData &a_mesh, MeshIndexRange a_range, std::vector<RayTriangle> &a_triangles)
{
    const auto positions = a_mesh.positions();
    const auto append = [&](auto a_indices)
    {
        const auto indices = a_indices.subspan(a_range.firstIndex, a_range.indexCount);
        for (std::size_t index = 0; index < indices.size(); index += 3)
        {
            const auto i = indices[index];
            const auto j = indices[index + 1];
            const auto k = indices[index + 2];
            const auto uv = a_mesh.uv0();
            RayTriangle face{math::cross(positions[j] - positions[i], positions[k] - positions[i]), {}};
            if (uv.size() == positions.size())
            {
                face.uv = {uv[i], uv[j], uv[k]};
            }
            a_triangles.push_back(face);
        }
    };
    if (a_mesh.index_format() == MeshIndexFormat::Uint16)
    {
        append(a_mesh.indices16());
    }
    else
    {
        append(a_mesh.indices32());
    }
}

/// @brief 同一 Queue 上で書き込みの前後を区切り、画面と空間それぞれの履歴を読み出せるようにする
void transition_ray_buffer(ID3D12GraphicsCommandList &a_list, dx12::DX12GpuResource &a_buffer,
                           D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {a_buffer.resource(), 0, a_before, a_after};
    a_list.ResourceBarrier(1, &barrier);
}

/// @brief Material Table の大きさは通常描画と同じ。Compute も同じスロット番号で参照する
ShaderCompileDesc ray_compute_shader(const MeshGraph &a_graph, std::string a_entry)
{
    ShaderCompileDesc desc{"RayLighting." + a_entry, "Hlsl/SceneRayLighting.hlsl", a_entry, ShaderStage::Compute, "cs_6_5"};
    desc.defines.emplace_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(a_graph.scene->texturePool.slot_count()));
    return desc;
}

/// @brief シーンの加速構造と間接光を両 View の描画に先立って一度だけ更新する
class SceneRayPreparePass final : public FrameGraphPass
{
  public:
    /// @brief GPU 枠は MeshUpload と同じものを使う
    explicit SceneRayPreparePass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph)) {}

    /// @brief 計測上も画面ごとの反射と区別する
    const char *name() const noexcept override { return "Scene.RayPrepare"; }

    /// @brief 加速構造、Probe 書き込み、両 View の参照を同じ Queue に直列化する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 1 Probe を 1 Group で評価する。UAV は実行時に初めて必要となる
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        RootSignatureDesc root;
        root.name = "RayLighting.Probes";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 1, 0, 1},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 1},
                           {RootParameterType::SrvTable, ShaderVisibility::All, 0, 1,
                            m_graph->scene->texturePool.slot_count() - 1}};
        append_ray_inputs(root, ShaderVisibility::All, false);
        root.parameters.push_back({RootParameterType::SrvTable, ShaderVisibility::All, 0, 2});
        root.samplers = {{0, 0, ShaderVisibility::All, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto signature = a_builder.create_root_signature(std::move(root));
        auto shader = a_builder.create_shader_blob(ray_compute_shader(*m_graph, "update_probes"));
        if (!signature.has_value() || !shader.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::InlineRayTracing,
                                          signature.has_value() ? *shader.try_error() : *signature.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({"RayLighting.Probes", signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::InlineRayTracing, *pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief 光源転送後に実行する。複数 Frame にまたがる履歴は一時 Resource にしない
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_graph->buffers[0][Lights], FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead);
    }

    /// @brief 提出が確定するまでは新しい加速構造も Probe の値も過去の状態として扱わない
    void on_frame_submitted(std::uint32_t a_frameIndex) noexcept override
    {
        auto &rays = m_graph->frames[a_frameIndex].rays;
        rays.submitted = rays.prepared;
        m_previous = std::move(m_pending);
        if (!m_previous)
        {
            m_probes.reset();
        }
    }

    /// @brief 光源の設定と World の配置を確定し、必要な場合だけ Probe 格子を更新する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        m_pending.reset();
        auto &frame = m_graph->frames[a_context.frame_index()];
        if (!frame.materials || !m_graph->scene->active ||
            (!m_graph->camera(0) && !m_graph->camera(1)))
        {
            return Result<void>::success();
        }
        const auto &active = *m_graph->scene->active;
        const auto &mode = active.views.rayLighting;
        if (!uses_ray_lighting(mode) || active.views.isWireframe ||
            (active.views.primaryDisplay != SceneDisplay::Lit && !m_graph->camera(1)))
        {
            return Result<void>::success();
        }
        auto &native = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        if (active.views.skybox && (mode.pathTracing || mode.reflections || mode.diffuseGi))
        {
            auto sky = prepare_skybox(*m_graph, native, frame, active.views.skybox);
            if (!sky.has_value())
            {
                return sky;
            }
        }
        auto &rays = frame.rays;
        auto status = prepare(native, frame);
        if (!status.has_value() || !rays.scene)
        {
            return status;
        }
        rays.sky = frame.skybox;
        status = upload_world(rays, active.snapshot, mode);
        if (!status.has_value())
        {
            return status;
        }
        rays.shade = !mode.pathTracing && (mode.diffuseGi || mode.occlusion || mode.shadows);
        if (!mode.diffuseGi || mode.pathTracing)
        {
            return Result<void>::success();
        }

        // 6 方向に対して RGB と距離の一次・二次モーメントを保持する
        constexpr UINT k_probeCount = 8 * 4 * 8;
        if (!m_probes)
        {
            auto probe = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {k_probeCount * 6 * 32, GpuMemoryUsage::Default, true}, L"CueEngine DDGI Probes");
            if (!probe.has_value())
            {
                return Result<void>::failure(*probe.try_error());
            }
            m_probes = probe.take_value();
        }
        rays.probes = m_probes;
        const auto number = active.frameNumber;
        const UINT samples = m_previous && m_previous->matches(rays, number, mode.resetRevision) ? m_previous->count : 0;
        status = native.set_compute_pipeline(m_pipeline);
        if (!status.has_value())
        {
            return status;
        }
        auto &list = native.command_list();
        status = frame.rayProbe.prepare(native, rays, {}, 0);
        if (!status.has_value())
        {
            return status;
        }
        native.bind_compute_heap(*frame.rayProbe.heap.Get());
        list.SetComputeRoot32BitConstant(0, samples, 0);
        list.SetComputeRootUnorderedAccessView(1, m_probes->resource()->GetGPUVirtualAddress());
        list.SetComputeRootDescriptorTable(2, frame.rayProbe.gpu());
        list.SetComputeRootDescriptorTable(6, frame.rayProbe.gpu(rays.materials->textures->slotCount - 1));
        bind_ray_inputs(list, rays, 3, true, false);
        transition_ray_buffer(list, *m_probes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list.Dispatch(k_probeCount, 1, 1);
        transition_ray_buffer(list, *m_probes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (rays.canReuse)
        {
            m_pending = ray_history_key(rays, number, mode.resetRevision, samples + 1);
        }
        return Result<void>::success();
    }

  private:
    /// @brief 先頭に格子設定、次に点・スポット・平行光を通常の GPU ライト一覧と同じ順で並べる
    Result<void> upload_world(RayFrame &a_frame, const SceneRenderSnapshot &a_scene, const SceneRayLighting &a_mode)
    {
        const auto ambient = a_scene.ambientLight.value_or(RenderAmbientLight{{}, 0.0f});
        const auto color = ambient.color * ambient.intensity;
        auto &data = a_frame.parameters;
        const auto &p = a_mode.probeCenter;
        data.clear();
        data.push_back({p[0], p[1], p[2], a_mode.probeSpacing});
        data.push_back({color.x, color.y, color.z, a_mode.giIntensity});
        data.push_back({float(a_scene.pointLights.size()), float(a_scene.spotLights.size()),
                        float(a_scene.directionalLights.size()), a_mode.probeHistory});
        data.push_back({float(a_mode.shadows), float(a_mode.occlusion), float(a_mode.diffuseGi), float(a_mode.denoise)});
        const auto &view = m_graph->scene->active->views;
        data.push_back({std::cos(view.skyboxRotationRadians), std::sin(view.skyboxRotationRadians),
                        a_frame.sky ? view.skyboxIntensity : -1.0f, 0});
        const auto append = [&](math::float3 a_vector, float a_range, const auto &a_light,
                                math::float3 a_direction = {}, float a_inner = 0, float a_outer = 0)
        {
            data.push_back({a_vector.x, a_vector.y, a_vector.z, a_range});
            data.push_back({a_light.color.x, a_light.color.y, a_light.color.z, a_light.intensity});
            data.push_back({a_direction.x, a_direction.y, a_direction.z, a_outer});
            data.push_back({a_inner, float(a_light.castsShadow), 0, 0});
        };
        for (const auto &light : a_scene.pointLights)
        {
            append(light.position, light.range, light);
        }
        for (const auto &light : a_scene.spotLights)
        {
            append(light.position, light.range, light, light.direction, light.cosInnerAngle, light.cosOuterAngle);
        }
        for (const auto &light : a_scene.directionalLights)
        {
            append(light.direction, 0, light);
        }
        const auto bytes = std::as_bytes(std::span{data});
        if (!a_frame.world || a_frame.world->buffer_size() < bytes.size())
        {
            auto buffer = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {bytes.size(), GpuMemoryUsage::Upload}, L"CueEngine Ray World");
            if (!buffer.has_value())
            {
                return Result<void>::failure(*buffer.try_error());
            }
            a_frame.world = buffer.take_value();
        }
        return a_frame.world->write(0, bytes);
    }

    /// @brief カメラ外の物体も対象にする。複数の配置から同じ区画を参照する場合は一つの BLAS にまとめる
    Result<void> prepare(dx12::DX12FrameGraphContext &a_context, MeshFrame &a_frame)
    {
        auto &cache = a_frame.rays;
        const auto &active = *m_graph->scene->active;
        if (cache.prepared)
        {
            return Result<void>::success();
        }
        const bool skipsSkin = active.hasSkinnedMeshes && draws_skinned_meshes(active.views);
        if (cache.scene && cache.canReuse && cache.meshes == active.meshAssets && cache.materials == a_frame.materials &&
            cache.skipsSkin == skipsSkin &&
            std::ranges::equal(*cache.objects, active.snapshot.objects, has_same_draw_binding))
        {
            bool moved = false;
            for (std::size_t index = 0; index < cache.instances.size(); ++index)
            {
                const auto &world = active.snapshot.objects[cache.objectIndices[index]].world.values;
                moved |= cache.instances[index].world != world;
            }
            if (moved)
            {
                // 更新対象は配置だけ。未提出の TLAS は次の記録から再利用しない
                cache.submitted = false;
                for (std::size_t index = 0; index < cache.instances.size(); ++index)
                {
                    cache.instances[index].world = active.snapshot.objects[cache.objectIndices[index]].world.values;
                }
                auto updated = cache.scene->refit(a_context.command_context(), cache.instances);
                if (!updated.has_value())
                {
                    return Result<void>::failure(*updated.try_error());
                }
                cache.scene = updated.take_value();
                cache.objects = std::make_shared<const std::vector<RenderObjectData>>(active.snapshot.objects);
            }
            cache.prepared = true;
            return Result<void>::success();
        }
        cache = {};
        cache.skipsSkin = skipsSkin;
        SceneShadowPass::ShadowFrame source;
        std::vector<SceneShadowPass::Draw> draws;
        auto result = SceneShadowPass::gather_draws(*m_graph->scene, *a_frame.materials, source, {}, draws);
        if (!result.has_value())
        {
            return result;
        }

        std::vector<dx12::DX12RayGeometry> geometry;
        auto &instances = cache.instances;
        std::vector<RayTriangle> triangles;
        std::vector<RaySurface> surfaces;
        std::vector<std::size_t> offsets;
        std::map<std::tuple<std::size_t, unsigned, unsigned>, std::uint32_t> sections;
        for (const auto &draw : draws)
        {
            const auto &material = a_frame.materials->values[draw.materialId];
            const auto [entry, inserted] = sections.try_emplace(
                std::tuple{draw.leaseIndex, draw.indices.firstIndex, draw.indices.indexCount},
                static_cast<std::uint32_t>(geometry.size()));
            if (inserted)
            {
                const auto &range = source.meshes[draw.leaseIndex]->draw_range();
                const auto &vertices = range.vertices[0];
                auto *vb = dynamic_cast<dx12::DX12GpuResource *>(vertices.resource);
                auto *ib = dynamic_cast<dx12::DX12GpuResource *>(range.indices.resource);
                if (!vb || !ib || !vertices.stride || range.baseVertex < 0 ||
                    static_cast<UINT>(range.baseVertex) >= vertices.byteSize / vertices.stride)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "Scene.RayLighting.mesh"});
                }
                const bool usesShortIndices = range.indexFormat == MeshIndexFormat::Uint16;
                geometry.push_back({vb->resource(), ib->resource(), UINT64(range.baseVertex) * vertices.stride,
                    (UINT64(range.firstIndex) + draw.indices.firstIndex) * (usesShortIndices ? 2u : 4u),
                    vertices.byteSize / vertices.stride - static_cast<UINT>(range.baseVertex), draw.indices.indexCount,
                    vertices.stride, usesShortIndices ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT});
                offsets.push_back(triangles.size());
                if (draw.source)
                {
                    if (draw.indices.firstIndex > draw.source->index_count() ||
                        draw.indices.indexCount > draw.source->index_count() - draw.indices.firstIndex)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "RayLighting.triangles.indices"});
                    }
                    append_ray_triangles(*draw.source, draw.indices, triangles);
                }
                else
                {
                    const auto &cube = m_graph->scene->cubeRayTriangles;
                    triangles.insert(triangles.end(), cube.begin(), cube.end());
                }
                if (triangles.size() - offsets.back() != draw.indices.indexCount / 3)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "RayLighting.triangles.count"});
                }
            }
            dx12::DX12RayInstance instance;
            instance.geometry = entry->second;
            instance.world = draw.world->values;
            instance.masked = material.alphaMode == static_cast<unsigned>(MaterialAlphaMode::Masked);
            instances.push_back(instance);
            cache.objectIndices.push_back(draw.objectIndex);
            surfaces.push_back({instance.geometry, material.textureIndex, material.alphaCutoff,
                                material.metallicRoughnessBinding ? material.metallicRoughness.metallic : 0.0f,
                                draw.color, material.layers.emissive,
                                material.metallicRoughnessBinding ? material.metallicRoughness.roughness : -1.0f,
                                material.emissiveTexture,
                                material.metallicRoughnessBinding > 1 ? material.metallicRoughnessBinding - 1 : 0u});
        }
        if (!instances.empty())
        {
            auto uploaded = upload_surfaces(a_context, cache, triangles, offsets, surfaces);
            if (!uploaded.has_value())
            {
                return uploaded;
            }
            auto built = dx12::DX12RayScene::build(a_context.command_context(), geometry, instances);
            if (!built.has_value())
            {
                return Result<void>::failure(*built.try_error());
            }
            cache.scene = built.take_value();
            cache.leases = std::move(source.meshes);
            cache.materials = a_frame.materials;
            cache.meshes = active.meshAssets;
            cache.objects = std::make_shared<const std::vector<RenderObjectData>>(active.snapshot.objects);
            cache.canReuse = source.allReady;
        }
        cache.prepared = true;
        return Result<void>::success();
    }

    /// @brief 各配置の先頭に三角形配列のバイト位置を記録し、配置の後ろに共有区画を続ける
    Result<void> upload_surfaces(dx12::DX12FrameGraphContext &a_context, RayFrame &a_frame,
                                 std::span<const RayTriangle> a_faces, std::span<const std::size_t> a_offsets,
                                 std::span<RaySurface> a_surfaces)
    {
        const auto head = a_surfaces.size_bytes();
        const auto size = head + a_faces.size_bytes();
        if (a_faces.empty() || size > UINT32_MAX)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "RayLighting.surfaces.size"});
        }
        auto &device = *m_graph->scene->resources->device.device();
        auto cpu = dx12::DX12GpuResource::create_buffer(device, {size, GpuMemoryUsage::Upload}, L"CueEngine Ray Upload");
        auto gpu = dx12::DX12GpuResource::create_buffer(device, {size}, L"CueEngine Ray Surfaces");
        if (!cpu.has_value() || !gpu.has_value())
        {
            return Result<void>::failure(cpu.has_value() ? *gpu.try_error() : *cpu.try_error());
        }
        for (auto &surface : a_surfaces)
        {
            surface.offset = static_cast<UINT>(head + a_offsets[surface.offset] * sizeof(RayTriangle));
        }
        a_frame.surfaceUpload = cpu.take_value();
        a_frame.surfaces = gpu.take_value();
        auto write = a_frame.surfaceUpload->write(0, std::as_bytes(a_surfaces));
        if (write.has_value())
        {
            write = a_frame.surfaceUpload->write(head, std::as_bytes(a_faces));
        }
        if (!write.has_value())
        {
            return write;
        }
        auto *target = a_frame.surfaces->resource();
        auto &list = a_context.command_list();
        list.CopyBufferRegion(target, 0, a_frame.surfaceUpload->resource(), 0, size);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {target, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE};
        list.ResourceBarrier(1, &barrier);
        return Result<void>::success();
    }

    std::shared_ptr<MeshGraph> m_graph;
    PipelineStateHandle m_pipeline;
    std::shared_ptr<dx12::DX12GpuResource> m_probes;
    std::optional<RayHistoryKey> m_previous;
    std::optional<RayHistoryKey> m_pending;
};

/// @brief 深度から可視点を復元し、同じ静的 Scene に対して影・環境遮蔽・反射を問い合わせる
class SceneRayLightingPass final : public FrameGraphPass
{
  public:
    /// @brief Scene／Game の深度は個別に参照し、加速構造だけを共有する
    SceneRayLightingPass(std::shared_ptr<MeshGraph> a_graph, std::size_t a_view)
        : m_graph(std::move(a_graph)), m_view(a_view)
    {
    }

    /// @brief PIX と計測側で両 View を区別する
    const char *name() const noexcept override
    {
        return m_view == 0 ? "Scene.RayLighting" : "Secondary.RayLighting";
    }

    /// @brief 同一 Queue の描画結果と加速構造をそのまま利用する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 既存の色を保持したまま反射の加算と遮蔽の減衰を同じ Blend で実行する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        const auto color = a_builder.texture_desc(m_graph->targets[m_view].color);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        auto vertex = a_builder.create_shader_blob(
            {"RayLighting.VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        GraphicsPipelineStateDesc resolve;
        resolve.vertexShader = vertex.take_value();
        resolve.renderTargetFormat = color.try_value()->format;
        resolve.isPremultipliedAlphaBlendEnabled = true;
        RootSignatureDesc compute;
        compute.name = "RayLighting.Accumulate";
        compute.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, k_words},
                              {RootParameterType::SrvTable}, {RootParameterType::UnorderedAccess},
                              {RootParameterType::SrvTable, ShaderVisibility::All, 0, 1,
                               m_graph->scene->texturePool.slot_count() - 1},
                              {RootParameterType::SrvTable, ShaderVisibility::All, 0, 2}};
        append_ray_inputs(compute, ShaderVisibility::All, true);
        compute.samplers = {{0, 0, ShaderVisibility::All, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto computeRoot = a_builder.create_root_signature(std::move(compute));
        auto cs = a_builder.create_shader_blob(ray_compute_shader(*m_graph, "accumulate"));
        if (!computeRoot.has_value() || !cs.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::InlineRayTracing,
                                          computeRoot.has_value() ? *cs.try_error() : *computeRoot.try_error());
        }
        auto trace = a_builder.create_compute_pipeline({"RayLighting.Accumulate", computeRoot.take_value(), cs.take_value()});
        if (!trace.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::InlineRayTracing, *trace.try_error());
        }
        m_accumulate = trace.take_value();
        RootSignatureDesc read;
        read.name = "RayLighting.Resolve";
        read.parameters = {{RootParameterType::Constants, ShaderVisibility::Pixel, 0, 0, k_words},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3}};
        auto readRoot = a_builder.create_root_signature(std::move(read));
        auto ps = a_builder.create_shader_blob(
            {"RayLighting.ResolvePS", "Hlsl/SceneRayLighting.hlsl", "resolve_history", ShaderStage::Pixel, "ps_6_5"});
        if (!readRoot.has_value() || !ps.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::InlineRayTracing,
                                          readRoot.has_value() ? *ps.try_error() : *readRoot.try_error());
        }
        resolve.name = "RayLighting.Resolve";
        resolve.rootSignature = readRoot.take_value();
        resolve.pixelShader = ps.take_value();
        auto filtered = a_builder.create_graphics_pipeline(std::move(resolve));
        if (!filtered.has_value())
        {
            return m_graph->setup_failure(OptionalPipeline::InlineRayTracing, *filtered.try_error());
        }
        m_resolve = filtered.take_value();
        return Result<void>::success();
    }

    /// @brief Skybox 後、半透明合成前に配置し、GBuffer は必要としない
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        const auto &targets = m_graph->targets[m_view];
        auto depth = a_builder.use(targets.depth, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead);
        if (!depth.has_value())
        {
            return depth;
        }
        return a_builder.use(targets.color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief 提出した View の画面履歴だけを残す
    void on_frame_submitted(std::uint32_t) noexcept override
    {
        m_previous = std::move(m_pending);
        if (!m_usedOutput)
        {
            // 表示を止めた View の履歴は最後の Fence まで CommandContext 側だけで保持する
            m_history.reset();
        }
    }

    /// @brief 加速構造を共有しつつ、反射先の評価と画素履歴はカメラ別に記録する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        m_pending.reset();
        m_usedOutput = false;
        const auto *camera = m_graph->camera(m_view);
        if (!camera)
        {
            return Result<void>::success();
        }
        const auto &active = *m_graph->scene->active;
        const auto &mode = active.views.rayLighting;
        auto &frame = m_graph->frames[a_context.frame_index()];
        const bool debug = m_view == 0 && frame.rays.probes && mode.showProbes;
        if ((!mode.pathTracing && !mode.reflections && !debug) || !frame.rays.prepared || !frame.rays.scene ||
            (m_view == 0 && active.views.primaryDisplay != SceneDisplay::Lit))
        {
            return Result<void>::success();
        }
        auto *native = static_cast<dx12::DX12FrameGraphContext *>(&a_context);
        const auto basis = inverse_view_basis(camera->view);
        if (!basis.has_value())
        {
            return Result<void>::failure(*basis.try_error());
        }
        const auto &p = frame.projections[m_view].values;
        const auto &t = camera->view.values[3];
        const auto inverse = math::translation_matrix(math::double3{-t[0], -t[1], -t[2]}) * *basis.try_value();
        Constants constants{};
        for (unsigned row = 0; row < 4; ++row)
        {
            for (unsigned col = 0; col < 4; ++col)
            {
                constants.camera.inverseView[row * 4 + col] = static_cast<float>(inverse.values[row][col]);
            }
        }
        constants.camera.projection = {p[0][0], p[1][1], p[2][2], p[3][2]};
        constants.settings = {1.0f / m_graph->current.views[m_view].width, 1.0f / m_graph->current.views[m_view].height,
                              p[2][0], p[2][1]};
        constants.history = {0u, mode.pathTracing ? static_cast<UINT>(mode.pathBounces) : 0u,
                             mode.denoise ? 1u : 0u, (debug ? 1u : 0u) | (mode.reflections ? 2u : 0u)};
        return accumulate(*native, frame.rays, constants);
    }

  private:
    struct Constants final
    {
        DeferredCameraConstants camera;
        std::array<float, 4> settings;
        std::array<std::uint32_t, 4> history;
    };
    static constexpr std::uint32_t k_words = sizeof(Constants) / sizeof(std::uint32_t);
    static_assert(k_words == 28);

    using historyKey = std::array<std::uint32_t, k_words>;
    struct History final
    {
        historyKey constants{};
        RayHistoryKey inputs;
    };

    /// @brief 同じ Graphics Queue 上の直前の提出だけを履歴に使う。変更や表示中断で各 View を独立してリセットする
    Result<void> accumulate(dx12::DX12FrameGraphContext &a_context, const RayFrame &a_frame, Constants a_constants)
    {
        const auto width = m_graph->current.views[m_view].width;
        const auto height = m_graph->current.views[m_view].height;
        const auto bytes = UINT64(a_context.width()) * a_context.height() * 32u;
        if (!m_history || m_history->buffer_size() != bytes)
        {
            auto buffer = dx12::DX12GpuResource::create_buffer(*m_graph->scene->resources->device.device(),
                {bytes, GpuMemoryUsage::Default, true}, L"CueEngine Ray History");
            if (!buffer.has_value())
            {
                return Result<void>::failure(*buffer.try_error());
            }
            m_history = buffer.take_value();
            m_previous.reset();
        }
        const auto frame = m_graph->scene->active->frameNumber;
        auto cameraKey = a_constants;
        cameraKey.settings[2] = 0;
        cameraKey.settings[3] = 0;
        const auto key = std::bit_cast<historyKey>(cameraKey);
        const auto revision = m_graph->scene->active->views.rayLighting.resetRevision;
        const bool accumulates = (a_constants.history[1] != 0 || a_constants.history[2] != 0) &&
                                 (a_constants.history[3] & 1) == 0;
        if (accumulates && m_previous && key == m_previous->constants &&
            m_previous->inputs.matches(a_frame, frame, revision))
        {
            a_constants.history[0] = m_previous->inputs.count;
        }
        // 参照した履歴 Buffer が Resize で差し替わっても、先行 Frame が読み終わるまで解放しない
        auto retained = a_context.command_context().retain(m_history);
        if (!retained.has_value())
        {
            return retained;
        }
        auto &list = a_context.command_list();
        const auto values = std::bit_cast<historyKey>(a_constants);
        const auto &targets = m_graph->targets[m_view];
        auto &heap = m_graph->frames[a_context.frame_index()].rayPost[m_view];
        auto status = heap.prepare(a_context, a_frame, std::array{targets.depth}, 0);
        if (status.has_value())
        {
            status = a_context.set_compute_pipeline(m_accumulate);
        }
        if (status.has_value())
        {
            status = a_context.set_root_constants(0, values);
        }
        if (!status.has_value())
        {
            return status;
        }
        const auto slots = a_frame.materials->textures->slotCount;
        a_context.bind_compute_heap(*heap.heap.Get());
        list.SetComputeRootDescriptorTable(1, heap.gpu(slots));
        list.SetComputeRootUnorderedAccessView(2, m_history->resource()->GetGPUVirtualAddress());
        list.SetComputeRootDescriptorTable(3, heap.gpu());
        list.SetComputeRootDescriptorTable(4, heap.gpu(slots - 1));
        bind_ray_inputs(list, a_frame, 5, true);
        transition_ray_buffer(list, *m_history, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list.Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        transition_ray_buffer(list, *m_history, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        // 画素ごとの時間平均が終わってから周辺画素を読み、入力と出力の競合を避ける
        status = a_context.set_graphics_pipeline(m_resolve);
        if (status.has_value())
        {
            status = a_context.set_render_target(targets.color);
        }
        if (status.has_value())
        {
            status = a_context.set_viewport_scissor(width, height);
        }
        if (status.has_value())
        {
            status = a_context.set_root_constants(0, values);
        }
        if (status.has_value())
        {
            status = a_context.bind_external_graphics_srv(*m_history, 1);
        }
        if (status.has_value())
        {
            status = a_context.draw_instanced(3, 1);
        }
        transition_ray_buffer(list, *m_history, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        // 反射のみの表示でも出力領域を再利用する。履歴を混ぜるかどうかとは分けて管理する
        m_usedOutput = status.has_value();
        if (status.has_value() && a_frame.canReuse && accumulates)
        {
            m_pending = History{key, ray_history_key(a_frame, frame, revision, a_constants.history[0] + 1u)};
        }
        return status;
    }

    bool m_usedOutput = false;
    std::shared_ptr<dx12::DX12GpuResource> m_history;
    std::optional<History> m_previous;
    std::optional<History> m_pending;
    PipelineStateHandle m_accumulate;
    PipelineStateHandle m_resolve;


    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
};

/// @brief 発生前も子の Delay は親のイベント時刻から計る。単発の手動 Snapshot は履歴を読まない
[[nodiscard]] bool uses_particle_history(const RenderEffectEmitter &a_emitter) noexcept
{
    return a_emitter.instanceKey != 0 && a_emitter.count != 0 && a_emitter.preserveHistory &&
           (a_emitter.elapsedSeconds >= 0.0 || a_emitter.advanced.trigger != EffectTrigger::None);
}

/// @brief Scene と Preview はそれぞれ専用の履歴を持ち、Graphics Queue の提出順で読み書きを交換する
class ParticleHistory final
{
    // ParticleHistoryRecord の位置・年齢、速度・反射状態、発生点・イベント時刻の 3 組
    static constexpr std::uint64_t k_stride = 12 * sizeof(float);
    using historyBuffer = std::shared_ptr<dx12::DX12GpuResource>;

    /// @brief 先頭の粒子が毎回ずれる連続放出でも、発生回の差から前回の Slot を求める
    struct Range final
    {
        std::uint64_t key = 0;
        double elapsed = 0;
        double serial = 0;
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        std::uint32_t seed = 0;
        EffectPlayback playback;
        math::float3 origin;
        bool worldSpace = false;
        bool collides = false;
        std::uint64_t sourceKey = 0;
        EffectTrigger trigger = EffectTrigger::None;
    };

    /// @brief GPU Buffer 内の有効範囲だけを提出後に公開する
    struct Layout final
    {
        std::array<Range, k_maxViewEffectEmitters> ranges{};
        std::size_t size = 0;
        std::uint32_t count = 0;
    };

  public:
    static constexpr std::uint32_t k_constants = 11;

    /// @brief 完了済み Frame の参照を返す。描画のない Frame でも前の記録を引き継がない
    void begin(std::uint32_t a_frame) noexcept
    {
        m_retained[a_frame] = {};
        m_recording.size = 0;
        m_recording.count = 0;
        m_sourceCount = 0;
    }

    /// @brief 前回の履歴は読取専用、今回の履歴は書込専用。新規粒子は前回の未初期化領域を読まない
    [[nodiscard]] Result<void> bind(dx12::DX12FrameGraphContext &a_context, ID3D12Device &a_device,
                                    std::span<const RenderEffectEmitter> a_emitters)
    {
        std::uint32_t count = 0;
        for (const auto &emitter : a_emitters)
        {
            if (uses_particle_history(emitter))
            {
                count += emitter.count;
            }
            if (emitter.eventSourceKey != 0)
            {
                m_sources[m_sourceCount++] = emitter.eventSourceKey;
            }
        }
        // 履歴を使わない Frame も Root Binding 用の 1 件だけ確保する
        for (std::size_t index = 0; index < m_buffers.size(); ++index)
        {
            // 記録を中止した場合にも、直近の提出済み領域を縮小・破棄しない
            const auto entries = index == 0 ? m_submitted.count : count;
            const auto bytes = k_stride * std::bit_ceil((std::max)(1u, entries));
            auto &buffer = m_buffers[index];
            if (!buffer || buffer->buffer_size() < bytes ||
                (buffer->buffer_size() > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
                 buffer->buffer_size() / 4 >= bytes))
            {
                auto created = dx12::DX12GpuResource::create_buffer(a_device,
                    {bytes, GpuMemoryUsage::Default, true}, L"CueEngine Particle History");
                if (!created.has_value())
                {
                    return Result<void>::failure(*created.try_error());
                }
                buffer = created.take_value();
            }
        }
        // 増減時も旧 Buffer は、それを使った最後の Frame の Fence 完了まで各枠に残る
        m_retained[a_context.frame_index()] = m_buffers;
        auto source = a_context.bind_external_buffer_srv(*m_buffers[0], 3);
        if (!source.has_value())
        {
            return source;
        }
        auto target = a_context.bind_external_buffer_uav(*m_buffers[1], 5);
        if (!target.has_value())
        {
            return target;
        }
        transition(a_context, false);
        return Result<void>::success();
    }

    /// @brief Emitter の並べ替えや粒子数変更後も同じ再生 ID の生存粒子を検索する
    [[nodiscard]] Result<void> select(FrameGraphContext &a_context, const RenderEffectEmitter &a_emitter)
    {
        std::array<std::uint32_t, k_constants> words{UINT32_MAX};
        const auto sources = std::span{m_sources}.first(m_sourceCount);
        words[9] = std::ranges::find(sources, a_emitter.instanceKey) != sources.end() ? 1u : 0u;
        words[10] = std::bit_cast<std::uint32_t>(a_emitter.playback.startDelay);
        if (uses_particle_history(a_emitter))
        {
            const auto &playback = a_emitter.playback;
            const double elapsed = a_emitter.elapsedSeconds;
            double serial = 0;
            // 子は親 Slot ごとのイベントで再発生するため、自身の放出速度で履歴をシフトしない
            if (a_emitter.advanced.trigger == EffectTrigger::None && playback.emissionRate != 0)
            {
                serial = std::floor(elapsed * playback.emissionRate);
                if (!playback.isLooping)
                {
                    serial = (std::min)(serial, double(effect_emission_count(playback) - 1));
                }
                words[8] = static_cast<std::uint32_t>(std::fmod(serial, double(a_emitter.count)));
            }
            else if (a_emitter.advanced.trigger == EffectTrigger::None && playback.isLooping)
            {
                serial = std::floor(elapsed / playback.emissionDuration);
            }
            auto &current = m_recording.ranges[m_recording.size++];
            current = {a_emitter.instanceKey, elapsed, serial, m_recording.count, a_emitter.count, a_emitter.seed,
                       playback, a_emitter.origin, a_emitter.advanced.worldSpace, a_emitter.advanced.depthCollision,
                       a_emitter.eventSourceKey, a_emitter.advanced.trigger};
            m_recording.count += current.count;
            words[0] = current.first;
            const auto previous = std::span{m_submitted.ranges}.first(m_submitted.size);
            const auto prior = std::ranges::find(previous, current.key, &Range::key);
            if (prior != previous.end() && prior->seed == current.seed && prior->playback == playback &&
                prior->worldSpace == current.worldSpace && prior->collides == current.collides &&
                prior->sourceKey == current.sourceKey && prior->trigger == current.trigger && elapsed >= prior->elapsed)
            {
                // 同時放出は周期が変わると全粒子を更新する。連続放出では新規分だけ先頭に挿入する
                const auto advance = serial - prior->serial;
                if (advance >= 0 && advance < current.count && (playback.emissionRate != 0 || advance == 0))
                {
                    words[1] = prior->first;
                    words[2] = prior->count;
                    words[3] = static_cast<std::uint32_t>(advance);
                    const auto delta = current.origin - prior->origin;
                    words[4] = std::bit_cast<std::uint32_t>(delta.x);
                    words[5] = std::bit_cast<std::uint32_t>(delta.y);
                    words[6] = std::bit_cast<std::uint32_t>(delta.z);
                    words[7] = std::bit_cast<std::uint32_t>(static_cast<float>(elapsed - prior->elapsed));
                }
            }
        }
        return a_context.set_root_constants(4, words);
    }

    /// @brief 先行する読取・書込を完了し、次回の提出も Common から記録できる状態に戻す
    void end(dx12::DX12FrameGraphContext &a_context) const noexcept
    {
        transition(a_context, true);
    }

    /// @brief 記録が破棄された場合は交換せず、直近の提出に成功した履歴を維持する
    void submitted(std::uint32_t a_frame) noexcept
    {
        if (!m_retained[a_frame][0])
        {
            m_buffers = {};
        }
        else if (m_recording.count != 0)
        {
            std::swap(m_buffers[0], m_buffers[1]);
        }
        m_submitted.size = m_recording.size;
        m_submitted.count = m_recording.count;
        std::copy_n(m_recording.ranges.begin(), m_recording.size, m_submitted.ranges.begin());
    }

  private:
    /// @brief FrameGraph 外の履歴は同一 Graphics Queue 内で明示的に同期する
    void transition(dx12::DX12FrameGraphContext &a_context, bool a_restore) const noexcept
    {
        std::array<D3D12_RESOURCE_BARRIER, 2> barriers{};
        barriers[0].Transition = {m_buffers[0]->resource(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        barriers[1].Transition = {m_buffers[1]->resource(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        if (a_restore)
        {
            for (auto &barrier : barriers)
            {
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            }
        }
        a_context.command_list().ResourceBarrier(2, barriers.data());
    }

    Layout m_recording;
    Layout m_submitted;
    std::array<std::uint64_t, k_maxViewEffectEmitters> m_sources{};
    std::size_t m_sourceCount = 0;
    std::array<historyBuffer, 2> m_buffers;
    std::array<std::array<historyBuffer, 2>, k_maxFrames> m_retained;
};

/// @brief 初回・シークでは時刻から復元し、継続中の粒子は前回の GPU 状態から進める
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

    /// @brief 表示用の粒子は毎回書き直すので、各 Frame の必要量に合わせて再利用する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto buffer = a_builder.create_growing_buffer(std::string(name()) + ".States",
            {k_effectParticleStride, GpuMemoryUsage::Default, true},
            [graph = m_graph, preview = m_preview]() noexcept
            {
                const auto count = effect_buffer_capacity(*graph, preview);
                return std::uint64_t{count} * k_effectParticleStride;
            }, true);
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        m_graph->particles[m_preview ? 1 : 0] = buffer.take_value();
        if (m_preview)
        {
            auto lights = a_builder.create_transient_buffer("EffectPreview.Lights",
                {k_effectPreviewLightRecords * sizeof(LightRecord), GpuMemoryUsage::Default}, false);
            if (!lights.has_value())
            {
                return Result<void>::failure(*lights.try_error());
            }
            m_graph->previewLights = lights.take_value();
        }
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, k_effectComputeConstants},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 0},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 5}};
        root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::All, 6});
        root.parameters.push_back({RootParameterType::Constants, ShaderVisibility::All, 6, 0, ParticleHistory::k_constants});
        root.parameters.push_back({RootParameterType::UnorderedAccess, ShaderVisibility::All, 2});
        root.parameters.push_back({RootParameterType::SrvTable, ShaderVisibility::All, 7});
        static_assert(k_effectComputeConstants + ParticleHistory::k_constants + 9 <= 64);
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
        if (m_preview)
        {
            auto lights = a_builder.use(m_graph->previewLights, FrameGraphAccess::Write,
                                        FrameGraphResourceState::CopyDestination);
            if (!lights.has_value())
            {
                return lights;
            }
        }
        // Preview は床面で判定する。共通の Root に有効な SRV を設定し、分岐内でだけ深度を読む
        for (std::size_t view = 0; view < (m_preview ? 1u : m_graph->scene->view_count()); ++view)
        {
            auto depth = a_builder.use(m_graph->scene->targets[view].depth, FrameGraphAccess::Read,
                                       FrameGraphResourceState::NonPixelShaderRead);
            if (!depth.has_value())
            {
                return depth;
            }
        }
        return a_builder.use(m_graph->particles[m_preview ? 1 : 0], FrameGraphAccess::Write,
                             FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief Emitter 単位に Root Constants を渡し、個々の粒子値は Shader で求める
    Result<void> execute(FrameGraphContext &a_context) override
    {
        m_history.begin(a_context.frame_index());
        const auto &active = *m_graph->scene->scene->active;
        m_graph->materials[a_context.frame_index()] = active.materials;
        const auto source = effect_emitters(*m_graph, m_preview);
        auto &emitters = m_graph->visible[m_preview ? 1 : 0];
        emitters.assign(source.begin(), source.end());
        limit_effect_particles(*m_graph, a_context, m_preview, emitters);
        order_effect_events(emitters);
        if (m_preview)
        {
            if (!effect_camera(*m_graph, k_effectPreviewIndex))
            {
                return Result<void>::success();
            }
            // 発光前後や Light だけの Asset でも床の明るさを更新する
            auto lights = upload_preview_lights(a_context, active.views);
            if (!lights.has_value())
            {
                return lights;
            }
        }
        if (tracy_is_connected() && (m_preview || !emitters.empty() || active.snapshot.skippedEffectEmitters))
        {
            // Scene と Game は同一の粒子列を使う。View ごとの Draw で重複集計しない
            TracyEffectWork work;
            work.emitters = static_cast<std::uint32_t>(emitters.size());
            if (m_preview)
            {
                work.previewPoints = static_cast<std::uint32_t>(active.views.effectPreviewLights.size());
                work.previewSpots = static_cast<std::uint32_t>(active.views.effectPreviewSpotLights.size());
            }
            else
            {
                work.skippedEmitters = active.snapshot.skippedEffectEmitters +
                    static_cast<std::uint32_t>(source.size() - emitters.size());
            }
            for (const auto &emitter : emitters)
            {
                switch (emitter.renderMode)
                {
                case EffectRenderMode::Sprite:
                    work.sprites += emitter.count;
                    break;
                case EffectRenderMode::Mesh:
                    work.meshes += emitter.count;
                    break;
                case EffectRenderMode::Trail:
                    work.trails += emitter.count;
                    break;
                case EffectRenderMode::Ribbon:
                    work.ribbons += emitter.count;
                    break;
                case EffectRenderMode::Beam:
                    work.beams += emitter.count;
                    break;
                case EffectRenderMode::Ring:
                    work.rings += emitter.count;
                    break;
                }
            }
            trace_tracy_effect_work(active.frameNumber, m_preview, work);
        }
        if (emitters.empty())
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
        auto &historyContext = static_cast<dx12::DX12FrameGraphContext &>(a_context);
        auto &inputs = m_graph->inputs[m_preview ? 1 : 0][a_context.frame_index()];
        if (!inputs)
        {
            inputs = std::make_shared<EffectInputs>();
        }
        auto data = inputs->prepare(*m_graph, a_context, m_preview, emitters);
        if (!data.has_value())
        {
            return data;
        }
        data = historyContext.bind_external_buffer_srv(*inputs->buffer, 2);
        if (!data.has_value())
        {
            return data;
        }
        data = a_context.bind_texture2d(m_graph->scene->targets[inputs->depthView].depth, 6);
        if (!data.has_value())
        {
            return data;
        }
        auto history = m_history.bind(historyContext, *m_graph->scene->scene->resources->device.device(), emitters);
        if (!history.has_value())
        {
            return history;
        }
        std::uint32_t first = 0;
        for (std::size_t index = 0; index < emitters.size(); ++index)
        {
            const auto &emitter = emitters[index];
            auto range = m_history.select(a_context, emitter);
            if (!range.has_value())
            {
                return range;
            }
            if (emitter.eventSourceKey)
            {
                // 同一 UAV の親範囲への書込完了後に子が発生位置とイベント種別を読む
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = historyContext.resource(m_graph->particles[m_preview ? 1 : 0]);
                historyContext.command_list().ResourceBarrier(1, &barrier);
            }
            const auto &shape = inputs->geometry.at(index);
            const auto texture = shape.textureIndex;
            const auto &playback = emitter.playback;
            // 履歴の Slot 移動と同じ絶対時刻を使い、Loop の境界で先頭の放出番号を取り違えない
            double age = uses_particle_history(emitter) ? emitter.elapsedSeconds :
                                                         double(emitter.ageSeconds) - playback.startDelay;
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
            const auto &settings = emitter.particles;
            const auto mode = static_cast<std::uint32_t>(emitter.renderMode) |
                              (settings.collidesWithFloor ? k_effectFloorCollision : 0u);
            const std::array parameters{
                word(emitter.origin.x), word(emitter.origin.y), word(emitter.origin.z), word(static_cast<float>(age)),
                word(emitter.direction.x), word(emitter.direction.y), word(emitter.direction.z),
                word(emitter.lifetimeSeconds), word(emitter.speed), word(emitter.size), emitter.count, emitter.seed,
                word(emitter.color[0] * shape.tint[0]), word(emitter.color[1] * shape.tint[1]),
                word(emitter.color[2] * shape.tint[2]), word(emitter.color[3] * shape.tint[3]),
                first, texture, playback.emissionRate, birthsPerPattern, availableBirths, newestSequence,
                static_cast<std::uint32_t>(emitter.blendMode), mode,
                word(emitter.motion.drag), word(emitter.motion.noise), word(emitter.motion.attractor),
                word(settings.gravity), word(settings.spread), word(settings.endSize), word(settings.endOpacity),
                word(settings.emissive), word(settings.beamLength), word(settings.ringRadius), word(settings.spin),
                word(settings.softness), word(settings.endTint[0]), word(settings.endTint[1]), word(settings.endTint[2]),
                word(settings.jitter), inputs->offsets[index]};
            static_assert(parameters.size() == k_effectComputeConstants);
            auto constants = a_context.set_root_constants(0, parameters);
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
        m_history.end(historyContext);
        return Result<void>::success();
    }

    /// @brief GPU へ提出された更新だけを次の入力にする
    void on_frame_submitted(std::uint32_t a_frameIndex) noexcept override
    {
        m_history.submitted(a_frameIndex);
    }

  private:
    /// @brief Scene と同じ順で点光源、Spot、Spot の角度を送り、転送元を Frame の完了まで保持する
    Result<void> upload_preview_lights(FrameGraphContext &a_context, const SceneRenderViews &a_views)
    {
        if (a_views.effectPreviewLights.empty() && a_views.effectPreviewSpotLights.empty())
        {
            return Result<void>::success();
        }
        std::array<LightRecord, k_effectPreviewLightRecords> records;
        std::size_t count = 0;
        for (const auto &point : a_views.effectPreviewLights)
        {
            records[count++] = {point.position, point.range, point.color, point.intensity};
        }
        for (const auto &spot : a_views.effectPreviewSpotLights)
        {
            records[count++] = {spot.position, spot.range, spot.color, spot.intensity};
        }
        for (const auto &spot : a_views.effectPreviewSpotLights)
        {
            records[count++] = {spot.direction, spot.cosOuterAngle, {spot.cosInnerAngle, 0.0f, 0.0f}, 0.0f};
        }
        auto &upload = m_lightUploads[a_context.frame_index()];
        if (!upload)
        {
            auto created = dx12::DX12GpuResource::create_buffer(*m_graph->scene->scene->resources->device.device(),
                {sizeof(records), GpuMemoryUsage::Upload}, L"CueEngine Effect Preview Lights");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            upload = created.take_value();
        }
        const auto bytes = std::as_bytes(std::span{records}.first(count));
        auto written = upload->write(0, bytes);
        if (!written.has_value())
        {
            return written;
        }
        return a_context.copy_upload_buffer(*upload, m_graph->previewLights, bytes.size());
    }

    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_lightUploads;
    ParticleHistory m_history;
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
        // 加算だけの Frame は Root SRV 用の 1 件で足りる。透過時のみ整列の末尾まで確保する
        auto order = a_builder.create_growing_buffer(std::string(name()) + ".Order",
            {k_effectOrderEntryBytes, GpuMemoryUsage::Default, true},
            [graph = m_graph, view = m_view]() noexcept
            {
                const auto emitters = effect_emitters(*graph, view == k_effectPreviewIndex);
                const auto count = effect_buffer_capacity(*graph, view == k_effectPreviewIndex);
                const auto padded = effect_requires_depth_sort(emitters, count) ? std::bit_ceil(count) : 1u;
                return padded * k_effectOrderEntryBytes;
            }, true);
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
        const auto &emitters = m_graph->visible[isPreview ? 1 : 0];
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
        auto color = a_builder.texture_desc(m_graph->scene->targets[0].output);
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
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 1, 0, k_effectDrawConstants},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 3},
                           {RootParameterType::ShaderResource, ShaderVisibility::All, 5},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 8},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 1},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 7}};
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
        // 不透明の深度を SRV で読み、遮蔽と交差部分の減衰を同じ画素で判定する
        pipeline.isDepthEnabled = false;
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
        auto depth = a_builder.use(m_graph->scene->targets[m_view].depth, FrameGraphAccess::Read,
                                   FrameGraphResourceState::PixelShaderRead);
        if (!depth.has_value())
        {
            return depth;
        }
        return a_builder.use(m_graph->baseColor[m_view], FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
    }

    /// @brief 不透明 Mesh の深度を読みながら、全 View で同じ粒子を Instance 描画する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const bool isPreview = m_view == k_effectPreviewIndex;
        if (!isPreview && !m_graph->scene->is_visible(m_view))
        {
            return Result<void>::success();
        }
        const auto &emitters = m_graph->visible[isPreview ? 1 : 0];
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
        const auto &inputs = *m_graph->inputs[isPreview ? 1 : 0][a_context.frame_index()];
        auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
            m_graph->scene->view_aspect(m_view, a_context), camera->nearClip, camera->farClip);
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
        auto bound = a_context.set_render_target(target);
        if (!bound.has_value())
        {
            return bound;
        }
        const auto width = isPreview ? a_context.width() : m_graph->scene->current.views[m_view].width;
        const auto height = isPreview ? a_context.height() : m_graph->scene->current.views[m_view].height;
        auto viewport = a_context.set_viewport_scissor(width, height);
        if (!viewport.has_value())
        {
            return viewport;
        }
        const auto view = std::bit_cast<std::array<std::uint32_t, 16>>(pack_scene_matrix(camera->view));
        const auto projected = std::bit_cast<std::array<std::uint32_t, 16>>(pack_scene_matrix(*projection.try_value()));
        std::array<std::uint32_t, k_effectDrawConstants> values{};
        std::ranges::copy(view, values.begin());
        std::ranges::copy(projected, values.begin() + 16);
        values[32] = effect_requires_depth_sort(emitters, count) ? UINT32_MAX : 0u;
        values[33] = isPreview && m_graph->scene->scene->active->views.effectPreview.floorMode <= 1 ? 1u : 0u;
        values[34] = width;
        values[35] = height;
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
        auto &descriptors = m_descriptors[a_context.frame_index()];
        const auto &table = m_graph->materials[a_context.frame_index()]->textures;
        std::array<FrameGraphResourceHandle, 2> targets{};
        if (!isPreview)
        {
            targets = {m_graph->baseColor[m_view], m_graph->scene->targets[m_view].depth};
        }
        auto ready = descriptors.prepare_table(native, table, targets, 1);
        if (!ready.has_value())
        {
            return ready;
        }
        return native.record_external_graphics(GpuTextureFormat::Rgba16Float,
            [&](ID3D12GraphicsCommandList &a_list)
            {
                auto *heap = descriptors.heap.Get();
                ID3D12DescriptorHeap *heaps[] = {heap};
                a_list.SetDescriptorHeaps(1, heaps);
                a_list.SetGraphicsRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
                a_list.SetGraphicsRootShaderResourceView(4, inputs.buffer->resource()->GetGPUVirtualAddress());
                a_list.SetGraphicsRootShaderResourceView(5, inputs.geometry.buffer().resource()->GetGPUVirtualAddress());
                a_list.SetGraphicsRootDescriptorTable(6, descriptors.gpu(table->slotCount));
                a_list.SetGraphicsRootDescriptorTable(7, descriptors.gpu(table->slotCount + 1));
                a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                if (values[32] != 0)
                {
                    // 透過時は粒子順を守り、異なる形状が混在する場合は VS が余剰頂点を棄却する
                    a_list.DrawInstanced(inputs.maxVertices, count, 0, 0);
                }
                else
                {
                    // 加算だけなら同じ頂点数の粒子をまとめ、Mesh の頂点数で Sprite を描かない
                    std::uint32_t first = 0;
                    for (std::size_t begin = 0; begin < emitters.size();)
                    {
                        const auto vertices = inputs.vertexCounts[begin];
                        std::uint32_t instances = 0;
                        do
                        {
                            instances += emitters[begin++].count;
                        } while (begin < emitters.size() && inputs.vertexCounts[begin] == vertices);
                        a_list.SetGraphicsRoot32BitConstant(0, first, 32);
                        a_list.DrawInstanced(vertices, instances, 0, 0);
                        first += instances;
                    }
                }
                return Result<void>::success();
            });
    }

  private:
    std::array<SceneTextureDescriptors, k_maxFrames> m_descriptors;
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
        if (!effect_camera(*m_graph, m_view) || m_graph->visible[0].empty())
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
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 2, 0, 4}};
        // 製品用 Shader に床の照明や Preview 専用 SRV を持ち込まない
        if (m_view == k_effectPreviewIndex)
        {
            root.parameters.push_back({RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0,
                                       k_effectPreviewConstants});
            root.parameters.push_back({RootParameterType::ShaderResource, ShaderVisibility::Pixel, 4});
        }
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
        ShaderCompileDesc pixelDesc{std::string(name()) + ".PS", "Hlsl/SceneParticles.hlsl",
                                    "ps_particle_compose", ShaderStage::Pixel};
        if (m_view == k_effectPreviewIndex)
        {
            pixelDesc.defines.push_back("CUE_EFFECT_PREVIEW=1");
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
        else
        {
            auto lights = a_builder.use(m_graph->previewLights, FrameGraphAccess::Read,
                                        FrameGraphResourceState::PixelShaderRead);
            if (!lights.has_value())
            {
                return lights;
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
        if (!isPreview && (m_graph->scene->shows_mesh_data(m_view) || !effect_camera(*m_graph, m_view) ||
                           m_graph->visible[0].empty()))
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
        const auto width = isPreview ? a_context.width() : m_graph->scene->current.views[m_view].width;
        const auto height = isPreview ? a_context.height() : m_graph->scene->current.views[m_view].height;
        auto viewport = a_context.set_viewport_scissor(width, height);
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
            std::bit_cast<std::uint32_t>(1.0f / float(width)),
            std::bit_cast<std::uint32_t>(1.0f / float(height)), 0u};
        auto constants = a_context.set_root_constants(2, compose);
        if (!constants.has_value())
        {
            return constants;
        }
        if (isPreview)
        {
            const auto &camera = *effect_camera(*m_graph, m_view);
            auto projection = math::perspective_rh_zo(camera.verticalFovRadians,
                m_graph->scene->view_aspect(m_view, a_context), camera.nearClip, camera.farClip);
            if (!projection.has_value())
            {
                return Result<void>::failure(*projection.try_error());
            }
            auto inverse = math::inverse(camera.view * *projection.try_value());
            if (!inverse.has_value())
            {
                return Result<void>::failure(*inverse.try_error());
            }
            const auto &views = m_graph->scene->scene->active->views;
            const auto &preview = views.effectPreview;
            const auto word = [](float a_value) { return std::bit_cast<std::uint32_t>(a_value); };
            const auto inverseMatrix = std::bit_cast<std::array<std::uint32_t, 16>>(
                pack_scene_matrix(*inverse.try_value()));
            const std::array settings{
                word(preview.background[0]), word(preview.background[1]), word(preview.background[2]), preview.floorMode,
                word(preview.floorColor[0]), word(preview.floorColor[1]), word(preview.floorColor[2]),
                word(preview.gridSpacing), word(preview.bloom), word(preview.ambient),
                static_cast<std::uint32_t>(views.effectPreviewLights.size()),
                static_cast<std::uint32_t>(views.effectPreviewSpotLights.size())};
            static_assert(inverseMatrix.size() + settings.size() == k_effectPreviewConstants);
            std::array<std::uint32_t, k_effectPreviewConstants> data{};
            std::ranges::copy(inverseMatrix, data.begin());
            std::ranges::copy(settings, data.begin() + inverseMatrix.size());
            constants = a_context.set_root_constants(3, data);
            if (!constants.has_value())
            {
                return constants;
            }
            auto lights = a_context.bind_buffer_srv(m_graph->previewLights, 4);
            if (!lights.has_value())
            {
                return lights;
            }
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
        if (!m_graph->is_visible(m_view) || m_graph->is_reference(m_view) ||
            !m_graph->scene->active->views.isVignetteEnabled ||
            m_graph->shows_mesh_data(m_view))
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
            m_graph->shows_mesh_data(0) || m_graph->scene->active->views.primaryDisplay == SceneDisplay::ShadingRate ||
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

    /// @brief MeshPass と共有する単一チャンネル Mask に選択した形状を書き込む
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto depth = a_builder.get_texture(m_graph->options.enablePostProcessing ? "Scene.OutputDepth" : "SceneDepth");
        if (!depth.has_value())
        {
            return Result<void>::failure(*depth.try_error());
        }
        m_depth = depth.take_value();
        m_mask = m_graph->diagnosticMask;
        RootSignatureDesc root;
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 16},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 1, 0, 5},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, 1}};
        root.samplers = material_samplers();
        auto pipeline = scene_debug_depth_pipeline(name(), k_coverageFormat);
        pipeline.cullMode = CullMode::Back;
        pipeline.isFrontCounterClockwise = true;
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3},
                                  {"TEXCOORD", 0, 2, 0, VertexElementFormat::Float2}};
        auto created = create_debug_pipeline(a_builder, pipeline, root, "vs_mask", "ps_mask");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        add_skin_parameters(root);
        pipeline.name += ".Skin";
        auto skinned = create_debug_pipeline(a_builder, std::move(pipeline), std::move(root), "vs_skin_mask", "ps_mask");
        if (!skinned.has_value())
        {
            return Result<void>::failure(*skinned.try_error());
        }
        m_skinPipeline = skinned.take_value();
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
        if (!frame.selected || m_graph->counts_coverage(0) ||
            m_graph->scene->active->views.primaryDisplay == SceneDisplay::GBuffer ||
            m_graph->scene->active->views.primaryDisplay == SceneDisplay::ShadingRate)
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        const auto &selected = *frame.selected;
        const auto *range = selected.skinnedGeometry ? nullptr : &frame.meshes[selected.leaseIndex]->draw_range();
        if (!native)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneDebug.mask_context"});
        }
        auto cleared = a_context.clear_render_target(m_mask, k_clear);
        if (!cleared.has_value())
        {
            return cleared;
        }
        auto bound = bind_debug_depth(a_context, selected.skinnedGeometry ? m_skinPipeline : m_pipeline, m_mask, m_depth);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = selected.skinnedGeometry
            ? bind_skin_depth(a_context, frame, *selected.skinnedGeometry, selected.paletteOffset)
            : a_context.bind_mesh(*range, MeshVertexOrigin::Page);
        if (!bound.has_value())
        {
            return bound;
        }
        bound = a_context.set_root_constants(0, std::bit_cast<std::array<std::uint32_t, 16>>(selected.worldViewProjection));
        if (!bound.has_value())
        {
            return bound;
        }
        for (const auto &draw : selected.draws)
        {
            // Masked の選択範囲を通常の描画と揃えるため、区画ごとの Alpha と Texture を使う
            const auto &material = frame.materials->values[draw.materialId];
            const std::array alpha = {std::bit_cast<std::uint32_t>(draw.alphaFactor),
                                      std::bit_cast<std::uint32_t>(material.alphaCutoff), material.alphaMode,
                                      material.textureIndex,
                                      static_cast<std::uint32_t>(m_graph->scene->active->views.textureFilter)};
            bound = a_context.set_root_constants(1, alpha);
            if (!bound.has_value())
            {
                return bound;
            }
            const std::array tables{dx12::DX12GraphicsTable{2, material.textureIndex, 1}};
            bound = native->bind_graphics_tables(*frame.materials->textures->heap.Get(), tables, nullptr);
            if (!bound.has_value())
            {
                return bound;
            }
            auto recorded = a_context.draw_indexed_instanced(draw.indices.indexCount, 1, draw.indices.firstIndex,
                                                              range ? range->baseVertex : 0, 0);
            if (!recorded.has_value())
            {
                return recorded;
            }
        }
        return Result<void>::success();
    }

  private:
    static constexpr std::array k_clear{0.0f, 0.0f, 0.0f, 0.0f};
    std::shared_ptr<MeshGraph> m_graph;
    FrameGraphResourceHandle m_depth;
    FrameGraphResourceHandle m_mask;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_skinPipeline;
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
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 1},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 3, 0, 6}};
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = name();
        // 輪郭と重複表示は不透明。VRS 表示だけ下地の色を残す
        pipeline.isAlphaBlendEnabled = true;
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

    /// @brief 重複回数と実効 VRS の表示は選択輪郭に優先する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!m_graph->is_visible(0))
        {
            return Result<void>::success();
        }
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto display = m_graph->scene->active->views.primaryDisplay;
        const bool diagnostic = display == SceneDisplay::Overdraw || display == SceneDisplay::ShadingRate;
        if (!diagnostic && (!frame.selected || display == SceneDisplay::GBuffer))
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
        const auto &rate = frame.shadingRateImages[0];
        const auto &rect = rate.appliedRect;
        const std::array constants{rect[0], rect[1], rect[2], rect[3],
            static_cast<std::uint32_t>(display), static_cast<std::uint32_t>(rate.appliedRate)};
        auto uploaded = a_context.set_root_constants(1, constants);
        if (!uploaded.has_value())
        {
            return uploaded;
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
        auto depth = a_builder.get_texture(m_graph->options.enablePostProcessing
            ? (m_view == 0 ? "Scene.OutputDepth" : "Secondary.OutputDepth")
            : (m_view == 0 ? "SceneDepth" : "SecondaryViewDepth"));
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
        // 全画面の診断表示にはグリッドやガイド線を重ねない
        if (m_graph->shows_mesh_data(m_view) || (m_view == 0 && active.views.primaryDisplay == SceneDisplay::ShadingRate))
        {
            return Result<void>::success();
        }
        const auto &lines = m_isDebug ? active.views.debugLines : active.snapshot.lines;
        const auto bones = m_isDebug ? std::span<const RenderLine>{m_graph->frames[frameIndex].boneDebugLines}
                                     : std::span<const RenderLine>{};
        if (lines.empty() && bones.empty())
        {
            return Result<void>::success();
        }
        auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                  m_graph->view_aspect(m_view, a_context),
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
        {
            report_log_error("SceneRenderer.shutdown", *result.try_error(), LogLevel::Error);
        }
    }
    /// @brief 破棄された Graph の失敗と一致した機能を一度だけ停止し、再構築を許可する
    bool recover_setup_failure(const Error &a_error) noexcept override
    {
        const std::lock_guard lock(m_state->mutex);
        const auto rejected = std::exchange(m_state->rejectedPipeline, std::nullopt);
        if (m_state->isStopped || !rejected || rejected->error.category != a_error.category ||
            rejected->error.operation != a_error.operation || rejected->error.nativeCode != a_error.nativeCode)
        {
            return false;
        }
        switch (rejected->feature)
        {
        case OptionalPipeline::Modern:
            return m_state->supportsModern.exchange(false);
        case OptionalPipeline::MeshShader:
            return m_state->supportsMeshShader.exchange(false);
        case OptionalPipeline::InlineRayTracing:
            return m_state->supportsInlineRayTracing.exchange(false);
        }
        return false;
    }
    /// @brief Device の照会結果と直近の Graph 初期化失敗を考慮して返す
    bool supports_modern() const noexcept override
    {
        return m_state->supportsModern;
    }
    /// @brief フレームの公開成功後だけ、実際に使ったマテリアルの制約を共有する
    bool has_masked_draws() const noexcept override
    {
        return m_state->hasMaskedDraws;
    }
    /// @brief 切替に必要な DX12 の機能を生成時に検証して保持する
    bool supports_mesh_shader() const noexcept override
    {
        return m_state->supportsMeshShader;
    }
    /// @brief 生成時の Device 照会から取得した VRS Tier を通知する
    std::uint32_t shading_rate_tier() const noexcept override
    {
        return m_state->shadingRateTier;
    }
    /// @brief 対応機でのみ Editor の Inline RayQuery を有効化する
    bool supports_inline_ray_tracing() const noexcept override
    {
        return m_state->supportsInlineRayTracing;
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
                                               update.isLodOnly, supports_mesh_shader(), {}, m_state->uploadBudget,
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
            {
                return R::failure({ErrorCategory::InvalidState, "SceneRenderer.begin_material_update"});
            }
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
        {
            return R::failure(std::move(*submitted.try_error()));
        }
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
        {
            return R::failure({ErrorCategory::InvalidState, "SceneRenderer.poll_material_update"});
        }
        if (!m_state->materialUpdate)
        {
            return R::success(true);
        }
        auto &update = *m_state->materialUpdate;
        if (update.completion)
        {
            auto status = update.completion->completion_status();
            if (!status.has_value() || !*status.try_value())
            {
                return status;
            }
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
        std::unique_lock lock(m_state->mutex);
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
            if (!std::isfinite(a_views.hiZBudget.minimumProjectedRadius) ||
                a_views.hiZBudget.minimumProjectedRadius < 0.0)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.hiz_budget"});
            }
            if (a_views.textureFilter >= SceneTextureFilter::Count)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.texture_filter"});
            }
            const auto &ray = a_views.rayLighting;
            if (!std::ranges::all_of(ray.probeCenter, [](float a_value) { return std::isfinite(a_value); }) ||
                !(ray.probeSpacing >= 0.1f && ray.probeSpacing <= 100.0f) ||
                !(ray.giIntensity >= 0.0f && ray.giIntensity <= 5.0f) ||
                !(ray.probeHistory >= 0.0f && ray.probeHistory <= 0.98f) ||
                ray.pathBounces < 1 || ray.pathBounces > 8)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.ray_lighting"});
            }
            if (!a_views.shadingRate.is_valid())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.shading_rate"});
            }
            if (!a_views.clusterGrid.is_valid() ||
                (a_views.lightList != SceneLightList::CpuClusters && a_views.lightList != SceneLightList::GpuClusters &&
                 (a_views.lightList != SceneLightList::GpuTiles || a_views.lightingMode != SceneLightingMode::Deferred)))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.cluster_grid"});
            }
            if ((a_views.indirectBuild != SceneIndirectBuild::Gpu && a_views.indirectBuild != SceneIndirectBuild::Cpu) ||
                (a_views.geometryMode != SceneGeometryMode::VertexShader &&
                 a_views.geometryMode != SceneGeometryMode::MeshShader) ||
                (a_views.lightingMode != SceneLightingMode::Forward &&
                 a_views.lightingMode != SceneLightingMode::ClusteredForward &&
                 a_views.lightingMode != SceneLightingMode::Deferred) ||
                !std::isfinite(a_views.dynamicScale) || a_views.dynamicScale <= 0 || a_views.dynamicScale > 1 ||
                a_views.primaryDisplay >= SceneDisplay::Count || !a_views.postProcess.is_valid() ||
                !a_views.shadows.is_valid() ||
                (a_views.primaryPick && (!math::is_finite(a_views.primaryPick->ndc) ||
                 std::abs(a_views.primaryPick->ndc.x) > 1.0f || std::abs(a_views.primaryPick->ndc.y) > 1.0f ||
                 a_views.primaryPick->ready.load(std::memory_order_acquire))) ||
                !std::isfinite(a_views.lodBias) || !std::isfinite(a_views.animationTimeSeconds) ||
                !std::isfinite(a_views.gpuOcclusionCellSize) || a_views.gpuOcclusionCellSize <= 0.0f ||
                a_views.animationTimeSeconds < 0.0)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.render_settings"});
            }
            if (a_views.weatherTimeSeconds &&
                (!std::isfinite(*a_views.weatherTimeSeconds) || *a_views.weatherTimeSeconds < 0))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.weather_time"});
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
            if (a_snapshot.gameUi.size() > k_maxPresentedGameUiWidgets ||
                !std::ranges::all_of(a_snapshot.gameUi, [](const GameUiWidget &a_widget)
                {
                    return a_widget.kind <= GameUiKind::Image && valid_game_ui_rect(a_widget.rect) &&
                           a_widget.fraction >= 0.0f && a_widget.fraction <= 1.0f &&
                           a_widget.text.size() <= k_maxGameUiTextBytes;
                }))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.game_ui"});
            }
            // 参照を検証してから、今回の Frame が固定するテーブルの番号に変換する
            if (a_snapshot.decals.size() > k_maxDraws ||
                !std::ranges::all_of(a_snapshot.decals, [&](const RenderDecalData &a_decal)
                {
                    return math::is_finite(a_decal.world) && m_state->materials->ids.contains(a_decal.materialId);
                }))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.decal"});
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
            // Scene の上限は作者の光源だけに適用し、描画用 Snapshot に天体専用の 1 灯を加える
            if (a_views.postProcess.weather.celestialLighting)
            {
                const auto light = dx12::celestial_light(a_views.postProcess);
                if (light.intensity > 0)
                {
                    a_snapshot.directionalLights.push_back(light);
                }
            }
            const auto validateEmitters = [&](std::span<const RenderEffectEmitter> a_emitters)
            {
                if (a_emitters.size() > k_maxViewEffectEmitters)
                {
                    return false;
                }
                std::uint64_t particles = 0;
                for (const auto &emitter : a_emitters)
                {
                    particles += emitter.count;
                    if (!is_valid_effect_emitter(emitter) || particles > k_maxViewEffectParticles ||
                        (emitter.textureAssetId &&
                         !m_state->materials->ids.contains(*emitter.textureAssetId)))
                    {
                        return false;
                    }
                }
                return true;
            };
            if (a_views.effectParticleBudget == 0 || a_views.effectParticleBudget > k_maxViewEffectParticles ||
                !validateEmitters(a_snapshot.effectEmitters) ||
                !validateEmitters(a_views.effectPreviewEmitters))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.effect_emitters"});
            }
            if (!is_valid_effect_preview(a_views))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.effect_preview"});
            }
            for (const auto &line : a_views.debugLines)
            {
                if (!math::is_finite(line.start) || !math::is_finite(line.end) || !math::is_finite(line.color))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_line"});
                }
            }
            bool hasTranslucentMaterials = false;
            bool hasMaskedDraws = false;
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
                if (!hasMaskedDraws && found != m_state->materials->ids.end() &&
                    m_state->materials->values[found->second].alphaMode ==
                        static_cast<std::uint32_t>(MaterialAlphaMode::Masked))
                {
                    hasMaskedDraws = true;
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
            bool invalidClip = false;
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
                        if (geometry.skin.animation && object.animation && geometry.source->skin())
                        {
                            const auto clips = geometry.source->skin()->clips.size();
                            const auto &playback = object.animation->playback;
                            invalidClip |= playback.clip >= clips ||
                                           (playback.fromClip && *playback.fromClip >= clips);
                        }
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
                    lock.unlock();
                    report_log("SceneRenderer", "複数 View の LOD を含む描画区画数が 1D Dispatch の上限を超えました。"
                                                "複数回への分割は未対応です。", LogLevel::Warning);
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
            // ライトの総数が枠内のときは追加の走査を避ける
            const auto overShadowLimit = [](const auto &a_lights, auto a_casts, std::size_t a_limit)
            {
                return a_lights.size() > a_limit &&
                       static_cast<std::size_t>(std::ranges::count_if(a_lights, a_casts)) > a_limit;
            };
            SceneWarnings warnings;
            warnings.skippedEffects = a_snapshot.skippedEffectEmitters;
            warnings.noSkinning = hasSkinnedMeshes && !draws_skinned_meshes(a_views);
            warnings.invalidClip = invalidClip && !warnings.noSkinning;
            warnings.noIbl = !supports_scene_ibl(a_views) &&
                ((a_views.diffuseIbl && a_views.diffuseIblIntensity > 0.0f) ||
                 (a_views.hasPrefilteredSkybox && a_views.specularIblIntensity > 0.0f));
            warnings.shadowCapacity = overShadowLimit(a_snapshot.spotLights, casts_spot_shadow, k_maxSpotShadowCount) ||
                overShadowLimit(a_snapshot.pointLights, casts_point_shadow, k_maxPointShadowCount);
            m_state->pending.emplace(
                a_frame, SceneRendererState::PublishedFrame{a_frame, drawCount, drawCapacity, std::move(a_snapshot),
                                                            std::move(a_views), m_state->meshAssets, m_state->materials,
                                                            hasSkinnedMeshes, hasTranslucentMaterials});
            m_state->lastPublished = a_frame;
            m_state->hasMaskedDraws = hasMaskedDraws;
            const auto previous = std::exchange(m_state->warnings, warnings);
            lock.unlock();
            warnings.report_changes(previous);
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
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.render_frame"});
            }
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
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.add_passes"});
        }
        m_state->rejectedPipeline.reset();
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
            if (m_state->resources->device.is_warp())
            {
                auto created = graph->materialFilters.create(*m_state->resources->device.device());
                if (!created.has_value())
                {
                    return created;
                }
            }
            graph->options.enableRayLighting = a_options.enableRayLighting && supports_inline_ray_tracing();
            auto added = a_graph.add_pass(std::make_unique<MeshUploadPass>(graph));
            if (!added.has_value())
            {
                return added;
            }
            added = a_graph.add_pass(std::make_unique<SceneShadowPass>(graph));
            if (!added.has_value())
            {
                return added;
            }
            if (graph->options.enableRayLighting)
            {
                added = a_graph.add_pass(std::make_unique<SceneRayPreparePass>(graph));
                if (!added.has_value())
                {
                    return added;
                }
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
                added = a_graph.add_pass(std::make_unique<GpuClusterLightsPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<MeshPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
                if (view == 0 && a_options.enablePrimaryPicking)
                {
                    auto picking = std::make_unique<dx12::DX12ScenePicking>(graph->frames.size());
                    graph->picking = picking.get();
                    added = a_graph.add_pass(std::move(picking));
                    if (!added.has_value())
                    {
                        graph->picking = nullptr;
                        return added;
                    }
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
                    added = a_graph.add_pass(std::make_unique<GpuClusterLightsPass>(graph, view, true));
                    if (!added.has_value())
                    {
                        return added;
                    }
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
                if (graph->options.enableRayLighting)
                {
                    added = a_graph.add_pass(std::make_unique<SceneRayLightingPass>(graph, view));
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
                // 空・海・霧は透過物より先に合成し、空の前にある粒子とガラスを消さない
                if (a_options.enablePostProcessing)
                {
                    added = dx12::add_scene_weather(a_graph, view != 0, [graph, view](std::uint32_t a_index)
                    {
                        dx12::WeatherFrame frame{};
                        if (graph->is_visible(view) && !graph->is_reference(view))
                        {
                            const auto &active = *graph->scene->active;
                            frame.camera = graph->camera(view);
                            frame.scene = &active.snapshot;
                            frame.settings = active.views.postProcess;
                            frame.sample = graph->current.views[view];
                            frame.rain = graph->frames[a_index].rain[view];
                            frame.seconds = active.views.weatherTimeSeconds.value_or(active.views.animationTimeSeconds);
                            frame.number = active.frameNumber;
                            frame.reset = active.views.resetHistory;
                        }
                        return frame;
                    });
                    if (!added.has_value())
                    {
                        return added;
                    }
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
                if (!a_options.enablePostProcessing)
                {
                    added = a_graph.add_pass(std::make_unique<SceneDebugLinesPass>(graph, view, false));
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleSortPass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleCopyPass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleDrawPass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                added = a_graph.add_pass(std::make_unique<SceneParticleCompositePass>(particles, view));
                if (!added.has_value())
                {
                    return added;
                }
                if (a_options.enablePostProcessing)
                {
                    added = dx12::add_scene_post_process(a_graph, view != 0, [graph, view]()
                    {
                        dx12::ScenePostFrame frame;
                        if (graph->is_visible(view))
                        {
                            const auto &active = *graph->scene->active;
                            frame = {graph->camera(view), active.views.postProcess,
                                     view == 0 ? active.views.primaryDisplay : SceneDisplay::Lit,
                                     active.frameNumber, active.views.weatherTimeSeconds.value_or(active.views.animationTimeSeconds),
                                     true, active.views.isVignetteEnabled, graph->current.views[view]};
                            if (graph->is_reference(view))
                            {
                                // 参照結果に二度目の AO・反射・TAA や通常の画面効果を掛けない
                                frame.options = {};
                                frame.options.exposureEv = active.views.postProcess.exposureEv;
                                frame.options.toneMapping = active.views.postProcess.toneMapping;
                                frame.options.renderScale = active.views.postProcess.renderScale;
                                frame.vignette = false;
                            }
                        }
                        return frame;
                    });
                    if (!added.has_value())
                    {
                        return added;
                    }
                    // グリッドと選択線の色は露出や霧から独立させる
                    added = a_graph.add_pass(std::make_unique<SceneDebugLinesPass>(graph, view, false));
                }
                else
                {
                    added = a_graph.add_pass(std::make_unique<SceneVignettePass>(graph, view));
                }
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
                if (graph->options.enableShadowAtlas)
                {
                    return a_graph.add_pass(std::make_unique<SceneShadowAtlasPreviewPass>(graph));
                }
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
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.discard_rendering"});
        }
        m_state->pending.clear();
        return Result<void>::success();
    }
    /// @brief Graph の全 CPU / GPU 参照が消えた後で Mesh と Material の公開を止める
    Result<void> shutdown() override
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
        {
            return Result<void>::success();
        }
        if (m_state->isRendering)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.shutdown_rendering"});
        }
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
            {
                update.release_staging();
            }
            else
            {
                failure.emplace(std::move(*waited.try_error()));
            }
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
        // 組み込み形状の Meshlet は MeshPool 外にも所有権があるため、Device の終了前に解放する
        m_state->cubeMeshlets.reset();
        m_state->billboardMeshlets.reset();
        m_state->meshAssets.reset();
        m_state->materials.reset();
        m_state->texturePool.publish(nullptr);
        auto collected = m_state->meshes->collect();
        if (failure)
        {
            return Result<void>::failure(std::move(*failure));
        }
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
                     withLod = a_update.isLodOnly, withMeshlets = supports_mesh_shader(),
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
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.set_assets"});
            }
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
            {
                return Result<void>::failure(*created.try_error());
            }
            materials = created.take_value();
        }
        if (a_meshes && (!a_meshes->empty() || !meshes->empty()))
        {
            auto created = prepare_meshes(*m_state->meshes, *meshes, *a_meshes,
                                          *m_state->resources->device.device(), supports_mesh_shader());
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            meshes = created.take_value();
        }
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.set_assets"});
        }
        // Copy Fence 完了済みの資源だけを、以後公開する Frame と Texture Pool へまとめて反映する
        if (a_materials)
        {
            m_state->texturePool.publish(materials->textures);
        }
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
                                                                     SceneRendererMode a_mode = SceneRendererMode::Standard,
                                                                     std::optional<std::uint64_t> a_uploadBytes = {})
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
        const auto capabilities = info.has_value() ? SceneDeviceFeatures::detect(*info.try_value()) : SceneDeviceFeatures{};
        const bool supportsModern = capabilities.modern.value_or(false);
        const bool supportsMeshShader = a_mode != SceneRendererMode::Product && capabilities.mesh.value_or(false);
        auto state = std::make_shared<SceneRendererState>(a_textureBudgetBytes, useExtendedTextureTable,
                                                          a_mode != SceneRendererMode::Product, supportsModern,
                                                          supportsMeshShader, a_uploadBytes);
        if (info.has_value())
        {
            const auto commands = native->command_features();
            state->shadingRateTier = commands.shadingRate ? info.try_value()->shadingRateTier.value_or(0) : 0;
            state->shadingRateTile = info.try_value()->shadingRateTileSize.value_or(0);
            state->supportsInlineRayTracing = commands.rayTracing && capabilities.ray.value_or(false);
        }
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
            {
                return RendererResult::failure(*assets.try_error());
            }
            const auto cubeId = AssetId::parse(k_cubeMeshId, AssetKind::Model);
            if (!cubeId.has_value())
            {
                return RendererResult::failure(*cubeId.try_error());
            }
            const auto cube = (*assets.try_value())->load_model(*cubeId.try_value());
            if (!cube.has_value())
            {
                return RendererResult::failure(*cube.try_error());
            }
            defaultCube = (*cube.try_value())->mesh;
            cubeMesh = defaultCube.get();
        }
        if (cubeMesh)
        {
            if (!has_geometry(*cubeMesh))
                return RendererResult::failure(
                    {ErrorCategory::InvalidArgument, "SceneRenderer.mesh_definition:" + std::string(k_cubeMeshId)});
            state->cubeBounds = make_mesh_sphere(cubeMesh->positions());
            if (state->supportsInlineRayTracing)
            {
                append_ray_triangles(*cubeMesh, {0, cubeMesh->index_count()}, state->cubeRayTriangles);
            }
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
            {
                return RendererResult::failure(*uploaded.try_error());
            }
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
        {
            return RendererResult::failure(*material.try_error());
        }
        return RendererResult::success(std::move(renderer));
    }
    catch (const std::bad_alloc &)
    {
        return RendererResult::failure({ErrorCategory::PlatformFailure, "SceneRenderer.create_allocation"});
    }
}
} // namespace

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, SceneMemoryBudget a_budget)
{
    return create_renderer(a_backend, nullptr, true, a_budget.textureBytes, SceneRendererMode::Editor,
                           a_budget.uploadBytes);
}

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, const MeshData *a_builtinCube,
                                                              SceneMemoryBudget a_budget)
{
    return create_renderer(a_backend, a_builtinCube, false, a_budget.textureBytes, SceneRendererMode::Product,
                           a_budget.uploadBytes);
}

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
