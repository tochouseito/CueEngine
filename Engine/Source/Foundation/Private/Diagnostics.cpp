#include <Foundation/Diagnostics.h>

#include <exception>
#include <mutex>
#include <shared_mutex>
#include <utility>

#include "EmergencyOutput.h"

namespace cue
{
namespace
{
// 所有先は Host の登録 Token と Logger。橋渡しに汎用 Service の検索機能を持たせない
std::shared_mutex g_routeMutex;
ILogger *g_logger = nullptr;
thread_local bool g_isReporting = false;

/// @brief File / Sink からの診断が Logger へ再帰しないよう Scope を明示する
class ReportingScope final
{
  public:
    /// @brief 外側の診断だけが登録経路を借用する
    ReportingScope() noexcept
    {
        g_isReporting = true;
    }
    /// @brief 通常の報告を再び許可する
    ~ReportingScope()
    {
        g_isReporting = false;
    }
};

/// @brief 登録解除との競合中も Logger を借用し、失敗後は緊急出力へ戻る
void dispatch(const LogRecord &a_record) noexcept
{
    // 登録 Logger への同期配送を再入と例外から保護する
    if (g_isReporting)
    {
        detail::emergency_output(a_record);
        return;
    }
    ReportingScope reporting;
    try
    {
        std::shared_lock lock(g_routeMutex);
        if (g_logger)
        {
            // 呼出中だけ借用する Record を登録先へ渡す
            auto result = g_logger->write(a_record);
            if (result.has_value())
            {
                if (a_record.level == LogLevel::Fatal)
                {
                    // Fatal の記録はその場で Flush する
                    auto flushed = g_logger->flush();
                    if (!flushed.has_value())
                    {
                        detail::emergency_output(a_record);
                    }
                }
                return;
            }
            detail::emergency_output(a_record);
            LogRecord failure{LogLevel::Error, "Logger", result.try_error()->operation};
            failure.nativeCode = result.try_error()->nativeCode;
            detail::emergency_output(failure);
            return;
        }
    }
    catch (...)
    {
        // Logger の整形・配送例外を業務処理の主原因へ上書きしない
    }
    detail::emergency_output(a_record);
}
} // namespace

DiagnosticRegistration::DiagnosticRegistration(CreateToken, ILogger &a_logger) noexcept : m_logger(&a_logger)
{
}

DiagnosticRegistration::~DiagnosticRegistration()
{
    if (m_isRegistered)
    {
        // Sink からの解除は自分自身の配送完了を待つため、公開契約で禁止する
        if (g_isReporting)
        {
            std::terminate();
        }
        std::unique_lock lock(g_routeMutex);
        if (g_logger == m_logger)
        {
            g_logger = nullptr;
        }
    }
}

Result<std::unique_ptr<DiagnosticRegistration>> register_diagnostic_logger(ILogger &a_logger)
{
    using registrationResult = Result<std::unique_ptr<DiagnosticRegistration>>;
    if (g_isReporting)
    {
        return registrationResult::failure({ErrorCategory::InvalidState, "Diagnostics.register.reentry"});
    }
    // 登録 Token の所有権と Logger の非所有参照を分離する
    auto registration = std::make_unique<DiagnosticRegistration>(DiagnosticRegistration::CreateToken{}, a_logger);
    std::unique_lock lock(g_routeMutex);
    if (g_logger)
    {
        return registrationResult::failure({ErrorCategory::InvalidState, "Diagnostics.register.occupied"});
    }
    g_logger = &a_logger;
    registration->m_isRegistered = true;
    return registrationResult::success(std::move(registration));
}

void report_log(const char *a_source, const char *a_message, LogLevel a_level, std::source_location a_location) noexcept
{
    // 通常メッセージを発生位置付きの Record へまとめる
    if (a_source && a_message)
    {
        LogRecord record{a_level, a_source, a_message};
        record.location = a_location;
        dispatch(record);
    }
}

void report_log_error(const char *a_source, const Error &a_error, LogLevel a_level,
                      std::source_location a_location) noexcept
{
    // Result の伝播とは別に Error の診断情報を配送する
    if (a_source)
    {
        LogRecord record{a_level, a_source, a_error.operation, a_error.category, a_error.nativeCode};
        record.location = a_location;
        dispatch(record);
    }
}
} // namespace cue
