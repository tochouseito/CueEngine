#include <DX12/DX12SwapChain.h>

#include <Profiler/TimingTrace.h>

#include <exception>
#include <memory>
#include <new>
#include <string>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
namespace
{
/// @brief DXGI と D3D12 の失敗値を共通診断へ変換する
Error swap_chain_error(const char* a_operation, HRESULT a_result)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_result)};
}

/// @brief 非対応の可能性がある結果だけを再試行し、Device Lost やメモリ不足を除外する
constexpr bool can_retry_without_optional_flags(HRESULT a_status) noexcept
{
    return a_status == DXGI_ERROR_UNSUPPORTED || a_status == DXGI_ERROR_INVALID_CALL ||
           a_status == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE || a_status == E_INVALIDARG || a_status == E_NOTIMPL;
}

static_assert(can_retry_without_optional_flags(DXGI_ERROR_UNSUPPORTED));
static_assert(!can_retry_without_optional_flags(DXGI_ERROR_DEVICE_REMOVED));
static_assert(!can_retry_without_optional_flags(E_OUTOFMEMORY));
} // namespace

/// @brief Native Object の生成前に所有状態を空にする
DX12SwapChain::DX12SwapChain(CreateToken) noexcept
{
}

/// @brief SwapChain と全 Back Buffer の RTV が揃った場合だけ公開する
Result<std::unique_ptr<DX12SwapChain>> DX12SwapChain::create(const DX12ResourceContext &a_resources, queueLease a_queue,
                                                             void *a_windowHandle, DX12SwapChainConfig a_config)
{
    using SwapResult = Result<std::unique_ptr<DX12SwapChain>>;
    auto &device = a_resources.get_render_device();
    auto &viewManager = a_resources.get_view_manager();
    auto* queue = dynamic_cast<DX12GpuCommandQueue*>(a_queue.get());
    if (!device.device() ||                                   // Device があるか
        !device.factory() ||                                  // Factory があるか
        !queue || !queue->command_queue() ||                  // Queue があるか
        queue->device() != device.device() ||                 // Queue が Device に属するか
        queue->type() != QueueType::Graphics ||               // Queue が Graphics か
        !a_windowHandle ||                                    // Window Handle があるか
        !IsWindow(static_cast<HWND>(a_windowHandle)) ||       // Window Handle が有効か
        a_config.width == 0 ||                                // SwapChain の幅があるか
        a_config.height == 0 ||                               // SwapChain の高さがあるか
        a_config.bufferCount < 2 ||                           // SwapChain の Back Buffer が 2 以上か
        a_config.bufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS || // SwapChain の Back Buffer が上限以下か
        a_config.maxQueuedFrames == 0 || a_config.maxQueuedFrames > 16 ||
        (a_config.format != DXGI_FORMAT_R8G8B8A8_UNORM &&
         a_config.format != DXGI_FORMAT_B8G8R8A8_UNORM) || // SwapChain のフォーマットが有効か
        viewManager.device() != device.device())           // View の生成基盤が同じか
    {
        return SwapResult::failure({ErrorCategory::InvalidArgument, "DX12SwapChain.create"});
    }

    // DXGI が Tearing を許可するか確認する
    BOOL canTear = false;
    const HRESULT featureResult =
        device.factory()->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &canTear, sizeof(canTear));
    const bool exclusive = a_config.display.mode == DisplayMode::Fullscreen;
    const bool supportsTearing = SUCCEEDED(featureResult) && canTear != FALSE;
    const bool isTearingEnabled = supportsTearing && !exclusive && !a_config.isVSyncEnabled && a_config.isTearingAllowed;

    // メモリ確保失敗時は bad_alloc を catch で拾う
    try
    {
        // SwapChain 生成
        auto result = std::make_unique<DX12SwapChain>(CreateToken{});
        result->m_clock = &a_resources.get_clock();
        result->m_viewManager = &viewManager;
        result->m_queue = std::move(a_queue);
        result->m_config = a_config;
        result->m_window = static_cast<HWND>(a_windowHandle);
        result->m_supportsTearing = supportsTearing;
        result->m_backBuffers.reserve(a_config.bufferCount);
        result->m_rtvHandles.reserve(a_config.bufferCount);

        // SwapChain の設定を構築する
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = a_config.width;
        desc.Height = a_config.height;
        desc.Format = a_config.format;
        desc.Stereo = false; // 3D Stereo は未対応
        desc.SampleDesc.Count = 1; // マルチサンプルは未対応
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; // Back Buffer は Render Target で使う
        desc.BufferCount = a_config.bufferCount;            // Back Buffer の数を指定する
        desc.Scaling = DXGI_SCALING_STRETCH;                // Stretch 以外は未対応
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;    // Flip Model で Back Buffer を破棄する
        desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;       // Back Buffer の Alpha は未対応
        desc.Flags = isTearingEnabled ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0; // Tearing を許可するか
        if (exclusive)
        {
            desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        }
        if (a_config.isWaitableEnabled)
        {
            desc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        }

        // 同一 HWND に再作成できるよう、失敗した試行の COM 参照はここで全て解放する
        const auto createNative = [&]() -> Result<void>
        {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> created;
            const HRESULT createResult = device.factory()->CreateSwapChainForHwnd(
                queue->command_queue(), result->m_window, &desc, nullptr, nullptr, &created);
            if (FAILED(createResult))
            {
                return Result<void>::failure(swap_chain_error("IDXGIFactory.CreateSwapChainForHwnd", createResult));
            }
            Microsoft::WRL::ComPtr<IDXGISwapChain3> candidate;
            const HRESULT queryResult = created.As(&candidate);
            if (FAILED(queryResult))
            {
                return Result<void>::failure(swap_chain_error("IDXGISwapChain.QueryInterface", queryResult));
            }

            if ((desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0)
            {
                const HRESULT latency = candidate->SetMaximumFrameLatency(a_config.maxQueuedFrames);
                if (FAILED(latency))
                {
                    return Result<void>::failure(swap_chain_error("IDXGISwapChain.SetMaximumFrameLatency", latency));
                }
                // 成功した試行でのみ待機 Handle を所有し、shutdown で閉じる
                result->m_frameLatencyEvent = candidate->GetFrameLatencyWaitableObject();
                if (!result->m_frameLatencyEvent)
                {
                    return Result<void>::failure(
                        swap_chain_error("IDXGISwapChain.GetFrameLatencyWaitableObject", DXGI_ERROR_UNSUPPORTED));
                }
            }
            result->m_swapChain = std::move(candidate);
            return Result<void>::success();
        };
        // 要求どおりの組合せを優先する。片方だけ外せば生成できる場合はもう一方を維持する
        constexpr UINT k_waitable = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        constexpr UINT k_tearing = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        const UINT requested = desc.Flags;
        auto initialized = createNative();
        for (const UINT remove : {k_waitable, k_tearing, k_waitable | k_tearing})
        {
            if (initialized.has_value() ||
                !can_retry_without_optional_flags(static_cast<HRESULT>(initialized.try_error()->nativeCode)))
            {
                break;
            }
            if ((requested & remove) != remove)
            {
                continue;
            }
            const auto removed = device.device()->GetDeviceRemovedReason();
            if (FAILED(removed))
            {
                return SwapResult::failure(swap_chain_error("ID3D12Device.GetDeviceRemovedReason", removed));
            }
            report_log_error("DX12SwapChain.fallback", *initialized.try_error(), LogLevel::Warning);
            desc.Flags = requested & ~remove;
            initialized = createNative();
        }
        if (!initialized.has_value())
        {
            return SwapResult::failure(*initialized.try_error());
        }
        // Resize と Present も生成に成功したフラグだけを使う
        result->m_isTearingEnabled = (desc.Flags & k_tearing) != 0;
        result->m_config.isTearingAllowed = result->m_isTearingEnabled;
        result->m_config.isWaitableEnabled = result->is_waitable_enabled();

        // Alt+Enter でフルスクリーン切替を無効化する
        const HRESULT associationResult =
            device.factory()->MakeWindowAssociation(static_cast<HWND>(a_windowHandle), DXGI_MWA_NO_ALT_ENTER);
        if (FAILED(associationResult))
        {
            return SwapResult::failure(swap_chain_error("IDXGIFactory.MakeWindowAssociation", associationResult));
        }

        if (exclusive)
        {
            // まだ BackBuffer を借用していない時点でモニターの対応モードを確認する
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            HRESULT status = result->m_swapChain->GetContainingOutput(&output);
            DXGI_MODE_DESC target{};
            target.Format = desc.Format;
            target.Width = desc.Width;
            target.Height = desc.Height;
            target.RefreshRate = {a_config.display.refreshHz, a_config.display.refreshHz ? 1u : 0u};
            DXGI_MODE_DESC matched{};
            if (SUCCEEDED(status))
            {
                status = output->FindClosestMatchingMode(&target, &matched, nullptr);
            }
            const auto &rate = matched.RefreshRate;
            if (FAILED(status) || matched.Width != target.Width || matched.Height != target.Height ||
                (a_config.display.refreshHz && (!rate.Denominator ||
                 (rate.Numerator + rate.Denominator / 2) / rate.Denominator != a_config.display.refreshHz)))
            {
                return SwapResult::failure(swap_chain_error("DXGI.unsupported_display_mode", status));
            }
            status = result->m_swapChain->SetFullscreenState(TRUE, output.Get());
            if (status != S_OK)
            {
                return SwapResult::failure(swap_chain_error("IDXGISwapChain.SetFullscreenState", status));
            }
            status = result->m_swapChain->ResizeTarget(&matched);
            if (status == S_OK)
            {
                // Flip Model は寸法が同じ場合にも排他へ切り替えた直後の再取得が必要
                status = result->m_swapChain->ResizeBuffers(desc.BufferCount, desc.Width, desc.Height, desc.Format,
                                                            desc.Flags);
            }
            if (status != S_OK)
            {
                return SwapResult::failure(swap_chain_error("DXGI.fullscreen.resize", status));
            }
            const auto active = result->is_fullscreen();
            if (!active.has_value() || !*active.try_value())
            {
                return SwapResult::failure({ErrorCategory::PlatformFailure, "DXGI.fullscreen.inactive"});
            }
        }

        constexpr wchar_t k_name[] = L"CueEngine DX12 SwapChain";
        const HRESULT nameResult = result->m_swapChain->SetPrivateData(
            WKPDID_D3DDebugObjectNameW, static_cast<UINT>(sizeof(k_name)), k_name);
        if (FAILED(nameResult))
        {
            report_log_error("DX12SwapChain", swap_chain_error("IDXGISwapChain.SetPrivateData", nameResult),
                         LogLevel::Warning);
        }

        // 初回生成と Resize で同じ取得経路を使い、Object 名と RTV の所有を揃える
        // SwapChain の全 Back Buffer と RTV を所有先へ取得する
        auto buffersResult = result->acquire_buffers();
        if (!buffersResult.has_value())
        {
            return SwapResult::failure(*buffersResult.try_error());
        }
        return SwapResult::success(std::move(result));
    }
    catch (const std::bad_alloc&)
    {
        return SwapResult::failure({ErrorCategory::PlatformFailure, "DX12SwapChain.create.allocation"});
    }
}

