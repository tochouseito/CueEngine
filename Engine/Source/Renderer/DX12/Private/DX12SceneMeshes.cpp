#include "DX12SceneMeshes.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <ranges>
#include <utility>

#include <Assets/AssetId.h>
#include <Assets/BuiltinMesh.h>
#include <Foundation/Uuid.h>
#include <Math/VectorOperations.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12::scene_mesh
{
namespace
{
constexpr std::string_view k_defaultSlotId = "default";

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
} // namespace

void SkinBounds::include(math::double3 a_point) noexcept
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

void SkinBounds::extend(const SkinBounds &a_bounds, const math::float4x4 &a_deform) noexcept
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
        { return x * matrix[0][a_axis] + y * matrix[1][a_axis] + z * matrix[2][a_axis] + matrix[3][a_axis]; };
        include({coordinate(0), coordinate(1), coordinate(2)});
    }
}

[[nodiscard]] MeshSphere SkinBounds::sphere() const noexcept
{
    auto result = make_mesh_sphere(std::array{lower, upper});
    result.radius += 32.0 * std::numeric_limits<float>::epsilon() * (1.0 + result.radius + math::length(result.center));
    return result;
}

RegisteredMesh::RegisteredMesh(IMeshPool &a_pool, std::shared_ptr<const MeshData> a_source,
                               std::span<const SceneMeshSection> a_sections, std::span<const ModelLodLevel> a_levels)
    : pool(a_pool), source(std::move(a_source)), lodLevels(a_levels.begin(), a_levels.end())
{
    ranges.reserve(a_sections.size());
    for (const auto &section : a_sections)
    {
        ranges.push_back({section.firstIndex, section.indexCount});
    }
}

RegisteredMesh::~RegisteredMesh()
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

[[nodiscard]] std::span<const dx12::SceneOccluderTriangle> RegisteredMesh::occluder_triangles() const
{
    if (!occluders)
    {
        occluders = dx12::select_scene_occluders(*source);
    }
    return *occluders;
}

void RegisteredMesh::apply_prepared(PreparedSceneMesh &&a_prepared, bool a_isLodOnly)
{
    bounds = a_prepared.bounds;
    billboardRadius = a_prepared.billboardRadius;
    lods = std::move(a_prepared.lods);
    skin = std::move(a_prepared.skin);
    if (!a_isLodOnly)
    {
        meshletBounds = std::move(a_prepared.meshletBounds);
        meshlets = std::move(a_prepared.meshlets);
    }
    lodPrepared = a_isLodOnly || !lodLevels.empty();
}

[[nodiscard]] MeshSphere billboard_bounds(const SceneMeshEntry &a_mesh,
                                          std::optional<std::uint32_t> a_modelMeshIndex) noexcept
{
    if (a_modelMeshIndex)
    {
        return a_mesh.modelMeshBounds[*a_modelMeshIndex];
    }
    return {a_mesh.geometry->bounds.center, a_mesh.geometry->billboardRadius};
}

[[nodiscard]] float last_billboard_distance(const SceneMeshEntry &a_mesh, const SceneRenderViews &a_views) noexcept
{
    const auto &levels = a_mesh.geometry->lodLevels;
    return a_views.useAuthoredLods && !levels.empty() ? levels.back().switchDistanceMeters : 0.0f;
}

[[nodiscard]] MeshIndexRange section_index_range(std::span<const SceneMeshSection> a_sections) noexcept
{
    const auto first = a_sections.front().firstIndex;
    const auto &last = a_sections.back();
    return {first, last.firstIndex - first + last.indexCount};
}

