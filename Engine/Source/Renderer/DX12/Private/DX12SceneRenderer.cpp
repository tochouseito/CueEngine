#include <SceneRender/SceneRenderer.h>

#include "DX12SceneMaterials.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetId.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/ResourceManager.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RenderDevice.h>
#include <Math/Projection.h>
#include <Math/VectorOperations.h>
#include <Platform/Diagnostics.h>
#include <RHI/MeshPool.h>

namespace cue
{
namespace
{
constexpr std::uint32_t k_maxDraws = 4096;
constexpr std::size_t k_maxFrames = 64;
constexpr std::uint32_t k_depthBins = 8;
constexpr std::uint32_t k_computeGroupSize = 64;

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
static_assert(sizeof(Candidate) == 28 && offsetof(Candidate, baseColorOverride) == 12);
static_assert(sizeof(MeshRange) == 12 && sizeof(Page) == 12 && sizeof(Batch) == 12);
static_assert(sizeof(IndirectDraw) == 24 && offsetof(IndirectDraw, arguments) == 4);
static_assert(sizeof(SceneDebugLine) == 40 && offsetof(SceneDebugLine, color) == 24);

/// @brief Project Mesh の Pool Handle を複数の公開世代で共有する
/// Backend が Pool を所有し、記録済み GPU Frame の Lease は退役後も転送・描画完了まで有効
struct RegisteredMesh final
{
    /// @brief 同じ Geometry を再登録した場合の比較に CPU 正本を保持する
    RegisteredMesh(IMeshPool &a_pool, std::shared_ptr<const MeshData> a_source)
        : pool(a_pool), source(std::move(a_source))
    {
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

    IMeshPool &pool;
    std::shared_ptr<const MeshData> source;
    MeshHandle handle;
};

using sceneMeshSet = std::map<std::string, std::shared_ptr<const RegisteredMesh>, std::less<>>;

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

/// @brief 全 Project Mesh を検証し、Copy Fence 完了済みの次世代を部分公開せずに作る
Result<std::shared_ptr<const sceneMeshSet>>
prepare_meshes(IMeshPool &a_pool, const sceneMeshSet &a_current, std::span<const SceneMeshDesc> a_meshes)
{
    using MeshSetResult = Result<std::shared_ptr<const sceneMeshSet>>;
    try
    {
        auto next = std::make_shared<sceneMeshSet>();
        for (const auto &asset : a_meshes)
        {
            // 組み込み Cube は Project Mesh と独立して保持する。描画は全頂点 Stream を必要とする
            if (!is_valid_uuid_text(asset.assetId) || !asset.mesh || !has_geometry(*asset.mesh) ||
                !next->try_emplace(asset.assetId).second)
                return MeshSetResult::failure(
                    {ErrorCategory::InvalidArgument, "SceneRenderer.mesh_definition:" + asset.assetId});
        }
        for (const auto &asset : a_meshes)
        {
            auto &registration = next->at(asset.assetId);
            const auto previous = a_current.find(asset.assetId);
            if (previous != a_current.end() && is_same_geometry(*previous->second->source, *asset.mesh))
            {
                registration = previous->second;
                continue;
            }
            auto uploaded = std::make_shared<RegisteredMesh>(a_pool, asset.mesh);
            auto handle = a_pool.upload(*asset.mesh);
            if (!handle.has_value())
                return MeshSetResult::failure(*handle.try_error());
            uploaded->handle = handle.take_value();
            auto ready = a_pool.wait_ready(uploaded->handle);
            if (!ready.has_value())
                return MeshSetResult::failure(*ready.try_error());
            registration = std::move(uploaded);
        }
        return MeshSetResult::success(std::move(next));
    }
    catch (const std::bad_alloc &)
    {
        return MeshSetResult::failure({ErrorCategory::PlatformFailure, "SceneRenderer.mesh_allocation"});
    }
}

struct SceneRendererState final
{
    /// @brief Renderer の生成時に Texture の現行世代の常駐予算を固定する
    explicit SceneRendererState(std::uint64_t a_textureBudgetBytes) : texturePool(a_textureBudgetBytes)
    {
    }