/// @brief 明示停止されなかった場合も GPU 完了後に参照を解放する
DX12SwapChain::~DX12SwapChain()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("DX12SwapChain.shutdown", *result.try_error(), LogLevel::Fatal);
        std::terminate();
    }
}

/// @brief DXGI が選んだ次の Back Buffer Index を返す
std::uint32_t DX12SwapChain::current_index() const noexcept
{
    return m_swapChain ? m_swapChain->GetCurrentBackBufferIndex() : 0;
}

/// @brief Index を検証して Native Back Buffer を貸す
ID3D12Resource* DX12SwapChain::back_buffer(std::uint32_t a_index) const noexcept
{
    return a_index < m_backBuffers.size() ? m_backBuffers[a_index].Get() : nullptr;
}

/// @brief RTV Slot の世代を検証して CPU Handle を返す
Result<D3D12_CPU_DESCRIPTOR_HANDLE> DX12SwapChain::rtv(std::uint32_t a_index) const
{
    if (!m_viewManager || a_index >= m_rtvHandles.size())
    {
        return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
            {ErrorCategory::InvalidArgument, "DX12SwapChain.rtv"});
    }
    return m_viewManager->cpu_handle(m_rtvHandles[a_index]);
}

/// @brief 描画提出と Present が同じ Queue を使えるように貸し出す
IQueueContext* DX12SwapChain::graphics_queue() const noexcept
{
    return m_queue.get();
}

