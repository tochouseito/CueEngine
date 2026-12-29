#include <GameRuntime/GameSession.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>

#include <Foundation/DisplaySettings.h>
#include <Foundation/GamePointer.h>
#include <Project/InputSettings.h>
#include <Script/ModuleEntry.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

cue::ScriptRegistration CueScriptRegister_Hud();
CUE_DEFINE_SCRIPT_MODULE(CueScriptRegister_Hud())

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Game UI line %d: %s\n", __LINE__, #__VA_ARGS__);                                    \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Player 設定を実ユーザーの保存場所から分離する
class ProfileFiles final : public cue::tests::FileSystemProbe
{
  public:
    /// @brief テスト期間だけ一時フォルダを借用する
    explicit ProfileFiles(cue::tests::TemporaryFiles &a_temp) : FileSystemProbe(*a_temp.files), m_root(a_temp.root)
    {
    }

    /// @brief LocalAppData をテスト用の保存先に差し替える
    cue::Result<cue::Path> local_data_directory() override
    {
        return cue::Result<cue::Path>::success(m_root);
    }

  private:
    cue::Path m_root;
};
} // namespace

/// @brief 実際に変換した Hud.cs を Session で動かし、既定入力とプレイヤー設定の分離も確認する
int main(int a_argc, char **a_argv)
{
    using namespace cue;
    using namespace std::chrono_literals;
    CHECK(a_argc == 2);
    // 画面外へはみ出す凹形を許可し、交差・重複・退化した辺と不正な入力を除外する
    GameUiShape polygon{GameUiShapeKind::Polygon, {}, {1, 1, 1, 1}};
    polygon.points = {{-1, 0}, {1, 0}, {0.25f, 0.25f}, {1, 1}, {-1, 1}};
    CHECK(valid_game_ui_shape(polygon));
    polygon.points = {{0, 0}, {1, 1}, {0, 1}, {1, 0}};
    CHECK(!valid_game_ui_shape(polygon));
    polygon.points = {{0, 0}, {1, 0}, {0, 1}, {0, 0}};
    CHECK(!valid_game_ui_shape(polygon));
    polygon.points = {{0, 0}, {1, 0}, {2, 0}};
    CHECK(!valid_game_ui_shape(polygon));
    polygon.points[2] = {0, std::numeric_limits<float>::quiet_NaN()};
    CHECK(!valid_game_ui_shape(polygon));
    polygon.points.resize(2);
    CHECK(!valid_game_ui_shape(polygon));
    polygon.points.resize(k_maxGameUiPolygonPoints + 1);
    CHECK(!valid_game_ui_shape(polygon));
    GameUiShape image{GameUiShapeKind::Image, {0, 0, 1, 1}, {1, 1, 1, 1}};
    image.pivot = {1, 0};
    CHECK(valid_game_ui_shape(image));
    image.slices[2] = -1;
    CHECK(!valid_game_ui_shape(image));
    image.slices = {};
    image.pivot[0] = 1.01f;
    CHECK(!valid_game_ui_shape(image));
    image.pivot[0] = 0;
    image.rotationDegrees = std::numeric_limits<float>::infinity();
    CHECK(!valid_game_ui_shape(image));
    tests::TemporaryFiles temp;
    CHECK(temp.isCreated);
    ProfileFiles files(temp);
    const auto base = Path::create(a_argv[1]);
    CHECK(base.has_value());
    const auto path = base.try_value()->join("Scenes/Hud.cuescene");
    const auto inputPath = base.try_value()->join(k_inputSettingsFile);
    CHECK(path.has_value() && inputPath.has_value());
    const auto scene = Scene::load(files, *path.try_value());
    CHECK(scene.has_value());
    const auto text = scene.try_value()->serialize();
    CHECK(text.has_value());
    const auto reloaded = Scene::parse(*text.try_value());
    CHECK(reloaded.has_value());

    // 同じ Player ID でも製品と Play は独立し、Play を再開した時だけ J を復元する
    constexpr std::array domains{SaveDomain::Play, SaveDomain::Product, SaveDomain::Play};
    constexpr std::array aspects{std::array{16u, 9u}, std::array{4u, 3u}, std::array{9u, 16u}};
    for (std::size_t pass = 0; pass < domains.size(); ++pass)
    {
        const auto settings = load_input_settings(files, *inputPath.try_value());
        CHECK(settings.has_value());
        auto actions = make_input_action_map(*settings.try_value());
        CHECK(actions.has_value());
        auto runtime = RuntimeGameModule::from_static(CueScriptGetModule);
        CHECK(runtime.has_value());
        auto created = GameSession::create(*reloaded.try_value(), runtime.take_value(), {}, nullptr, {},
                                           actions.take_value(), {}, nullptr,
                                           {&files, "525922fd-dd88-4078-a48d-3104af282000", domains[pass]});
        CHECK(created.has_value());
        auto game = created.take_value();
        GameInputState input;
        input.set_captured(true);
        auto step = [&]() { return game->update(16ms, input.take_frame()).has_value(); };
        CHECK(step());
        auto before = game->snapshot();
        CHECK(before.has_value() && before.try_value()->gameUi.size() == 5);
        const auto &shapes = before.try_value()->gameUiShapes;
        CHECK(shapes.size() == 7 && shapes[0].kind == GameUiShapeKind::Rect &&
              shapes[1].kind == GameUiShapeKind::Outline && shapes[2].kind == GameUiShapeKind::Line &&
              shapes[2].layer == 2 && shapes[2].color[3] == 1.0f);
        CHECK(shapes[3].kind == GameUiShapeKind::Image && shapes[3].slices == std::array{10.f, 10.f, 10.f, 10.f} &&
              shapes[3].textureAssetId == "7d1041ee-7bca-4229-a260-a7e0fa4c1eac");
        CHECK(shapes[4].kind == GameUiShapeKind::Polygon && shapes[4].points.size() == 4 &&
              shapes[4].points == shapes[5].points && shapes[4].thickness == 0 && shapes[5].thickness == 2);
        CHECK(shapes[6].textureAssetId == shapes[3].textureAssetId && shapes[6].rotationDegrees == 30 &&
              shapes[6].pivot == std::array{0.25f, 0.5f} && shapes[6].layer == 3);
        const auto &style = before.try_value()->gameUi.front().style;
        CHECK(style && style->radius == 5 && style->borderWidth == 1 && style->background[3] == 0.8f);
        const auto widgets = std::span{before.try_value()->gameUi}.subspan(1);
        CHECK(widgets[0].text == "装備なし" && widgets[1].kind == GameUiKind::Button &&
              widgets[2].kind == GameUiKind::Slider && widgets[3].kind == GameUiKind::Bar);

        // 製品の Pixel と Game View の Client 比率から同じ表示位置を復元する
        const auto [width, height] = aspects[pass];
        const auto viewport = fit_display(1920, 1080, width, height);
        const std::array pixels{float(viewport.x), float(viewport.y), float(viewport.width), float(viewport.height)};
        const std::array client{pixels[0] / 1920, pixels[1] / 1080, pixels[2] / 1920, pixels[3] / 1080};
        CHECK(!game_pointer(pixels[0] + pixels[2], pixels[1], pixels));
        if (pixels[0] > 0)
        {
            CHECK(!game_pointer(pixels[0] - 1, pixels[1], pixels));
        }
        const auto click = [&](std::size_t a_widget, float a_fraction)
        {
            const auto &rect = widgets[a_widget].rect;
            const float x = pixels[0] + pixels[2] * (rect[0] + rect[2] * a_fraction);
            const float y = pixels[1] + pixels[3] * (rect[1] + rect[3] * 0.5f);
            const auto app = game_pointer(x, y, pixels);
            const auto editor = game_pointer(x / 1920, y / 1080, client);
            if (!app || !editor || std::abs((*app)[0] - (*editor)[0]) > 0.0001f ||
                std::abs((*app)[1] - (*editor)[1]) > 0.0001f)
            {
                return false;
            }
            const auto &point = domains[pass] == SaveDomain::Product ? *app : *editor;
            input.set_pointer(point[0], point[1]);
            input.set_button(GameMouseButton::Left, true);
            input.set_pointer(0.02f, 0.1f);
            input.set_button(GameMouseButton::Left, false);
            return step();
        };
        CHECK(click(1, 0.5f));
        auto equipped = game->snapshot();
        CHECK(equipped.has_value() && equipped.try_value()->gameUi[0].text == "装備中" &&
              equipped.try_value()->gameUi[1].text == "剣を装備中" && equipped.try_value()->gameUiShapes.size() == 7);
        CHECK(click(2, 0.75f));
        auto power = game->snapshot();
        CHECK(power.has_value() && std::abs(power.try_value()->gameUi[3].fraction - 0.75f) < 0.0001f &&
              std::abs(power.try_value()->gameUi[4].fraction - 0.75f) < 0.0001f);
        CHECK(power.try_value()->gameUiShapes.size() == 7 &&
              std::abs(power.try_value()->gameUiShapes.back().geometry[0] - (0.70f + 0.75f * 0.17f)) < 0.0001f);
        // 装飾の上でのクリックは Input に届き、次の更新でスライダーと画像に反映される
        input.set_pointer(0.82f, 0.86f);
        input.set_button(GameMouseButton::Left, true);
        input.set_button(GameMouseButton::Left, false);
        CHECK(step() && step());
        const auto moved = game->snapshot();
        CHECK(moved.has_value() && moved.try_value()->gameUiShapes.size() == 7 &&
              std::abs(moved.try_value()->gameUiShapes.back().geometry[0] - (0.70f + 0.82f * 0.17f)) < 0.0001f);

        const auto key = [&](GameKey a_key)
        {
            input.set_key(a_key, true);
            input.set_key(a_key, false);
            return step();
        };
        CHECK(key(pass == 2 ? GameKey::J : GameKey::E));
        auto unequipped = game->snapshot();
        CHECK(unequipped.has_value() && unequipped.try_value()->gameUi[0].text == "未装備" &&
              unequipped.try_value()->gameUi[1].text == "装備なし");
        if (pass != 1)
        {
            CHECK(key(pass == 0 ? GameKey::B : GameKey::R));
            CHECK(key(pass == 0 ? GameKey::J : GameKey::E));
            auto rebound = game->snapshot();
            CHECK(rebound.has_value() && rebound.try_value()->gameUi[1].text == "剣を装備中");
        }
        CHECK(game->shutdown().has_value());
    }
    return 0;
}
