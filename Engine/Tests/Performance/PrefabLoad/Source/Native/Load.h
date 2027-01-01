#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include <Windows.h>
// PSAPI の構造体は Windows の型を使う
#include <psapi.h>

#include <Script/Behaviour.h>

namespace probe
{
using cue::script::require;

// 追加 Scene の Script ごとに同じ系列を再開する。実フレームの間隔を抽選や寿命に使わない
constexpr std::uint32_t k_seed = 331;
constexpr unsigned k_rounds = 3;
constexpr unsigned k_duration = 120;
constexpr unsigned k_lifetime = 18;

/// @brief 比較条件は計測プロセスに限定し、プロジェクト設定へ書き戻さない
[[nodiscard]] inline std::wstring setting(const wchar_t *a_key)
{
    wchar_t value[1024]{};
    std::size_t size = 0;
    if (_wgetenv_s(&size, value, std::size(value), a_key) || size <= 1)
    {
        throw std::runtime_error("Missing PrefabLoad setting");
    }
    return value;
}

/// @brief 常駐 Scene は子 Scene からの終了通知を待ち、毎回異なる世代で同じ Scene を開く
class DriverBase : public cue::Behaviour
{
  public:
    /// @brief CueRuntime が生成した Script からのみ更新する
    void update() override = 0;

    /// @brief TracyX 接続と破棄後の観測にそれぞれ空の更新区間を設ける
    void drive(const cue::ScriptSceneRef &a_room)
    {
        if (m_round == k_rounds || update_tick() < m_next)
        {
            return;
        }
        if (!m_request.value)
        {
            m_request = load_scene(a_room);
            return;
        }
        const auto state = require(game_object().scene_load_status(m_request));
        if (state == cue::ScriptAssetStatus::Failed)
        {
            throw std::runtime_error("Room load failed");
        }
        if (state == cue::ScriptAssetStatus::Cancelled)
        {
            m_request = {};
            m_next = update_tick() + 16;
            ++m_round;
        }
    }

  private:
    CueScriptSceneRequest m_request{};
    std::uint64_t m_next = 90;
    unsigned m_round = 0;
};

/// @brief 実体化完了までに要した Tick を寿命に含めず、出現順に関係なく同じ位置を使う
class WaveBase : public cue::Behaviour
{
    struct Pod
    {
        CueScriptSceneRequest ticket{};
        CueScriptEntity entity{};
        std::uint64_t requested = 0;
        std::uint64_t born = 0;
        std::uint64_t ended = 0;
        std::uint32_t position = 0;
    };

  public:
    /// @brief CueRuntime が生成した Script からのみ更新する
    void update() override = 0;