    /// @brief 公開時点の Mesh と Material の世代を Scene の値と一緒に固定する
    struct PublishedFrame final
    {
        SceneRenderSnapshot snapshot;
        SceneRenderViews views;
        std::shared_ptr<const sceneMeshSet> meshAssets;
        std::shared_ptr<const dx12::SceneMaterialSet> materials;
    };

    std::mutex mutex;
    IMeshPool *meshes = nullptr;
    dx12::DX12Backend *backend = nullptr;
    const dx12::DX12ResourceContext *resources = nullptr;
    MeshHandle cube;
    std::shared_ptr<const sceneMeshSet> meshAssets;
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    dx12::DX12TexturePool texturePool;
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
    {"Scene.Transforms", {k_maxDraws * sizeof(matrixRecord)}},
    {"Scene.Candidates", {k_maxDraws * sizeof(Candidate)}},
    {"Scene.MeshRanges", {k_maxDraws * sizeof(MeshRange)}},
    {"Scene.Pages", {k_maxDraws * sizeof(Page)}},
    {"Scene.Batches", {k_maxDraws * k_depthBins * sizeof(Batch), GpuMemoryUsage::Default, true}},
    {"Scene.Instances", {k_maxDraws * sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
    {"Scene.IndirectArguments", {k_maxDraws * sizeof(IndirectDraw), GpuMemoryUsage::Default, true}},
    {"Scene.IndirectCounts", {k_maxDraws * sizeof(std::uint32_t), GpuMemoryUsage::Default, true}},
}};
constexpr std::size_t k_viewCount = 2;
constexpr std::array k_sharedUploadBuffers = {Candidates, MeshRanges, Pages};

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
};

/// @brief GPU 枠の完了まで Upload と Page の借用を保持する
struct MeshFrame final
{
    std::unique_ptr<dx12::DX12GpuResource> upload;
    std::vector<meshLease> meshes;
    std::vector<DrawPage> pages;
    std::shared_ptr<const dx12::SceneMaterialSet> materials;
    std::optional<SelectedMesh> selected;
    std::uint32_t candidateCount = 0;
    std::uint32_t groupCount = 0;
};

/// @brief 描画 Pass 群が同じ Graph の資源と記録中の GPU 枠を参照する
struct MeshGraph final
{
    std::shared_ptr<SceneRendererState> scene;
    std::array<std::array<FrameGraphResourceHandle, BufferCount>, k_viewCount> buffers{};
    std::array<MeshFrame, k_maxFrames> frames{};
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
                if (view != 0 && index >= Candidates && index <= Pages)
                {
                    m_graph->buffers[view][index] = m_graph->buffers[0][index];
                    continue;
                }
                const auto &spec = k_buffers[index];
                const auto name = view == 0 ? std::string(spec.name) : std::string("Secondary.") + spec.name;
                // Root SRV / UAV は GPU アドレスしか渡さないため、別 View の Buffer と同じ領域を共有しない
                auto created = a_builder.create_transient_buffer(name, spec.desc, !m_graph->options.hasSecondaryView);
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
            auto used = a_builder.use(m_graph->buffers[view][Transforms], FrameGraphAccess::Write,
                                      FrameGraphResourceState::CopyDestination);
            if (!used.has_value())
            {
                return used;
            }
        }
        return Result<void>::success();
    }

