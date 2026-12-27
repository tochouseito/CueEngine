#include <Assets/ResourceManager.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <latch>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include <Assets/BuiltinMesh.h>
#include <Foundation/CpuMemory.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/Thread.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "ResourceManager test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                   \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

constexpr std::string_view k_textureId = "4ef37aaa-04aa-4b1d-b581-eb6a16fa363e";
constexpr std::string_view k_materialId = "687c3de5-8a02-4697-8baf-2cc79a723315";
constexpr std::string_view k_modelId = "4fcda93b-ccc5-4f6a-be1c-e6b9f2ab2252";
constexpr std::string_view k_sceneId = "9a1a506c-7c1f-46aa-9894-7b9efa393802";
constexpr std::string_view k_otherTextureId = "748d682a-159a-41b4-8e90-f8fd5d910bfb";
constexpr std::string_view k_thirdTextureId = "b7e61da5-31e8-4863-9dc4-983c5c8469a1";
constexpr std::string_view k_fourthTextureId = "f976fb88-92ec-4df0-a1a7-0426d28a9127";
using textureResult = cue::Result<std::shared_ptr<const cue::TextureResource>>;

/// @brief GPU を使わず、Reader の所有権と呼び出し回数だけを検証するための Texture を生成する
textureResult load_test_texture(const cue::AssetId &a_id,
                                cue::TextureColorSpace a_colorSpace = cue::TextureColorSpace::Srgb)
{
    cue::TextureData data{1, 1, a_colorSpace, {std::byte{255}, {}, {}, std::byte{255}}};
    return textureResult::success(
        std::make_shared<const cue::TextureResource>(cue::TextureResource{std::move(data), a_id.text()}));
}

/// @brief Project 未選択の状態でも固定 ID で Cube を共有し、借用先がない要求には失敗を返す
bool verify_builtin_cube()
{
    using namespace cue;
    const auto cubeId = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    const auto projectId = AssetId::parse(k_modelId, AssetKind::Model);
    auto created = ResourceManager::create_builtin();
    CHECK(created.has_value() && cubeId.has_value() && projectId.has_value());

    auto manager = created.take_value();
    const auto cube = manager->load_model(*cubeId.try_value());
    const auto same = manager->load_model(*cubeId.try_value());
    CHECK(cube.has_value() && same.has_value() && *cube.try_value() == *same.try_value());
    const auto &resource = **cube.try_value();
    CHECK(resource.asset.assetId == k_cubeMeshId && !resource.asset.materialAssetId && !resource.material);
    CHECK(resource.mesh && resource.mesh->positions().size() == 24 && resource.mesh->index_count() == 36);

    const auto missing = manager->load_model(*projectId.try_value());
    CHECK(!missing.has_value() && missing.try_error()->operation.starts_with("ResourceManager.missing_reader:"));
    manager.reset();
    CHECK(resource.mesh->index_count() == 36);
    return true;
}

/// @brief Model から Texture までの依存を共有し、読込失敗後に再試行できることを確認する
bool verify_dependency_lifetime()
{
    using namespace cue;
    int reads = 0;
    int modelReads = 0;
    auto created = ResourceManager::create({
        [&](const AssetId &a_id)
        {
            if (++reads == 1)
                return textureResult::failure({ErrorCategory::InvalidArgument, "Test.texture_missing"});
            return load_test_texture(a_id);
        },
        [](const AssetId &a_id)
        {
            MaterialAsset material;
            material.assetId = a_id.text();
            material.baseColorTexture = k_textureId;
            return Result<MaterialAsset>::success(std::move(material));
        },
        [&](const AssetId &a_id)
        {
            ++modelReads;
            auto mesh = create_cube_mesh();
            if (!mesh.has_value())
                return Result<ModelData>::failure(*mesh.try_error());
            return Result<ModelData>::success({{a_id.text(), {}, std::string(k_materialId)}, mesh.take_value()});
        },
    });
    const auto cubeId = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    const auto modelId = AssetId::parse(k_modelId, AssetKind::Model);
    const auto materialId = AssetId::parse(k_materialId, AssetKind::Material);
    const auto textureId = AssetId::parse(k_textureId, AssetKind::Texture);
    CHECK(created.has_value() && cubeId.has_value() && modelId.has_value() && materialId.has_value() &&
          textureId.has_value());
    auto manager = created.take_value();
    CHECK(manager->load_model(*cubeId.try_value()).has_value() && modelReads == 0);
    const auto failed = manager->load_model(*modelId.try_value());
    CHECK(!failed.has_value() && failed.try_error()->operation == "Test.texture_missing" && reads == 1 &&
          modelReads == 1);
    CHECK(!manager->load_texture(*materialId.try_value()).has_value());

    std::weak_ptr<const TextureResource> textureLease;
    {
        const auto model = manager->load_model(*modelId.try_value());
        const auto otherScene = manager->load_model(*modelId.try_value());
        const auto material = manager->load_material(*materialId.try_value());
        const auto texture = manager->load_texture(*textureId.try_value());
        CHECK(model.has_value() && otherScene.has_value() && material.has_value() && texture.has_value());
        CHECK(*model.try_value() == *otherScene.try_value());
        CHECK((*model.try_value())->material == *material.try_value());
        CHECK((*material.try_value())->texture == *texture.try_value() && reads == 2);
        textureLease = *texture.try_value();
        CHECK(!textureLease.expired());
    }
    CHECK(textureLease.expired());

    auto last = manager->load_model(*modelId.try_value());
    CHECK(last.has_value() && reads == 3);
    auto retained = last.take_value();
    const auto geometry = retained->mesh;
    textureLease = retained->material->texture;
    manager.reset();
    CHECK(!textureLease.expired());
    retained.reset();
    CHECK(textureLease.expired() && geometry && !geometry->positions().empty());
    return true;
}