    /// @brief 事前準備と通常生成の初回読み込みを分離し、同じ発行間隔で比較する
    void advance_wave(const cue::ScriptPrefabRef &a_pod)
    {
        const auto tick = update_tick();
        const auto owner = game_object();
        if (!m_begin)
        {
            m_begin = tick;
            m_pooled = setting(L"CUE_POOL_MODE") == L"Pool";
            m_interval = setting(L"CUE_POOL_LOAD") == L"High" ? 1 : 6;
            // 同じ更新で返却した枠は次の境界まで使えない
            const int capacity = k_lifetime / m_interval + 1;
            m_warmup = m_pooled ? require(owner.prepare_pool(a_pod.id, capacity, 0, capacity))
                                : spawn_prefab(a_pod);
            return;
        }
        if (!m_ready)
        {
            if (ready(owner, m_warmup))
            {
                m_ready = tick;
                if (!m_pooled)
                {
                    unload_scene(m_warmup);
                }
                m_first = tick + 6;
            }
            return;
        }
        if (tick < m_first)
        {
            return;
        }
        // 先に寿命を終えた個体を除き、返却した同じ世代を使い回さない
        for (auto i = m_front; i < m_count; ++i)
        {
            auto &pod = m_pods[i];
            if (pod.ended)
            {
                continue;
            }
            if (!pod.born && ready(owner, pod.ticket))
            {
                const auto scene = require(owner.loaded_scene(pod.ticket));
                place(require(owner.find_by_name(scene, "Pod")), pod, tick);
            }
            if (pod.born && tick == pod.born + k_lifetime)
            {
                if (m_pooled)
                {
                    if (!require(owner.return_to_pool(pod.entity)))
                    {
                        throw std::runtime_error("Return failed");
                    }
                }
                else
                {
                    unload_scene(pod.ticket);
                }
                pod.ended = tick;
                m_last = tick;
            }
        }
        while (m_front < m_count && m_pods[m_front].ended)
        {
            ++m_front;
        }
        if (tick < m_first + k_duration)
        {
            if ((tick - m_first) % m_interval == 0)
            {
                auto &pod = m_pods.at(m_count++);
                pod.requested = tick;
                m_seed = m_seed * 1664525u + 1013904223u;
                pod.position = m_seed;
                if (m_pooled)
                {
                    const auto entity = require(owner.acquire_pool(m_warmup));
                    if (!entity.world)
                    {
                        throw std::runtime_error("Pool exhausted");
                    }
                    place(require(owner.resolve(entity)), pod, tick);
                }
                else
                {
                    pod.ticket = spawn_prefab(a_pod);
                }
            }
            return;
        }
        if (m_front == m_count && tick >= m_last + 6)
        {
            // 返却・復元を含む計測の終了後にだけ結果を外へ出す。プールは所有 Scene の破棄で解放する
            write_events(tick);
            unload_current_scene();
        }
    }

  private:
    /// @brief 欠測や取消を準備完了として扱わない
    [[nodiscard]] static bool ready(const cue::GameObject &a_owner, CueScriptSceneRequest a_request)
    {
        const auto status = require(a_owner.scene_load_status(a_request));
        if (status == cue::ScriptAssetStatus::Loading)
        {
            return false;
        }
        if (status != cue::ScriptAssetStatus::Ready)
        {
            throw std::runtime_error("Pod not ready");
        }
        return true;
    }

    /// @brief 同じ初期 Transform の個体をカメラの前に出す
    static void place(const cue::GameObject &a_object, Pod &a_pod, std::uint64_t a_tick)
    {
        auto pose = require(a_object.transform());
        pose.position.x = (static_cast<int>(a_pod.position & 255) - 128) * 0.02f;
        pose.position.y = (static_cast<int>((a_pod.position >> 8) & 255) - 128) * 0.014f;
        require(a_object.set_transform(pose));
        a_pod.entity = a_object.handle();
        a_pod.born = a_tick;
    }

    /// @brief 各出現の要求・公開・寿命終了を別々に保存し、集計側で全個体の条件を照合する
    void write_events(std::uint64_t a_close) const
    {
        // 標準コンテナや外部ライブラリを含むプロセスの通算ピークは予算統計と区別する
        PROCESS_MEMORY_COUNTERS_EX memory{};
        if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&memory),
                                  sizeof(memory)))
        {
            throw std::runtime_error("Memory sampling failed");
        }
        std::ofstream output(std::filesystem::path(setting(L"CUE_POOL_EVENTS")), std::ios::app);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        for (unsigned i = 0; i < m_count; ++i)
        {
            const auto &pod = m_pods[i];
            output << m_begin << ',' << m_ready << ',' << a_close << ',' << pod.requested << ',' << pod.born
                   << ',' << pod.ended << ',' << pod.position << ',' << memory.PrivateUsage << ','
                   << memory.PeakWorkingSetSize << '\n';
        }
        output.close();
    }

    std::array<Pod, k_duration> m_pods{};
    CueScriptSceneRequest m_warmup{};
    std::uint64_t m_begin = 0;
    std::uint64_t m_ready = 0;
    std::uint64_t m_first = 0;
    std::uint64_t m_last = 0;
    std::uint32_t m_seed = k_seed;
    unsigned m_interval = 0;
    unsigned m_count = 0;
    unsigned m_front = 0;
    bool m_pooled = false;
};
} // namespace probe
