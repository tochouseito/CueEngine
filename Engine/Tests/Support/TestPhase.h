#pragma once

#include <chrono>
#include <cstdio>

namespace cue::tests
{
/// @brief 単調時計で試験内の工程を計り、検証失敗による早期 return でも記録する
class TestPhase final
{
  public:
    /// @brief 工程名は計測中に有効な文字列リテラルを渡す
    explicit TestPhase(const char *a_name) noexcept : m_name(a_name)
    {
    }

    /// @brief 同じ区間の重複記録を防ぐ
    TestPhase(const TestPhase &) = delete;
    /// @brief 計測途中の区間を上書きしない
    TestPhase &operator=(const TestPhase &) = delete;

    /// @brief 生の診断ログを配布せずに抽出できる共通形式で出力する
    ~TestPhase()
    {
        const auto elapsed = std::chrono::steady_clock::now() - m_start;
        const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        std::fprintf(stderr, "CueTestPhase %s %lld ms\n", m_name, static_cast<long long>(milliseconds));
    }

  private:
    const char *m_name;
    std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now();
};
} // namespace cue::tests