/// @brief Map の色空間を検証し、描画用 Material が両方の Texture を保持することを確認する
bool verify_material_map_lifetime()
{
    using namespace cue;
    bool allowLinearMap = false;
    auto created = ResourceManager::create({
        [&](const AssetId &a_id)
        {
            const auto space = allowLinearMap && a_id.text() == k_otherTextureId ? TextureColorSpace::Linear
                                                                                : TextureColorSpace::Srgb;
            return load_test_texture(a_id, space);
        },
        [](const AssetId &a_id)
        {
            MaterialAsset material;
            material.assetId = a_id.text();
            material.baseColorTexture = k_textureId;
            material.metallicRoughness = MetallicRoughness{0.5f, 0.75f};
            material.metallicRoughnessTexture = k_otherTextureId;
            material.surface.normalTexture = k_otherTextureId;
            material.surface.occlusionTexture = k_otherTextureId;
            material.surface.emissiveTexture = k_textureId;
            return Result<MaterialAsset>::success(std::move(material));
        },
        [](const AssetId &) { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.kind"}); },
    });
    const auto materialId = AssetId::parse(k_materialId, AssetKind::Material);
    const auto textureId = AssetId::parse(k_otherTextureId, AssetKind::Texture);
    CHECK(created.has_value() && materialId.has_value() && textureId.has_value());
    auto manager = created.take_value();
    const auto invalid = manager->load_material(*materialId.try_value());
    CHECK(!invalid.has_value() &&
          invalid.try_error()->operation.starts_with("ResourceManager.metallicRoughnessTexture.requires_linear:"));
    allowLinearMap = true;
    auto loaded = manager->load_material(*materialId.try_value());
    CHECK(loaded.has_value());
    auto material = loaded.take_value();
    std::weak_ptr<const TextureResource> map;
    {
        const auto texture = manager->load_texture(*textureId.try_value());
        CHECK(texture.has_value() && *texture.try_value() == material->metallicRoughnessTexture);
        CHECK(material->normalTexture == material->metallicRoughnessTexture &&
              material->occlusionTexture == material->normalTexture && material->emissiveTexture == material->texture);
        CHECK(material->texture && material->texture != material->metallicRoughnessTexture &&
              material->texture->data.colorSpace == TextureColorSpace::Srgb &&
              material->metallicRoughnessTexture->data.colorSpace == TextureColorSpace::Linear);
        map = *texture.try_value();
    }
    manager.reset();
    CHECK(!map.expired());
    material.reset();
    CHECK(map.expired());
    return true;
}

/// @brief 一つの読込に合流する別 Thread と、その一部だけの取消を検証する
bool verify_overlapping_requests()
{
    using namespace cue;
    std::atomic<int> reads{0};
    std::latch started{1};
    std::latch finish{1};
    auto created = ResourceManager::create({
        [&](const AssetId &a_id)
        {
            if (reads.fetch_add(1) == 0)
                started.count_down();
            finish.wait();
            return load_test_texture(a_id);
        },
        [](const AssetId &) { return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "Test.kind"}); },
        [](const AssetId &) { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.kind"}); },
    });
    const auto id = AssetId::parse(k_textureId, AssetKind::Texture);
    CHECK(created.has_value() && id.has_value());
    auto manager = created.take_value();
    std::shared_ptr<const TextureResource> first;
    std::shared_ptr<const TextureResource> second;
    bool isCancelled = false;
    const auto request = [&](std::shared_ptr<const TextureResource> &a_output)
    {
        auto loaded = manager->load_texture(*id.try_value());
        if (loaded.has_value())
            a_output = loaded.take_value();
    };
    std::jthread owner([&] { request(first); });
    started.wait();
    std::jthread waiter([&] { request(second); });
    std::stop_source stop;
    std::jthread cancelled([&]
    {
        const auto loaded = manager->load_texture(*id.try_value(), stop.get_token());
        isCancelled = !loaded.has_value() && loaded.try_error()->operation == "ResourceManager.cancelled";
    });
    stop.request_stop();
    // 共有 Reader の完了を止めたままでも、取消した取得者は戻れる
    cancelled.join();
    finish.count_down();
    waiter.join();
    owner.join();
    CHECK(isCancelled && first && first == second && reads == 1);
    return true;
}

/// @brief 実際の Worker と停止通知を使いながら Platform 実装に依存せずに検証する
class TestThread final : public cue::Thread
{
  public:
    /// @brief Thread の回収まで Routine と実行結果を所有する
    explicit TestThread(cue::ThreadRoutine a_routine)
        : m_worker([this, routine = std::move(a_routine)](std::stop_token a_stop)
                   {
                       try
                       {
                           m_result = routine(a_stop);
                       }
                       catch (...)
                       {
                           m_result = cue::Result<void>::failure({cue::ErrorCategory::Fatal, "Test.worker_exception"});
                       }
                   })
    {
    }

    /// @brief Reader の終了を要求し、Worker に伝える
    void request_stop() noexcept override
    {
        static_cast<void>(m_worker.request_stop());
    }

