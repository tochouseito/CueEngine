#include <GameRuntime/SaveSlots.h>

#include <algorithm>
#include <new>
#include <string>
#include <utility>

#include <Project/InputSettings.h>

namespace cue
{
/// @brief Project 既定値を基準として上書きされた Action だけを移し、追加された Action は既定値を使う
Result<void> SaveSlots::input_profile(InputProfileOperation a_operation, std::uint32_t a_player,
                                      const InputActionMap &a_defaults, InputActionMap &a_current)
{
    try
    {
        // 任意のパスや進行用 Slot を指定できない。Play と製品の分離は SaveSlots の Root に従う
        auto path = m_root.join("Player" + std::to_string(a_player) + ".cueinput");
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        auto info = m_files.stat(*path.try_value());
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        if (*info.try_value() && (**info.try_value()).type != FileType::Regular)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "InputProfile.file_type"});
        }
        if (a_operation == InputProfileOperation::Save)
        {
            inputSettings overrides;
            for (const auto &[name, bindings] : a_current.bindings())
            {
                auto original = a_defaults.bindings().find(name);
                if (original == a_defaults.bindings().end() || bindings.size() != original->second.size())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "InputProfile.action"});
                }
                if (!std::ranges::equal(bindings, original->second, {}, &InputActionBinding::control,
                                        &InputActionBinding::control))
                {
                    overrides.push_back({name, bindings});
                }
            }
            return save_input_settings(m_files, *path.try_value(), overrides);
        }
        InputActionMap next = a_defaults;
        if (a_operation == InputProfileOperation::Load)
        {
            auto settings = load_input_settings(m_files, *path.try_value());
            if (!settings.has_value())
            {
                return Result<void>::failure(*settings.try_error());
            }
            for (const auto &action : *settings.try_value())
            {
                const auto original = a_defaults.bindings().find(action.name);
                if (original == a_defaults.bindings().end() || original->second.size() != action.bindings.size())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "InputProfile.changed_slots"});
                }
                // 軸や寄与は Project が所有。複数 Slot の交換も途中で重複と判定しないよう一括検証する
                auto bindings = original->second;
                for (std::size_t i = 0; i < bindings.size(); ++i)
                {
                    bindings[i].control = action.bindings[i].control;
                }
                auto applied = next.set_bindings(action.name, bindings);
                if (!applied.has_value())
                {
                    return applied;
                }
            }
        }
        else if (a_operation == InputProfileOperation::Reset)
        {
            if (*info.try_value())
            {
                auto removed = m_files.remove(*path.try_value());
                if (!removed.has_value())
                {
                    return Result<void>::failure(*removed.try_error());
                }
            }
        }
        else
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "InputProfile.operation"});
        }
        a_current = std::move(next);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "InputProfile.allocation"});
    }
}
} // namespace cue
