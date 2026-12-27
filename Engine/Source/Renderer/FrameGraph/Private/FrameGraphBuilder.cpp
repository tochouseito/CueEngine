#include <FrameGraph/FrameGraphBuilder.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <utility>
#include <vector>

#include <Foundation/CpuMemory.h>

namespace cue
{
namespace
{
std::atomic<std::uint64_t> g_nextGraphId = 1;
std::atomic<std::uint64_t> g_nextPlanId = 1;

/// @brief Texture の形状と列挙値を物理生成前に検証する
bool is_valid_texture(GpuTexture2DDesc a_desc) noexcept
{
    if (a_desc.width == 0 || a_desc.height == 0 || a_desc.mipLevels == 0 || a_desc.arraySize != 1 ||
        a_desc.isUnorderedAccess || (a_desc.isRenderTarget && is_sample_only_format(a_desc.format)))
    {
        return false;
    }
    if (a_desc.isDepthStencil != (a_desc.format == GpuTextureFormat::D32Float) ||
        (a_desc.isDepthStencil &&
         (a_desc.isRenderTarget || a_desc.mipLevels != 1 ||
          !std::isfinite(a_desc.clearDepth) || a_desc.clearDepth < 0 || a_desc.clearDepth > 1)))
    {
        return false;
    }
    return is_valid_texture_format(a_desc.format);
}

/// @brief Resource 種類と Heap 用途に対して宣言可能な境界 State か判定する
bool is_valid_boundary_state(FrameGraphResourceState a_state, GpuResourceKind a_kind, GpuMemoryUsage a_memory) noexcept
{
    if (a_memory == GpuMemoryUsage::Upload)
    {
        return a_kind == GpuResourceKind::Buffer && a_state == FrameGraphResourceState::GenericRead;
    }
    if (a_memory == GpuMemoryUsage::Readback)
    {
        return a_kind == GpuResourceKind::Buffer && a_state == FrameGraphResourceState::CopyDestination;
    }
    switch (a_state)
    {
    case FrameGraphResourceState::Common:
    case FrameGraphResourceState::CopySource:
    case FrameGraphResourceState::CopyDestination:
    case FrameGraphResourceState::ShaderRead:
    case FrameGraphResourceState::PixelShaderRead:
    case FrameGraphResourceState::NonPixelShaderRead:
    case FrameGraphResourceState::UnorderedAccess:
        return true;
    case FrameGraphResourceState::GenericRead:
    case FrameGraphResourceState::IndirectArgument:
        return a_kind == GpuResourceKind::Buffer;
    case FrameGraphResourceState::RenderTarget:
    case FrameGraphResourceState::DepthRead:
    case FrameGraphResourceState::DepthWrite:
    case FrameGraphResourceState::Present:
        return a_kind == GpuResourceKind::Texture2D;
    }
    return false;
}

/// @brief Pass の Access と State が同じ GPU 操作を表すか検証する
bool is_valid_use_state(FrameGraphResourceState a_state, FrameGraphAccess a_access) noexcept
{
    switch (a_state)
    {
    case FrameGraphResourceState::GenericRead:
    case FrameGraphResourceState::CopySource:
    case FrameGraphResourceState::ShaderRead:
    case FrameGraphResourceState::PixelShaderRead:
    case FrameGraphResourceState::NonPixelShaderRead:
    case FrameGraphResourceState::DepthRead:
    case FrameGraphResourceState::IndirectArgument:
        return a_access == FrameGraphAccess::Read;
    case FrameGraphResourceState::CopyDestination:
    case FrameGraphResourceState::RenderTarget:
    case FrameGraphResourceState::DepthWrite:
        return a_access == FrameGraphAccess::Write;
    case FrameGraphResourceState::UnorderedAccess:
        return a_access == FrameGraphAccess::Read || a_access == FrameGraphAccess::Write;
    case FrameGraphResourceState::Common:
    case FrameGraphResourceState::Present:
        return false;
    }
    return false;
}

/// @brief DX12 で同じ State 値となる Common と Present を同値として扱う
bool is_same_state(FrameGraphResourceState a_left, FrameGraphResourceState a_right) noexcept
{
    if (a_left == a_right)
    {
        return true;
    }
    return (a_left == FrameGraphResourceState::Common && a_right == FrameGraphResourceState::Present) ||
           (a_left == FrameGraphResourceState::Present && a_right == FrameGraphResourceState::Common);
}

/// @brief Barrier の遷移前後に Queue が扱えない Graphics 専用 State を含めない
bool supports_queue_state(QueueType a_queue, FrameGraphResourceState a_state) noexcept
{
    if (a_queue == QueueType::Graphics)
    {
        return true;
    }
    if (a_queue == QueueType::Copy)
    {
        return a_state == FrameGraphResourceState::Common || a_state == FrameGraphResourceState::Present ||
               a_state == FrameGraphResourceState::CopySource || a_state == FrameGraphResourceState::CopyDestination;
    }
    return a_state != FrameGraphResourceState::ShaderRead && a_state != FrameGraphResourceState::PixelShaderRead &&
           a_state != FrameGraphResourceState::GenericRead && a_state != FrameGraphResourceState::RenderTarget &&
           a_state != FrameGraphResourceState::DepthRead && a_state != FrameGraphResourceState::DepthWrite;
}

/// @brief Copy Queue の Common 受渡しを除き、同一 State の Read だけ同時実行を許す
bool can_parallel_read(QueueType a_left, QueueType a_right, FrameGraphResourceState a_state) noexcept
{
    return a_left == a_right || (a_state != FrameGraphResourceState::UnorderedAccess && a_left != QueueType::Copy &&
                                 a_right != QueueType::Copy && supports_queue_state(a_left, a_state) &&
                                 supports_queue_state(a_right, a_state));
}

/// @brief 実行順を逆にたどり、後続が使う値の最終生成者と明示依存だけを残す
Result<void> resolve_outputs(std::vector<FrameGraphPassPlan> &a_ordered,
                             const std::vector<FrameGraphResourcePlan> &a_resources,
                             const std::vector<std::pair<std::uint32_t, std::uint32_t>> &a_dependencies)
{
    std::vector<bool> required(a_ordered.size());
    std::vector<bool> needsContents(a_resources.size());
    for (const auto &resource : a_resources)
    {
        // 外部出力と FinalColor の最終内容は Graph 外からも観測される
        needsContents[resource.handle.index] = resource.isImported || resource.restoreFinalState;
    }
    for (auto iterator = a_ordered.rbegin(); iterator != a_ordered.rend(); ++iterator)
    {
        auto &pass = *iterator;
        const auto index = pass.handle.index;
        const bool producesOutput = std::any_of(pass.uses.begin(), pass.uses.end(),
            [&needsContents](const FrameGraphUse &a_use)
            {
                return a_use.access == FrameGraphAccess::Write && needsContents[a_use.resource.index];
            });
        if (pass.allowsCulling && !required[index] && !producesOutput)
        {
            continue;
        }
        required[index] = true;
        for (const auto &[before, after] : a_dependencies)
        {
            if (after == index)
            {
                required[before] = true;
            }
        }
        for (auto &use : pass.uses)
        {
            const auto resource = use.resource.index;
            if (!use.attachment)
            {
                // 既存の Write は部分更新や Blend も含むため、直前の内容を保守的に保持する
                needsContents[resource] = true;
                continue;
            }
            auto &attachment = *use.attachment;
            if (attachment.store == FrameGraphStore::Auto)
            {
                attachment.store = needsContents[resource] ? FrameGraphStore::Preserve : FrameGraphStore::Discard;
            }
            if (needsContents[resource] && attachment.store == FrameGraphStore::Discard)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphBuilder.build.discarded_read"});
            }
            // 全面初期化する際は、先行する同じ描画先への書き込みを残す必要がない
            needsContents[resource] = attachment.load == FrameGraphLoad::Preserve;
        }
    }
    std::erase_if(a_ordered, [&required](const FrameGraphPassPlan &a_pass)
                  { return !required[a_pass.handle.index]; });
    for (auto &pass : a_ordered)
    {
        std::erase_if(pass.dependencies, [&required](FrameGraphPassHandle a_before)
                      { return !required[a_before.index]; });
    }
    return Result<void>::success();
}

/// @brief 他 Queue の完了を待つ直前で分け、独立する先行処理に待機を課さない
void schedule_submissions(std::vector<FrameGraphPassPlan> &a_passes, std::size_t a_passCount)
{
    std::vector<std::size_t> orderByHandle(a_passCount);
    for (std::size_t order = 0; order < a_passes.size(); ++order)
    {
        orderByHandle[a_passes[order].handle.index] = order;
    }
    // 同じ Producer を複数の Consumer が参照しても提出は増やさない
    std::vector<bool> waited(a_passCount);
    for (std::size_t order = 0; order < a_passes.size(); ++order)
    {
        auto &pass = a_passes[order];
        if (order == 0 || pass.queue != a_passes[order - 1].queue)
        {
            std::fill(waited.begin(), waited.end(), false);
            pass.startsSubmission = true;
        }
        for (const auto before : pass.dependencies)
        {
            if (a_passes[orderByHandle[before.index]].queue != pass.queue && !waited[before.index])
            {
                pass.startsSubmission = true;
                waited[before.index] = true;
            }
        }
    }
}

/// @brief 除外・並び替え・Alias 依存の確定後に、区間外の依存を Producer の提出番号へ変換する
FrameGraphSubmissionPlan build_submissions(const std::vector<FrameGraphPassPlan> &a_passes,
                                            std::size_t a_declaredPassCount, bool a_hasInitial)
{
    FrameGraphSubmissionPlan plan;
    std::vector<std::size_t> producerByHandle(a_declaredPassCount);
    for (std::size_t index = 0; index < a_passes.size(); ++index)
    {
        const auto &pass = a_passes[index];
        if (plan.ranges.empty() || pass.startsSubmission || pass.queue != plan.ranges.back().queue)
        {
            plan.ranges.push_back({index, 0, pass.queue, {}});
        }
        const auto rangeIndex = plan.ranges.size() - 1;
        auto &range = plan.ranges.back();
        ++range.passCount;
        producerByHandle[pass.handle.index] = rangeIndex;
        if (pass.queue == QueueType::Compute)
        {
            plan.lastCompute = rangeIndex;
        }
        else if (pass.queue == QueueType::Copy)
        {
            plan.lastCopy = rangeIndex;
        }
        // 一つの実行中は同種 Queue の Lease を共有する。先行する同種の提出は Queue 順序で保証する
        for (const auto before : pass.dependencies)
        {
            const auto producer = producerByHandle[before.index];
            if (plan.ranges[producer].queue == pass.queue)
            {
                continue;
            }
            auto prior = std::find_if(range.waits.begin(), range.waits.end(), [&](const auto &a_wait)
                                      { return plan.ranges[a_wait.producer].queue == plan.ranges[producer].queue; });
            if (prior == range.waits.end())
            {
                range.waits.push_back({producer, index, before.index});
            }
            else if (prior->producer < producer)
            {
                // 同じ Queue の先行区間は最も新しい Fence 一つでまとめて待てる
                *prior = {producer, index, before.index};
            }
        }
    }
    plan.usesSingleGraphics = !plan.lastCompute && !plan.lastCopy;
    plan.hasInitialGraphics = !plan.usesSingleGraphics && a_hasInitial;
    return plan;
}
} // namespace

