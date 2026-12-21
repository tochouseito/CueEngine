#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

#include <FrameGraph/FrameGraphPerformance.h>
#include <RenderData/SceneDisplay.h>

namespace cue
{
/// @brief Host ごとに所有し、Main Thread で完了済みの Graphics 時間だけを調整に使う
class SceneResolution final
{
  public:
    /// @brief 同じ計測を再利用せず、遅い場合は早めに縮小し、余裕が続いた場合だけ復元する
    [[nodiscard]] float update(const ScenePostProcess &a_settings, const MainFrameGraphPerformance &a_gpu) noexcept
    {
        if (!a_settings.dynamicResolution || !m_enabled || a_gpu.completedGpuFrames < m_completed ||
            m_maximum != a_settings.renderScale || m_minimum != a_settings.minimumRenderScale ||
            m_budget != a_settings.gpuBudgetMs)
        {
            m_enabled = a_settings.dynamicResolution;
            m_maximum = a_settings.renderScale;
            m_minimum = a_settings.minimumRenderScale;
            m_budget = a_settings.gpuBudgetMs;
            m_scale = m_maximum;
            m_completed = a_gpu.completedGpuFrames;
            m_balance = 0;
            return m_scale;
        }
        if (m_completed == a_gpu.completedGpuFrames)
        {
            return m_scale;
        }
        m_completed = a_gpu.completedGpuFrames;
        std::chrono::nanoseconds duration{};
        for (const auto &pass : a_gpu.gpuPasses)
        {
            if (pass.isAvailable && pass.queue == QueueType::Graphics)
            {
                duration += pass.duration;
            }
        }
        const float cost = std::chrono::duration<float, std::milli>(duration).count();
        if (cost > m_budget * 1.05f)
        {
            m_balance = (std::min)(0, m_balance) - 1;
        }
        else if (cost > 0 && cost < m_budget * 0.85f)
        {
            m_balance = (std::max)(0, m_balance) + 1;
        }
        else
        {
            m_balance = 0;
        }
        // 数 Frame 遅れて届く Timestamp の揺れで倍率が毎回往復するのを抑える
        if (m_balance <= -4 || m_balance >= 12)
        {
            m_scale = std::clamp(m_scale + (m_balance < 0 ? -0.05f : 0.05f), m_minimum, m_maximum);
            m_balance = 0;
        }
        return m_scale;
    }

    /// @brief 最後に選択した倍率を Editor が同じ Thread から表示する
    [[nodiscard]] float scale() const noexcept { return m_scale; }

  private:
    std::uint64_t m_completed = 0;
    float m_scale = 1;
    float m_minimum = 0.5f;
    float m_maximum = 1;
    float m_budget = 0;
    int m_balance = 0;
    bool m_enabled = false;
};
} // namespace cue
