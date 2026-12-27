#include <DX12/DX12QueuePool.h>

#include <Profiler/TimingTrace.h>

#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <utility>

#include <Windows.h>

#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
namespace
{
/// @brief RHI の種類を D3D12 Queue の種類へ対応させる
D3D12_COMMAND_LIST_TYPE command_list_type(QueueType a_type)
{
    switch (a_type)
    {
    case QueueType::Graphics:
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    case QueueType::Compute:
        return D3D12_COMMAND_LIST_TYPE_COMPUTE;
    case QueueType::Copy:
        return D3D12_COMMAND_LIST_TYPE_COPY;
    }
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

/// @brief Native の失敗値と操作名を共通 Error に保持する
Error queue_error(const char* a_operation, HRESULT a_result)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_result)};
}

#if defined(CUE_ENABLE_TIMING_TRACE)
// 同じ Windows Process の CPU Clock Domain。Native 形式の解釈は Windows Adapter 側に閉じる
inline constexpr std::uint64_t k_performanceCounterClock = 1;

/// @brief GPU Trace の初回だけ CPU Clock の周波数を取得し、通常提出では時計照会を増やさない
std::uint64_t cpu_clock_frequency() noexcept
{
    static const std::uint64_t frequency = []() noexcept -> std::uint64_t
    {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) && value.QuadPart > 0 ? static_cast<std::uint64_t>(value.QuadPart) : 0;
    }();
    return frequency;
}

/// @brief Native Clock の生値と取得区間を残す。失敗も標本として保持し、通常の提出結果を変えない
void trace_calibration(ID3D12CommandQueue &a_queue, std::uint64_t a_identity, QueueType a_type, std::uint64_t a_fence,
                       const char *a_phase) noexcept
{
    if (auto *sink = timing_trace_gpu_sink())
    {
        TimingTraceGpuRecord record;
        record.name = a_phase;
        record.frame = timing_trace_frame();
        record.queue = a_identity;
        record.queueType = static_cast<std::uint32_t>(a_type);
        record.detail = a_fence;
        LARGE_INTEGER before{}, after{};
        QueryPerformanceCounter(&before);
        // GPU Tick と CPU Tick の対応を校正情報として取得する
        record.status = a_queue.GetClockCalibration(&record.beginTick, &record.cpuTick);
        QueryPerformanceCounter(&after);
        // Clock ID は Windows Adapter 側の識別子。共通 DTO は Native の時計名を持たない
        record.cpuClockId = k_performanceCounterClock;
        record.cpuFrequency = cpu_clock_frequency();
        record.cpuBefore = before.QuadPart;
        record.cpuAfter = after.QuadPart;
        // GPU Timestamp の周波数を校正記録に含める
        const auto frequencyResult = a_queue.GetTimestampFrequency(&record.frequency);
        if (SUCCEEDED(record.status) && FAILED(frequencyResult))
        {
            record.status = frequencyResult;
        }
        sink->recordGpu(sink->context, record);
    }
}
#endif
} // namespace

/// @brief create の内部でだけ Queue を持たない中間状態を作る
DX12GpuCommandQueue::DX12GpuCommandQueue(CreateToken) noexcept
{
}

