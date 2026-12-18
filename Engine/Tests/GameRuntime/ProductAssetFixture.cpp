#include "ProductAssetFixture.h"

#include <cstdint>
#include <string>
#include <string_view>

#include <Script/ModuleEntry.h>
#include <Script/Require.h>

namespace
{
namespace fixture = cue::tests::product_assets;

constexpr std::string_view k_roomId = "cd389aa1-7d21-459a-a692-c638ae7f0003";
constexpr std::string_view k_nextModelId = "cd389aa1-7d21-459a-a692-c638ae7f0017";

/// @brief 片方ずつ予算に収まる 2 Scene で先読み、予算超過、取消、再要求を確認する
class StreamProductRoom final : public cue::Behaviour
{
    enum class Phase
    {
        FirstRoom,
        Prefetch,
        BudgetRejection,
        UnloadFirst,
        NextRoom,
        Done
    };

  public:
    /// @brief Camera を選択し、同じ Pack から追加 Scene の読込を始める
    void start() override
    {
        game_object_ref().set_main_camera();
        m_first = cue::script::require(game_object().load_scene(k_roomId));
    }

    /// @brief Scene の公開と取消は別の更新境界で確認し、描画できる時間を設ける
    void update() override
    {
        using cue::script::require;
        const auto object = game_object();
        switch (m_phase)
        {
        case Phase::FirstRoom:
            if (require(object.scene_load_status(m_first)) == cue::ScriptAssetStatus::Ready)
            {
                m_prefetch = prefetch_asset_async(cue::ModelRef{std::string(k_nextModelId)});
                m_phase = Phase::Prefetch;
            }
            break;
        case Phase::Prefetch:
            if (m_prefetch.status() == cue::ScriptRequestStatus::Ready && ++m_visibleTicks == 12)
            {
                m_rejected = require(object.load_scene(fixture::k_nextRoomId));
                m_phase = Phase::BudgetRejection;
            }
            break;
        case Phase::BudgetRejection:
            if (require(object.scene_load_status(m_rejected)) == cue::ScriptAssetStatus::Failed)
            {
                const auto failed = object.loaded_scene(m_rejected);
                if (failed.has_value() || failed.try_error()->operation != "SceneRenderer.texture_budget")
                {
                    throw cue::Error{cue::ErrorCategory::InvalidState, "ProductAssets.expected_texture_budget"};
                }
                fixture::g_shouldLeaveRoom = true;
                m_phase = Phase::UnloadFirst;
            }
            break;
        case Phase::UnloadFirst:
            if (fixture::g_abandoned.value != 0 &&
                require(object.scene_load_status(m_first)) == cue::ScriptAssetStatus::Cancelled &&
                require(object.scene_load_status(fixture::g_abandoned)) == cue::ScriptAssetStatus::Cancelled)
            {
                m_retry = require(object.load_scene(fixture::k_nextRoomId));
                m_visibleTicks = 0;
                m_phase = Phase::NextRoom;
            }
            break;
        case Phase::NextRoom:
            if (require(object.scene_load_status(m_retry)) == cue::ScriptAssetStatus::Ready &&
                ++m_visibleTicks == 12)
            {
                const auto nextRoom = require(object.loaded_scene(m_retry));
                (void)require(object.find_by_name(nextRoom, "Next Triangle"));
                m_prefetch.cancel();
                require(object.unload_scene(nextRoom));
                m_phase = Phase::Done;
            }
            break;
        case Phase::Done:
            break;
        }
    }

  private:
    CueScriptSceneRequest m_first{};
    CueScriptSceneRequest m_rejected{};
    CueScriptSceneRequest m_retry{};
    cue::ScriptAssetPrefetch m_prefetch;
    std::uint32_t m_visibleTicks = 0;
    Phase m_phase = Phase::FirstRoom;
};
} // namespace

CUE_DEFINE_SCRIPT(StreamProductRoom,
                  cue::make_script_registration<StreamProductRoom>({"test.StreamProductRoom", "Stream Product Room",
                                                                     1, {}}))
