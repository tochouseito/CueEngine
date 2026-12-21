#pragma once

#include <algorithm>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetIdentifiers.h>
#include <ECS/ECSManager.h>
#include <Foundation/Result.h>

namespace cue
{
/// @brief Model の Slot ID に対応する Object 固有の Material
struct MaterialSlotOverride final
{
    std::string slotId;
    std::string materialAssetId;
};

/// @brief Object と Material の永続参照を結ぶ。Owner Thread 上でのみ読み書きする
class MaterialComponent final : public ecs::IComponentTag
{
  public:
    bool isDecal = false;

    /// @brief Asset ID を新しい割り当てとして所有する。失敗時は既存値を保持する
    [[nodiscard]] Result<void> set_material_id(std::string_view a_assetId)
    {
        if (!is_valid_asset_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialComponent.asset"});
        }
        try
        {
            std::string candidate(a_assetId);
            m_assetId = std::move(candidate);
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MaterialComponent.allocation"});
        }
    }

    /// @brief 次の変更・移動・削除まで ID を借用する。未割り当ての初期値は空
    [[nodiscard]] std::string_view material_id() const noexcept
    {
        return m_assetId;
    }

    /// @brief Slot の永続参照を割り当てる。失敗時は登録済みの参照を保持する
    [[nodiscard]] Result<void> set_slot_override(std::string_view a_slotId, std::string_view a_assetId)
    {
        if (!is_valid_model_material_slot_id(a_slotId) || !is_valid_asset_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialComponent.slot_asset"});
        }
        try
        {
            const auto found = std::ranges::find(m_slotOverrides, a_slotId, &MaterialSlotOverride::slotId);
            if (found == m_slotOverrides.end())
            {
                if (m_slotOverrides.size() >= k_maxModelMaterialSlots)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialComponent.slot_limit"});
                }
                m_slotOverrides.push_back({std::string(a_slotId), std::string(a_assetId)});
            }
            else
            {
                found->materialAssetId = a_assetId;
            }
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MaterialComponent.slot_allocation"});
        }
    }

    /// @brief 次の変更・移動・削除まで Slot の参照を借用する
    [[nodiscard]] std::span<const MaterialSlotOverride> slot_overrides() const noexcept
    {
        return m_slotOverrides;
    }

  private:
    std::string m_assetId;
    std::vector<MaterialSlotOverride> m_slotOverrides;
};
} // namespace cue
