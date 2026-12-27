#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Animation/SkeletalAnimation.h>
#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/ModelAsset.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Foundation/Windows/Uuid.h>
#include <ModelImport/AnimationRetarget.h>
#include <ModelImport/GlbImporter.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Scene/Scene.h>

#include "../Support/TemporaryFiles.h"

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
    cue::AnimationClipDesc distant{"Far", 1.0f, std::vector<cue::AnimationTrackDesc>(joints.size())};
    distant.tracks[0].translations = {{0.0f, {8.0f, 0.0f, 0.0f}}};
    const std::array clips{clip, distant};
    auto blended = cue::SkeletalAnimation::create(joints, clips);
    CHECK(blended.has_value());
    const cue::AnimationTransitionSample transition{0, 0.5f, 0.5f};
    CHECK((*blended.try_value())->sample(1, 0.0f, matrices, transition).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 5.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 2.0f) < 0.001f);
    // 遷移中に別の Clip を指定しても、最初の姿勢は差し替え直前に等しい
    const std::array previous{cue::AnimationPoseStep{0, 0.5, true, 1.0f},
                              cue::AnimationPoseStep{1, 0.0, true, 0.5f}};
    for (const float weight : {0.0f, 0.5f, 1.0f})
    {
        const cue::AnimationTransitionSample interrupted{1, 0.0f, weight, previous};
        CHECK((*blended.try_value())->sample(0, 0.0f, matrices, interrupted).has_value());
        CHECK(std::abs(matrices[2].values[3][0] - 5.0f * (1.0f - weight)) < 0.001f);
    }

    // 元の Joint 順と深さ優先順が異なる骨格で、子だけに攻撃を重ねる
    auto attack = distant;
    attack.tracks[2].translations = {{0.0f, {0.0f, 6.0f, 0.0f}}};
    const std::array maskedClips{clip, attack};
    auto masked = cue::SkeletalAnimation::create(joints, maskedClips);
    CHECK(masked.has_value());
    auto &layered = **masked.try_value();
    std::array layers{cue::AnimationLayer{1, 0.0f, 1.0f, 0.5f, false, false, {0.0f, 0.0f, 1.0f}}};
    CHECK(layered.sample(0, 0.5f, matrices, {}, layers, 0.5).has_value());
    CHECK(std::abs(matrices[0].values[3][0] - 2.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 4.0f) < 0.001f);
    CHECK(layered.sample(0, 0.5f, matrices, {}, layers, 1.0).has_value());
    CHECK(std::abs(matrices[2].values[3][1] - 2.0f) < 0.001f);

    // 後段は基準との差分を加える。重みを戻しても前回の姿勢は残らない
    layers[0].isAdditive = true;
    layers[0].mask = {0.5f, 0.0f, 1.0f};
    CHECK(layered.sample(0, 0.5f, matrices, {}, layers, 0.5).has_value());
    CHECK(std::abs(matrices[0].values[3][0] - 4.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 4.0f) < 0.001f);
    layers[0].weight = 0.0f;
    CHECK(layered.sample(0, 0.5f, matrices, {}, layers, 0.5).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 2.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 2.0f) < 0.001f);
    // 1 秒と 2 秒の周期の中間を同じ位相で混ぜたまま、子の単発 Layer だけを加える
    auto run = clip;
    run.durationSeconds = 2.0f;
    run.tracks[0].translations = {{0.0f, {}}, {2.0f, {12.0f, 0.0f, 0.0f}}};
    const std::array movingClips{clip, run, attack};
    auto moving = cue::SkeletalAnimation::create(joints, movingClips);
    CHECK(moving.has_value());
    auto &walker = **moving.try_value();
    layers[0] = {2, 0.0f, 1.0f, 1.0f, false, false, {0.0f, 0.0f, 1.0f}};
    layers[0].isTriggered = true;
    cue::AnimationMotion motion{0, 1, 0.5f};
    CHECK(walker.sample(0, 0.5f, matrices, {}, layers, 0.5, motion).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 4.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 2.0f) < 0.001f);
    motion.actionLayer = 0;
    motion.actionSeconds = 0.5;
    CHECK(walker.sample(0, 0.5f, matrices, {}, layers, 0.5, motion).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 4.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 6.0f) < 0.001f);
    // 2D Blend Tree は異なる周期を位相同期し、マスクした単発 Layer は合成後の子にのみ適用する
    motion.runWeight = 0.0f;
    motion.blend = std::make_shared<const cue::AnimationBlendSamples>(cue::AnimationBlendSamples{{0, 0.25f}, {1, 0.75f}});
    CHECK(walker.sample(0, 0.5f, matrices, {}, layers, 0.5, motion).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 5.0f) < 0.001f &&
          std::abs(matrices[2].values[3][1] - 6.0f) < 0.001f);
    const std::array frozen{cue::AnimationPoseStep{0, 0.5, true, 1.0f, motion.blend}};
    CHECK(walker.sample(0, 0.0f, matrices, cue::AnimationTransitionSample{0, 0.0f, 0.5f, frozen}).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 2.5f) < 0.001f);
    motion.actionLayer.reset();
    motion.fromBlend = std::move(motion.blend);
    CHECK(walker.sample(0, 0.0f, matrices, transition, {}, 0.0, motion).has_value());
    CHECK(std::abs(matrices[2].values[3][0] - 2.5f) < 0.001f);
    motion.blend = std::make_shared<const cue::AnimationBlendSamples>(cue::AnimationBlendSamples{{0, 0.25f}});
    CHECK(!walker.sample(0, 0.5f, matrices, {}, {}, 0.0, motion).has_value());
    motion.blend = std::make_shared<const cue::AnimationBlendSamples>(cue::AnimationBlendSamples{{3, 1.0f}});
    CHECK(!walker.sample(0, 0.5f, matrices, {}, {}, 0.0, motion).has_value());
    layers[0].isTriggered = false;
    layers[0].clip = 1;
    layers[0].mask.pop_back();
    CHECK(!layered.sample(0, 0.5f, matrices, {}, layers, 0.5).has_value());

    joints[2].parent = 2;
    CHECK(!cue::SkeletalAnimation::create(joints, std::span{&clip, 1}).has_value());
    return 0;
}

