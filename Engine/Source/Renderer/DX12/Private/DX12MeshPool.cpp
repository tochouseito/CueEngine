#include <DX12/DX12MeshPool.h>

#include "DX12MeshUpload.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>
#include <Profiler/TransferTrace.h>
#include <RHI/CommandCompletion.h>

namespace cue::dx12
{
namespace
{
struct Range final
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
};

/// @brief 空き範囲から要素数の予約候補を探す。公開成功までは変更しない
std::size_t find_range(const std::vector<Range> &a_ranges, std::uint32_t a_count)
{
    for (std::size_t index = 0; index < a_ranges.size(); ++index)
        if (a_ranges[index].count >= a_count)
        {
            return index;
        }
    return a_ranges.size();
}

/// @brief 転送成功後にだけ予約候補を消費する。追加の Allocation は行わない
void consume_range(std::vector<Range> &a_ranges, std::size_t a_index, std::uint32_t a_count) noexcept
{
    auto &range = a_ranges[a_index];
    range.first += a_count;
    range.count -= a_count;
    if (range.count == 0)
    {
        a_ranges.erase(a_ranges.begin() + a_index);
    }
}

/// @brief 事前に容量確保した空きリストへ戻し、隣接範囲を結合する
void return_range(std::vector<Range> &a_ranges, Range a_range)
{
    a_ranges.push_back(a_range);
    std::sort(a_ranges.begin(), a_ranges.end(),
              [](Range a_left, Range a_right) { return a_left.first < a_right.first; });
    for (std::size_t index = 1; index < a_ranges.size();)
    {
        auto &previous = a_ranges[index - 1];
        if (previous.first + previous.count == a_ranges[index].first)
        {
            previous.count += a_ranges[index].count;
            a_ranges.erase(a_ranges.begin() + index);
        }
        else
        {
            ++index;
        }
    }
}

/// @brief 完了済み Token だけを解放し、Device Lost を未完了として扱わない
Result<void> collect_completions(std::vector<std::shared_ptr<ICommandCompletion>> &a_completions)
{
    for (auto iterator = a_completions.begin(); iterator != a_completions.end();)
    {
        auto status = (*iterator)->completion_status();
        if (!status.has_value())
        {
            return Result<void>::failure(*status.try_error());
        }
        if (*status.try_value())
        {
            iterator = a_completions.erase(iterator);
        }
        else
        {
            ++iterator;
        }
    }
    return Result<void>::success();
}

/// @brief Pool ID はプロセス内で再利用せず、枯渇時は 0 を返す
std::uint64_t issue_pool_id() noexcept
{
    static std::atomic<std::uint64_t> next{1};
    auto value = next.load(std::memory_order_relaxed);
    while (value != (std::numeric_limits<std::uint64_t>::max)())
        if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
        {
            return value;
        }
    return 0;
}

/// @brief Math の Memory Layout に依存せず、頂点属性を float32 の連続成分へ変換する
template <class V> std::vector<float> pack_vertices(std::span<const V> a_values)
{
    std::vector<float> packed;
    packed.reserve(a_values.size() * V::k_dimension);
    for (const auto &value : a_values)
        for (std::size_t component = 0; component < V::k_dimension; ++component)
        {
            packed.push_back(value[component]);
        }
    return packed;
}
} // namespace