/// @brief VSync と DXGI のティアリング制約を一箇所で適用する
Result<void> DX12SwapChain::present()
{
    if (!m_swapChain || m_backBuffers.size() != m_config.bufferCount || m_rtvHandles.size() != m_config.bufferCount)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12SwapChain.present"});
    }
    const UINT syncInterval = m_config.isVSyncEnabled ? 1u : 0u;
    const UINT flags = !m_config.isVSyncEnabled && m_isTearingEnabled ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    // Present API 本体の開始と復帰を共通時計で測る
    const auto started = m_clock->now();
    TimingTraceScope tracePresent("DXGI.Present");
    const HRESULT result = m_swapChain->Present(syncInterval, flags);
    tracePresent.finish();
    const auto returned = m_clock->now();
    if (SUCCEEDED(result))
    {
        m_hasFramePermit = false;
        ++m_timing.presentCount;
        m_timing.lastPresent = returned;
        m_timing.presentStarted = started;
        m_timing.presentReturned = returned;
        update_timing();
        m_timing.statisticsDuration = m_clock->now() - returned;
    }
    return FAILED(result) ? Result<void>::failure(swap_chain_error("IDXGISwapChain.Present", result))
                          : Result<void>::success();
}

/// @brief 最初の Frame も表示枠を取得し、Message Pump を所有する Main を待機させない
Result<bool> DX12SwapChain::wait_for_frame(std::stop_token a_stopToken, const std::function<bool()> &a_shouldCancel,
                                           bool a_isNonBlocking, bool a_wakesForMessages)
{
    TimingTraceScope traceScope("DXGI.Ready");
    if (!m_swapChain)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DX12SwapChain.wait_for_frame"});
    }
    // 停止と取消を確認しながら、次の表示枠の通知を待つ
    while (!a_stopToken.stop_requested() && !(a_shouldCancel && a_shouldCancel()))
    {
        if (!m_frameLatencyEvent || m_hasFramePermit)
        {
            return Result<bool>::success(true);
        }
        const HANDLE event = m_frameLatencyEvent;
        TimingTraceScope traceEvent("DXGI.Event", a_isNonBlocking ? 0 : 1);
        const DWORD status = a_wakesForMessages ? MsgWaitForMultipleObjectsEx(1, &event, a_isNonBlocking ? 0 : 1,
                                                                              QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                                                : WaitForSingleObject(event, a_isNonBlocking ? 0 : 1);
        traceEvent.finish(status);
        if (status == WAIT_OBJECT_0)
        {
            // 最小化などで Present を省略しても、消費した通知を次回へ持ち越す
            m_hasFramePermit = true;
            return Result<bool>::success(true);
        }
        if (a_wakesForMessages && status == WAIT_OBJECT_0 + 1)
        {
            return Result<bool>::success(false);
        }
        if (status != WAIT_TIMEOUT)
        {
            return Result<bool>::failure({ErrorCategory::PlatformFailure, "DX12SwapChain.wait_for_frame.event",
                                          static_cast<std::int64_t>(GetLastError())});
        }
        auto *queue = dynamic_cast<DX12GpuCommandQueue *>(m_queue.get());
        // Device 喪失を確認し、完了待ちを正常終了と混同しない
        const HRESULT removed = queue->device()->GetDeviceRemovedReason();
        if (FAILED(removed))
        {
            return Result<bool>::failure(swap_chain_error("DX12SwapChain.wait_for_frame.device", removed));
        }
        if (a_isNonBlocking || a_wakesForMessages)
        {
            return Result<bool>::success(false);
        }
    }
    return Result<bool>::success(false);
}

