#include <Script/ModuleEntry.h>
#include <Script/ScriptEvent.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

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
    std::array<std::int32_t, 2> points{};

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
    cue::detail::register_script_array(cueRegistration, "points", &cueScriptType::points, std::array<std::int32_t, 2>{2, 3},
                                       "Points", {0, 4}, {"Stats", "Count", "scores", false}, false);
CUE_END_SCRIPT_PROPERTIES()

/// @brief Macro が ID と型を保ち、範囲の比較が float への丸めより先に行われることを確認する
int test_property_macros()
{
    const auto registration = MacroProperties::registration();
    const auto &type = registration.descriptor;
    CUE_SCRIPT_CHECK(type.typeId == "test.macro_properties" && type.schemaVersion == 2);
    CUE_SCRIPT_CHECK(type.properties.size() == 8 && registration.setters.size() == 8 && registration.getters.size() == 8);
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
    const auto &last = type.properties.back();
    CUE_SCRIPT_CHECK(last.propertyId == "points_1" && last.presentation.previousId == "scores_1" &&
                     last.presentation.elementCount == 2 && last.presentation.elementIndex == 1 &&
                     last.range.isInteger);
    CUE_SCRIPT_CHECK(instance.points[0] == 2 && instance.points[1] == 3);
    auto count = last.default_value();
    count.number = 3.5;
    CUE_SCRIPT_CHECK(!registration.setters.back()(instance, count).has_value() && instance.points[1] == 3);
    count.number = 4;
    CUE_SCRIPT_CHECK(registration.setters.back()(instance, count).has_value() && instance.points[1] == 4);
    auto endpoint = type.properties.front().default_value();
    endpoint.number = 720.0;
    CUE_SCRIPT_CHECK(registration.setters.front()(instance, endpoint).has_value() && instance.speed == 720.0f);
    endpoint.number = std::nextafter(720.0, 721.0);
    CUE_SCRIPT_CHECK(!registration.setters.front()(instance, endpoint).has_value() && instance.speed == 720.0f);

    // 既定値の適用後、境界外の入力は Setter に到達せず、同じ Token で両端を設定できる
    unsigned writes = 0;
    auto probe = registration;
    probe.setters.front() = [&writes](cue::Behaviour &, const cue::ScriptPropertyValue &a_value)
    {
        ++writes;
        if (a_value.number == 0)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Test.setter_failed"});
        }
        return cue::Result<void>::success();
    };
    auto module = cue::ScriptModule::create({std::move(probe)});
    CUE_SCRIPT_CHECK(module.has_value());
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK((*module.try_value())->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    CueScriptInstance token{};
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &token).code == 0 && writes == 1);
    // Hot Reload は登録時の既定値ではなく、配列や文字列の現在値を受け取る
    CueScriptPropertyValue scalar{};
    CueScriptPropertyData data{};
    CUE_SCRIPT_CHECK(api.read_property && api.read_property(api.context, token, 8, &scalar, &data).code != 0);
    CUE_SCRIPT_CHECK(api.read_property(api.context, token, 2, &scalar, &data).code == 0 &&
                     std::string_view(data.text.data, data.text.size) == "Example");
    CUE_SCRIPT_CHECK(api.set_property(api.context, token, {"points_1", 8},
                                      {static_cast<std::uint32_t>(cue::ScriptPropertyKind::Number), 4, 0})
                         .code == 0);
    CUE_SCRIPT_CHECK(api.read_property(api.context, token, 7, &scalar, &data).code == 0 && scalar.number == 4);
    const auto change = [&](double a_value)
    {
        constexpr auto k_number = static_cast<std::uint32_t>(cue::ScriptPropertyKind::Number);
        return api.set_property(api.context, token, {"speed", 5}, {k_number, a_value, 0});
    };
    const auto rejected = change(endpoint.number);
    CUE_SCRIPT_CHECK(rejected.code == CUE_SCRIPT_PROPERTY_RANGE_REJECTED && writes == 1 &&
                     std::string_view(rejected.message).find("[-720, 720]") != std::string_view::npos);
    CUE_SCRIPT_CHECK(change(-720.0).code == 0 && change(720.0).code == 0 && writes == 3);
    // Setter に入った後の入力エラーでは、部分変更の可能性があるため再試行を許可しない
    CUE_SCRIPT_CHECK(change(0.0).code == 1 && writes == 4);
    CUE_SCRIPT_CHECK(change(1.0).code != 0 && writes == 4);
    CUE_SCRIPT_CHECK(api.destroy(api.context, token).code == 0);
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
    auto engineApi = engine.api();
    engineApi.get_active = [](void *, CueScriptEntity, std::uint32_t *a_active)
    {
        *a_active = 1;
        return CueScriptStatus{};
    };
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

