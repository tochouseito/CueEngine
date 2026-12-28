#include <FrameGraph/FrameGraph.h>

#include <memory>
#include <new>
#include <utility>

#include <RHI/CommandCompletion.h>

namespace cue
{
namespace
{
/// @brief 通常 Pass と同じ依存・寿命・Barrier 計算に外部出力の全体 Copy を含める
class ExportTexturePass final : public FrameGraphPass
{
  public:
    /// @brief Build 前は名前だけを所有し、先行 Pass の setup 後に実体を解決する
    ExportTexturePass(std::string a_source, std::string a_destination, QueueType a_queue)
        : m_sourceName(std::move(a_source)), m_destinationName(std::move(a_destination)),
          m_name("Export." + m_destinationName), m_queue(a_queue)
    {
    }

    /// @brief コピー先を計測から識別できる名前を返す
    [[nodiscard]] const char *name() const noexcept override
    {
        return m_name.c_str();
    }

    /// @brief 呼出側が選んだ記録先を返す
    [[nodiscard]] QueueType type() const noexcept override
    {
        return m_queue;
    }

    /// @brief Backend の記録を始める前に形状の不一致を拒否する
    [[nodiscard]] Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto source = a_builder.get_texture(m_sourceName);
        auto destination = a_builder.get_export_target(m_destinationName);
        if (!source.has_value() || !destination.has_value())
        {
            return Result<void>::failure(!source.has_value() ? *source.try_error() : *destination.try_error());
        }
        m_source = source.take_value();
        m_destination = destination.take_value();
        const auto from = a_builder.texture_desc(m_source);
        const auto to = a_builder.texture_desc(m_destination);
        if (!from.has_value() || !to.has_value() || from.try_value()->width != to.try_value()->width ||
            from.try_value()->height != to.try_value()->height ||
            from.try_value()->mipLevels != to.try_value()->mipLevels ||
            from.try_value()->format != to.try_value()->format)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.export_texture2d.shape"});
        }
        return Result<void>::success();
    }

    /// @brief Copy 完了まで転送元と転送先の領域を保持する
    [[nodiscard]] Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto read = a_builder.use(m_source, FrameGraphAccess::Read, FrameGraphResourceState::CopySource);
        if (!read.has_value())
        {
            return read;
        }
        return a_builder.use(m_destination, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination);
    }

    /// @brief 出力先の所有権を移さずに各描画枠の内容を転送する
    [[nodiscard]] Result<void> execute(FrameGraphContext &a_context) override
    {
        return a_context.copy_texture2d(m_source, m_destination);
    }

  private:
    std::string m_sourceName;
    std::string m_destinationName;
    std::string m_name;
    QueueType m_queue;
    FrameGraphResourceHandle m_source;
    FrameGraphResourceHandle m_destination;
};
} // namespace

/// @brief 記録中に有効な借用情報を保持する
FrameGraphContext::FrameGraphContext(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_frameIndex,
                                     ICommandContext &a_command) noexcept
    : m_width(a_width), m_height(a_height), m_frameIndex(a_frameIndex), m_command(&a_command)
{
}

/// @brief Graph の幅を返す
std::uint32_t FrameGraphContext::width() const noexcept
{
    return m_width;
}

/// @brief Graph の高さを返す
std::uint32_t FrameGraphContext::height() const noexcept
{
    return m_height;
}

/// @brief 描画枠の Index を返す
std::uint32_t FrameGraphContext::frame_index() const noexcept
{
    return m_frameIndex;
}

/// @brief 記録中の Command を返す
ICommandContext &FrameGraphContext::command_context() const noexcept
{
    return *m_command;
}

/// @brief 非対応 Backend では Depth Clear を記録しない
Result<void> FrameGraphContext::clear_depth(FrameGraphResourceHandle, float)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.clear_depth.unsupported"});
}

