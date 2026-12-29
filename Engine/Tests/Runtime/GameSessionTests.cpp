#include <GameRuntime/GameSession.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Assets/DataTable.h>
#include <Assets/EffectAsset.h>
#include <Assets/ResourceManager.h>
#include <GameRuntime/EffectAudio.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Scene/Scene.h>
#include <Script/DataTable.h>
#include <Script/InputActionMap.h>
#include <Script/Module.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Game Session failed at %d: %s\n", __LINE__, #__VA_ARGS__);                           \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

unsigned g_starts = 0;
unsigned g_stops = 0;
unsigned g_destroys = 0;
unsigned g_uiClicks = 0;
bool g_shouldThrow = false;
bool g_coverButton = false;
std::size_t g_extraWidgets = 0;
std::unique_ptr<cue::ScriptModule> g_module;
constexpr const char *k_script = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";
constexpr const char *k_cube = "9a00d731-7759-424c-9ade-fd086d624551";
constexpr const char *k_bgm = "dec265a9-e3d2-4c3d-8a13-f44bdd1e4ae5";
constexpr const char *k_sfx = "2753689a-ef75-4afb-9909-e12c89a75516";

struct AudioCalls final
{
    cue::AudioScene frame;
    std::vector<float> volumes;
    std::size_t bgmPlays = 0;
    std::size_t sfxPlays = 0;
    unsigned scriptStopsAtDestruction = 0;
};

/// @brief Script の Mixer 設定、起動 BGM、SFX と停止の順序を実デバイスなしで確認する
class TestAudio final : public cue::IAudioSystem
{
  public:
    explicit TestAudio(AudioCalls &a_calls) : m_calls(a_calls)
    {
    }
    ~TestAudio() override
    {
        m_calls.scriptStopsAtDestruction = g_stops;
    }
    /// @brief 既存の再生順チェックに加え、同じ音源の移動では二重再生しない
    cue::Result<void> submit_scene(const cue::AudioScene &a_scene) override
    {
        for (const auto &source : a_scene.emitters)
        {
            if (std::ranges::find(m_calls.frame.emitters, source.id, &cue::AudioEmitter::id) ==
                m_calls.frame.emitters.end())
            {
                auto played = play(source.clipId, source.settings.bus, source.isLooping, source.gain);
                if (!played.has_value())
                {
                    return played;
                }
            }
        }
        m_calls.frame = a_scene;
        return cue::Result<void>::success();
    }
    cue::Result<void> set_volume(cue::AudioBus a_bus, float a_gain) override
    {
        if (a_bus != cue::AudioBus::Bgm)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "TestAudio.bus"});
        }
        m_calls.volumes.push_back(a_gain);
        return cue::Result<void>::success();
    }
    cue::Result<void> play(std::string_view a_id, cue::AudioBus a_bus, bool a_loop, float a_gain) override
    {
        if (a_id == k_bgm && a_bus == cue::AudioBus::Bgm && a_loop && a_gain == 0.5f &&
            m_calls.volumes == std::vector{0.25f})
        {
            ++m_calls.bgmPlays;
        }
        else if (a_id == k_sfx && a_bus == cue::AudioBus::Sfx && !a_loop && a_gain == 0.75f)
        {
            ++m_calls.sfxPlays;
        }
        else
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "TestAudio.play"});
        }
        return cue::Result<void>::success();
    }

  private:
    AudioCalls &m_calls;
};

/// @brief 同じ SDK を使う Play / 製品 Session の Lifecycle と Transform 操作を確認する
class Moving final : public cue::Behaviour
{
  public:
    /// @brief Instance が生成 Module 内で破棄されたことを数える
    ~Moving() override
    {
        ++g_destroys;
    }
    /// @brief 一度だけ開始する
    void start() override
    {
        ++g_starts;
        set_audio_volume(cue::ScriptAudioBus::Bgm, 0.25f);
        // 実行用 Camera は Scene の実体化だけでは選ばれない
        auto camera = find_by_name("Camera");
        if (!camera.has_value())
        {
            throw *camera.try_error();
        }
        auto selected = camera.try_value()->set_main_camera();
        if (!selected.has_value())
        {
            throw *selected.try_error();
        }
    }
    /// @brief 実行例外と所有 Transform 値の読戻しを検証する
    void update() override
    {
        if (g_shouldThrow)
            throw std::runtime_error("session fixture");
        auto pose = transform.get();
        pose.position.x += m_speed * delta_time_seconds();
        transform.set(pose);
        cue::UIStyle style;
        style.radius = 4;
        ui_label({0.05f, 0.05f, 0.2f, 0.08f}, "HP 12 / 20", style);
        ui_bar({0.05f, 0.16f, 0.2f, 0.04f}, 0.6f, style);
        // 同じ場所に装飾を重ねても Button の所有者と入力枠は変わらない
        ui_rect({0, 0, 1, 1}, {0, 0, 0, 0.3f});
        ui_rect_outline({0.05f, 0.23f, 0.2f, 0.08f}, {1, 1, 1, 1}, 2);
        const std::array triangle{cue::math::float2{0.05f, 0.23f}, cue::math::float2{0.25f, 0.23f},
                                  cue::math::float2{0.15f, 0.31f}};
        ui_polygon(triangle, {1, 1, 1, 0.5f});
        const cue::TextureRef panel{"7d1041ee-7bca-4229-a260-a7e0fa4c1eac"};
        ui_image({0.05f, 0.23f, 0.2f, 0.08f}, panel);
        ui_nine_slice({0.05f, 0.23f, 0.2f, 0.08f}, panel, 3, 4, 5, 6);
        // 未設定の Inspector 参照は装飾の枠を消費しない
        ui_image({0.05f, 0.23f, 0.2f, 0.08f}, {});
        for (unsigned i = 0; i < 80; ++i)
        {
            ui_draw_line({-0.1f, 0.27f}, {1, 0.27f}, {1, 1, 1, 0.1f}, 1, i);
        }
        if (g_coverButton)
        {
            ui_label({0.05f, 0.23f, 0.2f, 0.08f}, "Unavailable");
        }
        if (ui_button({0.05f, 0.23f, 0.2f, 0.08f}, "Heal", style))
        {
            ++g_uiClicks;
            play_sound(cue::AudioRef(k_sfx), 0.75f);
        }
        for (std::size_t i = 0; i < g_extraWidgets; ++i)
        {
            ui_label({0.05f, 0.5f, 0.2f, 0.1f}, "Overflow");
        }
    }
    /// @brief World の停止と再呼出しの分離を観測する
    cue::Result<void> stop(cue::GameObject &) override
    {
        ++g_stops;
        return cue::Result<void>::success();
    }
    /// @brief Inspector と共通の型付き設定を受け取る
    cue::Result<void> set_property(std::string_view a_id, const cue::ScriptPropertyValue &a_value) override
    {
        if (a_id != "speed")
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Moving.property"});
        m_speed = static_cast<float>(a_value.number);
        if (m_speed == 123.0f)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Moving.partial_change"});
        }
        return cue::Result<void>::success();
    }

  private:
    float m_speed = 1;
};

