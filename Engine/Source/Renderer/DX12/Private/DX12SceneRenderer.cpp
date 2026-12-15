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
#include <cstddef>
#include <cstring>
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

#include <Assets/AssetId.h>
#include <Assets/BuiltinMesh.h>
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

namespace cue
{
namespace
{
constexpr std::size_t k_maxFrames = 64;
constexpr std::uint32_t k_depthBins = 8;
constexpr std::uint32_t k_computeGroupSize = 64;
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
ShaderCompileDesc mesh_pixel_shader(std::uint32_t a_textureSlots)
{
    ShaderCompileDesc desc{"MeshPass.PS", "Hlsl/StaticMesh.hlsl", "ps_main", ShaderStage::Pixel};
    if (a_textureSlots != dx12::k_sceneTextureCount)
    {
        desc.defines.push_back("CUE_SCENE_TEXTURE_COUNT=" + std::to_string(a_textureSlots));
    }
    return desc;
}

using matrixRecord = std::array<float, 16>;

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

// Camera に依存しない World / 法線行列は Scene View と Game View で共有する
struct LightingTransform final
{
    math::float4x4 world;
    std::array<std::array<float, 4>, 3> normalRows{};
};

struct LightingConstants final
{
    math::float3 ambient{};
    std::uint32_t pointLightCount = 0;
    math::float3 viewPosition{};
    std::uint32_t flags = 0;
    dx12::ClusterLightParameters clusters;
    std::uint32_t directionalLightCount = 0;
};

// GPU の一覧ではクラスタから参照する点光源を先に、View 共通の平行光源を末尾に格納する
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
constexpr std::uint32_t k_lightingDwordCount = sizeof(LightingConstants) / sizeof(std::uint32_t);

static_assert(sizeof(Candidate) == 28 && offsetof(Candidate, baseColorOverride) == 12);
static_assert(sizeof(MeshRange) == 12 && sizeof(Page) == 12 && sizeof(Batch) == 12);
static_assert(sizeof(IndirectDraw) == 24 && offsetof(IndirectDraw, arguments) == 4);
static_assert(sizeof(SceneDebugLine) == 40 && offsetof(SceneDebugLine, color) == 24);
static_assert(sizeof(LightingTransform) == 112 && offsetof(LightingTransform, normalRows) == 64);
static_assert(sizeof(LightingConstants) == 52 && offsetof(LightingConstants, pointLightCount) == 12 &&
              offsetof(LightingConstants, viewPosition) == 16 && offsetof(LightingConstants, flags) == 28 &&
              offsetof(LightingConstants, clusters) == 32 &&
              offsetof(LightingConstants, directionalLightCount) == 48);
static_assert(sizeof(dx12::ClusterLightRange) == 8 && sizeof(dx12::ClusterLightParameters) == 16);
static_assert(sizeof(RenderPointLight) == 32 && offsetof(RenderPointLight, range) == 12 &&
              offsetof(RenderPointLight, color) == 16 && offsetof(RenderPointLight, intensity) == 28);
static_assert(sizeof(LightRecord) == sizeof(RenderPointLight) &&
              offsetof(LightRecord, range) == offsetof(RenderPointLight, range) &&
              offsetof(LightRecord, color) == offsetof(RenderPointLight, color) &&
              offsetof(LightRecord, intensity) == offsetof(RenderPointLight, intensity));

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

/// @brief View が表す Camera 原点を復元して、その View の点光源による鏡面反射を有効にする
[[nodiscard]] LightingConstants make_view_lighting(LightingConstants a_lighting, const math::float4x4 &a_view)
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
    const auto inverse = math::inverse(basis);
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

/// @brief Scene、Preview、Play が公開した RGB と強度を GPU に渡せるか確認する
[[nodiscard]] bool valid_light_color(math::float3 a_color, float a_intensity) noexcept
{
    return 0.0f <= a_color.x && a_color.x <= 1.0f && 0.0f <= a_color.y && a_color.y <= 1.0f &&
           0.0f <= a_color.z && a_color.z <= 1.0f && std::isfinite(a_intensity) && a_intensity >= 0.0f;
}

/// @brief 非一様 Scale や Shear の影響を受ける前の、Mesh 固有の球 Bounds
struct MeshSphere final
{
    math::double3 center;
    double radius = 0;
};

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

/// @brief Project Mesh の Pool Handle を複数の公開世代で共有する
/// Backend が Pool を所有し、記録済み GPU Frame の Lease は退役後も転送・描画完了まで有効
struct RegisteredMesh final
{
    /// @brief 同じ Geometry を再登録した場合の比較に CPU 正本を保持する
    RegisteredMesh(IMeshPool &a_pool, std::shared_ptr<const MeshData> a_source,
                   std::span<const SceneMeshSection> a_sections)
        : pool(a_pool), source(std::move(a_source))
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
    std::vector<MeshIndexRange> ranges;
    std::vector<meshSectionLods> lods;
    bool lodPrepared = false;
    MeshSphere bounds;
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
           (a_left.index_format() == a_right.index_format() &&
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
            // 組み込み Cube は Project Mesh と独立して保持する。描画は全頂点 Stream を必要とする
            if (!is_valid_uuid_text(asset.assetId) || !asset.mesh || !has_geometry(*asset.mesh) ||
                !valid_sections(asset.sections, asset.mesh->index_count()) ||
                !valid_model_meshes(asset.modelMeshes, asset.sections.size(), asset.mesh->positions().size()) ||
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
                auto uploaded = std::make_shared<RegisteredMesh>(a_pool, asset.mesh, asset.sections);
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

/// @brief 作業 Thread で生成した IB と Bounds、LOD の選択情報を公開側へ渡す
struct PreparedSceneMesh final
{
    dx12::DX12PreparedMeshUpload upload;
    MeshSphere bounds;
    std::vector<meshSectionLods> lods;
};

/// @brief 頂点を重複させず、LOD 用の Index を既存の Upload にまとめる
[[nodiscard]] Result<PreparedSceneMesh> prepare_scene_mesh(
    ID3D12Device &a_device, const MeshData &a_mesh, std::span<const MeshIndexRange> a_ranges,
    bool a_includeLod, std::stop_token a_stop = {},
    const std::shared_ptr<dx12::SceneUploadBudget> &a_budget = {})
{
    using R = Result<PreparedSceneMesh>;
    MeshLodIndices lod;
    if (a_includeLod)
    {
        auto generated = build_mesh_lod_indices(a_mesh, a_ranges, a_stop);
        if (!generated.has_value() && generated.try_error()->operation != "MeshLod.allocation")
        {
            return R::failure(std::move(*generated.try_error()));
        }
        if (generated.has_value())
        {
            lod = generated.take_value();
        }
    }
    auto upload = dx12::prepare_mesh_upload(a_device, a_mesh, a_stop, a_budget, lod.appendedIndices);
    if (!upload.has_value() && !lod.appendedIndices.empty() &&
        upload.try_error()->operation == "SceneRenderer.upload_budget")
    {
        // 詳細度を加えた転送だけが予算を超える場合、元 Geometry の公開を優先する
        lod = {};
        upload = dx12::prepare_mesh_upload(a_device, a_mesh, a_stop, a_budget);
    }
    if (!upload.has_value())
    {
        return R::failure(std::move(*upload.try_error()));
    }
    return R::success({upload.take_value(), make_mesh_sphere(a_mesh.positions()), std::move(lod.sections)});
}

/// @brief 起動や Editor で、すべての Copy 完了後に次の Mesh 世代を返す
Result<std::shared_ptr<const sceneMeshSet>>
prepare_meshes(IMeshPool &a_pool, const sceneMeshSet &a_current, std::span<const SceneMeshDesc> a_meshes)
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
        auto handle = a_pool.upload(*mesh->source);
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
        mesh->bounds = make_mesh_sphere(mesh->source->positions());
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
                                bool a_keepUnusedTextures)
        : texturePool(a_textureBudgetBytes, a_useExtendedTextureTable),
          uploadBudget(std::make_shared<dx12::SceneUploadBudget>(scene_upload_limit(a_textureBudgetBytes))),
          keepUnusedTextures(a_keepUnusedTextures)
    {
    }

    /// @brief 公開時点の Mesh と Material の世代を Scene の値と一緒に固定する
    struct PublishedFrame final
    {
        std::uint64_t frameNumber;
        std::uint32_t candidateCount;
        SceneRenderSnapshot snapshot;
        SceneRenderViews views;
        std::shared_ptr<const sceneMeshSet> meshAssets;
        std::shared_ptr<const dx12::SceneMaterialSet> materials;
    };

    std::mutex mutex;
    dx12::DX12MeshPool *meshes = nullptr;
    dx12::DX12Backend *backend = nullptr;
    const dx12::DX12ResourceContext *resources = nullptr;
    MeshHandle cube;
    MeshSphere cubeBounds;
    std::vector<dx12::SceneOccluderTriangle> cubeOccluders;
    std::shared_ptr<const sceneMeshSet> meshAssets;
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    dx12::DX12TexturePool texturePool;
    const std::shared_ptr<dx12::SceneUploadBudget> uploadBudget;
    const bool keepUnusedTextures;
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
    BufferCount,
};

struct BufferSpec final
{
    const char *name;
    GpuBufferDesc desc;
};
constexpr std::array<BufferSpec, BufferCount> k_buffers = {{
    {"Scene.Transforms", {sizeof(matrixRecord)}},
    {"Scene.Candidates", {sizeof(Candidate)}},
    {"Scene.MeshRanges", {sizeof(MeshRange)}},
    {"Scene.Pages", {sizeof(Page)}},
    {"Scene.LightingTransforms", {sizeof(LightingTransform)}},
    {"Scene.Lights", {sizeof(LightRecord)}},
    {"Scene.Batches", {k_depthBins * sizeof(Batch), GpuMemoryUsage::Default, true}},
    {"Scene.Instances", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.IndirectArguments", {sizeof(IndirectDraw), GpuMemoryUsage::Default, true}},
    {"Scene.IndirectCounts", {sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
}};
constexpr std::size_t k_viewCount = 2;
constexpr std::array k_sharedUploadBuffers = {MeshRanges, Pages, LightingTransforms, Lights};
constexpr std::uint32_t k_lightingRootIndex = 6;
constexpr std::uint32_t k_lightingTransformsRootIndex = 7;
constexpr std::uint32_t k_lightsRootIndex = 8;
constexpr std::uint32_t k_clusterRangesRootIndex = 9;
constexpr std::uint32_t k_clusterLightIndicesRootIndex = 10;

/// @brief 公開した件数から、カリング結果を格納できる物理容量を求める
std::uint64_t required_buffer_size(const SceneRendererState &a_scene, Buffer a_buffer) noexcept
{
    const auto stride = k_buffers[a_buffer].desc.byteSize;
    if (!a_scene.active)
    {
        return stride;
    }
    const auto &frame = *a_scene.active;
    // LOD を別々に選ぶ二つの View では、同じ Section が異なる描画範囲に対応できる
    const bool hasLodPerView = frame.views.lod && frame.views.isPrimaryVisible && frame.views.isSecondaryVisible;
    std::uint64_t records = std::uint64_t{frame.candidateCount} * (hasLodPerView ? 2u : 1u);
    if (a_buffer == Lights)
    {
        records = frame.snapshot.pointLights.size() + frame.snapshot.directionalLights.size();
    }
    else if (a_buffer == Transforms || a_buffer == LightingTransforms || a_buffer == Pages || a_buffer == CommandCounts)
    {
        records = frame.snapshot.objects.size();
    }
    return (std::max)(std::uint64_t{1}, records) * stride;
}

struct DrawPage final
{
    Page gpu;
    std::uint32_t maxCommands;
    std::uint32_t meshLeaseIndex;
};

struct SelectedMesh final
{
    std::uint32_t leaseIndex;
    matrixRecord worldViewProjection;
    MeshIndexRange indices;
};

/// @brief 更新差分と照合する CPU 正本。再確保されても古い Native アドレスを取り違えない
struct BufferUploadHistory final
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::vector<std::byte> bytes;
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
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    std::optional<SelectedMesh> selected;
    LightingConstants lighting;
    std::array<std::uint32_t, k_viewCount> candidateCounts{};
    std::uint32_t groupCount = 0;
    bool hasSeparateCandidates = false;
};

struct ViewClusters final
{
    FrameGraphResourceHandle ranges;
    FrameGraphResourceHandle indices;
    std::array<dx12::ClusterLightParameters, k_maxFrames> parameters{};
};

/// @brief 描画 Pass 群が同じ Graph の資源と記録中の GPU 枠を参照する
struct MeshGraph final
{
    std::shared_ptr<SceneRendererState> scene;
    std::array<std::array<FrameGraphResourceHandle, BufferCount>, k_viewCount> buffers{};
    std::array<MeshFrame, k_maxFrames> frames{};
    std::array<ViewClusters, k_viewCount> clusters{};
    SceneRenderPassOptions options;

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
};

/// @brief GPU と同じ Page・深度順で Batch を展開し、一つのコマンドで同じ Mesh を描く
[[nodiscard]] CpuIndirectDraws build_cpu_indirect_draws(std::span<const Candidate> a_candidates,
                                                       std::span<const matrixRecord> a_transforms,
                                                       std::span<const MeshRange> a_ranges,
                                                       std::span<const DrawPage> a_pages)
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
    for (const auto &page : a_pages)
    {
        auto instanceOffset = page.gpu.firstCommand;
        std::uint32_t commandCount = 0;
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
                const auto &range = a_ranges[index / k_depthBins];
                draws.arguments[page.gpu.firstCommand + commandCount++] = {
                    instanceOffset, {range.indexCount, batch.count, range.firstIndex, range.baseVertex, 0}};
                instanceOffset += batch.count;
            }
        }
        draws.commandCounts.push_back(commandCount);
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
                                                 float a_lodBias) noexcept
{
    const auto &lods = a_asset.geometry->lods;
    if (lods.empty())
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
                                        a_context.width(), a_context.height(), a_lodBias);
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
    if (!active.views.useOcclusionCulling || active.candidateCount < 2)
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
                handle = entry->geometry->handle;
                bounds = &entry->geometry->bounds;
                if (object.modelMeshIndex)
                {
                    bounds = &entry->modelMeshBounds[*object.modelMeshIndex];
                    modelIndices = section_index_range(object_sections(*entry, object.modelMeshIndex));
                }
            }
            const auto wvp = object.world * a_cameras[view]->view * a_projections[view];
            if (!math::is_finite(wvp) || outside_frustum(*bounds, wvp))
            {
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
                if (entry && active.views.lod &&
                    !can_rasterize_source_triangle(*entry, triangle, wvp, a_context, active.views.lodBias))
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
            for (const auto buffer : {Transforms, Candidates, Instances, Arguments, CommandCounts})
            {
                auto used = a_builder.use(m_graph->buffers[view][buffer], FrameGraphAccess::Write,
                                          FrameGraphResourceState::CopyDestination);
                if (!used.has_value())
                {
                    return used;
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
        frame.materials.reset();
        frame.selected.reset();
        frame.lighting = {};
        frame.candidateCounts = {};
        frame.groupCount = 0;
        frame.hasSeparateCandidates = false;
        const auto &scene = *m_graph->scene;
        // 最後の GPU 枠が解放された退役 Mesh は、新しい Upload を待たず Pool に戻す
        auto collected = scene.meshes->collect_retired();
        if (!collected.has_value())
        {
            return Result<void>::failure(*collected.try_error());
        }
        if (!scene.active || scene.active->snapshot.objects.empty())
            return Result<void>::success();
        const auto &views = scene.active->views;
        const bool usesCpuCulling = views.frustumCulling != SceneFrustumCulling::Off;
        const bool cullsSections = views.frustumCulling == SceneFrustumCulling::CpuSection;
        const bool buildsOnCpu = views.indirectBuild == SceneIndirectBuild::Cpu;
        const char *cullingName = cullsSections ? "SECTION" : usesCpuCulling ? "CPU" : "OFF";
        const char *indirectName = buildsOnCpu ? "CPU" : "GPU";
        const TimingTraceFrame logicalFrame(scene.active->frameNumber);
        TimingTraceScope prepScope("Scene.PrepareCandidates");
        const bool isTracyConnected = tracy_is_connected();
        using clock = std::chrono::steady_clock;
        const auto prepStarted = isTracyConnected ? clock::now() : clock::time_point{};
        const auto &snapshot = scene.active->snapshot;
        if (snapshot.ambientLight || !snapshot.pointLights.empty() || !snapshot.directionalLights.empty())
        {
            const auto ambient = snapshot.ambientLight.value_or(RenderAmbientLight{{}, 0.0f});
            frame.lighting = {ambient.color * ambient.intensity,
                              static_cast<std::uint32_t>(snapshot.pointLights.size()), {}, k_lightingEnabled, {},
                              static_cast<std::uint32_t>(snapshot.directionalLights.size())};
        }
        const auto &meshAssets = *scene.active->meshAssets;
        // Page と Material は共有する。Camera と視錐台判定は View ごとに独立させる
        std::array<const RenderCameraData *, k_viewCount> cameras{};
        std::array<math::float4x4, k_viewCount> projections{};
        std::uint32_t activeViewMask = 0;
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
                activeViewMask |= 1u << view;
            }
        }
        if (activeViewMask == 0)
        {
            return Result<void>::success();
        }
        const auto occlusion = build_scene_occlusion(*m_graph, a_context, projections, cameras);
        frame.materials = scene.active->materials;
        if (!frame.materials)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Upload.materials"});
        }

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
        };
        std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> groupIndices;
        std::vector<DrawGroup> groups;
        std::vector<Candidate> candidates;
        std::vector<std::uint32_t> candidateViews;
        std::uint32_t candidateCountBeforeCulling = 0;
        std::array<std::uint64_t, k_viewCount> triangles{};
        std::vector<LightingTransform> lightingTransforms;
        std::array<std::vector<matrixRecord>, k_viewCount> transforms;
        candidates.reserve(scene.active->candidateCount);
        if ((frame.lighting.flags & k_lightingEnabled) != 0)
        {
            lightingTransforms.reserve(snapshot.objects.size());
        }
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (cameras[view])
            {
                transforms[view].reserve(snapshot.objects.size());
            }
        }
        std::uint32_t transformIndex = 0;
        for (std::size_t objectIndex = 0; objectIndex < snapshot.objects.size(); ++objectIndex)
        {
            const auto &object = snapshot.objects[objectIndex];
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
                }
            }
            if (!entry->second.leaseIndex)
                continue;
            const auto meshIndex = *entry->second.leaseIndex;
            const auto &range = frame.meshes[meshIndex]->draw_range();
            const auto *asset = entry->second.asset;
            const auto sections = asset ? object_sections(*asset, object.modelMeshIndex)
                                        : std::span<const SceneMeshSection>{};
            const auto *objectBounds = &scene.cubeBounds;
            if (asset)
            {
                objectBounds = object.modelMeshIndex ? &asset->modelMeshBounds[*object.modelMeshIndex]
                                                    : &asset->geometry->bounds;
            }
            const auto sectionCount = static_cast<std::uint32_t>((std::max)(sections.size(), std::size_t{1}));
            candidateCountBeforeCulling += sectionCount;
            std::uint32_t visibleViewMask = 0;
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
                if (!usesCpuCulling || !outside_frustum(*objectBounds, wvp))
                {
                    visibleViewMask |= 1u << view;
                }
            }
            if (visibleViewMask == 0)
            {
                continue;
            }
            if ((frame.lighting.flags & k_lightingEnabled) != 0)
            {
                // Section 数と無関係に、両 View と Lighting が Object の行列を一度だけ所有する
                lightingTransforms.push_back(make_lighting_transform(object.world));
            }
            for (std::size_t view = 0; view < m_graph->view_count(); ++view)
            {
                if (!cameras[view])
                {
                    continue;
                }
                // どちらかに写る Object は両 View で同じ Transform Index を維持する
                const auto &wvp = matrices[view];
                matrixRecord packed{};
                for (std::size_t row = 0; row < 4; ++row)
                {
                    for (std::size_t column = 0; column < 4; ++column)
                    {
                        packed[row * 4 + column] = wvp.values[row][column];
                    }
                }
                transforms[view].push_back(packed);
                if (view == 0 && (visibleViewMask & 1u) != 0 && m_graph->options.enablePrimaryDebug &&
                    scene.active->views.outlinedObject == objectIndex)
                {
                    const auto local = sections.empty() ? MeshIndexRange{0, range.indexCount}
                                                       : section_index_range(sections);
                    frame.selected = SelectedMesh{meshIndex, packed,
                                                  {range.firstIndex + local.firstIndex, local.indexCount}};
                }
            }
            const auto addCandidate = [&](const SceneMeshSection *a_section, std::size_t a_index)
            {
                const auto &bounds = a_section ? asset->sectionBounds[a_index] : *objectBounds;
                auto sectionViewMask = visibleViewMask;
                std::array<const MeshLodRange *, k_viewCount> lods{};
                const bool hasLod = views.lod && asset && a_index < asset->geometry->lods.size();
                const bool keepsOutline = m_graph->options.enablePrimaryDebug && views.outlinedObject == objectIndex;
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
                            matrices[view], a_context.width(), a_context.height(), views.lodBias);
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
                    const auto [group, newGroup] = groupIndices.try_emplace(
                        std::tuple{meshIndex, firstIndex, indexCount, materialId},
                        static_cast<std::uint32_t>(groups.size()));
                    if (newGroup)
                    {
                        groups.push_back({meshIndex, {indexCount, firstIndex, range.baseVertex}});
                    }
                    ++groups[group->second].candidateCount;
                    if (a_viewMask != activeViewMask && !frame.hasSeparateCandidates)
                    {
                        // 初めて View が分かれた時だけ、既にあった候補の共通 Mask を補う
                        candidateViews.assign(candidates.size(), activeViewMask);
                        frame.hasSeparateCandidates = true;
                    }
                    candidates.push_back({transformIndex, group->second, materialId,
                                          object.baseColorOverride.value_or(k_noBaseColorOverride)});
                    if (frame.hasSeparateCandidates)
                    {
                        candidateViews.push_back(a_viewMask);
                    }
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
            ++transformIndex;
        }
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (cameras[view])
            {
                const char *viewName = view == 0 && m_graph->options.hasSecondaryView ? "Scene View" : "Game View";
                trace_tracy_draw_candidates(viewName, scene.active->frameNumber, cullingName,
                                            candidateCountBeforeCulling, frame.candidateCounts[view]);
                if (isTracyConnected)
                {
                    trace_tracy_scene_triangles(viewName, scene.active->frameNumber, triangles[view]);
                }
            }
        }
        if (candidates.empty())
        {
            if (isTracyConnected)
            {
                trace_tracy_scene_work(scene.active->frameNumber, cullingName, indirectName,
                                       clock::now() - prepStarted, {}, 0);
            }
            return Result<void>::success();
        }

        std::vector<std::uint32_t> sortedGroups(groups.size());
        std::iota(sortedGroups.begin(), sortedGroups.end(), 0u);
        // CPU は VB/IB の Bind 単位を決める。Page 内の深度バッチは Compute で生成する
        std::stable_sort(
            sortedGroups.begin(), sortedGroups.end(), [&](std::uint32_t a_left, std::uint32_t a_right)
            {
                return frame.meshes[groups[a_left].meshLeaseIndex]->draw_range().pageId <
                       frame.meshes[groups[a_right].meshLeaseIndex]->draw_range().pageId;
            });

        std::vector<std::uint32_t> remap(groups.size());
        std::vector<MeshRange> meshRanges;
        std::vector<Page> pages;
        std::uint32_t commandOffset = 0;
        for (const auto index : sortedGroups)
        {
            const auto &group = groups[index];
            const auto &range = frame.meshes[group.meshLeaseIndex]->draw_range();
            if (frame.pages.empty() ||
                frame.meshes[frame.pages.back().meshLeaseIndex]->draw_range().pageId != range.pageId)
                frame.pages.push_back(
                    {{static_cast<std::uint32_t>(meshRanges.size()), 0, commandOffset}, 0, group.meshLeaseIndex});
            auto &page = frame.pages.back();
            ++page.gpu.groupCount;
            page.maxCommands += group.candidateCount;
            commandOffset += group.candidateCount;
            remap[index] = static_cast<std::uint32_t>(meshRanges.size());
            meshRanges.push_back(group.range);
        }
        pages.reserve(frame.pages.size());
        for (const auto &page : frame.pages)
            pages.push_back(page.gpu);
        for (auto &candidate : candidates)
            candidate.groupIndex = remap[candidate.groupIndex];

        prepScope.finish();
        const auto prepTime = isTracyConnected ? clock::now() - prepStarted : clock::duration{};
        auto indirectTime = clock::duration{};
        // 既存の点光源だけの Scene は、そのまま正本を Upload へ渡す
        auto lightBytes = std::as_bytes(std::span<const RenderPointLight>{snapshot.pointLights});
        std::vector<LightRecord> lights;
        if (!snapshot.directionalLights.empty())
        {
            lights.reserve(snapshot.pointLights.size() + snapshot.directionalLights.size());
            for (const auto &light : snapshot.pointLights)
            {
                lights.push_back(std::bit_cast<LightRecord>(light));
            }
            for (const auto &light : snapshot.directionalLights)
            {
                lights.push_back({light.direction, 0.0f, light.color, light.intensity});
            }
            lightBytes = std::as_bytes(std::span<const LightRecord>{lights});
        }
        const std::array payloads = {std::as_bytes(std::span<const MeshRange>{meshRanges}),
                                     std::as_bytes(std::span<const Page>{pages}),
                                     std::as_bytes(std::span<const LightingTransform>{lightingTransforms}),
                                     lightBytes};
        std::uint64_t capacity = m_graph->view_count() *
            (required_buffer_size(scene, Transforms) + required_buffer_size(scene, Candidates));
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
        const bool usesIncremental = views.useIncrementalUploads;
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
            if (!canReuseHistory || history.resource.Get() != resource)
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
            history.bytes.assign(a_payload.begin(), a_payload.end());
            return Result<void>::success();
        };
        for (std::size_t index = 0; index < payloads.size(); ++index)
        {
            const auto buffer = k_sharedUploadBuffers[index];
            if (buildsOnCpu && (buffer == MeshRanges || buffer == Pages))
            {
                continue;
            }
            auto copied = upload(0, buffer, payloads[index]);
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
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (frame.candidateCounts[view] == 0)
            {
                continue;
            }
            auto copied = upload(view, Transforms, std::as_bytes(std::span{transforms[view]}));
            if (!copied.has_value())
            {
                return copied;
            }
            std::span<const Candidate> viewCandidates = candidates;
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
                    }
                }
                viewCandidates = visible;
                copied = upload(view, Candidates, std::as_bytes(viewCandidates));
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            if (buildsOnCpu)
            {
                TimingTraceScope indirectScope("Scene.BuildCpuIndirect");
                const auto indirectStarted = isTracyConnected ? clock::now() : clock::time_point{};
                const auto draws = build_cpu_indirect_draws(viewCandidates, transforms[view], meshRanges, frame.pages);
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
            }
        }
        frame.groupCount = static_cast<std::uint32_t>(groups.size());
        frame.hasPendingUploadHistory = usesIncremental;
        if (isTracyConnected)
        {
            trace_tracy_scene_work(scene.active->frameNumber, cullingName, indirectName, prepTime, indirectTime, offset);
        }
        return Result<void>::success();
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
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
    ComputeBinding{Batches, RootParameterType::UnorderedAccess, 0},
};
constexpr std::array k_prefixBindings = {
    ComputeBinding{Pages, RootParameterType::ShaderResource, 3},
    ComputeBinding{Batches, RootParameterType::UnorderedAccess, 0},
};
constexpr std::array k_fillBindings = {
    ComputeBinding{Transforms, RootParameterType::ShaderResource, 0},
    ComputeBinding{Candidates, RootParameterType::ShaderResource, 1},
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
};
constexpr std::array<ComputeStage, 5> k_computeStages = {{
    {"Scene.ResetBatches", "reset_batches", k_resetBindings, Work::Batch},
    {"Scene.CountBatches", "count_batches", k_countBindings, Work::Candidate},
    {"Scene.PrefixBatches", "prefix_batches", k_prefixBindings, Work::Page},
    {"Scene.FillBatches", "fill_batches", k_fillBindings, Work::Candidate},
    {"Scene.EmitCommands", "emit_commands", k_emitBindings, Work::Page},
}};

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
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::All, 0, 0, 3}};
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
            m_graph->scene->active->views.indirectBuild == SceneIndirectBuild::Cpu)
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
            return pipeline;
        const auto pageCount = static_cast<std::uint32_t>(frame.pages.size());
        const std::array counts = {candidateCount, frame.groupCount, pageCount};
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
                    if (!graph->camera(view) || active->views.lightingMode != SceneLightingMode::ClusteredForward ||
                        active->snapshot.pointLights.empty())
                    {
                        return stride;
                    }
                    const auto lightsPerCluster = (std::min)(active->snapshot.pointLights.size(),
                                                               std::size_t{dx12::k_clusterLightLimit});
                    return dx12::k_clusterCount * stride * (isIndex ? lightsPerCluster : 1u);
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
        if (!camera || m_graph->scene->active->views.lightingMode != SceneLightingMode::ClusteredForward)
        {
            return Result<void>::success();
        }
        const auto &lights = m_graph->scene->active->snapshot.pointLights;
        dx12::ClusterLightParameters parameters;
        if (lights.empty() || !dx12::get_cluster_parameters(*camera, a_context.width(), a_context.height(), parameters))
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.ClusterLights.context"});
        }
        TimingTraceScope build(m_view == 0 ? "Scene.ClusterLights.Build" : "Secondary.Scene.ClusterLights.Build",
                               lights.size());
        const auto aspect = float(a_context.width()) / float(a_context.height());
        const auto grid = dx12::build_cluster_light_grid(*camera, aspect, parameters, lights);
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