/// @brief Queue と Fence の部分生成が外へ漏れないよう順に所有する
Result<std::unique_ptr<DX12GpuCommandQueue>> DX12GpuCommandQueue::create(ID3D12Device& a_device, QueueType a_type,
                                                                          std::uint32_t a_index)
{
    using QueueResult = Result<std::unique_ptr<DX12GpuCommandQueue>>;
    if (a_type != QueueType::Graphics && a_type != QueueType::Compute && a_type != QueueType::Copy)
    {
        return QueueResult::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.create.type"});
    }

    // Queue と専用 Fence を同じ所有者へ生成する
    auto queue = std::make_unique<DX12GpuCommandQueue>(CreateToken{});
    queue->m_device = &a_device;
    queue->m_type = a_type;

    D3D12_COMMAND_QUEUE_DESC descriptor{};
    descriptor.Type = command_list_type(a_type);
    // 指定種類と優先度の GPU Queue を生成する
    const HRESULT queueResult = a_device.CreateCommandQueue(&descriptor, IID_PPV_ARGS(&queue->m_queue));
    if (FAILED(queueResult))
    {
        return QueueResult::failure(queue_error("ID3D12Device.CreateCommandQueue", queueResult));
    }

    // GPU 提出の完了値を保持する Fence を生成する
    const HRESULT fenceResult = a_device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queue->m_fence));
    if (FAILED(fenceResult))
    {
        return QueueResult::failure(queue_error("ID3D12Device.CreateFence", fenceResult));
    }

    // PIX と Debug Layer で同種類の Queue を区別できるよう、種類と Pool 内番号を含める
    const wchar_t* typeName = a_type == QueueType::Graphics ? L"Graphics" :
                              a_type == QueueType::Compute ? L"Compute" : L"Copy";
    std::wstring namePrefix = L"CueEngine DX12 ";
    namePrefix += typeName;
    namePrefix += L" ";
    namePrefix += std::to_wstring(a_index);
    const std::wstring queueName = namePrefix + L" Command Queue";
    const HRESULT queueNameResult = queue->m_queue->SetName(queueName.c_str());
    if (FAILED(queueNameResult))
    {
        report_log_error("DX12GpuCommandQueue", queue_error("ID3D12CommandQueue.SetName", queueNameResult),
                     LogLevel::Warning);
    }
    const std::wstring fenceName = namePrefix + L" Fence";
    const HRESULT fenceNameResult = queue->m_fence->SetName(fenceName.c_str());
    if (FAILED(fenceNameResult))
    {
        report_log_error("DX12GpuCommandQueue", queue_error("ID3D12Fence.SetName", fenceNameResult),
                     LogLevel::Warning);
    }

    queue->m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!queue->m_fenceEvent)
    {
        return QueueResult::failure(
            {ErrorCategory::PlatformFailure, "CreateEventW", static_cast<std::int64_t>(GetLastError())});
    }
    return QueueResult::success(std::move(queue));
}

/// @brief CPU 待機 Event を先に閉じてから COM Resource を解放する
DX12GpuCommandQueue::~DX12GpuCommandQueue()
{
    if (m_fenceEvent)
    {
        CloseHandle(m_fenceEvent);
    }
}

/// @brief Queue の作成時に確定した種類を返す
QueueType DX12GpuCommandQueue::type() const noexcept
{
    return m_type;
}

/// @brief Queue と Completion が共有する Fence の生存期間内で Timeline を識別する
std::uint64_t DX12GpuCommandQueue::identity() const noexcept
{
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(m_fence.Get()));
}

/// @brief Native 外部提出を除く最新の追跡済み完了点を読み取る
std::uint64_t DX12GpuCommandQueue::latest_fence_value() const noexcept
{
    return m_fenceValue.load(std::memory_order_acquire);
}

/// @brief Command 提出元と Queue の Device が一致するか検証するために返す
ID3D12Device* DX12GpuCommandQueue::device() const noexcept
{
    return m_device.Get();
}

/// @brief Present と同じ Graphics Queue を DXGI へ渡す
ID3D12CommandQueue* DX12GpuCommandQueue::command_queue() const noexcept
{
    return m_queue.Get();
}

/// @brief Queue の Lease が解放されても Fence を生存させる参照を返す
Microsoft::WRL::ComPtr<ID3D12Fence> DX12GpuCommandQueue::completion_fence() const noexcept
{
    return m_fence;
}

/// @brief 正常に Signal できた値だけを次の待機対象として記録する
Result<std::uint64_t> DX12GpuCommandQueue::signal()
{
    std::lock_guard lock(m_mutex);
    if (m_isPoisoned)
    {
        return Result<std::uint64_t>::failure({ErrorCategory::Fatal, "DX12GpuCommandQueue.signal.poisoned"});
    }
    auto result = signal_locked();
    if (!result.has_value())
    {
        m_isPoisoned = true;
        auto error = *result.try_error();
        error.category = ErrorCategory::Fatal;
        return Result<std::uint64_t>::failure(std::move(error));
    }
    return result;
}

