#include <GameRuntime/GameStartup.h>

#include <RenderData/ScenePostProcessFormat.h>

#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Game startup test line %d: %s\n", __LINE__, #__VA_ARGS__);                           \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

constexpr std::string_view k_config =
    "formatVersion=1\nprojectId=7f533c49-d416-47ea-98c1-026822b1e6ed\ngameTarget=ExampleGame\n"
    "applicationName=Example\nplatform=Windows\narchitecture=x64\nconfiguration=Debug\n"
    "startupScene=Content/Scenes/Main.cuescene\nwindowTitle=回転 Cube\nwindowWidth=1280\nwindowHeight=720\n"
    "targetFramesPerSecond=60\n";
constexpr std::string_view k_marker =
    "formatVersion=1\nprojectId=7f533c49-d416-47ea-98c1-026822b1e6ed\ngameTarget=ExampleGame\n"
    "applicationName=Example\nplatform=Windows\narchitecture=x64\nconfiguration=Debug\n";

/// @brief 検証する Field 一つだけを置換する
std::string replace(std::string_view a_before, std::string_view a_after)
{
    std::string text(k_config);
    text.replace(text.find(a_before), a_before.size(), a_after);
    return text;
}
/// @brief 同じ起動条件を Scene Asset ID を指定する V2 設定で作る
std::string packed_config()
{
    auto text = replace("startupScene=Content/Scenes/Main.cuescene",
                        "startupSceneAssetId=8d94c2b1-9b6a-435c-ade7-c01f473c3951");
    text.replace(0, std::string_view("formatVersion=1").size(), "formatVersion=2");
    return text;
}
/// @brief 検証 Fixture の小さい File を抽象 FileSystem で書く
bool write(cue::IFileSystem &a_files, const cue::Path &a_file, std::string_view a_text)
{
    return a_files.write_all(a_file, std::as_bytes(std::span(a_text.data(), a_text.size())), true).has_value();
}
/// @brief 成功 Fixture の Path を所有値として受け取る
cue::Path path(cue::Result<cue::Path> a_path)
{
    return a_path.take_value();
}
/// @brief 対応 Platform を推測しない設定解釈と、未知 / 重複 / 範囲外を検証する
int test_parse()
{
    auto config = cue::parse_game_startup(k_config);
    CHECK(config.has_value());
    CHECK(config.try_value()->windowTitle == "回転 Cube" &&
          config.try_value()->startupScene.utf8() == "Content/Scenes/Main.cuescene");
    CHECK(config.try_value()->display == cue::DisplaySettings{});
    const auto display = cue::parse_game_startup(packed_config() + "display=1280,720,60,2,1,120,4,3,1,0\n");
    CHECK(display.has_value() && display.try_value()->display.mode == cue::DisplayMode::Fullscreen &&
          display.try_value()->display.refreshHz == 120 && display.try_value()->display.isVSyncEnabled);
    for (const auto *bad : {"1920,720,60,0,0,0,0,0,0,0", "1280,720,60,3,0,0,0,0,0,0",
                            "1280,720,60,1,0,120,0,0,0,0", "1280,720,60,0,0,0,4,0,0,0",
                            "1280,720,60,0,0,0,4,3,1,1", "1280,720,60,2,0,0,0,0,0,1",
                            "1280,720,60,0,0,0,0,0,0,0,0"})
    {
        CHECK(!cue::parse_game_startup(packed_config() + "display=" + bad + "\n").has_value());
    }
    const auto narrow = cue::fit_display(1920, 1080, 4, 3);
    CHECK(narrow.x == 240 && narrow.y == 0 && narrow.width == 1440 && narrow.height == 1080);
    const auto wide = cue::fit_display(1600, 1200, 16, 9);
    CHECK(wide.x == 0 && wide.y == 150 && wide.width == 1600 && wide.height == 900);
    auto packed = cue::parse_game_startup(packed_config());
    CHECK(packed.has_value() && packed.try_value()->startupScene.utf8().empty() &&
          packed.try_value()->startupSceneAssetId == "8d94c2b1-9b6a-435c-ade7-c01f473c3951");
    CHECK(config.try_value()->streamingMaxQueued == 256 &&
          packed.try_value()->streamingCpuCacheBytes == 64u * 1024u * 1024u &&
          packed.try_value()->streamingGpuTextureBytes == 256ull * 1024ull * 1024ull);
    CHECK(config.try_value()->lightingMode == cue::SceneLightingMode::Forward &&
          packed.try_value()->lightingMode == cue::SceneLightingMode::Forward);
    CHECK(!config.try_value()->useScreenEdgeLod && !config.try_value()->useBillboardLod);
    CHECK(!packed.try_value()->useScreenEdgeLod && !packed.try_value()->useBillboardLod);
    CHECK(!config.try_value()->isVignetteEnabled && !packed.try_value()->isVignetteEnabled);
    cue::ScenePostProcess post;
    post.exposureEv = -2.0f;
    post.cloudCover = 0.75f;
    post.toneMapping = true;
    post.autoExposure = true;
    post.lightShafts = 0.25f;
    const auto postLine = "postProcess=" + cue::serialize_scene_post_process(post);
    const auto customPost = cue::parse_game_startup(packed_config() + postLine + "\n");
    CHECK(customPost.has_value() && customPost.try_value()->postProcess == post);
    CHECK(!cue::parse_game_startup(packed_config() + postLine + ",0\n").has_value());
    CHECK(!cue::parse_game_startup(packed_config() + "postProcess=1,0,0\n").has_value());
    // 旧プロジェクトの等倍固定と、内部解像度を指定する拡張形式の両方を受け取る
    CHECK(postLine.starts_with("postProcess=1,"));
    post.renderScale = 0.85f;
    post.minimumRenderScale = 0.6f;
    post.dynamicResolution = true;
    post.gpuBudgetMs = 12.5f;
    const auto dynamic = "postProcess=" + cue::serialize_scene_post_process(post);
    CHECK(dynamic.starts_with("postProcess=2,"));
    const auto scaled = cue::parse_game_startup(packed_config() + dynamic + "\n");
    CHECK(scaled.has_value() && scaled.try_value()->postProcess == post);
    CHECK(!cue::parse_game_startup(packed_config() + dynamic + ",0\n").has_value());
    // 旧版の設定は現行の既定値で補い、追加の画質設定だけを変えても製品へ引き継ぐ
    post.occlusionRadius = 1.25f;
    post.reflectionDistance = 75;
    post.historyWeight = 0.78f;
    post.bloomSpread = 0.5f;
    post.lensDirt = 0.2f;
    const auto quality = "postProcess=" + cue::serialize_scene_post_process(post);
    CHECK(quality.starts_with("postProcess=3,"));
    const auto restored = cue::parse_game_startup(packed_config() + quality + "\n");
    CHECK(restored.has_value() && restored.try_value()->postProcess == post);
    CHECK(!cue::parse_game_startup(packed_config() + quality.substr(0, quality.rfind(',')) + "\n").has_value());
    CHECK(!cue::parse_game_startup(packed_config() + quality + ",0\n").has_value());
    // 霧と水面は実数、方式と品質は列挙番号のまま再現する
    post.weather.fogMode = 2;
    post.weather.fogBase = -3;
    post.weather.windAzimuth = -92;
    post.weather.ocean = true;
    post.weather.celestialLighting = true;
    post.weather.rainfall = 0.5f;
    const auto weather = "postProcess=" + cue::serialize_scene_post_process(post);
    CHECK(weather.starts_with("postProcess=4,"));
    const auto loaded = cue::parse_game_startup(packed_config() + weather + "\n");
    CHECK(loaded.has_value() && loaded.try_value()->postProcess == post);
    CHECK(!cue::parse_game_startup(packed_config() + weather + ",0\n").has_value());
    post.weather.useSolarClock = true;
    post.weather.solarHour = 18.25f;
    post.weather.localFogX = -15;
    post.weather.localFogRadius = 6;
    post.weather.localFogDensity = 0.45f;
    const auto volume = "postProcess=" + cue::serialize_scene_post_process(post);
    CHECK(volume.starts_with("postProcess=5,"));
    const auto restoredVolume = cue::parse_game_startup(packed_config() + volume + "\n");
    CHECK(restoredVolume.has_value() && restoredVolume.try_value()->postProcess == post);
    post.weather.localFogRadius = 0;
    CHECK(!post.is_valid());
    CHECK(!cue::parse_game_startup(packed_config() + weather.substr(0, weather.rfind(',')) + "\n").has_value());
    post.weather.fogMode = 3;
    CHECK(!post.is_valid());
    post.weather.fogMode = 0;
    post.weather.fogStart = post.weather.fogEnd;
    CHECK(!post.is_valid());
    post.weather = {};
    post.historyWeight = 1;
    CHECK(!post.is_valid());
    post.historyWeight = 0.9f;
    post.minimumRenderScale = 0.9f;
    CHECK(!post.is_valid());
    post.minimumRenderScale = 0.6f;
    post.gpuBudgetMs = 0;
    CHECK(!post.is_valid());
    for (const auto flag : {std::string_view{"true"}, std::string_view{"false"}})
    {
        auto text = packed_config() + "vignette=";
        text.append(flag).append("\n");
        const auto vignette = cue::parse_game_startup(text);
        CHECK(vignette.has_value() && vignette.try_value()->isVignetteEnabled == (flag == "true"));
    }
    const auto screenEdge = cue::parse_game_startup(packed_config() + "useScreenEdgeLod=true\nuseBillboardLod=false\n");
    CHECK(screenEdge.has_value() && screenEdge.try_value()->useScreenEdgeLod && !screenEdge.try_value()->useBillboardLod);
    const auto billboard = cue::parse_game_startup(packed_config() + "useBillboardLod=true\n");
    CHECK(billboard.has_value() && !billboard.try_value()->useScreenEdgeLod && billboard.try_value()->useBillboardLod);
    for (const auto mode : {cue::SceneLightingMode::Forward, cue::SceneLightingMode::ClusteredForward,
                            cue::SceneLightingMode::Deferred})
    {
        auto text = packed_config() + "lightingMode=";
        text.append(cue::scene_lighting_mode_token(mode)).append("\n");
        const auto configured = cue::parse_game_startup(text);
        CHECK(configured.has_value() && configured.try_value()->lightingMode == mode);
    }
    const auto resources = cue::parse_game_startup(packed_config() + "sceneResources=0,384,0\n");
    CHECK(resources.has_value() && !resources.try_value()->sceneResources.enableShadowAtlas &&
          resources.try_value()->sceneResources.uploadMiB == 384 && resources.try_value()->sceneResources.reuseMiB == 0);
    CHECK(!cue::parse_game_startup(packed_config() + "sceneResources=1,65537,0\n").has_value());
    CHECK(!cue::parse_game_startup(packed_config() + "sceneResources=1,23,01\n").has_value());
    CHECK(!cue::parse_game_startup(packed_config() + "sceneResources=2,32,0\n").has_value());
    const auto limited = cue::parse_game_startup(packed_config() + "sceneResources=1,32,0,8192\n");
    CHECK(limited.has_value() && limited.try_value()->sceneResources.effectParticleBudget == 8192);
    CHECK(!cue::parse_game_startup(packed_config() + "sceneResources=1,32,0,0\n").has_value());
    CHECK(!cue::parse_game_startup(packed_config() + "sceneResources=1,32,0,262145\n").has_value());
    CHECK(!cue::parse_game_startup(packed_config() + "sceneResources=1,32,0,8192,1\n").has_value());
    const auto streaming = cue::parse_game_startup(packed_config() +
        "streamingMaxQueued=3\nstreamingCpuCacheMiB=16\nstreamingGpuTextureMiB=0\n");
    CHECK(streaming.has_value() && streaming.try_value()->streamingMaxQueued == 3 &&
          streaming.try_value()->streamingCpuCacheBytes == 16u * 1024u * 1024u &&
          streaming.try_value()->streamingGpuTextureBytes == 0);
    CHECK(!cue::parse_game_startup(packed_config() + "startupScene=Content/Scenes/Main.cuescene\n").has_value());
    auto invalidId = packed_config();
    invalidId.replace(invalidId.find("8d94c2b1"), 8, "not-a-uuid");
    CHECK(!cue::parse_game_startup(invalidId).has_value());
    auto other = cue::parse_game_startup(replace("platform=Windows", "platform=OtherPlatform"));
    CHECK(other.has_value() && other.try_value()->platform == "OtherPlatform");
    CHECK(cue::parse_game_startup(replace("targetFramesPerSecond=60", "targetFramesPerSecond=0")).has_value());
    for (const auto &text :
         {std::string{},
          std::string(k_config) + "unexpected=true\n",
          std::string(k_config) + "windowWidth=12\n",
          packed_config() + "streamingMaxQueued=0\n",
          packed_config() + "streamingCpuCacheMiB=-1\n",
          packed_config() + "streamingGpuTextureMiB=65537\n",
          packed_config() + "lightingMode=unknown\n",
          packed_config() + "lightingMode=\n",
          packed_config() + "lightingMode=deferred\nlightingMode=forward\n",
          packed_config() + "useScreenEdgeLod=1\n",
          packed_config() + "useBillboardLod=TRUE\n",
          packed_config() + "useBillboardLod=true\nuseBillboardLod=false\n",
          packed_config() + "vignette=1\n",
          packed_config() + "vignette=true\nvignette=false\n",
          replace("formatVersion=1", "formatVersion=2"),
          replace("projectId=7f533c49-d416-47ea-98c1-026822b1e6ed", "projectId=bad"),
          replace("windowWidth=1280", "windowWidth=0"),
          replace("windowHeight=720", "windowHeight=16385"),
          replace("windowWidth=1280", "windowWidth=-1"),
          replace("targetFramesPerSecond=60", "targetFramesPerSecond=NaN"),
          replace("targetFramesPerSecond=60", "targetFramesPerSecond=10001"),
          replace("applicationName=Example", "applicationName=../Other"),
          replace("startupScene=Content/Scenes/Main.cuescene", "startupScene=../Main.cuescene"),
          replace("startupScene=Content/Scenes/Main.cuescene", "startupScene=C:/Main.cuescene"),
          replace("startupScene=Content/Scenes/Main.cuescene", "startupScene=Content/../../Main.cuescene"),
          replace("startupScene=Content/Scenes/Main.cuescene", "startupScene=Content/Scene:stream.cuescene"),
          replace("startupScene=Content/Scenes/Main.cuescene", "startupScene=Content/Main.txt"),
          replace("windowTitle=回転 Cube", "windowTitle="),
          replace("configuration=Debug", "configuration=Unknown"),
          std::string(k_config) + std::string("#\0comment", 9),
          std::string(65537, 'x')})
        CHECK(!cue::parse_game_startup(text).has_value());
    return 0;
}

