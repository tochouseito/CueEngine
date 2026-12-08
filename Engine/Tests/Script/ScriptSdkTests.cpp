#include <Script/ModuleEntry.h>
#include <Script/ScriptEvent.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace
{
#define CUE_SCRIPT_CHECK(...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Script SDK check failed at %d: %s\n", __LINE__, #__VA_ARGS__);                       \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

static_assert(std::is_standard_layout_v<CueScriptModuleApi>);
static_assert(std::is_trivially_copyable_v<CueScriptTransform>);

struct Engine final
{
    CueScriptTransform transform{{1, 2, 3}, {0, 0, 0, 1}, {1, 1, 1}};
    std::uint32_t reports = 0;
    bool failTransformRead = false;

    /// @brief Fake World の世代を検証する
    static CueScriptStatus CUE_SCRIPT_CALL alive(void *, CueScriptEntity a_entity, std::uint32_t *a_alive)
    {
        *a_alive = a_entity.world == 11 && a_entity.index == 2 && a_entity.generation == 0x100000001ULL;
        return {};
    }
    /// @brief Engine 側の値だけを複写し、生 Pointer を返さない
    static CueScriptStatus CUE_SCRIPT_CALL get(void *a_context, CueScriptEntity, CueScriptTransform *a_value)
    {
        const auto &engine = *static_cast<Engine *>(a_context);
        if (engine.failTransformRead)
        {
            return {1, "Fixture.transform_missing"};
        }
        *a_value = engine.transform;
        return {};
    }
    /// @brief Script の更新結果を Fake World へ反映する
    static CueScriptStatus CUE_SCRIPT_CALL set(void *a_context, CueScriptEntity, const CueScriptTransform *a_value)
    {
        static_cast<Engine *>(a_context)->transform = *a_value;
        return {};
    }
    /// @brief SceneInstance の違いが検索に渡されることを確認する
    static CueScriptStatus CUE_SCRIPT_CALL find(void *, CueScriptSceneInstance a_instance, CueScriptString,
                                                CueScriptEntity *a_entity)
    {
        *a_entity = {a_instance.world, a_instance.index, a_instance.generation};
        return {};
    }
    /// @brief stop の回数を外部出力なしで数える
    static CueScriptStatus CUE_SCRIPT_CALL report(void *a_context, std::uint32_t, CueScriptString)
    {
        ++static_cast<Engine *>(a_context)->reports;
        return {};
    }
    /// @brief 明示的な context で Fake Engine API を構築する
    CueScriptEngineApi api()
    {
        // 新しい Table の関数を公開し、この Fixture が持たない Component や Script は欠損扱いにする
        return {CUE_SCRIPT_ABI_VERSION, sizeof(CueScriptEngineApi), this, alive, get, set, find, report,
                [](void *, CueScriptEntity, CueScriptCamera *) { return CueScriptStatus{1, "Fixture.camera_missing"}; },
                [](void *, CueScriptEntity, CueScriptMeshRenderer *)
                { return CueScriptStatus{1, "Fixture.mesh_missing"}; },
                [](void *, CueScriptEntity, CueScriptString, CueScriptString, CueScriptInstance *)
                { return CueScriptStatus{1, "Fixture.script_missing"}; },
                [](void *, CueScriptEntity a_entity, CueScriptSceneInstance *a_instance)
                {
                    *a_instance = {a_entity.world, a_entity.index, a_entity.generation};
                    return CueScriptStatus{};
                },
                [](void *, CueScriptEntity, const CueScriptTransformChange *)
                { return CueScriptStatus{1, "Fixture.change_unsupported"}; }};
    }
};

class Move final : public cue::Behaviour
{
  public:
    /// @brief 登録された既定値と差分の両方を受け取る
    cue::Result<void> set_property(std::string_view a_id, const cue::ScriptPropertyValue &a_value) override
    {
        if (a_id != "speed")
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Move.property"});
        m_speed = a_value.number;
        return cue::Result<void>::success();
    }
    /// @brief 大きな世代値と借用値の Transform 往復を確認する
    void start() override
    {
        auto object = self();
        if (const auto *error = object.try_error())
            throw *error;
        auto alive = object.try_value()->is_alive();
        if (!alive.has_value() || !*alive.try_value())
            throw cue::Error{cue::ErrorCategory::InvalidState, "Move.entity"};
    }
    /// @brief 速度と DeltaTime で X を進め、負速度では C++ 例外境界を検証する
    void update() override
    {
        if (m_speed < 0)
            throw std::runtime_error("test update failure");
        // ABI から受け取った更新番号と時間を引数なしの入口から使う
        if (update_tick() != 1)
            throw cue::Error{cue::ErrorCategory::InvalidState, "Move.update.tick"};
        cue::math::floatTransform pose{};
        pose = transform;
        pose.position.x +=
            static_cast<float>(m_speed * std::chrono::duration<double>(delta_time()).count());
        transform.set(pose);
    }
    /// @brief 停止が一度だけ実行されたことを通知する
    cue::Result<void> stop(cue::GameObject &a_self) override
    {
        return a_self.report(0, "stopped");
    }

  private:
    double m_speed = 0;
};

class FailedStart final : public cue::Behaviour
{
  public:
    /// @brief 引数なしでも Transform を参照でき、部分初期化の失敗を例外境界へ伝えることを確認する
    void start() override
    {
        static_cast<void>(transform.get());
        throw cue::Error{cue::ErrorCategory::PlatformFailure, "FailedStart.start"};
    }
    /// @brief 開始に失敗した Instance は更新対象にしない
    void update() override
    {
    }
    /// @brief 開始失敗でも後始末の入口が呼べることを確認する
    cue::Result<void> stop(cue::GameObject &a_self) override
    {
        return a_self.report(0, "partial cleanup");
    }
};

/// @brief void の開始処理が正常復帰しても、暗黙操作の失敗を Module へ伝える
class ImplicitStart final : public cue::Behaviour
{
  public:
    /// @brief Fixture が拒否する操作の失敗を Callback に記録する
    void start() override
    {
        transform.position.x += 1.0f;
    }
    /// @brief 開始に失敗した Instance の更新は Module が拒否する
    void update() override
    {
        throw std::runtime_error("A failed start must not be updated");
    }
};

class MacroProperties final : public cue::Behaviour
{
  public:
    enum class Axis { X, Y };
    float speed = 0.0f;
    bool isRotating = false;
    std::string title;
    cue::math::float2 offset;
    cue::ScriptSceneRef scene;
    Axis axis = Axis::Y;

    /// @brief 保存 ID、既定値、表示名を登録する
    [[nodiscard]] static cue::ScriptRegistration registration();
};

CUE_BEGIN_SCRIPT_PROPERTIES(MacroProperties, "test.macro_properties", "Macro Properties", 2)
    CUE_PROPERTY("speed", speed, 60.0f, "Degrees per second", {-720.0, 720.0});
    CUE_PROPERTY("rotating", isRotating, true, "Rotate");
    CUE_PROPERTY("title", title, "Example");
    CUE_PROPERTY("moveOffset", offset, {1.6f, 1.0f});
    CUE_PROPERTY("nextScene", scene, {});
    CUE_ENUM_PROPERTY("spinAxis", axis, Axis::X, {{"x", "X", Axis::X}, {"y", "Y", Axis::Y}}, "Spin axis");
CUE_END_SCRIPT_PROPERTIES()

/// @brief Macro が ID と型を保ち、範囲の比較が float への丸めより先に行われることを確認する
int test_property_macros()
{
    const auto registration = MacroProperties::registration();
    const auto &type = registration.descriptor;
    CUE_SCRIPT_CHECK(type.typeId == "test.macro_properties" && type.schemaVersion == 2);
    CUE_SCRIPT_CHECK(type.properties.size() == 6 && registration.setters.size() == 6);
    CUE_SCRIPT_CHECK(cue::validate_script_type(type).has_value());
    CUE_SCRIPT_CHECK(type.properties[1].propertyId == "rotating" && type.properties[1].displayName == "Rotate");
    CUE_SCRIPT_CHECK(type.properties[3].propertyId == "moveOffset" && type.properties[3].displayName == "Move Offset");
    CUE_SCRIPT_CHECK(type.properties[5].displayName == "Spin axis" && type.properties[5].options[1].id == "y");

    MacroProperties instance;
    for (std::size_t index = 0; index < type.properties.size(); ++index)
    {
        CUE_SCRIPT_CHECK(registration.setters[index](instance, type.properties[index].default_value()).has_value());
    }
    CUE_SCRIPT_CHECK(instance.speed == 60.0f && instance.isRotating && instance.title == "Example");
    CUE_SCRIPT_CHECK(instance.offset.x == 1.6f && instance.offset.y == 1.0f && instance.scene.id.empty());
    CUE_SCRIPT_CHECK(instance.axis == MacroProperties::Axis::X);
    auto endpoint = type.properties.front().default_value();
    endpoint.number = 720.0;
    CUE_SCRIPT_CHECK(registration.setters.front()(instance, endpoint).has_value() && instance.speed == 720.0f);
    endpoint.number = std::nextafter(720.0, 721.0);
    CUE_SCRIPT_CHECK(!registration.setters.front()(instance, endpoint).has_value() && instance.speed == 720.0f);
    return 0;
}

struct LifecycleCounters final
{
    std::uint32_t started = 0;
    std::uint32_t enabled = 0;
    std::uint32_t disabled = 0;
    std::uint32_t received = 0;
    bool rejectsEnable = false;
    bool rejectsDisable = false;
    bool shouldRepublish = false;
};

LifecycleCounters g_lifecycle;

class LifecycleProbe final : public cue::Behaviour
{
  public:
    /// @brief 従来の Result 購読を開始時に一度だけ登録し、再有効化後にも通知を受け取る
    void start() override
    {
        ++g_lifecycle.started;
        cue::script::require(m_event.subscribe(*this, [](float)
        {
            ++g_lifecycle.received;
            return cue::Result<void>::success();
        }));
    }
    /// @brief Member 関数の登録と有効化中の World へのアクセスを確認する
    void on_enable() override
    {
        if (transform.get().position.x != 1.0f || update_tick() != 0)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Lifecycle.enable_context"};
        }
        ++g_lifecycle.enabled;
        m_event.subscribe(*this, &LifecycleProbe::receive);
        if (g_lifecycle.rejectsEnable)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Lifecycle.enable"};
        }
    }
    /// @brief 無効化時は先に自分への通知を取り除き、失敗しても復活させない
    void on_disable() override
    {
        if (transform.get().position.x != 1.0f || update_tick() != 0)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Lifecycle.disable_context"};
        }
        ++g_lifecycle.disabled;
        cue::script::require(m_event.try_publish(1.0f));
        if (g_lifecycle.rejectsDisable)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Lifecycle.disable"};
        }
    }
    /// @brief 有効化で登録した両方の購読入口に現在の更新から通知する
    void update() override
    {
        m_event.publish(1.0f);
    }

  private:
    /// @brief 購読者の Callback が発行時の更新番号を引き継ぐことを確認する
    void receive(float)
    {
        if (update_tick() == 0)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Lifecycle.event_context"};
        }
        if (g_lifecycle.shouldRepublish)
        {
            m_event.publish(1.0f);
        }
        ++g_lifecycle.received;
    }

    cue::ScriptEvent<float> m_event;
};