/// @brief Index 範囲が実際に参照する頂点だけから、共有頂点列の局所 Bounds を作る
[[nodiscard]] static MeshSphere build_index_bounds(const MeshData &a_mesh, MeshIndexRange a_range) noexcept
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
[[nodiscard]] static bool valid_model_meshes(std::span<const SceneModelMeshRange> a_meshes, std::size_t a_sectionCount,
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
[[nodiscard]] static bool same_section_ranges(std::span<const SceneMeshSection> a_left,
                                              std::span<const SceneMeshSection> a_right)
{
    return std::ranges::equal(a_left, a_right, [](const auto &a_lhs, const auto &a_rhs)
                              { return a_lhs.firstIndex == a_rhs.firstIndex && a_lhs.indexCount == a_rhs.indexCount; });
}

/// @brief Asset を読み直しても同じ値なら、現在の GPU Upload と Page を再利用できる
static bool is_same_geometry(const MeshData &a_left, const MeshData &a_right)
{
    return &a_left == &a_right || (a_left.skin() == a_right.skin() && a_left.index_format() == a_right.index_format() &&
                                   std::ranges::equal(a_left.positions(), a_right.positions()) &&
                                   std::ranges::equal(a_left.normals(), a_right.normals()) &&
                                   std::ranges::equal(a_left.uv0(), a_right.uv0()) &&
                                   std::ranges::equal(a_left.indices16(), a_right.indices16()) &&
                                   std::ranges::equal(a_left.indices32(), a_right.indices32()));
}

[[nodiscard]] bool has_geometry(const MeshData &a_mesh) noexcept
{
    return !a_mesh.positions().empty() && !a_mesh.normals().empty() && !a_mesh.uv0().empty() &&
           a_mesh.index_count() != 0;
}

/// @brief 全 Index を重複なく使う場合にだけ、通常描画と選択 Mask が同じ Geometry を使用できる
[[nodiscard]] static bool valid_sections(std::span<const SceneMeshSection> a_sections,
                                         std::uint32_t a_indexCount) noexcept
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

[[nodiscard]] std::optional<std::string_view> resolve_material(const RenderObjectData &a_object,
                                                               const SceneMeshSection *a_section) noexcept
{
    const std::string_view slotId = a_section ? std::string_view(a_section->materialSlotId) : k_defaultSlotId;
    const auto override = std::ranges::find_if(a_object.materialSlotOverrides, [slotId](const auto &a_override)
                                               { return a_override.slotId == slotId; });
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
            if (!is_valid_mesh_asset_id(asset.assetId) || asset.assetId == k_cubeMeshId || !asset.mesh ||
                !has_geometry(*asset.mesh) || !valid_sections(asset.sections, asset.mesh->index_count()) ||
                !valid_model_meshes(asset.modelMeshes, asset.sections.size(), asset.mesh->positions().size()) ||
                !is_valid_model_lod_levels(asset.lodLevels) || !update.meshes->try_emplace(asset.assetId).second)
            {
                return R::failure({ErrorCategory::InvalidArgument, "SceneRenderer.mesh_definition:" + asset.assetId});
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
                registration.modelMeshBounds.push_back(
                    modelMesh.sectionCount == 1
                        ? registration.sectionBounds[modelMesh.firstSection]
                        : build_index_bounds(*asset.mesh, section_index_range(sections.subspan(
                                                              modelMesh.firstSection, modelMesh.sectionCount))));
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
[[nodiscard]] static std::shared_ptr<const MeshletBounds> prepare_meshlet_bounds(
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

/// @brief 静止頂点と同じ並びの重みを一度だけ GPU から読めるようにする
[[nodiscard]] static Result<SceneSkin> prepare_scene_skin(ID3D12Device &a_device, const MeshData &a_mesh)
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
    auto buffer = dx12::DX12GpuResource::create_buffer(a_device, {bytes.size(), GpuMemoryUsage::Upload},
                                                       L"CueEngine Scene Skin Influences");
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
static void release_packed_scene_mesh(PackedMeshLods &a_lod, dx12::DX12PreparedMeshUpload &a_upload) noexcept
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
[[nodiscard]] static Result<std::shared_ptr<const SceneMeshlets>> prepare_scene_meshlets(
    ID3D12Device &a_device, const MeshData &a_mesh, std::span<const MeshIndexRange> a_ranges, PackedMeshLods &a_lod,
    std::span<const std::uint32_t> a_sharedLodIndices, dx12::DX12PreparedMeshUpload &a_upload, std::stop_token a_stop,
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
        auto built =
            build_meshlet_geometry(a_lod.packedMesh ? *a_lod.packedMesh : a_mesh, a_ranges, a_stop, a_sharedLodIndices);
        release_packed_scene_mesh(a_lod, a_upload);
        if (!built.has_value())
        {
            return R::failure(*built.try_error());
        }
        auto geometry = built.take_value();
        const std::array payloads = {
            std::as_bytes(std::span{geometry.meshlets}), std::as_bytes(std::span{geometry.vertexIndices}),
            std::as_bytes(std::span{geometry.triangles}), std::as_bytes(std::span{geometry.bounds}),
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
        auto staging = dx12::DX12GpuResource::create_buffer(a_device, {bytes, GpuMemoryUsage::Upload},
                                                            L"CueEngine Scene Meshlet Upload");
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
[[nodiscard]] static bool exceeds_mesh_upload_limit(const Error &a_error) noexcept
{
    return a_error.operation == "SceneRenderer.upload_budget" || a_error.operation == "DX12MeshPool.upload.mesh" ||
           a_error.operation == "DX12MeshPool.upload.lod_indices";
}

[[nodiscard]] Result<PreparedSceneMesh> prepare_scene_mesh(ID3D12Device &a_device, const MeshData &a_mesh,
                                                           std::span<const MeshIndexRange> a_ranges, bool a_includeLod,
                                                           bool a_includeMeshlets, std::stop_token a_stop,
                                                           const std::shared_ptr<dx12::SceneUploadBudget> &a_budget,
                                                           std::span<const ModelLodLevel> a_levels)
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
    auto upload = dx12::prepare_mesh_upload(a_device, lod.packedMesh ? *lod.packedMesh : a_mesh, a_stop, a_budget,
                                            a_mesh.index_count());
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

Result<std::shared_ptr<const sceneMeshSet>> prepare_meshes(dx12::DX12MeshPool &a_pool, const sceneMeshSet &a_current,
                                                           std::span<const SceneMeshDesc> a_meshes,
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
        mesh->apply_prepared(std::move(preparedMesh), false);
    }
    if (!update.uploads.empty())
    {
        a_pool.publish_upload_pages();
    }
    return R::success(std::move(update.meshes));
}
} // namespace cue::dx12::scene_mesh
