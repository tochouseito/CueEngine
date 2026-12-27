#include <Scene/Prefab.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetId.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/PrefabData.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <SceneRuntime/PrefabInstantiation.h>

#ifdef _WIN32
#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/EffectAsset.h>
#include <Assets/ResourceManager.h>
#include <Assets/TextureData.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Memory/MemoryAllocator.h>
#include <Physics/PhysicsSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/GameUiComponent.h>
#include <WindowsHost/SceneAssets.h>

#include "../Support/TemporaryFiles.h"
#endif

namespace
{
using namespace cue;
using namespace std::chrono_literals;

constexpr std::string_view k_prefabId = "2e6e88c2-1900-4ad9-be5e-000000000001";
constexpr std::string_view k_child = "2e6e88c2-1900-4ad9-be5e-000000000002";
constexpr std::string_view k_parent = "2e6e88c2-1900-4ad9-be5e-000000000003";
constexpr std::string_view k_definition = R"(prefabVersion=1
prefabId=2e6e88c2-1900-4ad9-be5e-000000000001
name=Linked Cubes

[object 2e6e88c2-1900-4ad9-be5e-000000000002]
name=Child
parent=2e6e88c2-1900-4ad9-be5e-000000000003
transform.position=2,0,0
transform.rotation=0,0,0,1
transform.scale=1,1,1
mesh.assetId=cue://engine/mesh/cube

[object 2e6e88c2-1900-4ad9-be5e-000000000003]
name=Parent
transform.position=1,0,0
transform.rotation=0,0,0,1
transform.scale=1,1,1
)";

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "PrefabTests:%d: %s\n", __LINE__, #__VA_ARGS__);                                       \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief 定義順に依存せず、同じ Prefab の 2 Instance が互いに独立することを確認する
bool verify_instances(const Prefab &a_prefab)
{
    auto created = World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    math::floatTransform transform;
    transform.position.x = 30;
    const std::array overrides{PrefabTransformOverride{k_parent, transform}};
    const auto first = instantiate_prefab(a_prefab, world, overrides);
    CHECK(first.has_value() && world.initialize().has_value());

    SceneInstanceHandle second{};
    // 個々の値は World::defer が所有し、確定中まで結果の Handle は返らない
    CHECK(defer_prefab(a_prefab, world, {}, [&](SceneInstanceHandle a_instance) { second = a_instance; }).has_value());
    CHECK(second.world == 0 && world.update(1ms).has_value() && second.world != 0 && second != *first.try_value());

    const auto childA = world.find_by_id(*first.try_value(), k_child);
    const auto childB = world.find_by_id(second, k_child);
    const auto parentA = world.find_by_id(*first.try_value(), k_parent);
    const auto parentB = world.find_by_id(second, k_parent);
    CHECK(childA.has_value() && childB.has_value() && parentA.has_value() && parentB.has_value());
    const auto linkA = world.parent(*childA.try_value());
    const auto linkB = world.parent(*childB.try_value());
    CHECK(linkA.has_value() && linkB.has_value() && *linkA.try_value() == *parentA.try_value() &&
          *linkB.try_value() == *parentB.try_value());
    CHECK(!world.set_parent(*childA.try_value(), *parentB.try_value()).has_value());
    CHECK(!world.set_parent(*parentA.try_value(), *childA.try_value()).has_value());
    const auto other = world.get_component<const TransformComponent>(*parentB.try_value());
    const auto adjusted = world.get_component<TransformComponent>(*parentA.try_value());
    const auto childTransform = world.get_component<const TransformComponent>(*childA.try_value());
    CHECK(other.has_value() && adjusted.has_value() && (*other.try_value())->world_matrix().values[3][0] == 1 &&
          (*adjusted.try_value())->world_matrix().values[3][0] == 30);
    CHECK(childTransform.has_value() && (*childTransform.try_value())->world_matrix().values[3][0] == 32);
    transform.position.x = 40;
    CHECK((*adjusted.try_value())->set_local(transform).has_value() && world.update(1ms).has_value() &&
          (*other.try_value())->world_matrix().values[3][0] == 1 &&
          (*childTransform.try_value())->world_matrix().values[3][0] == 42);

    transform.position.x = std::numeric_limits<float>::quiet_NaN();
    const std::array invalid{PrefabTransformOverride{k_parent, transform}};
    CHECK(!instantiate_prefab(a_prefab, world, invalid).has_value() && !defer_prefab(a_prefab, world, invalid).has_value());
    const auto entities = world.entities();
    CHECK(entities.has_value() && entities.try_value()->size() == 4);
    CHECK(world.destroy_scene_instance(*first.try_value()).has_value());
    const auto alive = world.is_alive(*parentB.try_value());
    CHECK(alive.has_value() && *alive.try_value());
    CHECK(world.destroy_entity(*parentB.try_value()).has_value());
    const auto replacement = world.create_entity(second, k_parent, "Replacement");
    CHECK(replacement.has_value() && *replacement.try_value() != *parentB.try_value());
    CHECK(world.update(1ms).has_value());
    const auto detached = world.parent(*childB.try_value());
    const auto detachedTransform = world.get_component<const TransformComponent>(*childB.try_value());
    CHECK(detached.has_value() && !*detached.try_value());
    CHECK(detachedTransform.has_value() && (*detachedTransform.try_value())->world_matrix().values[3][0] == 2);
    return world.shutdown().has_value();
}

