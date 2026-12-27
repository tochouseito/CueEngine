#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/PropertyMetadata.h>
#include <Foundation/Result.h>

namespace cue
{
/// @brief 通知中だけ有効な診断情報。GameSession 自身の警告は Script の識別子を持たない
struct ScriptDiagnostic final
{
    std::uint32_t severity = 0;
    std::string_view text;
    std::string_view typeId{};
    std::string_view instanceId{};
};

/// @brief Game Module の構成。C ABI の既存 configuration 値と対応し、Host の構成とは独立して選択する
enum class ScriptConfiguration : std::uint32_t
{
    Debug = 1,
    Development = 2,
    Release = 3
};

/// @brief 保存値や起動引数から受け取った構成が、既知の Game Module 構成か確認する
[[nodiscard]] constexpr bool is_valid_script_configuration(ScriptConfiguration a_configuration) noexcept
{
    return a_configuration == ScriptConfiguration::Debug || a_configuration == ScriptConfiguration::Development ||
           a_configuration == ScriptConfiguration::Release;
}

/// @brief 最初の Inspector / ABI が共有する値種別。型を変更するときは Schema を更新する
enum class ScriptPropertyKind : std::uint32_t
{
    Number = 1,
    Boolean = 2,
    String = 3,
    Enum = 4,
    Vector2 = 5,
    Vector3 = 6,
    Vector4 = 7,
    Scene = 8,
    Prefab = 9,
    Asset = 10,
    Object = 11
};

/// @brief Script の ABI 値と CueRuntime の値種別、保存形式、参照先を結ぶ唯一の対応表
struct ScriptPropertyFormat final
{
    ScriptPropertyKind kind;
    PropertyValueKind valueKind;
    std::string_view tag;
    PropertyReferenceKind reference = PropertyReferenceKind::None;
};

inline constexpr std::array<ScriptPropertyFormat, 11> k_scriptPropertyFormats{{
    {ScriptPropertyKind::Number, PropertyValueKind::Number, "number"},
    {ScriptPropertyKind::Boolean, PropertyValueKind::Boolean, "boolean"},
    {ScriptPropertyKind::String, PropertyValueKind::String, "string"},
    {ScriptPropertyKind::Enum, PropertyValueKind::Enum, "enum"},
    {ScriptPropertyKind::Vector2, PropertyValueKind::Vector2, "vector2"},
    {ScriptPropertyKind::Vector3, PropertyValueKind::Vector3, "vector3"},
    {ScriptPropertyKind::Vector4, PropertyValueKind::Vector4, "vector4"},
    {ScriptPropertyKind::Scene, PropertyValueKind::Reference, "scene", PropertyReferenceKind::Scene},
    {ScriptPropertyKind::Prefab, PropertyValueKind::Reference, "prefab", PropertyReferenceKind::Prefab},
    {ScriptPropertyKind::Asset, PropertyValueKind::Reference, "asset", PropertyReferenceKind::Asset},
    {ScriptPropertyKind::Object, PropertyValueKind::Reference, "object", PropertyReferenceKind::Object}
}};

/// @brief ABI 値は 1 始まり。外部からの未対応値を配列の添字に使わない
[[nodiscard]] constexpr ScriptPropertyFormat script_property_format(ScriptPropertyKind a_kind) noexcept
{
    const auto index = static_cast<std::size_t>(a_kind);
    if (index == 0 || index > k_scriptPropertyFormats.size() || k_scriptPropertyFormats[index - 1].kind != a_kind)
    {
        return {a_kind, PropertyValueKind::Invalid, {}};
    }
    return k_scriptPropertyFormats[index - 1];
}

/// @brief 保存形式と Inspector で同じ成分数を使用する
[[nodiscard]] constexpr std::size_t script_vector_size(ScriptPropertyKind a_kind) noexcept
{
    return property_vector_size(script_property_format(a_kind).valueKind);
}

/// @brief Scene の永続 ID。空の ID は未設定を表す
struct ScriptSceneRef final
{
    std::string id;
};

/// @brief Prefab の永続 ID。空の ID は未設定を表す
struct ScriptPrefabRef final
{
    std::string id;
};

/// @brief Texture / Material / Model の永続 ID。空の ID は未設定を表す
struct ScriptAssetRef final
{
    std::string id;
};

/// @brief Script の読み込み種別。Any は既存の汎用 Inspector 項目にだけ使う
enum class ScriptAssetKind : std::uint32_t
{
    Texture = 0,
    Material = 1,
    Model = 2,
    Any = 3,
    ItemsTable = 4,
    ItemNamesTable = 5,
    EnemiesTable = 6,
    Audio = 7,
    Effect = 8,
};

/// @brief 実行中の Session における音量設定の対象
enum class ScriptAudioBus : std::uint32_t
{
    Master = 0,
    Bgm = 1,
    Sfx = 2,
};

/// @brief 読み込み可能な具体的な種別を判定する
[[nodiscard]] constexpr bool is_loadable_script_asset_kind(ScriptAssetKind a_kind) noexcept
{
    return a_kind == ScriptAssetKind::Texture || a_kind == ScriptAssetKind::Material ||
           a_kind == ScriptAssetKind::Model;
}

/// @brief Scene 開始前に読み込むテーブル種別を判定する
[[nodiscard]] constexpr bool is_script_table_kind(ScriptAssetKind a_kind) noexcept
{
    return a_kind == ScriptAssetKind::ItemsTable || a_kind == ScriptAssetKind::ItemNamesTable ||
           a_kind == ScriptAssetKind::EnemiesTable;
}

/// @brief Inspector の候補を限定する永続 ID。Scene には従来の Asset 値として保存する
template <ScriptAssetKind Kind>
    requires(is_loadable_script_asset_kind(Kind) || is_script_table_kind(Kind) ||
             Kind == ScriptAssetKind::Audio || Kind == ScriptAssetKind::Effect)
struct AssetRef final
{
    static constexpr ScriptAssetKind assetKind = Kind;
    std::string id;
};

using TextureRef = AssetRef<ScriptAssetKind::Texture>;
using MaterialRef = AssetRef<ScriptAssetKind::Material>;
using ModelRef = AssetRef<ScriptAssetKind::Model>;
using AudioRef = AssetRef<ScriptAssetKind::Audio>;
using EffectRef = AssetRef<ScriptAssetKind::Effect>;

/// @brief 所属する Scene 内の Object ID。実行時はその Scene Instance で解決する
struct ScriptObjectRef final
{
    std::string id;
};

/// @brief C++ 列挙の数値に依存しない保存用 ID と Inspector 表示名
struct ScriptPropertyOption final
{
    std::string id;
    std::string displayName;
    [[nodiscard]] bool operator==(const ScriptPropertyOption &) const = default;
};

/// @brief 永続 Property ID と型付き設定値。Runtime の Pointer / Handle を含めない
struct ScriptPropertyValue final
{
    std::string propertyId;
    ScriptPropertyKind kind = ScriptPropertyKind::Number;
    double number = 0;
    bool boolean = false;
    std::string text;
    std::array<float, 4> vector{};
    /// @brief 保存値を厳密比較し、編集履歴の不要な追加を防ぐ
    [[nodiscard]] bool operator==(const ScriptPropertyValue &) const = default;
};

/// @brief 一つの Script 割当の所有値。未知の型も Scene が保持し、実行前に解決する
struct ScriptDescriptor final
{
    std::string instanceId;
    std::string typeId;
    std::uint32_t schemaVersion = 1;
    bool isEnabled = true;
    std::vector<ScriptPropertyValue> properties;
    /// @brief 同一割当の設定を比較する。実行中 Instance の同一性とは別に扱う
    [[nodiscard]] bool operator==(const ScriptDescriptor &) const = default;
};

/// @brief Inspector からの編集と Scene への保存をそれぞれ許可する
using ScriptPropertyAccess = PropertyAccess;

/// @brief 既存 Scene の double に整数として往復できる範囲を含め、丸める前に検査する
struct ScriptPropertyRange final
{
    static constexpr double k_maxInteger = 9007199254740991.0;
    double minimum = (std::numeric_limits<double>::lowest)();
    double maximum = (std::numeric_limits<double>::max)();
    bool isInteger = false;