/// @brief ABI の有効化・無効化、失敗後の後始末、購読の自動回収を検証する
int test_lifecycle()
{
    auto created =
        cue::ScriptModule::create({cue::make_script_registration<LifecycleProbe>({"test.lifecycle", "Lifecycle", 1, {}})});
    CUE_SCRIPT_CHECK(created.has_value());
    auto module = created.take_value();
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0 && api.enable && api.disable);
    g_lifecycle = {};
    Engine engine;
    const auto engineApi = engine.api();
    const CueScriptEntity entity{11, 2, 0x100000001ULL};
    CueScriptInstance token{};
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &token).code == 0 && token != 0);
    CUE_SCRIPT_CHECK(api.enable(api.context, token, &engineApi, entity).code != 0);
    CUE_SCRIPT_CHECK(api.start(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(g_lifecycle.started == 1 && g_lifecycle.enabled == 0);
    CUE_SCRIPT_CHECK(api.enable(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.enable(api.context, token, &engineApi, entity).code == 0 && g_lifecycle.enabled == 1);
    CUE_SCRIPT_CHECK(api.update(api.context, token, &engineApi, entity, {1, 1}).code == 0 && g_lifecycle.received == 2);
    CUE_SCRIPT_CHECK(api.disable(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.disable(api.context, token, &engineApi, entity).code == 0 && g_lifecycle.disabled == 1);
    CUE_SCRIPT_CHECK(g_lifecycle.received == 2);
    CUE_SCRIPT_CHECK(api.enable(api.context, token, &engineApi, entity).code == 0 && g_lifecycle.enabled == 2);
    CUE_SCRIPT_CHECK(api.update(api.context, token, &engineApi, entity, {1, 2}).code == 0 && g_lifecycle.received == 4);
    g_lifecycle.rejectsDisable = true;
    const auto disable = api.disable(api.context, token, &engineApi, entity);
    CUE_SCRIPT_CHECK(disable.code != 0 && std::string_view(disable.message) == "Lifecycle.disable");
    CUE_SCRIPT_CHECK(api.disable(api.context, token, &engineApi, entity).code == 0 && g_lifecycle.disabled == 2);
    CUE_SCRIPT_CHECK(g_lifecycle.received == 4 && api.enable(api.context, token, &engineApi, entity).code != 0);
    CUE_SCRIPT_CHECK(api.stop(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, token).code == 0);

    g_lifecycle.rejectsEnable = true;
    g_lifecycle.rejectsDisable = false;
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &token).code == 0 && token != 0);
    CUE_SCRIPT_CHECK(api.start(api.context, token, &engineApi, entity).code == 0);
    const auto enable = api.enable(api.context, token, &engineApi, entity);
    CUE_SCRIPT_CHECK(enable.code != 0 && std::string_view(enable.message) == "Lifecycle.enable");
    CUE_SCRIPT_CHECK(api.update(api.context, token, &engineApi, entity, {1, 3}).code != 0);
    CUE_SCRIPT_CHECK(api.disable(api.context, token, &engineApi, entity).code == 0 && g_lifecycle.disabled == 3);
    CUE_SCRIPT_CHECK(g_lifecycle.received == 4);
    CUE_SCRIPT_CHECK(api.stop(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, token).code == 0);

    // void の発行からも再入エラーを ABI 境界へ伝え、失敗した Instance の購読を回収する
    g_lifecycle = {};
    g_lifecycle.shouldRepublish = true;
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &token).code == 0 && token != 0);
    CUE_SCRIPT_CHECK(api.start(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.enable(api.context, token, &engineApi, entity).code == 0);
    const auto recursivePublish = api.update(api.context, token, &engineApi, entity, {1, 4});
    CUE_SCRIPT_CHECK(recursivePublish.code != 0 &&
                     std::string_view(recursivePublish.message) == "ScriptEvent.publish.reentrant");
    CUE_SCRIPT_CHECK(g_lifecycle.received == 1);
    CUE_SCRIPT_CHECK(api.disable(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(g_lifecycle.received == 1);
    CUE_SCRIPT_CHECK(api.stop(api.context, token, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, token).code == 0);
    return 0;
}

/// @brief 型 ID を安定させ、表示名と独立した Property を一つ登録する
cue::ScriptTypeDescriptor move_type()
{
    cue::ScriptTypeDescriptor type;
    type.typeId = "test.move";
    type.displayName = "Move";
    type.properties.push_back({"speed", "Speed", cue::ScriptPropertyKind::Number, 2.5, false});
    return type;
}

/// @brief メンバー登録の数値変換、型付き既定値、編集・保存可否を検証する
int test_property_binding()
{
    struct Configurable final : cue::Behaviour
    {
        enum class Mode { Forward, Reverse };
        float speed = 0;
        bool isEnabled = false;
        std::string title;
        cue::math::float3 target;
        cue::ScriptSceneRef nextScene;
        Mode mode = Mode::Forward;
    };
    auto speed = cue::bind_script_property("speed", "Speed", &Configurable::speed, 90.0f,
                                           [](double a_value) { return a_value <= 36000.0; });
    auto enabled =
        cue::bind_script_property("enabled", "Enabled", &Configurable::isEnabled, true, nullptr, {false, false});
    Configurable instance;
    CUE_SCRIPT_CHECK(speed.setter(instance, speed.descriptor.default_value()).has_value() && instance.speed == 90);
    CUE_SCRIPT_CHECK(
        enabled.setter(instance, enabled.descriptor.default_value()).has_value() && instance.isEnabled);
    CUE_SCRIPT_CHECK(
        !speed.setter(instance, {"speed", cue::ScriptPropertyKind::Number, 36000.0001, false}).has_value() &&
        instance.speed == 90);
    CUE_SCRIPT_CHECK(
        !speed.setter(instance, {"speed", cue::ScriptPropertyKind::Number, -(std::numeric_limits<double>::max)(),
                                 false})
             .has_value() &&
        instance.speed == 90);

    const auto title = cue::bind_script_property("title", "Title", &Configurable::title, "Test title");
    const auto target = cue::bind_script_property("target", "Target", &Configurable::target,
                                                  cue::math::float3{1, 2, 3});
    const auto scene = cue::bind_script_property("nextScene", "Next Scene", &Configurable::nextScene,
        cue::ScriptSceneRef{"3853fa64-df01-4042-904d-000000000020"});
    const auto mode = cue::bind_script_enum("mode", "Mode", &Configurable::mode, Configurable::Mode::Reverse,
        {{"forward", "Forward", Configurable::Mode::Forward}, {"reverse", "Reverse", Configurable::Mode::Reverse}});
    CUE_SCRIPT_CHECK(title.setter(instance, title.descriptor.default_value()).has_value() &&
                     instance.title == "Test title");
    CUE_SCRIPT_CHECK(target.setter(instance, target.descriptor.default_value()).has_value() && instance.target.z == 3);
    CUE_SCRIPT_CHECK(scene.setter(instance, scene.descriptor.default_value()).has_value() &&
                     instance.nextScene.id == "3853fa64-df01-4042-904d-000000000020");
    CUE_SCRIPT_CHECK(mode.setter(instance, mode.descriptor.default_value()).has_value() &&
                     instance.mode == Configurable::Mode::Reverse);
    auto registration = cue::make_script_registration<Configurable>("test.config", "Config", 1,
                                                                     {speed, enabled, title, target, scene, mode});
    cue::ScriptDescriptor assignment{"b5b8f0d2-cc4a-4f6f-b6a9-c180f9ceea01", "test.config"};
    CUE_SCRIPT_CHECK(cue::validate_script_binding(assignment, registration.descriptor).has_value());
    CUE_SCRIPT_CHECK(cue::validate_script_property_edit(assignment, registration.descriptor,
                                                       speed.descriptor.default_value()).has_value());
    CUE_SCRIPT_CHECK(!cue::validate_script_property_edit(assignment, registration.descriptor,
                                                        enabled.descriptor.default_value()).has_value());
    assignment.properties.push_back(enabled.descriptor.default_value());
    CUE_SCRIPT_CHECK(!cue::validate_script_binding(assignment, registration.descriptor).has_value());
    auto module = cue::ScriptModule::create({std::move(registration)});
    CUE_SCRIPT_CHECK(module.has_value());
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK((*module.try_value())->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    CueScriptPropertyInfo property{};
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 1, &property).code == 0 && property.isEditable == 0 &&
                     property.isPersistent == 0);
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 5, &property).code == 0 && property.optionCount == 2 &&
                     property.defaultValue.kind == static_cast<std::uint32_t>(cue::ScriptPropertyKind::Enum) &&
                     std::string_view(property.data.text.data, property.data.text.size) == "reverse");
    CueScriptPropertyOption option{};
    CUE_SCRIPT_CHECK(api.property_option(api.context, 0, 5, 0, &option).code == 0 &&
                     std::string_view(option.id.data, option.id.size) == "forward");
    CueScriptInstance token{};
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &token).code == 0);
    const CueScriptPropertyData validMode{{"forward", 7}, {}};
    const CueScriptPropertyData unknownMode{{"unknown", 7}, {}};
    CUE_SCRIPT_CHECK(api.set_extended_property(api.context, token, {"mode", 4},
        static_cast<std::uint32_t>(cue::ScriptPropertyKind::Enum), &validMode).code == 0);
    CUE_SCRIPT_CHECK(api.set_extended_property(api.context, token, {"mode", 4},
        static_cast<std::uint32_t>(cue::ScriptPropertyKind::Enum), &unknownMode).code != 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, token).code == 0);
    return 0;
}