/// @brief 検証済みの Pass と Resource の Snapshot を受け取る
FrameGraphPlan::FrameGraphPlan(std::vector<FrameGraphPassPlan> a_passes,
                               std::vector<FrameGraphResourcePlan> a_resources,
                               std::vector<FrameGraphAliasSlotPlan> a_aliasSlots,
                               std::vector<FrameGraphBarrierPlan> a_finalBarriers,
                               std::vector<FrameGraphBarrierPlan> a_initialBarriers, std::uint64_t a_id,
                               std::size_t a_declaredPassCount, FrameGraphSubmissionPlan a_submissions) noexcept
    : m_id(a_id), m_declaredPassCount(a_declaredPassCount), m_passes(std::move(a_passes)), m_resources(std::move(a_resources)),
      m_aliasSlots(std::move(a_aliasSlots)), m_finalBarriers(std::move(a_finalBarriers)),
      m_initialBarriers(std::move(a_initialBarriers)), m_submissions(std::move(a_submissions))
{
}

/// @brief Resource 実体化時と記録時の Plan 同一性を照合する
std::uint64_t FrameGraphPlan::id() const noexcept
{
    return m_id;
}

/// @brief 元の Handle に対応する配列サイズを返す
std::size_t FrameGraphPlan::declared_pass_count() const noexcept
{
    return m_declaredPassCount;
}

/// @brief 物理実行へ渡す Pass の順序を返す
const std::vector<FrameGraphPassPlan> &FrameGraphPlan::passes() const noexcept
{
    return m_passes;
}

/// @brief Alias 計画に渡す Resource の寿命を返す
const std::vector<FrameGraphResourcePlan> &FrameGraphPlan::resources() const noexcept
{
    return m_resources;
}

/// @brief 直列実行で同じ物理領域へ置ける論理 Resource 群を返す
const std::vector<FrameGraphAliasSlotPlan> &FrameGraphPlan::alias_slots() const noexcept
{
    return m_aliasSlots;
}

/// @brief Present や呼出側指定 State に戻すための最後の Barrier を返す
const std::vector<FrameGraphBarrierPlan> &FrameGraphPlan::final_barriers() const noexcept
{
    return m_finalBarriers;
}

/// @brief 全 Queue に先行する Graphics の開始遷移を返す
const std::vector<FrameGraphBarrierPlan> &FrameGraphPlan::initial_barriers() const noexcept
{
    return m_initialBarriers;
}

/// @brief create の内部でのみ空の Builder を構築する
FrameGraphBuilder::FrameGraphBuilder(CreateToken) noexcept
{
}

