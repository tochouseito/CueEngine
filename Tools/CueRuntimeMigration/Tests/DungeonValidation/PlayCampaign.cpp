#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Foundation/Uuid.h>
#include <Scene/Scene.h>
#include <ScriptPlay/PlayClient.h>

#include "../../../../Engine/Tests/Support/DebugConnection.h"
#include <psapi.h>

namespace
{
using cue::GameKey;
using cue::GameMouseButton;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr auto k_hero = "d802cfa4-355e-48ac-bf75-49d37b796557";
constexpr auto k_door = "6822f07e-89a8-46eb-959e-6f7478387147";

/// @brief テスト本体の異常は、失敗した条件とともに最上位へ返す
void require(bool a_test, std::string_view a_message)
{
    if (!a_test)
    {
        throw std::runtime_error(std::string(a_message));
    }
}

/// @brief Engine の失敗時は元の診断を残す
template <class T> auto need(cue::Result<T> a_result)
{
    if (!a_result.has_value())
    {
        throw std::runtime_error(a_result.try_error()->operation);
    }
    if constexpr (!std::is_void_v<T>)
    {
        return a_result.take_value();
    }
}

/// @brief 保存データの末尾改行も含めて比較する
std::string read(const fs::path &a_file)
{
    std::ifstream file(a_file, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/// @brief 生成 DLL を PlayHost 子で動かす。操作には Editor と同じ入力経路だけを使う
class Session final
{
  public:
    /// @brief Debug Play は起動した子にだけ接続し、接続確認後にゲームを開始する
    Session(const std::string &a_project, const std::string &a_editor, const std::string &a_id,
            const std::string &a_config, bool a_debug)
    {
        const auto config = a_config == "Debug"         ? cue::ScriptConfiguration::Debug
                            : a_config == "Development" ? cue::ScriptConfiguration::Development
                                                        : cue::ScriptConfiguration::Release;
        const auto content = a_project + "/Assets/Content";
        auto scene = need(cue::Scene::parse(read(fs::path(content) / "Scenes/DungeonTitle.cuescene")));
        m_client = need(cue::PlayClient::create(
            {need(cue::Path::create(a_editor + "/CuePlayHost.exe")),
             need(cue::Path::create(a_project + "/Build/Windows/x64/" + a_config + "/Runtime/CueGame_Dungeon.dll")),
             true, 0, true, config, need(cue::Path::create(content)), a_id}));
        if (a_debug)
        {
            need(m_client->start_debug(scene));
            wait([&] { return m_client->state() == cue::PlayState::WaitingForDebugger; }, "debug wait", false);
            require(m_debugger.attach(m_client->process_id()), "debug attach");
            m_attached = true;
            wait([&] { return m_client->is_debugger_attached(); }, "debug connection", false);
            need(m_client->continue_debug());
        }
        else
        {
            need(m_client->start(scene));
        }
        wait_text("新しく始める");
        m_start = std::chrono::steady_clock::now();
        m_firstTick = snapshot().tick;
    }

    /// @brief 終了操作の前に子プロセスの測定値を記録する
    void stop()
    {
        if (snapshot().tick == m_firstTick)
        {
            ticks(1);
        }
        // 計測には IPC、待機、ポーリングを含む。Script 単体の CPU 時間ではない
        const auto ticks = snapshot().tick - m_firstTick;
        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start);
        const auto process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, m_client->process_id());
        require(process != nullptr, "observe PlayHost");
        PROCESS_MEMORY_COUNTERS counters{};
        const auto measured = GetProcessMemoryInfo(process, &counters, sizeof(counters));
        CloseHandle(process);
        require(measured && ticks > 0, "PlayHost measurement");
        std::cout << "METRIC ticks=" << ticks << " elapsedMs=" << elapsed.count()
                  << " wallMsPerTick=" << elapsed.count() / static_cast<double>(ticks)
                  << " peakWorkingSetBytes=" << counters.PeakWorkingSetSize << std::endl;
        dump();
        require(!m_client->dropped_logs(), "dropped logs");
        need(m_client->stop());
        const auto end = std::chrono::steady_clock::now() + 6s;
        while (m_client->state() != cue::PlayState::Stopped && std::chrono::steady_clock::now() < end)
        {
            poll();
        }
        require(m_client->state() == cue::PlayState::Stopped, "clean PlayHost shutdown");
    }

    /// @brief 押下と解放を別の更新で送る
    void tap(GameKey a_key)
    {
        key(a_key, cue::k_inputPressed | cue::k_inputDown);
        ticks(4);
        key(a_key, cue::k_inputReleased);
        ticks(4);
    }

    /// @brief UI の正規化座標をゲームビューへ送る
    void click(float a_x, float a_y)
    {
        cue::GameInputFrame input;
        input.isCaptured = true;
        input.hasPointer = input.hasPointerPress = true;
        input.pointerX = input.pointerPressX = a_x;
        input.pointerY = input.pointerPressY = a_y;
        input.buttons[0] = cue::k_inputPressed | cue::k_inputReleased;
        need(m_client->submit_input(input));
        ticks(8);
    }

    /// @brief 更新番号が指定数だけ進むまで待つ
    void ticks(std::uint64_t a_count)
    {
        const auto end = snapshot().tick + a_count;
        wait([&] { return snapshot().tick >= end; }, "PlayHost simulation ticks");
    }

    /// @brief 描画結果の座標に達するまで移動入力を継続する
    void move(GameKey a_key, int a_axis, float a_target, bool a_less)
    {
        key(a_key, cue::k_inputPressed | cue::k_inputDown);
        wait([&] { return a_less ? position(a_axis) <= a_target : position(a_axis) >= a_target; },
             "walk to coordinate " + std::to_string(a_target));
        key(a_key, cue::k_inputReleased);
        ticks(4);
    }

    /// @brief 壁に引っかからないよう入口の中心へ寄せる
    void align_gate()
    {
        for (int i = 0; i < 6; ++i)
        {
            const float x = position(0);
            std::cout << "ALIGN " << x << std::endl;
            if (std::abs(x - 1.0f) <= 0.12f)
            {
                return;
            }
            const auto dir = x < 1.0f ? GameKey::D : GameKey::A;
            hold(dir, static_cast<unsigned>((std::min)(5.0f, std::abs(x - 1.0f) * 16.f)));
        }
        require(std::abs(position(0) - 1.0f) < 0.2f, "entrance position timed out");
    }
    /// @brief 指定した更新数の間だけ方向キーを保持する
    void hold(GameKey a_key, std::uint64_t a_ticks)
    {
        key(a_key, cue::k_inputPressed | cue::k_inputDown);
        ticks(a_ticks);
        key(a_key, cue::k_inputReleased);
        ticks(4);
    }

    /// @brief プレイヤーの攻撃ボタンを一度押す
    void tap_mouse(GameMouseButton a_button)
    {
        mouse(a_button, cue::k_inputPressed | cue::k_inputDown);
        ticks(4);
        mouse(a_button, cue::k_inputReleased);
        ticks(4);
    }

    /// @brief 防御中の表示と被ダメージの軽減を確認する
    void expect_guard()
    {
        mouse(GameMouseButton::Right, cue::k_inputPressed | cue::k_inputDown);
        wait_text("防御中");
        wait_text("防御で受けるダメージを軽減した。");
        mouse(GameMouseButton::Right, cue::k_inputReleased);
        ticks(4);
        wait_text("防御 [右ボタン長押し]");
    }

    /// @brief 画面へ提出されたテキストを調べる
    bool contains(std::string_view a_text)
    {
        return std::ranges::any_of(snapshot().render.gameUi,
                                   [&](const auto &a_item) { return a_item.text.find(a_text) != std::string::npos; });
    }

    /// @brief 目印の表示を次の操作の条件にする
    void wait_text(std::string_view a_text)
    {
        wait([&] { return contains(a_text); }, std::string(a_text));
        std::cout << "UI " << a_text << std::endl;
    }

    /// @brief 描画座標から移動結果を観測する
    float position(int a_axis)
    {
        for (const auto &object : snapshot().render.objects)
        {
            if (object.meshId == k_hero)
            {
                return object.world.values[3][static_cast<std::size_t>(a_axis)];
            }
        }
        throw std::runtime_error("Test could not see the player model");
    }

    /// @brief 扉の描画数で施錠状態を調べる
    int door_count()
    {
        return static_cast<int>(std::ranges::count(snapshot().render.objects, k_door, &cue::RenderObjectData::meshId));
    }

  private:
    /// @brief 最新の確定済み描画データだけを借用する
    const cue::PlayViewSnapshot &snapshot()
    {
        const auto *snapshot = m_client->view_snapshot();
        if (!snapshot)
        {
            throw std::runtime_error("View not ready");
        }
        return *snapshot;
    }

    /// @brief 対象のキーだけを送信する
    void key(GameKey a_key, std::uint8_t a_flags)
    {
        cue::GameInputFrame input;
        input.isCaptured = true;
        input.keys[static_cast<std::size_t>(a_key)] = a_flags;
        need(m_client->submit_input(input));
    }

    /// @brief 画面中央の攻撃用マウス入力を送信する
    void mouse(GameMouseButton a_button, std::uint8_t a_flags)
    {
        cue::GameInputFrame input;
        input.isCaptured = true;
        input.hasPointer = true;
        input.pointerX = input.pointerPressX = 0.5f;
        input.pointerY = input.pointerPressY = 0.72f;
        input.hasPointerPress = a_button == GameMouseButton::Left && (a_flags & cue::k_inputPressed);
        input.buttons[static_cast<std::size_t>(a_button)] = a_flags;
        need(m_client->submit_input(input));
    }

    /// @brief ゲームの進行ログを記録する
    void dump()
    {
        for (const auto &line : m_client->log_history())
        {
            std::cout << "LOG " << line << std::endl;
        }
    }
    /// @brief 子の IPC と接続中のデバッガを進める
    void poll()
    {
        require(!m_attached || m_debugger.pump(), "debug events");
        need(m_client->poll());
        if (m_client->state() == cue::PlayState::Failed)
        {
            dump();
            throw std::runtime_error(std::string(m_client->error()));
        }
        std::this_thread::sleep_for(1ms);
    }

    /// @brief 条件の成立を待ち、失敗時は画面とログを残す
    template <class Predicate> void wait(Predicate a_test, std::string_view a_reason, bool a_needsView = true)
    {
        const auto end = std::chrono::steady_clock::now() + 9s;
        while (std::chrono::steady_clock::now() < end)
        {
            poll();
            if ((!a_needsView || m_client->view_snapshot()) && a_test())
            {
                return;
            }
        }
        if (const auto *view = m_client->view_snapshot())
        {
            for (const auto &item : view->render.gameUi)
            {
                std::cout << item.text << " // ";
            }
            for (const auto &item : view->render.objects)
            {
                if (item.meshId == k_hero)
                    std::cout << "PLAYER x=" << item.world.values[3][0] << " z=" << item.world.values[3][2];
            }
            std::cout << std::endl;
        }
        dump();
        throw std::runtime_error("Timeout: " + std::string(a_reason));
    }

    std::unique_ptr<cue::PlayClient> m_client;
    cue::tests::DebugConnection m_debugger;
    bool m_attached = false;
    std::chrono::steady_clock::time_point m_start;
    std::uint64_t m_firstTick = 0;
};

/// @brief 強攻撃と通常攻撃を、それぞれの待ち時間を挟んで送る
void attacks(Session &a_session, int a_count)
{
    a_session.tap_mouse(GameMouseButton::Middle);
    a_session.wait_text("強攻撃 回復中");
    a_session.ticks(36);
    for (int i = 0; i < a_count; ++i)
    {
        a_session.tap_mouse(GameMouseButton::Left);
        a_session.ticks(16);
    }
}

} // namespace