    /// @brief Snapshot の所有値から Mesh と Page を解決し、候補の参照を GPU へ公開する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        if (!native || a_context.frame_index() >= m_graph->frames.size())
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.context"});
        auto &frame = m_graph->frames[a_context.frame_index()];
        // Graph が同じ GPU 枠の Fence を待った後なので、前回の Page を返せる
        frame.meshes.clear();
        frame.pages.clear();
        frame.materials.reset();
        frame.selected.reset();
        frame.candidateCount = 0;
        frame.groupCount = 0;
        const auto &scene = *m_graph->scene;
        if (!scene.active || scene.active->snapshot.objects.empty())
            return Result<void>::success();
        const auto &snapshot = scene.active->snapshot;
        const auto &meshAssets = *scene.active->meshAssets;
        // 同じ候補と Page を共有し、Camera に依存する行列だけを可視 View ごとに準備する
        std::array<const RenderCameraData *, k_viewCount> cameras{};
        std::array<math::float4x4, k_viewCount> projections{};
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
            }
        }
        if (std::ranges::none_of(cameras, [](const auto *a_camera) { return a_camera != nullptr; }))
        {
            return Result<void>::success();
        }
        frame.materials = scene.active->materials;
        if (!frame.materials)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Scene.Upload.materials"});
        }

        std::map<std::string_view, std::optional<std::uint32_t>> resolved;
        // Mesh と Material の存在する組だけを密に並べ、最大数の積で Batch を確保しない
        struct DrawGroup final
        {
            std::uint32_t meshLeaseIndex;
            std::uint32_t candidateCount = 0;
        };
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> groupIndices;
        std::vector<DrawGroup> groups;
        std::vector<Candidate> candidates;
        std::array<std::vector<matrixRecord>, k_viewCount> transforms;
        candidates.reserve(snapshot.objects.size());
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (cameras[view])
            {
                transforms[view].reserve(snapshot.objects.size());
            }
        }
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
                    handle = asset->second->handle;
                }
                auto acquired = acquire_ready(*scene.meshes, handle);
                if (!acquired.has_value())
                    return Result<void>::failure(*acquired.try_error());
                auto lease = acquired.take_value();
                if (lease)
                {
                    entry->second = static_cast<std::uint32_t>(frame.meshes.size());
                    frame.meshes.push_back(std::move(lease));
                }
            }
            if (!entry->second)
                continue;
            const auto meshIndex = *entry->second;
            const auto materialId = object.materialId ? frame.materials->ids.at(*object.materialId) : 0u;
            const auto [group, newGroup] = groupIndices.try_emplace(
                std::pair{meshIndex, materialId}, static_cast<std::uint32_t>(groups.size()));
            if (newGroup)
                groups.push_back({meshIndex});
            ++groups[group->second].candidateCount;
            for (std::size_t view = 0; view < m_graph->view_count(); ++view)
            {
                if (!cameras[view])
                {
                    continue;
                }
                const auto wvp = object.world * cameras[view]->view * projections[view];
                if (!math::is_finite(wvp))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.Upload.transform"});
                }
                matrixRecord packed{};
                for (std::size_t row = 0; row < 4; ++row)
                {
                    for (std::size_t column = 0; column < 4; ++column)
                    {
                        packed[row * 4 + column] = wvp.values[row][column];
                    }
                }
                transforms[view].push_back(packed);
                if (view == 0 && m_graph->options.enablePrimaryDebug && scene.active->views.outlinedObject == objectIndex)
                {
                    frame.selected = SelectedMesh{meshIndex, packed};
                }
            }
            candidates.push_back({static_cast<std::uint32_t>(candidates.size()), group->second, materialId,
                                  object.baseColorOverride.value_or(k_noBaseColorOverride)});
        }
        if (candidates.empty())
            return Result<void>::success();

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
            meshRanges.push_back({range.indexCount, range.firstIndex, range.baseVertex});
        }
        pages.reserve(frame.pages.size());
        for (const auto &page : frame.pages)
            pages.push_back(page.gpu);
        for (auto &candidate : candidates)
            candidate.groupIndex = remap[candidate.groupIndex];

        const std::array payloads = {std::as_bytes(std::span<const Candidate>{candidates}),
                                     std::as_bytes(std::span<const MeshRange>{meshRanges}),
                                     std::as_bytes(std::span<const Page>{pages})};
        if (!frame.upload)
        {
            std::uint64_t capacity = m_graph->view_count() * k_buffers[Transforms].desc.byteSize;
            for (const auto buffer : k_sharedUploadBuffers)
                capacity += k_buffers[buffer].desc.byteSize;
            auto created = dx12::DX12GpuResource::create_buffer(
                *scene.resources->device.device(), {capacity, GpuMemoryUsage::Upload}, L"CueEngine Scene Upload");
            if (!created.has_value())
                return Result<void>::failure(*created.try_error());
            frame.upload = created.take_value();
        }
        std::uint64_t offset = 0;
        const auto upload = [&](FrameGraphResourceHandle a_target, std::span<const std::byte> a_payload)
        {
            auto written = frame.upload->write(offset, a_payload);
            if (!written.has_value())
                return written;
            auto copied = native->copy_upload_buffer(*frame.upload, a_target, a_payload.size(), offset);
            offset += a_payload.size();
            return copied;
        };
        for (std::size_t index = 0; index < payloads.size(); ++index)
        {
            auto copied = upload(m_graph->buffers[0][k_sharedUploadBuffers[index]], payloads[index]);
            if (!copied.has_value())
            {
                return copied;
            }
        }
        for (std::size_t view = 0; view < m_graph->view_count(); ++view)
        {
            if (!transforms[view].empty())
            {
                auto copied = upload(m_graph->buffers[view][Transforms],
                                     std::as_bytes(std::span<const matrixRecord>{transforms[view]}));
                if (!copied.has_value())
                {
                    return copied;
                }
            }
        }
        frame.candidateCount = static_cast<std::uint32_t>(candidates.size());
        frame.groupCount = static_cast<std::uint32_t>(groups.size());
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
        }
        return Result<void>::success();
    }

    /// @brief 実データ件数だけ Dispatch し、空 Frame の GPU 作業を省く
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &frame = m_graph->frames[a_context.frame_index()];
        if (frame.candidateCount == 0 || !m_graph->camera(m_view))
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_compute_pipeline(m_pipeline);
        if (!pipeline.has_value())
            return pipeline;
        const auto pageCount = static_cast<std::uint32_t>(frame.pages.size());
        const std::array counts = {frame.candidateCount, frame.groupCount, pageCount};
        auto constants = a_context.set_root_constants(0, counts);
        if (!constants.has_value())
            return constants;
        for (std::uint32_t index = 0; index < m_stage.bindings.size(); ++index)
        {
            const auto &binding = m_stage.bindings[index];
            const auto handle = m_graph->buffers[m_view][binding.buffer];
            auto bound = binding.type == RootParameterType::UnorderedAccess
                             ? a_context.bind_buffer_uav(handle, index + 1)
                             : a_context.bind_buffer_srv(handle, index + 1);
            if (!bound.has_value())
                return bound;
        }
        std::uint32_t workCount = frame.candidateCount;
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

        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 0, 0, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 0},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Vertex, 2},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 4, 0, dx12::k_sceneTextureCount}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto rootResult = a_builder.create_root_signature(std::move(root));
        if (!rootResult.has_value())
            return Result<void>::failure(*rootResult.try_error());
        auto vertex =
            a_builder.create_shader_blob({"MeshPass.VS", "Hlsl/StaticMesh.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
            return Result<void>::failure(*vertex.try_error());
        auto pixel =
            a_builder.create_shader_blob({"MeshPass.PS", "Hlsl/StaticMesh.hlsl", "ps_main", ShaderStage::Pixel});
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
        const std::array uses = {
            FrameGraphUse{m_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget},
            FrameGraphUse{m_depth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite},
            FrameGraphUse{buffers[Transforms], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
            FrameGraphUse{buffers[Candidates], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
            FrameGraphUse{buffers[Instances], FrameGraphAccess::Read,
                          FrameGraphResourceState::NonPixelShaderRead},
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
        if (!clear.has_value() || frame.candidateCount == 0 || !m_graph->camera(m_view))
            return clear;
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
            return viewport;
        const auto &buffers = m_graph->buffers[m_view];
        const std::array srvs = {buffers[Transforms], buffers[Candidates], buffers[Instances]};
        for (std::uint32_t index = 0; index < srvs.size(); ++index)
        {
            auto bound = a_context.bind_buffer_srv(srvs[index], index + 1);
            if (!bound.has_value())
                return bound;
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

    /// @brief 通常描画で用意した選択 Mesh の範囲を一回だけ描画する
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
            a_list.DrawIndexedInstanced(range.indexCount, 1, range.firstIndex, range.baseVertex, 0);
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
    /// @brief 旧世代を描画に残し、新しい Texture と Material を Copy Queue へ提出する
    Result<void> begin_material_update(std::span<const SceneMaterialDesc> a_materials) override
    {
        using R = Result<void>;
        std::shared_ptr<const dx12::SceneMaterialSet> current;
        {
            const std::lock_guard lock(m_state->mutex);
            if (m_state->isStopped || m_state->materialUpdate)
                return R::failure({ErrorCategory::InvalidState, "SceneRenderer.begin_material_update"});
            current = m_state->materials;
        }

        // Owner Thread が一件ずつ提出し、Render Thread の旧世代の借用とは交差できる
        dx12::SceneAssetTransferCounts transfers;
        auto submitted = dx12::submit_scene_materials(*m_state->backend, m_state->texturePool, current, a_materials,
                                                      transfers, false);
        const std::lock_guard lock(m_state->mutex);
        m_state->assetTransfers.textures += transfers.textures;
        m_state->assetTransfers.materialBuffers += transfers.materialBuffers;
        if (!submitted.has_value())
            return R::failure(std::move(*submitted.try_error()));
        m_state->materialUpdate.emplace(submitted.take_value());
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
        }
        // 古い Heap と Texture は、すでに公開・記録した Frame 側の所有参照が維持する
        update.release_staging();
        m_state->texturePool.publish(update.materials->textures);
        m_state->materials = std::move(update.materials);
        m_state->materialUpdate.reset();
        return R::success(true);
    }
    /// @brief 検証用に、Copy Queue へ提出済みの転送回数を返す
    [[nodiscard]] dx12::SceneAssetTransferCounts asset_transfer_counts() const
    {
        const std::lock_guard lock(m_state->mutex);
        return m_state->assetTransfers;
    }
    /// @brief 非消費 Frame の容量と値を検証して公開する
    Result<void> publish_frame(std::uint64_t a_frame, SceneRenderSnapshot a_snapshot, SceneRenderViews a_views) override
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped || !m_state->materials || !m_state->meshAssets || m_state->pending.size() >= k_maxFrames ||
            (m_state->lastPublished && a_frame <= *m_state->lastPublished) || a_snapshot.objects.size() > k_maxDraws)
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.publish_frame"});
        try
        {
            if (a_views.debugLines.size() > k_maxSceneDebugLines ||
                (a_views.outlinedObject && *a_views.outlinedObject >= a_snapshot.objects.size()))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_size"});
            }
            for (const auto &line : a_views.debugLines)
            {
                if (!math::is_finite(line.start) || !math::is_finite(line.end) || !math::is_finite(line.color))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.debug_line"});
                }
            }
            for (const auto &object : a_snapshot.objects)
            {
                if (!math::is_finite(object.world) ||
                    (object.baseColorOverride && !std::ranges::all_of(*object.baseColorOverride, [](float a_value)
                        { return 0.0f <= a_value && a_value <= 1.0f; })))
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.object"});
                const bool hasMesh = object.meshId == k_cubeMeshId ? m_state->cube.is_valid()
                                                                  : m_state->meshAssets->contains(object.meshId);
                if (!hasMesh)
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.mesh_id:" + object.meshId});
                if (object.materialId && !m_state->materials->ids.contains(*object.materialId))
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, "SceneRenderer.material_id:" + *object.materialId});
            }
            m_state->pending.emplace(
                a_frame, SceneRendererState::PublishedFrame{std::move(a_snapshot), std::move(a_views),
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
                added = a_graph.add_pass(std::make_unique<MeshPass>(graph, view));
                if (!added.has_value())
                {
                    return added;
                }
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
    /// @brief Owner の準備中も Render は前の世代を借用できる。成功後にだけ一括公開する
    Result<void> replace_assets(std::optional<std::span<const SceneMeshDesc>> a_meshes,
                                std::optional<std::span<const SceneMaterialDesc>> a_materials)
    {
        std::shared_ptr<const sceneMeshSet> meshes;
        std::shared_ptr<const dx12::SceneMaterialSet> materials;
        {
            const std::lock_guard lock(m_state->mutex);
            if (m_state->isStopped || m_state->materialUpdate)
                return Result<void>::failure({ErrorCategory::InvalidState, "SceneRenderer.set_assets"});
            meshes = m_state->meshAssets;
            materials = m_state->materials;
        }
        if (a_meshes && (!a_meshes->empty() || !meshes->empty()))
        {
            auto created = prepare_meshes(*m_state->meshes, *meshes, *a_meshes);
            if (!created.has_value())
                return Result<void>::failure(*created.try_error());
            meshes = created.take_value();
        }
        if (a_materials && (!a_materials->empty() || !materials || !materials->ids.empty()))
        {
            dx12::SceneAssetTransferCounts transfers;
            auto created = dx12::create_scene_materials(*m_state->backend, m_state->texturePool, materials,
                                                        *a_materials, transfers);
            {
                const std::lock_guard lock(m_state->mutex);
                m_state->assetTransfers.textures += transfers.textures;
                m_state->assetTransfers.materialBuffers += transfers.materialBuffers;
            }
            if (!created.has_value())
                return Result<void>::failure(*created.try_error());
            materials = created.take_value();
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
};

/// @brief Cube の取得元に応じて初期登録を行い、共通の GPU 初期化・回収順を保つ
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_renderer(IBackend &a_backend,
                                                                    const MeshData *a_builtinCube,
                                                                     bool a_useDefaultCube,
                                                                     std::uint64_t a_textureBudgetBytes)
{
    using RendererResult = Result<std::unique_ptr<ISceneRenderer>>;
    auto *native = dynamic_cast<dx12::DX12Backend *>(&a_backend);
    if (!native || !native->get_resource_context() || !native->get_mesh_pool() ||
        !native->get_queue_pool() || !native->get_command_pool())
        return RendererResult::failure({ErrorCategory::InvalidArgument, "SceneRenderer.backend"});
    try
    {
        auto state = std::make_shared<SceneRendererState>(a_textureBudgetBytes);
        state->resources = native->get_resource_context();
        state->meshes = native->get_mesh_pool();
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

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, const MeshData *a_builtinCube)
{
    return create_renderer(a_backend, a_builtinCube, false, k_textureDataByteLimit);
}

Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend, const MeshData *a_builtinCube,
                                                              std::uint64_t a_textureBudgetBytes)
{
    return create_renderer(a_backend, a_builtinCube, false, a_textureBudgetBytes);
}
} // namespace cue

namespace cue::dx12
{
SceneAssetTransferCounts scene_asset_transfer_counts(const ISceneRenderer &a_renderer)
{
    const auto *native = dynamic_cast<const SceneRenderer *>(&a_renderer);
    return native ? native->asset_transfer_counts() : SceneAssetTransferCounts{};
}
} // namespace cue::dx12