/// @brief 他の Builder で発行した Handle を混同しない ID を確保する
Result<std::unique_ptr<FrameGraphBuilder>> FrameGraphBuilder::create()
{
    using BuilderResult = Result<std::unique_ptr<FrameGraphBuilder>>;
    std::uint64_t id = g_nextGraphId.load(std::memory_order_relaxed);
    // 別の Graph の Handle を区別する識別子を一度だけ採番する
    while (id != (std::numeric_limits<std::uint64_t>::max)() &&
           !g_nextGraphId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
    {
    }
    if (id == (std::numeric_limits<std::uint64_t>::max)())
    {
        return BuilderResult::failure({ErrorCategory::Fatal, "FrameGraphBuilder.id_exhausted"});
    }
    try
    {
        auto builder = std::make_unique<FrameGraphBuilder>(CreateToken{});
        builder->m_graphId = id;
        return BuilderResult::success(std::move(builder));
    }
    catch (const std::bad_alloc &)
    {
        return BuilderResult::failure({ErrorCategory::PlatformFailure, "FrameGraphBuilder.create.allocation"});
    }
}

/// @brief 型付き Context の参照先だけを借用する
Result<std::unique_ptr<FrameGraphBuilder>> FrameGraphBuilder::create(const FrameGraphBuildContext &a_context)
{
    auto result = create();
    if (result.has_value())
    {
        (*result.try_value())->m_pipelineManager = &a_context.get_pipeline_manager();
    }
    return result;
}

/// @brief 所有 Handle を回収できない状態を隠して破棄しない
FrameGraphBuilder::~FrameGraphBuilder()
{
    if (!release_build_pipelines().has_value())
    {
        std::terminate();
    }
}

/// @brief Native 依存の逆順に Handle を返却し、Command の共有参照は維持する
Result<void> FrameGraphBuilder::release_build_pipelines()
{
    if (!m_pipelineManager)
    {
        return Result<void>::success();
    }
    // PSO から先に退役させ、参照元をなくしてから Shader と Root を返す
    while (!m_createdPipelines.empty())
    {
        auto result = m_pipelineManager->retire(m_createdPipelines.back());
        if (!result.has_value())
        {
            return result;
        }
        m_createdPipelines.pop_back();
    }
    while (!m_createdShaders.empty())
    {
        auto result = m_pipelineManager->retire(m_createdShaders.back());
        if (!result.has_value())
        {
            return result;
        }
        m_createdShaders.pop_back();
    }
    while (!m_createdRoots.empty())
    {
        auto result = m_pipelineManager->retire(m_createdRoots.back());
        if (!result.has_value())
        {
            return result;
        }
        m_createdRoots.pop_back();
    }
    return Result<void>::success();
}

/// @brief Build 中の setup だけが生成を依頼し、成功 Handle を Graph の回収対象にする
Result<RootSignatureHandle> FrameGraphBuilder::create_root_signature(RootSignatureDesc a_desc)
{
    if (!m_isBuildingPipelines || !m_pipelineManager)
    {
        return Result<RootSignatureHandle>::failure(
            {ErrorCategory::InvalidState, "FrameGraphBuilder.create_root_signature.context"});
    }
    try
    {
        m_createdRoots.reserve(m_createdRoots.size() + 1);
        // Root Signature の生成成功後に Graph の回収対象へ登録する
        auto result = m_pipelineManager->create_root_signature(std::move(a_desc));
        if (result.has_value())
        {
            m_createdRoots.push_back(*result.try_value());
        }
        return result;
    }
    catch (const std::bad_alloc &)
    {
        return Result<RootSignatureHandle>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraphBuilder.create_root_signature.allocation"});
    }
}

/// @brief Build 中の setup だけが生成を依頼し、成功 Handle を Graph の回収対象にする
Result<ShaderBlobHandle> FrameGraphBuilder::create_shader_blob(ShaderCompileDesc a_desc)
{
    if (!m_isBuildingPipelines || !m_pipelineManager)
    {
        return Result<ShaderBlobHandle>::failure(
            {ErrorCategory::InvalidState, "FrameGraphBuilder.create_shader_blob.context"});
    }
    try
    {
        m_createdShaders.reserve(m_createdShaders.size() + 1);
        // コンパイル済み Shader の Handle を Build の所有物として保持する
        auto result = m_pipelineManager->create_shader_blob(std::move(a_desc));
        if (result.has_value())
        {
            m_createdShaders.push_back(*result.try_value());
        }
        return result;
    }
    catch (const std::bad_alloc &)
    {
        return Result<ShaderBlobHandle>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraphBuilder.create_shader_blob.allocation"});
    }
}

/// @brief Build 中の setup だけが生成を依頼し、成功 Handle を Graph の回収対象にする
Result<PipelineStateHandle> FrameGraphBuilder::create_graphics_pipeline(GraphicsPipelineStateDesc a_desc)
{
    if (!m_isBuildingPipelines || !m_pipelineManager)
    {
        return Result<PipelineStateHandle>::failure(
            {ErrorCategory::InvalidState, "FrameGraphBuilder.create_graphics_pipeline.context"});
    }
    try
    {
        m_createdPipelines.reserve(m_createdPipelines.size() + 1);
        // Pass の要求から PSO を生成し、Graph の寿命へ結び付ける
        auto result = m_pipelineManager->create_graphics_pipeline(std::move(a_desc));
        if (result.has_value())
        {
            m_createdPipelines.push_back(*result.try_value());
        }
        return result;
    }
    catch (const std::bad_alloc &)
    {
        return Result<PipelineStateHandle>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraphBuilder.create_graphics_pipeline.allocation"});
    }
}

/// @brief Build 中の setup だけが生成を依頼し、成功 Handle を Graph の回収対象にする
Result<PipelineStateHandle> FrameGraphBuilder::create_compute_pipeline(ComputePipelineStateDesc a_desc)
{
    if (!m_isBuildingPipelines || !m_pipelineManager)
    {
        return Result<PipelineStateHandle>::failure(
            {ErrorCategory::InvalidState, "FrameGraphBuilder.create_compute_pipeline.context"});
    }
    try
    {
        m_createdPipelines.reserve(m_createdPipelines.size() + 1);
        auto result = m_pipelineManager->create_compute_pipeline(std::move(a_desc));
        if (result.has_value())
        {
            m_createdPipelines.push_back(*result.try_value());
        }
        return result;
    }
    catch (const std::bad_alloc &)
    {
        return Result<PipelineStateHandle>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraphBuilder.create_compute_pipeline.allocation"});
    }
}

/// @brief Graph 所属と Texture 種類を検証して設定値を返す
Result<GpuTexture2DDesc> FrameGraphBuilder::texture_desc(FrameGraphResourceHandle a_handle) const
{
    if (!owns(a_handle) || m_resources[a_handle.index].kind != GpuResourceKind::Texture2D)
    {
        return Result<GpuTexture2DDesc>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.texture_desc"});
    }
    return Result<GpuTexture2DDesc>::success(m_resources[a_handle.index].textureDesc);
}

/// @brief RenderTarget と ShaderRead の両用途を持つ論理 Texture を先頭へ固定する
Result<std::unique_ptr<FrameGraphBuilder>> FrameGraphBuilder::create_main(GpuTexture2DDesc a_finalColor,
                                                                          const FrameGraphBuildContext *a_context)
{
    auto builderResult = a_context ? create(*a_context) : create();
    if (!builderResult.has_value())
    {
        return builderResult;
    }
    auto builder = builderResult.take_value();
    a_finalColor.isRenderTarget = true;
    a_finalColor.isShaderReadable = true;
    // Graph 全体で共有する FinalColor を名前付き一時 Texture として宣言する
    auto colorResult = builder->create_transient_texture2d("FinalColorTexture", a_finalColor);
    if (!colorResult.has_value())
    {
        return Result<std::unique_ptr<FrameGraphBuilder>>::failure(*colorResult.try_error());
    }
    builder->m_finalColor = colorResult.take_value();
    // 枠をまたいで使う物理 Texture は次回の開始 State へ戻す
    builder->m_resources[builder->m_finalColor.index].restoreFinalState = true;
    return Result<std::unique_ptr<FrameGraphBuilder>>::success(std::move(builder));
}

/// @brief 通常 Builder では無効 Handle、本番用 Builder では固定 Handle を返す
FrameGraphResourceHandle FrameGraphBuilder::final_color() const noexcept
{
    return m_finalColor;
}

/// @brief Default Buffer の論理 Resource を追加する
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_transient_buffer(GpuBufferDesc a_desc)
{
    return create_transient_buffer({}, a_desc);
}

/// @brief 名前付きの Default Buffer を登録する
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_transient_buffer(std::string a_name, GpuBufferDesc a_desc,
                                                                           bool a_allowsAliasing)
{
    if (a_desc.byteSize == 0 || a_desc.memory != GpuMemoryUsage::Default)
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.create_transient_buffer.desc"});
    }
    FrameGraphResourcePlan resource{};
    resource.name = std::move(a_name);
    resource.kind = GpuResourceKind::Buffer;
    resource.bufferDesc = a_desc;
    resource.allowsAliasing = a_allowsAliasing;
    return add_resource(std::move(resource));
}

/// @brief 専用 Buffer の用途と Frame ごとの可変容量を論理 Resource に記録する
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_growing_buffer(
    std::string a_name, GpuBufferDesc a_desc, std::function<std::uint64_t()> a_frameBufferSize, bool a_allowsRecycling)
{
    if (!a_frameBufferSize)
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.create_growing_buffer.size"});
    }
    auto resource = create_transient_buffer(std::move(a_name), a_desc, false);
    if (resource.has_value())
    {
        m_resources[resource.try_value()->index].frameBufferSize = std::move(a_frameBufferSize);
        m_resources[resource.try_value()->index].allowsRecycling = a_allowsRecycling;
    }
    return resource;
}

/// @brief Texture の論理 Resource を追加する
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_transient_texture2d(GpuTexture2DDesc a_desc)
{
    return create_transient_texture2d({}, a_desc);
}