/// @brief 1 Joint の三角形、3 種類の補間と任意の不正接線を含む独立した GLB を作る
std::vector<std::byte> make_curve_glb(bool a_invalidTangent)
{
    std::string json = R"({
"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],
"nodes":[{"mesh":0,"skin":0,"name":"Geometry"},{"name":"Bone"}],
"skins":[{"inverseBindMatrices":3,"joints":[1]}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0,"JOINTS_0":1,"WEIGHTS_0":2},"material":0,"mode":4}]}],
"materials":[{"name":"White"}],
"animations":[{"name":"Curve","samplers":[
{"input":4,"output":5,"interpolation":"CUBICSPLINE"},
{"input":4,"output":6,"interpolation":"STEP"},
{"input":4,"output":7,"interpolation":"LINEAR"}],
"channels":[{"sampler":0,"target":{"node":1,"path":"translation"}},
{"sampler":1,"target":{"node":1,"path":"scale"}},
{"sampler":2,"target":{"node":1,"path":"rotation"}}]}],
"buffers":[{"byteLength":296}],
"bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":12},
{"buffer":0,"byteOffset":48,"byteLength":48},{"buffer":0,"byteOffset":96,"byteLength":64},
{"buffer":0,"byteOffset":160,"byteLength":8},{"buffer":0,"byteOffset":168,"byteLength":72},
{"buffer":0,"byteOffset":240,"byteLength":24},{"buffer":0,"byteOffset":264,"byteLength":32}],
"accessors":[{"bufferView":0,"componentType":5126,"type":"VEC3","count":3,"min":[0,0,0],"max":[1,1,0]},
{"bufferView":1,"componentType":5121,"type":"VEC4","count":3},
{"bufferView":2,"componentType":5126,"type":"VEC4","count":3},
{"bufferView":3,"componentType":5126,"type":"MAT4","count":1},
{"bufferView":4,"componentType":5126,"type":"SCALAR","count":2,"min":[0],"max":[2]},
{"bufferView":5,"componentType":5126,"type":"VEC3","count":6},
{"bufferView":6,"componentType":5126,"type":"VEC3","count":2},
{"bufferView":7,"componentType":5126,"type":"VEC4","count":2}]})";
    json.resize((json.size() + 3) & ~std::size_t{3}, ' ');
    std::vector<std::byte> glb;
    const auto append = [&glb](std::uint32_t a_value)
    {
        for (std::uint32_t shift = 0; shift < 32; shift += 8)
        {
            glb.push_back(static_cast<std::byte>((a_value >> shift) & 255u));
        }
    };
    append(0x46546c67u);
    append(2);
    append(static_cast<std::uint32_t>(28 + json.size() + 296));
    append(static_cast<std::uint32_t>(json.size()));
    append(0x4e4f534au);
    const auto chars = std::as_bytes(std::span{json});
    glb.insert(glb.end(), chars.begin(), chars.end());
    append(296);
    append(0x004e4942u);
    const auto tangent = a_invalidTangent ? std::numeric_limits<float>::quiet_NaN() : 4.0f;
    // Joint 番号は 0 のため 3 頂点分を 3 個のゼロ値で埋める
    const std::array<float, 74> data{
        0,0,0, 1,0,0, 0,1,0, 0,0,0,
        1,0,0,0, 1,0,0,0, 1,0,0,0,
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1,
        0,2,
        0,0,0, 0,0,0, tangent,0,0, 0,0,0, 2,0,0, 0,0,0,
        1,1,1, 2,2,2,
        0,0,0,1, 0,0,0,1};
    for (const auto value : data)
    {
        append(std::bit_cast<std::uint32_t>(value));
    }
    return glb;
}