    /// @brief 整数への暗黙の切り捨て、非有限値、両端を越える値を拒否する
    [[nodiscard]] bool contains(double a_value) const noexcept;
    [[nodiscard]] bool operator==(const ScriptPropertyRange &) const = default;
};

/// @brief DLL から借用せず、Inspector と移行プレビューが保持する表示情報
struct ScriptPropertyPresentation final
{
    std::string heading;
    std::string description;
    std::string previousId;
    bool isHidden = false;
    std::uint32_t elementIndex = 0;
    std::uint32_t elementCount = 0;
};

/// @brief Game Module から複写する公開 Property の不変 Metadata
struct ScriptPropertyDescriptor final
{
    std::string propertyId;
    std::string displayName;
    ScriptPropertyKind kind = ScriptPropertyKind::Number;
    double defaultNumber = 0;
    bool defaultBoolean = false;
    ScriptPropertyAccess access{};
    std::string defaultText;
    std::array<float, 4> defaultVector{};
    std::vector<ScriptPropertyOption> options;
    ScriptAssetKind assetKind = ScriptAssetKind::Any;
    ScriptPropertyRange range;
    ScriptPropertyPresentation presentation;

    /// @brief C++ Script の保存形式・ABI 値から共通 Metadata へ対応付ける
    [[nodiscard]] PropertyMetadata metadata() const noexcept
    {
        const auto format = script_property_format(kind);
        return {propertyId, format.valueKind, access, format.reference};
    }

    /// @brief 保存する設定だけを Inspector の編集対象として扱う
    [[nodiscard]] bool can_edit() const noexcept
    {
        return !presentation.isHidden && metadata().access.can_edit_saved_value();
    }

