#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <thread>

#include <Assets/BuiltinMesh.h>
#include <Assets/ResourceManager.h>
#include <GameRuntime/GameSession.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace
{
constexpr auto k_model = "af013c8d-833f-435f-a64c-d36d14f48200";
constexpr auto k_slot0 = "af013c8d-833f-435f-a64c-d36d14f48210";
constexpr auto k_slot1 = "af013c8d-833f-435f-a64c-d36d14f48211";
constexpr auto k_paint = "af013c8d-833f-435f-a64c-d36d14f48212";
constexpr auto k_other = "af013c8d-833f-435f-a64c-d36d14f48213";
enum class Command
{
    None,
    Replace,
    Cancel,
    Slots,
    Clear,
    Remove
};
Command g_command = Command::None;
int g_model = 0;
int g_first = 0;
int g_second = 0;
bool g_invalidRejected = false;

class Probe final : public cue::Behaviour
{
  public:
    void start() override
    {
        using cue::script::require;
        const auto self = game_object();
        require(self.set_point_light({1, 0, 0}, 2, 10));
        require(self.set_line({0, 0, 0}, {2, 0, 0}, {0, 1, 0}, 0.8f));
        auto other = require(self.find_by_name("Other"));
        require(other.set_directional_light({0, 1, 0}, 4));
        require(other.set_spot_light({0, 0, 1}, 3, 12, 15, 30));
        const auto nan = std::numeric_limits<float>::quiet_NaN();
        g_invalidRejected = !self.set_point_light({1, 0, 0}, nan, 1).has_value() &&
                            !self.set_line({}, {0, 0, nan}, {}, 1).has_value() &&
                            !other.set_spot_light({}, 1, 10, 80, 30).has_value() &&
                            !self.set_directional_light({}, 0).has_value() &&
                            !self.set_material_slot(-1, {k_paint}).has_value();
    }

    void update() override
    {
        using cue::script::require;
        const auto self = game_object();
        switch (g_command)
        {
        case Command::Replace:
            (void)require(self.replace_model({k_model}));
            break;
        case Command::Cancel:
            (void)require(self.cancel_model_change());
            break;
        case Command::Slots:
            (void)require(self.set_material_slot(0, {k_paint}));
            (void)require(self.set_material_slot(1, {k_other}));
            break;
        case Command::Clear:
            (void)require(self.clear_material_slot(0));
            break;
        case Command::Remove:
            require(self.destroy());
            return;
        case Command::None:
            break;
        }
        g_command = Command::None;
        g_model = require(self.model_status());
        g_first = require(self.material_slot_status(0));
        g_second = require(self.material_slot_status(1));
    }
};
} // namespace

CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<Probe>({"sample.Visual", "Visual", 1, {}}))

#define VERIFY(...)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Visual %d: %s\n", __LINE__, #__VA_ARGS__);                                           \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

