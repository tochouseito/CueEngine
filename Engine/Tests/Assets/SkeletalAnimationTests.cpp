#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Animation/SkeletalAnimation.h>
#include <Assets/AssetCatalog.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Foundation/Windows/Uuid.h>
#include <ModelImport/GlbImporter.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Scene/Scene.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Skeletal animation test failed at %d\n", __LINE__);                                   \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief 親子の行列、欠けた Track の基準値、巻き戻しを既知の姿勢で検証する
int test_sampling()
{
    std::array<cue::SkeletalJointDesc, 3> joints;
    joints[0].name = "Root";
    joints[1].name = "OtherRoot";
    joints[2].name = "Child";
    joints[2].parent = 0;
    joints[2].restPose.position.y = 2.0f;
    cue::AnimationClipDesc clip{"Move", 1.0f, std::vector<cue::AnimationTrackDesc>(joints.size())};
    clip.tracks[0].translations = {{0.0f, {}}, {1.0f, {4.0f, 0.0f, 0.0f}}};
    auto animation = cue::SkeletalAnimation::create(joints, std::span{&clip, 1});
    CHECK(animation.has_value());
    std::array<cue::math::float4x4, 3> matrices;
    auto &sampler = **animation.try_value();
    CHECK(sampler.sample(0, 0.5f, matrices).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 2.0f) < 0.001f);
    CHECK(std::abs(matrices[2].values[3][1] - 2.0f) < 0.001f);
    const auto identity = cue::math::float4x4::identity();
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            CHECK(std::abs(matrices[1].values[row][column] - identity.values[row][column]) < 0.001f);
        }
    }
    CHECK(sampler.sample(0, 0.0f, matrices).has_value());
    CHECK(std::abs(matrices[2].values[3][0]) < 0.001f);
    CHECK(!sampler.sample(1, 0.5f, matrices).has_value());

    // 別 Clip の Local TRS を半分ずつ混ぜ、子の元の長さを保ったまま親へ追従する
    cue::AnimationClipDesc far{"Far", 1.0f, std::vector<cue::AnimationTrackDesc>(joints.size())};
    far.tracks[0].translations = {{0.0f, {8.0f, 0.0f, 0.0f}}};
    const std::array clips{clip, far};
    auto blended = cue::SkeletalAnimation::create(joints, clips);
    CHECK(blended.has_value());
    const cue::AnimationTransitionSample transition{0, 0.5f, 0.5f};
    CHECK((*blended.try_value())->sample(1, 0.0f, matrices, transition).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 5.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 2.0f) < 0.001f);
    joints[2].parent = 2;
    CHECK(!cue::SkeletalAnimation::create(joints, std::span{&clip, 1}).has_value());
    return 0;
}

