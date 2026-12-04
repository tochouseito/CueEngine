#include "WindowsAsyncFile.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <Memory/MemoryAllocator.h>

namespace cue::detail
{
namespace
{
/// @brief 取得に成功した Handle を、最後の所有者が破棄された時点で閉じる
struct CloseHandleDeleter final
{
    /// @brief 一時所有者と通常の回収で同じ解放経路を使う
    void operator()(void *a_handle) const noexcept
    {
        CloseHandle(a_handle);
    }
};
using nativeHandle = std::unique_ptr<void, CloseHandleDeleter>;

/// @brief File の公開所有者と実行中の要求が同じ Handle を保持する
struct AsyncFileHandle final
{
    nativeHandle handle;
};

/// @brief 一要求だけの Buffer、Offset、完了 Event を一緒に固定する
class WindowsAsyncRead final : public IAsyncRead
{
    using completionResult = Result<std::optional<AsyncReadCompletion>>;

  public:
    /// @brief Native の書込み先と OVERLAPPED を発行前に用意する
    WindowsAsyncRead(std::shared_ptr<AsyncFileHandle> a_file, MemoryBuffer a_buffer, nativeHandle a_event,
                     std::uint64_t a_offset) noexcept
        : m_file(std::move(a_file)), m_buffer(std::move(a_buffer)), m_event(std::move(a_event))
    {
        m_overlapped.Offset = static_cast<DWORD>(a_offset);
        m_overlapped.OffsetHigh = static_cast<DWORD>(a_offset >> 32);
        m_overlapped.hEvent = m_event.get();
    }

    /// @brief 未回収要求を取り消し、完了 Event が通知されるまで書込み先を保つ
    ~WindowsAsyncRead() override
    {
        if (m_submitted && !m_nativeFinished)
        {
            CancelIoEx(m_file->handle.get(), &m_overlapped);
            if (WaitForSingleObject(m_event.get(), INFINITE) != WAIT_OBJECT_0)
                std::terminate(); // 正常な完了を確認せず、OS が借用中の領域を解放しない
        }
    }

    /// @brief 共有 Cursor から独立した位置で読込を発行する。要求を公開する前に一度だけ呼ぶ
    [[nodiscard]] Result<void> start()
    {
        if (m_buffer.size() == 0)
            return Result<void>::success();

        if (ReadFile(m_file->handle.get(), m_buffer.bytes().data(), static_cast<DWORD>(m_buffer.size()), nullptr,
                     &m_overlapped))
        {
            m_submitted = true;
            m_nativeFinished = true;
            return Result<void>::success();
        }

        const auto error = GetLastError();
        if (error == ERROR_IO_PENDING)
            m_submitted = true;
        else if (error == ERROR_HANDLE_EOF)
            m_status = AsyncReadStatus::EndOfFile;
        else if (error == ERROR_OPERATION_ABORTED)
            m_status = AsyncReadStatus::Cancelled;
        else
            return Result<void>::failure({ErrorCategory::PlatformFailure, "ReadFile.async", error});
        return Result<void>::success();
    }

    /// @brief 完了 Event を待たずに確認し、終端結果は一度だけ移す
    [[nodiscard]] completionResult poll() override
    {
        return collect(0);
    }

    /// @brief 完了 Event まで待ち、実際の転送結果を回収する
    [[nodiscard]] Result<AsyncReadCompletion> wait() override
    {
        auto result = collect(INFINITE);
        if (!result.has_value())
            return Result<AsyncReadCompletion>::failure(std::move(*result.try_error()));
        auto completion = result.take_value();
        if (!completion)
            return Result<AsyncReadCompletion>::failure({ErrorCategory::InvalidState, "AsyncRead.wait.pending"});
        return Result<AsyncReadCompletion>::success(std::move(*completion));
    }

    /// @brief この要求だけを取り消す。完了状態と Buffer の所有権は変更しない
    [[nodiscard]] Result<void> cancel() override
    {
        // Handle と OVERLAPPED のアドレスは破棄まで固定し、別 Thread の wait と交差できる
        if (!m_submitted || CancelIoEx(m_file->handle.get(), &m_overlapped))
            return Result<void>::success();
        const auto error = GetLastError();
        if (error == ERROR_NOT_FOUND)
            return Result<void>::success();
        return Result<void>::failure({ErrorCategory::PlatformFailure, "CancelIoEx", error});
    }

