#pragma once

#include <optional>

#include <Platform/HardwareManager.h>
#include <RHI/RenderDevice.h>
#include <SceneRender/SceneRenderer.h>

namespace cue
{
/// @brief 同じ Device から Renderer と Host が同じ基準で任意機能を判定する
struct SceneDeviceFeatures final
{
    std::optional<bool> modern;
    std::optional<bool> mesh;
    std::optional<bool> ray;
    std::optional<bool> vrs;
    std::optional<bool> regional;

    /// @brief 照会できなかった能力は未確認のまま残し、任意機能の構築には使わない
    [[nodiscard]] static SceneDeviceFeatures detect(const RenderDeviceInfo &a_info) noexcept
    {
        SceneDeviceFeatures result;
        if (a_info.shaderModel)
        {
            const auto sm = *a_info.shaderModel;
            const auto atLeast = [sm](std::uint32_t a_minor)
            { return sm.major > 6 || (sm.major == 6 && sm.minor >= a_minor); };
            if (a_info.resourceBindingTier)
            {
                result.modern = atLeast(6) && *a_info.resourceBindingTier >= 3;
            }
            if (a_info.hasMeshShaders)
            {
                result.mesh = atLeast(5) && *a_info.hasMeshShaders;
            }
            if (a_info.hasInlineRayTracing)
            {
                result.ray = atLeast(5) && *a_info.hasInlineRayTracing;
            }
        }
        if (a_info.shadingRateTier)
        {
            result.vrs = *a_info.shadingRateTier >= 1;
            result.regional = *a_info.shadingRateTier >= 2 && a_info.shadingRateTileSize.value_or(0) != 0;
        }
        return result;
    }
};

/// @brief View の要求値と構築済み Graph の機能。製品や単独 Play は選択した Graph だけを使う
struct SceneHardwareRequest final
{
    bool allowsAdvancedPaths = false;
    bool hasModern = false;
    bool hasMeshShader = false;
    bool hasRayTracing = false;
    bool isWireframe = false;
    bool hasMaskedDraws = false;
    SceneLightingMode lighting = SceneLightingMode::Forward;
    SceneMeshMode mesh = SceneMeshMode::Classic;
    SceneGeometryMode geometry = SceneGeometryMode::VertexShader;
    SceneShadingRateSettings shadingRate;
    SceneRayLighting rayLighting;
};

/// @brief Host の状態に表示経路の制限を重ねる。要求元の選択は変更しない
[[nodiscard]] inline HardwareSnapshot resolve_scene_hardware(const HardwareSnapshot &a_base,
                                                             const SceneHardwareRequest &a_request) noexcept
{
    using F = HardwareFeature;
    using R = HardwareReason;
    HardwareManager manager(a_base);
    const auto resolve = [&](F a_feature, bool a_requested, bool a_built, bool a_compatible)
    {
        const auto support = a_base.status(a_feature);
        if (support.reason == R::Unknown)
        {
            manager.resolve(a_feature, std::nullopt, a_requested);
            return;
        }
        const auto reason = !support.isSupported ? R::Unsupported :
                            support.reason == R::InitializationFailed ? R::InitializationFailed :
                            !a_request.allowsAdvancedPaths ? R::Policy :
                            !a_built ? R::InitializationFailed :
                            !a_compatible ? R::Incompatible : R::None;
        manager.resolve(a_feature, support.isSupported, a_requested, reason);
    };
    const bool deferred = a_request.lighting == SceneLightingMode::Deferred;
    resolve(F::Modern, a_request.mesh == SceneMeshMode::Modern, a_request.hasModern,
            deferred && !a_request.hasMaskedDraws);
    resolve(F::MeshShader, a_request.geometry == SceneGeometryMode::MeshShader, a_request.hasMeshShader,
            !deferred && !a_request.isWireframe);
    const bool mesh = manager.snapshot().status(F::MeshShader).isEnabled;
    const auto &ray = a_request.rayLighting;
    // Mesh Shader では従来の影を維持し、反射と参照パストレースは独立に扱う
    const bool wantsShading = ray.shadows || ray.occlusion || ray.diffuseGi;
    resolve(F::RayShading, wantsShading, a_request.hasRayTracing, !mesh && !ray.pathTracing && !a_request.isWireframe);
    const bool wantsRay = wantsShading || ray.reflections || ray.pathTracing;
    resolve(F::InlineRayTracing, wantsRay, a_request.hasRayTracing,
            !a_request.isWireframe && (!mesh || !wantsShading || ray.reflections || ray.pathTracing));

    // 領域指定が利用できない場合、画面全体に粗いレートを適用してしまわない
    const bool wantsVrs = a_request.shadingRate.rate != SceneShadingRate::Full;
    const bool regional = a_request.shadingRate.isRegional;
    const bool forward = !deferred && !a_request.isWireframe;
    resolve(F::RegionalShading, wantsVrs && regional, true, forward);
    resolve(F::VariableRateShading, wantsVrs, true,
            forward && (!regional || a_base.status(F::RegionalShading).isSupported));
    return manager.snapshot();
}

/// @brief Graph に渡すコピーだけを補正し、非対応の Pass や GPU 転送を要求しない
inline void apply_scene_hardware(SceneRenderViews &a_views, const HardwareSnapshot &a_hardware) noexcept
{
    using F = HardwareFeature;
    if (!a_hardware.status(F::Modern).isEnabled)
    {
        a_views.meshMode = SceneMeshMode::Classic;
    }
    if (!a_hardware.status(F::MeshShader).isEnabled)
    {
        a_views.geometryMode = SceneGeometryMode::VertexShader;
        a_views.gpuMeshletFrustumCulling = false;
        a_views.gpuMeshletConeCulling = false;
        a_views.gpuMeshletOcclusionCulling = false;
        a_views.gpuMeshletTriangleCulling = false;
    }
    if (!a_hardware.status(F::InlineRayTracing).isEnabled)
    {
        a_views.rayLighting = {};
    }
    else if (!a_hardware.status(F::RayShading).isEnabled)
    {
        a_views.rayLighting.shadows = false;
        a_views.rayLighting.occlusion = false;
        a_views.rayLighting.diffuseGi = false;
        a_views.rayLighting.showProbes = false;
    }
    if (!a_hardware.status(F::VariableRateShading).isEnabled)
    {
        a_views.shadingRate = {};
    }
}
} // namespace cue
