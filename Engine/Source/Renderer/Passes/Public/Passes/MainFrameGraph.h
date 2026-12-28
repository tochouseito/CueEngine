#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <utility>

#include <FrameGraph/FrameGraphPerformance.h>
#include <Passes/ClearFinalColorPass.h>
#include <Passes/PresentToSwapChainPass.h>

namespace cue
{
/// @brief Clear と表示の間に Pass を追加する Backend 非依存の設定 Callback
///
/// 初回構築時と Resize 時に、それぞれの呼出 Thread で実行される。毎回新しい Pass を作る
using frameGraphConfigure = std::function<Result<void>(FrameGraph &, FrameGraphResourceHandle)>;

/// @brief Host が追加描画と最後の表示 Pass を選ぶ Backend 非依存の構築設定
///
/// displayPass の所有権は構築先へ移る。未指定なら標準の全画面表示を使う
/// Pass が借用する UI 等は Graph の停止と破棄より長く生存させる
/// displayPassFactory と Pass の setup は構築の呼出 Thread、旧 Pass の破棄は Resize の呼出 Thread で行われる
/// 呼出側は Graph の execute を静止させ、構築と Resize を直列化する
struct MainFrameGraphConfig final
{
    frameGraphConfigure configure;
    std::unique_ptr<FrameGraphPass> displayPass;
    // 再構築する Graph ごとに新しい Pass を渡す。displayPass 指定時は初回の実体を優先する
    // 生成した Pass の setup / describe_resources も構築の呼出 Thread で実行される
    std::function<std::unique_ptr<FrameGraphPass>()> displayPassFactory;
    // View ごとの Pass が可視性に応じて Clear する構成では既定 Clear を登録しない
    bool isFinalColorClearEnabled = true;
    DisplaySettings display;
    // 任意の描画機能を停止できたときだけ true を返し、configure から新しい Graph を組み直す
    std::function<bool(const Error &)> recoverBuild;
    // 未指定なら Backend の既定値を使い、0 は未使用 Buffer の保持を止める
    std::optional<std::uint64_t> reuseBudgetBytes;
};

/// @brief 表示 Pass を所有する Graph と、Backend が物理化する Resource Handle
struct FrameGraphComposition final
{
    std::unique_ptr<FrameGraph> graph;
    FrameGraphResourceHandle finalColor;
    FrameGraphResourceHandle backBuffer;
};

/// @brief FinalColorTexture、BackBuffer、Clear と表示 Pass を抽象層で組み立てる
///
/// 呼出側が Graph を一意所有し、Resource の物理化と Queue 提出は Backend が担う
/// 構築は同一 Thread で行い、失敗時は注入した Pass と途中生成物も破棄する
[[nodiscard]] inline Result<FrameGraphComposition> create_main_frame_graph(GpuTexture2DDesc a_colorDesc,
                                                                           const FrameGraphBuildContext &a_context,
                                                                           MainFrameGraphConfig a_config = {},
                                                                           const frameGraphBuildProgress &a_progress = {})
{
    using GraphResult = Result<FrameGraphComposition>;
    // FinalColor の宣言と生成用 Context を持つ Builder を用意する
    auto backDesc = a_colorDesc;
    const auto &display = a_config.display;
    const auto viewport = display_viewport(display, backDesc.width, backDesc.height);
    // ゲームの論理解像度を外部 BackBuffer から分離し、深度は 3D 側の寸法で計算する
    const auto extent = display.mode == DisplayMode::Borderless
        ? fit_display(display.width, display.height, display.aspectWidth, display.aspectHeight) : viewport;
    a_colorDesc.width = extent.width;
    a_colorDesc.height = extent.height;
    if (viewport.width != backDesc.width || viewport.height != backDesc.height)
    {
        backDesc.clearColor = {0, 0, 0, 1};
    }
    auto builderResult = FrameGraphBuilder::create_main(a_colorDesc, &a_context);
    if (!builderResult.has_value())
    {
        return GraphResult::failure(*builderResult.try_error());
    }
    auto builder = builderResult.take_value();
    const auto finalColor = builder->final_color();
    // Back Buffer は生成せず、外部 Texture として Present 状態で借用する
    auto backResult = builder->import_texture2d("BackBuffer", backDesc, FrameGraphResourceState::Present,
                                                FrameGraphResourceState::Present);
    if (!backResult.has_value())
    {
        return GraphResult::failure(*backResult.try_error());
    }
    const auto backBuffer = backResult.take_value();
    auto graphResult = FrameGraph::create(std::move(builder), a_colorDesc.width, a_colorDesc.height);
    if (!graphResult.has_value())
    {
        return GraphResult::failure(*graphResult.try_error());
    }
    auto graph = graphResult.take_value();
    try
    {
        // FinalColor の最初の書込みとして Clear Pass を先頭に置く
        const FrameGraphPass *clearPass = nullptr;
        if (a_config.isFinalColorClearEnabled)
        {
            auto clear = std::make_unique<ClearFinalColorPass>(a_colorDesc.clearColor);
            clearPass = clear.get();
            auto clearResult = graph->add_pass(std::move(clear));
            if (!clearResult.has_value())
            {
                return GraphResult::failure(*clearResult.try_error());
            }
        }
        // 拡大縮小を伴う標準表示だけは UI 直前に変換できるようにする。独自表示は従来どおり最後に置く
        const bool scalesOutput = !a_config.displayPass && !a_config.displayPassFactory &&
                                  (extent.width != viewport.width || extent.height != viewport.height);
        const FrameGraphPass *displayPass = nullptr;
        if (scalesOutput)
        {
            auto transform = std::make_unique<PresentToSwapChainPass>(viewport);
            displayPass = transform.get();
            auto reserved = graph->reserve_output(std::move(transform), viewport);
            if (!reserved.has_value())
            {
                return GraphResult::failure(*reserved.try_error());
            }
        }
        if (a_config.configure)
        {
            auto configureResult = a_config.configure(*graph, finalColor);
            if (!configureResult.has_value())
            {
                return GraphResult::failure(*configureResult.try_error());
            }
        }
        // Resize で新しい Handle を取得できるよう表示 Pass を Factory から生成する
        if (!a_config.displayPass && a_config.displayPassFactory)
        {
            a_config.displayPass = a_config.displayPassFactory();
            if (!a_config.displayPass)
            {
                return GraphResult::failure({ErrorCategory::InvalidState, "create_main_frame_graph.display_factory"});
            }
        }
        // 出力寸法での追加描画がなければ、予約した表示変換も通常どおり末尾で実行する
        const bool hasOverlay = graph->output_viewport().width != 0;
        if (!scalesOutput)
        {
            if (!a_config.displayPass)
            {
                a_config.displayPass = std::make_unique<PresentToSwapChainPass>(viewport);
            }
            displayPass = a_config.displayPass.get();
        }
        auto presentResult = scalesOutput ? graph->begin_output() : graph->add_pass(std::move(a_config.displayPass));
        if (!presentResult.has_value())
        {
            return GraphResult::failure(*presentResult.try_error());
        }
        auto buildResult = graph->build(a_progress);
        // 全 Pass の宣言後に論理実行計画を確定する
        if (!buildResult.has_value())
        {
            return GraphResult::failure(*buildResult.try_error());
        }
        const auto *plan = graph->plan();
        if (!plan || plan->passes().empty() ||
            (clearPass && (plan->passes().size() < 2 || graph->pass(plan->passes().front().handle) != clearPass)))
        {
            return GraphResult::failure({ErrorCategory::InvalidState, "create_main_frame_graph.plan"});
        }
        // 表示先は Graphics の BackBuffer 書込みとし、Present への復帰は Graph の終了 Barrier に任せる
        const auto &passes = plan->passes();
        const auto output = std::ranges::find_if(passes, [&](const auto &a_pass)
        {
            return graph->pass(a_pass.handle) == displayPass;
        });
        if (output == passes.end() || (!hasOverlay && output + 1 != passes.end()))
        {
            return GraphResult::failure({ErrorCategory::InvalidState, "create_main_frame_graph.plan"});
        }
        bool writesBackBuffer = false;
        for (const auto &use : output->uses)
        {
            if (use.resource.graphId == backBuffer.graphId && use.resource.index == backBuffer.index &&
                use.access == FrameGraphAccess::Write && use.state == FrameGraphResourceState::RenderTarget)
            {
                writesBackBuffer = true;
            }
        }
        if (output->queue != QueueType::Graphics || !writesBackBuffer)
        {
            return GraphResult::failure({ErrorCategory::InvalidArgument, "create_main_frame_graph.display"});
        }
        return GraphResult::success({std::move(graph), finalColor, backBuffer});
    }
    catch (const std::bad_alloc &)
    {
        return GraphResult::failure({ErrorCategory::PlatformFailure, "create_main_frame_graph.allocation"});
    }
    catch (...)
    {
        return GraphResult::failure({ErrorCategory::PlatformFailure, "create_main_frame_graph.callback.exception"});
    }
}
} // namespace cue