    /// @brief 実行中の資源を回収し、Worker が保存した結果を返す
    [[nodiscard]] cue::Result<void> join() override
    {
        if (m_worker.joinable())
            m_worker.join();
        return m_result.has_value() ? cue::Result<void>::success() : cue::Result<void>::failure(*m_result.try_error());
    }

    /// @brief Worker の識別子を Platform 契約に合わせて返す
    [[nodiscard]] std::thread::id id() const noexcept override
    {
        return m_worker.get_id();
    }

  private:
    cue::Result<void> m_result = cue::Result<void>::success();
    std::jthread m_worker;
};

/// @brief ResourceManager が所有する実 Thread を生成する
class TestThreadFactory final : public cue::ThreadFactory
{
  public:
    /// @brief Worker を公開する前の失敗を、同じ起動 API から再現できるようにする
    explicit TestThreadFactory(bool a_shouldFail = false) noexcept : m_shouldFail(a_shouldFail)
    {
    }

    /// @brief Worker の一意所有権を呼出側へ移す
    [[nodiscard]] cue::Result<std::unique_ptr<cue::Thread>> start(cue::ThreadRoutine a_routine) override
    {
        using threadResult = cue::Result<std::unique_ptr<cue::Thread>>;
        if (m_shouldFail)
            return threadResult::failure({cue::ErrorCategory::PlatformFailure, "Test.worker_start"});
        return threadResult::success(std::make_unique<TestThread>(std::move(a_routine)));
    }

  private:
    bool m_shouldFail;
};

/// @brief 要求が実行中に入った位置を通知し、明示した許可か Stop まで読込を保留する
class ReadGate final
{
  public:
    /// @brief Worker の開始を観測する。失敗時の Test Process 停止を防ぐため期限を設ける
    [[nodiscard]] bool wait_for_start()
    {
        std::unique_lock lock(m_mutex);
        return m_changed.wait_for(lock, std::chrono::seconds(3), [this] { return m_hasStarted; });
    }

    /// @brief 要求が停止可能な箇所へ到達したことを通知してから完了を待つ
    [[nodiscard]] bool wait_for_release(std::stop_token a_stop)
    {
        std::unique_lock lock(m_mutex);
        m_hasStarted = true;
        m_changed.notify_all();
        return m_changed.wait_for(lock, a_stop, std::chrono::seconds(4), [this] { return m_isReleased; });
    }

    /// @brief テスト側が観測を終え、Worker が成功結果を作ることを許可する
    void release()
    {
        std::lock_guard lock(m_mutex);
        m_isReleased = true;
        m_changed.notify_all();
    }

  private:
    std::mutex m_mutex;
    std::condition_variable_any m_changed;
    bool m_hasStarted = false;
    bool m_isReleased = false;
};

/// @brief Texture の Reader を差し替え、Model から Material と Texture に至る依存を付ける
[[nodiscard]] cue::AsyncResourceLoaders test_readers(decltype(cue::AsyncResourceLoaders::readTexture) a_texture)
{
    using namespace cue;
    return {std::move(a_texture),
            [](const AssetId &a_id, std::stop_token)
            {
                MaterialAsset material;
                material.assetId = a_id.text();
                material.baseColorTexture = k_textureId;
                return Result<MaterialAsset>::success(std::move(material));
            },
            [](const AssetId &a_id, std::stop_token)
            {
                auto mesh = create_cube_mesh();
                if (!mesh.has_value())
                    return Result<ModelData>::failure(*mesh.try_error());
                return Result<ModelData>::success({{a_id.text(), {}, std::string(k_materialId)}, mesh.take_value()});
            }};
}

/// @brief 非同期 API の結果を状態で待つ。待機は Test Thread だけで実施する
[[nodiscard]] bool wait_for_status(const cue::ResourceRequest &a_request, cue::ResourceRequestStatus a_expected)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto status = a_request.status();
    while (status == cue::ResourceRequestStatus::Loading && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        status = a_request.status();
    }
    return status == a_expected;
}

/// @brief 結果が Ready のときだけ、期待した型の所有参照を取得する
template <class T> [[nodiscard]] std::shared_ptr<const T> poll_resource(const cue::ResourceRequest &a_request)
{
    const auto result = a_request.poll();
    if (!result.has_value() || !*result.try_value())
        return {};
    const auto *resource = std::get_if<std::shared_ptr<const T>>(&**result.try_value());
    return resource ? *resource : nullptr;
}

