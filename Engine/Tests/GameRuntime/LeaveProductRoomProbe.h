#pragma once

#include "ProductAssetFixture.h"

#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace validation
{
namespace fixture = cue::tests::product_assets;

/// @brief 外れる Scene 自身から未公開の要求を発行し、同じ更新でアンロードを予約する
class LeaveProductRoomProbe : public cue::Behaviour
{
  public:
    void update() override = 0;

    /// @brief 要求とアンロードを同じ Script の所属 Scene に紐付ける
    void observe()
    {
        if (!fixture::g_shouldLeaveRoom)
        {
            return;
        }
        using cue::script::require;
        const auto object = game_object();
        fixture::g_abandoned = require(object.load_scene(fixture::k_nextRoomId));
        require(object.unload_scene(require(object.scene_instance())));
        fixture::g_shouldLeaveRoom = false;
    }
};
} // namespace validation
