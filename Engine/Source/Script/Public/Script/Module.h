#pragma once

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

#include <Math/Vector2.h>
#include <Math/Vector3.h>
#include <Math/Vector4.h>
#include <Script/Behaviour.h>

namespace cue
{
using scriptPropertySetter = std::function<Result<void>(Behaviour &, const ScriptPropertyValue &)>;
using scriptPropertyGetter = std::function<void(const Behaviour &, ScriptPropertyValue &)>;

namespace detail
{
template <typename V>
concept ScriptScalar = std::same_as<V, bool> || std::same_as<V, float> || std::same_as<V, double> ||
                       std::same_as<V, std::int32_t> || std::same_as<V, std::uint32_t> ||
                       std::same_as<V, std::int64_t> || std::same_as<V, std::uint64_t>;

/// @brief 数値の宣言範囲、メンバー型、保存精度の全てを満たす範囲を公開する
template <ScriptScalar V>
void set_scalar_metadata(ScriptPropertyDescriptor &a_property, V a_default, ScriptPropertyRange a_range)
{
    if constexpr (std::same_as<V, bool>)
    {
        a_property.kind = ScriptPropertyKind::Boolean;
        a_property.defaultBoolean = a_default;
    }
    else
    {
        a_property.kind = ScriptPropertyKind::Number;
        a_property.defaultNumber = static_cast<double>(a_default);
        a_range.minimum = (std::max)(a_range.minimum, static_cast<double>((std::numeric_limits<V>::lowest)()));
        a_range.maximum = (std::min)(a_range.maximum, static_cast<double>((std::numeric_limits<V>::max)()));
        a_range.isInteger = std::integral<V>;
        if constexpr (std::integral<V>)
        {
            a_range.minimum = (std::max)(a_range.minimum, -ScriptPropertyRange::k_maxInteger);
            a_range.maximum = (std::min)(a_range.maximum, ScriptPropertyRange::k_maxInteger);
        }
        a_property.range = a_range;
    }
}
} // namespace detail

/// @brief 型情報と生成関数を同じ Module で所有する。Factory の例外は ABI Adapter が捕捉する
struct ScriptRegistration final
{
    ScriptTypeDescriptor descriptor;
    std::unique_ptr<Behaviour> (*create)() = nullptr;
    const std::type_info *type = nullptr;
    // 自動登録を使う型だけ、descriptor.properties と同じ順で Setter を所有する
    std::vector<scriptPropertySetter> setters;
    std::vector<scriptPropertyGetter> getters;
};

/// @brief 派生型の Factory を登録する。C++ の所有権を Module の外へ移さない
template <std::derived_from<Behaviour> T>
[[nodiscard]] ScriptRegistration make_script_registration(ScriptTypeDescriptor a_descriptor)
{
    return {std::move(a_descriptor),
            []() -> std::unique_ptr<Behaviour> { return std::make_unique<T>(); },
            &typeid(T),
            {}};
}

/// @brief C++ メンバーへの設定を、同じ型の登録時だけ使用できるように保持する
template <std::derived_from<Behaviour> T> struct ScriptPropertyBinding final
{
    ScriptPropertyDescriptor descriptor;
    scriptPropertySetter setter;
    scriptPropertyGetter getter;
};

namespace detail
{
/// @brief 明示の Inspector 表示名を優先し、省略時は保存 ID から表示名を組み立てる
[[nodiscard]] std::string script_property_label(std::string_view a_id, std::string a_label);

/// @brief Property の Metadata と Setter を同じ順序で登録へ移す
template <std::derived_from<Behaviour> T>
void append_script_property(ScriptRegistration &a_registration, ScriptPropertyBinding<T> a_binding)
{
    a_registration.descriptor.properties.push_back(std::move(a_binding.descriptor));
    a_registration.setters.push_back(std::move(a_binding.setter));
    a_registration.getters.push_back(std::move(a_binding.getter));
}

/// @brief 共通の値種別と参照先から Script ABI の識別子を決める。登録できない型はコンパイル時に拒否する
template <PropertyValueKind Kind, PropertyReferenceKind Reference = PropertyReferenceKind::None>
[[nodiscard]] consteval ScriptPropertyKind reflected_script_kind()
{
    constexpr auto kind = []
    {
        for (const auto &format : k_scriptPropertyFormats)
        {
            if (format.valueKind == Kind && format.reference == Reference)
            {
                return format.kind;
            }
        }
        return ScriptPropertyKind{};
    }();
    static_assert(script_property_format(kind).valueKind != PropertyValueKind::Invalid);
    return kind;
}

/// @brief Scalar を型変換し、検証を終えてから公開メンバーへ代入する
/// 数値の検証には保存形式の double を渡し、float への丸めで拒否条件が変わらないようにする
template <std::derived_from<Behaviour> T, typename V, typename Validate>
    requires ScriptScalar<V>
[[nodiscard]] ScriptPropertyBinding<T> bind_scalar_script_property(std::string a_id, std::string a_displayName,
                                                                   V T::*a_member, V a_default, Validate a_validate,
                                                                   ScriptPropertyAccess a_access,
                                                                   ScriptPropertyRange a_range = {})
{
    ScriptPropertyDescriptor descriptor{std::move(a_id), std::move(a_displayName)};
    descriptor.access = a_access;
    set_scalar_metadata(descriptor, a_default, a_range);
    a_range = descriptor.range;
    return {std::move(descriptor),
            [a_member, a_validate, a_range](Behaviour &a_instance, const ScriptPropertyValue &a_value)
            {
                const auto value = [&]()
                {
                    if constexpr (std::same_as<V, bool>)
                    {
                        return a_value.boolean;
                    }
                    else
                    {
                        return a_value.number;
                    }
                }();
                if constexpr (!std::same_as<V, bool>)
                {
                    if (!a_range.contains(value))
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.property_number_range"});
                    }
                }
                if (!a_member || !a_validate(value))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.property_value"});
                }
                static_cast<T &>(a_instance).*a_member = static_cast<V>(value);
                return Result<void>::success();
            },
            [a_member](const Behaviour &a_instance, ScriptPropertyValue &a_value)
            {
                const auto value = static_cast<const T &>(a_instance).*a_member;
                if constexpr (std::same_as<V, bool>)
                    a_value.boolean = value;
                else
                    a_value.number = static_cast<double>(value);
            }};
}
} // namespace detail