/// @brief Transform を省略した旧 Prefab の子にも単位姿勢を補う
bool verify_default_transform()
{
    constexpr std::string_view childTransform = "transform.position=2,0,0\ntransform.rotation=0,0,0,1\n"
                                                "transform.scale=1,1,1\n";
    std::string text(k_definition);
    const auto start = text.find(childTransform);
    CHECK(start != std::string::npos);
    text.erase(start, childTransform.size());
    const auto prefab = Prefab::parse(text);
    CHECK(prefab.has_value());
    const auto &child = prefab.try_value()->objects().descriptor().objects.front();
    CHECK(child.objectId == k_child && child.transform && child.transform->position == math::float3{});
    return true;
}

/// @brief 親参照の循環、欠損と Asset Index の不整合を World を作る前に拒否する
bool verify_invalid_definitions()
{
    auto missing = std::string(k_definition);
    missing.replace(missing.find("parent=") + 7, k_parent.size(), k_prefabId);
    const auto missingParent = Prefab::parse(missing);
    CHECK(!missingParent.has_value() && missingParent.try_error()->operation.starts_with("Prefab.parent_missing"));
    const auto cycle = Prefab::parse(std::string(k_definition) + "parent=" + std::string(k_child) + '\n');
    CHECK(!cycle.has_value() && cycle.try_error()->operation == "Prefab.parent_cycle");

    auto modelText = std::string(k_definition);
    modelText.replace(modelText.find(k_cubeMeshId), k_cubeMeshId.size(), k_child);
    const auto bytes = std::as_bytes(std::span(modelText.data(), modelText.size()));
    PrefabResource resource{std::string(k_prefabId), {bytes.begin(), bytes.end()}, {}};
    auto model = AssetId::parse(k_child, AssetKind::Model);
    auto texture = AssetId::parse(k_child, AssetKind::Texture);
    CHECK(model.has_value() && texture.has_value());
    const auto missingModel = Prefab::parse_resource(resource);
    CHECK(!missingModel.has_value() &&
          missingModel.try_error()->operation == "Prefab.pack_dependency_missing:" + std::string(k_child));
    resource.dependencies.push_back(texture.take_value());
    CHECK(!Prefab::parse_resource(resource).has_value());
    resource.dependencies.front() = model.take_value();
    CHECK(Prefab::parse_resource(resource).has_value());
    resource.dependencies.push_back(resource.dependencies.front());
    CHECK(!Prefab::parse_resource(resource).has_value());
    resource.dependencies.pop_back();
    resource.assetId = k_parent;
    CHECK(!Prefab::parse_resource(resource).has_value());
    return true;
}

