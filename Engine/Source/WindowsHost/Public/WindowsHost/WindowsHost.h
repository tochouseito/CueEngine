#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <Foundation/DisplaySettings.h>
#include <Foundation/Result.h>
#include <Passes/MainFrameGraph.h>
#include <Platform/Clock.h>
#include <Platform/HardwareManager.h>
#include <Platform/SystemEnvironment.h>
#include <Platform/Thread.h>
#include <Platform/Window.h>
#include <Profiler/Profiler.h>
#include <RHI/FrameExecution.h>
#include <RHI/Presentation.h>
#include <RHI/RenderDevice.h>
#include <Runtime/FrameController.h>
#include <WindowsHost/HostLogging.h>
#include <WindowsHost/InputLatency.h>
#include <WindowsHost/PerformanceSettings.h>
#include <WindowsHost/StoragePaths.h>

namespace cue
{
class IBackend;
class JobSystem;

/// @brief Host 固有機能の Window 初期化、Main、Update と停止を抽象契約で接続する
///
/// 初期化、Main と停止は構築 Thread、Update は Frame 設定の実行 Thread から呼ぶ
/// 捕捉先は Host の shutdown 完了まで生存させる。Callback は再入しない
struct WindowsHostCallbacks final
{
    std::function<Result<void>(Window &)> initializeWindow;
    FrameCallback update;
    // Runtime と Graph の停止後、Backend と Window の破棄前に呼ぶ
    // 失敗時は下位 Owner を保持し、次の shutdown で再試行する
    std::function<Result<void>()> shutdownWindow;
    // SwapChain 生成後、Graph 構築前に呼ぶ。具体 Backend 型は上位の実装側で解釈する
    // CPU Snapshot 容量と GPU 描画枠容量を別々に渡す
    std::function<Result<void>(IBackend &, std::uint32_t, std::uint32_t)> initializeRenderer;
    // Message Pump 後、採用 Frame の Update より先に構築 Thread で呼ぶ
    // ImGui 等の具体型は捕捉先に閉じ、失敗時は Frame の投入を止める
    FrameCallback main;
    // Graph の記録・提出・取消だけを囲む。Present は排他 / Snapshot の借用終了後に実行する
    std::function<Result<void>(std::uint64_t, std::stop_token, const FrameCallback &)> recordFrame;
    // CPU / GPU を排出した境界でだけ枠数を変更する。Context の所有は上位 Host に残す
    std::function<Result<void>(IBackend &, std::uint32_t, std::uint32_t)> reconfigureRenderer;
    // 固定ゲーム更新。Update Thread から呼ぶ。既存 update は Frame ごとの抽出処理に使う
    simulationCallback simulationUpdate;
    // 更新した World の前後状態と補間係数を描画 Snapshot へ複製する
    frameSnapshotCallback prepareFrame;
    // 単一 Thread の UI 構築前に上位 Renderer の GPU Ring を非待機で確認する
    std::function<Result<bool>()> isRendererReady;
    // Main 完了後、実際に反映した入力を移す。未指定なら到達件数だけ記録し、反映標本は作らない
    std::function<Result<void>(std::vector<InputEventTiming> &)> captureInput;
    // Render Callback 復帰後、その入力 Snapshot が描画されたか返す。未指定なら Host の描画を採用する
    std::function<Result<bool>(std::uint64_t)> isInputRendered;
    // 初期化 Thread で一度だけ呼び、Backend の一意所有権を Host へ渡す
    // FileSystem と Clock は Backend の停止まで借用可能。未指定なら既定 Factory を使う
    // Factory は渡された Clock を Backend の CPU 計測にも接続する
    std::function<Result<std::unique_ptr<IBackend>>(IFileSystem *, Clock &)> createBackend;
    // Window の Close 要求を Pump 後の Owner Thread で確認する。false は Window の要求を取り消す
    // 未指定ならそのまま終了する。Editor の未保存確認は Native Message Handler の外で行う
    std::function<Result<bool>()> shouldClose;
    // Window 表示後、Backend 生成前に専用 Worker で CPU 側の起動資産を準備する
    // Close 時に停止を通知し、Worker を回収してから初期化を終える。協調取消は成功で戻る
    // 準備したデータは Owner Thread が後続の Callback で取得し、Worker は Window を操作しない
    ThreadRoutine prepareStartupContent;
    // Frame の停止後、JobSystem の破棄前に上位サービスの Worker を回収する
    // 失敗を返す場合も JobSystem の借用は解除済みとする。Callback は一度だけ呼ぶ
    std::function<Result<void>()> shutdownRuntimeWorkers;
};

/// @brief 上位の起動処理から Host へ渡す起動設定の所有値
struct WindowsHostConfig final
{
    // Window の初期 Title と Client 寸法
    WindowDescriptor window;
    // Runtime の CPU Frame と待機の初期条件
    FrameControllerDesc frame;
    PresentationConfig presentation;
    // Editor 等の具体型を公開せず、追加描画と表示 Pass の所有権を受け取る
    MainFrameGraphConfig graph;
    // 上位アプリの処理を Host の各段階へ接続する Callback 群
    WindowsHostCallbacks callbacks;
    StoragePathsConfig storage;
    // 未指定なら Windows 実装を生成する。指定された実装も Host が所有する
    std::unique_ptr<IFileSystem> fileSystem;
    HostLoggingConfig logging;
    GpuFrameConfig gpu;
    // 実行中に受け付ける性能設定の公開範囲
    PerformanceSettingsPolicy performancePolicy;
    // 固定更新・可変更新と追い付き上限の指定
    SimulationConfig simulation;
    // 未指定なら Host が時計を所有する。指定時は全利用 Thread と Host の停止完了まで借用する
    Clock *clock = nullptr;
    // 初回の Graph Build だけを起動用 Worker で実行する。Graph の Callback / Pass は Thread 移譲可能であること
    bool isStartupGraphPreparedInBackground = false;
    // 未指定時は利用可能な CPU から初期の Frame 用 Thread 数を引く。0 は呼出 Thread での直列実行
    std::optional<std::uint32_t> jobWorkerCount;
    // 物理などの専用プール用に Job の自動割当てから外す数。明示指定した Job 数には影響しない
    std::uint32_t reservedWorkerCount = 0;
};

/// @brief Windows の Window、Runtime、Renderer Backend を所有し、終了まで Message を処理する
///
/// 構築 Thread が初期化、Message Pump、停止、破棄を行い、再入しない
class WindowsHost final
{
  public:
    /// @brief Frame と SwapChain 設定を所有値で保持する
    explicit WindowsHost(WindowsHostConfig a_config);

