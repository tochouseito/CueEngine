#include "EditorDiagnostics.h"

#include <algorithm>
#include <array>
#include <chrono>

#include <imgui.h>

#include <Profiler/TimingTrace.h>
#include <SceneRender/SceneRenderer.h>

namespace cue
{
namespace
{
/// @brief Sample がある CPU 区間の平均・p95・最大経過時間を ms で表示する
void show_timing(const char *a_name, const TimingStatistics &a_statistics)
{
    // 標本がある項目だけを時間値として表示する
    if (a_statistics.sampleCount)
    {
        ImGui::Text("%s: avg %.3f / p95 %.3f / max %.3f ms (%zu samples)", a_name,
                    std::chrono::duration<double, std::milli>(a_statistics.averageDuration).count(),
                    std::chrono::duration<double, std::milli>(a_statistics.p95Duration).count(),
                    std::chrono::duration<double, std::milli>(a_statistics.maxDuration).count(),
                    a_statistics.sampleCount);
    }
    else
    {
        ImGui::Text("%s: --", a_name);
    }
}
} // namespace

[[nodiscard]] Result<void> draw_editor_diagnostics(const FrameTimingInfo &a_frameTiming,
                                                   const ImGuiTimingInfo &a_uiTiming,
                                                   const MainFrameGraphPerformance &a_graphPerformance,
                                                   const InputLatencyInfo &a_inputLatency, const Project *a_project,
                                                   const Scene *a_scene, EditorLanguage a_language)
{
    const auto text = [a_language](const char *a_english, const char *a_japanese)
    { return editor_text(a_language, a_english, a_japanese); };
    // 初回の位置と寸法だけ指定し、以後の移動と Layout 保存を妨げない
    ImGui::SetNextWindowPos({32.0f, 32.0f}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({640.0f, 480.0f}, ImGuiCond_FirstUseEver);
    if (ImGui::Begin(text("Test", "診断###Test")))
    {
        ImGui::Text(text("TEST", "診断情報"));
        // Project 設定は Host が所有し、UI へは不変の表示値だけを借用する
        if (a_project)
        {
            ImGui::Text(text("Project: %s", "プロジェクト: %s"), a_project->descriptor().name.c_str());
        }
        if (a_scene)
        {
            ImGui::Text(text("Scene: %s (%zu objects)", "シーン: %s（%zu オブジェクト）"),
                        a_scene->descriptor().name.c_str(), a_scene->descriptor().objects.size());
        }
        // 開始制限後も Render 完了時刻は揺れるため、直近の平均間隔から完了頻度を求める
        // 各 Frame の FPS を平均せず、Sample 数 / 合計経過時間と等価な値を使う
        const auto &intervals = a_frameTiming.frameInterval;
        // 平均 Frame 間隔の逆数から平均 FPS を求める
        const auto interval = std::chrono::duration<double>(intervals.averageDuration).count();
        if (intervals.sampleCount != 0 && interval > 0.0)
        {
            ImGui::Text(
                text("FrameController FPS: %.1f (avg %zu intervals)", "FrameController FPS: %.1f（%zu 区間の平均）"),
                1.0 / interval, intervals.sampleCount);
        }
        else
        {
            // 二つの Render 完了点が揃うまでは FPS を計算せず、起動直後の零除算を避ける
            ImGui::Text("FrameController FPS: --");
        }
        // 平均 FPS と同じ Render 完了間隔の最新 Sample から、瞬間的な揺れを表示する
        const auto lastInterval = std::chrono::duration<double>(intervals.lastDuration).count();
        if (intervals.sampleCount != 0 && lastInterval > 0.0)
        {
            ImGui::Text(text("FrameController FPS (instant): %.1f", "FrameController FPS（瞬間）: %.1f"),
                        1.0 / lastInterval);
        }
        else
        {
            ImGui::Text(text("FrameController FPS (instant): --", "FrameController FPS（瞬間）: --"));
        }
        // GPU 時間と混同しないよう CPU の経過時間であることと集計枠数を表示する
        ImGui::Text(text("CPU timings (last 120 samples)", "CPU 計測（直近 120 件）"));
        show_timing("Main", a_frameTiming.main);
        show_timing("Update", a_frameTiming.update);
        show_timing("Render", a_frameTiming.render);
        ImGui::Text(text("Completed Render frames: %llu", "Render 完了フレーム数: %llu"),
                    static_cast<unsigned long long>(a_frameTiming.render.totalSampleCount));
        // 平均 FPS だけでは見えない Frame Pacing の揺れを実際の完了間隔で確認する
        show_timing(text("Frame interval", "フレーム間隔"), intervals);
        show_timing(text("FPS wait", "FPS 制限の待機"), a_frameTiming.limitWait);
        // 直近 120 回の確認と直近 120 回の待機は別の母集団。件数は系列開始からの累計で比較する
        const auto showWait =
            [&](const char *a_label, const TimingStatistics &a_checks, const TimingStatistics &a_waits)
        {
            show_timing(a_label, a_checks);
            ImGui::Indent();
            ImGui::Text(text("Wait path / checks: %llu / %llu", "待機経路 / 確認回数: %llu / %llu"),
                        static_cast<unsigned long long>(a_waits.totalSampleCount),
                        static_cast<unsigned long long>(a_checks.totalSampleCount));
            show_timing(text("Wait only", "待機時のみ"), a_waits);
            ImGui::Unindent();
        };
        showWait(text("Frame permit", "フレーム開始許可"), a_frameTiming.permitWait, a_frameTiming.permitBlocked);
        show_timing(text("Post-Present readiness wait", "Present 後の準備待ち"), a_frameTiming.presentationWait);
        show_timing(text("Cycle interval", "サイクル間隔"), a_frameTiming.cycleInterval);
        show_timing(text("Frame adopted -> Render start", "フレーム採用 → Render 開始"),
                    a_frameTiming.inputToRenderStart);
        show_timing(text("Frame adopted -> CPU Render complete", "フレーム採用 → CPU Render 完了"),
                    a_frameTiming.inputToRenderComplete);
        ImGui::TextUnformatted(text("Input event latency (last 120 reflected events, CPU only)",
                                    "入力遅延（直近 120 件の反映済みイベント、CPU のみ）"));
        ImGui::TextUnformatted(
            text("Origin: Window message dispatch; Present return is not screen display",
                 "計測起点: ウィンドウメッセージの配信。実際の表示には Present 復帰後の時間も含まれます。"));
        show_timing(text("Input -> Frame capture", "入力 → フレーム採取"), a_inputLatency.toFrameCapture);
        show_timing(text("Input -> Render start", "入力 → Render 開始"), a_inputLatency.toRenderStart);
        show_timing(text("Input -> Present call", "入力 → Present 呼び出し"), a_inputLatency.toPresentStart);
        show_timing(text("Input -> Present return", "入力 → Present 復帰"), a_inputLatency.toPresentReturn);
        show_timing(text("Input -> CPU Render complete", "入力 → CPU Render 完了"), a_inputLatency.toCpuComplete);
        ImGui::Text(text("Input observed / reflected / presented: %llu / %llu / %llu",
                         "入力の検出 / 反映 / 提出: %llu / %llu / %llu"),
                    static_cast<unsigned long long>(a_inputLatency.observedEvents),
                    static_cast<unsigned long long>(a_inputLatency.assignedEvents),
                    static_cast<unsigned long long>(a_inputLatency.presentedEvents));
        ImGui::Text(text("Input skipped / invalid: %llu / %llu; last event / frame / present: %llu / %llu / %llu",
                         "スキップ / 無効な入力: %llu / %llu、最新のイベント / フレーム / Present: %llu / %llu / %llu"),
                    static_cast<unsigned long long>(a_inputLatency.skippedEvents),
                    static_cast<unsigned long long>(a_inputLatency.invalidEvents),
                    static_cast<unsigned long long>(a_inputLatency.lastEventId),
                    static_cast<unsigned long long>(a_inputLatency.lastFrame),
                    static_cast<unsigned long long>(a_inputLatency.lastPresent));
        show_timing(text("UI build", "UI 構築"), a_uiTiming.uiBuild);
        show_timing(text("Snapshot copy", "スナップショットのコピー"), a_uiTiming.snapshotCopy);
        show_timing(text("ImGui lock wait", "ImGui ロック待ち"), a_uiTiming.contextWait);
        show_timing(text("ImGui GPU fence (wait only)", "ImGui GPU フェンス（待機時のみ）"), a_uiTiming.gpuWait);
        showWait(text("ImGui ring reuse", "ImGui リング再利用"), a_uiTiming.ringWait, a_uiTiming.ringBlocked);
        show_timing(text("Graph record", "グラフのコマンド記録"), a_graphPerformance.record);
        showWait(text("Graph frame fence wait", "グラフのフレームフェンス待ち"), a_graphPerformance.frameWait,
                 a_graphPerformance.frameBlocked);
        show_timing(text("Present total", "Present 全体"), a_graphPerformance.present);
        show_timing("Present API", a_graphPerformance.presentApi);
        show_timing(text("Presentation statistics", "表示統計の取得"), a_graphPerformance.presentationStatistics);
        show_timing(text("Main admission wait (per check)", "Main の開始待ち（確認単位）"),
                    a_graphPerformance.admissionWait);
        showWait(text("Main GPU wait", "Main の GPU 待ち"), a_graphPerformance.mainGpuWait,
                 a_graphPerformance.mainGpuBlocked);
        showWait(text("Main DXGI wait", "Main の DXGI 待ち"), a_graphPerformance.mainPresentationWait,
                 a_graphPerformance.mainPresentationBlocked);
        showWait(text("Main resource wait", "Main のリソース待ち"), a_graphPerformance.mainResourceWait,
                 a_graphPerformance.mainResourceBlocked);
        showWait(text("GPU queue limit wait", "GPU キュー上限の待機"), a_graphPerformance.gpuQueueWait,
                 a_graphPerformance.gpuQueueBlocked);
        showWait(text("Pre-record readiness wait", "コマンド記録前の準備待ち"),
                 a_graphPerformance.presentationReadyWait, a_graphPerformance.presentationReadyBlocked);
        show_timing(text("Present return interval", "Present 復帰の間隔"), a_graphPerformance.presentInterval);
        show_timing(text("Display interval (DXGI derived)", "表示間隔（DXGI から算出）"),
                    a_graphPerformance.displayInterval);
        ImGui::Text(text("Unfinished GPU frames: %u / peak %u", "GPU 未完了フレーム数: %u / 最大 %u"),
                    a_graphPerformance.unfinishedGpuFrames, a_graphPerformance.peakUnfinishedGpuFrames);
        ImGui::Text(text("DXGI display timing: %s", "DXGI の表示時刻: %s"),
                    !a_graphPerformance.presentation.hasDisplayTiming ? text("unavailable", "取得不可")
                    : a_graphPerformance.presentation.isDisplayTimeEstimated
                        ? text("estimated from refresh", "リフレッシュ間隔から推定")
                        : text("QPC sample", "QPC の計測値"));
        ImGui::Text(text("GPU timings (last 120 completed samples)", "GPU 計測（直近 120 件の完了分）"));
        // GPU 時間は回収済み標本のある Pass だけを表示する
        for (const auto &pass : a_graphPerformance.gpuPasses)
        {
            if (pass.isAvailable)
            {
                show_timing(pass.name.c_str(), pass.statistics);
            }
            else
            {
                ImGui::Text("%s: --", pass.name.c_str());
            }
        }
    }
    ImGui::End();
    return Result<void>::success();
}
} // namespace cue
