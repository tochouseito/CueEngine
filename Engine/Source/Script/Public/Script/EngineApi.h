#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Foundation/Utf8.h>
#include <Script/GameObject.h>
#include <Script/Require.h>

namespace cue::script
{
// 生成した Behaviour の Owner Thread / Callback 内でだけ利用する
// Engine API と Component の借用を保存せず、戻り値は世代付き Handle または所有値に限定する

/// @brief ManagedArray の各要素を借用中に読み出し、ABI 側へ所有権を渡さず多角形を提出する
template <typename Sequence>
void draw_polygon(const GameObject &a_object, Sequence &a_points, UIColor a_color, float a_thickness = 0,
                  std::uint32_t a_layer = 0)
{
    const auto count = a_points.count();
    if (count < 3 || count > CUE_SCRIPT_UI_MAX_POLYGON_POINTS)
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.draw_polygon.count"};
    }
    std::array<math::float2, CUE_SCRIPT_UI_MAX_POLYGON_POINTS> vertices;
    for (std::int32_t i = 0; i < count; ++i)
    {
        vertices[i] = a_points.at(i);
    }
    require(a_object.draw_polygon(std::span{vertices}.first(count), a_color, a_thickness, a_layer));
}

/// @brief Inspector の数値を整数に変換する前に範囲と有限性を検証する
[[nodiscard]] inline std::int32_t clamp_to_int(double a_value, std::int32_t a_minimum, std::int32_t a_maximum)
{
    if (!std::isfinite(a_value) || a_minimum > a_maximum)
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.integer_range"};
    }
    return static_cast<std::int32_t>(std::clamp<double>(a_value, a_minimum, a_maximum));
}

/// @brief 表示可能なバイト数に収まる一行を作る。省略時は UTF-8 の文字境界まで戻す
[[nodiscard]] inline std::string ui_line(std::string_view a_text, std::int32_t a_limit)
{
    if (a_limit < 3 || !is_valid_utf8_text(a_text))
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.ui_line"};
    }
    const auto limit = static_cast<std::size_t>(a_limit);
    const bool clipped = a_text.size() > limit;
    if (clipped)
    {
        auto end = limit - 3;
        while (end > 0 && (static_cast<unsigned char>(a_text[end]) & 0xc0u) == 0x80u)
        {
            --end;
        }
        a_text = a_text.substr(0, end);
    }
    std::string line(a_text);
    if (clipped)
    {
        line += "...";
    }
    std::replace(line.begin(), line.end(), '\r', ' ');
    std::replace(line.begin(), line.end(), '\n', ' ');
    return line;
}

/// @brief 名前の重複や ID の欠損を空の Handle として扱い、別 Scene へ検索を広げない
[[nodiscard]] inline CueScriptEntity found_entity(Result<GameObject> a_object)
{
    if (a_object.has_value())
    {
        return a_object.try_value()->handle();
    }
    if (a_object.try_error()->category == ErrorCategory::Fatal ||
        a_object.try_error()->category == ErrorCategory::PlatformFailure)
    {
        throw *a_object.try_error();
    }
    return {};
}

/// @brief Slot 再利用と World 切替を区別し、未解決の参照同士を同一 Object と見なさない
[[nodiscard]] inline bool same_object(CueScriptEntity a_left, CueScriptEntity a_right) noexcept
{
    return a_left.world && a_left.world == a_right.world && a_left.index == a_right.index &&
           a_left.generation == a_right.generation;
}

/// @brief 既に失効した参照と未装着を空にする。実体への Pointer は返さない
template <typename T>
[[nodiscard]] std::optional<T> try_component(const GameObject &a_self, CueScriptEntity a_target)
{
    auto object = a_self.resolve(a_target);
    if (!object.has_value())
    {
        return std::nullopt;
    }
    auto value = object.try_value()->get_component<T>();
    if (!value.has_value())
    {
        if (value.try_error()->category == ErrorCategory::Fatal ||
            value.try_error()->category == ErrorCategory::PlatformFailure)
        {
            throw *value.try_error();
        }
        return std::nullopt;
    }
    return value.take_value();
}