Result<DX12PreparedMeshUpload> prepare_mesh_upload(ID3D12Device &a_device, const MeshUploadView &a_mesh,
    std::stop_token a_stop, const std::shared_ptr<SceneUploadBudget> &a_budget,
    std::uint32_t a_baseIndexCount, std::span<const std::uint32_t> a_lodIndices)
{
    using R = Result<DX12PreparedMeshUpload>;
    // 移動元 MeshData の誤利用と Native View の表現上限を準備前に拒否する
    if (a_mesh.positions().empty() || a_mesh.index_count() == 0 ||
        a_mesh.positions().size() > (std::numeric_limits<std::uint32_t>::max)() / 12)
    {
        return R::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.upload.mesh"});
    }
    const auto cancelled = []()
    {
        return R::failure({ErrorCategory::InvalidState, "DX12MeshPool.upload.cancelled"});
    };
    try
    {
        if (a_stop.stop_requested())
        {
            return cancelled();
        }
        const auto format = a_mesh.index_format();
        const bool usesShortIndices = format == MeshIndexFormat::Uint16;
        const std::uint64_t indexWidth = usesShortIndices ? 2 : 4;
        const auto sourceCount = a_mesh.index_count();
        const auto extraCount = std::uint64_t(a_lodIndices.size());
        const auto indexCount = std::uint64_t(sourceCount) + extraCount;
        const auto baseIndexCount = a_baseIndexCount == 0 ? sourceCount : a_baseIndexCount;
        if (indexCount > (std::numeric_limits<std::uint32_t>::max)() / indexWidth ||
            baseIndexCount > sourceCount || baseIndexCount % 3 != 0 ||
            (baseIndexCount != sourceCount && extraCount != 0) || extraCount % 3 != 0 ||
            std::ranges::any_of(a_lodIndices, [&](auto a_index)
            {
                return a_index >= a_mesh.positions().size() ||
                       (usesShortIndices && a_index > (std::numeric_limits<std::uint16_t>::max)());
            }))
        {
            return R::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.upload.lod_indices"});
        }
        const auto indexBytes = indexCount * indexWidth;
        const auto extraBytes = extraCount * indexWidth;
        const auto vertexBytes = 12ull * a_mesh.positions().size() + 12ull * a_mesh.normals().size() +
                                 8ull * a_mesh.uv0().size();
        const auto uploadBytes = vertexBytes + indexBytes;
        // LOD を詰めた CPU Geometry は Meshlet の生成でも借用するため、この段階では予算を返さない
        const auto retainedBytes = baseIndexCount < sourceCount ? uploadBytes * 2 : uploadBytes;
        auto reservation = SceneUploadReservation::create(a_budget, retainedBytes + vertexBytes +
                                                                     (usesShortIndices ? extraBytes : 0));
        if (!reservation.has_value())
        {
            return R::failure(std::move(*reservation.try_error()));
        }
        DX12PreparedMeshUpload prepared{Microsoft::WRL::ComPtr<ID3D12Device>(&a_device), reservation.take_value(), {},
                                        format, static_cast<std::uint32_t>(a_mesh.positions().size()),
                                        static_cast<std::uint32_t>(indexCount), baseIndexCount};
        {
            const auto positions = pack_vertices(a_mesh.positions());
            if (a_stop.stop_requested())
            {
                return cancelled();
            }
            const auto normals = pack_vertices(a_mesh.normals());
            if (a_stop.stop_requested())
            {
                return cancelled();
            }
            const auto uv = pack_vertices(a_mesh.uv0());
            const std::array<std::span<const std::byte>, 4> source = {
                std::as_bytes(std::span{positions}), std::as_bytes(std::span{normals}), std::as_bytes(std::span{uv}),
                format == MeshIndexFormat::Uint16 ? std::as_bytes(a_mesh.indices16()) : std::as_bytes(a_mesh.indices32())};
            for (std::size_t index = 0; index < source.size(); ++index)
            {
                if (a_stop.stop_requested())
                {
                    return cancelled();
                }
                if (source[index].empty())
                {
                    continue;
                }
                const auto length = source[index].size() + (index == 3 ? extraBytes : 0);
                auto staging = DX12GpuResource::create_buffer(a_device, {length, GpuMemoryUsage::Upload},
                    L"CueEngine Mesh Upload Stream " + std::to_wstring(index));
                if (!staging.has_value())
                {
                    return R::failure(*staging.try_error());
                }
                prepared.staging[index] = staging.take_value();
                auto written = prepared.staging[index]->write(0, source[index]);
                if (!written.has_value())
                {
                    return R::failure(*written.try_error());
                }
                if (index == 3 && extraBytes != 0)
                {
                    // 元の頂点列を共有する LOD は、IB の末尾にだけ Index を続ける
                    std::vector<std::uint16_t> compact;
                    auto bytes = std::as_bytes(a_lodIndices);
                    if (usesShortIndices)
                    {
                        compact.resize(a_lodIndices.size());
                        std::ranges::transform(a_lodIndices, compact.begin(),
                            [](auto a_index) { return static_cast<std::uint16_t>(a_index); });
                        bytes = std::as_bytes(std::span<const std::uint16_t>(compact));
                    }
                    auto appended = prepared.staging[index]->write(source[index].size(), bytes);
                    if (!appended.has_value())
                    {
                        return R::failure(*appended.try_error());
                    }
                }
            }
        }
        prepared.reservation.shrink(retainedBytes);
        return R::success(std::move(prepared));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "DX12MeshPool.upload.allocation"});
    }
}

