#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <Foundation/Result.h>
#include <Script/GameObject.h>
#include <Script/Require.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
/// @brief アイテム表の一行を所有値として保持する。nameKey は表示名表の行 ID
struct ItemRow final
{
    std::string nameKey;
    std::int32_t attack;
    std::int32_t price;
};

/// @brief 表示名表の一行を所有する。旧 CSV の英語名は空を返す
struct ItemNameRow final
{
    std::string ja;
    std::optional<std::string> en;
};

/// @brief 敵表の一行を所有する。攻撃間隔はミリ秒で保持する
struct EnemyRow final
{
    std::string nameKey;
    std::int32_t hp;
    std::int32_t attack;
    std::int32_t attackIntervalMs;
};

namespace detail
{
template <ScriptAssetKind Kind> struct ScriptTableTraits;

template <> struct ScriptTableTraits<ScriptAssetKind::ItemsTable>
{
    using rowType = ItemRow;
};

template <> struct ScriptTableTraits<ScriptAssetKind::ItemNamesTable>
{
    using rowType = ItemNameRow;
};

template <> struct ScriptTableTraits<ScriptAssetKind::EnemiesTable>
{
    using rowType = EnemyRow;
};

template <typename Row>
concept scriptTableRow = std::same_as<Row, ItemRow> || std::same_as<Row, ItemNameRow> || std::same_as<Row, EnemyRow>;

template <scriptTableRow Row>
inline constexpr ScriptAssetKind k_tableKind = std::same_as<Row, ItemRow> ? ScriptAssetKind::ItemsTable :
    std::same_as<Row, EnemyRow> ? ScriptAssetKind::EnemiesTable : ScriptAssetKind::ItemNamesTable;

struct ScriptTableRecord final
{
    std::string text;
    std::optional<std::string> en;
    std::int32_t attack;
    std::int32_t price;
    std::int32_t hp;
    std::int32_t attackIntervalMs;
};

class ScriptTableAccess final
{
  public:
    /// @brief ABI の借用結果を所有値に複写する。空の行 ID はテーブルの検証だけを行う
    [[nodiscard]] static Result<std::optional<ScriptTableRecord>> read(const GameObject &a_object,
        std::string_view a_assetId, ScriptAssetKind a_kind, std::string_view a_rowId);
};
} // namespace detail

/// @brief Inspector の候補を行型に対応するテーブル種別に限定する
template <detail::scriptTableRow Row>
using TableRef = AssetRef<detail::k_tableKind<Row>>;

/// @brief 読込済みテーブルへの照会窓口。元の World の Script Callback から照会し、行は所有値で受け取る
template <detail::scriptTableRow Row> class ScriptTable final
{
  public:
    /// @brief 行がない場合は std::nullopt を返す。失効・空 ID・呼出環境の異常時は Error を送出する
    [[nodiscard]] std::optional<Row> find(std::string_view a_rowId) const
    {
        if (a_rowId.empty())
        {
            throw Error{ErrorCategory::InvalidArgument, "Script.table_row_id"};
        }
        const auto *object = GameObject::current();
        if (!object || object->handle().world != m_world)
        {
            throw Error{ErrorCategory::InvalidState, "Script.table_world"};
        }
        auto record = script::require(detail::ScriptTableAccess::read(*object, m_id, detail::k_tableKind<Row>, a_rowId));
        if (!record)
        {
            return std::nullopt;
        }
        if constexpr (std::same_as<Row, ItemRow>)
        {
            return Row{std::move(record->text), record->attack, record->price};
        }
        else if constexpr (std::same_as<Row, EnemyRow>)
        {
            return Row{std::move(record->text), record->hp, record->attack, record->attackIntervalMs};
        }
        else
        {
            return Row{std::move(record->text), std::move(record->en)};
        }
    }

    /// @brief 必須の行を取得し、行がない場合は Script 境界に Error を返す
    [[nodiscard]] Row get(std::string_view a_rowId) const
    {
        auto row = find(a_rowId);
        if (!row)
        {
            throw Error{ErrorCategory::InvalidArgument, "Script.table_row_missing"};
        }
        return std::move(*row);
    }

  private:
    friend class Behaviour;

    /// @brief 現在の World で検証済みのテーブルを識別し、World や ABI の Pointer は保持しない
    ScriptTable(std::string a_id, std::uint64_t a_world) : m_id(std::move(a_id)), m_world(a_world)
    {
    }

    std::string m_id;
    std::uint64_t m_world;
};
} // namespace cue
