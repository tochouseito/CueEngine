#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include <Math/Scalar.h>
#include <Script/ModuleEntry.h>

namespace validation
{
/// @brief カメラ、セーブ、別スレッドの操作制限を CueRuntime の開始時に検査する
class CheckAuthoring : public cue::Behaviour
{
  public:
    void update() override = 0;

    /// @brief 読み込んだ値に応じて検証対象の位置を変える
    void check()
    {
        const auto camera = cue::script::require(find_by_name("Camera"));
        const auto projection = cue::script::require(camera.get_component<cue::ScriptCamera>());
        if (std::abs(projection.verticalFovRadians - cue::math::degrees_to_radians(50.0f)) > 0.00001f ||
            projection.nearClip != 0.25f || projection.farClip != 200.0f || !find_by_name("Boundary4097").has_value())
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Authoring.scene"};
        }
        cue::script::require(camera.set_main_camera());

        // 主 Thread が Callback を抜ける前でも、別 Thread に持ち出した参照ではセーブに触れない
        bool rejected = false;
        std::thread worker([object = game_object(), &rejected]
        {
            auto result = object.list_save_slots();
            rejected = !result.has_value() && result.try_error()->operation == "Script.saves.owner_thread";
        });
        worker.join();
        if (!rejected)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Authoring.thread"};
        }

        const std::vector payload{std::byte{0x41}, std::byte{0}, std::byte{0xff}};
        const auto previous = load_slot(7);
        if (previous && *previous != payload)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Authoring.previous_save"};
        }
        // 保存済みの空データ、未保存、バイナリ、番号順の一覧と重複削除を区別する
        save_slot(7, payload);
        save_slot(2, {});
        const auto empty = load_slot(2);
        if (!empty || !empty->empty() || load_slot(7) != payload ||
            list_save_slots() != std::vector<std::uint32_t>{2, 7} || !remove_slot(2) || remove_slot(2) || load_slot(2))
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Authoring.save_slots"};
        }
        if (previous && !remove_slot(7))
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Authoring.cleanup"};
        }
        transform.position.x = previous ? 0.5f : 0.25f;
    }
};
} // namespace validation
