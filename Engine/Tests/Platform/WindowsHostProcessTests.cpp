
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace
{
struct WindowSearch final
{
    DWORD processId;
    HWND handle = nullptr;
};

/// @brief Test対象Processの表示中Main Windowを探す
BOOL CALLBACK find_window(HWND a_handle, LPARAM a_context)
{
    // 子 Process に属する表示中 Window だけを Test 対象にする
    auto* search = reinterpret_cast<WindowSearch*>(a_context);
    DWORD processId = 0;
    GetWindowThreadProcessId(a_handle, &processId);
    if (processId == search->processId && IsWindowVisible(a_handle))
    {
        search->handle = a_handle;
        return FALSE;
    }
    return TRUE;
}

/// @brief Window状態の反映をProcessをブロックせずに待つ
bool wait_for_window_state(HWND a_window, HANDLE a_process, DWORD a_timeout, bool a_isZoomed, bool a_isIconic,
                           bool a_checkZoom = true)
{
    const auto deadline = GetTickCount64() + a_timeout;
    while (GetTickCount64() < deadline)
    {
        if (WaitForSingleObject(a_process, 0) != WAIT_TIMEOUT || !IsWindow(a_window))
        {
            return false;
        }
        if (static_cast<bool>(IsIconic(a_window)) == a_isIconic &&
            (a_isIconic || !a_checkZoom || static_cast<bool>(IsZoomed(a_window)) == a_isZoomed))
        {
            return true;
        }
        Sleep(20);
    }
    return false;
}

/// @brief 製品HostへResizeと最小化・復帰を送りProcessの継続を確認する
int exercise_window_states(HWND a_window, HANDLE a_process, DWORD a_timeout)
{
    // 別Processへの同期Window操作はそのMessage Threadが止まるとTest自体も止まる
    RECT originalSize{};
    const auto started = GetTickCount64();
    if (!GetClientRect(a_window, &originalSize) || !PostMessageW(a_window, WM_SYSCOMMAND, SC_MAXIMIZE, 0))
    {
        std::fprintf(stderr, "Maximize request failed: %lu\n", GetLastError());
        return 6;
    }
    if (!wait_for_window_state(a_window, a_process, a_timeout, true, false))
    {
        std::fprintf(stderr, "Maximize state failed after %llu ms: original=%ldx%ld zoom=%d iconic=%d\n",
                     GetTickCount64() - started, originalSize.right, originalSize.bottom, IsZoomed(a_window),
                     IsIconic(a_window));
        return 6;
    }
    RECT maximizedSize{};
    if (!GetClientRect(a_window, &maximizedSize) ||
        (originalSize.right - originalSize.left == maximizedSize.right - maximizedSize.left &&
         originalSize.bottom - originalSize.top == maximizedSize.bottom - maximizedSize.top))
    {
        std::fprintf(stderr, "Maximize size failed after %llu ms: original=%ldx%ld current=%ldx%ld zoom=%d\n",
                     GetTickCount64() - started, originalSize.right, originalSize.bottom, maximizedSize.right,
                     maximizedSize.bottom, IsZoomed(a_window));
        return 6;
    }
    if (!PostMessageW(a_window, WM_SYSCOMMAND, SC_MINIMIZE, 0) ||
        !wait_for_window_state(a_window, a_process, a_timeout, false, true))
    {
        return 7;
    }
    if (!PostMessageW(a_window, WM_SYSCOMMAND, SC_RESTORE, 0) ||
        !wait_for_window_state(a_window, a_process, a_timeout, false, false, false))
    {
        return 8;
    }
    // 最大化状態から最小化したWindowは一度のRestoreで最大化へ戻る場合がある
    if (IsZoomed(a_window) &&
        (!PostMessageW(a_window, WM_SYSCOMMAND, SC_RESTORE, 0) ||
         !wait_for_window_state(a_window, a_process, a_timeout, false, false)))
    {
        return 8;
    }
    RECT restoredSize{};
    if (!GetClientRect(a_window, &restoredSize) ||
        restoredSize.right - restoredSize.left != originalSize.right - originalSize.left ||
        restoredSize.bottom - restoredSize.top != originalSize.bottom - originalSize.top ||
        WaitForSingleObject(a_process, 200) != WAIT_TIMEOUT)
    {
        return 8;
    }
    return 0;
}

/// @brief WARP の初回 Pipeline 構築を跨ぎ、Window の Message Pump が再び応答できるまで待つ。
bool wait_for_window_response(HWND a_window, HANDLE a_process, ULONGLONG a_deadline)
{
    while (GetTickCount64() < a_deadline)
    {
        if (WaitForSingleObject(a_process, 0) != WAIT_TIMEOUT || !IsWindow(a_window))
        {
            return false;
        }
        DWORD_PTR response = 0;
        if (SendMessageTimeoutW(a_window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &response))
        {
            // 同期 Message は初期化中にも返る。独立した再描画要求を Pump で消費するまで起動扱いにする
            const auto responded = GetTickCount64();
            if (!InvalidateRect(a_window, nullptr, FALSE))
            {
                return false;
            }
            while (GetTickCount64() < a_deadline)
            {
                if (WaitForSingleObject(a_process, 0) != WAIT_TIMEOUT || !IsWindow(a_window))
                {
                    return false;
                }
                if (!GetUpdateRect(a_window, nullptr, FALSE))
                {
                    std::printf("Editor paint after WM_NULL: %llu ms\n", GetTickCount64() - responded);
                    return true;
                }
                Sleep(20);
            }
            return false;
        }
        Sleep(25);
    }
    return false;
}

} // namespace

