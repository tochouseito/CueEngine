#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/DisplaySettings.h>
#include <Foundation/GameInput.h>
#include <Foundation/Hardware.h>
#include <Foundation/Path.h>
#include <Math/Transform.h>
#include <RenderData/RenderScene.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
class Scene;

/// @brief 子 Process の状態。停止要求後も終了確認までは新しい Session を開始しない
enum class PlayState
{
    Idle,
    Describing,
    Starting,
    Running,
    Stopping,
    Stopped,
    Failed,
    WaitingForDebugger
};

/// @brief 親が停止中に各段階を観測した時刻。単位は起動後のミリ秒で未到達は空値
struct PlayStopTrace final
{
    std::optional<std::uint64_t> requested;
    std::optional<std::uint64_t> sent;
    std::optional<std::uint64_t> pipeClosed;
    std::optional<std::uint64_t> exited;
    std::optional<std::uint64_t> released;
};

/// @brief 明示した実行 File と Game Module で子 Process を起動する。両 Path は絶対 Path
struct PlayClientConfig final
{
    Path executable;
    Path module;
    bool isHeadless = false;
    std::uint32_t maxTicks = 0;
    // Editor 内表示では Window を生成せず、要求された確定値だけを親へ転送する
    bool isEmbedded = false;
    // 未指定では PlayHost と同じ構成を使う。Editor は選択した Game 構成を明示する
    std::optional<ScriptConfiguration> moduleConfiguration;
    // Window を持つ PlayHost が使う制作時 Content の位置
    std::optional<Path> contentRoot;
    // Project 未選択の単体試験ではセーブ操作を無効にする
    std::string projectId;
};

/// @brief 子で発行した要求番号と不変定義。ポインタの値は通信せず、各プロセスで別々に所有する
struct PlaySceneInstance final
{
    std::uint64_t ticket = 0;
    std::shared_ptr<const Scene> definition;
};

/// @brief 実行中の Object の Local Transform。追加分の objectId は「要求番号:UUID」で Session 内だけ有効
struct PlayObjectTransform final
{
    std::string objectId;
    math::floatTransform transform;
};

/// @brief 同じ Object ID を持つ複数の Scene を区別するため、受信した描画配列の位置に画像を対応付ける
struct PlayTextureOverride final
{
    std::uint32_t objectIndex;
    std::string textureAssetId;
};

/// @brief 子の更新完了時点の所有値。描画と Inspector が同じ確定境界を観測する
struct PlayViewSnapshot final
{
    std::uint64_t tick = 0;
    SceneRenderSnapshot render;
    std::vector<PlayObjectTransform> transforms;
    DisplaySettings display;
    std::uint64_t displayRevision = 0;
    // 埋め込み Play の音声は Editor でなく子プロセスが所有する
    bool hasAudioOutput = false;
    // 子 Process 内の CPU 参照は共有せず、画像を指定した Object だけを親で解決する
    std::vector<PlayTextureOverride> textureOverrides;
    bool hasStartupScene = true;
    std::vector<PlaySceneInstance> loadedScenes;
};

/// @brief 実行中 Transform の変更応答。保存用 Scene と Undo 履歴へ反映しない
struct PlayTransformAck final
{
    std::uint64_t requestId = 0;
    bool isAccepted = false;
    std::string objectId;
    math::floatTransform transform;
    std::string error;
};

/// @brief 子 World の確定境界で処理した Property 変更の応答。編集正本は変更しない
struct PlayPropertyAck final
{
    std::uint64_t requestId = 0;
    bool isAccepted = false;
    std::string objectId;
    std::string scriptInstanceId;
    ScriptPropertyValue value;
    std::string error;
};