int main()
{
    using namespace cue;
    using namespace std::chrono_literals;
    using cue::script::require;
    auto factory = require(create_windows_thread_factory());
    AsyncResourceLoaders loaders;
    loaders.readTexture = [](const AssetId &, std::stop_token)
    {
        return Result<std::shared_ptr<const TextureResource>>::failure(
            {ErrorCategory::InvalidArgument, "Visual.texture"});
    };
    loaders.readModel = [](const AssetId &a_id, std::stop_token)
    {
        ModelAsset asset;
        asset.assetId = a_id.text();
        asset.materialSlots = {{k_slot0, "Base", {}}, {k_slot1, "Detail", {}}};
        return Result<ModelData>::success({std::move(asset), cue::script::require(create_cube_mesh())});
    };
    loaders.readMaterial = [](const AssetId &a_id, std::stop_token)
    {
        MaterialAsset asset;
        asset.assetId = a_id.text();
        return Result<MaterialAsset>::success(std::move(asset));
    };
    auto manager = require(ResourceManager::create_async(std::move(loaders), *factory));
    SceneDescriptor descriptor;
    descriptor.formatVersion = 24;
    descriptor.name = "Visual";
    descriptor.sceneId = "af013c8d-833f-435f-a64c-d36d14f48201";
    auto &first = descriptor.objects.emplace_back();
    first.name = "First";
    first.objectId = "af013c8d-833f-435f-a64c-d36d14f48202";
    first.mesh.emplace();
    first.pointLight.emplace();
    first.line.emplace();
    first.scripts.push_back({"af013c8d-833f-435f-a64c-d36d14f48203", "sample.Visual"});
    auto &other = descriptor.objects.emplace_back();
    other.name = "Other";
    other.objectId = "af013c8d-833f-435f-a64c-d36d14f48204";
    other.mesh.emplace();
    other.directionalLight.emplace();
    other.spotLight.emplace();
    auto scene = require(Scene::create(std::move(descriptor)));
    auto module = require(RuntimeGameModule::from_static(CueScriptGetModule));

    // 実 GPU の代わりに公開待ち・失敗・取消を制御し、同じ World 更新境界で検証する
    int begun = 0;
    int cancelled = 0;
    bool ready = false;
    bool fail = false;
    SceneLoadingConfig loading;
    loading.prepareAssets.begin = [&](auto, auto)
    {
        ++begun;
        return Result<void>::success();
    };
    loading.prepareAssets.poll = [&] { return Result<bool>::success(ready); };
    loading.prepareAssets.commit = [&]
    { return fail ? Result<void>::failure({ErrorCategory::PlatformFailure, "Test.failed"}) : Result<void>::success(); };
    loading.prepareAssets.cancel = [&] { ++cancelled; };
    auto game = require(GameSession::create(scene, std::move(module), {}, manager.get(), std::move(loading)));
    const auto run = [&](auto a_until)
    {
        for (int i = 0; i < 400; ++i)
        {
            if (!game->update(16ms).has_value())
            {
                return false;
            }
            if (a_until())
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    };
    g_command = Command::Replace;
    VERIFY(run([] { return g_model == CUE_VISUAL_CPU_READY; }));
    VERIFY(run([&] { return g_model == CUE_VISUAL_GPU_PENDING && begun > 0; }));
    auto frame = require(game->snapshot());
    VERIFY(g_invalidRejected && frame.objects.size() == 2 && frame.objects[0].meshId == k_cubeMeshId);
    VERIFY(frame.pointLights.size() == 1 && frame.pointLights[0].intensity == 2);
    VERIFY(frame.directionalLights.size() == 1 && frame.directionalLights[0].intensity == 4);
    VERIFY(frame.spotLights.size() == 1 && frame.spotLights[0].intensity == 3);
    VERIFY(frame.lines.size() == 1 && frame.lines[0].end.x == 2);
    g_command = Command::Cancel;
    VERIFY(run([] { return g_model == CUE_VISUAL_CANCELLED; }) && cancelled == 1);
    ready = true;
    fail = true;
    g_command = Command::Replace;
    VERIFY(run([] { return g_model == CUE_VISUAL_FAILED; }));
    VERIFY(require(game->snapshot()).objects[0].meshId == k_cubeMeshId);
    fail = false;
    g_command = Command::Replace;
    VERIFY(run([] { return g_model == CUE_VISUAL_APPLIED; }));
    g_command = Command::Slots;
    VERIFY(run([] { return g_first == CUE_VISUAL_APPLIED && g_second == CUE_VISUAL_APPLIED; }));
    frame = require(game->snapshot());
    const auto match = std::ranges::find(frame.objects, k_model, &RenderObjectData::meshId);
    VERIFY(match != frame.objects.end() && match->materialSlotOverrides.size() == 2);
    g_command = Command::Clear;
    VERIFY(run([] { return g_first == CUE_VISUAL_IDLE; }));
    frame = require(game->snapshot());
    const auto remaining = std::ranges::find(frame.objects, k_model, &RenderObjectData::meshId);
    VERIFY(remaining != frame.objects.end() && remaining->materialSlotOverrides.size() == 1);
    VERIFY(remaining->materialSlotOverrides[0].slotId == k_slot1 &&
           remaining->materialSlotOverrides[0].materialAssetId == k_other);
    // 同一 Model を再度指定した場合も以前の番号に対応していた Slot を同時に解放する
    g_command = Command::Replace;
    VERIFY(run([] { return g_model == CUE_VISUAL_APPLIED && g_second == CUE_VISUAL_IDLE; }));
    frame = require(game->snapshot());
    const auto reapplied = std::ranges::find(frame.objects, k_model, &RenderObjectData::meshId);
    VERIFY(reapplied != frame.objects.end() && reapplied->materialSlotOverrides.empty());
    g_command = Command::Remove;
    VERIFY(run([&] { return cue::script::require(game->snapshot()).objects.size() == 1; }));
    VERIFY(game->update(16ms).has_value());
    VERIFY(require(game->snapshot()).objects[0].meshId == k_cubeMeshId);
    VERIFY(game->shutdown().has_value());
    return 0;
}