    /// @brief Editor と Runtime で同じ既定値を使う
    [[nodiscard]] ScriptPropertyValue default_value() const
    {
        return {propertyId, kind, defaultNumber, defaultBoolean, defaultText, defaultVector};
    }
};

/// @brief Editor が Game Code を実行せず利用できる型情報。Callback や DLL 参照は持たない
struct ScriptTypeDescriptor final
{
    std::string typeId;
    std::string displayName;
    std::uint32_t schemaVersion = 1;
    std::vector<ScriptPropertyDescriptor> properties;

    /// @brief Script 型の永続識別子と Schema Version を共通契約で借用する
    [[nodiscard]] PropertyTypeMetadata metadata() const noexcept
    {
        return {typeId, schemaVersion};
    }

    /// @brief 永続 ID に対応する定義を、この型情報が生存する間だけ借用する
    [[nodiscard]] const ScriptPropertyDescriptor *find_property(std::string_view a_id) const noexcept;
};

/// @brief 保存済みの設定を現行の項目へ適用できるかを表す
enum class ScriptPropertyCompatibility
{
    Compatible,
    Missing,
    KindChanged,
    NoLongerPersistent
};

/// @brief 移行適用前に確認する保存値の行。新しい ID が空の場合は削除対象
struct ScriptMigrationChange final
{
    std::string savedId;
    std::string currentId;
    ScriptPropertyCompatibility compatibility = ScriptPropertyCompatibility::Compatible;
    bool keepsValue = false;
};

/// @brief 元の Scene から独立した移行候補。適用は Editor の一つの Undo 操作で行う
struct ScriptMigration final
{
    ScriptDescriptor candidate;
    std::vector<ScriptMigrationChange> changes;
};

inline constexpr std::size_t k_maxScriptsPerObject = 32;
inline constexpr std::size_t k_maxScriptProperties = 32;
inline constexpr std::size_t k_maxScriptTypes = 256;
inline constexpr std::size_t k_maxScriptPropertyTextBytes = 256;
inline constexpr std::size_t k_maxScriptPropertyOptions = 32;

/// @brief Schema の識別子を検証する。Type ID だけ Namespace の dot を許可する
[[nodiscard]] bool is_valid_script_id(std::string_view a_id, bool a_isType = false) noexcept;
/// @brief File / IPC / 登録経路に共通する値と ID の不変条件を検証する
[[nodiscard]] bool is_valid_script_property_value(const ScriptPropertyValue &a_value) noexcept;
/// @brief 宣言された型と選択肢に対して値を検証する
[[nodiscard]] bool script_property_accepts(const ScriptPropertyDescriptor &a_property,
                                          const ScriptPropertyValue &a_value) noexcept;
/// @brief 型の解決と独立して保存設定を検証する。Owner / Thread に依存しない
[[nodiscard]] Result<void> validate_script(const ScriptDescriptor &a_script);
/// @brief DLL / 外部 Metadata の容量・型・重複・既定値を検証する
[[nodiscard]] Result<void> validate_script_type(const ScriptTypeDescriptor &a_type);
/// @brief 同じ永続 ID の Property に、保存済みの型と値を引き継げるか判定する
[[nodiscard]] ScriptPropertyCompatibility check_saved_script_property(const ScriptPropertyDescriptor *a_property,
                                                                         ScriptPropertyKind a_savedKind) noexcept;
/// @brief 同じ型の過去 Schema も、保存値が全て適用できれば受理する
[[nodiscard]] Result<void> validate_script_binding(const ScriptDescriptor &a_script,
                                                   const ScriptTypeDescriptor &a_type);
/// @brief 呼出中だけ借用し、旧 ID の照合と非互換項目の初期化候補を返す。失敗時も元の値は保持する
[[nodiscard]] Result<ScriptMigration> preview_script_migration(const ScriptDescriptor &a_saved,
                                                              const ScriptTypeDescriptor &a_type);
/// @brief 生成先が必要とする値を明示する。実行時は非保存項目も既定値で初期化する
enum class ScriptPropertyScope
{
    All,
    Persistent,
    Editable
};

/// @brief 登録済みの型を使い、宣言順の値を所有する新しい Descriptor を生成する
/// 引数は呼出中のみ借用。型未解決や未対応 Schema では失敗し、Scene / Prefab の保存値を変更しない
/// 同じ入力を並行して読み取り可能。出力に DLL への参照を残さない
[[nodiscard]] Result<ScriptDescriptor> resolve_script_descriptor(const ScriptDescriptor &a_saved,
                                                                  const ScriptTypeDescriptor *a_type,
                                                                  ScriptPropertyScope a_scope);
/// @brief 既知の Schema に属する型付き設定だけを Inspector から変更できるようにする
[[nodiscard]] Result<void> validate_script_property_edit(const ScriptDescriptor &a_script,
                                                         const ScriptTypeDescriptor &a_type,
                                                         const ScriptPropertyValue &a_value);
/// @brief 編集候補へ値を設定する。成功時だけ現行 Schema を記録し、他の保存値は保持する
[[nodiscard]] Result<void> apply_script_property_edit(ScriptDescriptor &a_script,
                                                      const ScriptTypeDescriptor &a_type,
                                                      const ScriptPropertyValue &a_value);
} // namespace cue