/// @brief 歩行の周回と壁への移動判定に使う差分を確認し、抽出後は頂点側から同じ移動を除く
int test_motion_and_feet()
{
    cue::SkinnedMeshData skin;
    skin.joints.resize(7);
    skin.joints[0].name = "Hips";
    skin.joints[0].restPose.position.y = 1.0f;
    for (std::size_t i = 1; i < 7; ++i)
    {
        auto &bone = skin.joints[i];
        bone.parent = i == 4 ? 0 : static_cast<std::int32_t>(i - 1);
        bone.name = "Bone" + std::to_string(i);
        if (i == 1 || i == 4)
        {
            bone.restPose.position.x = i == 1 ? -0.2f : 0.2f;
        }
        else
        {
            bone.restPose.position = {0.0f, -0.5f, i == 2 || i == 5 ? 0.1f : -0.1f};
        }
    }
    auto &walk = skin.clips.emplace_back("Walk", 1.0f, std::vector<cue::AnimationTrackDesc>(7));
    walk.tracks[0].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}, {1.0f, {2.0f, 1.0f, 0.0f}}};
    cue::AnimationPlaybackFrame frame;
    frame.motion.extractedRoot = 0;
    auto delta = cue::root_motion_delta(skin, frame, 0.75, 1.25);
    CHECK(delta.has_value() && std::abs(delta.try_value()->position.x - 1.0f) < 0.001f);
    frame.playback.isLooping = false;
    delta = cue::root_motion_delta(skin, frame, 0.75, 1.25);
    CHECK(delta.has_value() && std::abs(delta.try_value()->position.x - 0.5f) < 0.001f);
    CHECK(!cue::root_motion_delta(skin, frame, 0.75, 0.25).has_value());
    // 攻撃は違う基準位置から開始する。遷移時に原点差を加えたり、回転を二重加算しない
    auto attack = walk;
    attack.name = "Attack";
    attack.tracks[0].translations = {{0.0f, {8.0f, 1.0f, 0.0f}}, {1.0f, {9.0f, 1.0f, 0.0f}}};
    const auto turn = cue::math::rotation_axis_angle(cue::math::float3{0.0f, 1.0f, 0.0f},
                                                      cue::math::degrees_to_radians(90.0f));
    CHECK(turn.has_value());
    attack.tracks[0].rotations = {{0.0f, {}}, {1.0f, *turn.try_value()}};
    skin.clips.push_back(std::move(attack));
    auto fading = frame;
    fading.playback.clip = 1;
    fading.playback.fromClip = 0;
    fading.playback.transitionSeconds = 1.0f;
    auto blended = cue::root_motion_delta(skin, fading, 0.0, 1.0);
    CHECK(blended.has_value() && std::abs(blended.try_value()->position.x - 1.5f) < 0.001f);
    CHECK(std::abs(blended.try_value()->rotation.y - 0.38268343f) < 0.001f);
    auto tree = frame;
    tree.motion.blend = std::make_shared<const cue::AnimationBlendSamples>(cue::AnimationBlendSamples{{0, 0.5f}, {1, 0.5f}});
    auto combined = cue::root_motion_delta(skin, tree, 0.0, 1.0);
    CHECK(combined.has_value() && std::abs(combined.try_value()->position.x - 1.5f) < 0.001f);
    CHECK(std::abs(combined.try_value()->rotation.y - 0.38268343f) < 0.001f);
    auto animation = cue::SkeletalAnimation::create(skin.joints, skin.clips);
    CHECK(animation.has_value());
    auto &sampler = **animation.try_value();
    std::array<cue::math::float4x4, 7> pose;
    CHECK(sampler.sample(0, 0.5f, pose, {}, {}, 0.0, frame.motion).has_value());
    CHECK(std::abs(pose[0].values[3][0]) < 0.001f);
    const auto original = pose;

    // 両足の高低差に合わせて腰と膝を調整し、法線の傾きは足首側にだけ反映する
    auto feet = std::make_shared<cue::AnimationFeet>();
    (*feet)[0] = {3, {0.0f, 0.2f, 0.0f}, {0.6f, 0.8f, 0.0f}, 1.0f};
    (*feet)[1] = {6, {0.0f, -0.1f, 0.0f}, {0.0f, 1.0f, 0.0f}, 1.0f};
    frame.motion.feet = feet;
    CHECK(sampler.sample(0, 0.5f, pose, {}, {}, 0.0, frame.motion).has_value());
    CHECK(std::abs(pose[3].values[3][1] - 0.2f) < 0.002f && std::abs(pose[6].values[3][1] + 0.1f) < 0.002f);
    CHECK(std::abs(pose[3].values[1][0] - 0.6f) < 0.002f && std::abs(pose[0].values[3][1] - 0.9f) < 0.002f);
    (*feet)[0].weight = (*feet)[1].weight = 0.0f;
    CHECK(sampler.sample(0, 0.5f, pose, {}, {}, 0.0, frame.motion).has_value());
    CHECK(pose == original);
    (*feet)[0].weight = 1.0f;
    (*feet)[0].offset[1] = 8.0f;
    CHECK(sampler.sample(0, 0.5f, pose, {}, {}, 0.0, frame.motion).has_value());
    CHECK(std::isfinite(pose[3].values[3][1]) && pose[3].values[3][1] < 2.1f);

    // 体格の違う転送先の基準姿勢を残し、移動量だけを指定倍率で変換する
    auto target = skin;
    target.joints[0].restPose.position.y = 1.5f;
    cue::AnimationRetarget profile;
    profile.translationScale = 1.5f;
    profile.joints = {{"Hips", "Hips"}};
    auto retargeted = cue::retarget_animation(skin, target, profile);
    CHECK(retargeted.has_value() && retargeted.try_value()->size() == 4);
    const auto &keys = (*retargeted.try_value())[2].tracks[0].translations;
    CHECK(keys.back().value.x == 3.0f && keys.back().value.y == 1.5f);
    profile.joints.push_back({"Missing", "Bone1"});
    CHECK(!cue::retarget_animation(skin, target, profile).has_value());
    return 0;
}