/// @brief 起動の取消が Texture まで届き、実行時にも生存中の Scene と描画資産を共有する
bool verify_startup_handoff()
{
    using namespace cue;
    auto allocator = MemoryAllocator::create({2});
    CHECK(allocator.has_value());
    const std::byte *sceneAddress = nullptr;
    std::atomic<int> sceneReads{0};
    std::atomic<int> textureReads{0};
    std::stop_source firstStart;
    auto loaders = test_readers([&](const AssetId &a_id, std::stop_token a_stop)
    {
        if (textureReads.fetch_add(1) == 0)
        {
            firstStart.request_stop();
            if (a_stop.stop_requested())
                return textureResult::failure({ErrorCategory::InvalidState, "Test.startup_cancelled"});
        }
        return load_test_texture(a_id);
    });
    loaders.readScene = [&](const AssetId &, std::stop_token)
    {
        ++sceneReads;
        auto payload = (*allocator.try_value())->allocate(2);
        if (auto *buffer = payload.try_value())
        {
            auto bytes = buffer->bytes();
            bytes[0] = std::byte{0x43};
            bytes[1] = std::byte{0x55};
            sceneAddress = bytes.data();
        }
        return payload;
    };
    auto created = ResourceManager::create_for_startup(std::move(loaders));
    auto sceneId = AssetId::parse(k_sceneId, AssetKind::Scene);
    auto modelId = AssetId::parse(k_modelId, AssetKind::Model);
    auto cubeId = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    auto textureId = AssetId::parse(k_textureId, AssetKind::Texture);
    CHECK(created.has_value() && sceneId.has_value() && modelId.has_value() && cubeId.has_value() && textureId.has_value());
    auto manager = created.take_value();

    // 起動用 Thread の終了を同期点にし、この後の要求を受ける Main へ Manager と参照を渡す
    bool wasCancelled = false;
    std::shared_ptr<const SceneResource> startupScene;
    std::shared_ptr<const ModelResource> startupModel;
    std::shared_ptr<const ModelResource> startupCube;
    std::jthread bootstrap([&]
    {
        const auto initial = manager->load_model(*modelId.try_value(), firstStart.get_token());
        wasCancelled = !initial.has_value() && initial.try_error()->operation == "ResourceManager.cancelled";
        auto scene = manager->load_scene(*sceneId.try_value());
        auto model = manager->load_model(*modelId.try_value());
        auto cube = manager->load_model(*cubeId.try_value());
        if (scene.has_value() && model.has_value() && cube.has_value())
        {
            startupScene = scene.take_value();
            startupModel = model.take_value();
            startupCube = cube.take_value();
        }
    });
    bootstrap.join();
    CHECK(wasCancelled && startupScene && startupModel && startupCube && textureReads == 2 && sceneReads == 1);
    CHECK(startupScene->assetId == k_sceneId && startupScene->bytes().size() == 2 &&
          startupScene->bytes().data() == sceneAddress);
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 2);
    CHECK(!manager->load_scene(*modelId.try_value()).has_value());

    TestThreadFactory unavailable(true);
    auto failed = manager->start_async(unavailable);
    CHECK(!failed.has_value() && failed.try_error()->operation == "Test.worker_start");
    {
        const auto retried = manager->load_scene(*sceneId.try_value());
        CHECK(retried.has_value() && *retried.try_value() == startupScene && sceneReads == 1);
    }
    TestThreadFactory factory;
    CHECK(manager->start_async(factory).has_value() && !manager->start_async(factory).has_value());

    {
        const auto scene = manager->load_scene(*sceneId.try_value());
        const auto model = manager->load_model(*modelId.try_value());
        const auto cube = manager->load_model(*cubeId.try_value());
        const auto texture = manager->load_texture(*textureId.try_value());
        CHECK(scene.has_value() && *scene.try_value() == startupScene && model.has_value() &&
              *model.try_value() == startupModel && cube.has_value() && *cube.try_value() == startupCube &&
              texture.has_value() && *texture.try_value() == startupModel->material->texture);
        auto request = manager->request(*sceneId.try_value());
        CHECK(request.has_value() && wait_for_status(*request.try_value(), ResourceRequestStatus::Ready) &&
              poll_resource<SceneResource>(*request.try_value()) == startupScene);
        CHECK(textureReads == 2 && sceneReads == 1 && manager->shutdown().has_value());
    }
    // Manager の終了後でも最後の利用者が持つ Scene は読める。返却は利用者の破棄時に行う
    manager.reset();
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 2 && startupScene->bytes()[1] == std::byte{0x55});
    startupScene.reset();
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 0);
    return true;
}

/// @brief 同じ Worker で子 Effect・Model・Material・Texture を読んでも待ち合わせが循環しない
bool verify_async_effect()
{
    using namespace cue;
    TestThreadFactory factory;
    std::atomic<unsigned> textureReads{0};
    auto readers = test_readers([&](const AssetId &a_id, std::stop_token)
    {
        ++textureReads;
        return load_test_texture(a_id);
    });
    std::atomic<unsigned> childReads{0};
    constexpr std::string_view k_childId = "8ded24fe-1b0b-4d77-bfa2-b01b55ac1177";
    readers.readEffect = [&](const AssetId &a_id, std::stop_token)
    {
        EffectAsset asset;
        asset.assetId = a_id.text();
        asset.emitters.front().textureAssetId = k_textureId;
        if (a_id.text() == k_childId)
        {
            ++childReads;
            asset.emitters.front().renderMode = EffectRenderMode::Mesh;
            asset.emitters.front().modelAssetId = k_modelId;
            asset.emitters.front().materialAssetId = k_materialId;
        }
        else
        {
            // 共有される子定義と同じ Texture を一回の要求で一度だけ読み込む
            EffectEmitterDesc nested;
            nested.node.kind = EffectNodeKind::Effect;
            nested.node.assetId = k_childId;
            nested.node.id = 2;
            asset.emitters.push_back(nested);
            nested.node.id = 3;
            asset.emitters.push_back(nested);
        }
        return Result<EffectAsset>::success(std::move(asset));
    };
    auto created = ResourceManager::create_async(std::move(readers), factory);
    const auto id = AssetId::parse("65abd571-53f1-447a-8b23-7afedb9e0245", AssetKind::Effect);
    CHECK(created.has_value() && id.has_value());
    auto manager = created.take_value();
    auto request = manager->request(*id.try_value());
    CHECK(request.has_value() && wait_for_status(*request.try_value(), ResourceRequestStatus::Ready));
    const auto effect = poll_resource<EffectResource>(*request.try_value());
    CHECK(effect && effect->textures.size() == 1 && effect->textures.front() && textureReads == 1);
    CHECK(effect->childEffects.size() == 1 && effect->childEffects.front().asset.assetId == k_childId && childReads == 1);
    CHECK(effect->models.size() == 1 && effect->materials.size() == 1);
    CHECK(effect->models.front()->mesh && effect->models.front()->mesh->index_count() == 36 &&
          effect->models.front()->material == effect->materials.front() &&
          effect->materials.front()->texture == effect->textures.front());
    return manager->shutdown().has_value();
}