/// @brief Game DLL を読み込まず、専用子 Process の Metadata と Play Session を管理する
/// 全操作・破棄は生成 Thread。poll は非待機で、Stop 後 2 秒の無応答では子 Job を終了する
/// 起動は所有 Scene Snapshot を転送し、Document / World / DLL Pointer を共有しない
class PlayClient final
{
  public:
    class ConstructionKey final
    {
        friend class PlayClient;
        /// @brief Factory 以外の空状態生成を禁止する
        ConstructionKey() = default;
    };
    /// @brief Factory が検証した起動設定を所有する
    PlayClient(ConstructionKey, PlayClientConfig a_config);
    /// @brief 空の Process 所有状態を作る。実行 File の存在は起動時に検証する
    [[nodiscard]] static Result<std::unique_ptr<PlayClient>> create(PlayClientConfig a_config);
    /// @brief 所有する子 Job を終了し、Pipe と Process Handle を閉じる
    ~PlayClient();
    PlayClient(const PlayClient &) = delete;
    PlayClient &operator=(const PlayClient &) = delete;
    /// @brief Metadata 専用の短命な子 Process を開始する。結果は poll 後の types で得る
    [[nodiscard]] Result<void> describe();
    /// @brief 未保存 Scene を複写して新しい Play Session を開始する
    [[nodiscard]] Result<void> start(const Scene &a_scene, DisplaySettings a_display = {},
                                     HardwareSnapshot a_hardware = {});
    /// @brief DLL 読込前に接続待機する子を起動し、所有 Scene を転送する。実行開始は continue_debug で許可する
    [[nodiscard]] Result<void> start_debug(const Scene &a_scene, DisplaySettings a_display = {},
                                           HardwareSnapshot a_hardware = {});
    /// @brief 待機中の所有子へ接続済み Debugger を確認し、Script 開始を予約する。未接続では状態を変えない
    [[nodiscard]] Result<void> continue_debug();
    /// @brief 所有する生存子の PID を返す。Owner 以外・終了後は 0。PID の寿命は次の poll / 停止まで
    [[nodiscard]] std::uint32_t process_id() const noexcept;
    /// @brief 現 Session が接続待機付きの Play か返す。Metadata 取得は含めない
    [[nodiscard]] bool is_debugging() const noexcept;
    /// @brief 所有する生存子に Debugger が接続されているか非待機で確認する。Owner 以外は false
    [[nodiscard]] bool is_debugger_attached() const noexcept;
    /// @brief 通信と終了状態を非待機で更新する。子の失敗は Failed と error に保持する
    [[nodiscard]] Result<void> poll();
    /// @brief 終了を予約する。完了確認まで poll を継続する。停止済みでは何もしない
    [[nodiscard]] Result<void> stop();
    /// @brief 現在の DLL と同じ Path を子が再読込する。Editor から別の Path を送信しない
    [[nodiscard]] Result<void> reload_module(const Path &a_verifiedModule);
    /// @brief 同じ Session で交換の成否と型情報の応答を待っているか返す
    [[nodiscard]] bool is_reloading() const noexcept;
    /// @brief 直近の交換拒否を次の要求まで借用する。実行継続中の失敗を Play の終了と分ける
    [[nodiscard]] std::string_view reload_error() const noexcept;
    /// @brief Session 付きの型付き変更要求を予約する。成功値は応答照合用 ID
    [[nodiscard]] Result<std::uint64_t> set_property(std::string_view a_objectId, std::string_view a_scriptInstanceId,
                                                     const ScriptPropertyValue &a_value);
    /// @brief 実行中 Object の Transform 変更を次の更新前へ予約する。成功値は応答照合用 ID
    [[nodiscard]] Result<std::uint64_t> set_transform(std::string_view a_objectId,
                                                      const math::floatTransform &a_transform);
    /// @brief 埋め込み Play の入力を次の非待機 poll へ予約する。旧世代の子と停止中は受け取らない
    [[nodiscard]] Result<void> submit_input(const GameInputFrame &a_input);
    /// @brief Game View から変えた表示条件を、次のゲーム更新の前に反映する
    [[nodiscard]] Result<void> submit_display(const DisplaySettings &a_display);
    /// @brief Owner Thread から埋め込み Play に実効状態の変化を送る。失敗した場合は同じ値で再試行できる
    [[nodiscard]] Result<void> submit_hardware(const HardwareSnapshot &a_hardware);
    /// @brief 最後の確定値を Owner Thread だけに貸す。次の poll / start / stop / 破棄で失効する
    /// 開始前・停止中・失敗後は nullptr。低速な Editor に対して Snapshot を無制限に蓄積しない
    [[nodiscard]] const PlayViewSnapshot *view_snapshot() const noexcept;
    /// @brief 次の操作まで有効な状態値を返す
    [[nodiscard]] PlayState state() const noexcept;
    /// @brief 最後に子 Process から複写した Metadata を借用する。次の poll / 破棄で失効する
    [[nodiscard]] const std::vector<ScriptTypeDescriptor> &types() const noexcept;
    /// @brief Owner Thread で今回の停止状況を複写する。次の起動で計測を初期化する
    [[nodiscard]] PlayStopTrace stop_trace() const noexcept;
    /// @brief 最終の Process / 通信失敗の説明を借用する
    [[nodiscard]] std::string_view error() const noexcept;
    /// @brief 次の poll まで、停止後も含めて今回の Play のログを古い順に貸す
    [[nodiscard]] const std::vector<std::string> &log_history() const noexcept;
    /// @brief 送信時の省略と履歴から押し出した件数の合計を返す
    [[nodiscard]] std::uint64_t dropped_logs() const noexcept;
    /// @brief Process ごとに更新する非永続の Session 識別子を返す
    [[nodiscard]] std::uint64_t session_id() const noexcept;
    /// @brief 確定済み応答の所有権を移す。未応答要求は含めない
    [[nodiscard]] std::vector<PlayPropertyAck> take_acknowledgements();
    /// @brief 確定した Transform 応答の所有権を Owner Thread へ移す。未応答要求は含めない
    [[nodiscard]] std::vector<PlayTransformAck> take_transform_acknowledgements();

  private:
    struct State;
    /// @brief Pipe Server と停止時回収する Job を作り、明示した子実行 File を起動する
    [[nodiscard]] Result<void> launch(bool a_describe, bool a_isDebug = false);
    /// @brief Scene を検証・複写してから指定した通常 / Debug 子を起動する
    [[nodiscard]] Result<void> start_session(const Scene &a_scene, bool a_isDebug, DisplaySettings a_display,
                                             const HardwareSnapshot &a_hardware);
    std::unique_ptr<State> m_state;
};
} // namespace cue