/// @brief 設定値ではなく所有する DXGI 待機 Handle の有無を返す
bool DX12SwapChain::is_waitable_enabled() const noexcept
{
    return m_frameLatencyEvent != nullptr;
}

/// @brief Waitable SwapChain に設定済みの上限だけを公開する
std::optional<std::uint32_t> DX12SwapChain::queued_frame_limit() const noexcept
{
    return is_waitable_enabled() ? std::optional(m_config.maxQueuedFrames) : std::nullopt;
}

/// @brief 呼出側が共有 Lock を持つ Snapshot へ複製できる値だけ返す
PresentationTiming DX12SwapChain::timing() const noexcept
{
    return m_timing;
}

/// @brief Window の mode 変更を Render Thread の次の統計取得まで保持する
void DX12SwapChain::notify_display_change() noexcept
{
    m_displayChangePending.store(true, std::memory_order_release);
}

/// @brief 二つの Refresh 標本から周期を求め、表示時刻の推定と QPC 標本を区別する
void DX12SwapChain::update_timing()
{
    TimingTraceScope traceScope("DXGI.Statistics");
    // 表示 Monitor が変わったら旧 Refresh の予測を引き継がない
    const auto monitor = MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST);
    if (m_displayChangePending.exchange(false, std::memory_order_acq_rel) || monitor != m_monitor)
    {
        m_monitor = monitor;
        m_previousStatistics.reset();
        m_timing.refreshInterval = {};
        m_timing.nominalRefreshHz = 0;
        MONITORINFOEXW monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (monitor && GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO *>(&monitorInfo)))
        {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsExW(monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0) &&
                (mode.dmFields & DM_DISPLAYFREQUENCY) && mode.dmDisplayFrequency > 1)
            {
                m_timing.nominalRefreshHz = mode.dmDisplayFrequency;
            }
        }
        ++m_timing.statisticsEpoch;
    }
    m_timing.hasRefreshTiming = false;
    m_timing.hasDisplayTiming = false;
    DXGI_FRAME_STATISTICS statistics{};
    // DXGI が観測した Refresh と Present の統計を取得する
    if (FAILED(m_swapChain->GetFrameStatistics(&statistics)) || statistics.SyncQPCTime.QuadPart <= 0)
    {
        // Disjoint / 未対応を成功した表示時刻として扱わず、予測器の履歴も捨てる
        m_previousStatistics.reset();
        m_timing.refreshInterval = {};
        ++m_timing.statisticsEpoch;
        return;
    }
    LARGE_INTEGER frequency{}, nowTicks{};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 || !QueryPerformanceCounter(&nowTicks))
    {
        return;
    }
    const auto now = m_clock->now();
    // Native QPC 標本の古さを共通時計の時間軸へ対応付ける
    const auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<long double>(
        static_cast<long double>(nowTicks.QuadPart - statistics.SyncQPCTime.QuadPart) / frequency.QuadPart));
    if (age < std::chrono::nanoseconds::zero() || age > std::chrono::milliseconds(250))
    {
        m_previousStatistics.reset();
        m_timing.refreshInterval = {};
        return;
    }
    if (m_previousStatistics)
    {
        const auto &previous = *m_previousStatistics;
        if (statistics.SyncRefreshCount > previous.SyncRefreshCount &&
            statistics.SyncQPCTime.QuadPart > previous.SyncQPCTime.QuadPart)
        {
            // Refresh 回数の差から一周期あたりの表示間隔を求める
            const auto refreshes = statistics.SyncRefreshCount - previous.SyncRefreshCount;
            const auto interval = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::duration<long double>(static_cast<long double>(statistics.SyncQPCTime.QuadPart -
                                                                           previous.SyncQPCTime.QuadPart) /
                                                    frequency.QuadPart / refreshes));
            if (interval >= std::chrono::milliseconds(2) && interval <= std::chrono::milliseconds(100))
            {
                m_timing.refreshInterval = interval;
            }
            else
            {
                m_timing.refreshInterval = {};
            }
        }
        else if (statistics.SyncRefreshCount < previous.SyncRefreshCount ||
                 statistics.SyncQPCTime.QuadPart < previous.SyncQPCTime.QuadPart)
        {
            m_timing.refreshInterval = {};
            ++m_timing.statisticsEpoch;
        }
    }
    m_previousStatistics = statistics;
    m_timing.lastRefresh = now - age;
    m_timing.hasRefreshTiming = m_timing.refreshInterval > std::chrono::nanoseconds::zero();
    m_timing.displayedPresentCount = statistics.PresentCount;
    if (m_timing.hasRefreshTiming && statistics.PresentCount != 0)
    {
        // Present と Refresh の回数差で表示時刻を推定する
        const auto refreshOffset = static_cast<std::int64_t>(statistics.PresentRefreshCount) -
                                   static_cast<std::int64_t>(statistics.SyncRefreshCount);
        // 同じ VBlank の場合だけ直接標本。同じでない場合は一定 Refresh の推定であることを公開する
        const auto display = m_timing.lastRefresh + m_timing.refreshInterval * refreshOffset;
        if (display <= now && now - display <= std::chrono::milliseconds(250))
        {
            m_timing.lastDisplay = display;
            m_timing.hasDisplayTiming = true;
            m_timing.isDisplayTimeEstimated = refreshOffset != 0;
        }
    }
}

