#include <Script/ModuleEntry.h>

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

    double speed = 0;
    Mode mode = Mode::Idle;
    cue::ScriptObjectRef target;
    cue::ModelRef mesh;
    double transient = -1;

    /// @brief Play 内でのみ実行し、省略された非保存値と上書き済みの設定を同時に確認する
    void start() override
    {
        if (speed != 25 || mode != Mode::Walk || target.id != "9a00d731-7759-424c-9ade-fd086d624551" ||
            mesh.id != cue::k_cubeMeshId || transient != 37)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "ReflectionProbe.binding"};
        }
        report(0, "ReflectionProbe.ready");
    }

    /// @brief 設定は開始時に検証し、停止要求が届くまでそのまま保持する
    void update() override
    {
    }
};
} // namespace

CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<ReflectionProbe>(
    "test.ReflectionProbe", "Reflection Probe", 2,
    {cue::bind_script_property("speed", "Speed", &ReflectionProbe::speed, 10.0),
     cue::bind_script_enum("mode", "Mode", &ReflectionProbe::mode, ReflectionProbe::Mode::Idle,
                           {{"idle", "Idle", ReflectionProbe::Mode::Idle},
                            {"walk", "Walk", ReflectionProbe::Mode::Walk}}),
     cue::bind_script_property("target", "Target", &ReflectionProbe::target, cue::ScriptObjectRef{}),
     cue::bind_script_property("mesh", "Model", &ReflectionProbe::mesh, cue::ModelRef{}),
     cue::bind_script_property("scratch", "Scratch", &ReflectionProbe::transient, 37.0, nullptr, {false, false})}))