/// @brief 未初期化の Placed Resource を誤って使用しないよう未対応の破棄を拒否する
Result<void> FrameGraphContext::discard_attachment(FrameGraphResourceHandle)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.discard_attachment.unsupported"});
}

/// @brief 非対応 Backend では複数描画先を記録しない
Result<void> FrameGraphContext::set_render_targets(FrameGraphResourceHandle, FrameGraphResourceHandle)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.set_render_targets.unsupported"});
}

/// @brief 単一 Color Target は既存 Backend の実装を再利用する
Result<void> FrameGraphContext::set_render_targets(std::span<const FrameGraphResourceHandle> a_colors,
                                                   FrameGraphResourceHandle a_depth)
{
    if (a_colors.size() == 1)
    {
        return set_render_targets(a_colors.front(), a_depth);
    }
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.set_render_targets.unsupported"});
}

/// @brief 非対応の Backend では Buffer SRV を記録しない
Result<void> FrameGraphContext::bind_buffer_srv(FrameGraphResourceHandle, std::uint32_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.bind_buffer_srv.unsupported"});
}

/// @brief 非対応の Backend では Buffer UAV を記録しない
Result<void> FrameGraphContext::bind_buffer_uav(FrameGraphResourceHandle, std::uint32_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.bind_buffer_uav.unsupported"});
}

/// @brief 非対応の Backend では Root Constants を記録しない
Result<void> FrameGraphContext::set_root_constants(std::uint32_t, std::span<const std::uint32_t>)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.set_root_constants.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::set_graphics_pipeline(PipelineStateHandle)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.set_graphics_pipeline.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::set_compute_pipeline(PipelineStateHandle)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.set_compute_pipeline.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::set_viewport_scissor(std::uint32_t, std::uint32_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.set_viewport_scissor.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::copy_upload_buffer(const IGpuResource &, FrameGraphResourceHandle, std::uint64_t,
                                                   std::uint64_t, std::uint64_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.copy_upload_buffer.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::bind_external_buffer_srv(const IGpuResource &, std::uint32_t, std::uint64_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.bind_external_buffer_srv.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::bind_mesh(const MeshDrawRange &, MeshVertexOrigin)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.bind_mesh.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::draw_indexed_instanced(std::uint32_t, std::uint32_t, std::uint32_t,
                                                       std::int32_t, std::uint32_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.draw_indexed_instanced.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::execute_indirect(const FrameGraphMeshCommands &)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.execute_indirect.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::draw_instanced(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.draw_instanced.unsupported"});
}

/// @brief 非対応の Backend では Command を変更せず失敗する
Result<void> FrameGraphContext::dispatch(std::uint32_t, std::uint32_t, std::uint32_t)
{
    return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraphContext.dispatch.unsupported"});
}

/// @brief 通常は各 Frame で Pass を実行する
bool FrameGraphPass::is_enabled() const noexcept
{
    return true;
}

/// @brief 空でない Builder と寸法だけを受け付ける
Result<std::unique_ptr<FrameGraph>> FrameGraph::create(std::unique_ptr<FrameGraphBuilder> a_builder,
                                                       std::uint32_t a_width, std::uint32_t a_height)
{
    if (!a_builder || a_builder->pass_count() != 0 || a_width == 0 || a_height == 0)
    {
        return Result<std::unique_ptr<FrameGraph>>::failure({ErrorCategory::InvalidArgument, "FrameGraph.create"});
    }
    try
    {
        return Result<std::unique_ptr<FrameGraph>>::success(
            std::make_unique<FrameGraph>(CreateToken{}, std::move(a_builder), a_width, a_height));
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::unique_ptr<FrameGraph>>::failure(
            {ErrorCategory::PlatformFailure, "FrameGraph.create.allocation"});
    }
}

/// @brief Builder と寸法の所有を開始する
FrameGraph::FrameGraph(CreateToken, std::unique_ptr<FrameGraphBuilder> a_builder, std::uint32_t a_width,
                       std::uint32_t a_height) noexcept
    : m_builder(std::move(a_builder)), m_width(a_width), m_height(a_height)
{
}

/// @brief Build 後の追加を拒否し、Pass を所有する
Result<void> FrameGraph::add_pass(std::unique_ptr<FrameGraphPass> a_pass)
{
    if (!a_pass || !a_pass->name() || a_pass->name()[0] == '\0' || m_buildAttempted)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.add_pass"});
    }
    try
    {
        m_passes.push_back(std::move(a_pass));
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "FrameGraph.add_pass.allocation"});
    }
}

Result<void> FrameGraph::reserve_output(std::unique_ptr<FrameGraphPass> a_pass, DisplayRect a_viewport)
{
    if (m_buildAttempted || m_outputViewport.width || !a_pass || !a_viewport.width || !a_viewport.height)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.reserve_output"});
    }
    m_outputPass = std::move(a_pass);
    m_outputViewport = a_viewport;
    return Result<void>::success();
}