/// @brief 未取得の Component や物理 Hit の読み出しを Script の診断へ変換する
template <typename T> [[nodiscard]] T checked_value(std::optional<T> a_value)
{
    if (!a_value)
    {
        throw Error{ErrorCategory::InvalidState, "Script.empty_result"};
    }
    return std::move(*a_value);
}

/// @brief 設定対象以外の局所 Transform を維持する
inline void set_local_vector(const GameObject &a_target, math::float3 a_value, bool a_isScale)
{
    auto local = require(a_target.transform());
    (a_isScale ? local.scale : local.position) = a_value;
    require(a_target.set_transform(local));
}

/// @brief C# の RGB と追加の 1 成分を一度だけ評価し、4 成分として適用する
inline void set_material_xyzw(const GameObject &a_target, int a_slot, std::string_view a_name,
                              math::float3 a_xyz, float a_w)
{
    require(a_target.set_material_vector(a_slot, a_name, math::float4{a_xyz.x, a_xyz.y, a_xyz.z, a_w}));
}

/// @brief オブジェクト固有の Base Color を設定する
inline void set_color(const GameObject &a_target, math::float3 a_color, float a_alpha)
{
    require(a_target.set_base_color(std::array{a_color.x, a_color.y, a_color.z, a_alpha}));
}

/// @brief 検索時の所有配列から世代付き Handle を返す。利用時に再度生存を検証する
[[nodiscard]] inline CueScriptEntity object_at(const std::vector<CueScriptEntity> &a_objects, std::int32_t a_index)
{
    if (a_index < 0 || static_cast<std::size_t>(a_index) >= a_objects.size())
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.object_index"};
    }
    return a_objects[static_cast<std::size_t>(a_index)];
}

/// @brief Clip 番号の符号や上位ビットが失われる前に拒否する
inline void play_clip(const GameObject &a_self, std::int32_t a_clip, float a_start = 0.0f, float a_speed = 1.0f,
                      float a_transition = 0.0f, bool a_loop = true)
{
    if (a_clip < 0 || a_clip > (std::numeric_limits<std::uint16_t>::max)())
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.clip_index"};
    }
    require(a_self.play_animation(static_cast<std::uint16_t>(a_clip), {a_start, a_speed, a_transition, a_loop}));
}

/// @brief 型付き参照から Asset 種別を確定し、要求先を呼出元 Scene に限定する
template <ScriptAssetKind Kind>
[[nodiscard]] CueScriptAssetRequest request(const GameObject &a_self, const AssetRef<Kind> &a_asset, bool a_prefetch)
{
    return require(a_prefetch ? a_self.prefetch_asset(a_asset.id, Kind) : a_self.request_asset(a_asset.id, Kind));
}

/// @brief 列挙した時点の番号だけを取り出す。保存データは改めて開く
[[nodiscard]] inline std::uint32_t slot_at(const std::vector<std::uint32_t> &a_slots, std::int32_t a_index)
{
    if (a_index < 0 || static_cast<std::size_t>(a_index) >= a_slots.size())
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.save_index"};
    }
    return a_slots[static_cast<std::size_t>(a_index)];
}

/// @brief セーブの構築中も既定の 64 MiB を超えないようにする
inline void check_save_size(std::size_t a_size)
{
    if (a_size > 64u * 1024u * 1024u)
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.save_size"};
    }
}

/// @brief 一時的な所有値へ下位バイトから追加し、元のデータと実行環境のエンディアンに依存しない
template <typename T>
[[nodiscard]] std::vector<std::byte> append_number(std::vector<std::byte> a_data, T a_value)
{
    check_save_size(a_data.size() + 4);
    const auto bits = std::bit_cast<std::uint32_t>(a_value);
    for (unsigned shift = 0; shift < 32; shift += 8)
    {
        a_data.push_back(static_cast<std::byte>((bits >> shift) & 0xffu));
    }
    return a_data;
}