/// @brief Command 投入と Fence 発行の間に別の投入を割り込ませない
Result<std::uint64_t> DX12GpuCommandQueue::submit(std::span<ID3D12CommandList *const> a_lists, bool *a_mayHaveExecuted)
{
    TimingTraceScope traceSubmit("Queue.Submit");
    if (a_mayHaveExecuted)
    {
        *a_mayHaveExecuted = false;
    }
    if (a_lists.empty() || a_lists.size() > (std::numeric_limits<UINT>::max)())
    {
        return Result<std::uint64_t>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.submit.count"});
    }
    // 空の CommandList や Device の異なる提出を拒否する
    for (ID3D12CommandList* list : a_lists)
    {
        if (!list || list->GetType() != command_list_type(m_type))
        {
            return Result<std::uint64_t>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.submit.type"});
        }
        // 異なる Device の CommandList を GPU へ提出する前に拒否する
        Microsoft::WRL::ComPtr<ID3D12Device> listDevice;
        const HRESULT deviceResult = list->GetDevice(IID_PPV_ARGS(&listDevice));
        if (FAILED(deviceResult))
        {
            return Result<std::uint64_t>::failure(queue_error("ID3D12DeviceChild.GetDevice", deviceResult));
        }
        if (listDevice.Get() != m_device.Get())
        {
            return Result<std::uint64_t>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.submit.device"});
        }
    }

    TimingTraceScope traceLock("Queue.SubmitLock");
    std::lock_guard lock(m_mutex);
    traceLock.finish();
    if (m_isPoisoned)
    {
        return Result<std::uint64_t>::failure({ErrorCategory::Fatal, "DX12GpuCommandQueue.submit.poisoned"});
    }
    if (m_fenceValue.load() == (std::numeric_limits<std::uint64_t>::max)())
    {
        m_isPoisoned = true;
        return Result<std::uint64_t>::failure({ErrorCategory::Fatal, "DX12GpuCommandQueue.submit.overflow"});
    }
    // 呼出直前からは HRESULT がないため、Signal 失敗時にも投入済みとして扱う
    if (a_mayHaveExecuted)
    {
        *a_mayHaveExecuted = true;
    }
#if defined(CUE_ENABLE_TIMING_TRACE)
    trace_calibration(*m_queue.Get(), identity(), m_type, m_fenceValue.load() + 1, "BeforeSubmit");
    // GPU Trace の記録先がある場合だけ校正情報を採取する
    auto *traceSink = timing_trace_gpu_sink();
    LARGE_INTEGER submitBegin{}, submitEnd{};
    if (traceSink)
    {
        QueryPerformanceCounter(&submitBegin);
    }
#endif
    // 記録済み CommandList を GPU Queue の実行順へ追加する
    m_queue->ExecuteCommandLists(static_cast<UINT>(a_lists.size()), a_lists.data());
#if defined(CUE_ENABLE_TIMING_TRACE)
    if (traceSink)
    {
        QueryPerformanceCounter(&submitEnd);
    }
#endif
    // Signal 失敗時も作業自体は投入済みなので、呼出側は Resource を保持して停止する
    // 実行後の Fence 値をこの提出の完了点として返す
    auto signalResult = signal_locked();
#if defined(CUE_ENABLE_TIMING_TRACE)
    if (traceSink)
    {
        TimingTraceGpuRecord record;
        record.kind = 1;
        record.name = "ExecuteCommandLists";
        record.frame = timing_trace_frame();
        record.queue = identity();
        record.queueType = static_cast<std::uint32_t>(m_type);
        record.detail = signalResult.has_value() ? *signalResult.try_value() : 0;
        record.cpuClockId = k_performanceCounterClock;
        record.cpuFrequency = cpu_clock_frequency();
        record.cpuBefore = submitBegin.QuadPart;
        record.cpuAfter = submitEnd.QuadPart;
        record.status = signalResult.has_value() ? 0 : -1;
        traceSink->recordGpu(traceSink->context, record);
    }
#endif
    if (!signalResult.has_value())
    {
        m_isPoisoned = true;
        m_hasUnknownSubmission = true;
        auto error = *signalResult.try_error();
        error.category = ErrorCategory::Fatal;
        return Result<std::uint64_t>::failure(std::move(error));
    }
    return signalResult;
}

