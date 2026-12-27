#include <Profiler/Profiler.h>

#include <limits>
#include <memory_resource>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>

#include <Foundation/CpuMemory.h>
#include <Memory/MemoryAllocator.h>

namespace cue
{
namespace
{
/// @brief shared_ptr 制御ブロックの返却が終わるまで共通 Allocator を所有する
template <class T> class SharedAllocator final
{
  public:
    using value_type = T;

    /// @brief 同じ予算を使う再束縛先へ所有参照を渡す
    explicit SharedAllocator(std::shared_ptr<MemoryAllocator> a_owner) noexcept : owner(std::move(a_owner))
    {
    }

    /// @brief 制御ブロック用の再束縛でも同じ所有参照を保つ
    template <class U> SharedAllocator(const SharedAllocator<U> &a_other) noexcept : owner(a_other.owner)
    {
    }

    /// @brief 制御ブロックと Metric 本体を共通予算から確保する
    [[nodiscard]] T *allocate(std::size_t a_count)
    {
        if (a_count > (std::numeric_limits<std::size_t>::max)() / sizeof(T))
        {
            throw std::bad_alloc();
        }
        return static_cast<T *>(owner->resource()->allocate(a_count * sizeof(T), alignof(T)));
    }

    /// @brief 最後の weak_ptr まで解放した後に制御ブロックを返却する
    void deallocate(T *a_data, std::size_t a_count) noexcept
    {
        owner->resource()->deallocate(a_data, a_count * sizeof(T), alignof(T));
    }

    /// @brief 同じ予算なら Container 間で領域の返却先を共有できる
    template <class U> [[nodiscard]] bool operator==(const SharedAllocator<U> &a_other) const noexcept
    {
        return owner == a_other.owner;
    }

    /// @brief 異なる予算への領域移譲を拒む
    template <class U> [[nodiscard]] bool operator!=(const SharedAllocator<U> &a_other) const noexcept
    {
        return !(*this == a_other);
    }

    template <class U> friend class SharedAllocator;
    std::shared_ptr<MemoryAllocator> owner;
};

/// @brief 引数なし Profiler 用の予算を作り、Handle と共有できる所有権へ移す
[[nodiscard]] std::shared_ptr<MemoryAllocator> make_profiler_allocator()
{
    auto created = create_cpu_allocator(CpuMemoryUse::Profiler);
    if (!created.has_value())
    {
        throw std::bad_alloc();
    }
    return std::shared_ptr<MemoryAllocator>(created.take_value());
}

/// @brief 無効な共有予算の参照外しを防ぐ
[[nodiscard]] std::shared_ptr<MemoryAllocator> require_allocator(std::shared_ptr<MemoryAllocator> a_allocator)
{
    if (!a_allocator)
    {
        throw std::invalid_argument("Profiler allocator is null");
    }
    return a_allocator;
}
} // namespace

namespace profiler_detail
{
/// @brief 系列の標本だけを排他し、使用中の名前と ID は変更しない
struct MetricState final
{
    /// @brief 登録時だけ名前と標本領域を確保する
    explicit MetricState(std::string_view a_name, std::pmr::memory_resource *a_resource)
        : name(a_name, a_resource)
    {
    }
    mutable std::mutex mutex;
    TimingSamples samples;
    std::uint64_t id = 0;
    const std::pmr::string name;
};
} // namespace profiler_detail

/// @brief Producer の破棄後も最終値を保持し、未使用の同名領域を再利用する
struct Profiler::State final
{
    /// @brief Registry の可変長領域も Metric と同じ予算から取得する
    explicit State(std::pmr::memory_resource *a_resource) : metrics(a_resource)
    {
    }

