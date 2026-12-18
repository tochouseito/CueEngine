#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include <Foundation/Result.h>

namespace cue::dx12
{
inline constexpr auto k_sceneUploadBudgetBusy = "SceneRenderer.upload_budget_busy";

/// @brief CPU 作業領域、提出済み Copy、回収待ちで共通の容量を管理する
struct SceneUploadBudget final
{
    explicit SceneUploadBudget(std::uint64_t a_limit) : limit(a_limit)
    {
    }

    /// @brief レンダラーの停止と独立して予約を返せるよう、予約側もこの状態を共有する
    std::mutex mutex;
    const std::uint64_t limit;
    std::uint64_t used = 0;
    std::uint64_t peak = 0;
};

/// @brief 転送元の所有権と一緒に移動し、資源の破棄後に容量を返す
class SceneUploadReservation final
{
  public:
    SceneUploadReservation() = default;
    SceneUploadReservation(const SceneUploadReservation &) = delete;
    SceneUploadReservation &operator=(const SceneUploadReservation &) = delete;
    SceneUploadReservation(SceneUploadReservation &&a_other) noexcept
        : m_budget(std::move(a_other.m_budget)), m_bytes(std::exchange(a_other.m_bytes, 0))
    {
    }
    SceneUploadReservation &operator=(SceneUploadReservation &&a_other) noexcept
    {
        if (this != &a_other)
        {
            shrink(0);
            m_budget = std::move(a_other.m_budget);
            m_bytes = std::exchange(a_other.m_bytes, 0);
        }
        return *this;
    }
    ~SceneUploadReservation()
    {
        shrink(0);
    }

    /// @brief 上限を超える要求と、先に予約した容量の回収待ちを区別して返す
    [[nodiscard]] static Result<SceneUploadReservation> create(const std::shared_ptr<SceneUploadBudget> &a_budget,
                                                              std::uint64_t a_bytes)
    {
        using R = Result<SceneUploadReservation>;
        if (!a_budget || a_bytes == 0)
        {
            return R::success({});
        }
        const std::lock_guard lock(a_budget->mutex);
        if (a_bytes > a_budget->limit)
        {
            return R::failure({ErrorCategory::InvalidArgument, "SceneRenderer.upload_budget"});
        }
        if (a_bytes > a_budget->limit - a_budget->used)
        {
            return R::failure({ErrorCategory::InvalidState, k_sceneUploadBudgetBusy});
        }
        a_budget->used += a_bytes;
        a_budget->peak = (std::max)(a_budget->peak, a_budget->used);
        return R::success(SceneUploadReservation(a_budget, a_bytes));
    }

    /// @brief 作業領域を返した後に、寿命を引き継ぐ Upload Buffer 分だけを残す
    void shrink(std::uint64_t a_bytes) noexcept
    {
        if (m_budget && a_bytes < m_bytes)
        {
            const std::lock_guard lock(m_budget->mutex);
            m_budget->used -= m_bytes - a_bytes;
            m_bytes = a_bytes;
        }
    }

  private:
    SceneUploadReservation(std::shared_ptr<SceneUploadBudget> a_budget, std::uint64_t a_bytes) noexcept
        : m_budget(std::move(a_budget)), m_bytes(a_bytes)
    {
    }

    std::shared_ptr<SceneUploadBudget> m_budget;
    std::uint64_t m_bytes = 0;
};
} // namespace cue::dx12