/// @brief Queue の排他保持中に次の Fence 値を発行する
Result<std::uint64_t> DX12GpuCommandQueue::signal_locked()
{
    const std::uint64_t currentValue = m_fenceValue.load();
    if (currentValue == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<std::uint64_t>::failure({ErrorCategory::InvalidState, "DX12GpuCommandQueue.signal.overflow"});
    }
    const std::uint64_t nextValue = currentValue + 1;
    // ExecuteCommandLists の提出時間と、Fence 発行 API 内で待った時間を分離する
    TimingTraceScope traceSignal("Queue.Signal", nextValue);
    const HRESULT result = m_queue->Signal(m_fence.Get(), nextValue);
    traceSignal.finish(static_cast<std::uint32_t>(result));
    if (FAILED(result))
    {
        return Result<std::uint64_t>::failure(queue_error("ID3D12CommandQueue.Signal", result));
    }
    m_fenceValue.store(nextValue);
    m_hasUnfencedWait = false;
    return Result<std::uint64_t>::success(nextValue);
}

/// @brief 未発行値への無限待機を拒否してから完了通知を待つ
Result<void> DX12GpuCommandQueue::wait_for_fence(std::uint64_t a_fenceValue)
{
    // 長い GPU 待機も一定時間ごとに Device の状態を再確認する
    while (true)
    {
        auto result = wait_for_fence_for(a_fenceValue, std::chrono::milliseconds(100));
        if (!result.has_value())
        {
            return Result<void>::failure(*result.try_error());
        }
        if (*result.try_value())
        {
#if defined(CUE_ENABLE_TIMING_TRACE)
            trace_calibration(*m_queue.Get(), identity(), m_type, a_fenceValue, "AfterFenceComplete");
#endif
            return Result<void>::success();
        }
    }
}

/// @brief GPU 完了で即時起床し、Timeout / Message は未完了として呼出側の取消判定へ戻す
Result<bool> DX12GpuCommandQueue::wait_for_fence_for(std::uint64_t a_fenceValue, std::chrono::milliseconds a_timeout,
                                                     bool a_wakesForMessages, bool *a_didWait)
{
    TimingTraceScope traceScope("Fence.Wait");
    if (a_didWait)
    {
        *a_didWait = false;
    }
    if (a_timeout.count() < 0 || a_timeout.count() >= INFINITE)
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.wait_for_fence.timeout"});
    }
    if (a_fenceValue > m_fenceValue.load())
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.wait_for_fence.value"});
    }
    if (a_fenceValue == 0)
    {
        return Result<bool>::success(true);
    }
    // 一つの自動 Reset Event を複数の CPU 待機者に同時登録しない
    std::lock_guard waitLock(m_waitMutex);
    const std::uint64_t completed = m_fence->GetCompletedValue();
    if (completed == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<bool>::failure(
            // Device 喪失を確認し、完了待ちを正常終了と混同しない
            queue_error("ID3D12Device.GetDeviceRemovedReason", m_device->GetDeviceRemovedReason()));
    }
    if (completed >= a_fenceValue)
    {
        return Result<bool>::success(true);
    }

    if (m_registeredFence != a_fenceValue)
    {
        // Fence が指定値に達したときの通知先 Event を登録する
        const HRESULT result = m_fence->SetEventOnCompletion(a_fenceValue, m_fenceEvent);
        if (FAILED(result))
        {
            return Result<bool>::failure(queue_error("ID3D12Fence.SetEventOnCompletion", result));
        }
        m_registeredFence = a_fenceValue;
    }
    if (a_didWait)
    {
        *a_didWait = a_timeout.count() != 0;
    }
    TimingTraceScope traceEvent(a_timeout.count() == 1 ? "Fence.Event1ms" : "Fence.Event", a_fenceValue);
    const HANDLE event = m_fenceEvent;
    const DWORD waitResult = a_wakesForMessages
                                 ? MsgWaitForMultipleObjectsEx(1, &event, static_cast<DWORD>(a_timeout.count()),
                                                               QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                                 : WaitForSingleObject(event, static_cast<DWORD>(a_timeout.count()));
    traceEvent.finish(waitResult);
#if defined(CUE_ENABLE_TIMING_TRACE)
    if (waitResult == WAIT_OBJECT_0)
    {
        trace_calibration(*m_queue.Get(), identity(), m_type, a_fenceValue, "AfterFenceWait");
    }
#endif
    if (waitResult != WAIT_OBJECT_0 && waitResult != WAIT_TIMEOUT &&
        !(a_wakesForMessages && waitResult == WAIT_OBJECT_0 + 1))
    {
        return Result<bool>::failure({ErrorCategory::PlatformFailure, "DX12GpuCommandQueue.wait_for_fence.event",
                                      static_cast<std::int64_t>(GetLastError())});
    }
    if (m_fence->GetCompletedValue() == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<bool>::failure(
            // Device 喪失を確認し、完了待ちを正常終了と混同しない
            queue_error("ID3D12Device.GetDeviceRemovedReason", m_device->GetDeviceRemovedReason()));
    }
    return Result<bool>::success(is_fence_complete(a_fenceValue));
}

