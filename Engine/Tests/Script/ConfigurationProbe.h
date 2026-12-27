#pragma once

#include <limits>
#include <stdexcept>

#include <Script/Behaviour.h>

namespace validation
{
/// @brief 構成の異なる DLL から、失敗の種類ごとに ABI の診断経路を検証する
class ConfigurationProbe : public cue::Behaviour
{
  public:
    void update() override = 0;

    /// @brief プロセスを落とさず、例外と暗黙書き込みの失敗を区別する
    void raise_failure(float a_mode)
    {
        if (a_mode == 3)
        {
            throw cue::Error{cue::ErrorCategory::Fatal, "Failure.update"};
        }
        if (a_mode == 8)
        {
            throw std::runtime_error("Failure.fixture_exception");
        }
        if (a_mode == 9)
        {
            throw cue::Error{cue::ErrorCategory::PlatformFailure, "Failure.start"};
        }
        if (a_mode == 10)
        {
            transform.position.x += std::numeric_limits<float>::infinity();
        }
        if (a_mode == 11)
        {
            // what() のない例外は共通の診断名で記録する
            struct UnknownFailure final
            {
            };
            throw UnknownFailure{};
        }
    }
};
} // namespace validation
