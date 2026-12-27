#pragma once

#include <utility>

#include <CueRuntime/HostServices.h>
#include <Foundation/Diagnostics.h>
#include <Jobs/JobSystem.h>

namespace cue
{
/// @brief JobSystem を停止まで借用する。Job の内側では新しい待機を行わずその場で実行する
[[nodiscard]] inline RuntimeServices make_runtime_services(JobSystem &a_jobs) noexcept
{
    RuntimeServices result;
    result.context = &a_jobs;
    result.run = [](void *a_context, RuntimeServices::Routine a_task) -> Result<void>
    {
        if (JobSystem::is_executing_job())
        {
            return a_task({});
        }
        auto &jobs = *static_cast<JobSystem *>(a_context);
        auto submitted = jobs.submit(std::move(a_task));
        if (!submitted.has_value())
        {
            return Result<void>::failure(*submitted.try_error());
        }
        return jobs.wait(*submitted.try_value());
    };
    result.log = [](const Error &a_error) noexcept
    {
        report_log_error("CueRuntime", a_error, LogLevel::Error);
    };
    return result;
}
} // namespace cue
