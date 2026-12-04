#pragma once

#include <optional>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace cue::tests
{
/// @brief この Test が起動した Play 子だけへ接続し、失敗でも自前の Debug Event を解放する
class DebugConnection final
{
  public:
    /// @brief Debugger としての接続前状態を作る
    DebugConnection() = default;
    /// @brief Debug Event と接続の所有を複製しない
    DebugConnection(const DebugConnection &) = delete;
    /// @brief Debug Event と接続の所有を上書きしない
    DebugConnection &operator=(const DebugConnection &) = delete;
    /// @brief 保留 Event を続行し、接続を外してから PlayClient の Job 回収へ戻す
    ~DebugConnection()
    {
        release();
        if (m_processId)
            DebugActiveProcessStop(m_processId);
    }
    /// @brief Owner Thread が保持する子へだけ接続する
    bool attach(DWORD a_processId)
    {
        if (!a_processId || !DebugActiveProcess(a_processId))
            return false;
        m_processId = a_processId;
        return DebugSetProcessKillOnExit(FALSE) != FALSE;
    }
    /// @brief 非待機で既存 Event を処理し、最初の Breakpoint だけを保留できる
    bool pump(bool a_holdBreakpoint = false)
    {
        DEBUG_EVENT event{};
        while (WaitForDebugEvent(&event, 0))
        {
            if (event.dwProcessId != m_processId)
                return false;
            if (event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT && event.u.CreateProcessInfo.hFile)
                CloseHandle(event.u.CreateProcessInfo.hFile);
            if (event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && event.u.LoadDll.hFile)
                CloseHandle(event.u.LoadDll.hFile);
            if (event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
                event.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_BREAKPOINT && a_holdBreakpoint)
            {
                m_held = event;
                return true;
            }
            const auto status = event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
                                        event.u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT
                                    ? DBG_EXCEPTION_NOT_HANDLED
                                    : DBG_CONTINUE;
            if (!ContinueDebugEvent(event.dwProcessId, event.dwThreadId, status))
                return false;
            if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT)
            {
                m_processId = 0;
                break;
            }
        }
        return true;
    }
    /// @brief 明示的に停止している Native Breakpoint があるか返す
    bool is_held() const noexcept
    {
        return m_held.has_value();
    }
    /// @brief 接続時の Breakpoint を続行し、子へ Script 開始を処理させる
    bool release() noexcept
    {
        if (!m_held)
            return true;
        const auto event = *m_held;
        if (!ContinueDebugEvent(event.dwProcessId, event.dwThreadId, DBG_CONTINUE))
        {
            return false;
        }
        m_held.reset();
        return true;
    }

  private:
    DWORD m_processId = 0;
    std::optional<DEBUG_EVENT> m_held;
};
} // namespace cue::tests