/// @brief GLB 取り込み後の V6 と再 Cook 後でキー境界、接線および失敗時の旧データを検証する
int test_animation_curves()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto input = fixture.root.join("Curve.glb");
    const auto model = fixture.root.join("Curve.glb.cuemodel");
    CHECK(input.has_value() && model.has_value());
    CHECK(files.write_all(*input.try_value(), make_curve_glb(false)).has_value());
    auto imported = cue::import_glb_model(files, fixture.root, *input.try_value(), cue::create_windows_uuid);
    if (!imported.has_value())
    {
        std::fprintf(stderr, "%s\n", imported.try_error()->operation.c_str());
        return 1;
    }
    auto loaded = cue::read_model_asset(files, *model.try_value());
    CHECK(loaded.has_value() && cue::model_asset_format_version(loaded.try_value()->asset) == 6);
    // Cook が Geometry を展開せず取得した個数も、実際に読み込んだアニメーションと一致する
    const auto header = cue::read_model_asset_header(files, *model.try_value(), true);
    CHECK(header.has_value() && header.try_value()->clipCount == loaded.try_value()->mesh.skin()->clips.size());
    const auto bytes = cue::encode_model_asset(loaded.try_value()->asset, loaded.try_value()->mesh);
    CHECK(bytes.has_value());
    auto cooked = cue::decode_model_asset(*bytes.try_value());
    CHECK(cooked.has_value());
    for (const auto *modelData : {loaded.try_value(), cooked.try_value()})
    {
        const auto &skin = *modelData->mesh.skin();
        CHECK(skin.joints.size() == 2 && skin.clips.size() == 1);
        const auto &track = skin.clips[0].tracks[1];
        CHECK(track.translationCurve.interpolation == cue::AnimationInterpolation::CubicSpline &&
              track.translationCurve.tangents[0].outgoing.x == 4.0f &&
              track.scaleCurve.interpolation == cue::AnimationInterpolation::Step);
        auto animation = cue::SkeletalAnimation::create(skin.joints, skin.clips);
        CHECK(animation.has_value());
        std::array<cue::math::float4x4, 2> pose;
        auto &sampler = **animation.try_value();
        CHECK(sampler.sample(0, 1.0f, pose).has_value());
        CHECK(std::abs(pose[1].values[3][0] - 2.0f) < 0.001f);
        CHECK(sampler.sample(0, std::nextafter(2.0f, 0.0f), pose).has_value());
        CHECK(std::abs(pose[1].values[0][0] - 1.0f) < 0.001f);
        CHECK(sampler.sample(0, 2.0f, pose).has_value());
        CHECK(std::abs(pose[1].values[0][0] - 2.0f) < 0.001f);
    }
    // 転送結果を変換済み Model に焼き込み、元の GLB を再取り込みしても対応と倍率を復元する
    auto second = fixture.root.join("Second.glb");
    CHECK(second.has_value() && files.write_all(*second.try_value(), make_curve_glb(false)).has_value());
    auto target = cue::import_glb_model(files, fixture.root, *second.try_value(), cue::create_windows_uuid);
    CHECK(target.has_value());
    auto catalog = cue::AssetCatalog::load(files, fixture.root);
    CHECK(catalog.has_value());
    auto entry = catalog.try_value()->model(target.try_value()->meshId);
    CHECK(entry.has_value());
    const auto &targetAsset = **entry.try_value();
    cue::AnimationRetarget profile;
    profile.sourceModel = imported.try_value()->meshId;
    profile.translationScale = 1.5f;
    profile.joints = {{"Bone", "Bone"}};
    CHECK(cue::save_animation_retarget(files, *catalog.try_value(), targetAsset, profile).has_value());
    auto saved = cue::load_animation_retarget(files, targetAsset);
    CHECK(saved.has_value() && *saved.try_value() && (*saved.try_value())->translationScale == 1.5f);
    CHECK(cue::import_glb_model(files, fixture.root, *second.try_value(), cue::create_windows_uuid).has_value());
    auto rebuilt = cue::read_model_asset(files, targetAsset.source);
    CHECK(rebuilt.has_value() && rebuilt.try_value()->mesh.skin()->clips.size() == 2);
    const auto &result = rebuilt.try_value()->mesh.skin()->clips[1];
    CHECK(result.name == "Retarget/Curve" && result.tracks[1].translationCurve.tangents[0].outgoing.x == 6.0f);
    CHECK(files.write_all(*input.try_value(), make_curve_glb(true)).has_value());
    CHECK(!cue::import_glb_model(files, fixture.root, *input.try_value(), cue::create_windows_uuid).has_value());
    auto retained = cue::read_model_asset(files, *model.try_value());
    CHECK(retained.has_value());
    auto encoded = cue::encode_model_asset(retained.try_value()->asset, retained.try_value()->mesh);
    CHECK(encoded.has_value() && *encoded.try_value() == *bytes.try_value());
    return 0;
}