/// @brief C++ メンバーと公開項目を結び、任意の検証を終えてから代入する
template <std::derived_from<Behaviour> T, typename V>
    requires detail::ScriptScalar<V>
[[nodiscard]] ScriptPropertyBinding<T> bind_script_property(
    std::string a_id, std::string a_displayName, V T::*a_member, std::type_identity_t<V> a_default,
    std::type_identity_t<bool (*)(std::conditional_t<std::same_as<V, bool>, bool, double>)> a_validate = nullptr,
    ScriptPropertyAccess a_access = {})
{
    return detail::bind_scalar_script_property(std::move(a_id), std::move(a_displayName), a_member, a_default,
                                               [a_validate](auto a_value) { return !a_validate || a_validate(a_value); },
                                               a_access);
}

/// @brief 永続 ID を保存する参照と、値でコピーできる文字列・ベクトルをメンバーへ結び付ける
template <std::derived_from<Behaviour> T, typename V>
    requires(std::same_as<V, std::string> || std::same_as<V, math::float2> || std::same_as<V, math::float3> ||
             std::same_as<V, math::float4> || std::same_as<V, ScriptSceneRef> || std::same_as<V, ScriptPrefabRef> ||
             std::same_as<V, ScriptAssetRef> || std::same_as<V, ScriptObjectRef> ||
             requires { requires std::same_as<V, AssetRef<V::assetKind>>; })