/// @brief Object 数が 4,096 を超えても本文の Byte 予算まで保存・再読込できることを確かめる
bool verify_definition_limits()
{
    auto text = std::string(k_definition);
    for (std::size_t index = 2; index < 4097; ++index)
    {
        text += "[object 10000000-0000-4000-8000-" + std::to_string(100000000000ull + index) + "]\nname=Extra\n";
        if (index >= 4095)
        {
            const auto prefab = Prefab::parse(text);
            CHECK(prefab.has_value());
            const auto saved = prefab.try_value()->serialize();
            CHECK(saved.has_value());
            const auto restored = Prefab::parse(*saved.try_value());
            CHECK(restored.has_value() && restored.try_value()->objects().descriptor().objects.size() == index + 1);
        }
    }
    text += '#';
    text.resize(Scene::k_maxFileBytes, 'x');
    CHECK(Prefab::parse(text).has_value());
    text += 'x';
    CHECK(!Prefab::parse(text).has_value());
    return true;
}

/// @brief 投影は Mesh を持たない Object のみで、旧形式への紛れ込みも拒否する
bool verify_decal_definition()
{
    auto text = std::string(k_definition);
    text += "material.assetId=2e6e88c2-1900-4ad9-be5e-000000000004\nmaterial.decal=true\n";
    CHECK(!Prefab::parse(text).has_value());
    text.replace(std::string_view("prefabVersion=").size(), 1, "16");
    const auto prefab = Prefab::parse(text);
    CHECK(prefab.has_value());
    const auto &projector = prefab.try_value()->objects().descriptor().objects.back();
    CHECK(projector.material && projector.material->isDecal && !projector.mesh);
    const auto saved = prefab.try_value()->serialize();
    CHECK(saved.has_value() && saved.try_value()->starts_with("prefabVersion=16\n") &&
          saved.try_value()->find("material.decal=true") != std::string::npos &&
          Prefab::parse(*saved.try_value()).has_value());
    text += "mesh.assetId=cue://engine/mesh/cube\n";
    CHECK(!Prefab::parse(text).has_value());
    return true;
}

/// @brief 新しい Prefab は Script の割当を保持し、v1 は従来の読込み契約を維持する
bool verify_script_definition()
{
    auto text = std::string(k_definition);
    text += "script.2e6e88c2-1900-4ad9-be5e-000000000004.typeId=game.Spawned\n"
            "script.2e6e88c2-1900-4ad9-be5e-000000000004.schemaVersion=1\n"
            "script.2e6e88c2-1900-4ad9-be5e-000000000004.enabled=true\n"
            "script.2e6e88c2-1900-4ad9-be5e-000000000004.property.angle=vector3:0,90,0\n"
            "script.2e6e88c2-1900-4ad9-be5e-000000000004.property.next=scene:2e6e88c2-1900-4ad9-be5e-000000000005\n"
            "script.2e6e88c2-1900-4ad9-be5e-000000000004.property.self=prefab:2e6e88c2-1900-4ad9-be5e-000000000001\n"
            "script.2e6e88c2-1900-4ad9-be5e-000000000004.property.mesh=asset:cue://engine/mesh/plane\n";
    CHECK(!Prefab::parse(text).has_value());
    text.replace(std::string_view("prefabVersion=").size(), 1, "2");
    const auto prefab = Prefab::parse(text);
    CHECK(prefab.has_value());
    const auto &scripts = prefab.try_value()->objects().descriptor().objects.back().scripts;
    CHECK(scripts.size() == 1 && scripts.front().typeId == "game.Spawned" && scripts.front().properties.size() == 4);
    const auto &angle = scripts.front().properties.front();
    CHECK(angle.kind == ScriptPropertyKind::Vector3 && angle.vector[1] == 90);
    const auto packed = prefab.try_value()->objects().direct_dependencies(SceneDependencyUsage::Pack);
    const auto active = prefab.try_value()->objects().direct_dependencies(SceneDependencyUsage::Streaming);
    CHECK(packed.has_value() && packed.try_value()->empty());
    CHECK(active.has_value() && active.try_value()->size() == 1 && active.try_value()->front().text() == k_cubeMeshId);
    return true;
}

