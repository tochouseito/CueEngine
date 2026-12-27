#pragma once

#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <Script/Module.h>

namespace cue::detail
{
/// @brief メンバー型から既定値の型を決め、指定された ID で保存する
template <std::derived_from<Behaviour> T, typename V>
void register_script_property(ScriptRegistration &a_registration, std::string a_id, V T::*a_member,
                              std::type_identity_t<V> a_default, std::string a_label = {})
{
    auto label = script_property_label(a_id, std::move(a_label));
    append_script_property(a_registration,
                           bind_script_property(std::move(a_id), std::move(label), a_member, std::move(a_default)));
}

/// @brief 範囲と既定値を登録時に検証し、以降の書込みも同じ範囲で検証する
template <std::derived_from<Behaviour> T, typename V>
    requires(ScriptScalar<V> && !std::same_as<V, bool>)
void register_script_property(ScriptRegistration &a_registration, std::string a_id, V T::*a_member,
                              std::type_identity_t<V> a_default, std::string a_label, ScriptPropertyRange a_range)
{
    if (!std::isfinite(a_range.minimum) || !std::isfinite(a_range.maximum) ||
        !a_range.contains(static_cast<double>(a_default)))
    {
        throw Error{ErrorCategory::InvalidArgument, "Script.property_range"};
    }
    auto label = script_property_label(a_id, std::move(a_label));
    append_script_property(a_registration, bind_scalar_script_property(
                                               std::move(a_id), std::move(label), a_member, a_default,
                                               [](double) { return true; }, {}, a_range));
}

/// @brief 固定長配列を安定した要素 ID に展開し、通常の数値と同じ検証・保存経路を使う
template <std::derived_from<Behaviour> T, ScriptScalar V, std::size_t N>
void register_script_array(ScriptRegistration &a_registration, const std::string &a_id,
                           std::array<V, N> T::*a_member, const std::array<V, N> &a_defaults,
                           const std::string &a_label, ScriptPropertyRange a_range,
                           const ScriptPropertyPresentation &a_info, bool a_readOnly)
{
    static_assert(N > 0 && N <= k_maxScriptProperties);
    for (std::uint32_t i = 0; i < N; ++i)
    {
        const auto index = std::to_string(i);
        ScriptPropertyDescriptor field{a_id + "_" + index, a_label + "[" + index + "]"};
        set_scalar_metadata(field, a_defaults[i], a_range);
        field.access.isEditable = !a_readOnly;
        field.presentation = a_info;
        field.presentation.elementIndex = i;
        field.presentation.elementCount = static_cast<std::uint32_t>(N);
        if (!field.presentation.previousId.empty())
            field.presentation.previousId += "_" + index;
        const auto range = field.range;
        append_script_property<T>(a_registration, {std::move(field), [a_member, i, range](
            Behaviour &a_instance, const ScriptPropertyValue &a_value)
        {
            auto &element = (static_cast<T &>(a_instance).*a_member)[i];
            if constexpr (std::same_as<V, bool>)
            {
                element = a_value.boolean;
            }
            else
            {
                if (!range.contains(a_value.number))
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.property_number_range"});
                element = static_cast<V>(a_value.number);
            }
            return Result<void>::success();
        }, [a_member, i](const Behaviour &a_instance, ScriptPropertyValue &a_value)
        {
            const auto value = (static_cast<const T &>(a_instance).*a_member)[i];
            if constexpr (std::same_as<V, bool>)
                a_value.boolean = value;
            else
                a_value.number = static_cast<double>(value);
        }});
    }
}

/// @brief Enum の選択肢を保存 ID と対応付け、C++ の列挙値だけをメンバーへ書き込む
template <std::derived_from<Behaviour> T, typename E>
    requires std::is_enum_v<E>
void register_script_enum(ScriptRegistration &a_registration, std::string a_id, E T::*a_member,
                          std::type_identity_t<E> a_default, std::initializer_list<ScriptEnumOption<E>> a_options,
                          std::string a_label = {})
{
    auto label = script_property_label(a_id, std::move(a_label));
    append_script_property(a_registration,
                           bind_script_enum(std::move(a_id), std::move(label), a_member, a_default, a_options));
}
} // namespace cue::detail

