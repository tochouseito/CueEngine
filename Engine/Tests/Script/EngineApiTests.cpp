#include <GameRuntime/GameSession.h>

#include <chrono>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <Script/EngineApi.h>
#include <Script/ModuleEntry.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

cue::ScriptRegistration CueScriptRegister_EngineApiProbe();
CUE_DEFINE_SCRIPT_MODULE(CueScriptRegister_EngineApiProbe())

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Engine API test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                  \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 実ユーザーの保存領域へ触れないよう、Play と製品で共通の一時 Root を使う
class ProfileFiles final : public cue::tests::FileSystemProbe
{
  public:
    /// @brief 試験用の FileSystem と Root を Session より長く借用する
    explicit ProfileFiles(cue::tests::TemporaryFiles &a_temp) : FileSystemProbe(*a_temp.files), m_root(a_temp.root)
    {
    }

    /// @brief Project と Domain に応じた子 Directory の作成は製品と同じ処理に任せる
    cue::Result<cue::Path> local_data_directory() override
    {
        return cue::Result<cue::Path>::success(m_root);
    }

  private:
    cue::Path m_root;
};

/// @brief 未検証の保存値をゲーム状態に反映する前に、診断で拒否したかを確かめる
template <class Check> bool rejected(Check a_check, std::string_view a_expected)
{
    try
    {
        a_check();
    }
    catch (const cue::Error &error)
    {
        return error.category == cue::ErrorCategory::InvalidArgument && error.operation == a_expected;
    }
    return false;
}

/// @brief 実際の生成 Script と構造確定を通して、保存先だけが異なる両 Host の結果を比較する
int run(cue::IFileSystem &a_files, const cue::Scene &a_scene, cue::SaveDomain a_domain)
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto runtime = RuntimeGameModule::from_static(CueScriptGetModule);
    CHECK(runtime.has_value());
    ScriptDisplayState display;
    std::string message;
    auto created = GameSession::create(
        a_scene, runtime.take_value(),
        [&](const ScriptDiagnostic &a_diagnostic)
        {
            if (a_diagnostic.typeId == "test.EngineApiProbe")
            {
                message = a_diagnostic.text;
            }
        },
        nullptr, {}, {}, {}, &display, {&a_files, "525922fd-dd88-4078-a48d-3104af282000", a_domain});
    CHECK(created.has_value());
    auto game = created.take_value();
    for (int index = 0; index < 5; ++index)
    {
        auto updated = game->update(16ms);
        if (!updated.has_value())
        {
            std::fprintf(stderr, "tick %d: %s\n", index, updated.try_error()->operation.c_str());
        }
        CHECK(updated.has_value());
    }
    CHECK(message == "engine-api-ok");
    CHECK(game->shutdown().has_value());
    return 0;
}
} // namespace

/// @brief 同じ Project ID の Play と製品で、別々のスロットへ同じデータを往復する
int main()
{
    using namespace cue;
    CHECK(rejected([] { (void)script::append_byte({}, 256); }, "Script.save_byte"));
    CHECK(rejected([] { (void)script::read_number<float>({}, 0); }, "Script.save_offset"));
    CHECK(rejected([] { (void)script::read_byte({}, -1); }, "Script.save_offset"));
    CHECK(rejected([] { (void)script::check_save_size(64u * 1024u * 1024u + 1u); }, "Script.save_size"));
    CHECK(rejected([] { (void)script::clamp_to_int(std::numeric_limits<double>::infinity(), 0, 1); },
                   "Script.integer_range"));
    CHECK(rejected([] { (void)script::ui_line("short", 2); }, "Script.ui_line"));
    tests::TemporaryFiles temp;
    CHECK(temp.isCreated);
    ProfileFiles files(temp);
    SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Engine API";
    SceneObjectDescriptor hero;
    hero.objectId = "9a00d731-7759-424c-9ade-fd086d624551";
    hero.name = "Hero";
    hero.transform.emplace();
    hero.transform->position.x = 10.0f;
    auto &path = hero.spline.emplace();
    path.points = {{{0, 0, 0}}, {{10, 0, 0}}};
    path.motion.markers = {{"Entry", 3}};
    // 表示名が一致しても ID と時計が異なる二つの演出を個別に制御する
    descriptor.timelines = {
        {"33300000-0000-4000-8000-000000000001", "Intro", TimelineClock::Seconds, 0.1, {},
         {{"33300000-0000-4000-8000-000000000002", "Cue", {},
           {{"33300000-0000-4000-8000-000000000003", "Start", TimelineEventKind::Signal, 0},
            {"33300000-0000-4000-8000-000000000004", "Range", TimelineEventKind::Signal, 0.02, 0.04}}}}},
        {"33300000-0000-4000-8000-000000000005", "Intro", TimelineClock::Distance, 10, hero.objectId,
         {{"33300000-0000-4000-8000-000000000006", "Route", hero.objectId,
           {{"33300000-0000-4000-8000-000000000007", "Here", TimelineEventKind::Signal, 0.5, 0, "Entry"}}}}}};
    hero.scripts = {{"3ce1feb2-e711-4ca3-9698-2b32e0d9637c", "test.EngineApiProbe", 1, true, {}}};
    descriptor.objects.push_back(std::move(hero));
    const auto scene = Scene::create(std::move(descriptor));
    CHECK(scene.has_value());
    CHECK(run(files, *scene.try_value(), SaveDomain::Play) == 0);
    CHECK(run(files, *scene.try_value(), SaveDomain::Product) == 0);
    return 0;
}