  private:
    /// @brief OS が完了するまで Buffer に触れず、完了時だけ所有権を渡すか回収する
    [[nodiscard]] completionResult collect(DWORD a_timeout)
    {
        if (m_consumed)
            return completionResult::failure({ErrorCategory::InvalidState, "AsyncRead.consumed"});

        DWORD bytesRead = 0;
        if (m_submitted)
        {
            if (!m_nativeFinished)
            {
                const auto waitResult = WaitForSingleObject(m_event.get(), a_timeout);
                if (waitResult == WAIT_TIMEOUT)
                    return completionResult::success(std::nullopt);
                if (waitResult != WAIT_OBJECT_0)
                    return completionResult::failure(
                        {ErrorCategory::PlatformFailure, "AsyncRead.wait", GetLastError()});
                m_nativeFinished = true;
            }

            if (!GetOverlappedResult(m_file->handle.get(), &m_overlapped, &bytesRead, FALSE))
            {
                const auto error = GetLastError();
                if (error == ERROR_IO_INCOMPLETE)
                {
                    m_nativeFinished = false;
                    return completionResult::success(std::nullopt);
                }
                bytesRead = 0;
                if (error == ERROR_HANDLE_EOF)
                    m_status = AsyncReadStatus::EndOfFile;
                else if (error == ERROR_OPERATION_ABORTED)
                    m_status = AsyncReadStatus::Cancelled;
                else
                {
                    m_consumed = true;
                    m_buffer.reset();
                    return completionResult::failure({ErrorCategory::PlatformFailure, "GetOverlappedResult", error});
                }
            }
            else if (bytesRead == 0)
                m_status = AsyncReadStatus::EndOfFile;
        }

        m_consumed = true;
        if (bytesRead > m_buffer.size())
        {
            m_buffer.reset();
            return completionResult::failure({ErrorCategory::PlatformFailure, "AsyncRead.invalid_byte_count"});
        }
        if (m_status != AsyncReadStatus::Completed)
            m_buffer.reset();
        return completionResult::success(AsyncReadCompletion{m_status, bytesRead, std::move(m_buffer)});
    }

    std::shared_ptr<AsyncFileHandle> m_file;
    MemoryBuffer m_buffer;
    nativeHandle m_event;
    OVERLAPPED m_overlapped{};
    AsyncReadStatus m_status = AsyncReadStatus::Completed;
    bool m_submitted = false;
    bool m_nativeFinished = false;
    bool m_consumed = false;
};

/// @brief 範囲指定専用の Handle を複数の独立した読込要求へ貸し出す
class WindowsAsyncFile final : public IAsyncFile
{
  public:
    /// @brief 成功した Open の Handle を共有所有する
    explicit WindowsAsyncFile(std::shared_ptr<AsyncFileHandle> a_file) noexcept : m_file(std::move(a_file))
    {
    }

    /// @brief Path で開き直さず、読込に使う Handle の実サイズを照会する
    [[nodiscard]] Result<std::uint64_t> size() const override
    {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(m_file->handle.get(), &size))
            return Result<std::uint64_t>::failure({ErrorCategory::PlatformFailure, "GetFileSizeEx.async", GetLastError()});
        return Result<std::uint64_t>::success(static_cast<std::uint64_t>(size.QuadPart));
    }

    /// @brief Native の上限を照合し、要求の Buffer と Event を確保して発行する
    [[nodiscard]] Result<std::unique_ptr<IAsyncRead>> read(std::uint64_t a_offset, std::size_t a_length,
                                                           const MemoryAllocator &a_allocator) override
    {
        using readResult = Result<std::unique_ptr<IAsyncRead>>;
        constexpr auto k_maxOffset = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
        if (a_length > (std::numeric_limits<DWORD>::max)() || a_offset > k_maxOffset ||
            a_length > k_maxOffset - a_offset)
            return readResult::failure({ErrorCategory::InvalidArgument, "AsyncFile.read.range"});

        try
        {
            auto buffer = a_allocator.allocate(a_length);
            if (!buffer.has_value())
                return readResult::failure(std::move(*buffer.try_error()));

            nativeHandle event;
            if (a_length != 0)
            {
                // 各要求の Manual-reset Event は、別の同時読込の通知と混在しない
                event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
                if (!event)
                    return readResult::failure(
                        {ErrorCategory::PlatformFailure, "CreateEventW.async_read", GetLastError()});
            }

            auto request = std::make_unique<WindowsAsyncRead>(m_file, buffer.take_value(), std::move(event), a_offset);
            auto started = request->start();
            if (!started.has_value())
                return readResult::failure(std::move(*started.try_error()));
            return readResult::success(std::move(request));
        }
        catch (const std::bad_alloc &)
        {
            return readResult::failure({ErrorCategory::PlatformFailure, "AsyncFile.read.allocation"});
        }
    }

  private:
    std::shared_ptr<AsyncFileHandle> m_file;
};
} // namespace

Result<std::unique_ptr<IAsyncFile>> open_windows_async_file(const std::wstring &a_path)
{
    using openResult = Result<std::unique_ptr<IAsyncFile>>;
    const auto opened = CreateFileW(a_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (opened == INVALID_HANDLE_VALUE)
        return openResult::failure({ErrorCategory::PlatformFailure, "CreateFileW.async", GetLastError()});

    nativeHandle handle(opened);
    if (GetFileType(handle.get()) != FILE_TYPE_DISK)
        return openResult::failure({ErrorCategory::InvalidArgument, "AsyncFile.open.type"});

    // File の破棄後も発行済み要求が Native Handle を閉じずに保つ
    auto file = std::make_shared<AsyncFileHandle>(AsyncFileHandle{std::move(handle)});
    return openResult::success(std::make_unique<WindowsAsyncFile>(std::move(file)));
}
} // namespace cue::detail
