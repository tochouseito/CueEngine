#include <FrameGraph/FrameGraphBuilder.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

namespace
{
/// @brief 未使用の依存鎖を除外し、外部出力・明示依存・副作用を残して寿命を再計算する
bool check_live_passes()
{
    using namespace cue;
    auto created = FrameGraphBuilder::create();
    if (!created.has_value())
    {
        return false;
    }
    auto builder = created.take_value();
    auto unused = builder->create_inferred_buffer("Scratch", 1024);
    auto color = builder->create_inferred_texture2d("Color", {16, 16});
    auto external = builder->import_texture2d("Output", {16, 16}, FrameGraphResourceState::Common,
                                              FrameGraphResourceState::Common);
    auto seed = builder->add_pass("Seed");
    auto dead = builder->add_pass("Dead");
    auto prerequisite = builder->add_pass("Explicit");
    auto overwritten = builder->add_pass("Overwritten");
    auto writer = builder->add_pass("Writer");
    auto sink = builder->add_pass("Output");
    auto observed = builder->add_pass("SideEffect");
    if (!unused.has_value() || !color.has_value() || !external.has_value() || !seed.has_value() || !dead.has_value() ||
        !prerequisite.has_value() || !overwritten.has_value() || !writer.has_value() || !sink.has_value() ||
        !observed.has_value() || builder->allow_pass_culling().has_value())
    {
        return false;
    }
    for (auto pass : {*seed.try_value(), *dead.try_value(), *prerequisite.try_value(), *overwritten.try_value(),
                      *writer.try_value(), *sink.try_value()})
    {
        if (!builder->allow_pass_culling(pass).has_value())
        {
            return false;
        }
    }
    const auto scratch = unused.take_value();
    const auto target = color.take_value();
    const auto output = external.take_value();
    const auto draw = writer.take_value();
    const auto present = sink.take_value();
    if (!builder->use(seed.take_value(), scratch, FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !builder->use(dead.take_value(), scratch, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead)
             .has_value() ||
        !builder->write_attachment(overwritten.take_value(), target, {FrameGraphLoad::Clear}).has_value() ||
        !builder->write_attachment(draw, target, {FrameGraphLoad::Discard}).has_value() ||
        !builder->depends_on(draw, prerequisite.take_value()).has_value() ||
        !builder->use(present, target, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead).has_value() ||
        !builder->use(present, output, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination).has_value())
    {
        return false;
    }
    auto built = builder->build();
    if (!built.has_value())
    {
        return false;
    }
    const auto plan = built.take_value();
    const auto &passes = plan.passes();
    const auto &desc = plan.resources()[target.index];
    return plan.declared_pass_count() == 7 && passes.size() == 4 && passes[0].name == "Explicit" &&
           passes[1].handle.index == draw.index && passes[1].dependencies.size() == 1 &&
           passes[1].dependencies.front().index == passes[0].handle.index &&
           passes[1].uses.front().attachment->store == FrameGraphStore::Preserve &&
           passes[2].dependencies.size() == 1 && passes[2].dependencies.front().index == draw.index &&
           passes[3].name == "SideEffect" && !plan.resources()[scratch.index].firstUse && plan.alias_slots().size() == 1 &&
           desc.firstUse == 1 && desc.lastUse == 2 && desc.firstUseState == FrameGraphResourceState::RenderTarget &&
           desc.textureDesc.isRenderTarget && desc.textureDesc.isShaderReadable;
}

/// @brief Depth の最初の Preserve と Discard 後の読み出しを拒否し、使い捨て出力を判定する
bool check_attachments()
{
    using namespace cue;
    auto created = FrameGraphBuilder::create();
    if (!created.has_value())
    {
        return false;
    }
    auto builder = created.take_value();
    auto depth = builder->create_inferred_texture2d("Depth", {16, 16, 1, GpuTextureFormat::D32Float});
    auto color = builder->create_inferred_texture2d("Color", {16, 16});
    auto write = builder->add_pass("Write");
    auto read = builder->add_pass("Read");
    if (!depth.has_value() || !color.has_value() || !write.has_value() || !read.has_value())
    {
        return false;
    }
    const auto z = depth.take_value();
    const auto target = color.take_value();
    const auto writer = write.take_value();
    const auto reader = read.take_value();
    if (!builder->write_attachment(writer, z, {FrameGraphLoad::Clear}).has_value() ||
        !builder->write_attachment(writer, target, {FrameGraphLoad::Clear, FrameGraphStore::Discard}).has_value())
    {
        return false;
    }
    auto first = builder->build();
    if (!first.has_value() ||
        first.try_value()->passes().front().uses.front().attachment->store != FrameGraphStore::Discard ||
        !builder->use(reader, z, FrameGraphAccess::Read, FrameGraphResourceState::ShaderRead).has_value())
    {
        return false;
    }
    auto second = builder->build();
    if (!second.has_value() || !second.try_value()->resources()[z.index].textureDesc.isShaderReadable ||
        second.try_value()->passes().front().uses.front().attachment->store != FrameGraphStore::Preserve ||
        !builder->use(reader, target, FrameGraphAccess::Read, FrameGraphResourceState::CopySource).has_value() ||
        builder->build().has_value())
    {
        return false;
    }
    auto fresh = FrameGraphBuilder::create();
    if (!fresh.has_value())
    {
        return false;
    }
    auto invalid = fresh.take_value();
    auto transient = invalid->create_inferred_texture2d("Color", {8, 8});
    auto pass = invalid->add_pass("Preserve");
    return transient.has_value() && pass.has_value() &&
           invalid->write_attachment(pass.take_value(), transient.take_value(), {FrameGraphLoad::Preserve}).has_value() &&
           !invalid->build().has_value();
}

/// @brief 独立した Graphics 処理を Compute の Fence 待ちより先に提出できることを確認する
bool check_async_schedule()
{
    using namespace cue;
    auto created = FrameGraphBuilder::create();
    if (!created.has_value())
    {
        return false;
    }
    auto builder = created.take_value();
    builder->set_async_compute_enabled(true);
    auto uploaded = builder->import_buffer("Upload", {64, GpuMemoryUsage::Upload});
    auto readback = builder->import_buffer("Readback", {64, GpuMemoryUsage::Readback});
    auto indirect = builder->create_inferred_buffer("Indirect", 64);
    auto scratch = builder->create_inferred_buffer("ComputeScratch", 64);
    auto staging = builder->create_inferred_buffer("GraphicsScratch", 64);
    auto compute = builder->add_pass("Classify", QueueType::Compute);
    auto independent = builder->add_pass("Independent");
    auto consumer = builder->add_pass("Draw");
    auto consumer2 = builder->add_pass("Draw2");
    if (!uploaded.has_value() || !readback.has_value() || !indirect.has_value() || !scratch.has_value() ||
        !staging.has_value() || !compute.has_value() || !independent.has_value() || !consumer.has_value() ||
        !consumer2.has_value())
    {
        return false;
    }
    const auto producer = compute.take_value();
    const auto args = indirect.take_value();
    if (!builder->use(producer, args, FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess).has_value() ||
        !builder->use(producer, scratch.take_value(), FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !builder->use(independent.take_value(), staging.take_value(), FrameGraphAccess::Write,
                      FrameGraphResourceState::CopyDestination).has_value() ||
        !builder->use(consumer.take_value(), args, FrameGraphAccess::Read, FrameGraphResourceState::IndirectArgument)
             .has_value() ||
        !builder->use(consumer2.take_value(), args, FrameGraphAccess::Read, FrameGraphResourceState::IndirectArgument)
             .has_value())
    {
        return false;
    }
    auto built = builder->build();
    if (!built.has_value())
    {
        return false;
    }
    const auto plan = built.take_value();
    const auto &schedule = plan.submissions();
    return schedule.ranges.size() == 3 && schedule.ranges[0].queue == QueueType::Compute &&
           schedule.lastCompute == 0 && !schedule.lastCopy && !schedule.usesSingleGraphics &&
           schedule.ranges[1].waits.empty() && schedule.ranges[2].passCount == 2 &&
           schedule.ranges[2].waits.size() == 1 && schedule.ranges[2].waits.front().producer == 0 &&
           plan.resources()[args.index].bufferDesc.isUnorderedAccess &&
           plan.resources()[uploaded.try_value()->index].initialState == FrameGraphResourceState::GenericRead &&
           plan.resources()[readback.try_value()->index].initialState == FrameGraphResourceState::CopyDestination &&
           plan.alias_slots().size() == 3 && plan.passes().size() == 4 && plan.passes()[1].dependencies.empty() &&
           plan.passes()[2].startsSubmission && !plan.passes()[3].startsSubmission;
}
/// @brief 128 Pass の同じ依存鎖で、従来の区間探索と確定済み区間の参照結果を比較する
bool check_submission_ranges()
{
    using namespace cue;
    auto created = FrameGraphBuilder::create();
    if (!created.has_value())
    {
        return false;
    }
    auto builder = created.take_value();
    FrameGraphPassHandle previous{};
    for (int index = 0; index < 128; ++index)
    {
        auto pass = builder->add_pass("Pass" + std::to_string(index),
                                      index % 16 < 8 ? QueueType::Graphics : QueueType::Compute);
        if (!pass.has_value() || (index && !builder->depends_on(*pass.try_value(), previous).has_value()))
        {
            return false;
        }
        previous = pass.take_value();
    }
    auto built = builder->build();
    if (!built.has_value())
    {
        return false;
    }
    const auto plan = built.take_value();
    const auto &passes = plan.passes();
    if (passes.size() != 128 || plan.submissions().ranges.size() != 16 || plan.submissions().lastCompute != 15)
    {
        return false;
    }
    for (const bool reuse : {false, true})
    {
        std::size_t waits = 0;
        std::size_t searches = 0;
        std::size_t ranges = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int iteration = 0; iteration < 1000; ++iteration)
        {
            if (reuse)
            {
                for (const auto &range : plan.submissions().ranges)
                {
                    ++ranges;
                    waits += range.waits.size();
                }
                continue;
            }
            for (std::size_t first = 0; first < passes.size();)
            {
                auto end = first + 1;
                while (end < passes.size() && passes[end].queue == passes[first].queue && !passes[end].startsSubmission)
                {
                    ++end;
                }
                ++ranges;
                for (auto index = first; index < end; ++index)
                {
                    for (const auto producer : passes[index].dependencies)
                    {
                        ++searches;
                        if (std::none_of(passes.begin() + first, passes.begin() + index,
                                         [&](const auto &a_pass) { return a_pass.handle.index == producer.index; }))
                        {
                            ++waits;
                        }
                    }
                }
                first = end;
            }
        }
        const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start);
        std::printf("schedule x1000 reuse=%d ranges=%zu waits=%zu searches=%zu us=%.2f\n",
                    reuse, ranges, waits, searches, elapsed.count());
        if (ranges != 16000 || waits != 15000 || searches != (reuse ? 0U : 127000U))
        {
            return false;
        }
    }
    return true;
}
} // namespace