/// @brief Scene ごとの参照を共有し、一部の取消と最後の参照の返却が別に働くことを確認する
bool verify_async_sharing()
{
    using namespace cue;
    TestThreadFactory factory;
    ReadGate gate;
    std::atomic<int> reads{0};
    auto created = ResourceManager::create_async(test_readers([&](const AssetId &a_id, std::stop_token a_stop)
    {
        if (reads.fetch_add(1) == 0 && !gate.wait_for_release(a_stop))
            return textureResult::failure({ErrorCategory::InvalidState, "Test.texture_gate"});
        return load_test_texture(a_id);
    }), factory);
    const auto id = AssetId::parse(k_textureId, AssetKind::Texture);
    const auto cube = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    CHECK(created.has_value() && id.has_value() && cube.has_value());
    auto manager = created.take_value();

    auto first = manager->request(*id.try_value());
    CHECK(first.has_value() && gate.wait_for_start());
    auto second = manager->request(*id.try_value());
    auto third = manager->request(*id.try_value());
    CHECK(second.has_value() && third.has_value());
    const auto pending = first.try_value()->poll();
    CHECK(pending.has_value() && !*pending.try_value());
    first.try_value()->cancel();
    CHECK(first.try_value()->status() == ResourceRequestStatus::Cancelled && !first.try_value()->poll().has_value());
    CHECK(second.try_value()->status() == ResourceRequestStatus::Loading && reads == 1);
    gate.release();

    auto secondScene = second.take_value();
    auto thirdScene = third.take_value();
    CHECK(wait_for_status(secondScene, ResourceRequestStatus::Ready) &&
          thirdScene.status() == ResourceRequestStatus::Ready);
    std::weak_ptr<const TextureResource> lifetime;
    {
        const auto resource = poll_resource<TextureResource>(secondScene);
        CHECK(resource && resource == poll_resource<TextureResource>(thirdScene) && reads == 1);
        lifetime = resource;
    }
    secondScene = {};
    CHECK(!lifetime.expired() && poll_resource<TextureResource>(thirdScene));
    thirdScene = {};

    // 次の資源より前に、先の Work Item が Worker 自身の一時参照を手放す
    auto barrier = manager->request(*cube.try_value());
    CHECK(barrier.has_value() && wait_for_status(*barrier.try_value(), ResourceRequestStatus::Ready));
    CHECK(lifetime.expired());
    auto reloaded = manager->request(*id.try_value());
    CHECK(reloaded.has_value() && wait_for_status(*reloaded.try_value(), ResourceRequestStatus::Ready) && reads == 2);
    CHECK(manager->shutdown().has_value());
    manager.reset();
    CHECK(poll_resource<TextureResource>(*reloaded.try_value()));
    return true;
}

/// @brief 最後の読込要求の取消で Stop を送り、終了時に実行中と未実行の要求を回収する
bool verify_async_cancellation()
{
    using namespace cue;
    TestThreadFactory factory;
    ReadGate firstGate;
    ReadGate shutdownGate;
    std::atomic<int> reads{0};
    std::atomic<int> cancellations{0};
    auto created = ResourceManager::create_async(test_readers([&](const AssetId &a_id, std::stop_token a_stop)
    {
        const auto read = reads.fetch_add(1);
        auto &gate = a_id.text() == k_textureId ? firstGate : shutdownGate;
        if ((read == 0 || a_id.text() != k_textureId) && !gate.wait_for_release(a_stop))
        {
            if (a_stop.stop_requested())
                ++cancellations;
            return textureResult::failure({ErrorCategory::InvalidState, "Test.texture_gate"});
        }
        return load_test_texture(a_id);
    }), factory);
    const auto id = AssetId::parse(k_textureId, AssetKind::Texture);
    const auto other = AssetId::parse(k_otherTextureId, AssetKind::Texture);
    const auto cube = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    CHECK(created.has_value() && id.has_value() && other.has_value() && cube.has_value());
    auto manager = created.take_value();

    auto first = manager->request(*id.try_value());
    CHECK(first.has_value() && firstGate.wait_for_start());
    first.try_value()->cancel();
    auto retry = manager->request(*id.try_value());
    CHECK(retry.has_value() && wait_for_status(*retry.try_value(), ResourceRequestStatus::Ready));
    CHECK(reads == 2 && cancellations == 1 && first.try_value()->status() == ResourceRequestStatus::Cancelled);

    auto active = manager->request(*other.try_value());
    CHECK(active.has_value() && shutdownGate.wait_for_start());
    auto queued = manager->request(*cube.try_value());
    CHECK(queued.has_value() && queued.try_value()->status() == ResourceRequestStatus::Loading);
    CHECK(manager->shutdown().has_value() && manager->shutdown().has_value() && cancellations == 2);
    CHECK(!manager->request(*id.try_value()).has_value());
    manager.reset();
    CHECK(active.try_value()->status() == ResourceRequestStatus::Cancelled && !active.try_value()->poll().has_value());
    CHECK(queued.try_value()->status() == ResourceRequestStatus::Cancelled && !queued.try_value()->poll().has_value());
    CHECK(poll_resource<TextureResource>(*retry.try_value()));
    return true;
}