/// @brief 製品 Host の Window 表示、状態変更、Close を確認する
int wmain(int a_argumentCount, wchar_t* a_arguments[])
{
    if (a_argumentCount < 2 || a_argumentCount > 4)
    {
        return 1;
    }
    const bool isFailureMode = a_argumentCount >= 3 && std::wcscmp(a_arguments[2], L"--project-failure") == 0;
    const bool isResizeMode = a_argumentCount >= 3 && std::wcscmp(a_arguments[2], L"--resize") == 0;
    const bool isSustainMode = a_argumentCount >= 3 && std::wcscmp(a_arguments[2], L"--sustain") == 0;
    const bool isProjectWindow = a_argumentCount == 4 && !isFailureMode;
    const bool isEditorWindow = isProjectWindow || isSustainMode;
    if (a_argumentCount >= 3 && !isResizeMode && !isSustainMode && !isFailureMode)
    {
        return 1;
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    // Editor は起動引数で Sample を選ぶ。Quote を含まない File Path を一つの引数として渡す
    std::wstring command = L"\"" + std::wstring(a_arguments[1]) + L"\"";
    // 引数なし起動は通常動作とし、値のない明示 Flag の拒否を別に検証する
    if (isFailureMode && a_argumentCount == 3)
        command += L" --project";
    if (a_argumentCount == 4)
    {
        if (std::wcschr(a_arguments[3], L'\"'))
        {
            return 1;
        }
        command += L" --project \"" + std::wstring(a_arguments[3]) + L"\"";
    }
    if (!CreateProcessW(a_arguments[1], command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &startup, &process))
    {
        return 2;
    }

    // Editor は Project 指定の有無を問わず、Window 表示前にも WARP の初期化が走る
    // Window 検出と Message Pump の応答には同じ起動期限を使う
    const auto startupBegin = GetTickCount64();
    const auto startupDeadline = startupBegin + (isEditorWindow ? 120'000 : 5'000);
    WindowSearch search{process.dwProcessId};
    while (!search.handle && GetTickCount64() < startupDeadline)
    {
        if (WaitForSingleObject(process.hProcess, 0) != WAIT_TIMEOUT)
        {
            break;
        }
        EnumWindows(&find_window, reinterpret_cast<LPARAM>(&search));
        if (!search.handle)
        {
            Sleep(25);
        }
    }

    int result = search.handle ? 0 : 3;
    if (!search.handle)
    {
        std::fprintf(stderr, "Host window not found after %llu ms\n", GetTickCount64() - startupBegin);
    }
    if (result == 0 && isFailureMode)
    {
        // Project 検証失敗は起動 Error の Dialog だけを表示し、通常の Editor Window を生成しない
        wchar_t title[512]{};
        if (!GetWindowTextW(search.handle, title, static_cast<int>(std::size(title))) ||
            std::wstring_view(title) != L"CueEngine Editor - Project")
        {
            result = 10;
        }
    }
    else if (result == 0 && a_argumentCount == 4)
    {
        // 設定失敗の MessageBox を Main Window の成功と誤認しない
        wchar_t title[512]{};
        if (!GetWindowTextW(search.handle, title, static_cast<int>(std::size(title))) ||
            std::wstring_view(title) != L"CueEngine Editor - RotateCube")
        {
            result = 10;
        }
    }
    // 起動 Scene の Renderer が初期化されると、Window が応答できるようになる。
    if (result == 0 && isEditorWindow && !wait_for_window_response(search.handle, process.hProcess, startupDeadline))
    {
        std::fputs("Editor window did not respond after initialization\n", stderr);
        result = 11;
    }
    // ImGui の約 5 秒の自動保存と Worker の連続進行も製品 Process 上で通過させる。
    if (result == 0 && isSustainMode && WaitForSingleObject(process.hProcess, 6000) != WAIT_TIMEOUT)
    {
        DWORD exitCode = 0;
        GetExitCodeProcess(process.hProcess, &exitCode);
        std::fprintf(stderr, "Host exited before sustain interval: %lu\n", exitCode);
        result = 9;
    }
    if (result == 0 && isResizeMode)
    {
        std::printf("Resize start: %llu ms after launch, zoom=%d\n", GetTickCount64() - startupBegin,
                    IsZoomed(search.handle));
        result = exercise_window_states(search.handle, process.hProcess, isProjectWindow ? 15'000 : 2'000);
    }
    if (result == 0 && !PostMessageW(search.handle, WM_CLOSE, 0, 0))
    {
        result = 3;
    }
    const DWORD closeTimeout = isEditorWindow ? 60'000 : 5'000;
    if (result == 0 && WaitForSingleObject(process.hProcess, closeTimeout) != WAIT_OBJECT_0)
    {
        std::fprintf(stderr, "Host did not exit within %lu ms after WM_CLOSE\n", closeTimeout);
        result = 4;
    }
    if (result == 0)
    {
        DWORD exitCode = 0;
        if (!GetExitCodeProcess(process.hProcess, &exitCode) || exitCode != (isFailureMode ? 1u : 0u))
        {
            result = 5;
        }
    }

    // 失敗時も子 Process と Native Handle を残さない
    if (result != 0)
    {
        DWORD exitCode = 0;
        if (GetExitCodeProcess(process.hProcess, &exitCode))
        {
            std::fprintf(stderr, "Host process test failed: stage=%d childExit=%lu\n", result, exitCode);
        }
        TerminateProcess(process.hProcess, static_cast<UINT>(result));
        WaitForSingleObject(process.hProcess, 5000);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return result;
}