/// @brief 名前付きの二次元 Texture を登録する
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_transient_texture2d(std::string a_name,
                                                                               GpuTexture2DDesc a_desc)
{
    if (!is_valid_texture(a_desc))
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.create_transient_texture2d.desc"});
    }
    FrameGraphResourcePlan resource{};
    resource.name = std::move(a_name);
    resource.kind = GpuResourceKind::Texture2D;
    resource.textureDesc = a_desc;
    return add_resource(std::move(resource));
}

/// @brief 明示 Flag の検証を維持し、推論を選んだ Buffer だけを Build で拡張する
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_inferred_buffer(std::string a_name,
                                                                         std::uint64_t a_byteSize)
{
    auto buffer = create_transient_buffer(std::move(a_name), {a_byteSize});
    if (buffer.has_value())
    {
        m_resources[buffer.try_value()->index].infersUsage = true;
    }
    return buffer;
}

/// @brief 除外された Pass の要求で不要な View や Heap を作らないようにする
Result<FrameGraphResourceHandle> FrameGraphBuilder::create_inferred_texture2d(std::string a_name,
                                                                            GpuTexture2DDesc a_desc)
{
    a_desc.isDepthStencil = a_desc.format == GpuTextureFormat::D32Float;
    a_desc.isRenderTarget = false;
    a_desc.isShaderReadable = false;
    auto texture = create_transient_texture2d(std::move(a_name), a_desc);
    if (texture.has_value())
    {
        m_resources[texture.try_value()->index].infersUsage = true;
    }
    return texture;
}

/// @brief Heap ごとの生成 State に合わせ、次回使用時にも同じ境界で引き渡す
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_buffer(std::string a_name, GpuBufferDesc a_desc)
{
    auto state = FrameGraphResourceState::Common;
    if (a_desc.memory == GpuMemoryUsage::Upload)
    {
        state = FrameGraphResourceState::GenericRead;
    }
    else if (a_desc.memory == GpuMemoryUsage::Readback)
    {
        state = FrameGraphResourceState::CopyDestination;
    }
    return import_buffer(std::move(a_name), a_desc, state, state);
}

/// @brief Pool 所有などの外部 Buffer の論理形状を登録する
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_buffer(GpuBufferDesc a_desc,
                                                                  FrameGraphResourceState a_initial,
                                                                  FrameGraphResourceState a_final)
{
    return import_buffer({}, a_desc, a_initial, a_final);
}

/// @brief 名前付きの外部 Buffer を取り込む
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_buffer(std::string a_name, GpuBufferDesc a_desc,
                                                                  FrameGraphResourceState a_initial,
                                                                  FrameGraphResourceState a_final)
{
    if (a_desc.byteSize == 0 ||
        (a_desc.memory != GpuMemoryUsage::Default && a_desc.memory != GpuMemoryUsage::Upload &&
         a_desc.memory != GpuMemoryUsage::Readback) ||
        (a_desc.isUnorderedAccess && a_desc.memory != GpuMemoryUsage::Default) ||
        !is_valid_boundary_state(a_initial, GpuResourceKind::Buffer, a_desc.memory) ||
        !is_valid_boundary_state(a_final, GpuResourceKind::Buffer, a_desc.memory))
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.import_buffer.desc"});
    }
    FrameGraphResourcePlan resource{};
    resource.name = std::move(a_name);
    resource.kind = GpuResourceKind::Buffer;
    resource.bufferDesc = a_desc;
    resource.isImported = true;
    resource.initialState = a_initial;
    resource.finalState = a_final;
    return add_resource(std::move(resource));
}

/// @brief SwapChain Back Buffer などの外部 Texture を論理的に登録する
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_texture2d(GpuTexture2DDesc a_desc,
                                                                     FrameGraphResourceState a_initial,
                                                                     FrameGraphResourceState a_final)
{
    return import_texture2d({}, a_desc, a_initial, a_final);
}

/// @brief 名前付きの外部 Texture を取り込む
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_texture2d(std::string a_name, GpuTexture2DDesc a_desc,
                                                                     FrameGraphResourceState a_initial,
                                                                     FrameGraphResourceState a_final)
{
    if (!is_valid_texture(a_desc) ||
        !is_valid_boundary_state(a_initial, GpuResourceKind::Texture2D, GpuMemoryUsage::Default) ||
        !is_valid_boundary_state(a_final, GpuResourceKind::Texture2D, GpuMemoryUsage::Default))
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.import_texture2d.desc"});
    }
    FrameGraphResourcePlan resource{};
    resource.name = std::move(a_name);
    resource.kind = GpuResourceKind::Texture2D;
    resource.textureDesc = a_desc;
    resource.isImported = true;
    resource.initialState = a_initial;
    resource.finalState = a_final;
    return add_resource(std::move(resource));
}

/// @brief 物理 Buffer の所有は Pool に残し、Graph は非所有 Handle を保持する
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_pool_buffer(std::string a_name, IGpuResourcePool &a_pool,
                                                                       GpuResourceHandle a_poolHandle,
                                                                       GpuBufferDesc a_desc,
                                                                       FrameGraphResourceState a_initial,
                                                                       FrameGraphResourceState a_final)
{
    if (!a_poolHandle.is_valid())
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.import_pool_buffer.handle"});
    }
    // 外部 Buffer の論理宣言と ResourcePool の Handle を対応付ける
    auto result = import_buffer(std::move(a_name), a_desc, a_initial, a_final);
    if (result.has_value())
    {
        auto &resource = m_resources[result.try_value()->index];
        resource.pool = &a_pool;
        resource.poolHandle = a_poolHandle;
    }
    return result;
}

/// @brief 物理 Texture の所有は Pool に残し、Graph は非所有 Handle を保持する
Result<FrameGraphResourceHandle> FrameGraphBuilder::import_pool_texture2d(std::string a_name, IGpuResourcePool &a_pool,
                                                                          GpuResourceHandle a_poolHandle,
                                                                          GpuTexture2DDesc a_desc,
                                                                          FrameGraphResourceState a_initial,
                                                                          FrameGraphResourceState a_final)
{
    if (!a_poolHandle.is_valid())
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.import_pool_texture2d.handle"});
    }
    // 外部 Texture も Graph には借用する形で登録する
    auto result = import_texture2d(std::move(a_name), a_desc, a_initial, a_final);
    if (result.has_value())
    {
        auto &resource = m_resources[result.try_value()->index];
        resource.pool = &a_pool;
        resource.poolHandle = a_poolHandle;
    }
    return result;
}

/// @brief 名前と種類が一致する Texture の Handle を返す
Result<FrameGraphResourceHandle> FrameGraphBuilder::get_texture(std::string_view a_name) const
{
    for (const auto &resource : m_resources)
    {
        if (!a_name.empty() && resource.name == a_name && resource.kind == GpuResourceKind::Texture2D)
        {
            return Result<FrameGraphResourceHandle>::success(resource.handle);
        }
    }
    return Result<FrameGraphResourceHandle>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.get_texture"});
}

/// @brief 名前と種類が一致する Buffer の Handle を返す
Result<FrameGraphResourceHandle> FrameGraphBuilder::get_buffer(std::string_view a_name) const
{
    for (const auto &resource : m_resources)
    {
        if (!a_name.empty() && resource.name == a_name && resource.kind == GpuResourceKind::Buffer)
        {
            return Result<FrameGraphResourceHandle>::success(resource.handle);
        }
    }
    return Result<FrameGraphResourceHandle>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.get_buffer"});
}

