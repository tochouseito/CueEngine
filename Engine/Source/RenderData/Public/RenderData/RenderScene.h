#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <Math/Matrix4x4.h>
#include <Math/Scalar.h>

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

/// @brief 行列、Mesh / Material ID、実行時の Base Color と CPU Texture を所有する
struct RenderObjectData final
{
    math::float4x4 world;
    std::string meshId;
    std::optional<std::string> materialId;
    std::shared_ptr<const TextureResource> textureOverride;
    std::optional<std::array<float, 4>> baseColorOverride;
};

/// @brief 更新側から描画側へ Move する所有値。Entity / Component / Window の Pointer は持たない
struct SceneRenderSnapshot final
{
    std::optional<RenderCameraData> camera;
    std::vector<RenderObjectData> objects;
    // Editor が要求した Frame だけ、objects と同じ順で Scene 内の永続 ID を保持する
    std::vector<std::string> objectIds;
};

} // namespace cue
