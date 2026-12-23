#pragma once

#include <Foundation/Logging.h>

namespace cue::detail
{
/// @brief Logger 故障時の最終出力先。Record は呼出中のみ借用し、通常ログへ再入しない
#if defined(CUE_DEBUG_OUTPUT)
void emergency_output(const LogRecord &a_record) noexcept;
#else
inline void emergency_output(const LogRecord &) noexcept
{
}
#endif
} // namespace cue::detail