/// @brief 診断名を確保して新しい Pass Handle を発行する
Result<FrameGraphPassHandle> FrameGraphBuilder::add_pass(std::string a_name, QueueType a_queue)
{
    if (a_name.empty() || m_passes.size() >= (std::numeric_limits<std::uint32_t>::max)() ||
        (a_queue != QueueType::Graphics && a_queue != QueueType::Compute && a_queue != QueueType::Copy))
    {
        return Result<FrameGraphPassHandle>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.add_pass"});
    }
    const FrameGraphPassHandle handle{m_graphId, static_cast<std::uint32_t>(m_passes.size())};
    try
    {
        FrameGraphPassPlan pass{};
        pass.handle = handle;
        pass.name = std::move(a_name);
        pass.queue = a_queue;
        m_passes.push_back(std::move(pass));
        return Result<FrameGraphPassHandle>::success(handle);
    }
    catch (const std::bad_alloc &)
    {
        return Result<FrameGraphPassHandle>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraphBuilder.add_pass.allocation"});
    }
}

/// @brief 同じ Pass での重複 Access と別 Graph の Handle を拒否して使用を記録する
Result<void> FrameGraphBuilder::use(FrameGraphPassHandle a_pass, FrameGraphResourceHandle a_resource,
                                    FrameGraphAccess a_access, FrameGraphResourceState a_state)
{
    // 既存の ShaderRead 宣言は Compute では Non-Pixel に限定し、Pixel 専用の明示指定は拒否する
    if (owns(a_pass) && m_passes[a_pass.index].queue == QueueType::Compute &&
        a_state == FrameGraphResourceState::ShaderRead)
    {
        a_state = FrameGraphResourceState::NonPixelShaderRead;
    }
    if (!owns(a_pass) || !owns(a_resource) || !is_valid_use_state(a_state, a_access) ||
        !is_valid_boundary_state(a_state, m_resources[a_resource.index].kind,
                                 m_resources[a_resource.index].bufferDesc.memory) ||
        (m_passes[a_pass.index].queue == QueueType::Copy && a_state != FrameGraphResourceState::CopySource &&
         a_state != FrameGraphResourceState::CopyDestination) ||
        (m_passes[a_pass.index].queue == QueueType::Compute &&
         (a_state == FrameGraphResourceState::RenderTarget || a_state == FrameGraphResourceState::DepthRead ||
          a_state == FrameGraphResourceState::DepthWrite || a_state == FrameGraphResourceState::Present ||
          a_state == FrameGraphResourceState::PixelShaderRead ||
          (a_state == FrameGraphResourceState::GenericRead &&
           m_resources[a_resource.index].bufferDesc.memory != GpuMemoryUsage::Upload))))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.use.handle"});
    }
    const auto &resource = m_resources[a_resource.index];
    if (a_state == FrameGraphResourceState::UnorderedAccess && !resource.isImported &&
        (resource.kind != GpuResourceKind::Buffer || (!resource.infersUsage && !resource.bufferDesc.isUnorderedAccess)))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.use.unordered_access"});
    }
    if (resource.kind == GpuResourceKind::Texture2D && a_state == FrameGraphResourceState::RenderTarget &&
        is_sample_only_format(resource.textureDesc.format))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.use.sample_only"});
    }
    const bool samplesDepth = (resource.infersUsage || resource.textureDesc.isShaderReadable) &&
                              (a_state == FrameGraphResourceState::ShaderRead ||
                               a_state == FrameGraphResourceState::PixelShaderRead ||
                               a_state == FrameGraphResourceState::NonPixelShaderRead);
    if (resource.kind == GpuResourceKind::Texture2D &&
        (((a_state == FrameGraphResourceState::DepthRead || a_state == FrameGraphResourceState::DepthWrite) &&
          !resource.textureDesc.isDepthStencil) ||
         (resource.textureDesc.isDepthStencil && a_state != FrameGraphResourceState::DepthRead &&
          a_state != FrameGraphResourceState::DepthWrite && a_state != FrameGraphResourceState::CopySource &&
          a_state != FrameGraphResourceState::CopyDestination && a_state != FrameGraphResourceState::Common &&
          !samplesDepth)))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.use.depth"});
    }
    auto &uses = m_passes[a_pass.index].uses;
    if (std::any_of(uses.begin(), uses.end(),
                    [a_resource](const FrameGraphUse &a_use) { return a_use.resource.index == a_resource.index; }))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.use.duplicate"});
    }
    try
    {
        uses.push_back({a_resource, a_access, a_state, std::nullopt});
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "FrameGraphBuilder.use.allocation"});
    }
}

/// @brief 旧 Builder と同様、現在構築中の Pass に Resource 使用を登録する
Result<void> FrameGraphBuilder::use(FrameGraphResourceHandle a_resource, FrameGraphAccess a_access,
                                    FrameGraphResourceState a_state)
{
    if (!m_currentPass)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphBuilder.use.no_pass"});
    }
    return use(*m_currentPass, a_resource, a_access, a_state);
}

/// @brief RTV / DSV は一面・一段の Texture に限定して全体の初期化を保証する
Result<void> FrameGraphBuilder::write_attachment(FrameGraphPassHandle a_pass, FrameGraphResourceHandle a_resource,
                                                 FrameGraphAttachment a_attachment)
{
    if (!owns(a_resource) || m_resources[a_resource.index].kind != GpuResourceKind::Texture2D ||
        (a_attachment.load != FrameGraphLoad::Preserve && a_attachment.load != FrameGraphLoad::Clear &&
         a_attachment.load != FrameGraphLoad::Discard) ||
        (a_attachment.store != FrameGraphStore::Preserve && a_attachment.store != FrameGraphStore::Discard &&
         a_attachment.store != FrameGraphStore::Auto))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.attachment"});
    }
    const auto &resource = m_resources[a_resource.index];
    const auto &desc = resource.textureDesc;
    if (desc.mipLevels != 1 || (!resource.infersUsage && !desc.isRenderTarget && !desc.isDepthStencil))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.attachment.desc"});
    }
    const auto state = desc.isDepthStencil ? FrameGraphResourceState::DepthWrite : FrameGraphResourceState::RenderTarget;
    auto result = use(a_pass, a_resource, FrameGraphAccess::Write, state);
    if (result.has_value())
    {
        m_passes[a_pass.index].uses.back().attachment = a_attachment;
    }
    return result;
}

/// @brief 現在の Pass に描画先を登録する
Result<void> FrameGraphBuilder::write_attachment(FrameGraphResourceHandle a_resource, FrameGraphAttachment a_attachment)
{
    if (!m_currentPass)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphBuilder.attachment.no_pass"});
    }
    return write_attachment(*m_currentPass, a_resource, a_attachment);
}

/// @brief 既存の副作用を誤って落とさないよう明示した Pass のみ除外候補にする
Result<void> FrameGraphBuilder::allow_pass_culling(FrameGraphPassHandle a_pass)
{
    if (!owns(a_pass))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.culling.handle"});
    }
    m_passes[a_pass.index].allowsCulling = true;
    return Result<void>::success();
}

/// @brief 宣言中の Pass に対して除外を許可する
Result<void> FrameGraphBuilder::allow_pass_culling()
{
    if (!m_currentPass)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphBuilder.culling.no_pass"});
    }
    return allow_pass_culling(*m_currentPass);
}

/// @brief Queue 並行実行を優先する提出計画を選ぶ
void FrameGraphBuilder::set_async_compute_enabled(bool a_isEnabled) noexcept
{
    m_isAsyncComputeEnabled = a_isEnabled;
}

/// @brief Graph が出力として保持する Texture に限定する
Result<FrameGraphResourceHandle> FrameGraphBuilder::get_export_target(std::string_view a_name) const
{
    auto texture = get_texture(a_name);
    if (texture.has_value())
    {
        const auto &resource = m_resources[texture.try_value()->index];
        if (!resource.isImported && !resource.restoreFinalState)
        {
            return Result<FrameGraphResourceHandle>::failure(
                {ErrorCategory::InvalidArgument, "FrameGraphBuilder.export.transient"});
        }
    }
    return texture;
}

/// @brief describe_resources の期間だけ現在の Pass を設定する
void FrameGraphBuilder::begin_pass(FrameGraphPassHandle a_pass) noexcept
{
    m_currentPass = a_pass;
}

/// @brief 別 Pass への Resource 宣言の漏出を防ぐ
void FrameGraphBuilder::end_pass() noexcept
{
    m_currentPass.reset();
}