/// @brief ABI 不一致・既定値・生存・例外・停止・失効 Token を一連で確認する
int test_module()
{
    auto created =
        cue::ScriptModule::create({cue::make_script_registration<Move>(move_type()),
                                   cue::make_script_registration<FailedStart>({"test.fail", "Fail", 1, {}})});
    CUE_SCRIPT_CHECK(created.has_value());
    auto module = created.take_value();
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION + 1, api).code != 0 && api.context == nullptr);
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    CUE_SCRIPT_CHECK(api.type_count(api.context) == 2 && api.pointerSize == sizeof(void *));
    CueScriptTypeInfo type{};
    CUE_SCRIPT_CHECK(api.type_info(api.context, 0, &type).code == 0 && type.propertyCount == 1);
    CUE_SCRIPT_CHECK(std::string_view(type.typeId.data, type.typeId.size) == "test.move");
    CueScriptPropertyInfo property{};
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 0, &property).code == 0 && property.defaultValue.number == 2.5);
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 1, &property).code != 0);
    CueScriptInstance instance = 0;
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &instance).code == 0 && instance != 0);
    Engine engine;
    const auto engineApi = engine.api();
    const CueScriptEntity entity{11, 2, 0x100000001ULL};
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1, 0}).code != 0);
    CUE_SCRIPT_CHECK(api.start(api.context, instance, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.start(api.context, instance, &engineApi, entity).code != 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code != 0);
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1000000000, 1}).code == 0);
    CUE_SCRIPT_CHECK(engine.transform.position[0] == 3.5f);
    CUE_SCRIPT_CHECK(
        api.set_property(api.context, instance, {"speed", 5}, {1, std::numeric_limits<double>::quiet_NaN(), 0}).code !=
        0);
    CUE_SCRIPT_CHECK(api.set_property(api.context, instance, {"speed", 5}, {2, 0, 1}).code != 0);
    CUE_SCRIPT_CHECK(api.set_property(api.context, instance, {"speed", 5}, {1, -1, 0}).code == 0);
    auto exception = api.update(api.context, instance, &engineApi, entity, {1000000000, 2});
    CUE_SCRIPT_CHECK(exception.code == 3 && std::string_view(exception.message) == "Script.unhandled_exception");
    CUE_SCRIPT_CHECK(api.set_property(api.context, instance, {"speed", 5}, {1, 5, 0}).code != 0);
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1000000000, 3}).code != 0);
    CUE_SCRIPT_CHECK(api.stop(api.context, instance, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.stop(api.context, instance, &engineApi, entity).code == 0 && engine.reports == 1);
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1, 3}).code != 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code != 0);
    CueScriptInstance partial = 0;
    CUE_SCRIPT_CHECK(api.create(api.context, 1, &partial).code == 0 && partial != instance);
    const auto start = api.start(api.context, partial, &engineApi, entity);
    CUE_SCRIPT_CHECK(start.code == 2 && std::string_view(start.message) == "FailedStart.start");
    CUE_SCRIPT_CHECK(api.update(api.context, partial, &engineApi, entity, {1000000000, 1}).code != 0);
    CUE_SCRIPT_CHECK(api.stop(api.context, partial, &engineApi, entity).code == 0 && engine.reports == 2);
    CUE_SCRIPT_CHECK(api.destroy(api.context, partial).code == 0);

    // Transform の暗黙取得失敗も通常の Script エラーになり、成功時だけ World の値を書き換える
    CueScriptInstance missingTransform = 0;
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &missingTransform).code == 0 && missingTransform != 0);
    CUE_SCRIPT_CHECK(api.start(api.context, missingTransform, &engineApi, entity).code == 0);
    engine.failTransformRead = true;
    const auto failedRead = api.update(api.context, missingTransform, &engineApi, entity, {1000000000, 1});
    CUE_SCRIPT_CHECK(failedRead.code == 1 && std::string_view(failedRead.message) == "Fixture.transform_missing");
    CUE_SCRIPT_CHECK(engine.transform.position[0] == 3.5f);
    CUE_SCRIPT_CHECK(api.stop(api.context, missingTransform, &engineApi, entity).code == 0 && engine.reports == 3);
    CUE_SCRIPT_CHECK(api.destroy(api.context, missingTransform).code == 0);

    auto duplicate = cue::ScriptModule::create(
        {cue::make_script_registration<Move>(move_type()), cue::make_script_registration<Move>(move_type())});
    CUE_SCRIPT_CHECK(!duplicate.has_value());
    return 0;
}