/// @brief Compute が作成したコマンドを Page ごとに再生し、FinalColor と Depth を描画する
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
        auto color = a_builder.get_texture("FinalColorTexture");
        if (!color.has_value())
            return Result<void>::failure(*color.try_error());
        m_color = color.take_value();
        auto colorDesc = a_builder.texture_desc(m_color);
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
            m_color = secondary.take_value();
        }
        GpuTexture2DDesc depthDesc;
        depthDesc.width = colorFormat.width;
        depthDesc.height = colorFormat.height;
        depthDesc.format = GpuTextureFormat::D32Float;
        depthDesc.isDepthStencil = true;
        auto depth = a_builder.create_transient_texture2d(m_view == 0 ? "SceneDepth" : "SecondaryViewDepth", depthDesc);
        if (!depth.has_value())
            return Result<void>::failure(*depth.try_error());
        m_depth = depth.take_value();
        const auto &scene = *m_graph->scene;
        const auto textureSlots = scene.texturePool.slot_count();

        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 2},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 1, textureSlots},
                           {RootParameterType::Constants, ShaderVisibility::All, 1, 0, k_lightingDwordCount},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 68},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 69},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 70},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 71}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto rootResult = a_builder.create_root_signature(std::move(root));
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
        if (m_view == 0 && m_graph->options.enablePrimaryDebug)
        {
            auto wireframe = pipeline;
            wireframe.name = "SceneDebug.Wireframe";
            wireframe.isWireframe = true;
            auto created = a_builder.create_graphics_pipeline(std::move(wireframe));
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            m_wireframe = created.take_value();
        }
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
            return Result<void>::failure(*created.try_error());
        m_pipeline = created.take_value();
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
        const std::array uses = {
            FrameGraphUse{m_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget},
            FrameGraphUse{m_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite},
            FrameGraphUse{buffers[Transforms], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
            FrameGraphUse{buffers[Candidates], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
            FrameGraphUse{buffers[Instances], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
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
        if (m_view != 0)
        {
            return a_builder.use(m_graph->buffers[0][Candidates], FrameGraphAccess::Read,
                                 FrameGraphResourceState::NonPixelShaderRead);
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
        if (m_view != 0 || m_graph->options.shouldClearPrimaryColor)
        {
            auto color = a_context.clear_render_target(m_color, m_clearColor);
            if (!color.has_value())
            {
                return color;
            }
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshPass.context"});
        const auto &frame = m_graph->frames[a_context.frame_index()];
        const auto &views = m_graph->scene->active->views;
        const auto pipelineHandle = m_wireframe.is_valid() && views.isWireframe ? m_wireframe : m_pipeline;
        auto pipeline = a_context.set_graphics_pipeline(pipelineHandle);
        if (!pipeline.has_value())
            return pipeline;
        auto targets = a_context.set_render_targets(m_color, m_depth);
        if (!targets.has_value())
            return targets;
        auto clear = a_context.clear_depth(m_depth, 1.0f);
        const auto *camera = m_graph->camera(m_view);
        if (!clear.has_value() || frame.candidateCounts[m_view] == 0 || !camera)
            return clear;
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
            return viewport;
        const auto &buffers = m_graph->buffers[m_view];
        const std::array srvs = {buffers[Transforms], m_graph->candidate_buffer(frame, m_view), buffers[Instances]};
        for (std::uint32_t index = 0; index < srvs.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(srvs[index], index + 1);
            if (!bound.has_value())
                return bound;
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
        auto lighting = (frame.lighting.pointLightCount != 0 || frame.lighting.directionalLightCount != 0) &&
            frame.materials->hasMetallicRoughness
            ? make_view_lighting(frame.lighting, camera->view) : frame.lighting;
        const auto &clusterParameters = clusters.parameters[a_context.frame_index()];
        if (clusterParameters.logDepthScale > 0.0f)
        {
            lighting.flags |= k_clusteredLighting;
            lighting.clusters = clusterParameters;
        }
        const auto packed = std::bit_cast<std::array<std::uint32_t, k_lightingDwordCount>>(lighting);
        auto constants = a_context.set_root_constants(k_lightingRootIndex, packed);
        if (!constants.has_value())
        {
            return constants;
        }
        auto *arguments = native->indirect_buffer(buffers[Arguments]);
        auto *counts = native->indirect_buffer(buffers[CommandCounts]);
        if (!arguments || !counts)
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.indirect_buffers"});
        return native->record_external_graphics(
            m_format,
            [&](ID3D12GraphicsCommandList &a_list)
            {
                // Copy の完了後に公開した不変資源を Frame が保持し、COMMON は読取時に昇格する
                const auto &materials = *frame.materials;
                ID3D12DescriptorHeap *heaps[] = {materials.textures->heap.Get()};
                a_list.SetDescriptorHeaps(1, heaps);
                a_list.SetGraphicsRootShaderResourceView(4, materials.records->resource()->GetGPUVirtualAddress());
                a_list.SetGraphicsRootDescriptorTable(5, materials.textures->heap->GetGPUDescriptorHandleForHeapStart());
                a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                for (std::size_t index = 0; index < frame.pages.size(); ++index)
                {
                    const auto &page = frame.pages[index];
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
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::size_t m_view;
    FrameGraphResourceHandle m_color;
    FrameGraphResourceHandle m_depth;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_wireframe;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
    std::array<float, 4> m_clearColor{};
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_signature;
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
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 16}};
        auto pipeline = scene_debug_depth_pipeline(name(), mask.format);
        pipeline.cullMode = CullMode::Back;
        pipeline.isFrontCounterClockwise = true;
        pipeline.inputElements = {{"POSITION", 0, 0, 0, VertexElementFormat::Float3}};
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
        auto *positions = dynamic_cast<dx12::DX12GpuResource *>(position.resource);
        auto *indices = dynamic_cast<dx12::DX12GpuResource *>(range.indices.resource);
        if (!native || !positions || !indices)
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
            const D3D12_INDEX_BUFFER_VIEW indexView{
                indices->resource()->GetGPUVirtualAddress(), range.indices.byteSize,
                range.indexFormat == MeshIndexFormat::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
            a_list.SetGraphicsRoot32BitConstants(0, 16, selected.worldViewProjection.data(), 0);
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            a_list.IASetVertexBuffers(0, 1, &vertexView);
            a_list.IASetIndexBuffer(&indexView);
            a_list.DrawIndexedInstanced(selected.indices.indexCount, 1, selected.indices.firstIndex, range.baseVertex, 0);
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

/// @brief Editor が公開したワールド空間の線を Scene View に一括描画する
class SceneDebugLinesPass final : public FrameGraphPass
{
  public:
    /// @brief Editor の Camera と同じ Frame の線を所有 Snapshot から借用する
    explicit SceneDebugLinesPass(std::shared_ptr<MeshGraph> a_graph) : m_graph(std::move(a_graph))
    {
    }
    /// @brief GPU Capture に Scene View の補助線を識別できる名前を出す
    const char *name() const noexcept override { return "SceneDebug.Lines"; }
    /// @brief Scene View の Mesh と同じ Graphics Queue で記録する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Scene View の既存 Color / Depth と線描画 PSO を用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture("FinalColorTexture");
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        auto depth = a_builder.get_texture("SceneDepth");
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
        auto created = create_debug_pipeline(a_builder, std::move(pipeline), std::move(root), "vs_lines", "ps_lines");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Scene View の Color と Depth を同じ描画先として宣言する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return describe_debug_depth(a_builder, m_color, m_depth);
    }

    /// @brief GPU 完了済みの枠に線を転送して、一つの Line List を描く
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto *camera = m_graph->camera(0);
        if (!camera)
        {
            return Result<void>::success();
        }
        const auto &lines = m_graph->scene->active->views.debugLines;
        if (lines.empty())
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native || a_context.frame_index() >= m_uploads.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneDebug.lines_context"});
        }
        auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                                                  float(a_context.width()) / float(a_context.height()),
                                                  camera->nearClip, camera->farClip);
        if (!projection.has_value())
        {
            return Result<void>::failure(*projection.try_error());
        }
        const auto viewProjection = camera->view * *projection.try_value();
        auto &upload = m_uploads[a_context.frame_index()];
        if (!upload)
        {
            auto created = dx12::DX12GpuResource::create_buffer(
                *m_graph->scene->resources->device.device(),
                {k_maxSceneDebugLines * sizeof(SceneDebugLine), GpuMemoryUsage::Upload}, L"CueEngine Scene Debug Lines");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            upload = created.take_value();
        }
        auto written = upload->write(0, std::as_bytes(std::span{lines}));
        if (!written.has_value())
        {
            return written;
        }
        auto bound = bind_debug_depth(a_context, m_pipeline, m_color, m_depth);
        if (!bound.has_value())
        {
            return bound;
        }
        return native->record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            a_list.SetGraphicsRoot32BitConstants(0, 16, &viewProjection.values[0][0], 0);
            a_list.SetGraphicsRootShaderResourceView(1, upload->resource()->GetGPUVirtualAddress());
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
            a_list.DrawInstanced(static_cast<UINT>(lines.size() * 2), 1, 0, 0);
            return Result<void>::success();
        });
    }

  private:
    std::shared_ptr<MeshGraph> m_graph;
    std::array<std::unique_ptr<dx12::DX12GpuResource>, k_maxFrames> m_uploads;
    FrameGraphResourceHandle m_color;
    FrameGraphResourceHandle m_depth;
    PipelineStateHandle m_pipeline;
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
            registered.lods = std::move(mesh.lods);
            registered.lodPrepared = update.isLodOnly;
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
                                               update.isLodOnly, {}, m_state->uploadBudget);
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
            mesh.lods = std::move(upload.lods);
            mesh.lodPrepared = update.isLodOnly;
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
                a_views.frustumCulling != SceneFrustumCulling::CpuSection)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.frustum_culling"});
            }
            if ((a_views.indirectBuild != SceneIndirectBuild::Gpu && a_views.indirectBuild != SceneIndirectBuild::Cpu) ||
                (a_views.lightingMode != SceneLightingMode::Forward &&
                 a_views.lightingMode != SceneLightingMode::ClusteredForward) ||
                !std::isfinite(a_views.lodBias))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.render_settings"});
            }
            if (a_views.debugLines.size() > k_maxSceneDebugLines ||
                (a_views.outlinedObject && *a_views.outlinedObject >= a_snapshot.objects.size()))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_size"});
            }
            if (a_snapshot.gameUi.size() > k_maxGameUiWidgets ||
                !std::ranges::all_of(a_snapshot.gameUi, [](const GameUiWidget &a_widget)
                {
                    return a_widget.kind <= GameUiKind::Bar && valid_game_ui_rect(a_widget.rect) &&
                           a_widget.fraction >= 0.0f && a_widget.fraction <= 1.0f &&
                           a_widget.text.size() <= k_maxGameUiTextBytes;
                }))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.game_ui"});
            }
            if (a_snapshot.pointLights.size() > k_maxRenderPointLights ||
                a_snapshot.directionalLights.size() > k_maxRenderDirectionalLights ||
                !std::ranges::all_of(a_snapshot.directionalLights, is_valid_render_directional_light) ||
                (a_snapshot.ambientLight &&
                 !valid_light_color(a_snapshot.ambientLight->color, a_snapshot.ambientLight->intensity)) ||
                !std::ranges::all_of(a_snapshot.pointLights, [](const RenderPointLight &a_light)
                {
                    return math::is_finite(a_light.position) && std::isfinite(a_light.range) && a_light.range > 0.0f &&
                           valid_light_color(a_light.color, a_light.intensity);
                }))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.lights"});
            }
            for (const auto &line : a_views.debugLines)
            {
                if (!math::is_finite(line.start) || !math::is_finite(line.end) || !math::is_finite(line.color))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_line"});
                }
            }
            const auto validateMaterial = [&](const RenderObjectData &a_object, const SceneMeshSection *a_section)
            {
                const auto material = resolve_material(a_object, a_section);
                if (material && !m_state->materials->ids.contains(*material))
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.material_id:" + std::string(*material)});
                }
                return Result<void>::success();
            };
            std::uint32_t drawCount = 0;
            // View ごとに LOD が異なると、一つの区画から二つの描画 Group が作られる
            const auto maxDraws = a_views.lod && a_views.isPrimaryVisible && a_views.isSecondaryVisible
                ? k_maxDraws / 2u : k_maxDraws;
            for (const auto &object : a_snapshot.objects)
            {
                if (!math::is_finite(object.world) ||
                    (object.baseColorOverride && !std::ranges::all_of(*object.baseColorOverride, [](float a_value)
                        { return 0.0f <= a_value && a_value <= 1.0f; })))
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.object"});
                std::span<const SceneMeshSection> sections;
                bool hasMesh = m_state->cube.is_valid();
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
                if (sectionCount > maxDraws - drawCount)
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.draw_capacity"});
                }
                drawCount += static_cast<std::uint32_t>(sectionCount);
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
                a_frame, SceneRendererState::PublishedFrame{a_frame, drawCount, std::move(a_snapshot), std::move(a_views),
                                                            m_state->meshAssets, m_state->materials});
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
        try
        {
            auto graph = std::make_shared<MeshGraph>();
            graph->scene = m_state;
            graph->options = a_options;
            auto added = a_graph.add_pass(std::make_unique<MeshUploadPass>(graph));
            if (!added.has_value())
                return added;
            for (std::size_t view = 0; view < graph->view_count(); ++view)
            {
                for (const auto &stage : k_computeStages)
                {
                    added = a_graph.add_pass(std::make_unique<MeshComputePass>(graph, stage, view));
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
                return a_graph.add_pass(std::make_unique<SceneDebugLinesPass>(graph));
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
        if (m_state->cube.is_valid())
        {
            auto retired = m_state->meshes->retire(m_state->cube);
            if (!retired.has_value())
                return retired;
            m_state->cube = {};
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
                if (geometry.lodPrepared || !hasLargeRange)
                {
                    continue;
                }
                if (!update.meshes.meshes)
                {
                    update.meshes.meshes = std::make_shared<sceneMeshSet>(*meshes);
                }
                auto replacement = std::make_shared<RegisteredMesh>(*m_state->meshes, geometry.source, entry.sections);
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
                     source = mesh.source, ranges = a_update.isLodOnly ? mesh.ranges : std::vector<MeshIndexRange>{},
                     withLod = a_update.isLodOnly, budget = m_state->uploadBudget](std::stop_token a_stop)
                    {
                        return prepare_scene_mesh(*device.Get(), *source, ranges, withLod, a_stop, budget);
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
            auto created = prepare_meshes(*m_state->meshes, *meshes, *a_meshes);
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
        auto state = std::make_shared<SceneRendererState>(a_textureBudgetBytes, useExtendedTextureTable,
                                                          a_mode != SceneRendererMode::Product);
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
            auto uploaded = state->meshes->upload(*cubeMesh);
            if (!uploaded.has_value())
                return RendererResult::failure(*uploaded.try_error());
            state->cube = uploaded.take_value();
            auto ready = state->meshes->wait_ready(state->cube);
            if (!ready.has_value())
                return RendererResult::failure(*ready.try_error());
        }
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