/// @brief Link / 配布途中 / I/O / Marker の競合を注入して起動前に拒否する
class StartupProbe final : public cue::tests::FileSystemProbe
{
  public:
    /// @brief Fixture より短い期間 FileSystem を借用する
    explicit StartupProbe(cue::IFileSystem &a_files) : FileSystemProbe(a_files)
    {
    }
    /// @brief Content の途中に Link がある場合を再現する
    cue::Result<std::optional<cue::FileInfo>> stat(const cue::Path &a_path) override
    {
        if (isContentLink && a_path.filename() == "Content")
            return cue::Result<std::optional<cue::FileInfo>>::success(cue::FileInfo{cue::FileType::Link});
        return FileSystemProbe::stat(a_path);
    }
    /// @brief 2 回目の完成 Marker 読込前に再公開を再現する
    cue::Result<std::unique_ptr<cue::IFile>> open(const cue::Path &a_path,
                                                  const cue::FileOpenDesc &a_desc = {}) override
    {
        if (a_path.filename() == "GamePackage.cuepackage" && ++markerOpens == 2 && shouldRepublish)
        {
            const auto text = std::string(k_marker) + "# republished\n";
            auto saved = files.write_all(a_path, std::as_bytes(std::span(text.data(), text.size())), false);
            if (!saved.has_value())
                return cue::Result<std::unique_ptr<cue::IFile>>::failure(*saved.try_error());
        }
        return FileSystemProbe::open(a_path, a_desc);
    }
    bool isContentLink = false;
    bool shouldRepublish = false;
    unsigned markerOpens = 0;
};