struct DX12MeshPool::State final
{
    struct Upload final
    {
        SceneUploadReservation reservation;
        std::array<std::unique_ptr<DX12GpuResource>, 4> staging;
        SceneUploadReservation auxiliaryReservation;
        std::unique_ptr<DX12GpuResource> auxiliaryStaging;
        std::shared_ptr<DX12GpuResource> auxiliaryDestination;
        std::shared_ptr<SharedCommandCompletion> completion;
    };
    struct Page final
    {
        std::uint64_t id = 0;
        MeshIndexFormat format = MeshIndexFormat::Uint16;
        bool hasNormals = false;
        bool hasUv = false;
        std::uint32_t vertexCapacity = 0;
        std::uint32_t indexCapacity = 0;
        std::array<std::unique_ptr<DX12GpuResource>, 4> buffers;
        std::vector<Range> freeVertices;
        std::vector<Range> freeIndices;
        std::unique_ptr<Upload> upload;
        std::vector<std::shared_ptr<ICommandCompletion>> reads;
        std::size_t cpuLeases = 0;
        bool isPublished = false;
    };
    struct Slot final
    {
        std::shared_ptr<Page> page;
        Range vertices;
        Range indices;
        MeshDrawRange draw;
        std::shared_ptr<ICommandCompletion> upload;
        std::vector<std::shared_ptr<ICommandCompletion>> reads;
        std::size_t cpuLeases = 0;
        bool isRetired = false;
    };
    struct Record final
    {
        std::uint64_t generation = 1;
        std::shared_ptr<Slot> slot;
    };

    std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    ICommandPool *commands = nullptr;
    IQueuePool *queues = nullptr;
    MeshPoolConfig config;
    std::uint64_t poolId = 0;
    std::uint64_t nextPageId = 1;
    bool isStopped = false;
    std::size_t retiredSlots = 0;
    std::uint64_t reclaimedRanges = 0;
    std::vector<Record> records;
    std::vector<std::shared_ptr<Page>> pages;

    /// @brief 最後の Lease が返った後にも全提出の完了を確認してから Buffer を破棄する
    ~State()
    {
        auto result = wait_gpu();
        if (!result.has_value())
        {
            report_log_error("DX12MeshPool.destroy", *result.try_error(), LogLevel::Error);
        }
    }

    /// @brief 全 Upload / Read Token を待つ。CPU Lease の解放待機は行わない
    Result<void> wait_gpu()
    {
        auto first = Result<void>::success();
        for (const auto &page : pages)
        {
            if (page->upload)
            {
                auto result = page->upload->completion->wait();
                if (!result.has_value() && first.has_value())
                {
                    first = std::move(result);
                }
            }
            for (const auto &read : page->reads)
            {
                auto result = read->wait();
                if (!result.has_value() && first.has_value())
                {
                    first = std::move(result);
                }
            }
        }
        return first;
    }

    /// @brief 所属・世代・退役・停止を検証し、生存中の Slot だけを返す
    std::shared_ptr<Slot> resolve(MeshHandle a_handle) const
    {
        if (isStopped || a_handle.poolId != poolId || a_handle.index >= records.size())
        {
            return {};
        }
        const auto &record = records[a_handle.index];
        return record.generation == a_handle.generation && record.slot && !record.slot->isRetired ? record.slot
                                                                                                  : nullptr;
    }

    /// @brief Page の転送・描画完了を確認し、不要になった一時 Upload を解放する
    Result<void> poll_pages()
    {
        for (const auto &page : pages)
        {
            if (page->upload)
            {
                auto ready = page->upload->completion->completion_status();
                if (!ready.has_value())
                {
                    return Result<void>::failure(*ready.try_error());
                }
                if (*ready.try_value())
                {
                    page->upload.reset();
                }
            }
            auto result = collect_completions(page->reads);
            if (!result.has_value())
            {
                return result;
            }
        }
        // 生存中 Mesh の毎 Frame の提出も回収し、退役するまで Token が増え続けることを防ぐ
        for (const auto &record : records)
        {
            if (!record.slot)
            {
                continue;
            }
            auto result = collect_completions(record.slot->reads);
            if (!result.has_value())
            {
                return result;
            }
        }
        return Result<void>::success();
    }

    /// @brief 回収条件が揃った退役 Slot の領域を返し、世代を進める
    Result<std::size_t> collect_slots()
    {
        auto pagesResult = poll_pages();
        if (!pagesResult.has_value())
        {
            return Result<std::size_t>::failure(*pagesResult.try_error());
        }
        std::size_t collected = 0;
        for (auto &record : records)
        {
            auto &slot = record.slot;
            if (!slot || !slot->isRetired || slot->cpuLeases != 0)
            {
                continue;
            }
            auto uploaded = slot->upload->completion_status();
            if (!uploaded.has_value())
            {
                return Result<std::size_t>::failure(*uploaded.try_error());
            }
            auto reads = collect_completions(slot->reads);
            if (!reads.has_value())
            {
                return Result<std::size_t>::failure(*reads.try_error());
            }
            if (!*uploaded.try_value() || !slot->reads.empty())
            {
                continue;
            }
            // 両方のリスト容量を確保してから変更し、Allocation 失敗時にも二重返却を防ぐ
            auto &page = *slot->page;
            page.freeVertices.reserve(page.freeVertices.size() + 1);
            page.freeIndices.reserve(page.freeIndices.size() + 1);
            return_range(page.freeVertices, slot->vertices);
            return_range(page.freeIndices, slot->indices);
            slot.reset();
            record.generation =
                record.generation == (std::numeric_limits<std::uint64_t>::max)() ? 0 : record.generation + 1;
            --retiredSlots;
            ++reclaimedRanges;
            ++collected;
        }
        return Result<std::size_t>::success(collected);
    }

