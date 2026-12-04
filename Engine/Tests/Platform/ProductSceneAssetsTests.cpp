#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/BuiltinMesh.h>
#include <Assets/ResourceManager.h>
#include <Scene/Scene.h>
#include <WindowsHost/SceneAssets.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "ProductSceneAssets test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                  \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

constexpr std::string_view k_model = "3853fa64-df01-4042-904d-000000000010";
constexpr std::string_view k_defaultMaterial = "3853fa64-df01-4042-904d-000000000011";
constexpr std::string_view k_overrideMaterial = "3853fa64-df01-4042-904d-000000000012";
constexpr std::string_view k_texture = "3853fa64-df01-4042-904d-000000000013";
} // namespace

/// @brief 同じ Model の再利用、非 Active Cube、直接と間接の Material、共有 Texture の保持を確認する
int main()
{
    using namespace cue;
    unsigned modelReads = 0;
    unsigned materialReads = 0;
    unsigned textureReads = 0;
    auto manager = ResourceManager::create({
        [&](const AssetId &a_id)
        {
            using textureResult = Result<std::shared_ptr<const TextureResource>>;
            if (a_id.text() != k_texture)
                return textureResult::failure({ErrorCategory::InvalidArgument, "Test.texture_id"});
            ++textureReads;
            return textureResult::success(std::make_shared<TextureResource>(TextureResource{{}, a_id.text()}));
        },
        [&](const AssetId &a_id)
        {
            ++materialReads;
            MaterialAsset material;
            material.assetId = a_id.text();
            material.baseColorTexture = k_texture;
            return Result<MaterialAsset>::success(std::move(material));
        },
        [&](const AssetId &a_id)
        {
            ++modelReads;
            auto geometry = create_cube_mesh();
            if (!geometry.has_value())
                return Result<ModelData>::failure(*geometry.try_error());
            return Result<ModelData>::success({{a_id.text(), {}, std::string(k_defaultMaterial)}, geometry.take_value()});
        },
    });
    CHECK(manager.has_value());

    SceneDescriptor descriptor;
    descriptor.sceneId = "3853fa64-df01-4042-904d-000000000020";
    descriptor.name = "Startup";
    constexpr std::array objectIds{"3853fa64-df01-4042-904d-000000000021", "3853fa64-df01-4042-904d-000000000022",
                                   "3853fa64-df01-4042-904d-000000000023"};
    for (const auto *id : objectIds)
    {
        SceneObjectDescriptor object;
        object.objectId = id;
        object.name = "Mesh";
        object.transform.emplace();
        object.mesh = SceneMeshDescriptor{std::string(k_model)};
        descriptor.objects.push_back(std::move(object));
    }
    descriptor.objects.front().material = SceneMaterialDescriptor{std::string(k_overrideMaterial)};
    descriptor.objects.back().mesh.emplace();
    descriptor.objects.back().isActive = false;
    auto scene = Scene::create(std::move(descriptor));
    CHECK(scene.has_value());

    auto assets = load_product_assets(*scene.try_value(), **manager.try_value());
    CHECK(assets.has_value() && modelReads == 1 && materialReads == 2 && textureReads == 1);
    const auto &selected = *assets.try_value();
    CHECK(selected.models.size() == 2 && selected.builtinCube && selected.render.meshes.size() == 1 &&
          selected.render.meshes.front().assetId == k_model && selected.render.materials.size() == 2);
    CHECK(selected.render.materials.front().assetId == k_defaultMaterial &&
          selected.render.materials.back().assetId == k_overrideMaterial &&
          selected.render.materials.front().texture == selected.render.materials.back().texture);

    const auto cube = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    CHECK(cube.has_value());
    auto sharedCube = (*manager.try_value())->load_model(*cube.try_value());
    CHECK(sharedCube.has_value() && (*sharedCube.try_value())->mesh == selected.builtinCube);
    return 0;
}