Result<void> FrameGraph::begin_output()
{
    if (m_buildAttempted)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.begin_output"});
    }
    if (!m_outputPass)
    {
        return Result<void>::success();
    }
    auto added = add_pass(std::move(m_outputPass));
    if (!added.has_value())
    {
        m_outputViewport = {};
    }
    return added;
}

/// @brief 外部出力を通常の追加 Pass として所有する
Result<void> FrameGraph::export_texture2d(std::string a_source, std::string a_destination, QueueType a_queue)
{
    if (a_source.empty() || a_destination.empty() || a_source == a_destination ||
        (a_queue != QueueType::Graphics && a_queue != QueueType::Copy))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.export_texture2d"});
    }
    try
    {
        return add_pass(std::make_unique<ExportTexturePass>(std::move(a_source), std::move(a_destination), a_queue));
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "FrameGraph.export_texture2d.allocation"});
    }
}

/// @brief Legacy と同じ二段階の Pass 宣言を既存の Plan Builder へ渡す
Result<void> FrameGraph::build(const frameGraphBuildProgress &a_progress)
{
    if (!m_builder || m_buildAttempted)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.build"});
    }
    m_builder->m_isBuildingPipelines = true;
    // Pass の setup と使用宣言を Build の一回限りの処理として実行する
    auto result = Result<void>::success();
    try
    {
        result = build_passes(a_progress);
    }
    catch (const std::bad_alloc &)
    {
        result = Result<void>::failure({ErrorCategory::PlatformFailure, "FrameGraph.build.allocation"});
    }
    m_builder->m_isBuildingPipelines = false;
    if (!result.has_value())
    {
        // Build に失敗した場合は途中生成した Pipeline 類を退役させる
        auto cleanup = m_builder->release_build_pipelines();
        if (!cleanup.has_value())
        {
            return cleanup;
        }
    }
    return result;
}

/// @brief 各 Pass の生成依頼と Access 宣言から一度だけ Plan を確定する
Result<void> FrameGraph::build_passes(const frameGraphBuildProgress &a_progress)
{
    if (m_buildAttempted || !m_builder || m_passes.empty() || m_outputPass)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.build"});
    }
    m_buildAttempted = true;
    // 無効 Pass がある場合は setup による Resource 宣言を始めずに Build を拒否する
    for (const auto &pass : m_passes)
    {
        if (!pass->is_enabled())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.build.disabled_pass"});
        }
    }
    std::size_t completedPasses = 0;
    if (a_progress && !a_progress(completedPasses, m_passes.size()))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.build.canceled"});
    }
    for (const auto &pass : m_passes)
    {
        // Pass に共有資源の取得と生成仕様の宣言を依頼する
        auto setupResult = pass->setup(*m_builder);
        if (!setupResult.has_value())
        {
            return setupResult;
        }
        // Pass の名前と Queue 種類を論理計画へ登録する
        auto handleResult = m_builder->add_pass(pass->name(), pass->type());
        if (!handleResult.has_value())
        {
            return Result<void>::failure(*handleResult.try_error());
        }
        m_builder->begin_pass(handleResult.take_value());
        // 現在の Pass に読込み・書込み・要求状態を宣言させる
        auto describeResult = pass->describe_resources(*m_builder);
        m_builder->end_pass();
        if (!describeResult.has_value())
        {
            return describeResult;
        }
        ++completedPasses;
        // 作成中の Native PSO は中断できないため、次の Pass の生成へ進む前に取消を確認する
        if (a_progress && !a_progress(completedPasses, m_passes.size()))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.build.canceled"});
        }
    }
    // 依存関係・寿命・Barrier の計画を確定する
    auto planResult = m_builder->build();
    if (!planResult.has_value())
    {
        return Result<void>::failure(*planResult.try_error());
    }
    m_plan.emplace(planResult.take_value());
    return Result<void>::success();
}