[[nodiscard]] ScriptPropertyBinding<T> bind_script_property(
    std::string a_id, std::string a_displayName, V T::*a_member, std::type_identity_t<V> a_default,
    std::type_identity_t<bool (*)(const V &)> a_validate = nullptr, ScriptPropertyAccess a_access = {})
{
    ScriptPropertyDescriptor descriptor{std::move(a_id), std::move(a_displayName)};
    descriptor.access = a_access;
    if constexpr (std::same_as<V, std::string>)
    {
        descriptor.kind = detail::reflected_script_kind<PropertyValueKind::String>();
        descriptor.defaultText = std::move(a_default);
    }
    else if constexpr (std::same_as<V, math::float2>)
    {
        descriptor.kind = detail::reflected_script_kind<PropertyValueKind::Vector2>();
        descriptor.defaultVector = {a_default.x, a_default.y};
    }
    else if constexpr (std::same_as<V, math::float3>)
    {
        descriptor.kind = detail::reflected_script_kind<PropertyValueKind::Vector3>();
        descriptor.defaultVector = {a_default.x, a_default.y, a_default.z};
    }
    else if constexpr (std::same_as<V, math::float4>)
    {
        descriptor.kind = detail::reflected_script_kind<PropertyValueKind::Vector4>();
        descriptor.defaultVector = {a_default.x, a_default.y, a_default.z, a_default.w};
    }
    else
    {
        if constexpr (std::same_as<V, ScriptSceneRef>)
        {
            descriptor.kind =
                detail::reflected_script_kind<PropertyValueKind::Reference, PropertyReferenceKind::Scene>();
        }
        else if constexpr (std::same_as<V, ScriptPrefabRef>)
        {
            descriptor.kind =
                detail::reflected_script_kind<PropertyValueKind::Reference, PropertyReferenceKind::Prefab>();
        }
        else if constexpr (std::same_as<V, ScriptAssetRef>)
        {
            descriptor.kind =
                detail::reflected_script_kind<PropertyValueKind::Reference, PropertyReferenceKind::Asset>();
        }
        else if constexpr (requires { V::assetKind; })
        {
            descriptor.kind =
                detail::reflected_script_kind<PropertyValueKind::Reference, PropertyReferenceKind::Asset>();
            descriptor.assetKind = V::assetKind;
        }
        else
        {
            descriptor.kind =
                detail::reflected_script_kind<PropertyValueKind::Reference, PropertyReferenceKind::Object>();
        }
        descriptor.defaultText = std::move(a_default.id);
    }
    return {std::move(descriptor),
            [a_member, a_validate](Behaviour &a_instance, const ScriptPropertyValue &a_value)
            {
                auto value = [&]() -> V
                {
                    if constexpr (std::same_as<V, std::string>)
                    {
                        return a_value.text;
                    }
                    else if constexpr (std::same_as<V, math::float2>)
                    {
                        return {a_value.vector[0], a_value.vector[1]};
                    }
                    else if constexpr (std::same_as<V, math::float3>)
                    {
                        return {a_value.vector[0], a_value.vector[1], a_value.vector[2]};
                    }
                    else if constexpr (std::same_as<V, math::float4>)
                    {
                        return {a_value.vector[0], a_value.vector[1], a_value.vector[2], a_value.vector[3]};
                    }
                    else
                    {
                        return {a_value.text};
                    }
                }();
                if (!a_member || (a_validate && !a_validate(value)))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.property_value"});
                }
                static_cast<T &>(a_instance).*a_member = std::move(value);
                return Result<void>::success();
            },
            [a_member](const Behaviour &a_instance, ScriptPropertyValue &a_value)
            {
                const auto &value = static_cast<const T &>(a_instance).*a_member;
                if constexpr (std::same_as<V, std::string>)
                    a_value.text = value;
                else if constexpr (std::same_as<V, math::float2>)
                    a_value.vector = {value.x, value.y};
                else if constexpr (std::same_as<V, math::float3>)
                    a_value.vector = {value.x, value.y, value.z};
                else if constexpr (std::same_as<V, math::float4>)
                    a_value.vector = {value.x, value.y, value.z, value.w};
                else
                    a_value.text = value.id;
            }};
}

/// @brief 保存する選択肢 ID と C++ Enum 値の対応。Enum の数値を保存形式に露出しない
template <typename E>
    requires std::is_enum_v<E>