/// @brief Worker の読み込み中と Scene の参照中は同じ Asset 予算に課金し、最後の参照で回収する
bool verify_scene_budget_cycles()
{
    using namespace cue;
    const auto before = cpu_memory_statistics(CpuMemoryUse::Asset);
    auto allocator = create_cpu_allocator(CpuMemoryUse::Asset);
    auto id = AssetId::parse(k_sceneId, AssetKind::Scene);
    CHECK(allocator.has_value() && id.has_value());
    TestThreadFactory factory;
    for (int cycle = 0; cycle < 3; ++cycle)
    {
        ReadGate gate;
        auto loaders = test_readers([](const AssetId &a_id, std::stop_token) { return load_test_texture(a_id); });
        loaders.readScene = [&](const AssetId &, std::stop_token)
        {
            auto bytes = (*allocator.try_value())->allocate(64);
            // 取消要求より遅れて完了する I/O を再現する。2 回目の読込は開いた Gate を通過する
            if (!gate.wait_for_release({}))
            {
                return Result<MemoryBuffer>::failure({ErrorCategory::InvalidState, "Test.scene_gate"});
            }
            return bytes;
        };
        auto created = ResourceManager::create_async(std::move(loaders), factory);
        CHECK(created.has_value());
        auto manager = created.take_value();
        auto first = manager->request(*id.try_value());
        CHECK(first.has_value() && gate.wait_for_start());
        first.try_value()->cancel();
        const auto duringCancel = cpu_memory_statistics(CpuMemoryUse::Asset);
        gate.release();
        CHECK(duringCancel.allocatedBytes == before.allocatedBytes + 64);
        auto retry = manager->request(*id.try_value());
        CHECK(retry.has_value() && wait_for_status(*retry.try_value(), ResourceRequestStatus::Ready));
        auto scene = poll_resource<SceneResource>(*retry.try_value());
        CHECK(scene && scene->bytes().size() == 64);
        retry.try_value()->cancel();
        CHECK(manager->shutdown().has_value());
        manager.reset();
        CHECK(cpu_memory_statistics(CpuMemoryUse::Asset).allocatedBytes == before.allocatedBytes + 64);
        scene.reset();
        const auto after = cpu_memory_statistics(CpuMemoryUse::Asset);
        CHECK(after.pendingBytes == 0 && after.allocatedBytes == before.allocatedBytes);
        CHECK(after.allocationCount - before.allocationCount == after.releaseCount - before.releaseCount);
    }
    return true;
}

/// @brief 下位依存の失敗と取消を区別し、同じ ID の再要求で依存ごと読み直せることを確認する
bool verify_async_dependency_failure()
{
    using namespace cue;
    TestThreadFactory factory;
    std::atomic<int> reads{0};
    auto created = ResourceManager::create_async(test_readers([&](const AssetId &a_id, std::stop_token)
    {
        const auto attempt = reads.fetch_add(1);
        if (attempt == 0)
            return textureResult::failure({ErrorCategory::InvalidArgument, "Test.texture_missing"});
        if (attempt == 1)
            return textureResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
        return load_test_texture(a_id);
    }), factory);
    const auto id = AssetId::parse(k_modelId, AssetKind::Model);
    CHECK(created.has_value() && id.has_value());
    auto manager = created.take_value();

    auto first = manager->request(*id.try_value());
    CHECK(first.has_value() && wait_for_status(*first.try_value(), ResourceRequestStatus::Failed));
    const auto failed = first.try_value()->poll();
    CHECK(!failed.has_value() && failed.try_error()->operation == "Test.texture_missing");

    auto cancelled = manager->request(*id.try_value());
    CHECK(cancelled.has_value() && wait_for_status(*cancelled.try_value(), ResourceRequestStatus::Cancelled));

    auto retry = manager->request(*id.try_value());
    CHECK(retry.has_value() && wait_for_status(*retry.try_value(), ResourceRequestStatus::Ready));
    const auto model = poll_resource<ModelResource>(*retry.try_value());
    CHECK(model && model->material && model->material->texture && model->material->texture->assetId == k_textureId);
    CHECK(first.try_value()->status() == ResourceRequestStatus::Failed && reads == 3);
    return true;
}

/// @brief 下位依存と同じ ID を直接要求し、親の取消後も直接要求が同じ読込から結果を受け取る
bool verify_async_dependency_sharing()
{
    using namespace cue;
    TestThreadFactory factory;
    ReadGate modelGate;
    ReadGate textureGate;
    std::atomic<int> reads{0};
    auto loaders = test_readers([&](const AssetId &a_id, std::stop_token a_stop)
    {
        ++reads;
        if (!textureGate.wait_for_release(a_stop) || a_stop.stop_requested())
            return textureResult::failure({ErrorCategory::InvalidState, "Test.dependency_cancelled"});
        return load_test_texture(a_id);
    });
    loaders.readModel = [&, readModel = std::move(loaders.readModel)](const AssetId &a_id, std::stop_token a_stop)
    {
        if (!modelGate.wait_for_release(a_stop))
            return Result<ModelData>::failure({ErrorCategory::InvalidState, "Test.model_gate"});
        return readModel(a_id, a_stop);
    };
    auto created = ResourceManager::create_async(std::move(loaders), factory);
    const auto modelId = AssetId::parse(k_modelId, AssetKind::Model);
    const auto textureId = AssetId::parse(k_textureId, AssetKind::Texture);
    CHECK(created.has_value() && modelId.has_value() && textureId.has_value());
    auto manager = created.take_value();

    auto first = manager->request(*modelId.try_value());
    CHECK(first.has_value() && modelGate.wait_for_start());
    auto texture = manager->request(*textureId.try_value());
    CHECK(texture.has_value());
    modelGate.release();
    CHECK(textureGate.wait_for_start());
    first.try_value()->cancel();
    textureGate.release();

    CHECK(wait_for_status(*texture.try_value(), ResourceRequestStatus::Ready) && reads == 1);
    auto retry = manager->request(*modelId.try_value());
    CHECK(retry.has_value() && wait_for_status(*retry.try_value(), ResourceRequestStatus::Ready));
    const auto model = poll_resource<ModelResource>(*retry.try_value());
    CHECK(model && model->material && model->material->texture == poll_resource<TextureResource>(*texture.try_value()));
    CHECK(reads == 1 && first.try_value()->status() == ResourceRequestStatus::Cancelled);
    return true;
}

