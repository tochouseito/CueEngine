#pragma once

#include <cstdint>
#include <string_view>

#if defined(CUE_PROFILE_ZONES)
#include <tracy/TracyC.h>
#endif

namespace cue
{
#if defined(CUE_PROFILE_ZONES)
/// @brief 動的な C# メソッド名と行番号を記録する。文字列は呼出中だけ借用し、DLL の破棄をまたがない
template <typename Zone> void profile_script_zone(Zone &a_zone, bool a_begin, std::string_view a_instance) noexcept
{
    if (a_begin)
    {
        a_zone.active = 0;
        if (!TracyCIsConnected || !a_zone.file.data || !a_zone.name.data || !a_zone.file.size || !a_zone.name.size ||
            a_zone.name.size + static_cast<std::uint64_t>(a_zone.file.size) > 30000)
        {
            return;
        }
        const auto source = ___tracy_alloc_srcloc_name(a_zone.line, a_zone.file.data, a_zone.file.size,
                                                        a_zone.name.data, a_zone.name.size, a_zone.name.data,
                                                        a_zone.name.size, 0);
        const auto context = ___tracy_emit_zone_begin_alloc(source, 1);
        if (!context.active)
        {
            return;
        }
        if (!a_instance.empty())
        {
            TracyCZoneText(context, a_instance.data(), a_instance.size());
        }
        a_zone.zoneId = context.id;
        a_zone.connection = context.connectionId;
        a_zone.active = 1;
    }
    else if (a_zone.active)
    {
        // 切断後は新しい接続へ以前の終了イベントを混在させない
        const TracyCZoneCtx context{a_zone.zoneId, 1, a_zone.connection};
        TracyCZoneValue(context, a_zone.value);
        TracyCZoneEnd(context);
        a_zone.active = 0;
    }
}
#endif
} // namespace cue