    /// @brief 新しい属性構成の Committed Page を部分公開せず生成する
    Result<std::shared_ptr<Page>> create_page(const DX12PreparedMeshUpload &a_upload)
    {
        auto page = std::make_shared<Page>();
        page->id = nextPageId;
        page->format = a_upload.format;
        page->hasNormals = static_cast<bool>(a_upload.staging[1]);
        page->hasUv = static_cast<bool>(a_upload.staging[2]);
        page->vertexCapacity = (std::max)(config.verticesPerPage, a_upload.vertexCount);
        page->indexCapacity = (std::max)(config.indicesPerPage, a_upload.indexCount);
        const std::uint32_t indexStride = page->format == MeshIndexFormat::Uint16 ? 2 : 4;
        constexpr auto k_maxViewBytes = (std::numeric_limits<std::uint32_t>::max)();
        if (page->vertexCapacity > k_maxViewBytes / 12 || page->indexCapacity > k_maxViewBytes / indexStride ||
            nextPageId == (std::numeric_limits<std::uint64_t>::max)())
            return Result<std::shared_ptr<Page>>::failure(
                {ErrorCategory::InvalidArgument, "DX12MeshPool.page.capacity"});
        // 16bit Index の最後の一要素も、Shader 側で境界を越えず DWORD として読めるようにする
        const auto indexBytes = std::uint64_t(page->indexCapacity) * indexStride;
        const auto paddedIndexBytes = (indexBytes + 3u) & ~std::uint64_t{3};
        const std::array<std::uint64_t, 4> sizes = {std::uint64_t(page->vertexCapacity) * 12,
                                                    page->hasNormals ? std::uint64_t(page->vertexCapacity) * 12 : 0,
                                                    page->hasUv ? std::uint64_t(page->vertexCapacity) * 8 : 0,
                                                    paddedIndexBytes};
        constexpr std::array names = {L" Position", L" Normal", L" UV0", L" Index"};
        for (std::size_t index = 0; index < sizes.size(); ++index)
        {
            if (sizes[index] == 0)
            {
                continue;
            }
            auto buffer =
                DX12GpuResource::create_buffer(*device.Get(), {sizes[index], GpuMemoryUsage::Default},
                                               L"CueEngine Mesh Page " + std::to_wstring(page->id) + names[index]);
            if (!buffer.has_value())
            {
                return Result<std::shared_ptr<Page>>::failure(*buffer.try_error());
            }
            page->buffers[index] = buffer.take_value();
        }
        page->freeVertices.push_back({0, page->vertexCapacity});
        page->freeIndices.push_back({0, page->indexCapacity});
        return Result<std::shared_ptr<Page>>::success(std::move(page));
    }
};

struct DX12MeshPool::Lease final : IMeshLease
{
    std::shared_ptr<State> state;
    std::shared_ptr<State::Slot> slot;
    bool hasSubmitted = false;

    /// @brief 生成中は Pin せず、Factory が成功を確定した後に参照数を増やす
    Lease(std::shared_ptr<State> a_state, std::shared_ptr<State::Slot> a_slot)
        : state(std::move(a_state)), slot(std::move(a_slot))
    {
    }
    /// @brief CPU Pin を返す。State の最終解放は Mutex を離してから行う
    ~Lease() override
    {
        const std::lock_guard lock(state->mutex);
        --slot->cpuLeases;
        --slot->page->cpuLeases;
    }
    /// @brief Pin 中に不変の Page View を返す
    const MeshDrawRange &draw_range() const noexcept override
    {
        return slot->draw;
    }
    /// @brief 退役済みでも停止前なら最終提出を登録し、Page 全体の更新も抑止する
    Result<void> mark_submitted(std::shared_ptr<ICommandCompletion> a_completion) override
    {
        const std::lock_guard lock(state->mutex);
        if (!a_completion || hasSubmitted || state->isStopped)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12MeshPool.lease.submit"});
        }
        try
        {
            // 提出後の確保失敗でも Lease を維持して再試行できる
            slot->reads.reserve(slot->reads.size() + 1);
            slot->page->reads.reserve(slot->page->reads.size() + 1);
            slot->reads.push_back(a_completion);
            slot->page->reads.push_back(std::move(a_completion));
            hasSubmitted = true;
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12MeshPool.lease.allocation"});
        }
    }
};