/// @brief Graph が借用を解除した後に、同じ Native SwapChain の表示枠だけを更新する
Result<void> DX12SwapChain::resize(std::uint32_t a_width, std::uint32_t a_height)
{
    // 最小化は Host が表示を停止して扱う。DXGI の暗黙 ClientSize 取得へ零寸法を渡さない
    if (a_width == 0 || a_height == 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12SwapChain.resize.size"});
    }
    auto *queue = dynamic_cast<DX12GpuCommandQueue *>(m_queue.get());
    if (!m_swapChain || !m_viewManager || !queue)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12SwapChain.resize"});
    }
    // 再取得途中の失敗では同じ寸法でも再試行する。正常な同一サイズだけを省略する
    if (a_width == m_config.width && a_height == m_config.height && m_backBuffers.size() == m_config.bufferCount &&
        m_rtvHandles.size() == m_config.bufferCount)
    {
        return Result<void>::success();
    }
    // Present を含む同一 Queue の処理完了まで、旧 RTV と BackBuffer を残す
    // 旧 Back Buffer を参照する GPU 作業が終わるまで待つ
    auto idleResult = queue->wait_idle();
    if (!idleResult.has_value())
    {
        return idleResult;
    }
    // Native Back Buffer を作り直す前に RTV と参照を返す
    auto releaseResult = release_buffers();
    if (!releaseResult.has_value())
    {
        return releaseResult;
    }
    // Flip Model の枠数と Format、生成時の Tearing Flag を維持する
    const UINT flags = (m_isTearingEnabled ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u) |
                       (m_config.display.mode == DisplayMode::Fullscreen ? DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH : 0u) |
                       (m_frameLatencyEvent ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u);
    const HRESULT resizeResult =
        // GPU 利用終了後の Back Buffer を新しい寸法で再生成する
        m_swapChain->ResizeBuffers(m_config.bufferCount, a_width, a_height, m_config.format, flags);
    if (FAILED(resizeResult))
    {
        // 旧 Buffer を公開し直さず、元の DXGI Error を保持して停止または再試行する
        return Result<void>::failure(swap_chain_error("IDXGISwapChain.ResizeBuffers", resizeResult));
    }
    m_config.width = a_width;
    m_config.height = a_height;
    m_previousStatistics.reset();
    m_timing.hasRefreshTiming = false;
    m_timing.hasDisplayTiming = false;
    m_timing.refreshInterval = {};
    ++m_timing.statisticsEpoch;
    try
    {
        return acquire_buffers();
    }
    catch (const std::bad_alloc &)
    {
        // 部分取得した Buffer と View は Owner に残し、次の resize / shutdown で回収する
        return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12SwapChain.resize.allocation"});
    }
}