/// @brief 依存順、寿命、Graph 境界、未初期化読み取りと循環を検証する
int main()
{
    if (!check_live_passes())
    {
        return 47;
    }
    if (!check_attachments())
    {
        return 48;
    }
    if (!check_submission_ranges())
    {
        return 50;
    }
    if (!check_async_schedule())
    {
        return 49;
    }
    auto builderResult = cue::FrameGraphBuilder::create();
    auto foreignResult = cue::FrameGraphBuilder::create();
    if (!builderResult.has_value() || !foreignResult.has_value())
    {
        return 1;
    }
    auto builder = builderResult.take_value();
    auto foreign = foreignResult.take_value();
    if (builder->create_transient_buffer({0}).has_value() ||
        builder->create_transient_buffer({64, cue::GpuMemoryUsage::Upload}).has_value() ||
        builder->create_transient_texture2d({0, 4}).has_value() ||
        builder->import_texture2d({4, 0}, cue::FrameGraphResourceState::Common, cue::FrameGraphResourceState::Common)
            .has_value() ||
        builder->add_pass("").has_value())
    {
        return 2;
    }

    auto bufferResult = builder->create_transient_buffer({64});
    auto textureResult = builder->create_transient_texture2d({4, 4});
    auto externalResult =
        builder->import_texture2d({4, 4}, cue::FrameGraphResourceState::Present, cue::FrameGraphResourceState::Present);
    auto unusedResult = builder->create_transient_buffer({128});
    auto foreignResourceResult = foreign->create_transient_buffer({64});
    auto foreignPassResult = foreign->add_pass("Foreign");
    if (!bufferResult.has_value() || !textureResult.has_value() || !externalResult.has_value() ||
        !unusedResult.has_value() || !foreignResourceResult.has_value() || !foreignPassResult.has_value())
    {
        return 3;
    }
    const auto buffer = bufferResult.take_value();
    const auto texture = textureResult.take_value();
    const auto external = externalResult.take_value();
    const auto unused = unusedResult.take_value();
    const auto foreignResource = foreignResourceResult.take_value();
    const auto foreignPass = foreignPassResult.take_value();

    auto seedResult = builder->add_pass("Seed");
    auto drawResult = builder->add_pass("Draw");
    auto finishResult = builder->add_pass("Finish");
    if (!seedResult.has_value() || !drawResult.has_value() || !finishResult.has_value())
    {
        return 4;
    }
    const auto seed = seedResult.take_value();
    const auto draw = drawResult.take_value();
    const auto finish = finishResult.take_value();
    if (builder->use(foreignPass, buffer, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination)
            .has_value() ||
        builder->use(seed, foreignResource, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination)
            .has_value() ||
        builder
            ->use(seed, {buffer.graphId, 999}, cue::FrameGraphAccess::Write,
                  cue::FrameGraphResourceState::CopyDestination)
            .has_value() ||
        builder->depends_on(seed, foreignPass).has_value() || builder->depends_on(seed, seed).has_value())
    {
        return 5;
    }
    if (!builder->use(seed, buffer, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination)
             .has_value() ||
        builder->use(seed, buffer, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource).has_value() ||
        !builder->use(draw, buffer, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource)
             .has_value() ||
        !builder->use(draw, texture, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination)
             .has_value() ||
        !builder->use(finish, texture, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource)
             .has_value() ||
        !builder->use(finish, external, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination)
             .has_value())
    {
        return 6;
    }
    auto planResult = builder->build();
    if (!planResult.has_value())
    {
        return 7;
    }
    auto plan = planResult.take_value();
    if (plan.passes().size() != 3 || plan.passes()[0].handle.index != seed.index ||
        plan.passes()[1].handle.index != draw.index || plan.passes()[2].handle.index != finish.index ||
        plan.resources()[buffer.index].firstUse != 0 || plan.resources()[buffer.index].lastUse != 1 ||
        plan.resources()[texture.index].firstUse != 1 || plan.resources()[texture.index].lastUse != 2 ||
        plan.resources()[external.index].firstUse != 2 || !plan.resources()[external.index].isImported ||
        plan.resources()[unused.index].firstUse.has_value() || plan.resources()[unused.index].lastUse.has_value())
    {
        return 8;
    }
    if (plan.passes()[1].dependencies.size() != 1 || plan.passes()[1].dependencies[0].index != seed.index ||
        plan.passes()[2].dependencies.size() != 1 || plan.passes()[2].dependencies[0].index != draw.index)
    {
        return 9;
    }
    if (plan.passes()[0].barriersBefore.size() != 1 ||
        plan.passes()[0].barriersBefore[0].before != cue::FrameGraphResourceState::Common ||
        plan.passes()[0].barriersBefore[0].after != cue::FrameGraphResourceState::CopyDestination ||
        plan.passes()[1].barriersBefore.size() != 2 ||
        plan.passes()[1].barriersBefore[0].resource.index != buffer.index ||
        plan.passes()[1].barriersBefore[0].before != cue::FrameGraphResourceState::CopyDestination ||
        plan.passes()[1].barriersBefore[0].after != cue::FrameGraphResourceState::CopySource ||
        plan.passes()[2].barriersBefore.size() != 2 ||
        plan.passes()[2].barriersBefore[1].before != cue::FrameGraphResourceState::Present ||
        plan.passes()[0].barriersAfter.size() != 0 || plan.passes()[1].barriersAfter.size() != 1 ||
        plan.passes()[1].barriersAfter[0].resource.index != buffer.index ||
        plan.passes()[1].barriersAfter[0].before != cue::FrameGraphResourceState::CopySource ||
        plan.passes()[1].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        plan.passes()[2].barriersAfter.size() != 1 ||
        plan.passes()[2].barriersAfter[0].resource.index != texture.index ||
        plan.passes()[2].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        plan.final_barriers().size() != 1 || plan.final_barriers()[0].resource.index != external.index ||
        plan.final_barriers()[0].before != cue::FrameGraphResourceState::CopyDestination ||
        plan.final_barriers()[0].after != cue::FrameGraphResourceState::Present)
    {
        return 21;
    }

    // Build 後に宣言を追加しても既存 Plan は Snapshot のまま残る
    auto overwriteResult = builder->add_pass("Overwrite");
    if (!overwriteResult.has_value())
    {
        return 10;
    }
    const auto overwrite = overwriteResult.take_value();
    if (!builder->use(overwrite, buffer, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination)
             .has_value())
    {
        return 11;
    }
    auto extendedResult = builder->build();
    if (!extendedResult.has_value() || plan.passes().size() != 3 || plan.resources()[buffer.index].lastUse != 1)
    {
        return 12;
    }
    auto extended = extendedResult.take_value();
    if (extended.passes().size() != 4 || extended.resources()[buffer.index].lastUse != 3 ||
        extended.passes()[3].dependencies.size() != 2 || extended.passes()[3].dependencies[0].index != seed.index ||
        extended.passes()[3].dependencies[1].index != draw.index)
    {
        return 13;
    }

    auto uninitializedResult = cue::FrameGraphBuilder::create();
    if (!uninitializedResult.has_value())
    {
        return 14;
    }
    auto uninitialized = uninitializedResult.take_value();
    auto uninitializedResourceResult = uninitialized->create_transient_buffer({64});
    auto readerResult = uninitialized->add_pass("ReadFirst");
    if (!uninitializedResourceResult.has_value() || !readerResult.has_value() ||
        !uninitialized
             ->use(readerResult.take_value(), uninitializedResourceResult.take_value(), cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::CopySource)
             .has_value() ||
        uninitialized->build().has_value())
    {
        return 15;
    }

    // 明示した制約で宣言順と異なる整列ができ、循環は Build 時に拒否する
    auto reorderResult = cue::FrameGraphBuilder::create();
    if (!reorderResult.has_value())
    {
        return 16;
    }
    auto reorder = reorderResult.take_value();
    auto laterResult = reorder->add_pass("Later");
    auto earlierResult = reorder->add_pass("Earlier");
    if (!laterResult.has_value() || !earlierResult.has_value())
    {
        return 17;
    }
    const auto later = laterResult.take_value();
    const auto earlier = earlierResult.take_value();
    if (!reorder->depends_on(later, earlier).has_value())
    {
        return 18;
    }
    auto reorderedResult = reorder->build();
    if (!reorderedResult.has_value() || reorderedResult.try_value()->passes()[0].handle.index != earlier.index ||
        reorderedResult.try_value()->passes()[1].handle.index != later.index)
    {
        return 19;
    }
    if (!reorder->depends_on(earlier, later).has_value() || reorder->build().has_value())
    {
        return 20;
    }

    // UAV の Read 同士は同期せず、Write を挟む Access だけ Barrier を追加する
    auto uavBuilderResult = cue::FrameGraphBuilder::create();
    if (!uavBuilderResult.has_value())
    {
        return 22;
    }
    auto uavBuilder = uavBuilderResult.take_value();
    auto uavResourceResult = uavBuilder->import_buffer({64}, cue::FrameGraphResourceState::UnorderedAccess,
                                                       cue::FrameGraphResourceState::Common);
    if (!uavResourceResult.has_value() ||
        uavBuilder
            ->import_buffer({64, cue::GpuMemoryUsage::Upload}, cue::FrameGraphResourceState::Common,
                            cue::FrameGraphResourceState::Common)
            .has_value() ||
        uavBuilder
            ->import_texture2d({4, 4}, cue::FrameGraphResourceState::GenericRead, cue::FrameGraphResourceState::Common)
            .has_value())
    {
        return 23;
    }
    const auto uavResource = uavResourceResult.take_value();
    auto readAResult = uavBuilder->add_pass("ReadA");
    auto readBResult = uavBuilder->add_pass("ReadB");
    auto writeResult = uavBuilder->add_pass("Write");
    auto readCResult = uavBuilder->add_pass("ReadC");
    auto copyResult = uavBuilder->add_pass("Copy");
    if (!readAResult.has_value() || !readBResult.has_value() || !writeResult.has_value() || !readCResult.has_value() ||
        !copyResult.has_value())
    {
        return 24;
    }
    const auto readA = readAResult.take_value();
    const auto readB = readBResult.take_value();
    const auto write = writeResult.take_value();
    const auto readC = readCResult.take_value();
    const auto copy = copyResult.take_value();
    if (uavBuilder->use(readA, uavResource, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopySource)
            .has_value() ||
        uavBuilder->use(readA, uavResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::RenderTarget)
            .has_value() ||
        uavBuilder->use(readA, uavResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::Present)
            .has_value() ||
        !uavBuilder->use(readA, uavResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !uavBuilder->use(readB, uavResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !uavBuilder
             ->use(write, uavResource, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !uavBuilder->use(readC, uavResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !uavBuilder->use(copy, uavResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource)
             .has_value())
    {
        return 25;
    }
    auto uavPlanResult = uavBuilder->build();
    if (!uavPlanResult.has_value())
    {
        return 26;
    }
    const auto uavPlan = uavPlanResult.take_value();
    if (!uavPlan.passes()[0].barriersBefore.empty() || !uavPlan.passes()[1].barriersBefore.empty() ||
        uavPlan.passes()[2].barriersBefore.size() != 1 ||
        uavPlan.passes()[2].barriersBefore[0].kind != cue::FrameGraphBarrierKind::UnorderedAccess ||
        uavPlan.passes()[3].barriersBefore.size() != 1 ||
        uavPlan.passes()[3].barriersBefore[0].kind != cue::FrameGraphBarrierKind::UnorderedAccess ||
        uavPlan.passes()[4].barriersBefore.size() != 1 ||
        uavPlan.passes()[4].barriersBefore[0].kind != cue::FrameGraphBarrierKind::Transition ||
        uavPlan.final_barriers().size() != 1 ||
        uavPlan.final_barriers()[0].after != cue::FrameGraphResourceState::Common)
    {
        return 27;
    }
    // Compute の ShaderRead は Pixel Bit を含めず、同 State の Graphics/Compute Read は並列にする
    auto parallelBuilderResult = cue::FrameGraphBuilder::create();
    if (!parallelBuilderResult.has_value())
        return 30;
    auto parallel = parallelBuilderResult.take_value();
    auto parallelResourceResult =
        parallel->import_buffer({64}, cue::FrameGraphResourceState::Common, cue::FrameGraphResourceState::Common);
    auto computeReadResult = parallel->add_pass("ComputeRead", cue::QueueType::Compute);
    auto graphicsReadResult = parallel->add_pass("GraphicsRead");
    auto writerResult = parallel->add_pass("Writer");
    if (!parallelResourceResult.has_value() || !computeReadResult.has_value() || !graphicsReadResult.has_value() ||
        !writerResult.has_value())
        return 31;
    const auto parallelResource = parallelResourceResult.take_value();
    const auto computeRead = computeReadResult.take_value();
    const auto graphicsRead = graphicsReadResult.take_value();
    const auto writer = writerResult.take_value();
    if (parallel
            ->use(computeRead, parallelResource, cue::FrameGraphAccess::Read,
                  cue::FrameGraphResourceState::PixelShaderRead)
            .has_value() ||
        !parallel
             ->use(computeRead, parallelResource, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::ShaderRead)
             .has_value() ||
        !parallel
             ->use(graphicsRead, parallelResource, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::NonPixelShaderRead)
             .has_value() ||
        !parallel
             ->use(writer, parallelResource, cue::FrameGraphAccess::Write,
                   cue::FrameGraphResourceState::CopyDestination)
             .has_value())
        return 32;
    auto parallelPlanResult = parallel->build();
    if (!parallelPlanResult.has_value())
        return 33;
    const auto parallelPlan = parallelPlanResult.take_value();
    if (parallelPlan.initial_barriers().size() != 1 ||
        parallelPlan.initial_barriers()[0].after != cue::FrameGraphResourceState::NonPixelShaderRead ||
        parallelPlan.passes()[0].uses[0].state != cue::FrameGraphResourceState::NonPixelShaderRead ||
        !parallelPlan.passes()[0].dependencies.empty() || !parallelPlan.passes()[1].dependencies.empty() ||
        !parallelPlan.passes()[0].barriersBefore.empty() || !parallelPlan.passes()[1].barriersBefore.empty() ||
        parallelPlan.passes()[2].dependencies.size() != 2 || !parallelPlan.resources()[0].isWritten)
        return 34;

    // RenderTarget から Compute へ渡す場合は Graphics 側で Common に戻してから Non-Pixel へ遷移する
    auto handoffResult = cue::FrameGraphBuilder::create();
    if (!handoffResult.has_value())
        return 35;
    auto handoff = handoffResult.take_value();
    auto handoffTextureResult = handoff->create_inferred_texture2d("Handoff", {4, 4});
    auto renderResult = handoff->add_pass("Render");
    auto computeResult = handoff->add_pass("Compute", cue::QueueType::Compute);
    if (!handoffTextureResult.has_value() || !renderResult.has_value() || !computeResult.has_value())
        return 36;
    auto handoffTexture = handoffTextureResult.take_value();
    if (!handoff
             ->use(renderResult.take_value(), handoffTexture, cue::FrameGraphAccess::Write,
                   cue::FrameGraphResourceState::RenderTarget)
             .has_value() ||
        !handoff
             ->use(computeResult.take_value(), handoffTexture, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::NonPixelShaderRead)
             .has_value())
        return 37;
    auto handoffPlan = handoff->build();
    if (!handoffPlan.has_value() || handoffPlan.try_value()->passes()[0].barriersAfter.size() != 1 ||
        handoffPlan.try_value()->passes()[0].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        handoffPlan.try_value()->passes()[1].barriersBefore[0].before != cue::FrameGraphResourceState::Common ||
        handoffPlan.try_value()->passes()[1].dependencies.size() != 1)
        return 38;
    // 並列 Reader の後で Copy へ渡す Release は、全 Reader が終わってから行う
    auto releaseResult = cue::FrameGraphBuilder::create();
    if (!releaseResult.has_value())
        return 39;
    auto release = releaseResult.take_value();
    auto releasedResource = release->import_buffer({64}, cue::FrameGraphResourceState::NonPixelShaderRead,
                                                   cue::FrameGraphResourceState::Common);
    auto releaseGraphics = release->add_pass("GraphicsRead");
    auto releaseCompute = release->add_pass("ComputeRead", cue::QueueType::Compute);
    auto releaseCopy = release->add_pass("CopyRead", cue::QueueType::Copy);
    if (!releasedResource.has_value() || !releaseGraphics.has_value() || !releaseCompute.has_value() ||
        !releaseCopy.has_value())
        return 40;
    const auto released = releasedResource.take_value();
    if (!release
             ->use(releaseGraphics.take_value(), released, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::NonPixelShaderRead)
             .has_value() ||
        !release
             ->use(releaseCompute.take_value(), released, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::NonPixelShaderRead)
             .has_value() ||
        !release
             ->use(releaseCopy.take_value(), released, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::CopySource)
             .has_value())
        return 41;
    auto releasePlan = release->build();
    if (!releasePlan.has_value() || releasePlan.try_value()->passes()[1].dependencies.size() != 1 ||
        releasePlan.try_value()->passes()[1].dependencies[0].index != 0 ||
        releasePlan.try_value()->passes()[1].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        releasePlan.try_value()->passes()[2].dependencies.size() != 2 ||
        releasePlan.try_value()->resources()[0].isWritten ||
        !releasePlan.try_value()->resources()[0].needsExclusiveStateAccess)
        return 42;

    // UAV は Read 宣言でも書込み可能 State なので Queue を跨いで並列利用しない
    auto exclusiveResult = cue::FrameGraphBuilder::create();
    if (!exclusiveResult.has_value())
        return 43;
    auto exclusive = exclusiveResult.take_value();
    auto exclusiveResource = exclusive->import_buffer({64}, cue::FrameGraphResourceState::UnorderedAccess,
                                                      cue::FrameGraphResourceState::Common);
    auto exclusiveGraphics = exclusive->add_pass("GraphicsUavRead");
    auto exclusiveCompute = exclusive->add_pass("ComputeUavRead", cue::QueueType::Compute);
    if (!exclusiveResource.has_value() || !exclusiveGraphics.has_value() || !exclusiveCompute.has_value())
        return 44;
    const auto exclusiveHandle = exclusiveResource.take_value();
    if (!exclusive
             ->use(exclusiveGraphics.take_value(), exclusiveHandle, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::UnorderedAccess)
             .has_value() ||
        !exclusive
             ->use(exclusiveCompute.take_value(), exclusiveHandle, cue::FrameGraphAccess::Read,
                   cue::FrameGraphResourceState::UnorderedAccess)
             .has_value())
        return 45;
    auto exclusivePlan = exclusive->build();
    if (!exclusivePlan.has_value() || exclusivePlan.try_value()->passes()[1].dependencies.size() != 1 ||
        !exclusivePlan.try_value()->resources()[0].needsExclusiveStateAccess)
        return 46;
    return 0;
}
