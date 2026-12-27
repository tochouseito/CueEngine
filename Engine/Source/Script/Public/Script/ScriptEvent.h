#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <Script/Behaviour.h>
#include <Script/Require.h>

namespace cue
{
/// @brief Game Module 内で Behaviour の出来事を同期通知する。World の Owner Thread 専用
/// 発行者が Event を所有し、購読者が Callback を所有する。どちらかの停止・破棄時に購読は失効する
/// on_enable で登録した購読は無効化時に解除し、他の登録は再有効化まで通知を止める
template <typename... Args> class ScriptEvent final
{
    static_assert((std::is_object_v<Args> && ...));

  public:
    using callbackType = std::function<Result<void>(const Args &...)>;

    /// @brief Behaviour の Member として作成し、同じ World 内の購読に使う
    ScriptEvent() = default;
    /// @brief 発行者の破棄時に、購読者が所有する Callback と Capture も解放する
    ~ScriptEvent()
    {
        for (const auto &weak : m_listeners)
        {
            if (const auto listener = weak.lock())
            {
                listener->isConnected = false;
                listener->callback = {};
            }
        }
    }
    /// @brief 発行者から購読を複製しない
    ScriptEvent(const ScriptEvent &) = delete;
    /// @brief 発行者から購読を複製しない
    ScriptEvent &operator=(const ScriptEvent &) = delete;

    /// @brief start 以降の購読者に Callback を登録する。Callback は失敗を発行側へ返す
    /// 発行中の新規登録は次の発行から有効。GameObject を Callback に保持してはならない
    [[nodiscard]] Result<void> subscribe(Behaviour &a_subscriber, callbackType a_callback)
    {
        if (!a_subscriber.m_acceptsSubscriptions || !a_callback)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "ScriptEvent.subscribe"});
        }
        auto listener = std::make_shared<Listener>();
        listener->subscriber = &a_subscriber;
        listener->callback = std::move(a_callback);
        listener->isActivationScoped = a_subscriber.m_isRegisteringForActivation;
        std::erase_if(a_subscriber.m_eventSubscriptions,
                      [](const auto &a_subscription) { return !a_subscription->isConnected; });
        a_subscriber.m_eventSubscriptions.push_back(listener);
        try
        {
            m_listeners.push_back(listener);
        }
        catch (...)
        {
            a_subscriber.m_eventSubscriptions.pop_back();
            throw;
        }
        return Result<void>::success();
    }

    /// @brief void Callback を購読する。登録に失敗した場合は cue::Error を送出する
    /// Callback の実行は購読側の Context で行い、所有する Capture は購読解除時に解放する
    template <typename Callback>
        requires std::same_as<std::invoke_result_t<std::decay_t<Callback> &, const Args &...>, void>
    void subscribe(Behaviour &a_subscriber, Callback &&a_callback)
    {
        if constexpr (std::is_pointer_v<std::decay_t<Callback>>)
        {
            if (!a_callback)
            {
                throw Error{ErrorCategory::InvalidArgument, "ScriptEvent.subscribe.callback"};
            }
        }
        script::require(subscribe(a_subscriber, callbackType{
            [callback = std::forward<Callback>(a_callback)](const Args &...a_args) mutable
            {
                std::invoke(callback, a_args...);
                return Result<void>::success();
            }}));
    }

    /// @brief 購読者の void Member を対象の寿命に紐付ける。登録の失敗は cue::Error として送出する
    template <std::derived_from<Behaviour> T, typename Method>
        requires std::is_member_function_pointer_v<Method> &&
                 std::same_as<std::invoke_result_t<Method, T &, const Args &...>, void>
    void subscribe(T &a_subscriber, Method a_method)
    {
        if (!a_method)
        {
            throw Error{ErrorCategory::InvalidArgument, "ScriptEvent.subscribe.method"};
        }
        subscribe(a_subscriber, [&a_subscriber, a_method](const Args &...a_args)
        {
            std::invoke(a_method, a_subscriber, a_args...);
        });
    }

    /// @brief 生成した C# の同一メソッドを一度だけ接続する。キーは Module 内のリテラルを借用する
    template <typename Callback>
    void connect(Behaviour &a_subscriber, std::string_view a_method, Callback &&a_callback)
    {
        for (const auto &entry : m_listeners)
        {
            if (auto listener = entry.lock(); listener && listener->isConnected &&
                listener->subscriber == &a_subscriber && listener->method == a_method)
            {
                return;
            }
        }
        subscribe(a_subscriber, std::forward<Callback>(a_callback));
        m_listeners.back().lock()->method = a_method;
    }

    /// @brief 発行中に解除した場合は次の呼び出しから除外する。実行中の関数を破棄しない
    void disconnect(Behaviour &a_subscriber, std::string_view a_method)
    {
        for (const auto &entry : m_listeners)
        {
            if (auto listener = entry.lock(); listener && listener->subscriber == &a_subscriber &&
                listener->method == a_method)
            {
                listener->isConnected = false;
            }
        }
        std::erase_if(a_subscriber.m_eventSubscriptions, [](const auto &a_entry) { return !a_entry->isConnected; });
    }

    /// @brief 生存中の購読者を登録順に呼び、最初の失敗を Script の実行境界へ伝える
    /// 同じ Tick で先に無効化・破棄予約された Entity への配送は on_disable より前でも省く
    void publish(const Args &...a_args)
    {
        script::require(try_publish(a_args...));
    }

    /// @brief 発行の失敗を呼出側で扱う。同じ Event の再発行を拒否し、最初の失敗で終了する
    [[nodiscard]] Result<void> try_publish(const Args &...a_args)
    {
        if (m_isPublishing)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "ScriptEvent.publish.reentrant"});
        }
        std::erase_if(m_listeners, [](const auto &a_listener) { return a_listener.expired(); });
        PublishScope scope(m_isPublishing);
        const auto count = m_listeners.size();
        for (std::size_t index = 0; index < count; ++index)
        {
            if (const auto listener = m_listeners[index].lock();
                listener && listener->isConnected && listener->subscriber->m_isActive)
            {
                auto result = listener->subscriber->invoke_event([&] { return listener->callback(a_args...); });
                if (!result.has_value())
                {
                    return result;
                }
            }
        }
        return Result<void>::success();
    }

  private:
    struct Listener final : Behaviour::EventSubscription
    {
        std::string_view method;
        Behaviour *subscriber = nullptr;
        callbackType callback;
    };

    class PublishScope final
    {
      public:
        /// @brief 発行中の再入を検出できるようにする
        explicit PublishScope(bool &a_isPublishing) noexcept : m_isPublishing(a_isPublishing)
        {
            m_isPublishing = true;
        }
        /// @brief 例外経路でも発行を再開できる状態に戻す
        ~PublishScope() { m_isPublishing = false; }

      private:
        bool &m_isPublishing;
    };

    std::vector<std::weak_ptr<Listener>> m_listeners;
    bool m_isPublishing = false;
};
} // namespace cue
