#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <Foundation/Result.h>

namespace cue
{
class EditorHost;
enum class PlayState;

/// @brief Windows 版 Editor の Main Thread だけで所有し、接続ごとに要求を一度処理する
class EditorMcpBridge final
{
  public:
    EditorMcpBridge() = default;
    ~EditorMcpBridge();
    EditorMcpBridge(const EditorMcpBridge &) = delete;
    EditorMcpBridge &operator=(const EditorMcpBridge &) = delete;

    /// @brief 起動時に指定された Session 専用の Pipe を作る。空なら通信を無効のままにする
    [[nodiscard]] Result<void> initialize(std::string_view a_session, bool a_allowControl);

    /// @brief Frame 境界で通信を進める。Editor の参照を保持せず、相手の応答を待たない
    void poll(EditorHost &a_host) noexcept;

  private:
    /// @brief 現在の接続だけを破棄して次の照会を受け付ける
    void disconnect() noexcept;

    /// @brief 受信済みの一行だけを検証し、時刻・対象・世代を照合してから処理する
    [[nodiscard]] std::string dispatch(EditorHost &a_host, std::string_view a_request);
    /// @brief 編集正本と Play の状態から有効な操作世代を引き当てる
    [[nodiscard]] std::string describe(const EditorHost &a_host);
    /// @brief 列挙値に依存しない固定の Play 状態名を返す
    [[nodiscard]] static const char *play_state_name(PlayState a_state) noexcept;

    void *m_pipe = nullptr;
    std::string m_session;
    std::string m_generation;
    std::string m_context;
    bool m_allowControl = false;
    std::array<char, 2048> m_request{};
    std::size_t m_received = 0;
    std::uint64_t m_connectedAt = 0;
    bool m_isConnected = false;
    bool m_hasReplied = false;
};
} // namespace cue
