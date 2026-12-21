#include <SceneRender/SceneHardware.h>

/// @brief 実 GPU の機能に依存せず、非対応、初期化拒否、経路の変更と復帰を確認する
int main()
{
    using namespace cue;
    using F = HardwareFeature;
    using R = HardwareReason;
    RenderDeviceInfo info;
    if (SceneDeviceFeatures::detect(info).modern.has_value())
    {
        return 1;
    }
    info.resourceBindingTier = 2;
    info.shaderModel = GraphicsVersion{6, 4};
    info.hasMeshShaders = true;
    info.hasInlineRayTracing = true;
    info.shadingRateTier = 1;
    auto caps = SceneDeviceFeatures::detect(info);
    if (caps.modern != false || caps.mesh != false || caps.ray != false || caps.vrs != true || caps.regional != false)
    {
        return 2;
    }
    info.shaderModel = GraphicsVersion{6, 6};
    info.resourceBindingTier = 3;
    info.shadingRateTier = 2;
    info.shadingRateTileSize = 16;
    caps = SceneDeviceFeatures::detect(info);
    HardwareManager manager;
    manager.resolve(F::Modern, caps.modern, false);
    manager.resolve(F::MeshShader, caps.mesh, false);
    manager.resolve(F::InlineRayTracing, caps.ray, false);
    manager.resolve(F::RayShading, caps.ray, false);
    manager.resolve(F::VariableRateShading, caps.vrs, false);
    manager.resolve(F::RegionalShading, caps.regional, false);
    SceneHardwareRequest request;
    request.allowsAdvancedPaths = request.hasModern = request.hasMeshShader = request.hasRayTracing = true;
    request.mesh = SceneMeshMode::Modern;
    request.geometry = SceneGeometryMode::MeshShader;
    request.rayLighting.shadows = true;
    request.rayLighting.reflections = true;
    request.shadingRate.rate = SceneShadingRate::Quad;
    request.shadingRate.isRegional = true;
    const auto forward = resolve_scene_hardware(manager.snapshot(), request);
    if (!forward.status(F::MeshShader).isEnabled || forward.status(F::Modern).reason != R::Incompatible ||
        !forward.status(F::InlineRayTracing).isEnabled || forward.status(F::RayShading).isAvailable ||
        !forward.status(F::RegionalShading).isEnabled)
    {
        return 3;
    }
    SceneRenderViews views;
    views.meshMode = request.mesh;
    views.geometryMode = request.geometry;
    views.rayLighting = request.rayLighting;
    apply_scene_hardware(views, forward);
    if (views.meshMode != SceneMeshMode::Classic || views.rayLighting.shadows || !views.rayLighting.reflections)
    {
        return 4;
    }
    request.lighting = SceneLightingMode::Deferred;
    auto deferred = resolve_scene_hardware(manager.snapshot(), request);
    if (!deferred.status(F::Modern).isEnabled || !deferred.status(F::MeshShader).isRequested ||
        deferred.status(F::MeshShader).isEnabled || deferred.status(F::RegionalShading).isAvailable ||
        !deferred.status(F::RayShading).isEnabled)
    {
        return 5;
    }
    request.lighting = SceneLightingMode::Forward;
    if (resolve_scene_hardware(manager.snapshot(), request) != forward)
    {
        return 6;
    }
    request.isWireframe = true;
    if (resolve_scene_hardware(manager.snapshot(), request).status(F::MeshShader).isEnabled)
    {
        return 10;
    }
    request.isWireframe = false;
    request.lighting = SceneLightingMode::Deferred;
    request.hasMaskedDraws = true;
    const auto masked = resolve_scene_hardware(manager.snapshot(), request).status(F::Modern);
    if (!masked.isRequested || masked.isEnabled || masked.reason != R::Incompatible)
    {
        return 11;
    }
    request.hasMaskedDraws = false;
    request.lighting = SceneLightingMode::Forward;
    request.hasMeshShader = false;
    manager.resolve(F::RegionalShading, false, false);
    const auto rejected = resolve_scene_hardware(manager.snapshot(), request);
    apply_scene_hardware(views, rejected);
    if (rejected.status(F::MeshShader).reason != R::InitializationFailed ||
        views.geometryMode != SceneGeometryMode::VertexShader || rejected.status(F::VariableRateShading).isEnabled)
    {
        return 7;
    }
    // VRS を宣言する Device でも拡張 Command List がなければ全解像度のままにする
    request.shadingRate.isRegional = false;
    manager.resolve(F::VariableRateShading, true, false, R::InitializationFailed);
    const auto missingList = resolve_scene_hardware(manager.snapshot(), request).status(F::VariableRateShading);
    if (!missingList.isSupported || missingList.isEnabled || missingList.reason != R::InitializationFailed)
    {
        return 12;
    }
    request.allowsAdvancedPaths = false;
    if (resolve_scene_hardware(manager.snapshot(), request).status(F::MeshShader).reason != R::Policy)
    {
        return 8;
    }
    manager.update_audio(true);
    manager.update_audio(false);
    if (manager.snapshot().status(F::AudioOutput).reason != R::Disconnected ||
        manager.snapshot().status(F::AudioOutput).isEnabled || manager.snapshot().status(F::Count).isSupported)
    {
        return 9;
    }
    return 0;
}
