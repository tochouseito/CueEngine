#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <Math/Matrix4x4.h>
#include <Math/Scalar.h>
#include <Math/Vector3.h>
#include <RenderData/GameUi.h>

namespace cue
{
struct TextureResource;

/// @brief 描画 Frame が所有する Camera の値。Aspect は描画先の寸法から決める
struct RenderCameraData final
{
    math::float4x4 view;
    float verticalFovRadians = math::degrees_to_radians(60.0f);
    float nearClip = 0.1f;
    float farClip = 1000.0f;
};

/// @brief Model 内で安定した Slot ID と、Object が選択した Material ID を所有する
struct RenderMaterialSlotOverride final
{
    std::string slotId;
    std::string materialAssetId;
};

/// @brief 行列、Mesh / Material ID、実行時の Base Color と CPU Texture を所有する
struct RenderObjectData final
{
    math::float4x4 world;
    std::string meshId;
    std::optional<std::string> materialId;
    std::shared_ptr<const TextureResource> textureOverride;
    std::optional<std::array<float, 4>> baseColorOverride;
    std::vector<RenderMaterialSlotOverride> materialSlotOverrides;
    // 未指定では Model 全体、指定時は Model 内の一つの Mesh を描画する
    std::optional<std::uint32_t> modelMeshIndex;
};

/// @brief Scene 全体に適用する線形 RGB と強度を所有する
struct RenderAmbientLight final
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 0.2f;
};

/// @brief World 空間の位置と有効半径、線形 RGB と強度を所有する
struct RenderPointLight final
{
    math::float3 position{};
    float range = 4.0f;
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
};

/// @brief 平行光の World 空間での光線方向と、線形 RGB・強度を所有する
struct RenderDirectionalLight final
{
    math::float3 direction{0.0f, 0.0f, -1.0f};
    float intensity = 1.0f;
    math::float3 color{1.0f, 1.0f, 1.0f};
    float padding = 0.0f;
};

static_assert(sizeof(RenderDirectionalLight) == 32 && offsetof(RenderDirectionalLight, intensity) == 12 &&
              offsetof(RenderDirectionalLight, color) == 16 && offsetof(RenderDirectionalLight, padding) == 28);

// 描画 Frame と Play IPC が同じ上限でライトを扱う
inline constexpr std::size_t k_maxRenderPointLights = 4096;
inline constexpr std::size_t k_maxRenderDirectionalLights = 16;

/// @brief World・Play IPC・Renderer の境界で同じ単位方向と光量の前提を適用する
[[nodiscard]] inline bool is_valid_render_directional_light(const RenderDirectionalLight &a_light) noexcept
{
    const auto &color = a_light.color;
    const auto directionLengthSquared = math::dot(a_light.direction, a_light.direction);
    return std::abs(directionLengthSquared - 1.0f) <= 1.0e-4f && color.x >= 0.0f && color.x <= 1.0f &&
           color.y >= 0.0f && color.y <= 1.0f && color.z >= 0.0f && color.z <= 1.0f &&
           std::isfinite(a_light.intensity) && a_light.intensity >= 0.0f;
}

/// @brief 更新側から描画側へ Move する所有値。Entity / Component / Window の Pointer は持たない
struct SceneRenderSnapshot final
{
    std::optional<RenderCameraData> camera;
    std::vector<RenderObjectData> objects;
    // Editor が要求した Frame だけ、objects と同じ順で Scene 内の永続 ID を保持する
    std::vector<std::string> objectIds;
    // Game View でのみ合成する Script の確定値
    std::vector<GameUiWidget> gameUi;
    // 複数の View が同じ線形色と World 空間のライトを参照する
    std::optional<RenderAmbientLight> ambientLight;
    std::vector<RenderPointLight> pointLights;
    std::vector<RenderDirectionalLight> directionalLights;
};

} // namespace cue