/// @brief Device Lost の Sentinel を完了値として扱わない
bool DX12GpuCommandQueue::is_fence_complete(std::uint64_t a_fenceValue) const noexcept
{
    if (a_fenceValue > m_fenceValue.load())
    {
        return false;
    }
    const std::uint64_t completed = m_fence->GetCompletedValue();
    return completed != (std::numeric_limits<std::uint64_t>::max)() && completed >= a_fenceValue;
}

/// @brief 発行済みの別 Queue の Fence だけを GPU 側で待つ
Result<void> DX12GpuCommandQueue::wait_for_queue(IQueueContext& a_queue, std::uint64_t a_fenceValue)
{
    auto* other = dynamic_cast<DX12GpuCommandQueue*>(&a_queue);
    if (!other || other->m_device.Get() != m_device.Get() || a_fenceValue == 0 ||
        a_fenceValue > other->m_fenceValue.load())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuCommandQueue.wait_for_queue"});
    }
    std::lock_guard lock(m_mutex);
    if (m_isPoisoned)
    {
        return Result<void>::failure({ErrorCategory::Fatal, "DX12GpuCommandQueue.wait_for_queue.poisoned"});
    }
    const HRESULT result = m_queue->Wait(other->m_fence.Get(), a_fenceValue);
    if (FAILED(result))
    {
        m_isPoisoned = true;
        // Queue 間待機の失敗を保持し、以後の提出を正常扱いしない
        auto error = queue_error("ID3D12CommandQueue.Wait", result);
        error.category = ErrorCategory::Fatal;
        return Result<void>::failure(std::move(error));
    }
    m_hasUnfencedWait = true;
    return Result<void>::success();
}

/// @brief Timestamp の基準を Queue から取得し、失敗理由を返す
Result<std::uint64_t> DX12GpuCommandQueue::get_timestamp_frequency() const
{
    TimingTraceScope traceFrequency("Queue.TimestampFrequency");
    std::uint64_t frequency = 0;
    // この Queue の Timestamp を秒へ換算する周波数を取得する
    const HRESULT result = m_queue->GetTimestampFrequency(&frequency);
    if (FAILED(result))
    {
        return Result<std::uint64_t>::failure(queue_error("ID3D12CommandQueue.GetTimestampFrequency", result));
    }
    return Result<std::uint64_t>::success(frequency);
}

