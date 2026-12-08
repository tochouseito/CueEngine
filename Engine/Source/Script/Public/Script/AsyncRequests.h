#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <Script/GameObject.h>
#include <Script/GameObjectRef.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
/// @brief 非同期要求の状態。完了通知は要求した Script の Owner Thread で配送する
enum class ScriptRequestStatus
{
    Idle,
    Loading,
    Ready,
    Failed,
    Cancelled,
};

namespace detail
{
class AsyncRequests;

struct AsyncRequestState final
{
    ScriptRequestStatus status = ScriptRequestStatus::Loading;
    std::optional<Error> error;
    bool willCancel = false;
};
} // namespace detail

/// @brief 非同期要求の状態だけを共有する値。Script の Member に保持して後の Callback で確認できる
/// 読み込みや World を所有しない。取得した Owner Thread から利用し、コピーを破棄しても要求は続く
template <typename T> class ScriptRequest final
{
  public:
    /// @brief まだ要求していない状態を作る
    ScriptRequest() noexcept = default;
    /// @brief 直近の状態を待機せずに返す。通知の前に終端状態を公開する
    [[nodiscard]] ScriptRequestStatus status() const noexcept
    {
        return m_state ? m_state->status : ScriptRequestStatus::Idle;
    }
    /// @brief 読み込み中の要求を次の Update で取り消す。終端状態では何もしない
    void cancel() const noexcept
    {
        if (status() == ScriptRequestStatus::Loading)
        {
            m_state->willCancel = true;
        }
    }
    /// @brief 失敗診断を要求が生存する間だけ借用する
    [[nodiscard]] const Error *try_error() const & noexcept
    {
        return m_state && m_state->error ? &*m_state->error : nullptr;
    }
    const Error *try_error() const && = delete;

  private:
    friend class detail::AsyncRequests;
    /// @brief 内部要求と同じ状態を監視する。World や Callback は保持しない
    explicit ScriptRequest(std::shared_ptr<detail::AsyncRequestState> a_state) noexcept : m_state(std::move(a_state))
    {
    }
    std::shared_ptr<detail::AsyncRequestState> m_state;
};

/// @brief 読み込んだ Scene または Prefab の一実体を指す世代付き値
/// Member に保持できる。操作は同じ World の Script Callback から行う
class ScriptSceneInstance final
{
  public:
    /// @brief 実体の Index を診断用に返す
    [[nodiscard]] std::uint32_t index() const noexcept { return m_handle.index; }
    /// @brief この実体の中だけを名前で検索し、現在の Callback で操作する非所有参照を返す
    [[nodiscard]] GameObjectRef find_object(std::string_view a_name) const;
    /// @brief この実体を World の更新境界でアンロードする。呼出失敗は実行境界へ伝える
    void unload() const;

  private:
    friend class detail::AsyncRequests;
    /// @brief バックグラウンド準備を終えた実体を SDK 内部で識別する
    explicit ScriptSceneInstance(CueScriptSceneInstance a_handle) noexcept : m_handle(a_handle)
    {
    }
    CueScriptSceneInstance m_handle;
};

/// @brief CPU 読み込み完了時の Asset 参照。適用先が必要な所有権を受け取る
/// 完了 Callback 中にだけ使う。GPU への反映時点は描画側が決める
class ScriptLoadedAsset final
{
  public:
    /// @brief 完了 Callback の借用を Member へコピーさせない
    ScriptLoadedAsset(const ScriptLoadedAsset &) = delete;
    /// @brief 完了 Callback の借用を別の参照として保持させない
    ScriptLoadedAsset &operator=(const ScriptLoadedAsset &) = delete;
    /// @brief 取得した Asset の種別を返す
    [[nodiscard]] ScriptAssetKind kind() const noexcept { return m_kind; }