    mutable std::mutex mutex;
    std::pmr::vector<std::shared_ptr<profiler_detail::MetricState>> metrics;
    std::uint64_t nextId = 1;
};

ProfileMetric::ProfileMetric(std::shared_ptr<profiler_detail::MetricState> a_state) noexcept
    : m_state(std::move(a_state))
{
}

void ProfileMetric::add(std::chrono::nanoseconds a_duration) const noexcept
{
    if (m_state)
    {
        // 同じ Metric の標本更新を排他し、別 Metric の更新は妨げない
        std::lock_guard lock(m_state->mutex);
        m_state->samples.add(a_duration);
    }
}

TimingStatistics ProfileMetric::statistics() const noexcept
{
    if (!m_state)
    {
        return {};
    }
    std::lock_guard lock(m_state->mutex);
    return m_state->samples.statistics();
}

std::size_t ProfileMetric::sample_count() const noexcept
{
    if (!m_state)
    {
        return 0;
    }
    std::lock_guard lock(m_state->mutex);
    return m_state->samples.sample_count();
}

void ProfileMetric::reset() const noexcept
{
    if (m_state)
    {
        std::lock_guard lock(m_state->mutex);
        m_state->samples = {};
    }
}

bool ProfileMetric::is_valid() const noexcept
{
    return static_cast<bool>(m_state);
}

Profiler::Profiler() : Profiler(make_profiler_allocator())
{
}

Profiler::Profiler(std::shared_ptr<MemoryAllocator> a_allocator)
    : m_allocator(require_allocator(std::move(a_allocator))),
      m_state(std::allocate_shared<State>(SharedAllocator<State>{m_allocator}, m_allocator->resource()))
{
}

Profiler::~Profiler() = default;

ProfileMetric Profiler::create_metric(std::string_view a_name)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->nextId == (std::numeric_limits<std::uint64_t>::max)())
    {
        throw std::overflow_error("Profiler metric ID exhausted");
    }
    // 利用者のいなくなった同名の系列だけを空の状態から再利用する
    for (auto &existing : m_state->metrics)
    {
        // Registry だけが所有する領域は、停止済み Producer のものである
        // 別 Producer が同名で稼働中の場合は再利用せず、計測結果を混ぜない
        if (existing.use_count() == 1 && std::string_view(existing->name) == a_name)
        {
            std::lock_guard metricLock(existing->mutex);
            existing->samples = {};
            existing->id = m_state->nextId++;
            return ProfileMetric(existing);
        }
    }
    // 新しい系列の Record を共有所有し、Handle の寿命を Registry から独立させる
    auto metric = std::allocate_shared<profiler_detail::MetricState>(
        SharedAllocator<profiler_detail::MetricState>{m_allocator}, a_name, m_allocator->resource());
    metric->id = m_state->nextId;
    // Registry の追加失敗時は ID を消費せず、部分生成した系列も公開しない
    m_state->metrics.push_back(metric);
    ++m_state->nextId;
    return ProfileMetric(std::move(metric));
}

Result<ProfilerSnapshot> Profiler::snapshot() const
{
    try
    {
        std::vector<std::shared_ptr<profiler_detail::MetricState>> metrics;
        {
            // 借用中の系列を延命して再利用を防ぎ、集計中は Registry の登録を妨げない
            std::lock_guard registryLock(m_state->mutex);
            // Registry の Lock 内では参照一覧だけを複写する
            metrics.assign(m_state->metrics.begin(), m_state->metrics.end());
        }
        ProfilerSnapshot result;
        result.metrics.reserve(metrics.size());
        // 名前と統計を取得結果が所有する Snapshot へまとめる
        for (const auto &metric : metrics)
        {
            ProfilerMetricSnapshot entry;
            entry.id = metric->id;
            entry.name.assign(metric->name.data(), metric->name.size());
            {
                // 名前の複写や返却配列の操作中に Producer の系列 Mutex を保持しない
                // 各 Metric の分布を個別に排他取得する
                std::lock_guard metricLock(metric->mutex);
                entry.statistics = metric->samples.statistics();
            }
            result.metrics.push_back(std::move(entry));
        }
        return Result<ProfilerSnapshot>::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return Result<ProfilerSnapshot>::failure({ErrorCategory::PlatformFailure, "Profiler.snapshot.allocation"});
    }
}
} // namespace cue