/// @brief 製品用 Pack から復元した全 Clip を編集用 Model と同じ時刻で比較する
int compare_pack(const cue::Path &a_content, const cue::Path &a_pack)
{
    auto filesystem = cue::create_windows_file_system();
    CHECK(filesystem.has_value());
    auto &files = **filesystem.try_value();
    auto catalog = cue::AssetCatalog::load(files, a_content);
    auto pack = cue::AssetPack::open(files, a_pack);
    CHECK(catalog.has_value() && pack.has_value());
    std::size_t checked = 0;
    for (const auto &model : catalog.try_value()->models())
    {
        if (!model.isSkinned)
        {
            continue;
        }
        auto source = cue::read_model_asset(files, model.source);
        auto product = pack.try_value()->read_model(model.assetId);
        CHECK(source.has_value() && source.try_value()->mesh.skin());
        CHECK(product.has_value() && product.try_value()->mesh.skin());
        const auto &original = *source.try_value()->mesh.skin();
        const auto &cooked = *product.try_value()->mesh.skin();
        CHECK(cooked.joints.size() == original.joints.size() && cooked.clips.size() == original.clips.size());
        auto first = cue::SkeletalAnimation::create(original.joints, original.clips);
        auto second = cue::SkeletalAnimation::create(cooked.joints, cooked.clips);
        CHECK(first.has_value() && second.has_value());
        std::vector<cue::math::float4x4> editorPose(original.joints.size()), productPose(cooked.joints.size());
        for (std::size_t clip = 0; clip < original.clips.size(); ++clip)
        {
            for (std::size_t index = 0; index <= 120; ++index)
            {
                const auto time = original.clips[clip].durationSeconds * static_cast<float>(index) / 120.0f;
                CHECK((*first.try_value())->sample(clip, time, editorPose).has_value());
                CHECK((*second.try_value())->sample(clip, time, productPose).has_value());
                CHECK(editorPose == productPose);
                checked += productPose.size();
            }
        }
    }
    CHECK(checked != 0);
    std::printf("Editor/AssetPack: %zu joint matrices matched\n", checked);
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
        if (const int result = test_sampling())
        {
            return result;
        }
        if (const int result = test_motion_and_feet())
        {
            return result;
        }
        return test_animation_curves();
    }
    CHECK(a_count == 4);
    auto content = cue::utf16_to_utf8(a_arguments[1]);
    auto glb = cue::utf16_to_utf8(a_arguments[2]);
    auto cameraType = cue::utf16_to_utf8(a_arguments[3]);
    CHECK(content.has_value() && glb.has_value() && cameraType.has_value());
    auto contentPath = cue::Path::create(*content.try_value());
    auto glbPath = cue::Path::create(*glb.try_value());
    CHECK(contentPath.has_value() && glbPath.has_value());
    if (*cameraType.try_value() == "--prepare-curves")
    {
        auto files = cue::create_windows_file_system();
        CHECK(files.has_value());
        const auto &glbFile = *glbPath.try_value();
        auto exists = (*files.try_value())->exists(glbFile);
        CHECK(exists.has_value() && !*exists.try_value());
        CHECK((*files.try_value())->write_all(glbFile, make_curve_glb(false), true).has_value());
        return prepare_import_fixture(*contentPath.try_value(), glbFile, "test.Camera");
    }
    if (*cameraType.try_value() == "--compare-pack")
    {
        return compare_pack(*contentPath.try_value(), *glbPath.try_value());
    }
    return prepare_import_fixture(*contentPath.try_value(), *glbPath.try_value(), *cameraType.try_value());
}