/// @brief 最終投入点を Signal して GPU の作業完了を確認する
Result<void> DX12GpuCommandQueue::wait_idle()
{
    // 致命的な提出後も、停止処理だけは後続 Signal で完了を証明できるようにする
    bool hadUnknownSubmission = false;
    // Queue の現在位置に完了点を置いてから CPU で待つ
    Result<std::uint64_t> signalResult = [&] {
        std::lock_guard lock(m_mutex);
        hadUnknownSubmission = m_hasUnknownSubmission;
        auto result = signal_locked();
        if (!result.has_value())
        {
            m_isPoisoned = true;
        }
        return result;
    }();
    if (!signalResult.has_value())
    {
        auto error = *signalResult.try_error();
        error.category = ErrorCategory::Fatal;
        return Result<void>::failure(std::move(error));
    }
    auto waitResult = wait_for_fence(signalResult.take_value());
    if (!waitResult.has_value())
    {
        std::lock_guard lock(m_mutex);
        m_isPoisoned = true;
        auto error = *waitResult.try_error();
        error.category = ErrorCategory::Fatal;
        return Result<void>::failure(std::move(error));
    }
    if (hadUnknownSubmission)
    {
        std::lock_guard lock(m_mutex);
        m_hasUnknownSubmission = false;
    }
    return Result<void>::success();
}

/// @brief Queue が致命的な失敗後に新規作業を拒否しているか返す
bool DX12GpuCommandQueue::is_poisoned() const noexcept
{
    std::lock_guard lock(m_mutex);
    return m_isPoisoned;
}

/// @brief 最後の Fence または Fence 不明の提出が未完了か調べる
bool DX12GpuCommandQueue::has_unconfirmed_work() const noexcept
{
    std::lock_guard lock(m_mutex);
    if (m_hasUnknownSubmission || m_hasUnfencedWait)
    {
        return true;
    }
    const std::uint64_t lastFence = m_fenceValue.load();
    return lastFence != 0 && !is_fence_complete(lastFence);
}

/// @brief Pool と Lease の間で Queue と貸出状態を共有する
struct DX12QueuePool::State
{
    // 最後の Lease が GPU 完了を確認するまで Backend の Descriptor Heap を保持する
    std::shared_ptr<const void> gpuLifetime;
    std::array<std::unique_ptr<DX12GpuCommandQueue>, k_queueCount> queues{};
    std::array<bool, k_queueCount> borrowed{};
    std::mutex mutex;
    bool stopping = false;
    bool waitedIdle = false;

    /// @brief 最後の Lease が消えた時も GPU 完了を待ってから Queue を解放する
    ~State()
    {
        if (!waitedIdle)
        {
            auto result = wait_idle();
            if (!result.has_value())
            {
                report_log_error("DX12QueuePool.State", *result.try_error(), LogLevel::Error);
                // すべての Queue の GPU 利用を回収してから実体を解放する
                for (const auto& queue : queues)
                {
                    if (queue && queue->has_unconfirmed_work() && !is_device_removed(queue->device()))
                    {
                        // GPU 完了を証明できない Queue を破棄しない
                        std::terminate();
                    }
                }
            }
        }
    }

    /// @brief 部分生成中の Queue も含め、存在する Queue の GPU 完了を待つ
    [[nodiscard]] Result<void> wait_idle()
    {
        std::optional<Error> firstError;
        for (const auto& queue : queues)
        {
            if (!queue)
            {
                continue;
            }
            auto result = queue->wait_idle();
            if (!result.has_value() && !firstError)
            {
                firstError = *result.try_error();
            }
        }
        if (firstError)
        {
            return Result<void>::failure(std::move(*firstError));
        }
        waitedIdle = true;
        return Result<void>::success();
    }
};

/// @brief create の内部でだけ空の Pool を構築する
DX12QueuePool::DX12QueuePool(CreateToken) noexcept
{
}

/// @brief 停止を試み、残る Lease の解放後に Queue を破棄する
DX12QueuePool::~DX12QueuePool()
{
    auto result = shutdown();
    if (!result.has_value() && result.try_error()->category != ErrorCategory::InvalidState)
    {
        report_log_error("DX12QueuePool.shutdown", *result.try_error(), LogLevel::Error);
    }
}

