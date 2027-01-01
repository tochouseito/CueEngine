#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <Scene/Prefab.h>

namespace cue::prefab_edit
{
using objectIds = std::unordered_map<std::string, std::string>;
using generateId = std::function<Result<std::string>()>;

/// @brief 原本・配置の ID 空間を変換する。割り当て不能な ID は検証で拒否する
void map_references(SceneObjectDescriptor &a_object, const objectIds &a_ids);

/// @brief 参照先を失う Scene の公開を拒否する
[[nodiscard]] Result<void> check_references(const SceneDescriptor &a_scene,
                                            const std::unordered_set<std::string> &a_removed,
                                            const std::string &a_prefabId);

/// @brief Apply と原本更新で同じ三者比較を使う。失敗時は呼出側で候補を破棄する
/// 生成関数が空なら配置と原本から再現可能な ID を作る。呼出中だけ候補を占有する
[[nodiscard]] Result<void> propagate(SceneDescriptor &a_scene, const SceneDescriptor &a_source,
                                     const std::shared_ptr<const PrefabRevision> &a_revision,
                                     const generateId &a_generate, bool &a_changed);

/// @brief Inspector と更新処理で同じ粒度の項目を扱う。Controller は定義の内容で別途比較する
template <typename Visitor> void visit_components(const Visitor &a_visit)
{
    using mesh = SceneMeshDescriptor;
    using camera = SceneCameraDescriptor;
    using collider = SceneColliderDescriptor;
    using body = SceneRigidBodyDescriptor;
    using point = ScenePointLightDescriptor;
    using directional = SceneDirectionalLightDescriptor;
    using spot = SceneSpotLightDescriptor;
    using audio = SceneAudioSourceDescriptor;
    using ui = GameUiElement;
    using nav = NavigationSettings;
    a_visit("Camera", &SceneObjectDescriptor::camera,
            [](const auto &a_field)
            {
                a_field("verticalFovRadians", &camera::verticalFovRadians);
                a_field("nearClip", &camera::nearClip);
                a_field("farClip", &camera::farClip);
                a_field("rail", &camera::rail);
            });
    a_visit("Mesh", &SceneObjectDescriptor::mesh,
            [](const auto &a_field)
            {
                a_field("assetId", &mesh::assetId);
                a_field("modelMeshIndex", &mesh::modelMeshIndex);
                a_field("animation", &mesh::animation);
                a_field("locomotion", &mesh::locomotion);
                a_field("animationMarkers", &mesh::animationMarkers);
            });
    a_visit("Material", &SceneObjectDescriptor::material,
            [](const auto &a_field)
            {
                a_field("assetId", &SceneMaterialDescriptor::assetId);
                a_field("isDecal", &SceneMaterialDescriptor::isDecal);
            });
    a_visit("Collider", &SceneObjectDescriptor::collider,
            [](const auto &a_field)
            {
                a_field("shape", &collider::shape);
                a_field("halfExtents", &collider::halfExtents);
                a_field("offset", &collider::offset);
                a_field("radius", &collider::radius);
                a_field("halfHeight", &collider::halfHeight);
                a_field("isTrigger", &collider::isTrigger);
                a_field("layer", &collider::layer);
                a_field("continuousTrigger", &collider::continuousTrigger);
                a_field("triggerLayers", &collider::triggerLayers);
            });
    a_visit("RigidBody", &SceneObjectDescriptor::rigidBody,
            [](const auto &a_field)
            {
                a_field("mass", &body::mass);
                a_field("motion", &body::motion);
                a_field("useGravity", &body::useGravity);
            });
    a_visit("PointLight", &SceneObjectDescriptor::pointLight,
            [](const auto &a_field)
            {
                a_field("color", &point::color);
                a_field("intensity", &point::intensity);
                a_field("range", &point::range);
                a_field("castsShadow", &point::castsShadow);
            });
    a_visit("DirectionalLight", &SceneObjectDescriptor::directionalLight,
            [](const auto &a_field)
            {
                a_field("color", &directional::color);
                a_field("intensity", &directional::intensity);
                a_field("castsShadow", &directional::castsShadow);
            });
    a_visit("SpotLight", &SceneObjectDescriptor::spotLight,
            [](const auto &a_field)
            {
                a_field("color", &spot::color);
                a_field("intensity", &spot::intensity);
                a_field("range", &spot::range);
                a_field("innerAngleDegrees", &spot::innerAngleDegrees);
                a_field("outerAngleDegrees", &spot::outerAngleDegrees);
                a_field("castsShadow", &spot::castsShadow);
            });
    a_visit("AudioSource", &SceneObjectDescriptor::audioSource,
            [](const auto &a_field)
            {
                a_field("clipAssetId", &audio::clipAssetId);
                a_field("volume", &audio::volume);
                a_field("playOnStart", &audio::playOnStart);
                a_field("isLooping", &audio::isLooping);
                a_field("settings", &audio::settings);
            });
    a_visit("Effect", &SceneObjectDescriptor::effect,
            [](const auto &a_field)
            {
                a_field("effectAssetId", &SceneEffectDescriptor::effectAssetId);
                a_field("playOnStart", &SceneEffectDescriptor::playOnStart);
            });
    a_visit("Line", &SceneObjectDescriptor::line,
            [](const auto &a_field)
            {
                a_field("start", &RenderLine::start);
                a_field("end", &RenderLine::end);
                a_field("color", &RenderLine::color);
            });
    a_visit("GameUi", &SceneObjectDescriptor::gameUi,
            [](const auto &a_field)
            {
                a_field("kind", &ui::kind);
                a_field("childLayout", &ui::childLayout);
                a_field("anchor", &ui::anchor);
                a_field("offset", &ui::offset);
                a_field("size", &ui::size);
                a_field("spacing", &ui::spacing);
                a_field("initialValue", &ui::initialValue);
                a_field("text", &ui::text);
                a_field("textureAssetId", &ui::textureAssetId);
            });
    a_visit("Navigation", &SceneObjectDescriptor::navigation,
            [](const auto &a_field)
            {
                a_field("role", &nav::role);
                a_field("halfExtents", &nav::halfExtents);
                a_field("radius", &nav::radius);
                a_field("height", &nav::height);
                a_field("maxStep", &nav::maxStep);
                a_field("maxSlope", &nav::maxSlope);
                a_field("speed", &nav::speed);
                a_field("moveOnStart", &nav::moveOnStart);
                a_field("destination", &nav::destination);
                a_field("source", &nav::source);
                a_field("connectionGroup", &nav::connectionGroup);
                a_field("linkKind", &nav::linkKind);
                a_field("bidirectional", &nav::bidirectional);
                a_field("isEnabled", &nav::isEnabled);
            });
    a_visit("Spline", &SceneObjectDescriptor::spline,
            [](const auto &a_field)
            {
                a_field("points", &SceneSplineDescriptor::points);
                a_field("isClosed", &SceneSplineDescriptor::isClosed);
                a_field("motion", &SceneSplineDescriptor::motion);
            });
}
} // namespace cue::prefab_edit