/// @brief Prefab v3 で保存された Collider と剛体の属性を Instance へ復元する
bool verify_physics_definition()
{
    auto text = std::string(k_definition);
    text += "collider.shape=sphere\ncollider.halfExtents=0.5,0.5,0.5\ncollider.offset=1,2,3\n"
            "collider.radius=1.5\ncollider.halfHeight=0.5\ncollider.isTrigger=true\n"
            "rigidBody.motion=kinematic\nrigidBody.mass=2.5\nrigidBody.useGravity=false\n";
    CHECK(!Prefab::parse(text).has_value());
    text.replace(std::string_view("prefabVersion=").size(), 1, "3");
    auto prefab = Prefab::parse(text);
    auto created = World::create();
    CHECK(prefab.has_value() && created.has_value());
    auto &world = **created.try_value();
    const auto instance = instantiate_prefab(*prefab.try_value(), world);
    CHECK(instance.has_value());
    const auto entity = world.find_by_id(*instance.try_value(), k_parent);
    CHECK(entity.has_value());
    const auto collider = world.get_component<const ColliderComponent>(*entity.try_value());
    const auto body = world.get_component<const RigidBodyComponent>(*entity.try_value());
    CHECK(collider.has_value() && body.has_value());
    CHECK((*collider.try_value())->shape == ColliderShape::Sphere && (*collider.try_value())->isTrigger &&
          (*collider.try_value())->radius == 1.5f && (*collider.try_value())->offset == math::float3{1, 2, 3});
    CHECK((*body.try_value())->motion == RigidBodyMotion::Kinematic && (*body.try_value())->mass == 2.5f &&
          !(*body.try_value())->useGravity);
    return true;
}

/// @brief Object を生成した後の親リンク設定に失敗した場合の回収を観測する
class RejectPrefabComponent final : public WorldSystem
{
  public:
    /// @brief 失敗する更新と停止まで定義と観測値を借用する
    RejectPrefabComponent(const Prefab &a_prefab, bool &a_isRolledBack)
        : m_prefab(a_prefab), m_isRolledBack(a_isRolledBack)
    {
    }
    /// @brief Object と Transform の生成後、宣言外の Mesh Component 書き込みで中断する
    WorldSystemDesc describe() const override
    {
        return {.access = WorldSystemAccess{.writes = WorldSystemAccess::types<TransformComponent>()}};
    }
    /// @brief 確定まで生成を遅らせる
    Result<void> update(World &a_world, const WorldUpdateContext &) override
    {
        return defer_prefab(m_prefab, a_world);
    }
    /// @brief 失敗した Tick の終了後も、生成前から存在した Entity が残ることを確かめる
    Result<void> shutdown(World &a_world) override
    {
        const auto entities = a_world.entities();
        m_isRolledBack = entities.has_value() && entities.try_value()->size() == 1;
        return Result<void>::success();
    }

  private:
    const Prefab &m_prefab;
    bool &m_isRolledBack;
};

/// @brief 確定途中の失敗が部分 Instance を残さず、従来の World 失敗契約を維持することを確認する
bool verify_rollback(const Prefab &a_prefab)
{
    bool rolledBack = false;
    auto created = World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    const auto scene = world.create_scene_instance("Existing");
    CHECK(scene.has_value() && world.create_entity(*scene.try_value(), "keep", "Keep").has_value());
    CHECK(world.add_system(std::make_unique<RejectPrefabComponent>(a_prefab, rolledBack)).has_value() &&
          world.initialize().has_value());
    const auto failed = world.update(1ms);
    CHECK(!failed.has_value() && failed.try_error()->operation == "World.system_write_not_declared");
    const auto stopped = world.shutdown();
    CHECK(!stopped.has_value() && rolledBack);
    return true;
}

