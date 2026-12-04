#pragma once

#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>

#include <Assets/ResourceManager.h>
#include <Platform/Thread.h>

namespace cue
{
/// @brief 専用 Worker とその要求 Queue を所有し、Handle に Manager 自体の寿命を要求しない
struct ResourceManager::AsyncState final
{
    /// @brief 生成 Thread を Worker の回収元として記録し、空の Queue を作る
    explicit AsyncState(ResourceStreamingConfig a_config) : config(a_config)
    {
    }
    /// @brief 用意済みの Reader と Manager を借用して I/O を順に実行する
    [[nodiscard]] Result<void> run(ResourceManager &a_manager, std::stop_token a_stop);
    /// @brief 対象とその依存先を直列に実行し、Worker の停止をすべての実行中範囲へ伝える
    void execute(ResourceManager &a_manager, detail::ResourceRequestRecord &a_record);

    const std::thread::id owner = std::this_thread::get_id();
    std::mutex mutex;
    std::condition_variable_any available;
    std::map<AssetId, std::weak_ptr<detail::ResourceRequestRecord>> records;
    std::deque<std::shared_ptr<detail::ResourceRequestRecord>> queue;
    const ResourceStreamingConfig config;
    bool isRunning = true;
    // Worker だけが設定し、依存先を実行するときに同じ停止元を使う
    std::stop_token workerStop;
    // Queue と Reader を破棄する前に Worker を停止する
    std::unique_ptr<Thread> worker;
};
} // namespace cue