DX12MeshPool::DX12MeshPool(CreateToken) noexcept
{
}

Result<std::unique_ptr<DX12MeshPool>> DX12MeshPool::create(DX12RenderDevice &a_device, ICommandPool &a_commands,
                                                           IQueuePool &a_queues, const MeshPoolConfig &a_config)
{
    using PoolResult = Result<std::unique_ptr<DX12MeshPool>>;
    constexpr auto k_maxViewBytes = (std::numeric_limits<std::uint32_t>::max)();
    if (!a_config.verticesPerPage || !a_config.indicesPerPage ||
        a_config.verticesPerPage > k_maxViewBytes / 12 || a_config.indicesPerPage > k_maxViewBytes / 4)
        return PoolResult::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.create.config"});
    try
    {
        auto pool = std::make_unique<DX12MeshPool>(CreateToken{});
        pool->m_state = std::make_shared<State>();
        auto &state = *pool->m_state;
        state.device = a_device.device();
        state.commands = &a_commands;
        state.queues = &a_queues;
        state.config = a_config;
        state.poolId = issue_pool_id();
        if (state.poolId == 0)
        {
            return PoolResult::failure({ErrorCategory::Fatal, "DX12MeshPool.create.identity_exhausted"});
        }
        return PoolResult::success(std::move(pool));
    }
    catch (const std::bad_alloc &)
    {
        return PoolResult::failure({ErrorCategory::PlatformFailure, "DX12MeshPool.create.allocation"});
    }
}

DX12MeshPool::~DX12MeshPool()
{
    if (m_state)
    {
        auto result = shutdown();
        if (!result.has_value())
        {
            report_log_error("DX12MeshPool.shutdown", *result.try_error(), LogLevel::Error);
        }
    }
}

Result<MeshHandle> DX12MeshPool::upload(const MeshUploadView &a_mesh)
{
    return upload(a_mesh, false);
}

Result<MeshHandle> DX12MeshPool::upload_unpublished(const MeshUploadView &a_mesh)
{
    return upload(a_mesh, true);
}

Result<MeshHandle> DX12MeshPool::upload_unpublished(DX12PreparedMeshUpload a_upload)
{
    return submit_upload(std::move(a_upload), true);
}

void DX12MeshPool::publish_upload_pages()
{
    const std::lock_guard lock(m_state->mutex);
    for (const auto &page : m_state->pages)
    {
        page->isPublished = true;
    }
}

Result<MeshHandle> DX12MeshPool::upload(const MeshUploadView &a_mesh, bool a_preservePublishedPages)
{
    {
        const std::lock_guard lock(m_state->mutex);
        if (m_state->isStopped)
        {
            return Result<MeshHandle>::failure({ErrorCategory::InvalidState, "DX12MeshPool.upload.stopped"});
        }
    }
    auto prepared = prepare_mesh_upload(*m_state->device.Get(), a_mesh);
    if (!prepared.has_value())
    {
        return Result<MeshHandle>::failure(std::move(*prepared.try_error()));
    }
    return submit_upload(prepared.take_value(), a_preservePublishedPages);
}