/// @brief 全 BackBuffer を再取得し、同じ命名と View 生成規則を適用する
Result<void> DX12SwapChain::acquire_buffers()
{
    m_bufferGeneration = DX12GpuResource::allocate_generation();
    // SwapChain が所有する各 Back Buffer を順に借用する
    for (std::uint32_t index = 0; index < m_config.bufferCount; ++index)
    {
        // Native Resource は RTV 生成の成功まで Local の COM 所有で保護する
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        const HRESULT bufferResult = m_swapChain->GetBuffer(index, IID_PPV_ARGS(&buffer));
        if (FAILED(bufferResult))
        {
            return Result<void>::failure(swap_chain_error("IDXGISwapChain.GetBuffer", bufferResult));
        }
        const std::wstring bufferName = L"CueEngine DX12 Back Buffer " + std::to_wstring(index);
        const HRESULT nameResult = buffer->SetName(bufferName.c_str());
        if (FAILED(nameResult))
        {
            report_log_error("DX12SwapChain", swap_chain_error("ID3D12Resource.SetName", nameResult),
                         LogLevel::Warning);
        }
        // 取得した Back Buffer に対応する RTV を生成する
        auto viewResult = m_viewManager->create_rtv(*buffer.Get());
        if (!viewResult.has_value())
        {
            return Result<void>::failure(*viewResult.try_error());
        }
        // create で全枠分の capacity を確保済みのため、View 取得後の push は Allocation しない
        m_rtvHandles.push_back(viewResult.take_value());
        m_backBuffers.push_back(std::move(buffer));
    }
    return Result<void>::success();
}