/// @brief Build 後に有効状態が変わっても Command 提出前に拒否する
Result<void> FrameGraph::validate_enabled() const
{
    if (!m_plan)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.validate_enabled.plan"});
    }
    for (const auto &pass : m_plan->passes())
    {
        if (!m_passes[pass.handle.index]->is_enabled())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.validate_enabled.disabled_pass"});
        }
    }
    return Result<void>::success();
}

/// @brief 描画先の全体初期化と破棄を宣言どおり Pass の前後に記録する
Result<void> FrameGraph::execute_pass(std::size_t a_order, FrameGraphContext &a_context) const
{
    if (!m_plan || a_order >= m_plan->passes().size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "FrameGraph.execute_pass.order"});
    }
    const auto &planned = m_plan->passes()[a_order];
    auto &pass = *m_passes[planned.handle.index];
    if (!pass.is_enabled() || planned.queue != a_context.command_context().type())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "FrameGraph.execute_pass.context"});
    }
    // 対応する Backend と Pass だけが開始・終了操作をまとめて記録する
    if (pass.allows_native_render_pass() && a_context.begin_native_render_pass())
    {
        struct RenderPassScope final
        {
            FrameGraphContext &context;
            ~RenderPassScope()
            {
                context.end_native_render_pass();
            }
        } scope{a_context};
        return pass.execute(a_context);
    }
    for (const auto &use : planned.uses)
    {
        if (!use.attachment || use.attachment->load == FrameGraphLoad::Preserve)
        {
            continue;
        }
        const auto &desc = m_plan->resources()[use.resource.index].textureDesc;
        auto load = use.attachment->load == FrameGraphLoad::Discard
                        ? a_context.discard_attachment(use.resource)
                        : desc.isDepthStencil ? a_context.clear_depth(use.resource, desc.clearDepth)
                                              : a_context.clear_render_target(use.resource, desc.clearColor);
        if (!load.has_value())
        {
            return load;
        }
    }
    auto result = pass.execute(a_context);
    if (!result.has_value())
    {
        return result;
    }
    for (const auto &use : planned.uses)
    {
        if (use.attachment && use.attachment->store == FrameGraphStore::Discard)
        {
            auto discard = a_context.discard_attachment(use.resource);
            if (!discard.has_value())
            {
                return discard;
            }
        }
    }
    return Result<void>::success();
}