#ifdef _WIN32
/// @brief Play と同じ読込経路で、組み込み Cube と重複する Effect／UI 画像の直接依存を確認する
bool verify_project_prefab(bool a_hasEffect, bool a_hasImage)
{
    constexpr std::string_view k_effect = "2e6e88c2-1900-4ad9-be5e-000000000010";
    constexpr std::string_view k_texture = "2e6e88c2-1900-4ad9-be5e-000000000011";
    tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto source = Prefab::parse(k_definition);
    CHECK(source.has_value());
    auto descriptor = source.try_value()->objects().descriptor();
    if (a_hasEffect)
    {
        const auto path = fixture.root.join("Flash.cuefx");
        CHECK(path.has_value() && create_effect_asset(files, fixture.root, *path.try_value(), k_effect).has_value());
        for (auto &object : descriptor.objects)
        {
            object.effect = SceneEffectDescriptor{std::string(k_effect), false};
        }
    }
    if (a_hasImage)
    {
        const auto path = fixture.root.join("Image.dds");
        TextureData data;
        data.width = data.height = 1;
        data.bytes.resize(4, std::byte{0xff});
        const auto dds = encode_texture_dds(data);
        CHECK(path.has_value() && dds.has_value() && files.write_all(*path.try_value(), *dds.try_value()).has_value());
        CHECK(import_texture(files, fixture.root, *path.try_value(), k_texture).has_value());
        for (auto &object : descriptor.objects)
        {
            auto &image = object.gameUi.emplace();
            image.kind = GameUiElementKind::Image;
            image.textureAssetId = k_texture;
        }
    }
    const auto prefab = Prefab::create(std::move(descriptor));
    CHECK(prefab.has_value());
    const auto text = prefab.try_value()->serialize();
    const auto path = fixture.root.join("Linked.cueprefab");
    CHECK(text.has_value() && path.has_value() &&
          files.write_all(*path.try_value(), std::as_bytes(std::span(*text.try_value()))).has_value());

    auto threads = create_windows_thread_services();
    CHECK(threads.has_value());
    auto manager = create_project_streaming_manager(files, fixture.root, *threads.try_value()->threadFactory);
    const auto id = AssetId::parse(k_prefabId, AssetKind::Prefab);
    const auto effect = AssetId::parse(k_effect, AssetKind::Effect);
    const auto texture = AssetId::parse(k_texture, AssetKind::Texture);
    CHECK(manager.has_value() && id.has_value() && effect.has_value() && texture.has_value());
    auto &assets = **manager.try_value();
    const auto resource = assets.load_prefab(*id.try_value());
    CHECK(resource.has_value());
    const auto &packed = (*resource.try_value())->dependencies;
    const std::size_t count = (a_hasEffect ? 1u : 0u) + (a_hasImage ? 1u : 0u);
    CHECK(packed.size() == count && std::ranges::count(packed, *effect.try_value()) == (a_hasEffect ? 1 : 0) &&
          std::ranges::count(packed, *texture.try_value()) == (a_hasImage ? 1 : 0));
    const auto loaded = Prefab::parse_resource(**resource.try_value());
    CHECK(loaded.has_value());
    const auto active = loaded.try_value()->objects().direct_dependencies(SceneDependencyUsage::Streaming);
    CHECK(active.has_value() && active.try_value()->size() == count + 1 &&
          std::ranges::count(*active.try_value(), k_cubeMeshId, &AssetId::text) == 1);
    const auto flash = assets.read_effect(k_effect);
    const auto image = assets.load_texture(*texture.try_value());
    CHECK(flash.has_value() == a_hasEffect && image.has_value() == a_hasImage);
    CHECK(a_hasEffect || flash.try_error()->operation == "AssetCatalog.missing_effect:" + std::string(k_effect));
    CHECK(a_hasImage || image.try_error()->operation == "AssetCatalog.missing_texture:" + std::string(k_texture));

    auto created = World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    const auto instance = instantiate_prefab(*loaded.try_value(), world);
    CHECK(instance.has_value());
    const auto child = world.find_by_id(*instance.try_value(), k_child);
    CHECK(child.has_value());
    if (a_hasEffect)
    {
        const auto component = world.get_component<const EffectComponent>(*child.try_value());
        CHECK(component.has_value() && (*component.try_value())->effectAssetId == k_effect &&
              !(*component.try_value())->playOnStart);
    }
    if (a_hasImage)
    {
        const auto component = world.get_component<const GameUiComponent>(*child.try_value());
        CHECK(component.has_value() && (*component.try_value())->element.textureAssetId == k_texture);
    }
    return assets.shutdown().has_value();
}