/// @brief 解放済み Handle を残さず、途中失敗後の再試行で二重返却しない
Result<void> DX12SwapChain::release_buffers()
{
    // 返却に失敗した Slot は残し、停止の再試行に備える
    while (!m_rtvHandles.empty())
    {
        auto releaseResult = m_viewManager->release(m_rtvHandles.back());
        if (!releaseResult.has_value())
        {
            return releaseResult;
        }
        m_rtvHandles.pop_back();
    }
    // Descriptor Slot を返してから Owner の BackBuffer 直接参照を解除する
    m_backBuffers.clear();
    return Result<void>::success();
}

/// @brief DXGI の対応状況は現在の VSync や排他モードによる抑止とは区別する
bool DX12SwapChain::supports_tearing() const noexcept
{
    return m_supportsTearing;
}

/// @brief Factory が許可した場合だけティアリングを有効と示す
bool DX12SwapChain::is_tearing_enabled() const noexcept
{
    return m_isTearingEnabled;
}

Result<bool> DX12SwapChain::is_fullscreen() const
{
    if (!m_swapChain)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DXGI.fullscreen"});
    }
    BOOL active = FALSE;
    const HRESULT status = m_swapChain->GetFullscreenState(&active, nullptr);
    if (FAILED(status))
    {
        return Result<bool>::failure(swap_chain_error("IDXGISwapChain.GetFullscreenState", status));
    }
    return Result<bool>::success(active != FALSE);
}

Result<void> DX12SwapChain::leave_fullscreen()
{
    if (m_swapChain && m_config.display.mode == DisplayMode::Fullscreen)
    {
        const HRESULT result = m_swapChain->SetFullscreenState(FALSE, nullptr);
        if (result != S_OK)
        {
            return Result<void>::failure(swap_chain_error("DXGI.leave_fullscreen", result));
        }
        m_config.display.mode = DisplayMode::Windowed;
    }
    return Result<void>::success();
}

/// @brief Graphics Queue の全提出を待ち、RTV と Back Buffer を逆順で解放する
Result<void> DX12SwapChain::shutdown()
{
    if (!m_swapChain && !m_queue)
    {
        return Result<void>::success();
    }
    if (m_queue)
    {
        auto* queue = dynamic_cast<DX12GpuCommandQueue*>(m_queue.get());
        if (!queue)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12SwapChain.shutdown.queue"});
        }
        // 喪失が確定した Device は Queue を再使用せず、Back Buffer の参照だけを外す
        if (!is_device_removed(queue->device()))
        {
            auto idleResult = queue->wait_idle();
            if (!idleResult.has_value() && !is_device_removed(queue->device()))
            {
                return idleResult;
            }
        }
    }
    auto releaseResult = release_buffers();
    if (!releaseResult.has_value())
    {
        return releaseResult;
    }
    auto restored = leave_fullscreen();
    if (!restored.has_value())
    {
        report_log_error("DX12SwapChain", *restored.try_error(), LogLevel::Warning);
    }
    m_swapChain.Reset();
    if (m_frameLatencyEvent)
    {
        CloseHandle(m_frameLatencyEvent);
        m_frameLatencyEvent = nullptr;
    }
    m_hasFramePermit = false;
    m_queue.reset();
    m_viewManager = nullptr;
    return Result<void>::success();
}
} // namespace cue::dx12