/// @brief V2 の全 Slot を同じ読込経路に乗せ、共有する Material と Texture を一度だけ読む
bool verify_multi_mesh_materials()
{
    using namespace cue;
    constexpr std::string_view otherMaterial = "7a614392-2ed8-4984-a2db-c1094a165bad";
    TestThreadFactory factory;
    std::atomic<int> textureReads{0};
    std::atomic<int> materialReads{0};
    auto loaders = test_readers([&](const AssetId &a_id, std::stop_token)
    {
        ++textureReads;
        return load_test_texture(a_id);
    });
    loaders.readMaterial = [&, readMaterial = std::move(loaders.readMaterial)](const AssetId &a_id, std::stop_token a_stop)
    {
        ++materialReads;
        return readMaterial(a_id, a_stop);
    };
    loaders.readModel = [readModel = std::move(loaders.readModel), otherMaterial](
        const AssetId &a_id, std::stop_token a_stop)
    {
        auto loaded = readModel(a_id, a_stop);
        if (loaded.has_value())
        {
            auto &model = *loaded.try_value();
            model.asset.materialAssetId.reset();
            model.asset.materialSlots = {{"default", "Default", std::string(k_materialId)},
                {"c807e791-9a8a-481d-bb69-d0e56906477c", "Alternate", std::string(otherMaterial)},
                {"c807e791-9a8a-481d-bb69-d0e56906477d", "Unassigned", std::nullopt},
                {"c807e791-9a8a-481d-bb69-d0e56906477e", "Shared", std::string(k_materialId)}};
            model.asset.meshes = {{"Cube", 0, static_cast<std::uint32_t>(model.mesh.positions().size()),
                                  {{0, model.mesh.index_count(), "default"}}}};
        }
        return loaded;
    };
    auto created = ResourceManager::create_async(std::move(loaders), factory);
    const auto modelId = AssetId::parse(k_modelId, AssetKind::Model);
    CHECK(created.has_value() && modelId.has_value());
    auto manager = created.take_value();
    auto request = manager->request(*modelId.try_value());
    CHECK(request.has_value() && wait_for_status(*request.try_value(), ResourceRequestStatus::Ready));
    const auto model = poll_resource<ModelResource>(*request.try_value());
    CHECK(model && !model->material && model->materials.size() == 4);
    const auto &slots = model->materials;
    CHECK(slots[0] && slots[1] && !slots[2] && slots[3] == slots[0] && slots[0] != slots[1] &&
          slots[0]->texture == slots[1]->texture && slots[0]->texture);
    CHECK(materialReads == 2 && textureReads == 1);
    return true;
}

/// @brief 未開始の先読みを通常要求で昇格し、Queue が満杯なら別の先読みだけを退避する
bool verify_streaming_priority()
{
    using namespace cue;
    TestThreadFactory factory;
    ReadGate firstGate;
    std::atomic<int> reads{0};
    std::atomic<int> thirdOrder{0};
    std::atomic<int> fourthOrder{0};
    auto created = ResourceManager::create_async(test_readers([&](const AssetId &a_id, std::stop_token a_stop)
    {
        const auto order = ++reads;
        if (a_id.text() == k_textureId && !firstGate.wait_for_release(a_stop))
            return textureResult::failure({ErrorCategory::InvalidState, "Test.texture_gate"});
        if (a_id.text() == k_thirdTextureId)
            thirdOrder = order;
        if (a_id.text() == k_fourthTextureId)
            fourthOrder = order;
        return load_test_texture(a_id);
    }), factory, {.maxQueued = 2});
    const auto firstId = AssetId::parse(k_textureId, AssetKind::Texture);
    const auto secondId = AssetId::parse(k_otherTextureId, AssetKind::Texture);
    const auto thirdId = AssetId::parse(k_thirdTextureId, AssetKind::Texture);
    const auto fourthId = AssetId::parse(k_fourthTextureId, AssetKind::Texture);
    CHECK(created.has_value() && firstId.has_value() && secondId.has_value() && thirdId.has_value() &&
          fourthId.has_value());
    auto manager = created.take_value();
    auto active = manager->request(*firstId.try_value());
    CHECK(active.has_value() && firstGate.wait_for_start());
    auto displaced = manager->request(*secondId.try_value(), ResourceRequestPriority::Prefetch);
    auto promoted = manager->request(*thirdId.try_value(), ResourceRequestPriority::Prefetch);
    auto demand = manager->request(*thirdId.try_value());
    auto next = manager->request(*fourthId.try_value());
    CHECK(displaced.has_value() && promoted.has_value() && demand.has_value() && next.has_value() &&
          displaced.try_value()->status() == ResourceRequestStatus::Cancelled);
    const auto full = manager->request(*secondId.try_value());
    CHECK(!full.has_value() && full.try_error()->operation == "ResourceManager.queue_full");
    firstGate.release();
    CHECK(wait_for_status(*active.try_value(), ResourceRequestStatus::Ready) &&
          wait_for_status(*demand.try_value(), ResourceRequestStatus::Ready) &&
          wait_for_status(*next.try_value(), ResourceRequestStatus::Ready));
    CHECK(thirdOrder == 2 && fourthOrder == 3 && reads == 3 &&
          poll_resource<TextureResource>(*promoted.try_value()) == poll_resource<TextureResource>(*demand.try_value()));
    return manager->shutdown().has_value();
}

