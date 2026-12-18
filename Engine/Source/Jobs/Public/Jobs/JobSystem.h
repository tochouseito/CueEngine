#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#include <Foundation/Result.h>
#include <Platform/Thread.h>

namespace cue
{
class Waiter;

namespace detail
{
struct JobRecord;
}

/// @brief Job の実行状態と完了理由を区別する
enum class JobStatus
{
    Pending,
    Running,
    Succeeded,
    Failed,
    Cancelled,
};

/// @brief 実行可能になった Job 同士の順序。依存元の優先度や実行中の Job には影響しない
enum class JobPriority : std::uint8_t
{
    High,
    Normal,
    Low,
};

/// @brief Job の結果を参照するための所有参照。JobSystem 自体は所有しない
class JobHandle final
{
    friend class JobSystem;

  public:
    /// @brief まだ投入されていない空の Handle を作る
    JobHandle() = default;

    /// @brief 完了も含め、Job の結果を参照できる Handle か返す
    [[nodiscard]] explicit operator bool() const noexcept;

  private:
    /// @brief 投入済み Job の結果への参照を保持する
    explicit JobHandle(std::shared_ptr<detail::JobRecord> a_record) noexcept;

    std::shared_ptr<detail::JobRecord> m_record;
};

/// @brief 実行数と未完了 Job の上限をフレーム設定から独立して指定する
struct JobSystemDesc final
{
    // 0 の場合は wait の呼出 Thread が順に実行する
    std::uint32_t workerCount = 0;
    // 依存待ち・実行可能・実行中の合計。上限に達した submit は再試行可能な Error を返す
    std::size_t maxOutstandingJobs = 4096;
};

/// @brief 固定数の Worker を再利用し、短時間の CPU Job とその依存を管理する
///
/// 生成元が一意所有し、request_stop、shutdown、破棄は生成 Thread から行う
/// 借用する Waiter はこの System 専用とし、停止と Worker の join より長く生存させる
/// submit、status、wait は並行呼出し可能。全呼出しを終えてから System を破棄する
/// Job の完了前は入力と書込先を維持し、Owner 専用の状態変更は Job の結果を受け取ってから行う
class JobSystem final
{
    struct State;
    struct CreateToken final
    {
    };

  public:
    /// @brief 設定数の Worker を起動し、全ての起動に成功した場合だけ結果を公開する
    /// Caller は Job の外で初期化する。Factory は Worker の回収まで、Waiter は System の破棄まで借用する
    [[nodiscard]] static Result<std::unique_ptr<JobSystem>> create(JobSystemDesc a_desc, ThreadFactory &a_factory,
                                                                    Waiter &a_waiter);

    /// @brief create 用の未起動状態を構築する
    explicit JobSystem(CreateToken, JobSystemDesc a_desc, Waiter &a_waiter);

    /// @brief 残っている Worker と実行中の Job を回収する
    ~JobSystem();

    JobSystem(const JobSystem &) = delete;
    JobSystem &operator=(const JobSystem &) = delete;

    /// @brief 既に投入された同一 System の Job の成功後に Routine を実行する
    /// 依存 Handle の配列は呼出中だけ借用する。依存の失敗・取消があれば後続 Routine を取り消す
    /// 同じ優先度の Job は実行可能になった順に取り出す。Job 内でも投入でき、失敗時は追加しない
    [[nodiscard]] Result<JobHandle> submit(ThreadRoutine a_routine, std::span<const JobHandle> a_dependencies = {},
                                           JobPriority a_priority = JobPriority::Normal);

    /// @brief 同一 System の Job の状態を待たずに返す。停止後も利用可能
    [[nodiscard]] Result<JobStatus> status(const JobHandle &a_job) const;

    /// @brief 完了まで待ち、Routine 自体の失敗や取消の理由を返す
    /// Worker 数が 0 の場合は呼出側で実行可能な Job を直列に実行する
    /// Job 内からの待機は拒否する。追加の OS／GPU 待機を伴う処理はこの System へ投入しない
    [[nodiscard]] Result<void> wait(const JobHandle &a_job);

    /// @brief 現在の呼出 Thread が Job 内か返す。同期回収が必要な呼出側は投入前に確認する
    [[nodiscard]] static bool is_executing_job() noexcept;

    /// @brief 新規投入を止め、未実行 Job の取消と実行中の Job の協調停止を要求する
    /// 生成 Thread 専用。呼出後も実行中の Routine は shutdown で回収する
    [[nodiscard]] Result<void> request_stop();

    /// @brief 停止要求を出して全 Worker と呼出側実行を回収する。生成 Thread からだけ呼ぶ
    /// 実行中 Job の寿命は完了まで維持する。回収後は再度呼び出せる
    [[nodiscard]] Result<void> shutdown();

    /// @brief 停止に伴う取消を判別し、依存 Job や Routine 自体の失敗とは区別する
    [[nodiscard]] static bool is_shutdown_cancellation(const Error &a_error) noexcept;

    /// @brief 作成時に構成した Worker 数を返す。停止後も参照できる
    [[nodiscard]] std::uint32_t worker_count() const noexcept;

  private:
    const std::thread::id m_owner;
    std::unique_ptr<State> m_state;
    std::vector<std::unique_ptr<Thread>> m_workers;
    bool m_isShuttingDown = false;
};
} // namespace cue
