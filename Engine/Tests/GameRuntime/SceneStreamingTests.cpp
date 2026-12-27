#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Assets/ResourceManager.h>
#include <GameRuntime/GameSession.h>
#include <Jobs/JobSystem.h>
#include <Platform/Waiter.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Script/ModuleEntry.h>

namespace
{
constexpr std::string_view k_startupId = "00111000-1111-4011-a111-000001111000";
constexpr std::string_view k_sceneId = "00222000-2222-4022-a222-000002222000";
constexpr std::string_view k_prefabId = "00333000-3333-4033-a333-000003333000";
constexpr std::string_view k_missingId = "00999000-9999-4099-a999-000009999000";
constexpr std::string_view k_missingScriptId = "00666000-6666-4066-a666-000006666000";

constexpr std::string_view k_scene = R"(formatVersion=2
sceneId=00222000-2222-4022-a222-000002222000
name=Streamed Room

[object 00222000-2222-4022-a222-000002222001]
name=Camera
transform.position=0,0,3
transform.rotation=0,0,0,1
transform.scale=1,1,1
camera.projection=perspective
camera.fovYRadians=1.04719758
camera.near=0.1
camera.far=1000

[object 00222000-2222-4022-a222-000002222002]
name=Cube
mesh.assetId=cue://engine/mesh/cube
)";

constexpr std::string_view k_prefab = R"(prefabVersion=2
prefabId=00333000-3333-4033-a333-000003333000
name=Streamed Prefab

[object 00333000-3333-4033-a333-000003333001]
name=Spawned
mesh.assetId=cue://engine/mesh/cube
script.00333000-3333-4033-a333-000003333002.typeId=test.Spawned
script.00333000-3333-4033-a333-000003333002.schemaVersion=1
script.00333000-3333-4033-a333-000003333002.enabled=true
)";

constexpr std::string_view k_missingScript = R"(formatVersion=2
sceneId=00666000-6666-4066-a666-000006666000
name=Unknown Script

[object 00666000-6666-4066-a666-000006666001]
name=Missing
script.00666000-6666-4066-a666-000006666002.typeId=test.Missing
script.00666000-6666-4066-a666-000006666002.schemaVersion=1
script.00666000-6666-4066-a666-000006666002.enabled=true
)";

bool g_finished = false;

/// @brief 通常の SDK からの要求失敗を Test へ伝える
template <class T> T require(cue::Result<T> a_result)
{
    if (!a_result.has_value())
    {
        throw *a_result.try_error();
    }
    if constexpr (!std::same_as<T, void>)
    {
        return a_result.take_value();
    }
}

/// @brief Script の実行位置が失敗診断に残るようにする
void check(bool a_condition, const char *a_check)
{
    if (!a_condition)
    {
        throw cue::Error{cue::ErrorCategory::InvalidState, a_check};
    }
}

/// @brief Prefab の実体化後に通常の Script 初期化が実行されることを示す
class Spawned final : public cue::Behaviour
{
  public:
    /// @brief 新規 Instance 自身だけの Transform へ目印を付ける
    void start() override
    {
        transform.position.x += 3.0f;
    }

    /// @brief テスト中は初期化後の値を維持する
    void update() override
    {
    }
};

/// @brief 一つの Scene を複数回ロードし、Prefab と共有する Asset を段階的に返す
class StreamRooms final : public cue::Behaviour
{
  public:
    /// @brief 起動 Scene の初期化中にも要求を開始できることを確認する
    void start() override
    {
        auto object = require(self());
        m_first = require(object.load_scene(k_sceneId));
        m_second = require(object.load_scene(k_sceneId));
        m_prefab = require(object.spawn_prefab(k_prefabId));
        m_missing = require(object.load_scene(k_missingId));
        m_missingScript = require(object.load_scene(k_missingScriptId));
        m_cancelled = require(object.load_scene(k_sceneId));
        require(object.cancel_scene_load(m_cancelled));
    }