/// @brief void の開始失敗と未実装の更新を Status に変換し、失敗後の再実行を拒否する
int test_void_callbacks()
{
    auto created = cue::ScriptModule::create(
        {cue::make_script_registration<ImplicitStart>({"test.implicit", "Implicit Start", 1, {}}),
         cue::make_script_registration<cue::Behaviour>({"test.missing", "Missing Update", 1, {}})});
    CUE_SCRIPT_CHECK(created.has_value());
    auto module = created.take_value();
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    Engine engine;
    const auto engineApi = engine.api();
    const CueScriptEntity entity{11, 2, 0x100000001ULL};
    CueScriptInstance instance = 0;
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &instance).code == 0);
    const auto failedStart = api.start(api.context, instance, &engineApi, entity);
    CUE_SCRIPT_CHECK(failedStart.code == 1 && std::string_view(failedStart.message) == "Fixture.change_unsupported");
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1, 1}).code != 0);
    CUE_SCRIPT_CHECK(api.stop(api.context, instance, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code == 0);

    CUE_SCRIPT_CHECK(api.create(api.context, 1, &instance).code == 0);
    CUE_SCRIPT_CHECK(api.start(api.context, instance, &engineApi, entity).code == 0);
    const auto missingUpdate = api.update(api.context, instance, &engineApi, entity, {1, 1});
    CUE_SCRIPT_CHECK(missingUpdate.code == 1 && std::string_view(missingUpdate.message) == "Behaviour.update_missing");
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1, 2}).code != 0);
    CUE_SCRIPT_CHECK(api.stop(api.context, instance, &engineApi, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code == 0);
    return 0;
}