/// @brief CWD と Repository に依存せず、完成した配布 Directory だけを起動設定として受け取る
int test_files()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto configFile = path(fixture.root.join("GameStartup.cueapp"));
    const auto marker = path(fixture.root.join("GamePackage.cuepackage"));
    const auto scene = path(fixture.root.join("Content/Scenes/Main.cuescene"));
    CHECK(write(files, configFile, k_config) && write(files, scene, "Scene parser validates this separately"));
    CHECK(!cue::load_game_startup(files, fixture.root).has_value());
    CHECK(write(files, marker, k_marker));
    StartupProbe probe(files);
    auto loaded = cue::load_game_startup(probe, fixture.root);
    CHECK(loaded.has_value() && probe.absoluteCount == 0 && probe.saveCount == 0);
    probe.isContentLink = true;
    CHECK(!cue::load_game_startup(probe, fixture.root).has_value());
    probe.isContentLink = false;
    probe.failRead = true;
    CHECK(!cue::load_game_startup(probe, fixture.root).has_value());
    probe.failRead = false;
    auto changed = std::string(k_marker);
    changed.replace(changed.find("platform=Windows"), 16, "platform=Other");
    CHECK(write(files, marker, changed) && !cue::load_game_startup(files, fixture.root).has_value());
    CHECK(write(files, marker, k_marker));
    probe.markerOpens = 0;
    probe.shouldRepublish = true;
    CHECK(!cue::load_game_startup(probe, fixture.root).has_value());
    CHECK(write(files, marker, k_marker));
    auto relative = cue::Path::create(".");
    CHECK(relative.has_value() && !cue::load_game_startup(files, *relative.try_value()).has_value());
    const auto moved = path(fixture.root.join("Moved Package"));
    CHECK(files.create_directories(moved).has_value());
    CHECK(files.rename(configFile, path(moved.join("GameStartup.cueapp"))).has_value());
    CHECK(files.rename(marker, path(moved.join("GamePackage.cuepackage"))).has_value());
    CHECK(files.rename(path(fixture.root.join("Content")), path(moved.join("Content"))).has_value());
    CHECK(cue::load_game_startup(files, moved).has_value());

    // V2 の設定は、パックの配置を検証し、外部 Scene を必要としない
    const auto movedConfig = path(moved.join("GameStartup.cueapp"));
    const auto movedScene = path(moved.join("Content/Scenes/Main.cuescene"));
    const auto pack = path(moved.join("Content/Assets.cuepak"));
    CHECK(write(files, movedConfig, packed_config()) && files.remove(movedScene).has_value());
    const auto missing = cue::load_game_startup(files, moved);
    CHECK(!missing.has_value() && missing.try_error()->operation == "GameStartup.asset_pack_missing");
    CHECK(write(files, pack, "The pack loader validates contents separately"));
    CHECK(cue::load_game_startup(files, moved).has_value());
    StartupProbe packedProbe(files);
    packedProbe.isContentLink = true;
    CHECK(!cue::load_game_startup(packedProbe, moved).has_value());
    return 0;
}
} // namespace

/// @brief 起動設定の Schema と Package の完成契約を検証する
int main()
{
    const auto parsed = test_parse();
    return parsed ? parsed : test_files();
}