    /// @brief 更新を続けながら要求を確認し、別々の寿命と Camera の明示選択を検証する
    void update() override
    {
        auto object = require(self());
        if (m_phase == 0)
        {
            check(require(object.scene_load_status(m_cancelled)) == cue::ScriptAssetStatus::Cancelled,
                  "Streaming.test.cancel");
            if (require(object.scene_load_status(m_first)) != cue::ScriptAssetStatus::Ready ||
                require(object.scene_load_status(m_second)) != cue::ScriptAssetStatus::Ready ||
                require(object.scene_load_status(m_prefab)) != cue::ScriptAssetStatus::Ready ||
                require(object.scene_load_status(m_missing)) != cue::ScriptAssetStatus::Failed ||
                require(object.scene_load_status(m_missingScript)) != cue::ScriptAssetStatus::Failed)
            {
                return;
            }
            const auto first = require(object.loaded_scene(m_first));
            const auto second = require(object.loaded_scene(m_second));
            const auto prefab = require(object.loaded_scene(m_prefab));
            check(first.index != second.index, "Streaming.test.scene_instances");
            check(require(object.find_by_name(first, "Cube")).handle().index !=
                  require(object.find_by_name(second, "Cube")).handle().index, "Streaming.test.scene_objects");
            const auto spawned = require(object.find_by_name(prefab, "Spawned"));
            check(require(spawned.transform()).position.x == 3.0f, "Streaming.test.prefab_start");
            check(require(object.main_camera()).world == 0, "Streaming.test.no_automatic_camera");
            require(require(object.find_by_name(second, "Camera")).set_main_camera());
            require(object.unload_scene(first));
            ++m_phase;
        }
        else if (m_phase == 1)
        {
            if (require(object.scene_load_status(m_first)) != cue::ScriptAssetStatus::Cancelled)
            {
                return;
            }
            const auto second = require(object.loaded_scene(m_second));
            check(require(object.main_camera()).world != 0, "Streaming.test.keep_other_camera");
            require(object.unload_scene(second));
            // 1 Object の Prefab を手動 Unload せず、最後の Entity 破棄で要求枠ごと回収する
            const auto prefab = require(object.loaded_scene(m_prefab));
            require(require(object.find_by_name(prefab, "Spawned")).destroy());
            ++m_phase;
        }
        else if (m_phase == 2)
        {
            if (require(object.scene_load_status(m_second)) == cue::ScriptAssetStatus::Cancelled &&
                require(object.scene_load_status(m_prefab)) == cue::ScriptAssetStatus::Cancelled)
            {
                check(require(object.main_camera()).world == 0, "Streaming.test.remove_main_camera");
                g_finished = true;
                ++m_phase;
            }
        }
    }

  private:
    CueScriptSceneRequest m_first{};
    CueScriptSceneRequest m_second{};
    CueScriptSceneRequest m_prefab{};
    CueScriptSceneRequest m_missing{};
    CueScriptSceneRequest m_missingScript{};
    CueScriptSceneRequest m_cancelled{};
    int m_phase = 0;
};
} // namespace

CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<StreamRooms>({"test.StreamRooms", "Stream Rooms", 1, {}}),
                         cue::make_script_registration<Spawned>({"test.Spawned", "Spawned", 1, {}}))

