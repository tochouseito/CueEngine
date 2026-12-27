#include <Scene/Scene.h>

#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

#include <Foundation/Uuid.h>
#include <Scene/TransformMetadata.h>

#include "SceneFixtures.h"

namespace
{
/// @brief 保存 Field の識別子・値の種別・既定値が定義から取得できることを確認する
int test_transform_metadata()
{
    using namespace cue;
    const auto &position = k_transformFields[0];
    const auto &rotation = k_transformFields[1];
    const auto &scale = k_transformFields[2];
    if (k_transformType.typeId != "cue.Transform" || k_transformType.schemaVersion != 1 ||
        position.property.id != "transform.position" || rotation.property.id != "transform.rotation" ||
        scale.property.id != "transform.scale" || position.property.kind != PropertyValueKind::Vector3 ||
        rotation.property.kind != PropertyValueKind::Quaternion || scale.property.kind != PropertyValueKind::Vector3 ||
        std::get<math::float3>(position.default_value()) != math::float3{} ||
        std::get<math::floatQuaternion>(rotation.default_value()) != math::floatQuaternion{} ||
        std::get<math::float3>(scale.default_value()) != math::float3{1, 1, 1})
    {
        return __LINE__;
    }
    math::floatTransform transform;
    if (rotation.write(transform, math::float3{1, 2, 3}) || transform.rotation != math::floatQuaternion{} ||
        !position.write(transform, math::float3{1, 2, 3}) ||
        position.read(transform) != transformFieldValue{math::float3{1, 2, 3}})
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 値の独立性、Serialize の完全復元、各 Component の任意性を確認する
int test_values()
{
    std::string text(cue::tests::k_sceneText);
    auto parsed = cue::Scene::parse(text);
    if (!parsed.has_value())
        return __LINE__;
    text.clear();
    const auto &descriptor = parsed.try_value()->descriptor();
    if (descriptor.objects.size() != 1 || descriptor.objects[0].objectId != cue::tests::k_cubeId ||
        descriptor.objects[0].transform->position != cue::math::float3{1, 2, 3})
        return __LINE__;
    auto serialized = parsed.try_value()->serialize();
    if (!serialized.has_value())
        return __LINE__;
    auto roundTrip = cue::Scene::parse(*serialized.try_value());
    if (!roundTrip.has_value() ||
        roundTrip.try_value()->descriptor().objects[0].transform->scale != cue::math::float3{2, 3, 4})
        return __LINE__;
    auto values = descriptor;
    values.objects[0].name = "回転 Cube=1 #表示";
    values.objects[0].transform->position = {1.2345678f, (std::numeric_limits<float>::min)(), -123456.75f};
    values.objects[0].isActive = false;
    auto owned = cue::Scene::create(values);
    if (!owned.has_value())
        return __LINE__;
    auto encoded = owned.try_value()->serialize();
    if (!encoded.has_value())
        return __LINE__;
    auto decoded = cue::Scene::parse(*encoded.try_value());
    if (!decoded.has_value() ||
        decoded.try_value()->descriptor().objects[0].transform->position != values.objects[0].transform->position ||
        decoded.try_value()->descriptor().objects[0].name != values.objects[0].name ||
        decoded.try_value()->descriptor().objects[0].isActive)
        return __LINE__;
    values.objects[0].transform.reset();
    auto plain = cue::Scene::create(values);
    if (!plain.has_value())
        return __LINE__;
    auto plainText = plain.try_value()->serialize();
    if (!plainText.has_value() || plainText.try_value()->find("transform.position=0,0,0") == std::string::npos ||
        plainText.try_value()->find("transform.rotation=0,0,0,1") == std::string::npos ||
        plainText.try_value()->find("transform.scale=1,1,1") == std::string::npos)
        return __LINE__;
    auto legacy = cue::Scene::parse(cue::tests::scene_replaced(
        "transform.position=1,2,3\ntransform.rotation=0,0,0,1\ntransform.scale=2,3,4\n", ""));
    if (!legacy.has_value() || !legacy.try_value()->descriptor().objects[0].transform ||
        legacy.try_value()->descriptor().objects[0].transform->position != cue::math::float3{})
    {
        return __LINE__;
    }
    values.objects.clear();
    return cue::Scene::create(std::move(values)).has_value() ? 0 : __LINE__;
}

/// @brief 物理設定の追加で保存形式を更新し、旧形式と破損値の誤読を防ぐ
int test_physics_values()
{
    using namespace cue;
    auto original = Scene::parse(tests::k_sceneText);
    if (!original.has_value() || original.try_value()->descriptor().objects.front().collider)
    {
        return __LINE__;
    }
    auto descriptor = original.try_value()->descriptor();
    auto &object = descriptor.objects.front();
    object.collider = SceneColliderDescriptor{SceneColliderShape::Capsule, {2.5f, 1.5f, 0.125f},
                                              {0.25f, 0.75f, -0.5f}, 0.625f, 0.75f, true};
    object.rigidBody = SceneRigidBodyDescriptor{SceneRigidBodyMotion::Kinematic, 2.5f, false};
    const auto created = Scene::create(descriptor);
    if (!created.has_value() || created.try_value()->descriptor().formatVersion != 6)
    {
        return __LINE__;
    }
    auto serialized = created.try_value()->serialize();
    if (!serialized.has_value() || !serialized.try_value()->starts_with("formatVersion=6\n"))
    {
        return __LINE__;
    }
    const auto roundTrip = Scene::parse(*serialized.try_value());
    if (!roundTrip.has_value() || roundTrip.try_value()->descriptor().objects.front().collider != object.collider ||
        roundTrip.try_value()->descriptor().objects.front().rigidBody != object.rigidBody)
    {
        return __LINE__;
    }
    const auto invalid = [&](std::string_view a_field, std::string_view a_replacement)
    {
        auto text = *serialized.try_value();
        text.replace(text.find(a_field), a_field.size(), a_replacement);
        return Scene::parse(text).has_value();
    };
    if (invalid("formatVersion=6", "formatVersion=5") || invalid("collider.isTrigger=true\n", "") ||
        invalid("collider.radius=0.625", "collider.radius=0") || invalid("rigidBody.mass=2.5", "rigidBody.mass=-1"))
    {
        return __LINE__;
    }
    object.collider.reset();
    return Scene::create(std::move(descriptor)).has_value() ? __LINE__ : 0;
}

/// @brief 親の非一様拡縮と子の回転を合成し、選択した形状に使う寸法だけに下限を適用する
int test_collider_dimensions()
{
    using namespace cue;
    SceneDescriptor scene;
    scene.sceneId = "10000000-0000-4000-8000-000000000001";
    scene.name = "Collider dimensions";
    scene.objects.resize(2);
    auto &child = scene.objects.front();
    auto &parent = scene.objects.back();
    child.objectId = "10000000-0000-4000-8000-000000000002";
    child.name = "Child";
    parent.objectId = "10000000-0000-4000-8000-000000000003";
    parent.name = "Parent";
    auto &shape = child.collider.emplace();
    const auto rejects = [&](std::string_view a_field)
    {
        const auto result = Scene::create(scene);
        return !result.has_value() && result.try_error()->operation.find(a_field) != std::string::npos &&
               result.try_error()->operation.find(child.objectId) != std::string::npos;
    };
    shape.shape = SceneColliderShape::Sphere;
    shape.radius = 0.00001f;
    if (!rejects("collider.radius"))
    {
        return __LINE__;
    }
    shape.radius = 0.0001f;
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    child.parentObjectId = parent.objectId;
    parent.transform->scale = {0.5f, 0.5f, 0.5f};
    if (!rejects("collider.radius"))
    {
        return __LINE__;
    }
    parent.transform->scale = {1, -16, 1};
    shape.radius = 0.00001f;
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Capsule;
    if (!rejects("collider.radius"))
    {
        return __LINE__;
    }
    shape.radius = 0.0001f;
    shape.halfHeight = 0.00001f;
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    parent.transform->scale = {1, 1, 16};
    if (!rejects("collider.halfHeight"))
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Box;
    shape.halfExtents.x = 0.00001f;
    parent.transform->scale = {1, 16, 1};
    if (!rejects("collider.halfExtents.x"))
    {
        return __LINE__;
    }
    child.transform->rotation = {0, 0, 0.70710678f, 0.70710678f};
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Box2D;
    shape.halfExtents.z = 0.00001f;
    if (!rejects("collider.halfExtents.z"))
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Mesh;
    child.mesh.emplace();
    return Scene::create(scene).has_value() ? 0 : __LINE__;
}

/// @brief 未対応形式・未知 Component・重複・非有限値を部分データとして公開しない
int test_invalid_data()
{
    using cue::tests::scene_replaced;
    for (const auto &text :
         {std::string{}, scene_replaced("formatVersion=1", "formatVersion=65535"),
          scene_replaced("formatVersion=1", "formatVersion=7") + "prefab.sourceId=bad\n",
          std::string(cue::tests::k_sceneText) + "parent=9a00d731-7759-424c-9ade-fd086d624551\n",
          scene_replaced("sceneId=8d94c2b1-9b6a-435c-ade7-c01f473c3951", "sceneId=bad"),
          scene_replaced("name=Cube", "name="), scene_replaced("active=true", "active=yes"),
          scene_replaced("transform.position=1,2,3", "transform.position=1,2"),
          scene_replaced("transform.position=1,2,3", "transform.position=1,2,3,4"),
          scene_replaced("transform.position=1,2,3", "transform.position=nan,2,3"),
          scene_replaced("transform.position=1,2,3", "transform.position=1e99,2,3"),
          scene_replaced("transform.position=1,2,3", "transform.position=,2,3"),
          scene_replaced("transform.position=1,2,3", "transform.position=1x,2,3"),
          scene_replaced("transform.rotation=0,0,0,1", "transform.rotation=0,0,0,0"),
          scene_replaced("transform.scale=2,3,4", ""), scene_replaced("transform.scale=2,3,4", "mesh.asset=Unknown"),
          std::string(cue::tests::k_sceneText) + "transform.position=4,5,6\n",
          std::string(cue::tests::k_sceneText) + "transform.worldMatrix=1\n",
          std::string(cue::tests::k_sceneText) + "transform.dirty=true\n",
          scene_replaced("[object ", "[unknown "), std::string(cue::tests::k_sceneText) + "name=Duplicate\n",
          std::string(cue::tests::k_sceneText) + "\n[object 9a00d731-7759-424c-9ade-fd086d624551]\nname=Duplicate\n",
          std::string(cue::tests::k_sceneText) + "#\xff\n",
          std::string(cue::tests::k_sceneText) + std::string("#bad\0comment", 12)})
    {
        if (cue::Scene::parse(text).has_value())
            return __LINE__;
    }
    auto valid = cue::Scene::parse(cue::tests::k_sceneText);
    if (!valid.has_value())
        return __LINE__;
    auto duplicate = valid.try_value()->descriptor();
    duplicate.objects.push_back(duplicate.objects.front());
    if (cue::Scene::create(std::move(duplicate)).has_value())
        return __LINE__;
    return 0;
}

/// @brief 固定枠より多い Object を Scene 本文の予算内で保存・復元できることを確認する
int test_large_scene()
{
    constexpr std::size_t k_objectCount = 4097;
    auto seed = cue::Scene::parse(cue::tests::k_sceneText);
    if (!seed.has_value())
    {
        return __LINE__;
    }
    auto descriptor = seed.try_value()->descriptor();
    auto object = descriptor.objects.front();
    descriptor.objects.clear();
    descriptor.objects.reserve(k_objectCount);
    for (std::size_t index = 0; index < k_objectCount; ++index)
    {
        const auto sequence = std::to_string(index);
        object.objectId = "10000000-0000-4000-8000-" + std::string(12 - sequence.size(), '0') + sequence;
        descriptor.objects.push_back(object);
    }
    auto scene = cue::Scene::create(std::move(descriptor));
    if (!scene.has_value())
    {
        return __LINE__;
    }
    auto text = scene.try_value()->serialize();
    if (!text.has_value())
    {
        return __LINE__;
    }
    auto restored = cue::Scene::parse(*text.try_value());
    return restored.has_value() && restored.try_value()->descriptor().objects.size() == k_objectCount
        ? 0 : __LINE__;
}

/// @brief BOM / CRLF・Comment と Byte 上限・UUID の正規表記を確認する
int test_text_boundaries()
{
    std::string crlf = "\xef\xbb\xbf# Comment\r\n";
    for (const char value : cue::tests::k_sceneText)
        crlf += value == '\n' ? "\r\n" : std::string(1, value);
    if (!cue::Scene::parse(crlf).has_value())
        return __LINE__;
    std::string limit(cue::tests::k_sceneText);
    limit += '#';
    limit.resize(cue::Scene::k_maxFileBytes, 'x');
    if (!cue::Scene::parse(limit).has_value())
        return __LINE__;
    limit += 'x';
    if (cue::Scene::parse(limit).has_value() || cue::is_valid_uuid_text("00000000-0000-0000-0000-000000000000") ||
        cue::is_valid_uuid_text("9A00d731-7759-424c-9ade-fd086d624551"))
        return __LINE__;
    return 0;
}
} // namespace

/// @brief Scene の形式・値・Serialize を Platform Backend なしで検証する
int main()
{
    for (const auto test : {test_transform_metadata, test_values, test_physics_values, test_collider_dimensions,
                            test_invalid_data, test_large_scene, test_text_boundaries})
    {
        const auto result = test();
        if (result)
        {
            std::fprintf(stderr, "Scene test failed at line %d\n", result);
            return 1;
        }
    }
    return 0;
}
