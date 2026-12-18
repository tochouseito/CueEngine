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
constexpr std::string_view k_surfaceTexture = "3853fa64-df01-4042-904d-000000000014";
} // namespace

/// @brief Model と Texture を再利用し、直接参照と間接参照それぞれの Alpha 設定を描画へ渡す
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
            const bool isSurface = a_id.text() == k_surfaceTexture;
            if (a_id.text() != k_texture && !isSurface)
                return textureResult::failure({ErrorCategory::InvalidArgument, "Test.texture_id"});
            ++textureReads;
            TextureData data;
            data.colorSpace = isSurface ? TextureColorSpace::Linear : TextureColorSpace::Srgb;
            data.width = data.height = 1;
            data.bytes.resize(4);
            return textureResult::success(
                std::make_shared<TextureResource>(TextureResource{std::move(data), a_id.text()}));
        },
        [&](const AssetId &a_id)
        {
            ++materialReads;
            MaterialAsset material;
            material.assetId = a_id.text();
            material.baseColorTexture = k_texture;
            material.metallicRoughness.emplace(0.4f, 0.7f);
            material.metallicRoughnessTexture = k_surfaceTexture;
            material.alpha = {MaterialAlphaMode::Masked, 0.25f};
            if (a_id.text() == k_overrideMaterial)
            {
                material.alphaOverride = MaterialAlpha{MaterialAlphaMode::Opaque};
            }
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
    CHECK(assets.has_value() && modelReads == 1 && materialReads == 2 && textureReads == 2);
    const auto &selected = *assets.try_value();
    CHECK(selected.models.size() == 2 && selected.builtinCube && selected.render.meshes.size() == 1 &&
          selected.render.meshes.front().assetId == k_model && selected.render.materials.size() == 2);
    CHECK(selected.render.materials.front().assetId == k_defaultMaterial &&
          selected.render.materials.back().assetId == k_overrideMaterial &&
          selected.render.materials.front().texture == selected.render.materials.back().texture);
    CHECK(selected.render.materials.front().alpha == MaterialAlpha{MaterialAlphaMode::Masked, 0.25f} &&
          selected.render.materials.back().alpha.mode == MaterialAlphaMode::Opaque);
    const auto &surface = selected.render.materials.front().metallicRoughnessTexture;
    CHECK(surface && surface->assetId == k_surfaceTexture && surface->data.colorSpace == TextureColorSpace::Linear &&
          surface == selected.render.materials.back().metallicRoughnessTexture);

    const auto cube = AssetId::parse(k_cubeMeshId, AssetKind::Model);
    CHECK(cube.has_value());
    auto sharedCube = (*manager.try_value())->load_model(*cube.try_value());
    CHECK(sharedCube.has_value() && (*sharedCube.try_value())->mesh == selected.builtinCube);
    return 0;
}
