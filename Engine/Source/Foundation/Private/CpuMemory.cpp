#include <Foundation/CpuMemory.h>

#include <array>
#include <limits>
#include <mutex>
#include <new>
#include <utility>

namespace cue
{
namespace
{
constexpr std::array<std::string_view, static_cast<std::size_t>(CpuMemoryUse::Count)> k_names{
    "World", "Asset", "Script", "Render", "Editor", "Frame", "Job", "Profiler"};

/// 用途を共有するのは予算と短命な PMR 用の確保先だけ。各 World や Loader は個別に停止できる
struct CpuMemoryGroup final
{
    std::mutex mutex;
    std::shared_ptr<MemoryBudget> budget;
    std::unique_ptr<MemoryAllocator> allocator;
    std::unique_ptr<PagePool> pool;
    CpuScratchSettings settings;

    /// @brief 呼出側が mutex を保持して初回の予算を生成する
    [[nodiscard]] MemoryAllocatorDesc describe()
    {
        if (!budget)
        {
            budget = std::make_shared<MemoryBudget>();
        }
        MemoryAllocatorDesc desc;
        desc.budget = budget;
        return desc;
    }

    /// @brief 呼出側が mutex を保持し、Pool と PMR で同じ所有元を使う
    [[nodiscard]] MemoryAllocator &get_allocator()
    {
        if (!allocator)
        {
            auto created = MemoryAllocator::create(describe());
            if (!created.has_value())
            {
                throw std::bad_alloc{};
            }
            allocator = created.take_value();
        }
        return *allocator;
    }
};

/// @brief 実行中の Host が所有する表。製品 App・Play 子プロセス・Editor で相互に干渉しない
[[nodiscard]] CpuMemoryGroup *process_group(CpuMemoryUse a_use) noexcept
{
    static std::array<CpuMemoryGroup, k_names.size()> groups;
    const auto index = static_cast<std::size_t>(a_use);
    return index < groups.size() ? &groups[index] : nullptr;
}

/// @brief 必要な同時貸出数は用途全体の上限で制限する。返却済みのページ数だけを別に設定する
[[nodiscard]] Result<std::unique_ptr<PagePool>> create_pool(CpuMemoryGroup &a_group, CpuScratchSettings a_settings)
{
    const auto maxPages = (std::numeric_limits<std::size_t>::max)() / a_settings.pageBytes;
    return PagePool::create(a_group.get_allocator(),
                            {a_settings.pageBytes, alignof(std::max_align_t), maxPages, a_settings.maxRetainedPages});
}

/// @brief 通常はページを借りる。明示的に無効化した場合だけ直接 PMR を使用する
[[nodiscard]] PageLease borrow_scratch(CpuMemoryUse a_use)
{
    auto *group = process_group(a_use);
    if (!group)
    {
        throw std::bad_alloc{};
    }
    std::lock_guard lock(group->mutex);
    if (group->settings.pageBytes == 0)
    {
        return {};
    }
    if (!group->pool)
    {
        auto pool = create_pool(*group, group->settings);
        if (!pool.has_value())
        {
            throw std::bad_alloc{};
        }
        group->pool = pool.take_value();
    }
    auto lease = group->pool->acquire();
    if (!lease.has_value())
    {
        throw std::bad_alloc{};
    }
    return lease.take_value();
}
} // namespace

std::string_view cpu_memory_name(CpuMemoryUse a_use) noexcept
{
    const auto index = static_cast<std::size_t>(a_use);
    return index < k_names.size() ? k_names[index] : std::string_view{};
}

Result<void> set_cpu_memory_limit(CpuMemoryUse a_use, std::size_t a_bytes)
{
    auto *group = process_group(a_use);
    if (!group)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "CpuMemory.use"});
    }
    try
    {
        std::lock_guard lock(group->mutex);
        if (!group->describe().budget->set_byte_limit(a_bytes))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "CpuMemory.limit_in_use"});
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "CpuMemory.budget"});
    }
}

MemoryBudgetStatistics cpu_memory_statistics(CpuMemoryUse a_use) noexcept
{
    auto *group = process_group(a_use);
    if (!group)
    {
        return {};
    }
    std::lock_guard lock(group->mutex);
    return group->budget ? group->budget->statistics() : MemoryBudgetStatistics{};
}

Result<std::unique_ptr<MemoryAllocator>> create_cpu_allocator(CpuMemoryUse a_use)
{
    using allocatorResult = Result<std::unique_ptr<MemoryAllocator>>;
    auto *group = process_group(a_use);
    if (!group)
    {
        return allocatorResult::failure({ErrorCategory::InvalidArgument, "CpuMemory.use"});
    }
    try
    {
        std::lock_guard lock(group->mutex);
        return MemoryAllocator::create(group->describe());
    }
    catch (const std::bad_alloc &)
    {
        return allocatorResult::failure({ErrorCategory::PlatformFailure, "CpuMemory.allocator"});
    }
}

std::pmr::memory_resource *cpu_memory_resource(CpuMemoryUse a_use)
{
    auto *group = process_group(a_use);
    if (!group)
    {
        throw std::bad_alloc{};
    }
    std::lock_guard lock(group->mutex);
    return group->get_allocator().resource();
}

Result<void> configure_cpu_scratch(CpuMemoryUse a_use, CpuScratchSettings a_settings)
{
    auto *group = process_group(a_use);
    if (!group || (a_settings.pageBytes == 0 && a_settings.maxRetainedPages != 0))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "CpuMemory.scratch"});
    }
    try
    {
        std::lock_guard lock(group->mutex);
        std::unique_ptr<PagePool> replacement;
        if (a_settings.pageBytes != 0)
        {
            auto pool = create_pool(*group, a_settings);
            if (!pool.has_value())
            {
                return Result<void>::failure(*pool.try_error());
            }
            replacement = pool.take_value();
        }
        group->pool = std::move(replacement);
        group->settings = a_settings;
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "CpuMemory.scratch"});
    }
}

void trim_cpu_memory(CpuMemoryUse a_use) noexcept
{
    if (auto *group = process_group(a_use))
    {
        std::lock_guard lock(group->mutex);
        group->pool.reset();
    }
}

CpuScratch::CpuScratch(CpuMemoryUse a_use) : m_page(borrow_scratch(a_use)), m_upstream(cpu_memory_resource(a_use))
{
    if (m_page.size() != 0)
    {
        m_resource.emplace(m_page.bytes().data(), m_page.size(), m_upstream);
    }
}

std::pmr::memory_resource *CpuScratch::resource() & noexcept
{
    return m_resource ? &*m_resource : m_upstream;
}
} // namespace cue