/// @brief Cook 済みの共有 Prefab から 2 体を生成し、Collider の寸法・剛体設定と個別解放を照会する
bool verify_packed_physics(const Prefab &a_prefab)
{
    auto created = World::create();
    auto physics = create_physics_system({});
    CHECK(created.has_value() && physics.has_value());
    auto &world = **created.try_value();
    auto *simulation = physics.try_value()->get();
    CHECK(world.add_system(physics.take_value()).has_value());
    math::floatTransform transform;
    transform.position.x = 30;
    const std::array overrides{PrefabTransformOverride{k_parent, transform}};
    const auto first = instantiate_prefab(a_prefab, world);
    const auto second = instantiate_prefab(a_prefab, world, overrides);
    CHECK(first.has_value() && second.has_value() && world.initialize().has_value());
    const auto entity = world.find_by_id(*second.try_value(), k_parent);
    CHECK(entity.has_value());
    const auto body = world.get_component<const RigidBodyComponent>(*entity.try_value());
    CHECK(body.has_value() && (*body.try_value())->mass == 2.5f);
    const PhysicsRay firstRay{{2, 4, 0}, {0, -1, 0}, 10};
    const auto hit = simulation->raycast(world, firstRay);
    CHECK(hit.has_value() && hit.try_value()->has_value() &&
          (**hit.try_value()).distance > 2.49f && (**hit.try_value()).distance < 2.51f);
    CHECK(world.destroy_scene_instance(*first.try_value()).has_value() && world.update(17ms).has_value());
    const auto miss = simulation->raycast(world, firstRay);
    const auto secondHit = simulation->raycast(world, PhysicsRay{{31, 4, 0}, {0, -1, 0}, 10});
    CHECK(miss.has_value() && !miss.try_value()->has_value() && secondHit.has_value() &&
          secondHit.try_value()->has_value() && (**secondHit.try_value()).entity == *entity.try_value());
    return world.shutdown().has_value();
}

