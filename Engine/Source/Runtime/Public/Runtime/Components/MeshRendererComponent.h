#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/BuiltinMesh.h>
#include <ECS/ECSManager.h>

namespace cue
{
struct TextureResource;

/// @brief Mesh ID と実行時の Base Color・Texture 上書きを所有する
/// Owner Thread で利用する。Project の ID 解決は描画側が行う
class MeshRendererComponent final : public ecs::IComponentTag
{
  public:
    /// @brief 組み込み Cube を参照する Component を作る
    MeshRendererComponent() = default;

    /// @brief Mesh 参照を所有する。Index を省くと Model 全体を選ぶ。失敗時は旧参照を保持する
    [[nodiscard]] Result<void> set_mesh_id(std::string_view a_assetId,
                                         std::optional<std::uint32_t> a_modelMeshIndex = {})
    {
        if (!is_valid_mesh_asset_id(a_assetId))
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.asset"});
        if (a_modelMeshIndex && a_assetId == k_cubeMeshId)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.model_mesh"});
        }
        try
        {
            std::string candidate(a_assetId);
            m_assetId = std::move(candidate);
            m_modelMeshIndex = a_modelMeshIndex;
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

    /// @brief Model 内の Mesh 番号を所有値で返す
    [[nodiscard]] std::optional<std::uint32_t> model_mesh_index() const noexcept
    {
        return m_modelMeshIndex;
    }

    /// @brief 描画に登録済みの Material を指定する。空なら Scene の Material 指定へ戻す
    /// 呼出側が ID の描画登録を確認する。検証・確保に失敗した場合は旧値を維持する
    [[nodiscard]] Result<void> set_material_override(std::string_view a_assetId)
    {
        if (!a_assetId.empty() && !is_valid_asset_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.material_id"});
        }
        try
        {
            std::string candidate(a_assetId);
            m_materialOverride = std::move(candidate);
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.allocation"});
        }
    }

    /// @brief 現在の実行時 Material 指定を Component の次の変更・削除まで借用する
    [[nodiscard]] std::string_view material_override() const noexcept
    {
        return m_materialOverride;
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

    /// @brief 線形 RGBA を実行時の Base Color に設定する。空なら Material の色へ戻す
    /// Owner Thread で呼び、範囲外または非有限の入力では旧値を保つ
    [[nodiscard]] Result<void> set_base_color(std::optional<std::array<float, 4>> a_color)
    {
        if (a_color && !std::ranges::all_of(*a_color, [](float a_value) { return 0.0f <= a_value && a_value <= 1.0f; }))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.base_color"});
        }
        m_color = a_color;
        return Result<void>::success();
    }

    /// @brief 描画 Snapshot へ Base Color の所有値を返す
    [[nodiscard]] std::optional<std::array<float, 4>> base_color() const noexcept
    {
        return m_color;
    }

  private:
    std::string m_assetId{k_cubeMeshId};
    std::string m_materialOverride;
    std::shared_ptr<const TextureResource> m_texture;
    std::optional<std::array<float, 4>> m_color;
    std::optional<std::uint32_t> m_modelMeshIndex;
};
} // namespace cue