    /// @brief 明示停止がない場合も Window を解放する
    ~WindowsHost();

    WindowsHost(const WindowsHost &) = delete;
    WindowsHost &operator=(const WindowsHost &) = delete;

    /// @brief Window、Renderer Backend、Runtime を作成して表示する
    ///
    /// 構築 Thread から一度だけ呼ぶ。失敗時は部分資源を破棄して停止済みにする
    /// 起動資産や初回 Graph の準備中に終了要求を受けた場合は、Worker を回収し、最初の step で false を返す
    [[nodiscard]] Result<void> initialize();

    /// @brief 初期化 Callback から停止完了まで FileSystem を非所有で借用する
    /// 構築 Thread だけで取得する。停止後は nullptr を返す
    [[nodiscard]] IFileSystem *file_system() const noexcept;
    /// @brief 入力・Frame・表示の共通時計を初期化中から停止まで Owner Thread へ借用する
    [[nodiscard]] Clock *clock() const noexcept;
    /// @brief 現在 Window の Monitor、DPI、解像度と公称 Refresh を Owner Thread へ返す
    /// 停止後または表示情報取得失敗時は Error を返し、Host 状態は変更しない
    [[nodiscard]] Result<WindowDisplayInfo> display_info() const;
    /// @brief 稼働後の最初の呼出しで共通の CPU Job System を用意し、以後は同じ実体を借用する
    /// 取得は Owner Thread 専用。Frame Callback には借用先を渡し、Host の shutdown と同時に失効する
    /// 生成失敗では一部の Worker を残さず、稼働中に呼出しを再試行できる
    [[nodiscard]] Result<JobSystem *> job_system();
    /// @brief FileSystem と同じ借用期間の保存先を返す
    [[nodiscard]] const StoragePaths *storage_paths() const noexcept;

    /// @brief 初期化 Callback から停止完了まで Logger を非所有で借用する
    /// 構築 Thread だけで取得し、Worker 等の借用先は shutdown より前に停止する
    [[nodiscard]] ILogger *logger() const noexcept;
    /// @brief この起動で生成したログ File の Path を借用する。File 無効時は nullptr
    /// 構築 Thread のみ。shutdown 完了で失効する
    [[nodiscard]] const Path *log_file_path() const noexcept;

    /// @brief Window Event を処理し、継続中なら true を返す
    ///
    /// 構築 Thread から呼ぶ。失敗時も shutdown を呼ぶ
    [[nodiscard]] Result<bool> step();

    /// @brief 初期化後から Host 破棄まで Registry を借用する。Owner 専用、登録は Worker 停止中に行う
    [[nodiscard]] Profiler *profiler() const noexcept;
    /// @brief 全計測の所有 Snapshot を返す。Owner 専用で停止後も利用できる
    [[nodiscard]] Result<ProfilerSnapshot> profiler_snapshot() const;