/// @brief セーブの出力先は呼び出し側で発行した新規プロジェクトに限定する
int main(int a_count, char **a_args)
{
    try
    {
        require(a_count == 9, "profile project editor projectId config mode save scenario");
        const fs::path profile(a_args[1]);
        const std::string projectId(a_args[4]);
        const std::string config(a_args[5]);
        const std::string mode(a_args[6]);
        const fs::path save(a_args[7]);
        const std::string scenario(a_args[8]);
        require(profile.is_absolute() && !fs::exists(profile) && fs::create_directory(profile), "fresh profile");
        require(cue::is_valid_uuid_text(projectId) && projectId != "dc3f555c-2308-4fc3-a723-818f18442965",
                "isolated project ID");
        require(config == "Debug" || config == "Development" || config == "Release", "game configuration");
        require(mode == "debug" || mode == "play", "play mode");
        require(_wputenv_s(L"LOCALAPPDATA", profile.c_str()) == 0 && _wputenv_s(L"DUNGEON_EXHIBITION", L"0") == 0,
                "isolated legacy profile");
        {
            Session s(a_args[2], a_args[3], projectId, config, mode == "debug");
            if (scenario != "campaign")
            {
                if (scenario == "invalid")
                {
                    s.wait_text("セーブデータを読み込めません");
                    require(!s.contains("続きから [C]"), "invalid progress must not resume");
                }
                else
                {
                    require(scenario == "resume" || scenario == "legacy", "scenario");
                    if (scenario == "resume")
                    {
                        s.tap(GameKey::Tab);
                        s.wait_text("音楽 42%");
                        s.click(0.70f, 0.315f);
                        s.wait_text("音楽 32%");
                        require(read(save.parent_path() / "1.cuesave") == "75 32 60\n", "audio preference update");
                        s.tap(GameKey::Escape);
                    }
                    s.wait_text("続きから [C]");
                    s.tap(GameKey::C);
                    s.wait_text(scenario == "legacy" ? "脇部屋で鍵を探そう。" : "下層の回廊を守る番人2体");
                    s.tap(GameKey::Enter);
                    s.wait_text(scenario == "legacy" ? "所持金 25 金貨" : "所持金 6 金貨");
                }
                s.stop();
                std::cout << "PASS " << scenario << std::endl;
                return 0;
            }
            s.tap(GameKey::Tab);
            s.wait_text("音量設定");
            s.wait_text("音楽");
            s.wait_text("効果音");
            require(!s.contains("English"), "language selector absent");
            s.tap(GameKey::Escape);
            s.wait_text("新しく始める");
            s.tap(GameKey::Enter);
            s.wait_text("剣士 [Enter]");
            s.wait_text("攻撃 [左クリック]");
            s.wait_text("防御 [右ボタン長押し]");
            s.wait_text("強攻撃 [ホイール押し込み]");
            s.tap(GameKey::Enter);
            s.wait_text("体力 30/30");
            s.wait_text("1/3 店を開く");
            s.tap(GameKey::E);
            s.wait_text("拠点の店");
            s.wait_text("短剣");
            s.wait_text("回復薬");
            s.click(0.79f, 0.38f);
            s.wait_text("所持品 [I] を開いて短剣を装備");
            s.click(0.79f, 0.45f);
            s.wait_text("所持品 [I] を開いて短剣を装備");
            s.tap(GameKey::I);
            s.click(0.79f, 0.38f);
            s.wait_text("装備中");
            s.wait_text("経験値");
            s.tap(GameKey::I);
            s.wait_text("3/3 探索へ");
            s.move(GameKey::W, 2, -0.12f, true);
            attacks(s, 3);
            s.wait_text("拠点に帰る");
            s.align_gate();
            s.hold(GameKey::S, 177);
            s.wait_text("攻略を保存し、次の保管庫を解放しました。");
            {
                const auto progress = read(save);
                require(progress.starts_with("2 1 6 1 1 1 ") && progress.find(" vanguard bronze ") != std::string::npos,
                        "Bronze checkpoint holds loadout");
                std::cout << "CHECKPOINT " << progress;
                std::ofstream(profile / "bronze.txt", std::ios::binary) << progress;
            }
            s.tap(GameKey::Enter);
            s.wait_text("下層の回廊を守る番人2体");
            s.tap(GameKey::Enter);
            s.wait_text("所持金 6 金貨");
            s.move(GameKey::W, 2, -2.42f, true);
            attacks(s, 6);
            s.move(GameKey::D, 0, 1.77f, false);
            s.move(GameKey::W, 2, -3.75f, true);
            s.wait_text("拠点に帰る");
            s.move(GameKey::A, 0, 1.03f, true);
            s.align_gate();
            s.hold(GameKey::S, 177);
            s.wait_text("攻略を保存し、次の保管庫を解放しました。");
            const auto progress = read(save);
            require(progress.starts_with("2 2 14 1 1 1 ") && progress.find(" vanguard lower ") != std::string::npos,
                    "Lower checkpoint holds loadout and XP");
            std::cout << "CHECKPOINT " << progress;
            std::ofstream(profile / "lower.txt", std::ios::binary) << progress;
            s.tap(GameKey::Enter);
            s.wait_text("脇部屋で鍵を探そう。");
            s.tap(GameKey::Enter);
            s.wait_text("所持金 14 金貨");
            const int initialDoors = s.door_count();
            s.hold(GameKey::W, 133);
            const float gateZ = s.position(2);
            require(initialDoors == 2 && gateZ > -0.75f && gateZ < -0.45f && s.door_count() == 2,
                    "gate blocks movement");
            s.move(GameKey::S, 2, 1.19f, false);
            s.move(GameKey::A, 0, -0.31f, true);
            s.wait_text("床の罠でダメージを受けた。");
            s.tap(GameKey::Escape);
            s.wait_text("ポーズ");
            const float pausedX = s.position(0);
            const float pausedZ = s.position(2);
            s.hold(GameKey::W, 45);
            require(std::abs(s.position(0) - pausedX) < 0.001f && std::abs(s.position(2) - pausedZ) < 0.001f,
                    "paused simulation prevents movement");
            s.tap(GameKey::Escape);
            s.wait_text("保管庫の鍵を探す");
            s.move(GameKey::A, 0, -2.08f, true);
            s.wait_text("封印扉を開く");
            s.move(GameKey::D, 0, 1.0f, false);
            s.align_gate();
            s.move(GameKey::W, 2, -3.75f, true);
            require(s.door_count() == 1, "unlocked gate removes collider and mesh");
            s.expect_guard();
            attacks(s, 6);
            s.wait_text("拠点に帰る");
            s.align_gate();
            s.hold(GameKey::S, 177);
            s.wait_text("キャンペーン踏破");
            const auto final = read(save);
            require(final.starts_with("2 3 29 1 1 1 ") && final.ends_with(" vanguard citadel -\n"), "final checkpoint");
            std::cout << "CHECKPOINT " << final;
            s.tap(GameKey::Enter);
            s.wait_text("拠点に平穏が戻った。");
            s.tap(GameKey::Escape);
            s.wait_text("新しく始める");
            s.wait_text("キャンペーン踏破済み");
            require(!s.contains("続きから [C]"), "continue should be hidden");
            std::ofstream(profile / "citadel.txt", std::ios::binary) << final;
            s.stop();
            std::cout << "PASS uninterrupted play" << std::endl;
        }
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
