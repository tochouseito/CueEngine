#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

#include <Script/ModuleEntry.h>

/// @brief Dungeon の既存ソースまたは C# の出力から同じ登録名を受け取る
cue::ScriptRegistration CueScriptRegister_DungeonCamera();
/// @brief カメラと同じモジュールで移動を登録する
cue::ScriptRegistration CueScriptRegister_PlayerMovement();
/// @brief 拾得範囲の設定、通知、表示を比較する
cue::ScriptRegistration CueScriptRegister_PickupTrigger();

CUE_DEFINE_SCRIPT_MODULE(CueScriptRegister_DungeonCamera(), CueScriptRegister_PlayerMovement(),
                         CueScriptRegister_PickupTrigger())

namespace
{
/// @brief ゲームの C ABI に入力を流し、実行中に要求した移動・カメラ・接触通知を記録する
struct Probe final
{
    CueScriptInputAction input{};
    CueScriptTransformChange change{};
    CueScriptEntity camera{};
    int changes = 0;
    int reports = 0;
    int entries = 0;
    int exits = 0;
    bool hasPlayer = true;
    std::string label;
    float labelY = 0;

    /// @brief 必須のコールバックを満たし、利用しない機能の呼び出しは失敗としてテストへ返す
    [[nodiscard]] CueScriptEngineApi api()
    {
        CueScriptEngineApi engine{};
        engine.abiVersion = CUE_SCRIPT_ABI_VERSION;
        engine.structSize = sizeof(engine);
        engine.context = this;
        engine.is_alive = [](void *, CueScriptEntity, std::uint32_t *a_live)
        {
            *a_live = 1;
            return CueScriptStatus{};
        };
        engine.get_transform = [](void *, CueScriptEntity, CueScriptTransform *) { return CueScriptStatus{1}; };
        engine.set_transform = [](void *, CueScriptEntity, const CueScriptTransform *) { return CueScriptStatus{1}; };
        engine.find_by_name = [](void *, CueScriptSceneInstance, CueScriptString, CueScriptEntity *)
        { return CueScriptStatus{1}; };
        engine.get_camera = [](void *, CueScriptEntity, CueScriptCamera *) { return CueScriptStatus{1}; };
        engine.get_mesh_renderer = [](void *, CueScriptEntity, CueScriptMeshRenderer *) { return CueScriptStatus{1}; };
        engine.find_script = [](void *, CueScriptEntity, CueScriptString, CueScriptString, CueScriptInstance *)
        { return CueScriptStatus{1}; };
        engine.get_scene_instance = [](void *, CueScriptEntity a_entity, CueScriptSceneInstance *a_instance)
        {
            *a_instance = {a_entity.world, 1, 12};
            return CueScriptStatus{};
        };
        engine.find_by_id =
            [](void *a_context, CueScriptSceneInstance a_instance, CueScriptString a_id, CueScriptEntity *a_result)
        {
            if (a_instance.index != 1 || a_instance.generation != 12 || !static_cast<Probe *>(a_context)->hasPlayer ||
                std::string_view(a_id.data, a_id.size) != "189e1c96-35b4-4a7c-9b18-eca8ec72f98b")
            {
                return CueScriptStatus{1};
            }
            *a_result = {a_instance.world, 5, 2};
            return CueScriptStatus{};
        };
        engine.game_ui = [](void *a_context, const CueScriptUiWidget *a_widget, std::uint32_t *a_activated)
        {
            if (a_widget->kind != CUE_SCRIPT_UI_LABEL)
            {
                return CueScriptStatus{1};
            }
            auto &probe = *static_cast<Probe *>(a_context);
            probe.label.assign(a_widget->text.data, a_widget->text.size);
            probe.labelY = a_widget->y;
            *a_activated = 0;
            return CueScriptStatus{};
        };
        engine.set_main_camera = [](void *a_context, CueScriptEntity a_entity)
        {
            static_cast<Probe *>(a_context)->camera = a_entity;
            return CueScriptStatus{};
        };
        engine.read_input_action = [](void *a_context, CueScriptString a_key, CueScriptInputAction *a_result)
        {
            if (std::string_view(a_key.data, a_key.size) != "Move")
            {
                return CueScriptStatus{1};
            }
            *a_result = static_cast<Probe *>(a_context)->input;
            return CueScriptStatus{};
        };
        engine.change_transform = [](void *a_context, CueScriptEntity, const CueScriptTransformChange *a_change)
        {
            auto &probe = *static_cast<Probe *>(a_context);
            probe.change = *a_change;
            ++probe.changes;
            return CueScriptStatus{};
        };
        engine.report = [](void *a_context, std::uint32_t a_level, CueScriptString a_text)
        {
            auto &probe = *static_cast<Probe *>(a_context);
            const std::string_view message(a_text.data, a_text.size);
            if (a_level != 0)
            {
                return CueScriptStatus{1};
            }
            if (message == "Player contacted a solid collider")
            {
                ++probe.reports;
            }
            else if (message == "Entrance trigger entered")
            {
                ++probe.entries;
            }
            else if (message == "Entrance trigger exited")
            {
                ++probe.exits;
            }
            else
            {
                return CueScriptStatus{1};
            }
            return CueScriptStatus{};
        };
        return engine;
    }
};

/// @brief 1 Tick を 0.5 秒に固定し、停止・微入力・全速・斜めの各変位を照合する
[[nodiscard]] bool check_movement(Probe &a_probe, const CueScriptEngineApi &a_engine,
                                  const CueScriptModuleApi &a_module, CueScriptInstance a_player,
                                  CueScriptEntity a_entity)
{
    struct Case
    {
        float x, y, expectedX, expectedZ;
    };
    constexpr Case cases[] = {
        {0, 0, 0, 0}, {0.25f, 0, 0.375f, 0}, {0, 1, 0, -1.5f}, {-1, -1, -1.06066017f, 1.06066017f}};
    std::uint64_t tick = 1;
    for (const auto &entry : cases)
    {
        a_probe.input = {entry.x, entry.y, 0};
        a_probe.changes = 0;
        const auto status = a_module.update(a_module.context, a_player, &a_engine, a_entity, {500000000, tick++});
        if (status.code != 0 || a_probe.changes != (entry.x == 0 && entry.y == 0 ? 0 : 1))
        {
            return false;
        }
        const auto &change = a_probe.change;
        if (a_probe.changes != 0 &&
            (change.operation != CUE_SCRIPT_TRANSFORM_TRANSLATE || change.field != CUE_SCRIPT_TRANSFORM_POSITION ||
             std::abs(change.value[0] - entry.expectedX) > 1e-6f || change.value[1] != 0 ||
             std::abs(change.value[2] - entry.expectedZ) > 1e-6f))
        {
            return false;
        }
    }
    return true;
}

/// @brief 参照の世代、列挙型、再有効化、相手の消失、退出後の表示期間を検証する
[[nodiscard]] int check_trigger(Probe &a_probe, const CueScriptEngineApi &a_engine, const CueScriptModuleApi &a_module,
                                CueScriptEntity a_player)
{
    const CueScriptEntity zone{a_player.world, 6, 1};
    const CueScriptPropertyData player{{"189e1c96-35b4-4a7c-9b18-eca8ec72f98b", 36}, {}};
    const CueScriptPropertyData area{{"entrance", 8}, {}};
    const auto objectType = static_cast<std::uint32_t>(cue::ScriptPropertyKind::Object);
    const auto enumType = static_cast<std::uint32_t>(cue::ScriptPropertyKind::Enum);
    auto *context = a_module.context;
    CueScriptInstance token{};
    if (a_module.create(context, 2, &token).code ||
        a_module.set_extended_property(context, token, {"player", 6}, objectType, &player).code ||
        a_module.set_extended_property(context, token, {"area", 4}, enumType, &area).code ||
        a_module.start(context, token, &a_engine, zone).code || a_module.enable(context, token, &a_engine, zone).code)
    {
        return __LINE__;
    }
    std::uint64_t tick = 1;
    const auto collide = [&](CueScriptEntity a_other, std::uint32_t a_phase)
    { return a_module.collision(context, token, &a_engine, zone, {500000000, tick}, {a_other, a_phase, 1}).code; };
    const auto update = [&]()
    {
        a_probe.label.clear();
        return a_module.update(context, token, &a_engine, zone, {500000000, tick++}).code;
    };
    auto stale = a_player;
    ++stale.generation;
    if (collide(stale, CUE_SCRIPT_COLLISION_ENTER) || update() || !a_probe.label.empty() ||
        collide(a_player, CUE_SCRIPT_COLLISION_ENTER) || collide(a_player, CUE_SCRIPT_COLLISION_STAY) || update() ||
        a_probe.entries != 1 || a_probe.label != "入口の範囲に入った" || a_probe.labelY != 0.12f)
    {
        return __LINE__;
    }
    if (a_module.disable(context, token, &a_engine, zone).code ||
        a_module.enable(context, token, &a_engine, zone).code || update() || !a_probe.label.empty() ||
        collide(a_player, CUE_SCRIPT_COLLISION_STAY) || a_probe.entries != 2 ||
        collide(a_player, CUE_SCRIPT_COLLISION_EXIT) || a_probe.exits != 1)
    {
        return __LINE__;
    }
    for (int index = 0; index < 3; ++index)
    {
        if (update() || a_probe.label != "入口の範囲から出た")
        {
            return __LINE__;
        }
    }
    if (update() || !a_probe.label.empty() || collide(a_player, CUE_SCRIPT_COLLISION_ENTER))
    {
        return __LINE__;
    }
    a_probe.hasPlayer = false;
    if (update() || a_probe.exits != 2 || a_probe.label != "入口の範囲から出た" ||
        a_module.disable(context, token, &a_engine, zone).code || a_module.stop(context, token, &a_engine, zone).code ||
        a_module.destroy(context, token).code)
    {
        return __LINE__;
    }
    return 0;
}
} // namespace