/// @brief 実ゲームと同じ Behaviour から移動アニメーションと物理を照会する
class MovementControls final : public cue::Behaviour
{
  public:
    /// @brief Layer で対象を絞り、Sphere、Capsule、Overlap の結果を同じ対象として確認する
    void update() override
    {
        auto display = display_settings();
        display.mode = cue::DisplayMode::Borderless;
        display.aspectWidth = 4;
        display.aspectHeight = 3;
        set_display_settings(display);
        const cue::ScriptPhysicsFilter filter{1u << 8};
        const auto ball = sphere_cast({0, 4, 0}, 0.25f, {0, -1, 0}, 6.0f, filter);
        const auto capsule = capsule_cast({0, 4, 0}, 0.25f, 0.5f, {0, -1, 0}, 6.0f, filter);
        const auto overlap = overlap_box({0, 0, 0}, {1, 1, 1}, filter);
        const auto ray = raycast_filtered({0, 4, 0}, {0, -1, 0}, 6.0f, filter);
        if (!ball || !capsule || !ray || overlap.size() != 1 ||
            ball->entity.index != overlap.front().index || capsule->entity.index != overlap.front().index ||
            ray->entity.index != overlap.front().index ||
            !(capsule->distance < ball->distance && ball->distance < ray->distance))
        {
            throw std::runtime_error("physics query fixture");
        }
        ++m_ticks;
        set_animation_speed(m_ticks == 1 ? 1.0f : 4.0f);
    }

  private:
    unsigned m_ticks = 0;
};

/// @brief 静的登録の C 入口を本番と同じ Adapter へ渡す
CueScriptStatus CUE_SCRIPT_CALL entry(std::uint32_t a_version, CueScriptModuleApi *a_api)
{
    return g_module->get_api(a_version, *a_api);
}

/// @brief 検証用 Camera と Script 付き Cube を所有 Scene として生成する
cue::Result<cue::Scene> scene()
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Session";
    cue::SceneObjectDescriptor cube;
    cube.objectId = k_cube;
    cube.name = "Cube";
    cube.transform = cue::math::floatTransform{};
    cube.mesh = cue::SceneMeshDescriptor{};
    cube.scripts = {{k_script, "test.Moving", 1, true, {}}};
    descriptor.objects.push_back(std::move(cube));
    cue::SceneObjectDescriptor camera;
    camera.objectId = "35f6ad62-88f0-49dc-b067-f318c116eb61";
    camera.name = "Camera";
    camera.transform = cue::math::floatTransform{};
    camera.transform->position = {0, 0, 3};
    camera.camera = cue::SceneCameraDescriptor{};
    camera.audioSource = cue::SceneAudioSourceDescriptor{k_bgm, 0.5f, true, true};
    camera.audioSource->settings.isSpatial = true;
    descriptor.objects.push_back(std::move(camera));
    cue::SceneObjectDescriptor muted;
    muted.objectId = "f80c345d-a697-4e11-9490-3b3923b926c0";
    muted.name = "Inactive audio source";
    muted.isActive = false;
    muted.audioSource = cue::SceneAudioSourceDescriptor{k_bgm, 0.5f, true, true};
    descriptor.objects.push_back(std::move(muted));
    return cue::Scene::create(std::move(descriptor));
}

/// @brief 先行 Script とボタン提出後の Script が読む左入力を X、Y に、発火回数を Z に記録する
template <bool DrawMenu> class UiInputProbe final : public cue::Behaviour
{
  public:
    /// @brief 生の入力と Action の一致、UI 操作中も右ボタンを利用できることを確認する
    void update() override
    {
        using cue::GameMouseButton;
        auto pose = transform.get();
        if constexpr (DrawMenu)
        {
            ui_label({0.05f, 0.05f, 0.2f, 0.08f}, "HP");
            if (ui_button({0.05f, 0.23f, 0.2f, 0.08f}, "Heal"))
            {
                pose.position.z += 1.0f;
            }
            if (ui_button({0.05f, 0.23f, 0.2f, 0.08f}, "Behind"))
            {
                throw std::runtime_error("covered UI button");
            }
        }
        const auto frame = input();
        const auto attack = input_action("Attack");
        if (!frame.has_value() || attack.wasPressed != frame.try_value()->was_pressed(GameMouseButton::Left) ||
            attack.isDown != frame.try_value()->is_down(GameMouseButton::Left) ||
            attack.wasReleased != frame.try_value()->was_released(GameMouseButton::Left) ||
            !frame.try_value()->is_down(GameMouseButton::Right) || !input_button_down("Guard"))
        {
            throw std::runtime_error("game UI input mismatch");
        }
        auto &flags = DrawMenu ? pose.position.y : pose.position.x;
        flags = static_cast<float>(frame.try_value()->buttons[static_cast<std::size_t>(GameMouseButton::Left)]);
        transform.set(pose);
    }
};

/// @brief 前回表示した UI が扱う操作だけを Script の実行順にかかわらずゲーム入力から除く
int test_game_ui_input()
{
    using namespace cue;
    auto module = ScriptModule::create({
        make_script_registration<UiInputProbe<false>>({"test.Attack", "Attack", 1, {}}),
        make_script_registration<UiInputProbe<true>>({"test.Menu", "Menu", 1, {}})});
    CHECK(module.has_value());
    g_module = module.take_value();
    auto source = scene();
    CHECK(source.has_value());
    auto descriptor = source.try_value()->descriptor();
    auto &cube = descriptor.objects.front();
    cube.scripts.front().typeId = "test.Attack";
    cube.scripts.push_back({"fe914f01-07c1-4ff6-8f88-d1d777ea297b", "test.Menu", 1, true, {}});
    auto &button = cube.gameUi.emplace();
    button.kind = GameUiElementKind::Button;
    button.text = "Scene";
    button.offset = {0.05f, 0.23f};
    button.size = {0.75f, 0.08f};
    auto &slider = descriptor.objects[1].gameUi.emplace();
    slider.kind = GameUiElementKind::Slider;
    slider.text = "Volume";
    slider.offset = {0.0f, 0.4f};
    slider.size = {1.0f, 0.1f};
    auto definition = Scene::create(std::move(descriptor));
    auto runtime = RuntimeGameModule::from_static(entry);
    CHECK(definition.has_value() && runtime.has_value());
    InputActionMap actions;
    CHECK(actions.set_bindings("Attack", {{GameMouseButton::Left}}).has_value());
    CHECK(actions.set_bindings("Guard", {{GameMouseButton::Right}}).has_value());
    auto created = GameSession::create(*definition.try_value(), runtime.take_value(), {}, nullptr, {},
                                       std::move(actions));
    CHECK(created.has_value());
    const auto session = created.take_value();
    GameInputState input;
    input.set_captured(true);
    input.set_button(GameMouseButton::Right, true);
    const auto step = [&](std::uint8_t a_left, float a_clicks)
    {
        if (!session->update(std::chrono::milliseconds(1), input.take_frame()).has_value())
        {
            return false;
        }
        const auto pose = session->read_transform(k_cube);
        return pose.has_value() && pose.try_value()->position.x == a_left && pose.try_value()->position.y == a_left &&
               pose.try_value()->position.z == a_clicks;
    };
    const auto displayed = [&](std::string_view a_name, float a_value)
    {
        const auto snapshot = session->snapshot();
        if (!snapshot.has_value())
        {
            return false;
        }
        const auto &widgets = snapshot.try_value()->gameUi;
        const auto found = std::ranges::find(widgets, a_name, &GameUiWidget::text);
        return found != widgets.end() && found->fraction == a_value;
    };
    CHECK(step(0, 0));
    // 即時ボタンと Scene ボタンの重なりでは最前面だけが反応し、外へドラッグしても攻撃しない
    input.set_pointer(0.15f, 0.27f);
    input.set_button(GameMouseButton::Left, true);
    CHECK(step(0, 1));
    CHECK(displayed("Scene", 0.0f));
    input.set_pointer(0.9f, 0.8f);
    CHECK(step(0, 1));
    input.set_button(GameMouseButton::Left, false);
    CHECK(step(0, 1));
    // 同じ Tick で押して離した Scene ボタンも一度だけ反応する
    input.set_pointer(0.65f, 0.27f);
    input.set_button(GameMouseButton::Left, true);
    input.set_button(GameMouseButton::Left, false);
    CHECK(step(0, 1));
    CHECK(displayed("Scene", 1.0f));
    // Slider が先に受けたドラッグを即時ボタンの上で続ける
    input.set_pointer(0.6f, 0.45f);
    input.set_button(GameMouseButton::Left, true);
    CHECK(step(0, 1));
    input.set_pointer(0.15f, 0.27f);
    CHECK(step(0, 1));
    CHECK(displayed("Volume", 0.15f));
    // Slider 解放直後の Label 上の押下はゲームに届き、ボタン上へ動いても保持と解放が届く
    input.set_button(GameMouseButton::Left, false);
    input.set_pointer(0.15f, 0.1f);
    input.set_button(GameMouseButton::Left, true);
    CHECK(step(k_inputDown | k_inputPressed, 1));
    input.set_pointer(0.15f, 0.27f);
    CHECK(step(k_inputDown, 1));
    input.set_button(GameMouseButton::Left, false);
    CHECK(step(k_inputReleased, 1));
    CHECK(session->shutdown().has_value());
    return 0;
}