std::uint32_t registrationCalls = 0;
bool shouldThrowRegistration = true;

/// @brief 登録式の評価時の例外と初期化の一回性を検証する
cue::ScriptRegistration entry_registration()
{
    ++registrationCalls;
    if (shouldThrowRegistration)
        throw std::runtime_error("test registration failure");
    return cue::make_script_registration<Move>(move_type());
}
} // namespace

// 二つの型と Property 付き登録を、実際に Export する入口から取得する
CUE_DEFINE_SCRIPT_MODULE(entry_registration(), cue::make_script_registration<FailedStart>({"test.fail", "Fail", 1, {}}))

namespace
{
/// @brief Null 入力・登録例外・ABI 不一致・複数型・借用寿命を共通入口から検証する
int test_module_entry()
{
    static_assert(noexcept(CueScriptGetModule(CUE_SCRIPT_ABI_VERSION, nullptr)));
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(CueScriptGetModule(CUE_SCRIPT_ABI_VERSION, nullptr).code == 1);
    CUE_SCRIPT_CHECK(registrationCalls == 0);
    const auto exception = CueScriptGetModule(CUE_SCRIPT_ABI_VERSION, &api);
    CUE_SCRIPT_CHECK(exception.code == 3 && std::string_view(exception.message) == "Script.unhandled_exception");
    CUE_SCRIPT_CHECK(registrationCalls == 1 && api.context == nullptr);

    // 登録中の例外は Module を公開せず、次の呼出で初期化を再試行する
    shouldThrowRegistration = false;
    CUE_SCRIPT_CHECK(CueScriptGetModule(CUE_SCRIPT_ABI_VERSION + 1, &api).code == 1);
    CUE_SCRIPT_CHECK(api.context == nullptr && registrationCalls == 2);
    CUE_SCRIPT_CHECK(CueScriptGetModule(CUE_SCRIPT_ABI_VERSION, &api).code == 0);
    CUE_SCRIPT_CHECK(api.type_count(api.context) == 2);
    CueScriptTypeInfo type{};
    CUE_SCRIPT_CHECK(api.type_info(api.context, 0, &type).code == 0);
    CUE_SCRIPT_CHECK(std::string_view(type.typeId.data, type.typeId.size) == "test.move");
    CueScriptPropertyInfo property{};
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 0, &property).code == 0);
    CUE_SCRIPT_CHECK(property.defaultValue.number == 2.5);
    CUE_SCRIPT_CHECK(api.type_info(api.context, 1, &type).code == 0);
    CUE_SCRIPT_CHECK(std::string_view(type.typeId.data, type.typeId.size) == "test.fail");

    CueScriptModuleApi repeated{};
    CUE_SCRIPT_CHECK(CueScriptGetModule(CUE_SCRIPT_ABI_VERSION, &repeated).code == 0);
    CUE_SCRIPT_CHECK(repeated.context == api.context && registrationCalls == 2);
    for (std::uint32_t index = 0; index < 2; ++index)
    {
        CueScriptInstance instance = 0;
        CUE_SCRIPT_CHECK(api.create(api.context, index, &instance).code == 0);
        CUE_SCRIPT_CHECK(repeated.destroy(repeated.context, instance).code == 0);
    }
    return 0;
}
} // namespace