/// @brief 明示された検証用 Content を通常の GLB Importer で取り込み、製品検証用の Scene を新規作成する
int prepare_import_fixture(const cue::Path &a_content, const cue::Path &a_glb, std::string_view a_cameraType)
{
    auto filesystem = cue::create_windows_file_system();
    CHECK(filesystem.has_value());
    auto &files = **filesystem.try_value();
    auto sceneFile = a_content.join("Scenes/BrainStem.cuescene");
    CHECK(sceneFile.has_value());
    auto exists = files.exists(*sceneFile.try_value());
    CHECK(exists.has_value() && !*exists.try_value());

    auto imported = cue::import_glb_model(files, a_content, a_glb, cue::create_windows_uuid);
    if (!imported.has_value())
    {
        std::fprintf(stderr, "%s\n", imported.try_error()->operation.c_str());
        return 1;
    }
    auto catalog = cue::AssetCatalog::load(files, a_content);
    CHECK(catalog.has_value());
    const auto models = catalog.try_value()->models();
    const auto model = std::ranges::find(models, imported.try_value()->meshId, &cue::ModelAsset::assetId);
    CHECK(model != models.end() && model->isSkinned);
    auto decoded = cue::read_model_asset(files, model->source);
    CHECK(decoded.has_value() && decoded.try_value()->mesh.skin());
    const auto &skin = *decoded.try_value()->mesh.skin();
    CHECK(skin.vertices.size() == decoded.try_value()->mesh.positions().size() && !skin.clips.empty());
    auto animation = cue::SkeletalAnimation::create(skin.joints, skin.clips);
    CHECK(animation.has_value());
    std::vector<cue::math::float4x4> first(skin.joints.size()), later(skin.joints.size());
    CHECK((*animation.try_value())->sample(0, 0.0f, first).has_value());
    CHECK((*animation.try_value())->sample(0, skin.clips.front().durationSeconds * 0.25f, later).has_value());
    CHECK(first != later);
    std::printf("Skin: %zu joints, %zu vertices, %zu clips, first clip %.3f s\n",
                skin.joints.size(), skin.vertices.size(), skin.clips.size(), skin.clips.front().durationSeconds);

    auto sceneId = cue::create_windows_uuid();
    auto actorId = cue::create_windows_uuid();
    auto cameraId = cue::create_windows_uuid();
    auto scriptId = cue::create_windows_uuid();
    auto lightId = cue::create_windows_uuid();
    CHECK(sceneId.has_value() && actorId.has_value() && cameraId.has_value() && scriptId.has_value() && lightId.has_value());
    cue::SceneObjectDescriptor actor;
    actor.objectId = actorId.take_value();
    actor.name = "BrainStem";
    actor.mesh = cue::SceneMeshDescriptor{imported.try_value()->meshId};
    cue::SceneObjectDescriptor camera;
    camera.objectId = cameraId.take_value();
    camera.name = "Validation Camera";
    camera.transform->position = {0.0f, 0.9f, 3.4f};
    camera.camera.emplace();
    camera.scripts.push_back({scriptId.take_value(), std::string(a_cameraType)});
    cue::SceneObjectDescriptor light;
    light.objectId = lightId.take_value();
    light.name = "Preview Light";
    light.directionalLight.emplace();
    cue::SceneDescriptor definition;
    definition.sceneId = sceneId.take_value();
    definition.name = "BrainStem";
    definition.objects = {std::move(camera), std::move(actor), std::move(light)};
    definition.ambientLight = cue::SceneAmbientLightDescriptor{{1.0f, 1.0f, 1.0f}, 0.45f};
    auto scene = cue::Scene::create(std::move(definition));
    CHECK(scene.has_value());
    auto serialized = scene.try_value()->serialize();
    CHECK(serialized.has_value());
    CHECK(files.write_all(*sceneFile.try_value(), std::as_bytes(std::span{*serialized.try_value()}), true).has_value());
    auto restored = cue::Scene::load(files, *sceneFile.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().objects[1].mesh &&
          restored.try_value()->descriptor().objects[1].mesh->assetId == imported.try_value()->meshId);
    std::printf("Scene: %s\n", sceneFile.try_value()->utf8().data());
    return 0;
}
} // namespace

/// @brief 単体検証に加えて、指定時だけ実 GLB の取り込みを実行する
int wmain(int a_count, wchar_t **a_arguments)
{
    if (a_count == 1)
    {
        return test_sampling();
    }
    CHECK(a_count == 4);
    auto content = cue::utf16_to_utf8(a_arguments[1]);
    auto glb = cue::utf16_to_utf8(a_arguments[2]);
    auto cameraType = cue::utf16_to_utf8(a_arguments[3]);
    CHECK(content.has_value() && glb.has_value() && cameraType.has_value());
    auto contentPath = cue::Path::create(*content.try_value());
    auto glbPath = cue::Path::create(*glb.try_value());
    CHECK(contentPath.has_value() && glbPath.has_value());
    return prepare_import_fixture(*contentPath.try_value(), *glbPath.try_value(), *cameraType.try_value());
}
