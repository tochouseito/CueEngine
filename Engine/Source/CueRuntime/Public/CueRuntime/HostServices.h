#pragma once

#include <functional>
#include <stop_token>
#include <string_view>
#include <utility>

#include <Foundation/Result.h>

namespace cue
{
/// @brief Host が明示的に差し込む同期実行と診断の境界。Context の所有者が使用期間を保証する
/// 呼び出し元の Thread で起動し、Job の完了まで引数を借用する。入れ子の実行は Host の制約に従う
struct RuntimeServices final
{
    using Routine = std::function<Result<void>(std::stop_token)>;
    void *context = nullptr;
    Result<void> (*run)(void *, Routine) = nullptr;
    void (*log)(const Error &) noexcept = nullptr;

    /// @brief 単独利用時は呼出側で実行する。失敗は診断と呼出元の両方に渡す
    [[nodiscard]] Result<void> execute(Routine a_task) const
    {
        if (!a_task)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "CueRuntime.empty_task"});
        }
        auto result = run ? run(context, std::move(a_task)) : a_task({});
        if (log && !result.has_value())
        {
            log(*result.try_error());
        }
        return result;
    }
};
} // namespace cue