/// @brief 開始失敗後の再実行は拒否し、更新を実装しない型の呼び出しは成功させる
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
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1, 1}).code == 0);
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &engineApi, entity, {1, 2}).code == 0);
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
    // 旧 Host が新しい Module を旧版として実行しない
    for (const auto version : {CUE_SCRIPT_ABI_VERSION_27, CUE_SCRIPT_ABI_VERSION_28})
    {
        const auto legacy = CueScriptGetModule(version, &api);
        CUE_SCRIPT_CHECK(legacy.code == 1 && std::string_view(legacy.message) == "ScriptModule.abi_version" &&
                         api.context == nullptr);
    }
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

struct TypedAssetState final
{
    cue::ScriptAssetRequest first;
    cue::ScriptAssetRequest replacement;
    cue::ScriptAssetRequest texture;
    cue::ScriptAssetPrefetch model;
    std::uint64_t appliedMaterial = 0;
    std::uint32_t releases = 0;
    std::uint32_t failures = 0;
    bool isReady = false;
    bool targetIsAlive = true;
    bool failsToLoadMaterial = false;
    bool rejectsMaterial = false;
};

TypedAssetState g_typedAssets;
constexpr std::string_view k_savedMaterial = "55555555-5555-4555-8555-555555555555";

class TypedAssetProbe final : public cue::Behaviour
{
  public:
    /// @brief 旧 Scene の Asset 値を型付き Member に読み込む登録を作る
    [[nodiscard]] static cue::ScriptRegistration registration();

    /// @brief CPU の読込完了前に同じ Material の適用を再度要求し、旧要求を取り消す
    void start() override
    {
        auto object = find_object("Cube");
        g_typedAssets.first = object.set_material_async({"first"});
        g_typedAssets.replacement = object.set_material_async(m_material, [](const cue::Error &a_error)
        {
            if (a_error.operation == "Fixture.material_apply" || a_error.operation == "GameObject.resolve.stale" ||
                a_error.operation == "ScriptAsync.asset_load")
            {
                ++g_typedAssets.failures;
            }
        });
        g_typedAssets.texture = load_asset_async(cue::TextureRef{"texture"}, [this](const cue::LoadedTexture &a_texture)
        {
            game_object_ref().set_base_color_texture(a_texture);
        });
        g_typedAssets.model = prefetch_asset_async(cue::ModelRef{"model"});
    }

    /// @brief 完了の配送を Module の更新入口に任せる
    void update() override {}

  private:
    cue::MaterialRef m_material;
};

CUE_BEGIN_SCRIPT_PROPERTIES(TypedAssetProbe, "test.typed_asset", "Typed Asset", 1)
    CUE_PROPERTY("material", m_material, {});
CUE_END_SCRIPT_PROPERTIES()