/// @brief セーブのバージョンやフラグなど、1 バイトに収まる値を追加する
[[nodiscard]] inline std::vector<std::byte> append_byte(std::vector<std::byte> a_data, std::int32_t a_value)
{
    if (a_value < 0 || a_value > 255)
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.save_byte"};
    }
    check_save_size(a_data.size() + 1);
    a_data.push_back(static_cast<std::byte>(a_value));
    return a_data;
}

/// @brief 壊れたデータを部分的に読まず、範囲外なら Script に診断を返す
template <typename T> [[nodiscard]] T read_number(std::span<const std::byte> a_data, std::int32_t a_offset)
{
    if (a_offset < 0 || static_cast<std::size_t>(a_offset) + 4 > a_data.size())
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.save_offset"};
    }
    std::uint32_t bits = 0;
    for (unsigned index = 0; index < 4; ++index)
    {
        bits |= std::to_integer<std::uint32_t>(a_data[static_cast<std::size_t>(a_offset) + index]) << (index * 8);
    }
    return std::bit_cast<T>(bits);
}

/// @brief 範囲確認後に符号なしの 1 バイトを C# の int として返す
[[nodiscard]] inline std::int32_t read_byte(std::span<const std::byte> a_data, std::int32_t a_offset)
{
    if (a_offset < 0 || static_cast<std::size_t>(a_offset) >= a_data.size())
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.save_offset"};
    }
    return std::to_integer<std::int32_t>(a_data[static_cast<std::size_t>(a_offset)]);
}

/// @brief スロットの公開と、電源断に備えた永続化の確認を区別する
struct SaveOutcome final
{
    bool isPublished = false;
    bool isDurabilityConfirmed = false;
};

/// @brief 公開済みのデータを再度保存せずに、同じ一度の操作から両方の結果を得る
[[nodiscard]] inline SaveOutcome save_bytes(const GameObject &a_self, std::uint32_t a_slot,
                                            std::span<const std::byte> a_bytes)
{
    auto saved = a_self.save_slot(a_slot, a_bytes);
    if (!saved.has_value())
    {
        if (saved.try_error()->category == ErrorCategory::Fatal)
        {
            throw *saved.try_error();
        }
        return {};
    }
    return {true, saved.try_value()->isDurabilityConfirmed};
}

/// @brief UTF-8 の文字列を終端 NUL を含めずに保存する
[[nodiscard]] inline SaveOutcome save_text(const GameObject &a_self, std::uint32_t a_slot, std::string_view a_text)
{
    if (!is_valid_utf8_text(a_text))
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.save_text"};
    }
    return save_bytes(a_self, a_slot, std::as_bytes(std::span(a_text.data(), a_text.size())));
}

/// @brief 未保存時は空文字を返す。別形式の不正な文字列を Script に渡さない
[[nodiscard]] inline std::string load_text(const GameObject &a_self, std::uint32_t a_slot)
{
    auto data = require(a_self.load_slot(a_slot));
    if (!data || data->empty())
    {
        return {};
    }
    std::string text(reinterpret_cast<const char *>(data->data()), data->size());
    if (!is_valid_utf8_text(text))
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.load_text"};
    }
    return text;
}

/// @brief Monitor / Mode と縦横比を保ち、VSync と Tearing の同時使用を避ける
inline void set_display(const GameObject &a_self, std::uint32_t a_width, std::uint32_t a_height,
                        std::uint32_t a_maxFps, bool a_vsync)
{
    auto settings = require(a_self.display_settings());
    settings.width = a_width;
    settings.height = a_height;
    settings.maxFps = a_maxFps;
    settings.isVSyncEnabled = a_vsync;
    settings.isTearingAllowed = settings.isTearingAllowed && !a_vsync;
    require(a_self.set_display_settings(settings));
}
} // namespace cue::script