/// @brief Scene と Prefab の実行経路を Worker から World・描画資源の公開境界まで確認する
int main()
{
    using namespace std::chrono_literals;
    try
    {
        auto factory = require(cue::create_windows_thread_factory());
        auto waiter = require(cue::create_windows_waiter());
        auto jobs = require(cue::JobSystem::create({.workerCount = 1}, *factory, *waiter));
        auto memory = require(cue::MemoryAllocator::create());
        std::atomic<unsigned> sceneReads = 0;
        std::atomic<bool> usedParserWorker = false;
        const auto owner = std::this_thread::get_id();
        cue::AsyncResourceLoaders loaders;
        loaders.readTexture = [](const cue::AssetId &, std::stop_token)
        {
            return cue::Result<std::shared_ptr<const cue::TextureResource>>::failure(
                {cue::ErrorCategory::InvalidArgument, "Test.unexpected_texture"});
        };
        loaders.readMaterial = [](const cue::AssetId &, std::stop_token)
        {
            return cue::Result<cue::MaterialAsset>::failure({cue::ErrorCategory::InvalidArgument, "Test.unexpected_material"});
        };
        loaders.readModel = [](const cue::AssetId &, std::stop_token)
        {
            return cue::Result<cue::ModelData>::failure({cue::ErrorCategory::InvalidArgument, "Test.unexpected_model"});
        };
        loaders.readScene = [&](const cue::AssetId &a_id, std::stop_token)
        {
            if (a_id.text() != k_sceneId && a_id.text() != k_missingScriptId)
            {
                return cue::Result<cue::MemoryBuffer>::failure({cue::ErrorCategory::InvalidArgument, "Test.missing"});
            }
            const bool isShared = a_id.text() == k_sceneId;
            if (isShared)
            {
                ++sceneReads;
            }
            const auto text = isShared ? k_scene : k_missingScript;
            auto data = require(memory->allocate(text.size()));
            std::ranges::copy(std::as_bytes(std::span(text.data(), text.size())), data.bytes().begin());
            return cue::Result<cue::MemoryBuffer>::success(std::move(data));
        };
        loaders.readPrefab = [](const cue::AssetId &a_id, std::stop_token)
        {
            const auto bytes = std::as_bytes(std::span(k_prefab.data(), k_prefab.size()));
            return cue::Result<cue::PrefabResource>::success({a_id.text(), {bytes.begin(), bytes.end()}, {}});
        };
        auto assets = require(cue::ResourceManager::create_async(std::move(loaders), *factory));

        cue::SceneDescriptor startup;
        startup.formatVersion = 2;
        startup.sceneId = k_startupId;
        startup.name = "Streaming Test";
        cue::SceneObjectDescriptor controller;
        controller.objectId = "00111000-1111-4011-a111-000001111001";
        controller.name = "Controller";
        controller.scripts.push_back({"00111000-1111-4011-a111-000001111002", "test.StreamRooms"});
        startup.objects.push_back(std::move(controller));
        auto scene = require(cue::Scene::create(std::move(startup)));
        auto module = require(cue::RuntimeGameModule::from_static(CueScriptGetModule));
        cue::SceneLoadingConfig config;
        config.jobs = jobs.get();
        config.parseScene = [&](const cue::SceneResource &a_source)
        {
            usedParserWorker = std::this_thread::get_id() != owner;
            return cue::Scene::parse_packed(a_source.bytes(),
                require(cue::AssetId::parse(a_source.assetId, cue::AssetKind::Scene)), {});
        };
        bool simulateBusy = true;
        std::vector<std::size_t> publishedCounts;
        std::optional<std::size_t> pendingCount;
        unsigned pollCount = 0;
        config.prepareAssets.begin = [&](auto a_models, auto)
        {
            check(!pendingCount, "Streaming.test.overlapping_preparation");
            pendingCount = a_models.size();
            return cue::Result<void>::success();
        };
        config.prepareAssets.poll = [&]()
        {
            check(pendingCount.has_value(), "Streaming.test.poll_without_begin");
            return cue::Result<bool>::success(++pollCount >= 3);
        };
        config.prepareAssets.commit = [&]()
        {
            check(pendingCount.has_value() && pollCount == 3, "Streaming.test.commit_before_ready");
            publishedCounts.push_back(*pendingCount);
            pendingCount.reset();
            return cue::Result<void>::success();
        };
        config.prepareAssets.cancel = [&]() { pendingCount.reset(); };
        config.publishAssets = [&](auto a_models, auto, bool a_isUnloading)
        {
            check(a_isUnloading, "Streaming.test.used_sync_publication_for_load");
            if (std::exchange(simulateBusy, false))
            {
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
            }
            publishedCounts.push_back(a_models.size());
            return cue::Result<void>::success();
        };
        // 追加 Scene と Prefab が複数あっても、Play の編集対象制限を毎回は通知しない
        config.hasPlayInspector = true;
        unsigned inspectorWarnings = 0;
        const auto report = [&](const cue::ScriptDiagnostic &a_diagnostic)
        {
            if (a_diagnostic.severity == 1 && a_diagnostic.text.starts_with("Play.inspector.startup_only"))
            {
                ++inspectorWarnings;
            }
        };
        auto session = require(cue::GameSession::create(scene, std::move(module), report, assets.get(), std::move(config)));
        for (unsigned i = 0; i < 500 && !g_finished; ++i)
        {
            require(session->update(16ms));
            if (pendingCount)
            {
                check(require(session->snapshot()).objects.empty(), "Streaming.test.unready_scene_visible");
            }
            std::this_thread::sleep_for(1ms);
        }
        check(g_finished, "Streaming.test.timeout");
        check(inspectorWarnings == 1, "Streaming.test.inspector_warning");
        check(usedParserWorker && sceneReads == 1, "Streaming.test.background_shared_read");
        check(publishedCounts == std::vector<std::size_t>{1, 0}, "Streaming.test.shared_asset_lifetime");
        check(require(session->snapshot()).objects.empty(), "Streaming.test.remove_objects");
        require(session->shutdown());
        require(jobs->shutdown());
        require(assets->shutdown());
        return 0;
    }
    catch (const cue::Error &a_error)
    {
        std::fprintf(stderr, "%s\n", a_error.operation.c_str());
        return 1;
    }
}
