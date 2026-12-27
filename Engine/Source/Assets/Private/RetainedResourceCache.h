#pragma once

#include <map>
#include <mutex>

#include <Assets/ResourceManager.h>

namespace cue::detail
{
/// @brief 利用者が手放した後も予算内で再利用できるよう、読み込み済み Asset の所有参照を保持する
class RetainedResourceCache final
{
  public:
    /// @brief Worker 起動前に保持可能な合計 Byte 数を設定する。0 なら保持しない
    void set_budget(std::size_t a_bytes) noexcept;
    /// @brief 共有している依存先を一度だけ数え、予算を超えたら古い参照から外す
    void retain(const AssetId &a_id, const resourceValue &a_value) noexcept;
    /// @brief Cache 自身が所有する参照だけを解放する
    void clear() noexcept;

  private:
    struct Cached final
    {
        resourceValue value;
        std::uint64_t recency = 0;
    };

    std::mutex m_mutex;
    std::map<AssetId, Cached> m_entries;
    std::size_t m_maxCachedBytes = 0;
    std::uint64_t m_nextRecency = 0;
};
} // namespace cue::detail