Result<MeshHandle> DX12MeshPool::submit_upload(DX12PreparedMeshUpload a_upload, bool a_preservePublishedPages)
{
    auto &state = *m_state;
    const std::lock_guard lock(state.mutex);
    if (state.isStopped)
    {
        return Result<MeshHandle>::failure({ErrorCategory::InvalidState, "DX12MeshPool.upload.stopped"});
    }
    if (a_upload.device.Get() != state.device.Get() || !a_upload.staging[0] || !a_upload.staging[3] ||
        a_upload.baseIndexCount == 0 || a_upload.baseIndexCount > a_upload.indexCount ||
        static_cast<bool>(a_upload.auxiliaryStaging) != static_cast<bool>(a_upload.auxiliaryDestination) ||
        (a_upload.auxiliaryStaging &&
         a_upload.auxiliaryStaging->buffer_size() != a_upload.auxiliaryDestination->buffer_size()))
    {
        return Result<MeshHandle>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.upload.prepared"});
    }
    try
    {
        auto collected = state.collect_slots();
        if (!collected.has_value())
        {
            return Result<MeshHandle>::failure(*collected.try_error());
        }
        const auto available = std::find_if(state.records.begin(), state.records.end(), [](const auto &a_record)
                                            { return !a_record.slot && a_record.generation != 0; });
        const auto recordIndex = static_cast<std::size_t>(available - state.records.begin());
        if (available == state.records.end())
        {
            // 容量を使い切った場合だけ Slot を増やし、既存 Handle の Index は維持する
            if ((state.config.maxMeshes != 0 && recordIndex >= state.config.maxMeshes) ||
                recordIndex > (std::numeric_limits<std::uint32_t>::max)() || recordIndex == state.records.max_size())
            {
                return Result<MeshHandle>::failure({ErrorCategory::InvalidState, "DX12MeshPool.upload.mesh_capacity"});
            }
            state.records.emplace_back();
        }
        auto &record = state.records[recordIndex];

        const auto vertexCount = a_upload.vertexCount;
        const auto indexCount = a_upload.indexCount;
        std::shared_ptr<State::Page> page;
        for (const auto &candidate : state.pages)
        {
            // Buffer の State は Page 全体なので、別範囲への転送でも既存の Read と競合する
            // 未記録の Frame も公開済み Page を使うため、Fence と Lease の有無だけでは判断できない
            if ((!a_preservePublishedPages || !candidate->isPublished || candidate.use_count() == 1) &&
                !candidate->upload && candidate->reads.empty() && candidate->cpuLeases == 0 &&
                candidate->format == a_upload.format && candidate->hasNormals == static_cast<bool>(a_upload.staging[1]) &&
                candidate->hasUv == static_cast<bool>(a_upload.staging[2]) &&
                find_range(candidate->freeVertices, vertexCount) < candidate->freeVertices.size() &&
                find_range(candidate->freeIndices, indexCount) < candidate->freeIndices.size())
            {
                page = candidate;
                break;
            }
        }
        const bool isNewPage = !page;
        auto replacementPage = state.pages.size();
        if (isNewPage)
        {
            // 完全に回収済みの Page を差し替え、Scene の切替で異なる Layout の空 Page が増え続けるのを防ぐ
            const auto empty = std::find_if(state.pages.begin(), state.pages.end(), [](const auto &a_page)
                { return a_page.use_count() == 1 && !a_page->upload && a_page->reads.empty(); });
            if (empty != state.pages.end())
            {
                replacementPage = static_cast<std::size_t>(empty - state.pages.begin());
            }
            else
            {
                const auto size = state.pages.size();
                const auto limit = state.pages.max_size();
                if ((state.config.maxPages != 0 && size >= state.config.maxPages) || size == limit)
                {
                    return Result<MeshHandle>::failure(
                        {ErrorCategory::InvalidState, "DX12MeshPool.upload.page_capacity"});
                }
                // GPU 提出より前に所有先を確保し、提出後の Page 登録を非割り当てにする
                if (size == state.pages.capacity())
                {
                    state.pages.reserve(size + (std::min)((std::max)(size, std::size_t{1}), limit - size));
                }
            }
            auto created = state.create_page(a_upload);
            if (!created.has_value())
            {
                return Result<MeshHandle>::failure(*created.try_error());
            }
            page = created.take_value();
        }
        const auto vertexRange = find_range(page->freeVertices, vertexCount);
        const auto indexRange = find_range(page->freeIndices, indexCount);
        auto slot = std::make_shared<State::Slot>();
        slot->page = page;
        slot->vertices = {page->freeVertices[vertexRange].first, vertexCount};
        slot->indices = {page->freeIndices[indexRange].first, indexCount};
        slot->draw.pageId = page->id;
        slot->draw.indexFormat = page->format;
        // 従来の借用 API は LOD0 を返す。転送・回収に使う領域は追加 Index まで所有する
        slot->draw.indexCount = a_upload.baseIndexCount;
        slot->draw.firstIndex = slot->indices.first;
        slot->draw.baseVertex = static_cast<std::int32_t>(slot->vertices.first);
        constexpr std::array<std::uint32_t, 3> strides = {12, 12, 8};
        for (std::size_t index = 0; index < strides.size(); ++index)
            if (page->buffers[index])
                slot->draw.vertices[index] = {page->buffers[index].get(),
                                              static_cast<std::uint32_t>(page->buffers[index]->buffer_size()),
                                              strides[index]};
        const std::uint32_t indexStride = page->format == MeshIndexFormat::Uint16 ? 2 : 4;
        slot->draw.indices = {page->buffers[3].get(), page->indexCapacity * indexStride, indexStride};

        // Copy 提出前に転送元と完了点を所有し、提出成功後は Page に引き継ぐ
        auto job = std::make_unique<State::Upload>();
        job->reservation = std::move(a_upload.reservation);
        job->staging = std::move(a_upload.staging);
        job->auxiliaryReservation = std::move(a_upload.auxiliaryReservation);
        job->auxiliaryStaging = std::move(a_upload.auxiliaryStaging);
        job->auxiliaryDestination = std::move(a_upload.auxiliaryDestination);
        job->completion = std::make_shared<SharedCommandCompletion>();
        slot->upload = job->completion;
        // SwapChain の Graphics Lease を奪わず、独立した Copy Queue に提出する
        auto queueResult = state.queues->acquire(QueueType::Copy);
        if (!queueResult.has_value())
        {
            return Result<MeshHandle>::failure(*queueResult.try_error());
        }
        auto queue = queueResult.take_value();
        auto *nativeQueue = dynamic_cast<DX12GpuCommandQueue *>(queue.get());
        if (!nativeQueue || nativeQueue->device() != state.device.Get())
        {
            return Result<MeshHandle>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.upload.queue_device"});
        }
        auto commandResult = state.commands->acquire(QueueType::Copy);
        if (!commandResult.has_value())
        {
            return Result<MeshHandle>::failure(*commandResult.try_error());
        }
        auto command = commandResult.take_value();
        auto *native = dynamic_cast<DX12GpuCommandContext *>(command.get());
        if (!native)
        {
            return Result<MeshHandle>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.upload.command_backend"});
        }
        Microsoft::WRL::ComPtr<ID3D12Device> commandDevice;
        // 別 Backend の Pool の混用を Native 記録より前に拒否する
        if (FAILED(native->command_list()->GetDevice(IID_PPV_ARGS(&commandDevice))) ||
            commandDevice.Get() != state.device.Get())
            return Result<MeshHandle>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.upload.command_device"});
        const std::array<std::uint64_t, 4> offsets = {
            std::uint64_t(slot->vertices.first) * 12, std::uint64_t(slot->vertices.first) * 12,
            std::uint64_t(slot->vertices.first) * 8, std::uint64_t(slot->indices.first) * indexStride};
        for (std::size_t index = 0; index < job->staging.size(); ++index)
        {
            const auto &staging = job->staging[index];
            if (!staging)
            {
                continue;
            }
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = page->buffers[index]->resource();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            native->command_list()->ResourceBarrier(1, &barrier);
            native->command_list()->CopyBufferRegion(page->buffers[index]->resource(), offsets[index],
                                                     staging->resource(), 0, staging->buffer_size());
            trace_copy_recorded(staging->buffer_size());
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            native->command_list()->ResourceBarrier(1, &barrier);
        }
        if (job->auxiliaryStaging)
        {
            // Buffer の暗黙昇格と Copy Queue の Decay を利用し、完了後に Graphics から読み取る
            native->command_list()->CopyBufferRegion(job->auxiliaryDestination->resource(), 0,
                job->auxiliaryStaging->resource(), 0, job->auxiliaryStaging->buffer_size());
            trace_copy_recorded(job->auxiliaryStaging->buffer_size());
        }
        auto closed = command->close();
        if (!closed.has_value())
        {
            return Result<MeshHandle>::failure(*closed.try_error());
        }
        auto submitted = state.commands->submit(*queue, *command);
        if (!submitted.has_value())
        {
            return Result<MeshHandle>::failure(*submitted.try_error());
        }

        // ここから先は Allocation しない。転送資源を保持してから Handle を公開する
        job->completion->set(submitted.take_value());
        page->upload = std::move(job);
        page->isPublished = !a_preservePublishedPages;
        consume_range(page->freeVertices, vertexRange, vertexCount);
        consume_range(page->freeIndices, indexRange, indexCount);
        if (isNewPage)
        {
            if (replacementPage == state.pages.size())
            {
                state.pages.push_back(std::move(page));
            }
            else
            {
                state.pages[replacementPage] = std::move(page);
            }
            ++state.nextPageId;
        }
        record.slot = std::move(slot);
        return Result<MeshHandle>::success({static_cast<std::uint32_t>(recordIndex), record.generation, state.poolId});
    }
    catch (const std::bad_alloc &)
    {
        return Result<MeshHandle>::failure({ErrorCategory::PlatformFailure, "DX12MeshPool.upload.allocation"});
    }
}