/// @brief Hazard 以外の実行順制約を後から追加する
Result<void> FrameGraphBuilder::depends_on(FrameGraphPassHandle a_pass, FrameGraphPassHandle a_before)
{
    if (!owns(a_pass) || !owns(a_before) || a_pass.index == a_before.index)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraphBuilder.depends_on.handle"});
    }
    const std::pair dependency{a_before.index, a_pass.index};
    if (std::find(m_dependencies.begin(), m_dependencies.end(), dependency) != m_dependencies.end())
    {
        return Result<void>::success();
    }
    try
    {
        m_dependencies.push_back(dependency);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "FrameGraphBuilder.depends_on.allocation"});
    }
}

/// @brief 宣言順の Hazard と明示依存を整列し、Transient の初回 Write と寿命を確定する
Result<FrameGraphPlan> FrameGraphBuilder::build() const
{
    using PlanResult = Result<FrameGraphPlan>;
    try
    {
        const std::size_t passCount = m_passes.size();
        // Plan に残らない依存グラフだけを Frame の一時領域に置く
        CpuScratch scratch(CpuMemoryUse::Frame);
        std::pmr::vector<std::pmr::vector<bool>> edges(passCount, scratch.resource());
        for (auto &row : edges)
        {
            row.resize(passCount, false);
        }
        // 利用側が明示した Pass 間の依存を有向辺へ反映する
        for (const auto &[before, after] : m_dependencies)
        {
            edges[before][after] = true;
        }

        // 同じ Resource の Write に接する Access は宣言順を守り、Read 同士だけ並べ替えを許す
        struct AccessRecord final
        {
            std::uint32_t passIndex = 0;
            FrameGraphAccess access = FrameGraphAccess::Read;
            FrameGraphResourceState state = FrameGraphResourceState::Common;
        };
        std::pmr::vector<std::pmr::vector<AccessRecord>> accesses(m_resources.size(), scratch.resource());
        // Resource ごとに、宣言順の読込み・書込み一覧を集める
        for (const auto &pass : m_passes)
        {
            for (const auto &use : pass.uses)
            {
                accesses[use.resource.index].push_back({pass.handle.index, use.access, use.state});
            }
        }
        for (const auto &resourceAccesses : accesses)
        {
            for (std::size_t earlier = 0; earlier < resourceAccesses.size(); ++earlier)
            {
                for (std::size_t later = earlier + 1; later < resourceAccesses.size(); ++later)
                {
                    const auto &first = resourceAccesses[earlier];
                    const auto &second = resourceAccesses[later];
                    // 書込み・状態変更・並行不可の読込みに順序依存を追加する
                    if (first.access == FrameGraphAccess::Write || second.access == FrameGraphAccess::Write ||
                        first.state != second.state ||
                        !can_parallel_read(m_passes[first.passIndex].queue, m_passes[second.passIndex].queue,
                                           first.state))
                    {
                        edges[first.passIndex][second.passIndex] = true;
                    }
                }
            }
        }

        // 各 Pass の未解決の先行依存数を数える
        std::pmr::vector<std::size_t> indegree(passCount, 0, scratch.resource());
        for (std::size_t before = 0; before < passCount; ++before)
        {
            for (std::size_t after = 0; after < passCount; ++after)
            {
                indegree[after] += edges[before][after] ? 1 : 0;
            }
        }
        std::pmr::vector<bool> emitted(passCount, false, scratch.resource());
        std::vector<FrameGraphPassPlan> ordered;
        ordered.reserve(passCount);
        // 先行依存がなくなった Pass を宣言順に取り出す
        for (std::size_t order = 0; order < passCount; ++order)
        {
            std::size_t next = passCount;
            for (std::size_t index = 0; index < passCount; ++index)
            {
                if (!emitted[index] && indegree[index] == 0)
                {
                    next = index;
                    break;
                }
            }
            // 取り出せる Pass がない場合は依存の循環として拒否する
            if (next == passCount)
            {
                return PlanResult::failure({ErrorCategory::InvalidState, "FrameGraphBuilder.build.cycle"});
            }
            emitted[next] = true;
            FrameGraphPassPlan pass = m_passes[next];
            // 確定した依存を Plan に残し、後続の未解決数を減らす
            for (std::size_t before = 0; before < passCount; ++before)
            {
                if (edges[before][next])
                {
                    pass.dependencies.push_back(m_passes[before].handle);
                }
                if (edges[next][before])
                {
                    --indegree[before];
                }
            }
            ordered.push_back(std::move(pass));
        }

        // 循環を検証してから不要な Pass を取り除き、除外済みの使用が寿命を延ばさないようにする
        auto resolved = resolve_outputs(ordered, m_resources, m_dependencies);
        if (!resolved.has_value())
        {
            return PlanResult::failure(*resolved.try_error());
        }

        // 実行順を基準に Resource の初回使用と最終使用を計算する
        auto resources = m_resources;
        for (std::size_t order = 0; order < ordered.size(); ++order)
        {
            for (const auto &use : ordered[order].uses)
            {
                auto &resource = resources[use.resource.index];
                resource.isWritten = resource.isWritten || use.access == FrameGraphAccess::Write;
                resource.needsRenderTarget =
                    resource.needsRenderTarget || use.state == FrameGraphResourceState::RenderTarget;
                resource.needsDepthStencil = resource.needsDepthStencil ||
                                             use.state == FrameGraphResourceState::DepthRead ||
                                             use.state == FrameGraphResourceState::DepthWrite;
                resource.needsUnorderedAccess =
                    resource.needsUnorderedAccess || use.state == FrameGraphResourceState::UnorderedAccess;
                if (resource.infersUsage)
                {
                    if (resource.kind == GpuResourceKind::Buffer)
                    {
                        resource.bufferDesc.isUnorderedAccess = resource.needsUnorderedAccess;
                    }
                    else
                    {
                        resource.textureDesc.isRenderTarget = resource.needsRenderTarget;
                        resource.textureDesc.isShaderReadable |= use.state == FrameGraphResourceState::ShaderRead ||
                                                                 use.state == FrameGraphResourceState::PixelShaderRead ||
                                                                 use.state == FrameGraphResourceState::NonPixelShaderRead;
                    }
                }
                // 明示指定の一時 Texture は無効な使用を物理割り当てより前に拒否する。
                // 外部 Texture は実行時に借りた Resource の実際の Flag が検証対象となる。
                if (!resource.isImported && !resource.infersUsage && resource.kind == GpuResourceKind::Texture2D)
                {
                    const bool samples = use.state == FrameGraphResourceState::ShaderRead ||
                                         use.state == FrameGraphResourceState::PixelShaderRead ||
                                         use.state == FrameGraphResourceState::NonPixelShaderRead;
                    if ((resource.needsRenderTarget && !resource.textureDesc.isRenderTarget) ||
                        (samples && !resource.textureDesc.isShaderReadable))
                    {
                        return PlanResult::failure(
                            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.build.texture_flags"});
                    }
                }
                if (!resource.firstUse)
                {
                    if (!resource.isImported && (use.access != FrameGraphAccess::Write ||
                                                  (use.attachment && use.attachment->load == FrameGraphLoad::Preserve)))
                    {
                        return PlanResult::failure(
                            {ErrorCategory::InvalidState, "FrameGraphBuilder.build.uninitialized_read"});
                    }
                    resource.firstUse = order;
                    resource.firstUseState = use.state;
                }
                resource.lastUse = order;
            }
        }

        // Pass 開始前に State を合わせ、同じ UAV State の依存する Access だけを同期する
        std::vector<FrameGraphResourceState> currentStates;
        currentStates.reserve(resources.size());
        // 各 Resource の初期状態から状態追跡を開始する
        for (const auto &resource : resources)
        {
            currentStates.push_back(resource.initialState);
        }
        std::vector<std::optional<FrameGraphAccess>> previousAccess(resources.size());
        std::vector<FrameGraphBarrierPlan> initialBarriers;
        for (std::size_t order = 0; order < ordered.size(); ++order)
        {
            auto &pass = ordered[order];
            // Pass が要求する状態と直前の状態を Resource ごとに照合する
            for (const auto &use : pass.uses)
            {
                const std::size_t index = use.resource.index;
                const auto &resource = resources[index];
                const auto before = currentStates[index];
                if (!is_same_state(before, use.state))
                {
                    // Parallel Read は最初の Reader に遷移を持たせず、直前の依存 Producer または
                    // 全 Queue に先行する Graphics 区間で State を確定する
                    bool hasParallelReader = false;
                    if (use.access == FrameGraphAccess::Read)
                    {
                        // 後続 Queue に同じ状態で読む Pass があるかを探す
                        for (std::size_t later = order + 1; later < ordered.size(); ++later)
                        {
                            const auto next = std::find_if(ordered[later].uses.begin(), ordered[later].uses.end(),
                                                           [&use](const FrameGraphUse &a_next)
                                                           { return a_next.resource.index == use.resource.index; });
                            if (next == ordered[later].uses.end())
                                continue;
                            if (next->access != FrameGraphAccess::Read || next->state != use.state)
                                break;
                            hasParallelReader = hasParallelReader || ordered[later].queue != pass.queue;
                        }
                    }
                    // 遷移内容を作り、実行可能な Queue と依存位置へ配置する
                    const auto barrier =
                        FrameGraphBarrierPlan{FrameGraphBarrierKind::Transition, use.resource, before, use.state};
                    if (resource.firstUse == order && (hasParallelReader || !supports_queue_state(pass.queue, before)))
                    {
                        initialBarriers.push_back(barrier);
                    }
                    else if (hasParallelReader)
                    {
                        // 直前の State の使用を終えた全 Pass に依存する最後の Producer へ移す
                        std::size_t previous = order;
                        while (previous > 0)
                        {
                            --previous;
                            if (std::any_of(ordered[previous].uses.begin(), ordered[previous].uses.end(),
                                            [&use](const FrameGraphUse &a_previous)
                                            { return a_previous.resource.index == use.resource.index; }))
                                break;
                        }
                        if (!supports_queue_state(ordered[previous].queue, use.state))
                        {
                            // Copy Producer が Shader State を生成できない場合は最初の Reader が
                            // Common から遷移し、残りの Reader はその遷移を含む提出完了を待つ
                            pass.barriersBefore.push_back(barrier);
                            for (std::size_t later = order + 1; later < ordered.size(); ++later)
                            {
                                const auto next = std::find_if(ordered[later].uses.begin(), ordered[later].uses.end(),
                                                               [&use](const auto &a_next)
                                                               { return a_next.resource.index == use.resource.index; });
                                if (next == ordered[later].uses.end())
                                    continue;
                                if (next->access != FrameGraphAccess::Read || next->state != use.state)
                                    break;
                                ordered[later].dependencies.push_back(pass.handle);
                            }
                        }
                        else
                        {
                            // 直前の Read 群の全 Queue が完了してから共有 State を変更する
                            for (std::size_t earlier = 0; earlier < previous; ++earlier)
                            {
                                if (std::any_of(ordered[earlier].uses.begin(), ordered[earlier].uses.end(),
                                                [&use](const auto &a_previous)
                                                { return a_previous.resource.index == use.resource.index; }))
                                    ordered[previous].dependencies.push_back(ordered[earlier].handle);
                            }
                            ordered[previous].barriersAfter.push_back(barrier);
                        }
                    }
                    else
                    {
                        pass.barriersBefore.push_back(barrier);
                    }
                }
                else if (use.state == FrameGraphResourceState::UnorderedAccess && previousAccess[index] &&
                         (*previousAccess[index] == FrameGraphAccess::Write || use.access == FrameGraphAccess::Write))
                {
                    pass.barriersBefore.push_back(
                        {FrameGraphBarrierKind::UnorderedAccess, use.resource, use.state, use.state});
                }
                currentStates[index] = use.state;
                previousAccess[index] = use.access;
            }
            // 最終使用直後に戻し、次の Alias Resource を有効化する前に State を確定する
            for (const auto &use : pass.uses)
            {
                const std::size_t index = use.resource.index;
                const auto &resource = resources[index];
                const auto nextPass =
                    std::find_if(ordered.begin() + order + 1, ordered.end(),
                                 [&use](const FrameGraphPassPlan &a_candidate)
                                 {
                                     return std::any_of(a_candidate.uses.begin(), a_candidate.uses.end(),
                                                        [&use](const FrameGraphUse &a_nextUse)
                                                        { return a_nextUse.resource.index == use.resource.index; });
                                 });
                // Copy Queue との境界では Common を経由し、各 Queue の遷移を自分の List に記録する
                const bool copyBoundary =
                    (pass.queue == QueueType::Copy &&
                     (nextPass == ordered.end() || nextPass->queue != QueueType::Copy)) ||
                    (nextPass != ordered.end() && pass.queue != nextPass->queue && nextPass->queue == QueueType::Copy);
                const bool queueBoundary =
                    nextPass != ordered.end() && !supports_queue_state(nextPass->queue, currentStates[index]);
                const bool lastTransientUse = !resource.isImported && resource.lastUse == order;
                // 複数 Queue の Reader が残る可能性のある Resource は全 Queue 合流後に戻す
                const bool hasOtherQueueReader =
                    use.access == FrameGraphAccess::Read &&
                    std::any_of(ordered.begin(), ordered.end(),
                                [&use, &pass](const auto &a_candidate)
                                {
                                    return a_candidate.queue != pass.queue &&
                                           can_parallel_read(pass.queue, a_candidate.queue, use.state) &&
                                           std::any_of(a_candidate.uses.begin(), a_candidate.uses.end(),
                                                       [&use](const auto &a_other)
                                                       {
                                                           return a_other.resource.index == use.resource.index &&
                                                                  a_other.access == FrameGraphAccess::Read &&
                                                                  a_other.state == use.state;
                                                       });
                                });
                const auto after =
                    copyBoundary || queueBoundary ? FrameGraphResourceState::Common : resource.initialState;
                if ((copyBoundary || queueBoundary || (lastTransientUse && !hasOtherQueueReader)) &&
                    !is_same_state(currentStates[index], after))
                {
                    // Release Barrier が並列 Reader の完了に先行しないよう、全先行 Reader を待つ
                    if (use.access == FrameGraphAccess::Read)
                    {
                        for (std::size_t earlier = 0; earlier < order; ++earlier)
                        {
                            if (ordered[earlier].queue == pass.queue)
                                continue;
                            const bool hasEarlierRead =
                                std::any_of(ordered[earlier].uses.begin(), ordered[earlier].uses.end(),
                                            [&use](const auto &a_previous)
                                            {
                                                return a_previous.resource.index == use.resource.index &&
                                                       a_previous.access == FrameGraphAccess::Read;
                                            });
                            if (hasEarlierRead &&
                                std::none_of(pass.dependencies.begin(), pass.dependencies.end(),
                                             [&ordered, earlier](const auto &a_dependency)
                                             { return a_dependency.index == ordered[earlier].handle.index; }))
                                pass.dependencies.push_back(ordered[earlier].handle);
                        }
                    }
                    pass.barriersAfter.push_back(
                        {FrameGraphBarrierKind::Transition, use.resource, currentStates[index], after});
                    currentStates[index] = after;
                }
            }
        }
        std::vector<FrameGraphBarrierPlan> finalBarriers;
        // Graph 終了時に外部資源と再利用する資源を指定の最終状態へ戻す
        for (std::size_t index = 0; index < resources.size(); ++index)
        {
            const auto &resource = resources[index];
            if ((resource.isImported || resource.restoreFinalState || resource.lastUse) &&
                !is_same_state(currentStates[index], resource.finalState))
            {
                finalBarriers.push_back(
                    {FrameGraphBarrierKind::Transition, resource.handle, currentStates[index], resource.finalState});
            }
        }

        // Pool の Read Lease は State も不変のときだけ並行利用できる
        for (const auto &pass : ordered)
        {
            for (const auto &use : pass.uses)
                if (use.state == FrameGraphResourceState::UnorderedAccess)
                    resources[use.resource.index].needsExclusiveStateAccess = true;
            for (const auto &barrier : pass.barriersBefore)
                resources[barrier.resource.index].needsExclusiveStateAccess = true;
            for (const auto &barrier : pass.barriersAfter)
                resources[barrier.resource.index].needsExclusiveStateAccess = true;
        }
        for (const auto &barrier : initialBarriers)
            resources[barrier.resource.index].needsExclusiveStateAccess = true;
        for (const auto &barrier : finalBarriers)
            resources[barrier.resource.index].needsExclusiveStateAccess = true;

        // 初回使用順に処理し、最後の使用が次の初回使用より前の Slot だけを再利用する
        std::vector<std::uint32_t> transientIndices;
        // 未使用資源と外部資源を除き、一時配置の対象だけを集める
        for (std::uint32_t index = 0; index < resources.size(); ++index)
        {
            if (!resources[index].isImported && resources[index].firstUse && !resources[index].frameBufferSize)
            {
                transientIndices.push_back(index);
            }
        }
        // 初回使用が早い Resource から Heap の共有候補を選ぶ
        std::stable_sort(transientIndices.begin(), transientIndices.end(),
                         [&resources](std::uint32_t a_left, std::uint32_t a_right)
                         { return resources[a_left].firstUse < resources[a_right].firstUse; });
        std::vector<FrameGraphAliasSlotPlan> slots;
        for (std::uint32_t index : transientIndices)
        {
            const auto &resource = resources[index];
            // 複数 Queue にまたがる利用は途中の Alias 再利用から除外する
            const auto usesMultipleQueues = [&ordered](const FrameGraphResourcePlan &a_resource)
            {
                std::optional<QueueType> firstQueue;
                for (const auto &pass : ordered)
                {
                    if (std::any_of(pass.uses.begin(), pass.uses.end(), [&a_resource](const auto &a_use)
                                    { return a_use.resource.index == a_resource.handle.index; }))
                    {
                        if (firstQueue && *firstQueue != pass.queue)
                            return true;
                        firstQueue = pass.queue;
                    }
                }
                return false;
            };
            // 同じ Heap 種類で使用期間の重ならない Slot を探す
            auto available =
                std::find_if(slots.begin(), slots.end(),
                             [this, &resources, &ordered, &resource, &usesMultipleQueues](const auto &a_slot)
                             {
                                 const auto &last = resources[a_slot.resources.back().index];
                                 const bool isSameTextureHeap =
                                     resource.kind != GpuResourceKind::Texture2D ||
                                     last.textureDesc.isRenderTarget == resource.textureDesc.isRenderTarget &&
                                         last.textureDesc.isDepthStencil == resource.textureDesc.isDepthStencil;
                                 // Queue を跨ぐ Resource の終了遷移は最終合流に置くため、途中 Alias 再利用を行わない
                                 return resource.allowsAliasing && last.allowsAliasing &&
                                        (!m_isAsyncComputeEnabled ||
                                         ordered[*last.lastUse].queue == ordered[*resource.firstUse].queue) &&
                                        !usesMultipleQueues(resource) && !usesMultipleQueues(last) &&
                                        a_slot.kind == resource.kind && isSameTextureHeap &&
                                        *last.lastUse < *resource.firstUse;
                             });
            // 共有できる Slot がなければ専用の配置単位を追加する
            if (available == slots.end())
            {
                slots.push_back({resource.kind, {resource.handle}});
            }
            else
            {
                available->resources.push_back(resource.handle);
            }
        }
        // Alias Slot の再利用は Resource Hazard がなくても GPU の実行順を要求する
        // 同じ領域の再利用にも、旧利用者の GPU 完了を保証する依存を付ける
        for (const auto &slot : slots)
        {
            for (std::size_t index = 1; index < slot.resources.size(); ++index)
            {
                const auto &previous = resources[slot.resources[index - 1].index];
                const auto &next = resources[slot.resources[index].index];
                auto &dependencies = ordered[*next.firstUse].dependencies;
                const auto before = ordered[*previous.lastUse].handle;
                if (std::none_of(dependencies.begin(), dependencies.end(),
                                 [before](FrameGraphPassHandle a_handle) { return a_handle.index == before.index; }))
                {
                    dependencies.push_back(before);
                }
                // 実行順の最後の Reader だけでは他 Queue の Reader 完了を保証できない
                for (std::size_t order = *previous.firstUse; order <= *previous.lastUse; ++order)
                {
                    const bool usesPrevious = std::any_of(ordered[order].uses.begin(), ordered[order].uses.end(),
                                                          [&previous](const auto &a_use)
                                                          { return a_use.resource.index == previous.handle.index; });
                    if (usesPrevious &&
                        std::none_of(dependencies.begin(), dependencies.end(), [&ordered, order](const auto &a_handle)
                                     { return a_handle.index == ordered[order].handle.index; }))
                        dependencies.push_back(ordered[order].handle);
                }
            }
        }
        if (m_isAsyncComputeEnabled)
        {
            schedule_submissions(ordered, passCount);
        }
        std::uint64_t planId = g_nextPlanId.load(std::memory_order_relaxed);
        while (planId != (std::numeric_limits<std::uint64_t>::max)() &&
               !g_nextPlanId.compare_exchange_weak(planId, planId + 1, std::memory_order_relaxed))
        {
        }
        if (planId == (std::numeric_limits<std::uint64_t>::max)())
        {
            return PlanResult::failure({ErrorCategory::Fatal, "FrameGraphBuilder.plan_id_exhausted"});
        }
        // 実行順・Resource 寿命・配置共有・遷移を一つの不変 Plan として返す
        auto submissions = build_submissions(ordered, passCount, !initialBarriers.empty());
        return PlanResult::success(FrameGraphPlan(std::move(ordered), std::move(resources), std::move(slots),
                                                  std::move(finalBarriers), std::move(initialBarriers), planId, passCount,
                                                  std::move(submissions)));
    }
    catch (const std::bad_alloc &)
    {
        return PlanResult::failure({ErrorCategory::PlatformFailure, "FrameGraphBuilder.build.allocation"});
    }
}

/// @brief 宣言済み Pass 数を返す
std::size_t FrameGraphBuilder::pass_count() const noexcept
{
    return m_passes.size();
}

/// @brief 失敗時は既存 Resource Index を変えずに論理形状だけ追加する
Result<FrameGraphResourceHandle> FrameGraphBuilder::add_resource(FrameGraphResourcePlan a_resource)
{
    if (m_resources.size() >= (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidState, "FrameGraphBuilder.add_resource.exhausted"});
    }
    if (!a_resource.name.empty() &&
        std::any_of(m_resources.begin(), m_resources.end(), [&a_resource](const FrameGraphResourcePlan &a_existing)
                    { return a_existing.name == a_resource.name; }))
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::InvalidArgument, "FrameGraphBuilder.add_resource.duplicate_name"});
    }
    const FrameGraphResourceHandle handle{m_graphId, static_cast<std::uint32_t>(m_resources.size())};
    a_resource.handle = handle;
    try
    {
        m_resources.push_back(std::move(a_resource));
        return Result<FrameGraphResourceHandle>::success(handle);
    }
    catch (const std::bad_alloc &)
    {
        return Result<FrameGraphResourceHandle>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraphBuilder.add_resource.allocation"});
    }
}

/// @brief Graph ID と Resource Index の両方を検証する
bool FrameGraphBuilder::owns(FrameGraphResourceHandle a_handle) const noexcept
{
    return a_handle.graphId == m_graphId && a_handle.graphId != 0 && a_handle.index < m_resources.size();
}

/// @brief Graph ID と Pass Index の両方を検証する
bool FrameGraphBuilder::owns(FrameGraphPassHandle a_handle) const noexcept
{
    return a_handle.graphId == m_graphId && a_handle.graphId != 0 && a_handle.index < m_passes.size();
}
} // namespace cue
