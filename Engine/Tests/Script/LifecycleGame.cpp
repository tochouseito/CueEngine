#include <Script/ModuleEntry.h>

namespace
{
/// @brief DLL と静的登録の両方から、実行された入口を共通の Host 診断経路へ順番に送る
class LifecycleProbe final : public cue::Behaviour
{
  public:
    /// @brief 生成後、初期化に入ったことを記録する
    void awake() override { report(0, "Awake"); }
    /// @brief 初期化済みの Script が一度だけ開始することを記録する
    void start() override { report(0, "Start"); }
    /// @brief 有効化を記録する
    void on_enable() override { report(0, "Enable"); }
    /// @brief 休止と再開を記録する
    void on_application_pause(bool a_paused) override { report(0, a_paused ? "Pause" : "Resume"); }
    /// @brief 入力捕捉の切替を記録する
    void on_application_focus(bool a_focused) override { report(0, a_focused ? "Focus" : "Blur"); }
    /// @brief 固定更新を記録する
    void fixed_update() override { report(0, "Fixed"); }
    /// @brief 通常更新を記録する
    void update() override { report(0, "Update"); }
    /// @brief 物理更新後の後処理を記録する
    void late_update() override { report(0, "Late"); }
    /// @brief 非 Trigger の接触を記録する
    void OnCollisionEnter(const cue::ScriptCollision &) override { report(0, "Collision"); }
    /// @brief Trigger の開始を記録する
    void OnTriggerEnter(const cue::ScriptCollision &) override { report(0, "Enter"); }
    /// @brief Trigger の継続を記録する
    void OnTriggerStay(const cue::ScriptCollision &) override { report(0, "Stay"); }
    /// @brief Trigger の終了を記録する
    void OnTriggerExit(const cue::ScriptCollision &) override { report(0, "Exit"); }
    /// @brief 無効化を記録する
    void on_disable() override { report(0, "Disable"); }
    /// @brief 従来の終了処理を記録する
    [[nodiscard]] cue::Result<void> stop(cue::GameObject &) override
    {
        report(0, "Stop");
        return cue::Result<void>::success();
    }
    /// @brief 最終通知を記録する
    void on_destroy() override { report(0, "Destroy"); }
};
} // namespace

CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<LifecycleProbe>({"test.Lifecycle", "Lifecycle", 1, {}}))