/// @brief 全 Queue を先に作り、失敗時は生成済み Queue を自動解放する
Result<std::unique_ptr<DX12QueuePool>> DX12QueuePool::create(DX12RenderDevice& a_device,
                                                              std::shared_ptr<const void> a_gpuLifetime)
{
    using PoolResult = Result<std::unique_ptr<DX12QueuePool>>;
    if (!a_device.device())
    {
        return PoolResult::failure({ErrorCategory::InvalidArgument, "DX12QueuePool.create.device"});
    }
    auto pool = std::make_unique<DX12QueuePool>(CreateToken{});
    pool->m_state = std::make_shared<State>();
    pool->m_state->gpuLifetime = std::move(a_gpuLifetime);
    // Graphics・Compute・Copy の各種類に設定数の Queue を用意する
    for (std::size_t index = 0; index < k_queueCount; ++index)
    {
        const QueueType type = index < k_graphicsCount ? QueueType::Graphics
                               : index < k_graphicsCount + k_computeCount ? QueueType::Compute
                                                                          : QueueType::Copy;
        const std::uint32_t typeIndex = type == QueueType::Graphics ? static_cast<std::uint32_t>(index)
                                        : type == QueueType::Compute
                                            ? static_cast<std::uint32_t>(index - k_graphicsCount)
                                            : static_cast<std::uint32_t>(index - k_graphicsCount - k_computeCount);
        auto queueResult = DX12GpuCommandQueue::create(*a_device.device(), type, typeIndex);
        if (!queueResult.has_value())
        {
            return PoolResult::failure(*queueResult.try_error());
        }
        pool->m_state->queues[index] = queueResult.take_value();
    }
    return PoolResult::success(std::move(pool));
}

/// @brief 共有状態を保持する Lease を作り、破棄時に自動返却する
Result<queueLease> DX12QueuePool::acquire(QueueType a_type)
{
    if (a_type != QueueType::Graphics && a_type != QueueType::Compute && a_type != QueueType::Copy)
    {
        return Result<queueLease>::failure({ErrorCategory::InvalidArgument, "DX12QueuePool.acquire.type"});
    }
    auto state = m_state;
    std::lock_guard lock(state->mutex);
    if (state->stopping)
    {
        return Result<queueLease>::failure({ErrorCategory::InvalidState, "DX12QueuePool.acquire.stopping"});
    }
    // 指定種類の Queue のうち、貸出中でない実体を選ぶ
    for (std::size_t index = 0; index < k_queueCount; ++index)
    {
        if (!state->borrowed[index] && !state->queues[index]->is_poisoned() &&
            state->queues[index]->type() == a_type)
        {
            queueLease lease(state->queues[index].get(), [state, index](IQueueContext*) mutable {
                {
                    std::lock_guard leaseLock(state->mutex);
                    state->borrowed[index] = false;
                }
                // reset() 後も Deleter 自体は残るため、共有所有をここで明示的に終える
                state.reset();
            });
            state->borrowed[index] = true;
            state->waitedIdle = false;
            return Result<queueLease>::success(std::move(lease));
        }
    }
    return Result<queueLease>::failure({ErrorCategory::InvalidState, "DX12QueuePool.acquire.capacity"});
}

/// @brief Queue を破棄する前に全種類の GPU 作業を完了させる
Result<void> DX12QueuePool::wait_idle()
{
    const auto state = m_state;
    std::lock_guard lock(state->mutex);
    // 外部が借用中の Queue を所有者側から待機・回収しない
    for (bool borrowed : state->borrowed)
    {
        if (borrowed)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12QueuePool.wait_idle.borrowed"});
        }
    }
    return state->wait_idle();
}

/// @brief 新規貸出を停止し、借用中なら寿命を Lease に引き継ぐ
Result<void> DX12QueuePool::shutdown()
{
    const auto state = m_state;
    if (!state)
    {
        return Result<void>::success();
    }
    std::lock_guard lock(state->mutex);
    state->stopping = true;
    for (bool borrowed : state->borrowed)
    {
        if (borrowed)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12QueuePool.shutdown.borrowed"});
        }
    }
    return state->wait_idle();
}
} // namespace cue::dx12