/// @brief 先読みと再生位置を分け、最終音声の完了と明示停止の両方で Clip の解放を確認する
bool verify_packed_video(const AssetPack &a_pack)
{
    const auto id = AssetId::parse("2e6e88c2-1900-4ad9-be5e-000000000006", AssetKind::Video);
    CHECK(id.has_value());
    VideoPlayback player;
    CHECK(!player.start({}).has_value());
    std::array<std::int16_t, 160> samples{};
    std::array<std::byte, 4> picture{};
    for (const auto stop : {true, false})
    {
        auto clip = a_pack.read_video(*id.try_value());
        CHECK(clip.has_value() && (*clip.try_value())->format().fps == 100);
        std::weak_ptr<const VideoClip> lease = *clip.try_value();
        CHECK(player.start(clip.take_value()).has_value() && player.status() == VideoStatus::Playing);
        CHECK(!player.present(1, picture).has_value());
        const auto audio = player.read_audio(samples);
        CHECK(audio.has_value() && *audio.try_value() == 160 && samples.front() == 0x4241);
        const auto first = player.present(0, picture);
        CHECK(first.has_value() && *first.try_value() == 0 && picture[0] == std::byte{67} &&
              picture[2] == std::byte{65} && picture[3] == std::byte{255});
        if (stop)
        {
            player.stop();
            CHECK(player.status() == VideoStatus::Stopped);
        }
        else
        {
            const auto same = player.present(79, picture);
            CHECK(same.has_value() && !same.try_value()->has_value());
            const auto second = player.present(80, picture);
            CHECK(second.has_value() && *second.try_value() == 1 && picture[0] == std::byte{70});
            CHECK(!player.present(79, picture).has_value());
            CHECK(player.present(160, picture).has_value() && player.status() == VideoStatus::Ended);
        }
        CHECK(lease.expired() && !player.read_audio(samples).has_value());
    }
    return true;
}

/// @brief 製品で IBL 用の先頭行を付加するための最小 HDR Cubemap を用意する
bool write_limit_cubemap(std::wstring_view a_target)
{
    const auto native = utf16_to_utf8(a_target);
    CHECK(native.has_value());
    const auto target = Path::create(*native.try_value());
    auto files = create_windows_file_system();
    TextureData cube;
    cube.width = cube.height = 2;
    cube.colorSpace = TextureColorSpace::Linear;
    cube.format = TextureFormat::Rgba16Float;
    cube.isCube = true;
    cube.bytes.resize(6 * cube.width * cube.height * 8);
    const auto dds = encode_texture_dds(cube);
    CHECK(files.has_value() && target.has_value() && dds.has_value());
    return (*files.try_value())->write_all(*target.try_value(), *dds.try_value()).has_value();
}