Result<MeshStatus> DX12MeshPool::status(MeshHandle a_handle)
{
    const std::lock_guard lock(m_state->mutex);
    auto slot = m_state->resolve(a_handle);
    if (!slot)
    {
        return Result<MeshStatus>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.status.handle"});
    }
    auto completed = slot->upload->completion_status();
    if (!completed.has_value())
    {
        return Result<MeshStatus>::failure(*completed.try_error());
    }
    if (!*completed.try_value())
    {
        return Result<MeshStatus>::success(MeshStatus::Uploading);
    }
    // 同 Page の別範囲への転送中も、新規描画を開始できる状態とは扱わない
    if (slot->page->upload)
    {
        auto pageReady = slot->page->upload->completion->completion_status();
        if (!pageReady.has_value())
        {
            return Result<MeshStatus>::failure(*pageReady.try_error());
        }
        if (!*pageReady.try_value())
        {
            return Result<MeshStatus>::success(MeshStatus::Uploading);
        }
        // 最後の Mesh も、次の転送や退役を待たずに完了済みの Upload Buffer を返す
        slot->page->upload.reset();
    }
    return Result<MeshStatus>::success(MeshStatus::Ready);
}

Result<void> DX12MeshPool::wait_ready(MeshHandle a_handle)
{
    const std::lock_guard lock(m_state->mutex);
    auto slot = m_state->resolve(a_handle);
    if (!slot)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.wait_ready.handle"});
    }
    auto waited = slot->upload->wait();
    if (!waited.has_value())
    {
        return waited;
    }
    return slot->page->upload ? slot->page->upload->completion->wait() : Result<void>::success();
}