    /// @brief 入力到達から対応 Frame の Present / CPU 完了までの統計を返す。Owner Thread 専用
    [[nodiscard]] Result<InputLatencyInfo> input_latency_info() const;

    /// @brief 実行中の CPU Frame 進行状態を構築 Thread へ返す
    ///
    /// Runtime 停止後は InvalidState を返す。GPU 完了状態は表さない
    [[nodiscard]] Result<FrameProgress> frame_progress() const;

    /// @brief 実行中の CPU Frame 時間と FPS 待機の集計を Owner Thread に返す
    [[nodiscard]] Result<FrameTimingInfo> frame_timing_info() const;

    /// @brief Graph 記録・GPU 完了待機・Present と完了済 GPU Pass の統計を返す
    [[nodiscard]] Result<MainFrameGraphPerformance> graph_performance() const;

    /// @brief Owner Thread で設定要求を保存する。UI Callback 内でも呼べる。適用は次の静止境界
    [[nodiscard]] Result<void> request_performance_settings(PerformanceSettings a_settings);
    /// @brief 製品 Window の Owner が step の外で予約し、次の静止境界で再構築する
    [[nodiscard]] Result<void> request_display_settings(DisplaySettings a_display);
    /// @brief Owner Thread が参照する採用状態。起動前と停止後は未照会の値を返す
    [[nodiscard]] HardwareSnapshot hardware_snapshot() const noexcept;
    /// @brief 起動時に検出した CPU と OS 情報を借用する。Owner Thread 限定で shutdown まで有効
    [[nodiscard]] const SystemEnvironment *system_environment() const noexcept;
    /// @brief 実際に採用した GPU の情報を借用する。Owner Thread 限定で shutdown まで有効
    [[nodiscard]] const RenderDeviceInfo *graphics_device() const noexcept;
    /// @brief 適用後の値。非対応の出力では安全なウィンドウ設定に戻る
    [[nodiscard]] DisplaySettings display_settings() const noexcept { return m_display; }

    /// @brief 最後に適用できた設定の所有値を返す。Owner Thread 専用
    [[nodiscard]] Result<PerformanceSettings> performance_settings() const;
    /// @brief 要求値、実効値と表示同期の Fallback 理由を Owner Thread へ返す
    [[nodiscard]] Result<PerformanceSettingsStatus> performance_settings_status() const;
    /// @brief 未適用の要求があるか返す。Owner Thread 専用
    [[nodiscard]] bool has_pending_performance_settings() const noexcept;
    /// @brief 開発者が更新周期を変更する。ユーザーの FPS 設定と独立し、CPU 静止境界で適用する
    [[nodiscard]] Result<void> request_simulation_config(SimulationConfig a_config);
    /// @brief Owner Thread へ確定 Frame の更新 / 補間情報を所有値で返す
    [[nodiscard]] Result<FrameSimulationInfo> frame_simulation_info(std::uint64_t a_frame) const;

    /// @brief Runtime と Backend を停止してから Window を破棄し、Message を回収する
    ///
    /// 構築 Thread から複数回呼べる。最初の Error を返す
    /// 処理中の再入や自身を停止しようとする Job からの呼出しでは、停止を開始しない
    /// 上位の停止 Callback が失敗した場合は Backend / Window を保持し、shutdown を再試行する
    [[nodiscard]] Result<void> shutdown();

    /// @brief Owner Thread で停止後も再試行が必要な所有状態が残っているか確認する
    [[nodiscard]] bool has_pending_shutdown() const noexcept
    {
        return m_state != nullptr;
    }

  private:
    class State;

    enum class Lifecycle
    {
        Uninitialized,
        Running,
        StartupCanceled,
        Stopped,
    };

    WindowsHostConfig m_config;
    std::thread::id m_ownerId;
    // 実行資源の停止後も最終値を保持し、Producer より後に破棄する
    std::unique_ptr<Profiler> m_profiler;
    std::unique_ptr<State> m_state;
    Lifecycle m_lifecycle = Lifecycle::Uninitialized;
    bool m_isStepping = false;
    bool m_isShuttingDown = false;
    // 安全な Frame 境界まで保持する未適用の設定要求
    std::optional<PerformanceSettings> m_pendingSettings;
    std::optional<DisplaySettings> m_pendingDisplay;
    DisplaySettings m_display;
    // 性能設定と同じ停止境界で反映する Simulation の変更要求
    std::optional<SimulationConfig> m_pendingSimulation;
    bool m_isGraphRebuildable = true;

    /// @brief CPU / GPU を静止してから設定を反映する。失敗後は shutdown する
    [[nodiscard]] Result<void> apply_pending_settings();
};
} // namespace cue