namespace
{
struct AsyncBackend final
{
    std::uint32_t sceneStatus = CUE_SCRIPT_ASSET_LOADING;
    std::uint32_t assetStatus = CUE_SCRIPT_ASSET_LOADING;
    std::uint32_t releases = 0;
    std::uint32_t cancels = 0;
    std::uint32_t unloads = 0;
    std::uint32_t sceneNotifications = 0;
    std::uint32_t assetNotifications = 0;
    bool throwInAssetCallback = false;
    cue::ScriptSceneRequest scene;
    cue::ScriptAssetRequest asset;
};

// 既存 Fixture と同じ Owner Thread で、読み込み状態を任意の Tick に切り替える
AsyncBackend g_async;

class AsyncProbe final : public cue::Behaviour
{
  public:
    /// @brief Scene が完了した Callback 内で次の要求を追加し、配送の再入を検証する
    void start() override
    {
        g_async.scene = load_scene_async({"fixtureScene"}, [this](cue::ScriptSceneInstance a_instance)
        {
            if (a_instance.index() != 42 || update_tick() == 0)
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "Fixture.async_context"};
            }
            ++g_async.sceneNotifications;
            g_async.asset = request_asset_async({"fixtureAsset"}, cue::ScriptAssetKind::Texture,
                [](const cue::ScriptLoadedAsset &a_asset)
                {
                    if (a_asset.kind() != cue::ScriptAssetKind::Texture || g_async.throwInAssetCallback)
                    {
                        throw cue::Error{cue::ErrorCategory::InvalidState, "Fixture.async_asset_callback"};
                    }
                    ++g_async.assetNotifications;
                });
        });
    }
    /// @brief Module が Update の入口で完了を配送する
    void update() override {}
};