/// @brief 元の C++ 版と C# 移植版に同じライフサイクルと入力を与える
int main()
{
    Probe probe;
    const auto engine = probe.api();
    CueScriptModuleApi module{};
    if (CueScriptGetModule(CUE_SCRIPT_ABI_VERSION, &module).code != 0)
    {
        return __LINE__;
    }
    const CueScriptEntity camera{7, 4, 3};
    const CueScriptEntity player{7, 5, 2};
    CueScriptInstance cameraToken{}, playerToken{};
    auto *context = module.context;
    if (module.create(context, 0, &cameraToken).code || module.create(context, 1, &playerToken).code ||
        module.start(context, cameraToken, &engine, camera).code ||
        module.start(context, playerToken, &engine, player).code ||
        module.enable(context, cameraToken, &engine, camera).code ||
        module.enable(context, playerToken, &engine, player).code ||
        module.update(context, cameraToken, &engine, camera, {500000000, 1}).code ||
        probe.camera.index != camera.index || probe.camera.generation != camera.generation ||
        probe.camera.world != camera.world || !check_movement(probe, engine, module, playerToken, player))
    {
        return __LINE__;
    }

    // Trigger では通知せず、実体の壁には一回だけ通知する
    if (module.collision(context, playerToken, &engine, player, {500000000, 5}, {camera, CUE_SCRIPT_COLLISION_ENTER, 1})
            .code ||
        probe.reports != 0 ||
        module.collision(context, playerToken, &engine, player, {500000000, 6}, {camera, CUE_SCRIPT_COLLISION_ENTER, 0})
            .code ||
        probe.reports != 1)
    {
        return __LINE__;
    }
    if (module.disable(context, playerToken, &engine, player).code ||
        module.disable(context, cameraToken, &engine, camera).code ||
        module.stop(context, playerToken, &engine, player).code ||
        module.stop(context, cameraToken, &engine, camera).code || module.destroy(context, playerToken).code ||
        module.destroy(context, cameraToken).code)
    {
        return __LINE__;
    }
    return check_trigger(probe, engine, module, player);
}