  private:
    friend class detail::AsyncRequests;
    friend class GameObjectRef;
    /// @brief 完了 Callback 中に利用する参照を構築する
    ScriptLoadedAsset(CueScriptAssetRequest a_request, ScriptAssetKind a_kind) noexcept
        : m_request(a_request), m_kind(a_kind)
    {
    }
    CueScriptAssetRequest m_request;
    ScriptAssetKind m_kind;
};

using ScriptSceneRequest = ScriptRequest<ScriptSceneInstance>;
using ScriptAssetRequest = ScriptRequest<ScriptLoadedAsset>;
// 各通知は登録した Behaviour の Update に届く。以前の Callback から借用した GameObject を保持しない
using scriptSceneReady = std::function<void(ScriptSceneInstance)>;
using scriptAssetReady = std::function<void(const ScriptLoadedAsset &)>;
using scriptAsyncError = std::function<void(const Error &)>;

namespace detail
{
/// @brief 一つの Behaviour が所有し、更新・無効化・停止の Callback 内でだけ Engine を借りる
class AsyncRequests final
{
  public:
    /// @brief Scene を予約し、実体を次回以降の更新で通知する
    [[nodiscard]] ScriptSceneRequest load_scene(const GameObject &a_object, const ScriptSceneRef &a_ref,
                                                scriptSceneReady a_ready, scriptAsyncError a_failed);
    /// @brief Prefab を独立した実体として生成し、次回以降の更新で通知する
    [[nodiscard]] ScriptSceneRequest spawn_prefab(const GameObject &a_object, const ScriptPrefabRef &a_ref,
                                                   scriptSceneReady a_ready, scriptAsyncError a_failed);
    /// @brief Asset を通常または先読みとして要求し、通知後に要求参照を返す
    [[nodiscard]] ScriptAssetRequest request_asset(const GameObject &a_object, const ScriptAssetRef &a_ref,
                                                   ScriptAssetKind a_kind, scriptAssetReady a_ready,
                                                   scriptAsyncError a_failed, bool a_isPrefetch);
    /// @brief 終端へ移った要求を一度だけ通知し、通知後も Behaviour が更新できる場合に true を返す
    [[nodiscard]] bool update(const GameObject &a_object);
    /// @brief 停止中の再登録を防ぎ、未通知の Scene と Asset を全て回収する
    [[nodiscard]] Result<void> close(const GameObject &a_object);
    /// @brief 再有効化後に新規要求を受け付ける
    void reopen() noexcept { m_acceptsRequests = true; }

  private:
    struct Scene final
    {
        CueScriptSceneRequest ticket{};
        scriptSceneReady ready;
        CueScriptSceneInstance instance{};
    };
    struct Asset final
    {
        CueScriptAssetRequest ticket{};
        ScriptAssetKind kind;
        scriptAssetReady ready;
    };
    struct Pending final
    {
        std::shared_ptr<AsyncRequestState> state;
        std::variant<Scene, Asset> operation;
        scriptAsyncError failed;
    };

    /// @brief 発行前に通知の格納先を確保し、発行失敗も通常の更新で通知する
    [[nodiscard]] ScriptSceneRequest submit_scene(const GameObject &a_object, std::string_view a_id, bool a_isPrefab,
                                                  scriptSceneReady a_ready, scriptAsyncError a_failed);
    /// @brief 要求の終端状態を読み、Cancel の指示を Owner Thread で処理する
    void check(const GameObject &a_object, Pending &a_pending);
    /// @brief 通知前の読み込みを中止し、既に公開された実体もアンロードへ回す
    [[nodiscard]] Result<void> discard(const GameObject &a_object, const Pending &a_pending);
    /// @brief 通知時だけ Asset を借用する。参照を返却し、Callback 実行の有無を返す
    [[nodiscard]] bool notify(const GameObject &a_object, Pending &a_pending);

    std::vector<Pending> m_pending;
    bool m_acceptsRequests = true;
};
} // namespace detail
} // namespace cue