/// @brief 実 Cooker の Pack から非同期 ResourceManager を経由して Asset ID で生成する
bool verify_product(std::wstring_view a_productDirectory, bool a_checkLimits)
{
    auto native = utf16_to_utf8(a_productDirectory);
    CHECK(native.has_value());
    const auto root = Path::create(*native.try_value());
    auto files = create_windows_file_system();
    auto allocator = MemoryAllocator::create();
    CHECK(root.has_value() && files.has_value() && allocator.has_value());
    auto pack = open_product_asset_pack(**files.try_value(), *root.try_value(), **allocator.try_value());
    CHECK(pack.has_value() && verify_packed_video(**pack.try_value()));
    JobSystem *jobs = nullptr;
    auto manager = create_product_resource_manager(**pack.try_value(), jobs);
    auto threads = create_windows_thread_services();
    CHECK(manager.has_value() && threads.has_value() &&
          (*manager.try_value())->start_async(*threads.try_value()->threadFactory).has_value());
    const auto prefabId = AssetId::parse(k_prefabId, AssetKind::Prefab);
    const auto missing = AssetId::parse(k_child, AssetKind::Prefab);
    const auto wrong = AssetId::parse(k_prefabId, AssetKind::Scene);
    const auto wrongEntry = AssetId::parse("2e6e88c2-1900-4ad9-be5e-000000000004", AssetKind::Prefab);
    const auto startupId = AssetId::parse("2e6e88c2-1900-4ad9-be5e-000000000004", AssetKind::Scene);
    CHECK(prefabId.has_value() && missing.has_value() && wrong.has_value() && wrongEntry.has_value() &&
          startupId.has_value());
    const auto startup = Scene::load(**pack.try_value(), *startupId.try_value());
    CHECK(startup.has_value() && startup.try_value()->descriptor().ambientLight ==
                                     (SceneAmbientLightDescriptor{{1.0f, 1.0f, 1.0f}, 0.3f}));
    if (a_checkLimits)
    {
        const auto sceneEntry = (*pack.try_value())->lookup(*startupId.try_value());
        const auto prefabEntry = (*pack.try_value())->lookup(*prefabId.try_value());
        CHECK(sceneEntry.has_value() && (*sceneEntry.try_value())->size > Scene::k_maxFileBytes &&
              (*sceneEntry.try_value())->size <= k_maxPackedSceneBytes);
        CHECK(prefabEntry.has_value() && (*prefabEntry.try_value())->size == Scene::k_maxFileBytes);
        const auto &skybox = startup.try_value()->descriptor().skybox;
        CHECK(skybox && skybox->cookedDiffuseIbl && skybox->hasCookedSpecularIbl);
    }
    const auto &startupObjects = startup.try_value()->descriptor().objects;
    CHECK(startupObjects.size() == 1 && startupObjects.front().directionalLight ==
          (SceneDirectionalLightDescriptor{{1.0f, 0.75f, 0.5f}, 0.4f, true}));
    CHECK(startupObjects.front().pointLight == (ScenePointLightDescriptor{{1.0f, 0.5f, 0.25f}, 2.0f, 3.5f, true}));
    CHECK(startupObjects.front().spotLight ==
          (SceneSpotLightDescriptor{{0.5f, 0.75f, 1.0f}, 1.25f, 8.0f, 10.0f, 30.0f, true}));
    auto prefab = Prefab::load(**manager.try_value(), *prefabId.try_value());
    CHECK(prefab.has_value() && verify_instances(*prefab.try_value()) && verify_packed_physics(*prefab.try_value()));
    CHECK(prefab.try_value()->objects().descriptor().objects.back().pointLight ==
          (ScenePointLightDescriptor{{1.0f, 0.5f, 0.25f}, 2.0f, 3.5f, true}));
    CHECK(prefab.try_value()->objects().descriptor().objects.back().directionalLight ==
          (SceneDirectionalLightDescriptor{{0.25f, 0.5f, 1.0f}, 0.6f, true}));
    CHECK(prefab.try_value()->objects().descriptor().objects.back().spotLight ==
          (SceneSpotLightDescriptor{{1.0f, 0.75f, 0.5f}, 0.5f, 5.0f, 5.0f, 20.0f, true}));
    CHECK(!Prefab::load(**manager.try_value(), *missing.try_value()).has_value() &&
          !Prefab::load(**manager.try_value(), *wrong.try_value()).has_value());
    const auto mismatched = Prefab::load(**manager.try_value(), *wrongEntry.try_value());
    CHECK(!mismatched.has_value() && mismatched.try_error()->operation.starts_with("AssetPack.type_mismatch"));
    CHECK((*manager.try_value())->shutdown().has_value());
    return true;
}
#endif
#undef CHECK
} // namespace

/// @brief Prefab の解析と実体化を検証し、Pack Fixture があれば製品読込経路も検証する
#ifdef _WIN32
int wmain(int a_argc, wchar_t **a_argv)
{
    if (a_argc == 3 && std::wstring_view(a_argv[1]) == L"--cubemap")
    {
        return write_limit_cubemap(a_argv[2]) ? 0 : 1;
    }
    if (a_argc == 2 || (a_argc == 3 && std::wstring_view(a_argv[2]) == L"--limits"))
    {
        return verify_product(a_argv[1], a_argc == 3) ? 0 : 1;
    }
    if (!verify_project_prefab(false, false) || !verify_project_prefab(true, false) ||
        !verify_project_prefab(false, true) || !verify_project_prefab(true, true))
    {
        return 1;
    }
#else
int main()
{
#endif
    const auto prefab = Prefab::parse(k_definition);
    return prefab.has_value() && verify_instances(*prefab.try_value()) && verify_default_transform() &&
           verify_invalid_definitions() && verify_definition_limits() && verify_decal_definition() &&
           verify_script_definition() && verify_physics_definition() && verify_rollback(*prefab.try_value()) ? 0 : 1;
}