/// @brief Cache の上限、古い値の再取得、上限超過 Asset の利用者所有を確認する
bool verify_streaming_cache()
{
    using namespace cue;
    TestThreadFactory factory;
    std::atomic<int> reads{0};
    auto created = ResourceManager::create_async(test_readers([&](const AssetId &a_id, std::stop_token)
    {
        ++reads;
        TextureData data;
        data.width = a_id.text() == k_thirdTextureId ? 32 : 16;
        data.height = 16;
        data.bytes.resize(std::size_t{data.width} * data.height * 4);
        return textureResult::success(
            std::make_shared<const TextureResource>(TextureResource{std::move(data), a_id.text()}));
    }), factory, {.maxQueued = 2, .maxCachedBytes = 1300});
    const auto firstId = AssetId::parse(k_textureId, AssetKind::Texture);
    const auto secondId = AssetId::parse(k_otherTextureId, AssetKind::Texture);
    const auto oversizedId = AssetId::parse(k_thirdTextureId, AssetKind::Texture);
    const auto barrierId = AssetId::parse(k_sceneId, AssetKind::Scene);
    CHECK(created.has_value() && firstId.has_value() && secondId.has_value() && oversizedId.has_value() &&
          barrierId.has_value());
    auto manager = created.take_value();

    auto first = manager->request(*firstId.try_value());
    CHECK(first.has_value() && wait_for_status(*first.try_value(), ResourceRequestStatus::Ready));
    auto owned = poll_resource<TextureResource>(*first.try_value());
    std::weak_ptr<const TextureResource> firstWeak = owned;
    first.try_value()->cancel();
    owned.reset();
    CHECK(!firstWeak.expired());
    auto reused = manager->request(*firstId.try_value());
    CHECK(reused.has_value() && wait_for_status(*reused.try_value(), ResourceRequestStatus::Ready) && reads == 1);
    reused.try_value()->cancel();

    auto second = manager->request(*secondId.try_value());
    CHECK(second.has_value() && wait_for_status(*second.try_value(), ResourceRequestStatus::Ready));
    second.try_value()->cancel();
    // Ready 公開後の追加保持まで Worker が進んだことを、次の要求で同期する
    auto barrier = manager->request(*barrierId.try_value());
    CHECK(barrier.has_value() && wait_for_status(*barrier.try_value(), ResourceRequestStatus::Failed));
    barrier.try_value()->cancel();
    CHECK(reads == 2 && firstWeak.expired());
    auto reloaded = manager->request(*firstId.try_value());
    CHECK(reloaded.has_value() && wait_for_status(*reloaded.try_value(), ResourceRequestStatus::Ready) && reads == 3);
    reloaded.try_value()->cancel();

    auto oversized = manager->request(*oversizedId.try_value());
    CHECK(oversized.has_value() && wait_for_status(*oversized.try_value(), ResourceRequestStatus::Ready));
    auto pinned = poll_resource<TextureResource>(*oversized.try_value());
    std::weak_ptr<const TextureResource> oversizedWeak = pinned;
    oversized.try_value()->cancel();
    CHECK(pinned && !oversizedWeak.expired());
    // 単体で予算超過した Asset は、直前の小さな Cache を追い出さない
    auto stillCached = manager->request(*firstId.try_value());
    CHECK(stillCached.has_value() && wait_for_status(*stillCached.try_value(), ResourceRequestStatus::Ready) &&
          reads == 4);
    auto cachedPin = poll_resource<TextureResource>(*stillCached.try_value());
    std::weak_ptr<const TextureResource> cachedWeak = cachedPin;
    cachedPin.reset();
    stillCached.try_value()->cancel();
    pinned.reset();
    CHECK(oversizedWeak.expired());
    auto retry = manager->request(*oversizedId.try_value());
    CHECK(retry.has_value() && wait_for_status(*retry.try_value(), ResourceRequestStatus::Ready) && reads == 5);
    CHECK(manager->shutdown().has_value() && cachedWeak.expired());
    return true;
}
} // namespace

/// @brief 組み込み ID、依存、回収、読込の合流と取消を一つの Test Process で確認する
int main()
{
    const bool passed = verify_builtin_cube() && verify_dependency_lifetime() && verify_material_map_lifetime() &&
                        verify_overlapping_requests() &&
                        verify_startup_handoff() && verify_scene_budget_cycles() &&
                        verify_async_effect() && verify_async_sharing() && verify_async_cancellation() && verify_async_dependency_failure() &&
                        verify_async_dependency_sharing() && verify_multi_mesh_materials() &&
                        verify_streaming_priority() && verify_streaming_cache();
    return passed ? 0 : 1;
}