constexpr const char *k_uiNames = "d537973c-8dfc-4da8-ae6f-2593c4b0896e";

/// @brief 名前表の翻訳を Script の表示関数へ渡し、上限を超える合成文は提出時の診断を確認する
class UiTextProbe final : public cue::Behaviour
{
  public:
    /// @brief 元の表を変更せず、表示に使う単一行と不正入力を区別する
    void update() override
    {
        cue::GameLocalization names(open_table(cue::TableRef<cue::ItemNameRow>{k_uiNames}));
        ui_label({0, 0, 1, 0.1f}, names.text("sword"));
        names.set_language(cue::GameLanguage::English);
        const auto english = names.text("sword");
        (void)ui_button({0, 0.1f, 1, 0.1f}, english);
        ui_label({0, 0.2f, 1, 0.1f}, names.text("hint"));
        const auto object = game_object();
        const auto limit = object.submit_game_ui(CUE_SCRIPT_UI_LABEL, {0, 0, 1, 1}, english + "!");
        const auto invalid = object.submit_game_ui(CUE_SCRIPT_UI_LABEL, {0, 0, 1, 1}, "\xe5\x89");
        if (limit.has_value() || !limit.try_error()->operation.starts_with("Script.game_ui.text_limit") ||
            limit.try_error()->operation.find("1025") == std::string::npos ||
            limit.try_error()->operation.find("1024") == std::string::npos || invalid.has_value() ||
            invalid.try_error()->operation != "Script.game_ui.invalid_utf8" || names.text("hint") != "Line\nBreak")
        {
            throw std::runtime_error("game UI text validation");
        }
    }
};

/// @brief 日本語の 300 バイト、英語の上限値と改行を含む翻訳を共通 Session で確認する
int test_game_ui_text()
{
    using namespace cue;
    auto module = ScriptModule::create({make_script_registration<UiTextProbe>({"test.UiText", "UI Text", 1, {}})});
    CHECK(module.has_value());
    g_module = module.take_value();
    auto source = scene();
    CHECK(source.has_value());
    auto descriptor = source.try_value()->descriptor();
    descriptor.objects.front().scripts.front().typeId = "test.UiText";
    auto definition = Scene::create(std::move(descriptor));
    auto runtime = RuntimeGameModule::from_static(entry);
    CHECK(definition.has_value() && runtime.has_value());
    std::string japanese;
    for (int i = 0; i < 100; ++i)
    {
        japanese += "剣";
    }
    const std::string english(1024, 'A');
    AsyncResourceLoaders loaders;
    loaders.readTexture = [](const AssetId &, std::stop_token)
    { return Result<std::shared_ptr<const TextureResource>>::failure({ErrorCategory::InvalidArgument, "Test.texture"}); };
    loaders.readMaterial = [](const AssetId &, std::stop_token)
    { return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "Test.material"}); };
    loaders.readModel = [](const AssetId &, std::stop_token)
    { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.model"}); };
    loaders.readTables = [&](std::stop_token)
    {
        DataTable names{DataTableKind::ItemNames, {}, true};
        names.rows.push_back({.id = "hint", .text = "説明", .en = "Line\nBreak"});
        names.rows.push_back({.id = "sword", .text = japanese, .en = english});
        std::vector<std::pair<std::string, DataTable>> tables;
        tables.emplace_back(k_uiNames, std::move(names));
        return Result<decltype(tables)>::success(std::move(tables));
    };
    auto resources = ResourceManager::create_for_startup(std::move(loaders));
    CHECK(resources.has_value());
    auto assets = resources.take_value();
    unsigned warnings = 0;
    const auto report = [&](const ScriptDiagnostic &a_diagnostic)
    {
        if (a_diagnostic.severity == 1 && a_diagnostic.typeId == "test.UiText" &&
            a_diagnostic.instanceId == k_script && a_diagnostic.text.starts_with("Script.game_ui.single_line"))
        {
            ++warnings;
        }
    };
    auto created = GameSession::create(*definition.try_value(), runtime.take_value(), report, assets.get());
    CHECK(created.has_value());
    auto session = created.take_value();
    CHECK(session->update(std::chrono::milliseconds(1)).has_value());
    CHECK(session->update(std::chrono::milliseconds(1)).has_value() && warnings == 1);
    const auto snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->gameUi.size() == 3);
    const auto &ui = snapshot.try_value()->gameUi;
    CHECK(ui[0].text == japanese && ui[1].text == english && ui[2].text == "Line Break");
    CHECK(session->shutdown().has_value());
    return 0;
}

