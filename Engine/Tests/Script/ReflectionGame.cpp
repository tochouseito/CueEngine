#include <Script/ModuleEntry.h>
#include <Script/ScriptEvent.h>

#include <cstdint>

#include <Foundation/BuiltinAssetId.h>

namespace
{
/// @brief 表示名や Enum の数値が保存 ID と違っても、実際の設定を受信したことを子から報告する
class ReflectionProbe final : public cue::Behaviour
{
  public:
    enum class Mode
    {
        Idle = 7,
        Walk = 17
    };

    std::int32_t speed = 0;
    Mode mode = Mode::Idle;
    cue::ScriptObjectRef target;
    cue::ModelRef mesh;
    double transient = -1;

    /// @brief Play 内でのみ実行し、省略された非保存値と上書き済みの設定を同時に確認する
    void start() override
    {
        if (speed == 29)
        {
            // 候補の初期化中に書き込みを試み、次の正常交換で旧 World の位置が残ったことも確認する
            transform.translate(100.0f);
            return;
        }
        if (transform.get().position.x != 1.0f || (speed != 25 && speed != 26) || mode != Mode::Walk ||
            target.id != "9a00d731-7759-424c-9ade-fd086d624551" ||
            mesh.id != cue::k_cubeMeshId || transient != 37)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "ReflectionProbe.binding"};
        }
        m_reloaded = speed == 26;
        if (m_reloaded)
            speed = 10;
        else
            report(0, "ReflectionProbe.ready");
        transient = 99;
    }

    /// @brief 旧 DLL の通知先が消えた後も、現世代の実体で購読を一度だけ作り直す
    void on_enable() override
    {
        m_event.subscribe(*this, &ReflectionProbe::receive);
    }

    /// @brief Script が直接変更した保存項目も再読込の対象に含める
    void update() override
    {
        if (m_sent)
            return;
        m_sent = true;
        if (!m_reloaded)
            speed = 26;
        m_event.publish(speed);
    }

  private:
    /// @brief 再購読の確認に初期化の完了後だけ発生する通知を使う
    void receive(int a_speed)
    {
        if (a_speed != 26 || transient != 99)
            throw cue::Error{cue::ErrorCategory::InvalidState, "ReflectionProbe.reload_state"};
        report(0, m_reloaded ? "ReflectionProbe.restored" : "ReflectionProbe.edited");
    }
    cue::ScriptEvent<int> m_event;
    bool m_reloaded = false;
    bool m_sent = false;
};
/// @brief 表示情報と整数制約の DLL 境界、Play 通信の往復も確認する
cue::ScriptRegistration registration()
{
    auto result = cue::make_script_registration<ReflectionProbe>(
        "test.ReflectionProbe", "Reflection Probe", 2,
        {cue::bind_script_property("speed", "Speed", &ReflectionProbe::speed, 10),
         cue::bind_script_enum(
             "mode", "Mode", &ReflectionProbe::mode, ReflectionProbe::Mode::Idle,
             {{"idle", "Idle", ReflectionProbe::Mode::Idle}, {"walk", "Walk", ReflectionProbe::Mode::Walk}}),
         cue::bind_script_property("target", "Target", &ReflectionProbe::target, cue::ScriptObjectRef{}),
         cue::bind_script_property("mesh", "Model", &ReflectionProbe::mesh, cue::ModelRef{}),
         cue::bind_script_property("scratch", "Scratch", &ReflectionProbe::transient, 37.0, nullptr, {false, false})});
    result.descriptor.properties[0].range = {0, 30, true};
    result.descriptor.properties[0].presentation = {"Motion", "Degrees per second", "velocity"};
    result.descriptor.properties[4].presentation.isHidden = true;
    return result;
}
} // namespace

CUE_DEFINE_SCRIPT_MODULE(registration())