struct ScriptEnumOption final
{
    std::string id;
    std::string displayName;
    E value;
};

/// @brief 列挙型を Inspector の選択肢として登録する。既定値にも選択肢の宣言が必要
template <std::derived_from<Behaviour> T, typename E>
    requires std::is_enum_v<E>
[[nodiscard]] ScriptPropertyBinding<T> bind_script_enum(
    std::string a_id, std::string a_displayName, E T::*a_member, std::type_identity_t<E> a_default,
    std::initializer_list<ScriptEnumOption<E>> a_options, ScriptPropertyAccess a_access = {})
{
    ScriptPropertyDescriptor descriptor{std::move(a_id), std::move(a_displayName),
                                         detail::reflected_script_kind<PropertyValueKind::Enum>()};
    descriptor.access = a_access;
    std::vector<std::pair<std::string, E>> values;
    for (const auto &option : a_options)
    {
        if (option.value == a_default && descriptor.defaultText.empty())
        {
            descriptor.defaultText = option.id;
        }
        descriptor.options.push_back({option.id, option.displayName});
        values.emplace_back(option.id, option.value);
    }
    return {std::move(descriptor),
            [a_member, values](Behaviour &a_instance, const ScriptPropertyValue &a_value)
            {
                for (const auto &[id, value] : values)
                {
                    if (a_member && id == a_value.text)
                    {
                        static_cast<T &>(a_instance).*a_member = value;
                        return Result<void>::success();
                    }
                }
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.property_option"});
            },
            [a_member, values = std::move(values)](const Behaviour &a_instance, ScriptPropertyValue &a_value)
            {
                a_value.text.clear();
                for (const auto &[id, value] : values)
                    if (static_cast<const T &>(a_instance).*a_member == value)
                    {
                        a_value.text = id;
                        break;
                    }
            }};
}

/// @brief 一つの宣言から Metadata と Setter を同じ順序で作り、選択した Module に閉じ込める
template <std::derived_from<Behaviour> T>
[[nodiscard]] ScriptRegistration make_script_registration(std::string a_id, std::string a_displayName,
                                                          std::uint32_t a_schemaVersion,
                                                          std::initializer_list<ScriptPropertyBinding<T>> a_properties)
{
    auto registration =
        make_script_registration<T>({std::move(a_id), std::move(a_displayName), a_schemaVersion, {}});
    registration.descriptor.properties.reserve(a_properties.size());
    registration.setters.reserve(a_properties.size());
    registration.getters.reserve(a_properties.size());
    for (const auto &property : a_properties)
    {
        detail::append_script_property(registration, property);
    }
    return registration;
}

/// @brief Game Module 内の登録・Instance を所有し、Version 付き C ABI で操作する
/// 全操作は Session の World Owner Thread 上で直列化する。Unload 前に全 Instance を破棄する
/// Engine 側ではこの C++ 型を受け取らず、get_api が返す Table と Token のみを使う
class ScriptModule final
{
    struct State;
    struct CreateToken final
    {
    };

  public:
    /// @brief 検証済み登録から構築する。利用側は create を使う
    ScriptModule(CreateToken, std::unique_ptr<State> a_state) noexcept;
    /// @brief まだ所有する Instance も生成した Module 内で破棄する
    ~ScriptModule();
    /// @brief 型と Property の ID・既定値を検証し、不変な登録を所有する
    [[nodiscard]] static Result<std::unique_ptr<ScriptModule>> create(std::vector<ScriptRegistration> a_registrations);
    /// @brief Table の context の住所を固定する
    ScriptModule(const ScriptModule &) = delete;
    /// @brief Table の context の住所を固定する
    ScriptModule &operator=(const ScriptModule &) = delete;
    /// @brief ABI 不一致を拒否し、借用 Table を公開する。呼出先は破棄・Unload まで有効
    [[nodiscard]] CueScriptStatus get_api(std::uint32_t a_version, CueScriptModuleApi &a_api) noexcept;

  private:
    std::unique_ptr<State> m_state;
};
} // namespace cue