/// @brief Class で宣言した static registration() を定義し、終了まで Property を追加する
/// 名前空間から利用する。Module が登録を作成する Owner Thread 上で一度評価する
#define CUE_BEGIN_SCRIPT_PROPERTIES(a_type, a_id, a_label, a_version)                                                   \
    ::cue::ScriptRegistration a_type::registration()                                                                   \
    {                                                                                                                  \
        using cueScriptType = a_type;                                                                                  \
        auto cueRegistration = ::cue::make_script_registration<cueScriptType>({a_id, a_label, a_version, {}});

/// @brief 保存 ID、メンバー、既定値、任意の表示名と数値範囲を一つの Property として登録する
#define CUE_PROPERTY(a_id, a_member, ...)                                                                              \
    ::cue::detail::register_script_property(cueRegistration, a_id, &cueScriptType::a_member, __VA_ARGS__)

/// @brief 保存 ID、メンバー、既定値、列挙の選択肢一覧と任意の表示名を登録する
#define CUE_ENUM_PROPERTY(a_id, a_member, ...)                                                                         \
    ::cue::detail::register_script_enum(cueRegistration, a_id, &cueScriptType::a_member, __VA_ARGS__)

/// @brief 構築した登録を Module に渡す。途中で失敗した登録は公開されない
#define CUE_END_SCRIPT_PROPERTIES()                                                                                   \
        return cueRegistration;                                                                                       \
    }

/// @brief 自動生成される Module 入口から参照する一つの型登録を定義する。各 Script の Global Scope で使う
/// a_name は Project 内で一意な単一識別子。登録式は Module 生成時に評価し、C++ 所有値を DLL 外へ出さない
#define CUE_DEFINE_SCRIPT(a_name, ...)                                                                                 \
    ::cue::ScriptRegistration CueScriptRegister_##a_name()                                                             \
    {                                                                                                                  \
        return __VA_ARGS__;                                                                                            \
    }

/// @brief 型登録の列挙から共通の C ABI 入口を生成する。Global Scope の一つの cpp で一度だけ使う
/// 引数は ScriptRegistration の式。最初の呼出中に評価し、成功した Module を Unload まで所有する
/// Session の Owner Thread で呼び、Unload 前に全 Instance を破棄する。登録の例外は Status へ変換する
/// 登録の Result 失敗は保持する。登録式が例外を投げた場合は次の呼出で初期化を再試行する
#define CUE_DEFINE_SCRIPT_MODULE(...)                                                                                  \
    extern "C" CUE_SCRIPT_EXPORT CueScriptStatus CUE_SCRIPT_CALL CueScriptGetModule(                                   \
        ::std::uint32_t a_version, CueScriptModuleApi *a_api) noexcept                                                 \
    {                                                                                                                  \
        try                                                                                                            \
        {                                                                                                              \
            if (!a_api)                                                                                                \
                return ::cue::script_status({::cue::ErrorCategory::InvalidArgument, "ScriptModule.api_null"});         \
            static auto module = ::cue::ScriptModule::create(::std::vector<::cue::ScriptRegistration>{__VA_ARGS__});   \
            if (!module.has_value())                                                                                   \
                return ::cue::script_status(*module.try_error());                                                      \
            return (*module.try_value())->get_api(a_version, *a_api);                                                  \
        }                                                                                                              \
        catch (const ::cue::Error &error)                                                                               \
        {                                                                                                              \
            return ::cue::script_status(error);                                                                         \
        }                                                                                                              \
        catch (...)                                                                                                    \
        {                                                                                                              \
            return ::cue::script_exception_status();                                                                   \
        }                                                                                                              \
    }