/// @brief 旧形式の保存 ID、型推論、適用失敗時の旧値、および先読みの参照寿命を検証する
int test_typed_assets()
{
    Engine engine;
    auto host = engine.api();
    host.find_by_name = [](void *, CueScriptSceneInstance a_scene, CueScriptString, CueScriptEntity *a_entity)
    {
        *a_entity = {a_scene.world, 3, a_scene.generation};
        return CueScriptStatus{};
    };
    host.is_alive = [](void *a_context, CueScriptEntity a_entity, std::uint32_t *a_alive)
    {
        if (a_entity.index == 3)
        {
            *a_alive = g_typedAssets.targetIsAlive ? 1u : 0u;
            return CueScriptStatus{};
        }
        return Engine::alive(a_context, a_entity, a_alive);
    };
    host.get_active = [](void *, CueScriptEntity, std::uint32_t *a_active)
    {
        *a_active = 1;
        return CueScriptStatus{};
    };
    host.request_asset = [](void *, CueScriptEntity a_owner, CueScriptString a_id, std::uint32_t a_kind,
                            CueScriptAssetRequest *a_request)
    {
        const std::string_view id(a_id.data, a_id.size);
        if ((id == "first" || id == k_savedMaterial) && a_kind == CUE_SCRIPT_ASSET_MATERIAL)
        {
            *a_request = {a_owner.world, id == "first" ? 1u : 2u};
            return CueScriptStatus{};
        }
        if (id == "texture" && a_kind == CUE_SCRIPT_ASSET_TEXTURE)
        {
            *a_request = {a_owner.world, 3};
            return CueScriptStatus{};
        }
        return CueScriptStatus{1, "Fixture.typed_asset_request"};
    };
    host.prefetch_asset = [](void *, CueScriptEntity a_owner, CueScriptString a_id, std::uint32_t a_kind,
                             CueScriptAssetRequest *a_request)
    {
        if (a_kind != CUE_SCRIPT_ASSET_MODEL || std::string_view(a_id.data, a_id.size) != "model")
        {
            return CueScriptStatus{1, "Fixture.typed_prefetch"};
        }
        *a_request = {a_owner.world, 4};
        return CueScriptStatus{};
    };
    host.asset_status = [](void *, CueScriptEntity, CueScriptAssetRequest a_request, std::uint32_t *a_status)
    {
        *a_status = g_typedAssets.isReady ? CUE_SCRIPT_ASSET_READY : CUE_SCRIPT_ASSET_LOADING;
        if (g_typedAssets.isReady && g_typedAssets.failsToLoadMaterial && a_request.value == 2)
        {
            *a_status = CUE_SCRIPT_ASSET_FAILED;
        }
        return CueScriptStatus{};
    };
    host.cancel_asset = [](void *, CueScriptEntity, CueScriptAssetRequest) { return CueScriptStatus{}; };
    host.release_asset = [](void *, CueScriptEntity, CueScriptAssetRequest a_request)
    {
        const auto released = 1u << a_request.value;
        if (g_typedAssets.releases & released)
        {
            return CueScriptStatus{1, "Fixture.asset_release_twice"};
        }
        g_typedAssets.releases |= released;
        return CueScriptStatus{};
    };
    host.set_material = [](void *, CueScriptEntity a_owner, CueScriptEntity a_target, CueScriptAssetRequest a_request)
    {
        if (g_typedAssets.rejectsMaterial || a_request.value != 2 || a_owner.index != 2 || a_target.index != 3)
        {
            return CueScriptStatus{1, "Fixture.material_apply"};
        }
        g_typedAssets.appliedMaterial = a_request.value;
        return CueScriptStatus{};
    };
    host.set_base_color_texture = [](void *, CueScriptEntity, CueScriptEntity, CueScriptAssetRequest a_request)
    {
        return a_request.value == 3 ? CueScriptStatus{} : CueScriptStatus{1, "Fixture.texture_apply"};
    };

    auto created = cue::ScriptModule::create({TypedAssetProbe::registration()});
    CUE_SCRIPT_CHECK(created.has_value());
    auto module = created.take_value();
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    CueScriptPropertyInfo info{};
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 0, &info).code == 0 && info.assetKind == CUE_SCRIPT_ASSET_MATERIAL);
    CUE_SCRIPT_CHECK(info.defaultValue.kind == static_cast<std::uint32_t>(cue::ScriptPropertyKind::Asset));

    using Status = cue::ScriptRequestStatus;
    const CueScriptEntity entity{11, 2, 0x100000001ULL};
    enum class MaterialCase
    {
        Ready,
        LoadFailed,
        Rejected,
        TargetDestroyed,
    };
    for (const auto mode : {MaterialCase::Ready, MaterialCase::LoadFailed, MaterialCase::Rejected,
                            MaterialCase::TargetDestroyed})
    {
        g_typedAssets = {};
        g_typedAssets.failsToLoadMaterial = mode == MaterialCase::LoadFailed;
        g_typedAssets.rejectsMaterial = mode == MaterialCase::Rejected;
        g_typedAssets.appliedMaterial = 10;
        CueScriptInstance instance = 0;
        CUE_SCRIPT_CHECK(api.create(api.context, 0, &instance).code == 0);
        const CueScriptPropertyData saved{{k_savedMaterial.data(), static_cast<std::uint32_t>(k_savedMaterial.size())},
                                          {}};
        CUE_SCRIPT_CHECK(api.set_extended_property(api.context, instance, {"material", 8}, info.defaultValue.kind,
                                                   &saved).code == 0);
        CUE_SCRIPT_CHECK(api.start(api.context, instance, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(api.enable(api.context, instance, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(api.update(api.context, instance, &host, entity, {1, 1}).code == 0);
        CUE_SCRIPT_CHECK(g_typedAssets.appliedMaterial == 10 && g_typedAssets.first.status() == Status::Cancelled);
        CUE_SCRIPT_CHECK(g_typedAssets.replacement.status() == Status::Loading);
        g_typedAssets.targetIsAlive = mode != MaterialCase::TargetDestroyed;
        g_typedAssets.isReady = true;
        CUE_SCRIPT_CHECK(api.update(api.context, instance, &host, entity, {1, 2}).code == 0);
        const bool isApplied = mode == MaterialCase::Ready;
        CUE_SCRIPT_CHECK(g_typedAssets.replacement.status() == (isApplied ? Status::Ready : Status::Failed));
        CUE_SCRIPT_CHECK(g_typedAssets.appliedMaterial == (isApplied ? 2u : 10u));
        CUE_SCRIPT_CHECK(g_typedAssets.failures == (isApplied ? 0u : 1u));
        CUE_SCRIPT_CHECK(g_typedAssets.texture.status() == Status::Ready && g_typedAssets.model.status() == Status::Ready);
        CUE_SCRIPT_CHECK(g_typedAssets.releases == 0b01110);
        if (mode == MaterialCase::Rejected)
        {
            g_typedAssets.model.cancel();
            CUE_SCRIPT_CHECK(api.update(api.context, instance, &host, entity, {1, 3}).code == 0);
            CUE_SCRIPT_CHECK(g_typedAssets.releases == 0b11110);
        }
        CUE_SCRIPT_CHECK(api.disable(api.context, instance, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(g_typedAssets.releases == 0b11110);
        CUE_SCRIPT_CHECK(api.stop(api.context, instance, &host, entity).code == 0);
        CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code == 0);
    }
    g_typedAssets = {};
    return 0;
}

constexpr std::string_view k_items = "71111111-1111-4111-8111-111111111111";
constexpr std::string_view k_itemNames = "72222222-2222-4222-8222-222222222222";
constexpr std::string_view k_swordName = "item.iron_sword.name";
constexpr std::string_view k_nameJa = "鉄の剣";

class TableProbe final : public cue::Behaviour
{
  public:
    /// @brief テーブルの ID を行型に結び、従来の Asset 値として Scene に記録する
    [[nodiscard]] static cue::ScriptRegistration registration();

    /// @brief 開始時に型と行を検証し、次の Callback 用にテーブル窓口を保持する
    void start() override
    {
        m_table.emplace(open_table(m_items));
        const auto ironSword = m_table->get("iron_sword");
        if (ironSword.attack != 15 || ironSword.price != 300 || m_table->find("missing") ||
            open_table(m_itemNames).get(ironSword.nameKey).ja != k_nameJa)
        {
            throw cue::Error{cue::ErrorCategory::InvalidArgument, "Fixture.table_row"};
        }
        // 英語列のない従来形式でも翻訳を失わない。行自体がない場合は表示可能な代替文を返す
        cue::GameLocalization labels(open_table(m_itemNames));
        labels.set_language(cue::GameLanguage::English);
        if (labels.text(ironSword.nameKey) != k_nameJa || labels.text("missing") != "missing" ||
            labels.text("missing", "未設定") != "未設定")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Fixture.localization_fallback"};
        }
        try
        {
            labels.set_language(static_cast<cue::GameLanguage>(-1));
            throw cue::Error{cue::ErrorCategory::InvalidState, "Fixture.invalid_language_accepted"};
        }
        catch (const cue::Error &error)
        {
            if (error.operation != "Script.game_language" || labels.language() != cue::GameLanguage::English)
            {
                throw;
            }
        }
        report(0, "Fixture.table_start");
    }

    /// @brief 開始 Callback から保持した窓口で同じ World の表を読む
    void update() override
    {
        if (m_table->get("iron_sword").attack != 15)
        {
            throw cue::Error{cue::ErrorCategory::InvalidArgument, "Fixture.table_update"};
        }
        report(0, "Fixture.table_update");
    }

  private:
    cue::TableRef<cue::ItemRow> m_items;
    cue::TableRef<cue::ItemNameRow> m_itemNames;
    cue::TableRef<cue::EnemyRow> m_enemies;
    std::optional<cue::ScriptTable<cue::ItemRow>> m_table;
};

CUE_BEGIN_SCRIPT_PROPERTIES(TableProbe, "test.table", "Table", 1)
    CUE_PROPERTY("items", m_items, {});
    CUE_PROPERTY("itemNames", m_itemNames, {});
    CUE_PROPERTY("enemies", m_enemies, {});
CUE_END_SCRIPT_PROPERTIES()

/// @brief Inspector の型情報、保存した Asset ID と ABI を介した行の型・値を検証する
int test_tables()
{
    Engine engine;
    auto host = engine.api();
    host.read_table_row = [](void *, CueScriptString a_id, std::uint32_t a_kind, CueScriptString a_rowId,
                             CueScriptTableRow *a_row)
    {
        const std::string_view id(a_id.data, a_id.size);
        const bool isItems = a_kind == CUE_SCRIPT_TABLE_ITEMS && id == k_items;
        const bool isNames = a_kind == CUE_SCRIPT_TABLE_ITEM_NAMES && id == k_itemNames;
        if (!isItems && !isNames)
        {
            return CueScriptStatus{1, "Fixture.table_kind"};
        }
        *a_row = {};
        if (a_rowId.size == 0)
        {
            return CueScriptStatus{};
        }
        const std::string_view rowId(a_rowId.data, a_rowId.size);
        if (isItems && rowId == "iron_sword")
        {
            *a_row = {{k_swordName.data(), static_cast<std::uint32_t>(k_swordName.size())}, 15, 300, 1};
        }
        if (isNames && rowId == k_swordName)
        {
            *a_row = {{k_nameJa.data(), static_cast<std::uint32_t>(k_nameJa.size())}, 0, 0, 1};
        }
        return CueScriptStatus{};
    };
    auto created = cue::ScriptModule::create({TableProbe::registration()});
    CUE_SCRIPT_CHECK(created.has_value());
    auto module = created.take_value();
    CueScriptModuleApi api{};
    CUE_SCRIPT_CHECK(module->get_api(CUE_SCRIPT_ABI_VERSION, api).code == 0);
    CueScriptPropertyInfo info{};
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 0, &info).code == 0 && info.assetKind == CUE_SCRIPT_TABLE_ITEMS);
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 1, &info).code == 0 &&
                     info.assetKind == CUE_SCRIPT_TABLE_ITEM_NAMES);
    CUE_SCRIPT_CHECK(api.property_info(api.context, 0, 2, &info).code == 0 &&
                     info.assetKind == CUE_SCRIPT_TABLE_ENEMIES);
    const auto assign = [&](CueScriptInstance a_instance, CueScriptString a_property, std::string_view a_id)
    {
        const CueScriptPropertyData data{{a_id.data(), static_cast<std::uint32_t>(a_id.size())}, {}};
        return api.set_extended_property(api.context, a_instance, a_property,
                                         static_cast<std::uint32_t>(cue::ScriptPropertyKind::Asset), &data);
    };
    const CueScriptEntity entity{11, 2, 0x100000001ULL};
    CueScriptInstance instance = 0;
    CUE_SCRIPT_CHECK(api.create(api.context, 0, &instance).code == 0);
    CUE_SCRIPT_CHECK(assign(instance, {"items", 5}, k_items).code == 0);
    CUE_SCRIPT_CHECK(assign(instance, {"itemNames", 9}, k_itemNames).code == 0);
    CUE_SCRIPT_CHECK(api.start(api.context, instance, &host, entity).code == 0);
    CUE_SCRIPT_CHECK(api.enable(api.context, instance, &host, entity).code == 0);
    CUE_SCRIPT_CHECK(api.update(api.context, instance, &host, entity, {1, 1}).code == 0 && engine.reports == 2);
    CUE_SCRIPT_CHECK(api.stop(api.context, instance, &host, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code == 0);

    CUE_SCRIPT_CHECK(api.create(api.context, 0, &instance).code == 0);
    CUE_SCRIPT_CHECK(assign(instance, {"items", 5}, k_itemNames).code == 0);
    const auto wrongKind = api.start(api.context, instance, &host, entity);
    CUE_SCRIPT_CHECK(wrongKind.code != 0 && std::string_view(wrongKind.message) == "Fixture.table_kind");
    CUE_SCRIPT_CHECK(api.stop(api.context, instance, &host, entity).code == 0);
    CUE_SCRIPT_CHECK(api.destroy(api.context, instance).code == 0);
    return 0;
}
/// @brief 旧 ABI と途中で切れた Table を拒否し、DLL 越しにも 32 bit 整数が欠けないことを検証する
int test_animation_parameters()
{
    Engine engine;
    auto api = engine.api();
    const cue::GameObject object(api, {11, 2, 0x100000001ULL});
    const auto submit = [&]
    { return object.set_animation_parameter("Weapon", CUE_SCRIPT_ANIMATION_INT, 2147483647.0); };
    CUE_SCRIPT_CHECK(!submit().has_value());
    api.set_animation_parameter = [](void *a_context, CueScriptEntity a_entity, CueScriptString a_name,
                                     std::uint32_t a_kind, double a_value) -> CueScriptStatus
    {
        ++static_cast<Engine *>(a_context)->reports;
        if (a_entity.world != 11 || a_entity.index != 2 || a_entity.generation != 0x100000001ULL ||
            std::string_view(a_name.data, a_name.size) != "Weapon" || a_kind != CUE_SCRIPT_ANIMATION_INT ||
            a_value != 2147483647.0)
        {
            return {1, "Fixture.animation_parameter"};
        }
        return {};
    };
    api.abiVersion = CUE_SCRIPT_ABI_VERSION_26;
    CUE_SCRIPT_CHECK(!submit().has_value());
    api.abiVersion = CUE_SCRIPT_ABI_VERSION;
    api.structSize = offsetof(CueScriptEngineApi, set_animation_parameter);
    CUE_SCRIPT_CHECK(!submit().has_value());
    api.structSize = sizeof(CueScriptEngineApi);
    CUE_SCRIPT_CHECK(!object.set_animation_parameter({}, CUE_SCRIPT_ANIMATION_INT, 0.0).has_value());
    CUE_SCRIPT_CHECK(engine.reports == 0 && submit().has_value() && engine.reports == 1);
    CUE_SCRIPT_CHECK(!object.set_animation_parameter("Weapon", CUE_SCRIPT_ANIMATION_BOOL, 1.0).has_value());
    return 0;
}
} // namespace

/// @brief Engine / GPU を起動せず SDK の ABI と所有権契約を検証する
int main()
{
    if (const int animation = test_animation_parameters(); animation != 0)
    {
        return animation;
    }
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
    if (async != 0)
    {
        return async;
    }
    const auto assets = test_typed_assets();
    if (assets != 0)
    {
        return assets;
    }
    const auto tables = test_tables();
    return tables != 0 ? tables : test_module_entry();
}