/// @brief .cuefx の解決を Session 内で共有し、Tick 経過と不正 Asset を描画境界で確認する
int test_effect_session()
{
    using namespace cue;
    constexpr std::string_view effectId = "a57073d8-0790-4c3a-beb1-57374ca84bb5";
    int reads = 0;
    bool invalid = false;
    EffectPlayback playback;
    ResourceLoaders loaders;
    loaders.readTexture = [](const AssetId &) -> Result<std::shared_ptr<const TextureResource>>
    { return Result<std::shared_ptr<const TextureResource>>::failure({ErrorCategory::InvalidArgument, "Test.texture"}); };
    loaders.readMaterial = [](const AssetId &) -> Result<MaterialAsset>
    { return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "Test.material"}); };
    loaders.readModel = [](const AssetId &) -> Result<ModelData>
    { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.model"}); };
    loaders.readEffect = [&](const AssetId &a_id, std::stop_token) -> Result<EffectAsset>
    {
        ++reads;
        EffectAsset asset;
        asset.assetId = a_id.text();
        auto &emitter = asset.emitters.front();
        emitter.count = invalid ? 0u : 5u;
        emitter.lifetime = 1.0f;
        emitter.playback = playback;
        return Result<EffectAsset>::success(std::move(asset));
    };
    auto resources = ResourceManager::create(std::move(loaders));
    CHECK(resources.has_value());
    auto assets = resources.take_value();
    auto definition = scene();
    CHECK(definition.has_value());
    auto descriptor = definition.try_value()->descriptor();
    descriptor.objects.front().effect = SceneEffectDescriptor{std::string(effectId), true};
    definition = Scene::create(std::move(descriptor));
    CHECK(definition.has_value());
    auto module = RuntimeGameModule::from_static(entry);
    CHECK(module.has_value());
    auto created = GameSession::create(*definition.try_value(), module.take_value(), {}, assets.get());
    CHECK(created.has_value());
    auto session = created.take_value();
    auto snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 1 &&
          snapshot.try_value()->effectEmitters.front().ageSeconds == 0.0f &&
          snapshot.try_value()->animationTimeSeconds == 0.0 && reads == 1);
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && reads == 1);
    CHECK(session->update(std::chrono::milliseconds(250)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 1 &&
          snapshot.try_value()->effectEmitters.front().ageSeconds == 0.25f &&
          snapshot.try_value()->animationTimeSeconds == 0.25 &&
          snapshot.try_value()->effectEmitters.front().origin.x == 0.25f && reads == 1);
    CHECK(session->update(std::chrono::milliseconds(750)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.empty() && reads == 1);
    CHECK(session->shutdown().has_value());

    playback = {0.25f, 0.5f, 8, false};
    module = RuntimeGameModule::from_static(entry);
    CHECK(module.has_value());
    created = GameSession::create(*definition.try_value(), module.take_value(), {}, assets.get());
    CHECK(created.has_value());
    session = created.take_value();
    // 放出が停止した後も、残った粒子を復元するために再生設定と時刻を公開する
    CHECK(session->update(std::chrono::milliseconds(1000)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 1 &&
          snapshot.try_value()->effectEmitters.front().playback == playback &&
          snapshot.try_value()->effectEmitters.front().ageSeconds == 1.0f && reads == 2);
    CHECK(session->update(std::chrono::milliseconds(750)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.empty());
    CHECK(session->shutdown().has_value());

    playback.isLooping = true;
    module = RuntimeGameModule::from_static(entry);
    CHECK(module.has_value());
    created = GameSession::create(*definition.try_value(), module.take_value(), {}, assets.get());
    CHECK(created.has_value());
    session = created.take_value();
    // 以前の 60 秒上限を超えても、開始遅延と残存周期を含む位相を維持する
    CHECK(session->update(std::chrono::milliseconds(120'375)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 1 &&
          snapshot.try_value()->effectEmitters.front().playback == playback &&
          snapshot.try_value()->effectEmitters.front().ageSeconds == 1.375f && reads == 3);
    CHECK(session->shutdown().has_value());

    invalid = true;
    module = RuntimeGameModule::from_static(entry);
    CHECK(module.has_value());
    created = GameSession::create(*definition.try_value(), module.take_value(), {}, assets.get());
    CHECK(created.has_value());
    session = created.take_value();
    snapshot = session->snapshot();
    CHECK(!snapshot.has_value() && reads == 4 && !session->is_running());
    CHECK(!session->shutdown().has_value());
    return 0;
}

/// @brief 先頭からの再生、部分 Loop、階層の非表示と Solo をデバイスなしで検証する
int test_effect_audio_preview()
{
    using namespace cue;
    std::array<EffectEmitterDesc, 5> nodes;
    for (std::uint32_t i = 0; i < nodes.size(); ++i)
    {
        auto &entry = nodes[i];
        entry.node.id = i + 1;
        entry.node.kind = EffectNodeKind::Audio;
        entry.node.assetId = std::to_string(i + 1);
    }
    nodes[1].node.kind = EffectNodeKind::Group;
    nodes[1].node.assetId.clear();
    nodes[1].playback.startDelay = 0.25f;
    nodes[2].node.parentId = 2;
    nodes[2].playback.startDelay = 0.25f;
    nodes[3].playback.startDelay = 0.875f;
    nodes[4].playback.startDelay = 1.0f;
    std::string heard;
    const auto play = [&heard](std::string_view a_id, float) { heard += a_id; };
    CHECK(emit_effect_audio(nodes, {-1.0, 0.0}, {}, play).has_value() && heard == "1");
    // カーソルが停止している時や、Seek で戻しただけの時には発音しない
    heard.clear();
    CHECK(emit_effect_audio(nodes, {0.5, 0.5}, {}, play).has_value() && heard.empty());
    CHECK(emit_effect_audio(nodes, {1.0, 0.0}, {}, play).has_value() && heard.empty());
    // 0.5 秒以上 1 秒未満で折り返す。末尾の 0.875 秒と親遅延込みの 0.5 秒だけを鳴らす
    EffectAudioStep step{0.75, 0.625, 0.5, 1.0};
    CHECK(emit_effect_audio(nodes, step, {}, play).has_value() && heard == "34");
    heard.clear();
    const std::array hidden{2u};
    step.hiddenNodes = hidden;
    CHECK(emit_effect_audio(nodes, step, {}, play).has_value() && heard == "4");
    heard.clear();
    step.hiddenNodes = {};
    step.soloNode = 2;
    CHECK(emit_effect_audio(nodes, step, {}, play).has_value() && heard == "3");
    return 0;
}

/// @brief 実行 Session 内で C ABI を通り、同じ Effect に自身と参照先の両経路から設定する
class EffectControls final : public cue::Behaviour
{
  public:
    /// @brief 自動再生が無効な Scene でも Script から開始できる
    void start() override
    {
        set_audio_volume(cue::ScriptAudioBus::Bgm, 0.25f);
        play_effect();
        set_effect_speed(2.0f);
        set_effect_seed(0xfffffffdu);
        set_effect_parameter("radius", 2.0f);
        game_object_ref().set_effect_parameter("radius", 3.5f);
        const auto object = game_object();
        // 子 Effect 内の Graph 入力も照合し、名前を間違えても既存の上書き値を維持する
        const auto typo = object.set_effect_parameter("Powre", 2.0f);
        if (typo.has_value() || typo.try_error()->category != cue::ErrorCategory::InvalidArgument ||
            typo.try_error()->operation != "Script.effect.unknown_parameter:Powre" ||
            object.clear_effect_parameter("Powre").has_value() ||
            object.set_effect_parameter("power", 2.0f).has_value() ||
            object.set_effect_parameter("unused", 2.0f).has_value() ||
            !object.set_effect_parameter("Power", 2.0f).has_value() ||
            !object.clear_effect_parameter("Power").has_value())
        {
            throw std::runtime_error("effect input validation failed");
        }
        if (object.seek_effect(-1).has_value() || object.set_effect_speed(65.0f).has_value() ||
            object.set_effect_parameter("", 2).has_value() ||
            object.set_effect_parameter("radius", std::numeric_limits<float>::quiet_NaN()).has_value())
        {
            throw std::runtime_error("invalid effect controls accepted");
        }
    }

    /// @brief 前回の表示・音声要求との境界を各 Tick で変える
    void update() override
    {
        switch (++m_tick)
        {
        case 2:
            pause_effect();
            break;
        case 3:
            resume_effect();
            clear_effect_parameter("radius");
            break;
        case 4:
            seek_effect(0.8125);
            break;
        case 5:
            stop_effect();
            break;
        case 6:
            game_object_ref().play_effect();
            break;
        case 8:
            set_effect_speed(0.0f);
            break;
        }
    }

  private:
    unsigned m_tick = 0;
};

/// @brief 先頭・遅延・子 Effect の周期末を通過した時だけ発音し、Seek や Snapshot では重複しない
int test_effect_controls()
{
    using namespace cue;
    using namespace std::chrono_literals;
    constexpr auto k_effect = "39eb73d8-0790-4c3a-beb1-57374ca84bb5";
    constexpr auto k_child = "97b773d8-0790-4c3a-beb1-57374ca84bb5";
    ResourceLoaders loaders;
    loaders.readTexture = [](const AssetId &) -> Result<std::shared_ptr<const TextureResource>>
    { return Result<std::shared_ptr<const TextureResource>>::failure({ErrorCategory::InvalidArgument, "Test.texture"}); };
    loaders.readMaterial = [](const AssetId &) -> Result<MaterialAsset>
    { return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "Test.material"}); };
    loaders.readModel = [](const AssetId &) -> Result<ModelData>
    { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.model"}); };
    unsigned reads = 0;
    loaders.readEffect = [&](const AssetId &a_id, std::stop_token) -> Result<EffectAsset>
    {
        ++reads;
        EffectAsset asset;
        asset.assetId = a_id.text();
        EffectEmitterDesc sound;
        sound.node.kind = EffectNodeKind::Audio;
        sound.node.id = 2;
        sound.node.assetId = k_sfx;
        sound.node.intensity = 0.75f;
        if (asset.assetId == k_child)
        {
            sound.playback.startDelay = 0.875f;
            asset.emitters.front() = sound;
            auto &nested = asset.emitters.emplace_back();
            nested.node.id = 3;
            nested.node.kind = EffectNodeKind::Group;
            auto &parameter = nested.modules.emplace_back();
            parameter.target = EffectTarget::PositionX;
            parameter.source = EffectSource::Graph;
            parameter.parameter = "Power";
            parameter.graph = {{EffectMath::Parameter}};
            auto disconnected = parameter;
            disconnected.parameter = "unused";
            disconnected.graph.push_back({EffectMath::Number});
            nested.modules.push_back(std::move(disconnected));
            return Result<EffectAsset>::success(std::move(asset));
        }
        auto &emitter = asset.emitters.front();
        emitter.node.id = 1;
        emitter.lifetime = 20.0f;
        auto &radius = emitter.modules.emplace_back();
        radius.target = EffectTarget::Size;
        radius.operation = EffectOperation::Set;
        radius.source = EffectSource::Parameter;
        radius.parameter = "radius";
        radius.value = 0.5f;
        asset.emitters.push_back(sound);
        auto &group = asset.emitters.emplace_back();
        group.node.kind = EffectNodeKind::Group;
        group.node.id = 3;
        group.playback.startDelay = 0.125f;
        sound.node.id = 4;
        sound.node.parentId = 3;
        sound.lifetime = 0.5f;
        sound.playback = {0.125f, 0.5f, 0, true};
        asset.emitters.push_back(sound);
        sound.node.id = 5;
        sound.node.isEnabled = false;
        asset.emitters.push_back(sound);
        auto &child = asset.emitters.emplace_back();
        child.node.kind = EffectNodeKind::Effect;
        child.node.id = 6;
        child.node.assetId = k_child;
        child.playback = {0.0f, 1.0f, 0, true};
        return Result<EffectAsset>::success(std::move(asset));
    };
    auto resources = ResourceManager::create(std::move(loaders));
    CHECK(resources.has_value());
    auto assets = resources.take_value();
    auto module = ScriptModule::create({make_script_registration<EffectControls>(
        {"test.EffectControls", "Effect Controls", 1, {}})});
    CHECK(module.has_value());
    g_module = module.take_value();
    auto definition = scene();
    CHECK(definition.has_value());
    auto descriptor = definition.try_value()->descriptor();
    descriptor.objects.front().effect = SceneEffectDescriptor{k_effect, false};
    descriptor.objects.front().scripts.front().typeId = "test.EffectControls";
    definition = Scene::create(std::move(descriptor));
    CHECK(definition.has_value());
    auto runtime = RuntimeGameModule::from_static(entry);
    CHECK(runtime.has_value());
    AudioCalls audio;
    auto created = GameSession::create(*definition.try_value(), runtime.take_value(), {}, assets.get(), {}, {},
                                       std::make_unique<TestAudio>(audio));
    CHECK(created.has_value());
    auto session = created.take_value();
    const auto displayed = [&](float a_age, float a_size)
    {
        auto snapshot = session->snapshot();
        if (!snapshot.has_value() || snapshot.try_value()->effectEmitters.size() != 1)
        {
            return false;
        }
        const auto &value = snapshot.try_value()->effectEmitters.front();
        return value.ageSeconds == a_age && value.size == a_size && value.seed == 0xfffffffdu;
    };
    CHECK(session->update(125ms).has_value() && displayed(0.25f, 3.5f) && displayed(0.25f, 3.5f));
    CHECK(audio.sfxPlays == 2 && reads == 2);
    CHECK(session->update(1s).has_value() && displayed(0.25f, 3.5f) && audio.sfxPlays == 2);
    CHECK(session->update(125ms).has_value() && displayed(0.5f, 0.5f) && audio.sfxPlays == 2);
    CHECK(session->update(125ms).has_value() && displayed(1.0625f, 0.5f) && audio.sfxPlays == 3);
    CHECK(session->update(125ms).has_value());
    const auto stopped = session->snapshot();
    CHECK(stopped.has_value() && stopped.try_value()->effectEmitters.empty() && audio.sfxPlays == 3);
    CHECK(session->update(125ms).has_value() && displayed(0.25f, 0.5f) && audio.sfxPlays == 5);
    CHECK(session->update(4s).has_value() && displayed(8.25f, 0.5f) && audio.sfxPlays == 7);
    CHECK(session->update(1s).has_value() && displayed(8.25f, 0.5f) && audio.sfxPlays == 7);
    CHECK(reads == 2 && session->shutdown().has_value());
    return 0;
}

/// @brief 同じ定義を共有する二体の入力・時計を分離し、優先度・割込み・Exit Time を確認する
int test_animation_controller()
{
    using kind = cue::AnimationParameterKind;
    using comparison = cue::AnimationComparison;
    cue::AnimationController data;
    data.id = k_script;
    data.name = "Player";
    data.parameters = {{"Direction"}, {"Speed"}, {"Mode", kind::Int}, {"Ready", kind::Bool}, {"Jump", kind::Trigger}};
    data.states = {{"Idle"}, {"Move", 1, 1.0f, true, 0, 1, {{1, 0, 0}, {2, 1, 0}, {3, 0, 1}}},
                   {"Jump", 4, 2.0f, false}};
    data.transitions = {
        {0, 2, 0.25f, 0, true, -1, {{3, comparison::Equal, 1}}},
        {0, 1, 0.5f, 2, true, -1,
         {{0, comparison::Greater, 0}, {2, comparison::Equal, 5}, {3, comparison::Equal, 1}}},
        {1, 0, 0.1f, 1, true, -1, {}},
        {1, 2, 0.25f, 3, false, -1, {{4, comparison::Equal, 1}}},
        {2, 0, 0.0f, 5, true, 0.25f, {}}};
    const auto definition = std::make_shared<const cue::AnimationController>(data);
    cue::MeshRendererComponent first;
    cue::MeshRendererComponent second;
    CHECK(first.set_mesh_id(k_cube).has_value() && second.set_mesh_id(k_cube).has_value());
    CHECK(first.configure_controller(definition).has_value() && second.configure_controller(definition).has_value());
    CHECK(!first.set_animation_parameter("Mode", kind::Int, 5.5).has_value());
    CHECK(!first.set_animation_parameter("Mode", kind::Bool, 1).has_value());
    CHECK(!first.set_animation_parameter("Missing", kind::Float, 1).has_value());
    CHECK(first.set_animation_parameter("Direction", kind::Float, 0.5).has_value());
    CHECK(first.set_animation_parameter("Mode", kind::Int, 5).has_value());
    CHECK(first.set_animation_parameter("Ready", kind::Bool, 1).has_value());
    CHECK(first.advance_animation(0.125).has_value() && first.controller_state() == 1);
    CHECK(second.advance_animation(0.01).has_value() && second.controller_state() == 0);
    CHECK(second.animation_parameter(0) == 0.0 && second.animation()->elapsedSeconds == 0.01);
    const auto firstPose = first.animation()->motion.blend;
    CHECK(firstPose && *firstPose == cue::AnimationBlendSamples{{1, 0.5f}, {2, 0.5f}});
    CHECK(first.advance_animation(0.125).has_value() && first.controller_state() == 1);
    CHECK(first.animation()->motion.blend == firstPose);
    CHECK(first.set_animation_parameter("Direction", kind::Float, 0).has_value());
    CHECK(first.set_animation_parameter("Speed", kind::Float, 1).has_value());
    CHECK(first.advance_animation(0.125).has_value());
    const auto moved = first.animation()->motion.blend;
    CHECK(moved && *moved == cue::AnimationBlendSamples{{3, 1.0f}} && moved != firstPose);
    CHECK(first.set_animation_parameter("Jump", kind::Trigger, 1).has_value());
    CHECK(first.advance_animation(0.125).has_value() && first.controller_state() == 2);
    CHECK(first.animation_parameter(4) == 0.0 && first.needs_animation_duration());
    const auto interrupted = first.animation()->interruptedPose;
    CHECK(interrupted && interrupted->size() == 2 && interrupted->back().blend == moved);
    CHECK(first.advance_animation(0.125, 1.0f).has_value() && first.controller_state() == 2);
    CHECK(first.advance_animation(0.125).has_value() && first.controller_state() == 2);
    CHECK(first.advance_animation(0.125, 4.0f).has_value() && first.controller_state() == 2);
    CHECK(first.advance_animation(0.125, 4.0f).has_value() && first.controller_state() == 0);
    CHECK(!first.animation()->motion.blend && !first.animation()->motion.fromBlend);
    CHECK(second.controller_state() == 0 && !second.animation()->motion.blend);
    data.states[1].points[0] = data.states[1].points[1];
    CHECK(!cue::is_valid_animation_controller(data));
    data = *definition;
    data.transitions.back().conditions.push_back({42});
    CHECK(!cue::is_valid_animation_controller(data));
    data = *definition;
    data.states[0].name = "Move";
    CHECK(!first.configure_controller(std::make_shared<const cue::AnimationController>(data)).has_value());
    CHECK(first.animation_parameter(2) == 5.0);
    return 0;
}

/// @brief 保存データから Session を起動し、Script API から描画の Clip が切り替わることを確認する
int test_locomotion_session()
{
    using namespace std::chrono_literals;
    // 手動単発は速度が変わっても完了まで保ち、同一速度域・別速度域ともに適切な移動ループへ戻す
    cue::MeshRendererComponent controlled;
    CHECK(controlled.set_mesh_id(k_cube).has_value() && controlled.configure_locomotion({}).has_value());
    CHECK(controlled.play_animation(3, 0, 1, false, 0).has_value());
    controlled.advance_animation(0.5, 1.0f);
    CHECK(controlled.animation()->playback.clip == 3);
    controlled.advance_animation(0.5, 1.0f);
    CHECK(controlled.animation()->playback.isLooping && controlled.animation()->playback.clip == 0);
    CHECK(controlled.play_animation(3, 0.25f, 2, false, 0).has_value());
    CHECK(controlled.set_animation_speed(5.0f).has_value());
    controlled.advance_animation(0.25, 1.0f);
    CHECK(controlled.animation()->playback.clip == 3);
    controlled.advance_animation(0.25, 1.0f);
    CHECK(controlled.animation()->playback.clip == 2 && controlled.animation()->elapsedSeconds == 0.125);
    auto module = cue::ScriptModule::create({cue::make_script_registration<MovementControls>(
        {"test.MovementControls", "Movement Controls", 1, {}})});
    CHECK(module.has_value());
    g_module = module.take_value();
    auto definition = scene();
    CHECK(definition.has_value());
    auto descriptor = definition.try_value()->descriptor();
    auto &actor = descriptor.objects.front();
    actor.mesh->assetId = "d2df3714-e31d-4b90-b779-b39c23f550cb";
    actor.mesh->locomotion.emplace();
    actor.scripts.front().typeId = "test.MovementControls";
    actor.collider.emplace();
    auto &target = descriptor.objects[1];
    target.transform->position = {};
    target.collider.emplace().layer = 8;
    auto authored = cue::Scene::create(std::move(descriptor));
    CHECK(authored.has_value());
    const auto saved = authored.try_value()->serialize();
    CHECK(saved.has_value());
    const auto loaded = cue::Scene::parse(*saved.try_value());
    CHECK(loaded.has_value());
    auto runtime = cue::RuntimeGameModule::from_static(entry);
    CHECK(runtime.has_value());
    cue::ScriptDisplayState display{{1920, 1080, 120}};
    auto created = cue::GameSession::create(*loaded.try_value(), runtime.take_value(), {}, nullptr, {}, {}, {}, &display);
    CHECK(created.has_value());
    const auto session = created.take_value();
    auto snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.size() == 1 &&
          snapshot.try_value()->objects.front().animation->playback.clip == 0);
    CHECK(session->update(250ms).has_value());
    CHECK(display.revision == 1 && display.settings.mode == cue::DisplayMode::Borderless &&
          display.settings.width == 1920 && display.settings.maxFps == 120 && display.settings.aspectWidth == 4);
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.front().animation->playback.clip == 1);
    CHECK(session->update(250ms).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.front().animation->playback.clip == 2);
    CHECK(session->shutdown().has_value());
    return 0;
}
/// @brief 同じ Kinematic が床、斜面、段差を横切り、ループ中も壁で停止することを実際の Jolt で確認する
int test_rig_session()
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto skin = std::make_shared<SkinnedMeshData>();
    skin->joints.resize(7);
    skin->joints[0].name = "Hips";
    skin->joints[0].restPose.position.y = 1.0f;
    for (std::size_t i = 1; i < 7; ++i)
    {
        auto &bone = skin->joints[i];
        bone.name = "Bone" + std::to_string(i);
        bone.parent = i == 4 ? 0 : static_cast<std::int32_t>(i - 1);
        if (i == 1 || i == 4)
        {
            bone.restPose.position.z = i == 1 ? -0.15f : 0.15f;
        }
        else
        {
            bone.restPose.position.y = -0.5f;
        }
    }
    skin->clips.push_back({"Walk", 0.5f, std::vector<AnimationTrackDesc>(7)});
    skin->clips.front().tracks[0].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}, {0.5f, {0.5f, 1.0f, 0.0f}}};
    skin->vertices.resize(3);
    for (auto &vertex : skin->vertices)
    {
        vertex.weights[0] = 1.0f;
    }
    MeshDescriptor mesh;
    mesh.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    mesh.indices = std::vector<std::uint16_t>{0, 1, 2};
    mesh.skin = skin;
    auto geometry = MeshData::create(std::move(mesh));
    CHECK(geometry.has_value());
    auto model = std::make_shared<ModelResource>();
    model->asset.assetId = "d2df3714-e31d-4b90-b779-b39c23f550cb";
    model->asset.isSkinned = true;
    model->mesh = std::make_shared<MeshData>(geometry.take_value());
    SceneLoadingConfig config;
    config.startupModels.push_back(model);
    ResourceLoaders loaders;
    loaders.readTexture = [](const AssetId &) -> Result<std::shared_ptr<const TextureResource>>
    { return Result<std::shared_ptr<const TextureResource>>::failure({ErrorCategory::InvalidArgument, "Test.texture"}); };
    loaders.readMaterial = [](const AssetId &) -> Result<MaterialAsset>
    { return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "Test.material"}); };
    loaders.readModel = [](const AssetId &) -> Result<ModelData>
    { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.model"}); };
    auto resources = ResourceManager::create(std::move(loaders));
    CHECK(resources.has_value());
    auto source = scene();
    CHECK(source.has_value());
    auto descriptor = source.try_value()->descriptor();
    auto &actor = descriptor.objects.front();
    actor.scripts.clear();
    actor.mesh->assetId = model->asset.assetId;
    auto rig = std::make_shared<AnimationRig>();
    rig->rootMotion = 0;
    rig->ankles = std::array<std::uint16_t, 2>{3, 6};
    rig->soleHeight = 0.0f;
    rig->fadeSeconds = 0.1f;
    actor.mesh->animation.emplace().rig = rig;
    auto &collider = actor.collider.emplace();
    collider.halfExtents = {0.1f, 0.3f, 0.1f};
    collider.offset.y = 0.7f;
    actor.rigidBody = SceneRigidBodyDescriptor{SceneRigidBodyMotion::Kinematic, 1.0f, false};
    const auto box = [&](const char *a_id, math::float3 a_center, math::float3 a_extents)
    {
        auto &object = descriptor.objects.emplace_back();
        object.objectId = a_id;
        object.name = "Test surface";
        object.transform.emplace().position = a_center;
        object.collider.emplace().halfExtents = a_extents;
    };
    box("91c42ba9-0dd2-41b6-bcca-478b8a3a1901", {0, -0.1f, 0}, {0.35f, 0.1f, 1});
    box("91c42ba9-0dd2-41b6-bcca-478b8a3a1902", {0.6f, 0.1f, 0}, {0.25f, 0.1f, 1});
    box("91c42ba9-0dd2-41b6-bcca-478b8a3a1903", {1.15f, 0.04f, 0}, {0.28f, 0.05f, 1});
    auto tilt = math::rotation_axis_angle(math::float3{0, 0, 1}, 0.2f);
    CHECK(tilt.has_value());
    descriptor.objects.back().transform->rotation = tilt.take_value();
    box("91c42ba9-0dd2-41b6-bcca-478b8a3a1904", {2, 0.7f, 0}, {0.1f, 0.5f, 1});
    // 初回 50 ms で Root Motion が 5 cm 進む。2.5 cm 先の壁で、足 IK の問い合わせ前に止める
    {
        auto initial = descriptor;
        initial.objects.back().transform->position.x = 0.225f;
        auto nearWall = Scene::create(std::move(initial));
        auto module = RuntimeGameModule::from_static(entry);
        CHECK(nearWall.has_value() && module.has_value());
        SceneLoadingConfig firstStep;
        firstStep.startupModels.push_back(model);
        auto first = GameSession::create(*nearWall.try_value(), module.take_value(), {},
                                         resources.try_value()->get(), std::move(firstStep));
        CHECK(first.has_value());
        auto simulation = first.take_value();
        CHECK(simulation->update(50ms).has_value());
        auto snapshot = simulation->snapshot();
        CHECK(snapshot.has_value() && snapshot.try_value()->objects.size() == 1);
        const auto x = snapshot.try_value()->objects.front().world.values[3][0];
        CHECK(x > 0.02f && x <= 0.0251f);
        CHECK(simulation->shutdown().has_value());
    }
    auto definition = Scene::create(std::move(descriptor));
    CHECK(definition.has_value());
    auto runtime = RuntimeGameModule::from_static(entry);
    CHECK(runtime.has_value());
    auto created = GameSession::create(*definition.try_value(), runtime.take_value(), {}, resources.try_value()->get(),
                                       std::move(config));
    CHECK(created.has_value());
    auto session = created.take_value();
    bool flat = false;
    bool step = false;
    bool slope = false;
    bool leftGround = false;
    float previous = 0.0f;
    for (int frame = 0; frame < 180; ++frame)
    {
        CHECK(session->update(16666667ns).has_value());
        auto snapshot = session->snapshot();
        CHECK(snapshot.has_value() && snapshot.try_value()->objects.size() == 1);
        const auto &object = snapshot.try_value()->objects.front();
        CHECK(object.animation && object.animation->motion.feet);
        const auto x = object.world.values[3][0];
        CHECK(x >= previous - 0.001f && x <= previous + 0.04f);
        const auto &foot = (*object.animation->motion.feet)[0];
        flat |= x < 0.3f && foot.weight == 1.0f && std::abs(foot.offset[1]) < 0.001f;
        step |= x < 0.85f && foot.offset[1] > 0.18f;
        slope |= x > 0.9f && std::abs(foot.normal[0]) > 0.15f;
        leftGround |= x > 1.6f && foot.weight == 0.0f;
        previous = x;
    }
    std::printf("Rig Jolt: flat=%d step=%d slope=%d offGround=%d wall=%.4f\n",
                flat, step, slope, leftGround, previous);
    CHECK(flat && step && slope && leftGround);
    CHECK(previous > 1.75f && previous <= 1.81f);
    CHECK(session->shutdown().has_value());
    return 0;
}
} // namespace