/// @brief 通知の一回性、次の Update への分離、取消および例外後の参照回収を確認する
int test_async_requests()
{
    Engine engine;
    auto host = engine.api();
    host.get_active = [](void *, CueScriptEntity, std::uint32_t *a_active)
    {
        *a_active = 1;
        return CueScriptStatus{};
    };
    host.request_scene = [](void *, CueScriptEntity a_owner, CueScriptString, std::uint32_t,
                            CueScriptSceneRequest *a_request)
    {
        *a_request = {a_owner.world, 1};
        return CueScriptStatus{};
    };
    host.scene_load_status = [](void *, CueScriptEntity, CueScriptSceneRequest, std::uint32_t *a_status)
    {
        *a_status = g_async.sceneStatus;
        return CueScriptStatus{};
    };
    host.loaded_scene = [](void *, CueScriptEntity a_owner, CueScriptSceneRequest, CueScriptSceneInstance *a_instance)
    {
        *a_instance = {a_owner.world, 42, 1};
        return CueScriptStatus{};
    };
    host.cancel_scene_load = [](void *, CueScriptEntity, CueScriptSceneRequest)
    {
        ++g_async.cancels;
        return CueScriptStatus{};
    };
    host.unload_scene = [](void *, CueScriptEntity, CueScriptSceneInstance a_instance)
    {
        if (a_instance.index != 42)
        {
            return CueScriptStatus{1, "Fixture.unexpected_scene"};
        }
        ++g_async.unloads;
        return CueScriptStatus{};
    };
    host.request_asset = [](void *, CueScriptEntity a_owner, CueScriptString, std::uint32_t,
                            CueScriptAssetRequest *a_request)
    {
        *a_request = {a_owner.world, 1};
        return CueScriptStatus{};
    };
    host.asset_status = [](void *, CueScriptEntity, CueScriptAssetRequest, std::uint32_t *a_status)
    {
        *a_status = g_async.assetStatus;
        return CueScriptStatus{};
    };
    host.cancel_asset = [](void *, CueScriptEntity, CueScriptAssetRequest)
    {
        return CueScriptStatus{};
    };
    host.release_asset = [](void *, CueScriptEntity, CueScriptAssetRequest)
    {
        ++g_async.releases;
        return CueScriptStatus{};
    };
    auto created = cue::ScriptModule::create({cue::make_script_registration<AsyncProbe>({"test.async", "Async", 1, {}})});
    CUE_SCRIPT_CHECK(created.has_value());
    auto module = created.take_value();
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    const CueScriptEntity entity{11, 2, 0x100000001ULL};
    using RequestStatus = cue::ScriptRequestStatus;
    enum class AsyncCase
    {
        Complete,
        CallbackFailure,
        CancelAfterPublication,
        DisableWhileLoading
    };

    for (const auto mode : {AsyncCase::Complete, AsyncCase::CallbackFailure, AsyncCase::CancelAfterPublication,
                            AsyncCase::DisableWhileLoading})
    {
        g_async = {};
        CueScriptInstance token = 0;
        CUE_SCRIPT_CHECK(api.create(api.context, 0, &token).code == 0);
        CUE_SCRIPT_CHECK(api.start(api.context, token, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(api.enable(api.context, token, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(g_async.scene.status() == RequestStatus::Loading);
        if (mode == AsyncCase::DisableWhileLoading)
        {
            CUE_SCRIPT_CHECK(api.disable(api.context, token, &host, entity).code == 0);
            CUE_SCRIPT_CHECK(g_async.scene.status() == RequestStatus::Cancelled && g_async.cancels == 1);
        }
        else
        {
            g_async.sceneStatus = CUE_SCRIPT_ASSET_READY;
            g_async.assetStatus = CUE_SCRIPT_ASSET_READY;
            if (mode == AsyncCase::CancelAfterPublication)
            {
                g_async.scene.cancel();
            }
            CUE_SCRIPT_CHECK(api.update(api.context, token, &host, entity, {1, 1}).code == 0);
            if (mode == AsyncCase::CancelAfterPublication)
            {
                // 取消要求の配送前に公開された実体は通知から除外し、World から回収する
                CUE_SCRIPT_CHECK(g_async.scene.status() == RequestStatus::Cancelled);
                CUE_SCRIPT_CHECK(g_async.unloads == 1 && g_async.sceneNotifications == 0);
            }
            else
            {
                CUE_SCRIPT_CHECK(g_async.scene.status() == RequestStatus::Ready);
                CUE_SCRIPT_CHECK(g_async.sceneNotifications == 1 && g_async.asset.status() == RequestStatus::Loading);
                g_async.throwInAssetCallback = mode == AsyncCase::CallbackFailure;
                const auto updated = api.update(api.context, token, &host, entity, {1, 2});
                CUE_SCRIPT_CHECK((updated.code != 0) == g_async.throwInAssetCallback);
                CUE_SCRIPT_CHECK(g_async.releases == 1 && g_async.asset.status() == RequestStatus::Ready);
                CUE_SCRIPT_CHECK(g_async.assetNotifications == (g_async.throwInAssetCallback ? 0 : 1));
            }
        }
        CUE_SCRIPT_CHECK(api.stop(api.context, token, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(api.destroy(api.context, token).code == 0);
    }
    g_async = {};
    return 0;
}
} // namespace

/// @brief Engine / GPU を起動せず SDK の ABI と所有権契約を検証する
int main()
{
    const auto macros = test_property_macros();
    if (macros != 0)
    {
        return macros;
    }
    const auto lifecycle = test_lifecycle();
    if (lifecycle != 0)
    {
        return lifecycle;
    }
    const auto binding = test_property_binding();
    if (binding != 0)
    {
        return binding;
    }
    const auto result = test_module();
    if (result != 0)
        return result;
    const auto callbacks = test_void_callbacks();
    if (callbacks != 0)
    {
        return callbacks;
    }
    const auto async = test_async_requests();
    return async != 0 ? async : test_module_entry();
}
