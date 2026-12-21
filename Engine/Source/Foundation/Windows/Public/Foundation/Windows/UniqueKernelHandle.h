#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace cue::windows
{
/// @brief Kernel Handle を一意所有する。無効値と Close の重複を防ぐ
class UniqueKernelHandle final
{
  public:
    /// @brief 未所有の状態を作る
    UniqueKernelHandle() = default;
    /// @brief Native Handle の所有権を受け取る
    explicit UniqueKernelHandle(HANDLE a_value) noexcept : m_value(a_value)
    {
    }
    /// @brief 最後の Handle を回収する
    ~UniqueKernelHandle()
    {
        reset();
    }
    UniqueKernelHandle(const UniqueKernelHandle &) = delete;
    UniqueKernelHandle &operator=(const UniqueKernelHandle &) = delete;
    /// @brief Handle の所有権だけを移譲する
    UniqueKernelHandle(UniqueKernelHandle &&a_other) noexcept : m_value(a_other.release())
    {
    }
    /// @brief 旧所有を閉じてから移譲する
    UniqueKernelHandle &operator=(UniqueKernelHandle &&a_other) noexcept
    {
        if (this != &a_other)
        {
            reset(a_other.release());
        }
        return *this;
    }
    /// @brief 呼出中だけ Native Handle を借用する
    [[nodiscard]] HANDLE get() const noexcept
    {
        return m_value;
    }
    /// @brief 有効な Handle を所有しているか返す
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return m_value && m_value != INVALID_HANDLE_VALUE;
    }
    /// @brief 所有を解放して Handle を返す
    [[nodiscard]] HANDLE release() noexcept
    {
        const auto value = m_value;
        m_value = nullptr;
        return value;
    }
    /// @brief 現所有を閉じ、次の Handle の所有へ切り替える
    void reset(HANDLE a_value = nullptr) noexcept
    {
        if (m_value == a_value)
        {
            return;
        }
        if (*this)
        {
            CloseHandle(m_value);
        }
        m_value = a_value;
    }

  private:
    HANDLE m_value = nullptr;
};
} // namespace cue::windows
