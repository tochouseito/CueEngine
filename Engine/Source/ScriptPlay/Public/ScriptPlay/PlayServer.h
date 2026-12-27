#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Hardware.h>
#include <ScriptPlay/PlayClient.h>

namespace cue
{
/// @brief Session 検証済みの所有 Command。World の Owner が更新境界で消費する
struct PlayCommand final
{
    enum class Kind
    {
        Start,
        Stop,
        SetProperty,
        ContinueDebug,
        RequestView,
        SetTransform,
        Input,
        Display,
        Hardware,
        Reload
    };
    Kind kind = Kind::Stop;
    std::uint64_t requestId = 0;
    std::string sceneText;
    std::string objectId;
    std::string scriptInstanceId;
    ScriptPropertyValue value;
    math::floatTransform transform;
    GameInputFrame input;
    DisplaySettings display;
    HardwareSnapshot hardware;
};

/// @brief 専用 Play Process が所有する通信端点。World / DLL の所有権は持たない
/// 全操作は生成 Thread。受信・送信は非待機で、poll を繰り返して送信を完了する
class PlayServer final
{
  public:
    struct State;
    class ConstructionKey final
    {
        friend class PlayServer;
        /// @brief 接続済み Factory 以外の生成を禁止する
        ConstructionKey() = default;
    };
    /// @brief Factory が接続した通信状態を所有する
    PlayServer(ConstructionKey, std::unique_ptr<State> a_state);
    /// @brief 親が明示した Local Pipe と Session に接続する
    [[nodiscard]] static Result<std::unique_ptr<PlayServer>> connect(std::string_view a_pipeName,
                                                                     std::uint64_t a_session, bool a_isDebug = false);
    /// @brief 所有通信 Handle を閉じる
    ~PlayServer();
    /// @brief Start の受理後に親から渡されたプレビューの初期値を取得する
    [[nodiscard]] DisplaySettings initial_display() const noexcept;
    /// @brief Start 受理後に親が確定した初期状態を値で返す。実行中の変更は Hardware コマンドで受け取る
    [[nodiscard]] HardwareSnapshot initial_hardware() const noexcept;
    /// @brief 到着済み Command を所有値で返す。切断・不正入力では失敗する
    [[nodiscard]] Result<std::vector<PlayCommand>> poll();
    /// @brief DLL の Metadata を所有 Message に複写して送信予約する
    [[nodiscard]] Result<void> send_types(const std::vector<ScriptTypeDescriptor> &a_types,
                                          std::uint64_t a_reloadRequest = 0);
    /// @brief 旧 DLL で実行を継続できる交換失敗だけを返す
    [[nodiscard]] Result<void> reject_reload(std::uint64_t a_request, std::string_view a_error);
    /// @brief World と表示の初期化完了を通知する
    [[nodiscard]] Result<void> send_ready();
    /// @brief DLL をまだ読まず接続待機に入ったことを親へ通知する。Debug 接続で一度だけ呼ぶ
    [[nodiscard]] Result<void> send_debug_waiting();
    /// @brief 変更の確定値または拒否理由を通知する
    [[nodiscard]] Result<void> send_ack(const PlayPropertyAck &a_ack);
    /// @brief 未応答の取得要求へ更新完了後の所有値を複写する。同時に保持する要求は一件
    [[nodiscard]] Result<void> send_view(std::uint64_t a_requestId, const PlayViewSnapshot &a_snapshot);
    /// @brief 更新前境界で適用した Transform の確定値または拒否理由を通知する
    [[nodiscard]] Result<void> send_transform_ack(const PlayTransformAck &a_ack);
    /// @brief 異常終了前に可能な範囲で診断を送信する
    [[nodiscard]] Result<void> send_error(std::string_view a_message);
    /// @brief 通知を次の poll へまとめ、送信待ちが多い場合も Script の実行を止めない
    void notify_log(const ScriptDiagnostic &a_diagnostic) noexcept;
    /// @brief 送信予約が残っているか返す。終了時の排出は上位が期限を設ける
    [[nodiscard]] bool has_pending_output() const noexcept;

  private:
    std::unique_ptr<State> m_state;
};
} // namespace cue
