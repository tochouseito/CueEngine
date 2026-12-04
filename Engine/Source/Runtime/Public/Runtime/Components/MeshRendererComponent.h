#pragma once

#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/BuiltinMesh.h>
#include <ECS/ECSManager.h>

namespace cue
{
struct TextureResource;

/// @brief Mesh ID と実行時に指定した CPU Texture を所有する
/// Owner Thread で利用する。Project の ID 解決は描画側が行う
class MeshRendererComponent final : public ecs::IComponentTag
{
  public:
    /// @brief 組み込み Cube を参照する Component を作る
    MeshRendererComponent() = default;

    /// @brief 対応する ID を検証して所有する。失敗時は旧参照を保持する
    [[nodiscard]] Result<void> set_mesh_id(std::string_view a_assetId)
    {
        if (!is_valid_mesh_asset_id(a_assetId))
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.asset"});
        try
        {
            std::string candidate(a_assetId);
            m_assetId = std::move(candidate);
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.allocation"});
        }
    }

    /// @brief 所有 ID を Component の次の変更・移動・削除まで借用する
    [[nodiscard]] std::string_view mesh_id() const noexcept
    {
        return m_assetId;
    }

    /// @brief Asset 要求とは独立して Texture を保持する。空なら Material の設定に戻す
    void set_base_color_texture(std::shared_ptr<const TextureResource> a_texture) noexcept
    {
        m_texture = std::move(a_texture);
    }

    /// @brief 描画 Snapshot が Component の更新後も使える所有参照を返す
    [[nodiscard]] std::shared_ptr<const TextureResource> base_color_texture() const noexcept
    {
        return m_texture;
    }

  private:
    std::string m_assetId{k_cubeMeshId};
    std::shared_ptr<const TextureResource> m_texture;
};
} // namespace cue
