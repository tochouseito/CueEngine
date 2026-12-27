#include <SceneRuntime/NavigationBake.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/ResourceManager.h>
#include <Scene/Scene.h>

namespace
{
/// @brief 一つの Model から指定された二番目の区画だけを取り出し、親変換と Collider を合わせて Bake する
int test_scene_bake()
{
    constexpr auto k_modelId = "39339aa6-9ebc-41b1-9cc8-291694150a79";
    cue::MeshDescriptor mesh;
    mesh.positions = {{90, 0, 0}, {90, 0, 1}, {91, 0, 0}, {-6, 0, -5}, {-6, 0, 5}, {6, 0, -5}, {6, 0, 5}};
    mesh.indices = std::vector<std::uint16_t>{0, 1, 2, 3, 4, 5, 5, 4, 6};
    auto data = cue::MeshData::create(std::move(mesh));
    if (!data.has_value())
    {
        return 1;
    }
    auto resource = std::make_shared<cue::ModelResource>();
    resource->asset.assetId = k_modelId;
    resource->asset.meshes = {{"Other", 0, 3, {{0, 3, "default"}}},
                              {"Floor", 3, 4, {{3, 3, "default"}, {6, 3, "default"}}}};
    resource->mesh = std::make_shared<const cue::MeshData>(data.take_value());
    unsigned requests = 0;
    const auto lookup = [&](std::string_view a_id)
    {
        ++requests;
        return cue::Result<std::shared_ptr<const cue::ModelResource>>::success(a_id == k_modelId ? resource : nullptr);
    };

    cue::SceneDescriptor scene;
    scene.objects.resize(6);
    auto &parent = scene.objects[0];
    parent.objectId = "parent";
    parent.transform->position = {4, 0, 0};
    parent.transform->scale = {2, 1, 1};
    auto &floor = scene.objects[1];
    floor.objectId = "floor";
    floor.parentObjectId = parent.objectId;
    floor.transform->position = {1, 0, 0};
    floor.mesh = cue::SceneMeshDescriptor{k_modelId, 1};
    floor.navigation.emplace().source = cue::NavigationSource::StaticMesh;
    floor.navigation->connectionGroup = 13;
    auto &wall = scene.objects[2];
    wall.objectId = "wall";
    wall.parentObjectId = parent.objectId;
    wall.navigation.emplace().role = cue::NavigationRole::Obstacle;
    wall.navigation->source = cue::NavigationSource::Collider;
    wall.navigation->connectionGroup = 13;
    wall.collider.emplace().offset = {1, 0, 0};
    wall.collider->halfExtents = {0.5f, 1, 1};
    auto &agent = scene.objects[3];
    agent.objectId = "agent";
    agent.navigation.emplace().role = cue::NavigationRole::Agent;
    agent.navigation->connectionGroup = 13;
    agent.navigation->radius = 0.4f;
    auto &excluded = scene.objects[4];
    excluded.objectId = "excluded";
    excluded.navigation.emplace().source = cue::NavigationSource::Collider;
    auto &inactive = scene.objects[5];
    inactive.objectId = "inactive";
    inactive.navigation = floor.navigation;
    inactive.isActive = false;

    const auto profile = cue::navigation_bake_profile(scene);
    auto source = cue::collect_navigation_geometry(scene, profile.connectionGroup, lookup);
    if (profile != *agent.navigation || requests != 1 || !source.has_value() || source.try_value()->size() != 2)
    {
        return 2;
    }
    const auto &shapes = *source.try_value();
    if (shapes[0].world.values[3][0] != 6 || !shapes[0].triangles || shapes[0].triangles->positions.size() != 4 ||
        shapes[0].triangles->indices != std::vector<std::uint32_t>{0, 1, 2, 2, 1, 3} ||
        shapes[1].settings.source != cue::NavigationSource::Box ||
        shapes[1].settings.halfExtents != wall.collider->halfExtents || shapes[1].world.values[3][0] != 6)
    {
        return 3;
    }
    auto bake = cue::bake_scene_navigation(scene, lookup);
    if (!bake.has_value() || bake.try_value()->empty())
    {
        return 4;
    }
    auto restored = cue::Navigation::from_bake(*bake.try_value(), shapes, profile);
    if (!restored.has_value() || (*restored.try_value())->rebuilt_tiles() != 0 ||
        (*restored.try_value())->route({-2, 0, 0}, {14, 0, 0}).size() < 3)
    {
        return 5;
    }

    // 無効区画・別モデルの頂点や未解決の Collider を既定 Box に置き換えない
    resource->asset.meshes[1].submeshes.front().firstIndex = 0;
    if (cue::navigation_model_triangles(*resource, 1).has_value() ||
        cue::navigation_model_triangles(*resource, 2).has_value() ||
        cue::collect_navigation_geometry(scene, 0, lookup).has_value() ||
        cue::bake_scene_navigation(scene, lookup).has_value())
    {
        return 6;
    }

    // 同一の地形を複数配置しても一回だけ照会し、Sphere / Capsule の形状を独立して生成する
    resource->asset.meshes[1].submeshes.front().firstIndex = 3;
    floor.navigation->source = cue::NavigationSource::Terrain;
    inactive.isActive = true;
    inactive.mesh = floor.mesh;
    requests = 0;
    auto terrain = cue::collect_navigation_geometry(scene, 13, lookup);
    if (!terrain.has_value() || requests != 1 || terrain.try_value()->size() != 3 ||
        terrain.try_value()->front().triangles != terrain.try_value()->back().triangles)
    {
        return 7;
    }
    auto sphere = cue::navigation_sphere_triangles(0.5f);
    auto capsule = cue::navigation_sphere_triangles(0.5f, 1.0f);
    if (!sphere.has_value() || !capsule.has_value() || (*sphere.try_value())->indices.empty() ||
        (*capsule.try_value())->positions.front().y != -1.5f || (*capsule.try_value())->positions.back().y != 1.5f ||
        cue::navigation_sphere_triangles(0).has_value())
    {
        return 8;
    }
    return 0;
}
} // namespace

/// @brief GPU を使わず、Scene の区画選択・生成・復元を検査する
int main()
{
    const int code = test_scene_bake();
    if (code)
    {
        std::fprintf(stderr, "Scene navigation bake failed at step %d\n", code);
    }
    return code;
}
