#include <Script/AsyncRequests.h>

#include <cstddef>
#include <utility>

#include <Script/GameObjectRef.h>
#include <Script/Require.h>

namespace cue
{
namespace
{
/// @brief 最新 Callback だけを借り、保存した実体へ現在の World からアクセスする
const GameObject &current_object()
{
    if (const auto *object = GameObject::current())
    {
        return *object;
    }
    throw Error{ErrorCategory::InvalidState, "ScriptSceneInstance.callback_context"};
}

/// @brief 終端状態と診断を、完了通知より先に要求の参照先へ設定する
void fail(detail::AsyncRequestState &a_state, Error a_error)
{
    a_state.error = std::move(a_error);
    a_state.status = ScriptRequestStatus::Failed;
}
} // namespace

GameObjectRef ScriptSceneInstance::find_object(std::string_view a_name) const
{
    return GameObjectRef(current_object().find_by_name(m_handle, a_name));
}

void ScriptSceneInstance::unload() const
{
    script::require(current_object().unload_scene(m_handle));
}

namespace detail
{
ScriptSceneRequest AsyncRequests::load_scene(const GameObject &a_object, const ScriptSceneRef &a_ref,
                                            scriptSceneReady a_ready, scriptAsyncError a_failed)
{
    return submit_scene(a_object, a_ref.id, false, std::move(a_ready), std::move(a_failed));
}

ScriptSceneRequest AsyncRequests::spawn_prefab(const GameObject &a_object, const ScriptPrefabRef &a_ref,
                                              scriptSceneReady a_ready, scriptAsyncError a_failed)
{
    return submit_scene(a_object, a_ref.id, true, std::move(a_ready), std::move(a_failed));
}

ScriptSceneRequest AsyncRequests::submit_scene(const GameObject &a_object, std::string_view a_id, bool a_isPrefab,
                                              scriptSceneReady a_ready, scriptAsyncError a_failed)
{
    if (!m_acceptsRequests || !a_ready)
    {
        throw Error{ErrorCategory::InvalidState, "ScriptAsync.scene_registration"};
    }
    auto state = std::make_shared<AsyncRequestState>();
    auto &pending = m_pending.emplace_back(Pending{state, Scene{{}, std::move(a_ready)}, std::move(a_failed)});
    auto submitted = a_isPrefab ? a_object.spawn_prefab(a_id) : a_object.load_scene(a_id);
    if (const auto *ticket = submitted.try_value())
    {
        std::get<Scene>(pending.operation).ticket = *ticket;
    }
    else
    {
        fail(*state, std::move(*submitted.try_error()));
    }
    return ScriptSceneRequest(std::move(state));
}

ScriptAssetRequest AsyncRequests::request_asset(const GameObject &a_object, const ScriptAssetRef &a_ref,
                                                ScriptAssetKind a_kind, scriptAssetReady a_ready,
                                                scriptAsyncError a_failed, bool a_isPrefetch)
{
    if (!m_acceptsRequests)
    {
        throw Error{ErrorCategory::InvalidState, "ScriptAsync.asset_registration"};
    }
    auto state = std::make_shared<AsyncRequestState>();
    auto &pending = m_pending.emplace_back(Pending{state, Asset{{}, a_kind, std::move(a_ready)}, std::move(a_failed)});
    auto submitted = a_isPrefetch ? a_object.prefetch_asset(a_ref.id, a_kind) : a_object.request_asset(a_ref.id, a_kind);
    if (const auto *ticket = submitted.try_value())
    {
        std::get<Asset>(pending.operation).ticket = *ticket;
    }
    else
    {
        fail(*state, std::move(*submitted.try_error()));
    }
    return ScriptAssetRequest(std::move(state));
}

Result<void> AsyncRequests::discard(const GameObject &a_object, const Pending &a_pending)
{
    if (const auto *asset = std::get_if<Asset>(&a_pending.operation))
    {
        // 参照の返却は他の利用者が共有する読み込みを残す
        return asset->ticket.value ? a_object.release_asset(asset->ticket) : Result<void>::success();
    }
    const auto &scene = std::get<Scene>(a_pending.operation);
    if (!scene.ticket.value)
    {
        return Result<void>::success();
    }
    if (scene.instance.world)
    {
        return a_object.unload_scene(scene.instance);
    }
    auto status = a_object.scene_load_status(scene.ticket);
    if (auto *error = status.try_error())
    {
        return Result<void>::failure(std::move(*error));
    }
    switch (*status.try_value())
    {
    case ScriptAssetStatus::Loading:
        return a_object.cancel_scene_load(scene.ticket);
    case ScriptAssetStatus::Ready:
    {
        // 前の Tick ですでに World へ公開された場合は、取消の代わりにアンロードする
        auto instance = a_object.loaded_scene(scene.ticket);
        if (auto *error = instance.try_error())
        {
            return Result<void>::failure(std::move(*error));
        }
        return a_object.unload_scene(*instance.try_value());
    }
    case ScriptAssetStatus::Failed:
    case ScriptAssetStatus::Cancelled:
        return Result<void>::success();
    }
    return Result<void>::failure({ErrorCategory::InvalidState, "ScriptAsync.scene_status"});
}

void AsyncRequests::check(const GameObject &a_object, Pending &a_pending)
{
    auto &state = *a_pending.state;
    if (state.status != ScriptRequestStatus::Loading)
    {
        return;
    }
    if (state.willCancel)
    {
        auto discarded = discard(a_object, a_pending);
        if (auto *error = discarded.try_error())
        {
            fail(state, std::move(*error));
            return;
        }
        if (auto *asset = std::get_if<Asset>(&a_pending.operation))
        {
            asset->ticket = {};
        }
        state.status = ScriptRequestStatus::Cancelled;
        return;
    }

    auto *scene = std::get_if<Scene>(&a_pending.operation);
    auto status = scene ? a_object.scene_load_status(scene->ticket)
                        : a_object.asset_status(std::get<Asset>(a_pending.operation).ticket);
    if (auto *error = status.try_error())
    {
        fail(state, std::move(*error));
        return;
    }
    switch (*status.try_value())
    {
    case ScriptAssetStatus::Loading:
        return;
    case ScriptAssetStatus::Cancelled:
        state.status = ScriptRequestStatus::Cancelled;
        return;
    case ScriptAssetStatus::Ready:
        if (scene)
        {
            auto instance = a_object.loaded_scene(scene->ticket);
            if (auto *error = instance.try_error())
            {
                fail(state, std::move(*error));
                return;
            }
            scene->instance = *instance.try_value();
        }
        state.status = ScriptRequestStatus::Ready;
        return;
    case ScriptAssetStatus::Failed:
        if (scene)
        {
            auto instance = a_object.loaded_scene(scene->ticket);
            if (auto *error = instance.try_error())
            {
                fail(state, std::move(*error));
                return;
            }
        }
        fail(state, {ErrorCategory::InvalidState, scene ? "ScriptAsync.scene_load" : "ScriptAsync.asset_load"});
        return;
    }
    fail(state, {ErrorCategory::InvalidState, "ScriptAsync.status"});
}

bool AsyncRequests::notify(const GameObject &a_object, Pending &a_pending)
{
    const auto &state = *a_pending.state;
    auto *asset = std::get_if<Asset>(&a_pending.operation);
    bool didNotify = false;
    try
    {
        if (state.status == ScriptRequestStatus::Ready)
        {
            if (asset)
            {
                if (asset->ready)
                {
                    asset->ready(ScriptLoadedAsset(asset->ticket, asset->kind));
                    didNotify = true;
                }
            }
            else
            {
                const auto &scene = std::get<Scene>(a_pending.operation);
                scene.ready(ScriptSceneInstance(scene.instance));
                didNotify = true;
            }
        }
        else if (state.error && a_pending.failed)
        {
            a_pending.failed(*state.error);
            didNotify = true;
        }
    }
    catch (...)
    {
        // 元の Callback 例外を維持し、公開済みの実体と Asset の借用を回収する
        try
        {
            (void)discard(a_object, a_pending);
        }
        catch (...)
        {
        }
        throw;
    }
    if (asset && asset->ticket.value)
    {
        script::require(a_object.release_asset(asset->ticket));
    }
    return didNotify;
}

bool AsyncRequests::update(const GameObject &a_object)
{
    // 通知が登録した要求は今回の走査に加えず、次の Update まで待つ
    std::size_t index = 0;
    for (auto remaining = m_pending.size(); remaining > 0; --remaining)
    {
        auto &current = m_pending[index];
        check(a_object, current);
        if (current.state->status == ScriptRequestStatus::Loading)
        {
            ++index;
            continue;
        }
        // Callback は新しい要求を追加できるため、配列から取り出してから呼ぶ
        auto completed = std::move(current);
        m_pending.erase(m_pending.begin() + static_cast<std::ptrdiff_t>(index));
        if (notify(a_object, completed) &&
            (!script::require(a_object.is_alive()) || !script::require(a_object.is_active())))
        {
            // 通知自身が Entity を無効化したら、残りの通知とゲームの Update は実行しない
            script::require(close(a_object));
            return false;
        }
    }
    return true;
}

Result<void> AsyncRequests::close(const GameObject &a_object)
{
    m_acceptsRequests = false;
    std::optional<Error> firstError;
    for (auto &pending : m_pending)
    {
        auto discarded = discard(a_object, pending);
        if (auto *error = discarded.try_error())
        {
            if (!firstError)
            {
                firstError = *error;
            }
            fail(*pending.state, std::move(*error));
        }
        else if (pending.state->status == ScriptRequestStatus::Loading)
        {
            pending.state->status = ScriptRequestStatus::Cancelled;
        }
    }
    m_pending.clear();
    return firstError ? Result<void>::failure(std::move(*firstError)) : Result<void>::success();
}
} // namespace detail
} // namespace cue