/// @brief Pool の Lease を提出後の完了点へ移し、Backend Owner へ共有する
Result<std::shared_ptr<ICommandCompletion>> FrameGraph::execute(std::uint32_t a_frameIndex, ICommandPool &a_commandPool,
                                                                IQueueContext &a_queue, IFrameGraphRecorder &a_recorder,
                                                                std::function<bool()> a_shouldCancel)
{
    using CompletionResult = Result<std::shared_ptr<ICommandCompletion>>;
    if (!m_plan || a_queue.type() != QueueType::Graphics)
    {
        return CompletionResult::failure({ErrorCategory::InvalidState, "FrameGraph.execute"});
    }
    auto enabledResult = validate_enabled();
    if (!enabledResult.has_value())
    {
        return CompletionResult::failure(*enabledResult.try_error());
    }
    for (const auto &pass : m_plan->passes())
    {
        if (pass.queue != a_queue.type())
        {
            return CompletionResult::failure({ErrorCategory::InvalidState, "FrameGraph.execute.queue"});
        }
    }
    // 実行対象の Queue 種類に対応する Command を借用する
    auto acquireResult = a_commandPool.acquire(a_queue.type());
    if (!acquireResult.has_value())
    {
        return CompletionResult::failure(*acquireResult.try_error());
    }
    auto command = acquireResult.take_value();
    // Recorder に物理資源の解決と Pass の記録を委譲する
    auto recordResult = a_recorder.record(a_frameIndex, *command);
    if (!recordResult.has_value())
    {
        a_recorder.discard_unsubmitted(a_frameIndex);
        return CompletionResult::failure(*recordResult.try_error());
    }
    if (a_shouldCancel && a_shouldCancel())
    {
        a_recorder.discard_unsubmitted(a_frameIndex);
        return CompletionResult::success({});
    }
    // 記録成功後に CommandList を閉じる
    auto closeResult = command->close();
    if (!closeResult.has_value())
    {
        a_recorder.discard_unsubmitted(a_frameIndex);
        return CompletionResult::failure(*closeResult.try_error());
    }
    std::shared_ptr<SharedCommandCompletion> completion;
    try
    {
        completion = std::make_shared<SharedCommandCompletion>();
    }
    catch (const std::bad_alloc &)
    {
        a_recorder.discard_unsubmitted(a_frameIndex);
        return CompletionResult::failure({ErrorCategory::PlatformFailure, "FrameGraph.execute.allocation"});
    }
    // 閉じた Command を Queue へ提出し、完了点の所有権を受け取る
    auto submitResult = a_commandPool.submit(a_queue, *command);
    if (!submitResult.has_value())
    {
        return CompletionResult::failure(*submitResult.try_error());
    }
    completion->set(submitResult.take_value());
    // 提出済み資源の寿命を GPU 完了点へ結び付ける
    auto markResult = a_recorder.mark_submitted(a_frameIndex, completion);
    if (!markResult.has_value())
    {
        // 寿命の登録に失敗しても GPU 完了前に資源を返さない
        auto waitResult = completion->wait();
        if (!waitResult.has_value())
        {
            return CompletionResult::failure(*waitResult.try_error());
        }
        return CompletionResult::failure(*markResult.try_error());
    }
    notify_frame_submitted(a_frameIndex);
    return CompletionResult::success(std::move(completion));
}

void FrameGraph::notify_frame_submitted(std::uint32_t a_frameIndex) noexcept
{
    if (m_plan)
    {
        for (const auto &pass : m_plan->passes())
        {
            m_passes[pass.handle.index]->on_frame_submitted(a_frameIndex);
        }
    }
}

/// @brief Build 済みの場合だけ Plan を公開する
const FrameGraphPlan *FrameGraph::plan() const noexcept
{
    return m_plan ? &*m_plan : nullptr;
}

/// @brief Plan の識別子と Index を検証して Pass を返す
FrameGraphPass *FrameGraph::pass(FrameGraphPassHandle a_handle) const noexcept
{
    if (!m_plan || a_handle.index >= m_passes.size())
    {
        return nullptr;
    }
    for (const auto &planned : m_plan->passes())
    {
        if (planned.handle.index == a_handle.index && planned.handle.graphId == a_handle.graphId)
        {
            return m_passes[a_handle.index].get();
        }
    }
    return nullptr;
}

/// @brief Graph の幅を返す
std::uint32_t FrameGraph::width() const noexcept
{
    return m_width;
}

/// @brief Graph の高さを返す
std::uint32_t FrameGraph::height() const noexcept
{
    return m_height;
}
} // namespace cue
