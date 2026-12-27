#include "EditorMcpBridge.h"

#include <cstdio>
#include <new>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// SDDL の宣言には先に Win32 の型が必要
#include <sddl.h>

#include <EditorHost/EditorHost.h>
#include <Foundation/Uuid.h>

namespace cue
{
namespace
{
constexpr std::string_view k_statusPrefix = "CUE_EDITOR_MCP/1 STATUS ";
constexpr std::uint64_t k_connectionLifetimeMs = 3000;
constexpr DWORD k_pipeCapacity = 65536;
} // namespace

const char *EditorMcpBridge::play_state_name(PlayState a_state) noexcept
{
    switch (a_state)
    {
    case PlayState::Idle:
        return "Idle";
    case PlayState::Describing:
        return "Describing";
    case PlayState::Starting:
        return "Starting";
    case PlayState::Running:
        return "Running";
    case PlayState::Stopping:
        return "Stopping";
    case PlayState::Stopped:
        return "Stopped";
    case PlayState::Failed:
        return "Failed";
    case PlayState::WaitingForDebugger:
        return "WaitingForDebugger";
    }
    return "Unknown";
}

EditorMcpBridge::~EditorMcpBridge()
{
    if (m_pipe)
    {
        CloseHandle(m_pipe);
    }
}

Result<void> EditorMcpBridge::initialize(std::string_view a_session, bool a_allowControl)
{
    if (m_pipe)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Editor.MCP.initialized"});
    }
    if (a_session.empty())
    {
        return Result<void>::success();
    }
    if (!is_valid_uuid_text(a_session))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.MCP.session"});
    }

    // Session は検証済みの半角 UUID に限り、Pipe のパスは Editor 側で構築する
    std::wstring name;
    try
    {
        m_session = a_session;
        name = L"\\\\.\\pipe\\CueEditor.MCP.";
        name.append(a_session.begin(), a_session.end());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.MCP.allocation"});
    }

    // 所有者だけに許可し、別 PC や同じ Session の二つ目のサーバーを拒否する
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor,
                                                              nullptr))
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.MCP.permissions", GetLastError()});
    }
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    const auto pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       1, k_pipeCapacity, k_pipeCapacity, 0, &security);
    const auto error = GetLastError();
    LocalFree(descriptor);
    if (pipe == INVALID_HANDLE_VALUE)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.MCP.create_pipe", error});
    }
    m_pipe = pipe;
    m_allowControl = a_allowControl;
    return Result<void>::success();
}

void EditorMcpBridge::disconnect() noexcept
{
    DisconnectNamedPipe(m_pipe);
    m_isConnected = false;
    m_hasReplied = false;
    m_received = 0;
}

void EditorMcpBridge::poll(EditorHost &a_host) noexcept
{
    if (!m_pipe)
    {
        return;
    }

    // PIPE_NOWAIT では待受開始も成功を返す。実際に接続された次の呼び出しで受信へ進む
    if (!m_isConnected)
    {
        if (ConnectNamedPipe(m_pipe, nullptr))
        {
            return;
        }
        const auto error = GetLastError();
        if (error == ERROR_PIPE_LISTENING)
        {
            return;
        }
        if (error != ERROR_PIPE_CONNECTED)
        {
            disconnect();
            return;
        }
        m_isConnected = true;
        m_connectedAt = GetTickCount64();
    }

    // 不完全な要求や応答を受信しない接続に占有され続けないようにする
    if (GetTickCount64() - m_connectedAt >= k_connectionLifetimeMs)
    {
        disconnect();
        return;
    }

    // 分割受信を許容し、1 Frame あたりの読み取りは一回に制限する
    DWORD received = 0;
    const auto available = static_cast<DWORD>(m_request.size() - m_received);
    if (!ReadFile(m_pipe, m_request.data() + m_received, available, &received, nullptr))
    {
        if (GetLastError() != ERROR_NO_DATA)
        {
            disconnect();
        }
        return;
    }
    if (received == 0 || m_hasReplied)
    {
        disconnect();
        return;
    }
    m_received += received;
    const std::string_view line(m_request.data(), m_received);
    if (!line.ends_with('\n') && m_received < m_request.size())
    {
        return;
    }

    // 拡張要求も一接続一回だけ扱う。異常終了を Editor のメインループに持ち込まない
    constexpr std::string_view prefix = "CUE_EDITOR_MCP/2 ";
    if (line.starts_with(prefix) && line.ends_with('\n') && line.find('\n') == line.size() - 1)
    {
        try
        {
            const auto id = line.substr(prefix.size(), 36);
            if (!is_valid_uuid_text(id) || line[prefix.size() + 36] != ' ')
            {
                disconnect();
                return;
            }
            const auto payload = line.substr(prefix.size() + 37);
            std::string reply(line.substr(0, prefix.size() + 37));
            reply += m_session + " ";
            const auto result = dispatch(a_host, payload.substr(0, payload.size() - 1));
            reply += reply.size() + result.size() + 1 <= k_pipeCapacity ? result : R"({"error":"reply_too_large"})";
            reply += '\n';
            DWORD written = 0;
            if (!WriteFile(m_pipe, reply.data(), static_cast<DWORD>(reply.size()), &written, nullptr) ||
                written != reply.size())
            {
                disconnect();
                return;
            }
            m_hasReplied = true;
        }
        catch (...)
        {
            disconnect();
        }
        return;
    }

    // 従来の状態照会は旧クライアントでも利用できる
    if (!line.starts_with(k_statusPrefix) || !line.ends_with('\n') ||
        !is_valid_uuid_text(line.substr(k_statusPrefix.size(), line.size() - k_statusPrefix.size() - 1)))
    {
        disconnect();
        return;
    }

    // Owner Thread で取得した値だけを同じ応答にまとめる。要求 ID と Session で応答を照合できる
    std::array<char, 512> reply{};
    const auto size =
        std::snprintf(reply.data(), reply.size(), "%.*s %s %lu %d %d %s\n", static_cast<int>(line.size() - 1),
                      line.data(), m_session.c_str(), GetCurrentProcessId(), a_host.project() != nullptr,
                      a_host.scene() != nullptr, play_state_name(a_host.play_state()));
    DWORD written = 0;
    if (size <= 0 || static_cast<std::size_t>(size) >= reply.size() ||
        !WriteFile(m_pipe, reply.data(), static_cast<DWORD>(size), &written, nullptr) ||
        written != static_cast<DWORD>(size))
    {
        disconnect();
        return;
    }

    // 直後に切断すると未読の応答が消えるため、相手の切断を次の Frame 以降で検出する
    m_hasReplied = true;
}
} // namespace cue
