#include <GameRuntime/GameSession.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <Assets/EffectAsset.h>
#include <Assets/ResourceManager.h>
#include <Scene/Scene.h>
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
std::unique_ptr<cue::ScriptModule> g_module;
constexpr const char *k_script = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";
constexpr const char *k_cube = "9a00d731-7759-424c-9ade-fd086d624551";
constexpr const char *k_bgm = "dec265a9-e3d2-4c3d-8a13-f44bdd1e4ae5";
constexpr const char *k_sfx = "2753689a-ef75-4afb-9909-e12c89a75516";

struct AudioCalls final
{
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
        ui_label({0.05f, 0.05f, 0.2f, 0.08f}, "HP 12 / 20");
        ui_bar({0.05f, 0.16f, 0.2f, 0.04f}, 0.6f);
        if (g_coverButton)
        {
            ui_label({0.05f, 0.23f, 0.2f, 0.08f}, "Unavailable");
        }
        if (ui_button({0.05f, 0.23f, 0.2f, 0.08f}, "Heal"))
        {
            ++g_uiClicks;
            play_sound(cue::AudioRef(k_sfx), 0.75f);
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
        return cue::Result<void>::success();
    }

  private:
    float m_speed = 1;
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
    descriptor.objects.push_back(std::move(camera));
    cue::SceneObjectDescriptor muted;
    muted.objectId = "f80c345d-a697-4e11-9490-3b3923b926c0";
    muted.name = "Inactive audio source";
    muted.isActive = false;
    muted.audioSource = cue::SceneAudioSourceDescriptor{k_bgm, 0.5f, true, true};
    descriptor.objects.push_back(std::move(muted));
    return cue::Scene::create(std::move(descriptor));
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
    auto created = cue::GameSession::create(*definition.try_value(), runtimeModule.take_value(), {}, nullptr, {}, {},
                                            std::make_unique<TestAudio>(audio));
    CHECK(created.has_value());
    auto session = created.take_value();
    CHECK(g_starts == 1 && session->completed_ticks() == 0);
    CHECK(audio.bgmPlays == 1 && audio.sfxPlays == 0);
    auto initial = session->snapshot();
    CHECK(initial.has_value() && initial.try_value()->camera && initial.try_value()->objects.size() == 1);
    CHECK(initial.try_value()->gameUi.empty());
    CHECK(initial.try_value()->objects.front().world.values[3][0] == 0);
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
    const auto &ui = snapshot.try_value()->gameUi;
    CHECK(ui.size() == 3 && ui[0].text == "HP 12 / 20" && ui[1].kind == cue::GameUiKind::Bar &&
          ui[1].fraction == 0.6f && ui[2].isHovered && g_uiClicks == 0);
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
    // 押下後に配置が変わり、前面の Label が Button を覆う場合はどちらの Tick でも発火しない
    g_coverButton = true;
    input.buttons[left] = cue::k_inputDown | cue::k_inputPressed;
    input.hasPointerPress = true;
    input.pointerY = input.pointerPressY;
    CHECK(session->update(std::chrono::nanoseconds(1), input).has_value() && g_uiClicks == 1);
    CHECK(session->update(std::chrono::nanoseconds(1), input).has_value() && g_uiClicks == 1);
    snapshot = session->snapshot();
    CHECK(snapshot.has_value() && snapshot.try_value()->gameUi.size() == 4);
    CHECK(!snapshot.try_value()->gameUi.back().isHovered);
    auto pose = session->read_transform(k_cube);
    CHECK(pose.has_value() && pose.try_value()->position.x == 3);
    auto requested = *pose.try_value();
    requested.position.x = 10;
    CHECK(!session->set_transform("missing", requested).has_value() && session->is_running());
    CHECK(session->set_transform(k_cube, requested).has_value());
    CHECK(pose.try_value()->position.x == 3);
    auto afterEdit = session->read_transform(k_cube);
    CHECK(afterEdit.has_value() && afterEdit.try_value()->position.x == 10);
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
    return test_effect_session();
}
