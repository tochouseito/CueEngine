#include "ProductAssetFixture.h"

#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace
{
namespace fixture = cue::tests::product_assets;

/// @brief 外れる Scene 自身から未公開の要求を発行し、同じ更新でアンロードを予約する
class LeaveProductRoom final : public cue::Behaviour
{
  public:
    /// @brief 要求とアンロードを同じ Script の所属 Scene に紐付ける
    void update() override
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
} // namespace

CUE_DEFINE_SCRIPT(LeaveProductRoom,
                  cue::make_script_registration<LeaveProductRoom>({"test.LeaveProductRoom", "Leave Product Room",
                                                                    1, {}}))