/// @brief 更新・抽出・設定変更・異常停止・Owner と Script 回収を実行 Session 単位で確認する
int main()
{
    auto module = cue::ScriptModule::create({cue::make_script_registration<Moving>(
        {"test.Moving", "Moving", 1, {{"speed", "Speed", cue::ScriptPropertyKind::Number, 1, false}}})});
    CHECK(module.has_value());
    g_module = module.take_value();
    auto definition = scene();
    CHECK(definition.has_value());
    auto runtimeModule = cue::RuntimeGameModule::from_static(entry);
    CHECK(runtimeModule.has_value());
    AudioCalls audio;
    unsigned uiWarnings = 0;
    const auto report = [&](const cue::ScriptDiagnostic &a_diagnostic)
    {
        if (a_diagnostic.severity == 1 && a_diagnostic.text.starts_with("GameSession.game_ui.capacity"))
        {
            ++uiWarnings;
        }
    };
    auto created = cue::GameSession::create(*definition.try_value(), runtimeModule.take_value(), report, nullptr, {}, {},
                                            std::make_unique<TestAudio>(audio));
    CHECK(created.has_value());
    auto session = created.take_value();
    CHECK(g_starts == 1 && session->completed_ticks() == 0);
    CHECK(audio.bgmPlays == 1 && audio.sfxPlays == 0);
    CHECK(audio.frame.emitters.size() == 1 && audio.frame.emitters[0].pose.position[2] == 3.0f);
    CHECK(audio.frame.listener.position[2] == 3.0f);
    auto initial = session->snapshot();
    CHECK(initial.has_value() && initial.try_value()->camera && initial.try_value()->objects.size() == 1);
    CHECK(initial.try_value()->gameUi.empty());
    CHECK(initial.try_value()->objects.front().world.values[3][0] == 0);
    // 再生中にカメラを移動しても追従するリスナーと音源が同じ位置を読み、ループを再発音しない
    cue::math::floatTransform movedCamera;
    movedCamera.position = {1.0f, 0.0f, 3.0f};
    CHECK(session->set_transform("35f6ad62-88f0-49dc-b067-f318c116eb61", movedCamera).has_value());
    bool rejectedThread = false;
    std::thread wrong(
        [&]()
        {
            auto updated = session->update(std::chrono::seconds(1));
            rejectedThread = !updated.has_value();
        });
    wrong.join();
    CHECK(rejectedThread && session->completed_ticks() == 0);
    cue::GameInputFrame input;
    input.isCaptured = true;
    input.hasPointer = true;
    input.pointerX = 0.15f;
    input.pointerY = 0.27f;
    CHECK(session->update(std::chrono::seconds(1), input).has_value());
    auto snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.front().world.values[3][0] == 1);
    CHECK(audio.frame.emitters.size() == 1 && audio.frame.emitters[0].pose.position[0] == 1.0f);
    CHECK(audio.frame.listener.position[0] == 1.0f && audio.bgmPlays == 1);
    const auto &ui = snapshot.try_value()->gameUi;
    CHECK(ui.size() == 3 && ui[0].text == "HP 12 / 20" && ui[1].kind == cue::GameUiKind::Bar &&
          ui[1].fraction == 0.6f && ui[2].isHovered && g_uiClicks == 0);
    // 失効した Inspector の要求と未知の項目を拒否しても、正しい再送は受理する
    CHECK(!session->set_property(k_cube, "missing", {"speed", cue::ScriptPropertyKind::Number, 3, false}).has_value());
    CHECK(session->is_running());
    CHECK(!session->set_property(k_cube, k_script, {"unknown", cue::ScriptPropertyKind::Number, 3, false}).has_value());
    CHECK(session->is_running());
    CHECK(session->set_property(k_cube, k_script, {"speed", cue::ScriptPropertyKind::Number, 2, false}).has_value());
    // Tick の直前にカーソルが離れても、押下時点の Game View 座標を使う
    const auto left = static_cast<std::size_t>(cue::GameMouseButton::Left);
    input.buttons[left] = cue::k_inputDown | cue::k_inputPressed;
    input.hasPointerPress = true;
    input.pointerPressX = input.pointerX;
    input.pointerPressY = input.pointerY;
    input.pointerY = 0.1f;
    CHECK(session->update(std::chrono::seconds(1), input).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.front().world.values[3][0] == 3);
    CHECK(snapshot.try_value()->gameUi.size() == 3 && !snapshot.try_value()->gameUi[2].isHovered && g_uiClicks == 1);
    CHECK(session->completed_ticks() == 2);
    CHECK(audio.sfxPlays == 1);
    input.buttons[left] = cue::k_inputDown;
    input.hasPointerPress = false;
    CHECK(session->update(std::chrono::nanoseconds(1), input).has_value() && g_uiClicks == 1);
    // 登録順が変わった Tick は誤発火を防ぎ、次の Tick は装飾用 Label を透過して押下する
    g_coverButton = true;
    input.buttons[left] = cue::k_inputDown | cue::k_inputPressed;
    input.hasPointerPress = true;
    input.pointerY = input.pointerPressY;
    CHECK(session->update(std::chrono::nanoseconds(1), input).has_value() && g_uiClicks == 1);
    CHECK(session->update(std::chrono::nanoseconds(1), input).has_value() && g_uiClicks == 2);
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->gameUi.size() == 4);
    CHECK(snapshot.try_value()->gameUi.back().isHovered);
    auto pose = session->read_transform(k_cube);
    CHECK(pose.has_value() && pose.try_value()->position.x == 3);
    auto requested = *pose.try_value();
    requested.position.x = 10;
    CHECK(!session->set_transform("missing", requested).has_value() && session->is_running());
    CHECK(session->set_transform(k_cube, requested).has_value());
    CHECK(pose.try_value()->position.x == 3);
    auto afterEdit = session->read_transform(k_cube);
    CHECK(afterEdit.has_value() && afterEdit.try_value()->position.x == 10);
    // 連続して UI があふれても起動中の Session を停止せず、超過中の警告は一度だけ送る
    g_extraWidgets = cue::k_maxGameUiWidgets;
    CHECK(session->update(std::chrono::milliseconds(1)).has_value());
    CHECK(session->update(std::chrono::milliseconds(1)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->gameUi.size() == cue::k_maxGameUiWidgets && uiWarnings == 1);
    const auto &decorations = snapshot.try_value()->gameUiShapes;
    CHECK(decorations.size() == 85 && decorations.back().layer == 79);
    CHECK(decorations[2].points.size() == 3 && decorations[3].color == std::array{1.f, 1.f, 1.f, 1.f});
    CHECK(decorations[4].slices == std::array{3.f, 4.f, 5.f, 6.f});
    g_extraWidgets = 0;
    CHECK(definition.try_value()->descriptor().objects.front().transform->position.x == 0);
    CHECK(session->shutdown().has_value() && session->shutdown().has_value());
    CHECK(g_stops == 1 && g_destroys == 1 && !session->is_running());
    CHECK(audio.scriptStopsAtDestruction == 1);
    CHECK(!session->update(std::chrono::seconds(1)).has_value());
    CHECK(!session->snapshot().has_value());
    runtimeModule = cue::RuntimeGameModule::from_static(entry);
    CHECK(runtimeModule.has_value());
    created = cue::GameSession::create(*definition.try_value(), runtimeModule.take_value());
    CHECK(created.has_value());
    session = created.take_value();
    g_shouldThrow = true;
    CHECK(!session->update(std::chrono::seconds(1)).has_value());
    CHECK(!session->is_running() && !session->snapshot().has_value());
    CHECK(!session->shutdown().has_value());
    CHECK(g_stops == 2 && g_destroys == 2);
    g_shouldThrow = false;

    // 各 40 件なら個々は上限内。合算時は Scene 側の全件を残し、Script の末尾だけを省く
    auto mixed = definition.try_value()->descriptor();
    for (unsigned index = 0; index < 40; ++index)
    {
        cue::SceneObjectDescriptor label;
        label.objectId = "be735d90-ab45-4cc9-a999-0000000000" + std::to_string(10 + index);
        label.name = "Label";
        label.gameUi.emplace().text = "Authored";
        mixed.objects.push_back(std::move(label));
    }
    auto authored = cue::Scene::create(std::move(mixed));
    CHECK(authored.has_value());
    runtimeModule = cue::RuntimeGameModule::from_static(entry);
    CHECK(runtimeModule.has_value());
    created = cue::GameSession::create(*authored.try_value(), runtimeModule.take_value(), report);
    CHECK(created.has_value());
    session = created.take_value();
    g_extraWidgets = 36;
    CHECK(session->update(std::chrono::milliseconds(1)).has_value());
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->gameUi.size() == cue::k_maxGameUiWidgets && uiWarnings == 2);
    for (std::size_t i = cue::k_maxGameUiWidgets - 40; i < cue::k_maxGameUiWidgets; ++i)
    {
        CHECK(snapshot.try_value()->gameUi[i].text == "Authored");
    }
    g_extraWidgets = 0;
    // Setter が部分的に状態を書き換えた後の失敗では、従来通り継続を拒否する
    CHECK(!session->set_property(k_cube, k_script, {"speed", cue::ScriptPropertyKind::Number, 123, false}).has_value());
    CHECK(!session->is_running() && !session->shutdown().has_value());
    const int effect = test_effect_session();
    if (effect != 0)
    {
        return effect;
    }
    const int uiInput = test_game_ui_input();
    if (uiInput != 0)
    {
        return uiInput;
    }
    const int uiText = test_game_ui_text();
    if (uiText != 0)
    {
        return uiText;
    }
    const int controls = test_effect_controls();
    if (controls != 0)
    {
        return controls;
    }
    const int preview = test_effect_audio_preview();
    if (preview != 0)
    {
        return preview;
    }
    const int controllerTest = test_animation_controller();
    if (controllerTest != 0)
    {
        return controllerTest;
    }
    const int locomotion = test_locomotion_session();
    return locomotion != 0 ? locomotion : test_rig_session();
}