Result<meshLease> DX12MeshPool::acquire(MeshHandle a_handle)
{
    const std::lock_guard lock(m_state->mutex);
    auto slot = m_state->resolve(a_handle);
    if (!slot)
    {
        return Result<meshLease>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.acquire.handle"});
    }
    auto completed = slot->upload->completion_status();
    if (!completed.has_value())
    {
        return Result<meshLease>::failure(*completed.try_error());
    }
    if (!*completed.try_value())
    {
        return Result<meshLease>::failure({ErrorCategory::InvalidState, "DX12MeshPool.acquire.uploading"});
    }
    // 同 Page への別 Mesh の転送も全 Buffer の State を変えるため、完了まで新規 Read を禁止する
    if (slot->page->upload)
    {
        auto pageReady = slot->page->upload->completion->completion_status();
        if (!pageReady.has_value())
        {
            return Result<meshLease>::failure(*pageReady.try_error());
        }
        if (!*pageReady.try_value())
        {
            return Result<meshLease>::failure({ErrorCategory::InvalidState, "DX12MeshPool.acquire.page_uploading"});
        }
    }
    try
    {
        auto lease = std::make_unique<Lease>(m_state, slot);
        ++slot->cpuLeases;
        ++slot->page->cpuLeases;
        return Result<meshLease>::success(std::move(lease));
    }
    catch (const std::bad_alloc &)
    {
        return Result<meshLease>::failure({ErrorCategory::PlatformFailure, "DX12MeshPool.acquire.allocation"});
    }
}

Result<void> DX12MeshPool::retire(MeshHandle a_handle)
{
    const std::lock_guard lock(m_state->mutex);
    auto slot = m_state->resolve(a_handle);
    if (!slot)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12MeshPool.retire.handle"});
    }
    slot->isRetired = true;
    ++m_state->retiredSlots;
    return Result<void>::success();
}

Result<std::size_t> DX12MeshPool::collect()
{
    return collect_pending(false);
}

Result<std::size_t> DX12MeshPool::collect_retired()
{
    return collect_pending(true);
}

std::uint64_t DX12MeshPool::reclaimed_range_count() const
{
    const std::lock_guard lock(m_state->mutex);
    return m_state->reclaimedRanges;
}

Result<std::size_t> DX12MeshPool::collect_pending(bool a_retiredOnly)
{
    const std::lock_guard lock(m_state->mutex);
    if (m_state->isStopped)
    {
        return Result<std::size_t>::failure({ErrorCategory::InvalidState, "DX12MeshPool.collect.stopped"});
    }
    if (a_retiredOnly && m_state->retiredSlots == 0)
    {
        return Result<std::size_t>::success(0);
    }
    try
    {
        return m_state->collect_slots();
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::size_t>::failure({ErrorCategory::PlatformFailure, "DX12MeshPool.collect.allocation"});
    }
}

Result<void> DX12MeshPool::shutdown()
{
    const std::lock_guard lock(m_state->mutex);
    m_state->isStopped = true;
    for (const auto &page : m_state->pages)
        if (page->cpuLeases != 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12MeshPool.shutdown.leases"});
        }
    auto waited = m_state->wait_gpu();
    if (!waited.has_value())
    {
        return waited;
    }
    m_state->records.clear();
    m_state->pages.clear();
    m_state->retiredSlots = 0;
    return Result<void>::success();
}
} // namespace cue::dx12
