#include <ScriptRuntime/ScriptJobs.h>

#include <exception>
#include <optional>
#include <stop_token>
#include <utility>

#include <Jobs/JobSystem.h>
#include <Profiler/CpuZone.h>

namespace cue
{
namespace
{
/// @brief 後方参照だけを受け付け、循環・出力の競合・未記入を投入前に拒否する
Result<void> validate_plan(std::span<const ScriptBindingInput> a_inputs, std::span<const ScriptBindingJob> a_plan)
{
    std::vector<bool> written(a_inputs.size());
    std::size_t remaining = a_inputs.size();
    for (std::size_t index = 0; index < a_plan.size(); ++index)
    {
        const auto &job = a_plan[index];
        if (!job.count || job.count > a_inputs.size() || job.readBegin > a_inputs.size() - job.count ||
            job.writeBegin > a_inputs.size() - job.count)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptBinding.range"});
        }
        for (const auto dependency : job.dependencies)
        {
            if (dependency >= index)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptBinding.dependency"});
            }
        }
        for (std::size_t offset = 0; offset < job.count; ++offset)
        {
            if (!a_inputs[job.readBegin + offset].saved)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptBinding.input"});
            }
            if (written[job.writeBegin + offset])
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptBinding.conflict"});
            }
            written[job.writeBegin + offset] = true;
            --remaining;
        }
    }
    if (remaining)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptBinding.incomplete"});
    }
    return Result<void>::success();
}

/// @brief Worker に渡すのは検証済みの範囲だけ。World や Game DLL の関数は呼び出さない
Result<void> resolve_range(std::span<const ScriptBindingInput> a_inputs, std::span<ScriptDescriptor> a_outputs,
                           std::stop_token a_stop)
{
    CUE_PROFILE_ZONE(bindings, "ScriptSystem.ResolveBindings");
    for (std::size_t index = 0; index < a_inputs.size(); ++index)
    {
        if (a_stop.stop_requested())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "ScriptBinding.cancelled"});
        }
        const auto &input = a_inputs[index];
        auto value = resolve_script_descriptor(*input.saved, input.type, ScriptPropertyScope::All);
        if (!value.has_value())
        {
            return Result<void>::failure(std::move(*value.try_error()));
        }
        a_outputs[index] = value.take_value();
    }
    return Result<void>::success();
}
} // namespace

Result<std::vector<ScriptDescriptor>> resolve_script_bindings(
    std::span<const ScriptBindingInput> a_inputs, std::span<const ScriptBindingJob> a_plan, JobSystem *a_jobs)
try
{
    using Bindings = Result<std::vector<ScriptDescriptor>>;
    auto valid = validate_plan(a_inputs, a_plan);
    if (!valid.has_value())
    {
        return Bindings::failure(std::move(*valid.try_error()));
    }
    if (a_jobs && JobSystem::is_executing_job())
    {
        return Bindings::failure({ErrorCategory::InvalidState, "ScriptBinding.reentry"});
    }
    std::vector<ScriptDescriptor> outputs(a_inputs.size());
    if (!a_jobs)
    {
        for (const auto &job : a_plan)
        {
            auto result = resolve_range(a_inputs.subspan(job.readBegin, job.count),
                                        std::span(outputs).subspan(job.writeBegin, job.count), {});
            if (!result.has_value())
            {
                return Bindings::failure(std::move(*result.try_error()));
            }
        }
        return Bindings::success(std::move(outputs));
    }

    // 投入後の Handle 追加で再確保しない。途中失敗でも入力と出力の寿命内に全て回収する
    std::vector<JobHandle> handles;
    handles.reserve(a_plan.size());
    std::vector<JobHandle> dependencies;
    std::optional<Error> submissionError;
    std::exception_ptr exception;
    try
    {
        for (const auto &job : a_plan)
        {
            dependencies.clear();
            for (const auto dependency : job.dependencies)
            {
                dependencies.push_back(handles[dependency]);
            }
            auto submitted = a_jobs->submit(
                [inputs = a_inputs.subspan(job.readBegin, job.count),
                 output = std::span(outputs).subspan(job.writeBegin, job.count)](std::stop_token a_stop)
                { return resolve_range(inputs, output, a_stop); },
                dependencies);
            if (!submitted.has_value())
            {
                submissionError.emplace(std::move(*submitted.try_error()));
                break;
            }
            handles.push_back(submitted.take_value());
        }
    }
    catch (...)
    {
        exception = std::current_exception();
    }
    // 先行 Job の失敗を後続の取消で上書きせず、逐次実行と同じ宣言順のエラーを選ぶ
    std::optional<Error> failure;
    for (const auto &handle : handles)
    {
        try
        {
            auto result = a_jobs->wait(handle);
            if (!result.has_value() && !failure)
            {
                failure.emplace(std::move(*result.try_error()));
            }
        }
        catch (...)
        {
            exception = std::current_exception();
        }
    }
    if (exception)
    {
        std::rethrow_exception(exception);
    }
    if (failure)
    {
        return Bindings::failure(std::move(*failure));
    }
    if (submissionError)
    {
        return Bindings::failure(std::move(*submissionError));
    }
    return Bindings::success(std::move(outputs));
}
catch (const std::exception &)
{
    return Result<std::vector<ScriptDescriptor>>::failure({ErrorCategory::PlatformFailure, "ScriptBinding.exception"});
}
} // namespace cue
