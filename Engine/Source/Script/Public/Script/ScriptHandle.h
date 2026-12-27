#pragma once

#include <cstddef>
#include <string>
#include <utility>

#include <Script/Behaviour.h>
#include <Script/GameObject.h>
#include <Script/Require.h>

namespace cue::script
{
/// @brief 公開された Script の参照。実体と World は所有しない。呼出ごとに世代・型・割当を再確認する
template <class T> struct ScriptHandle final
{
    CueScriptEntity entity{};
    std::string instance;

    /// @brief World の所有スレッド上で、現在の Callback の間だけ借用する
    template <class F> decltype(auto) invoke(F &&a_callback) const
    {
        const auto *object = GameObject::current();
        if (!object || !entity.world)
        {
            throw Error{ErrorCategory::InvalidState, "Script.reference.invalid"};
        }
        return require(require(object->resolve(entity)).template with_script<T>(std::forward<F>(a_callback), instance));
    }

    /// @brief 旧世代、削除済み、型不一致、同型の重複を未解決として扱う
    [[nodiscard]] bool operator==(std::nullptr_t) const
    {
        const auto *object = GameObject::current();
        if (!object || !entity.world)
        {
            return true;
        }
        auto resolved = object->resolve(entity);
        return !resolved.has_value() ||
               !resolved.try_value()->template with_script<T>([](T &) {}, instance).has_value();
    }
};
} // namespace cue::script
