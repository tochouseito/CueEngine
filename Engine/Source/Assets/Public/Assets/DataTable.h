#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <Foundation/Result.h>

namespace cue
{
class IFileSystem;

inline constexpr std::size_t k_maxDataTableBytes = 4 * 1024 * 1024;
inline constexpr std::size_t k_maxDataTableNameBytes = 1024;

/// @brief 現行 Table の列定義。値は Cook と Script で共有する
enum class DataTableKind : std::uint32_t
{
    Items = 1,
    ItemNames = 2,
    Enemies = 3,
};

/// @brief ID に対する所有値。text は数値表の名前キーまたは ItemNames の日本語名
struct DataTableRow final
{
    std::string id;
    std::string text;
    std::int32_t attack = 0;
    std::int32_t price = 0;
    std::uint32_t sourceLine = 0;
    std::int32_t hp = 0;
    std::int32_t attackIntervalMs = 0;
    std::string en;
};

/// @brief 読み込み時に検証済みの ID 順の所有値。公開後は読み取り専用で利用する
struct DataTable final
{
    DataTableKind kind;
    std::vector<DataTableRow> rows;
    bool hasEnglish = false;
    /// @brief ID に一致する行を、Table が生存する間だけ借用する
    [[nodiscard]] const DataTableRow *find(std::string_view a_id) const noexcept;
};

/// @brief Editor が保存した最後の有効な取り込み結果と、再 Cook に必要な Source
struct DataTableAsset final
{
    std::string assetId;
    Path source;
    Path definition;
    DataTable snapshot;
    std::string namesAssetId;
};

/// @brief CUEPACK に格納する一つの Table の所有バイト列
struct CookedDataTable final
{
    std::string assetId;
    std::vector<std::byte> payload;
};

/// @brief CSV の現行内容を検証して取り込み、全参照が整合した場合だけ既存の Asset 定義を原子的に置換する
/// 同じ Project 内の書込みは呼出側で直列化する。再 Import では既存の ID と名前表の関連を再利用する
[[nodiscard]] Result<DataTableAsset> import_data_table(IFileSystem &a_files, const Path &a_contentRoot,
                                                      const Path &a_source, std::string_view a_newAssetId,
                                                      std::string_view a_namesAssetId = {});
/// @brief Source CSV を開かず、Editor が公開済みの取り込み結果を読み込む
[[nodiscard]] Result<DataTableAsset> read_data_table_asset(IFileSystem &a_files, const Path &a_definition);
/// @brief 正常な取り込み結果同士で Items / Enemies の名前参照を検証する
[[nodiscard]] Result<void> validate_data_table_links(std::span<const DataTableAsset> a_tables);
/// @brief Play と Cook の開始時に AssetCatalog の取り込み済みの値と元 CSV の一致を確認する
/// 呼出中だけ Catalog の表を借用する。失敗しても取り込み結果や参照を変更しない
[[nodiscard]] Result<void> validate_data_table_sources(IFileSystem &a_files, const Path &a_contentRoot,
                                                       std::span<const DataTableAsset> a_tables);
/// @brief 元 CSV と一致する取り込み済みの値から製品用の Table Payload を ID 順で生成する
[[nodiscard]] Result<std::vector<CookedDataTable>> cook_data_tables(IFileSystem &a_files, const Path &a_contentRoot);
/// @brief Pack の Payload を検証し、Runtime が所有できる読み取り専用の行へ変換する
[[nodiscard]] Result<DataTable> decode_data_table(std::span<const std::byte> a_bytes);
} // namespace cue
