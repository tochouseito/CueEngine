#include <Assets/DataTable.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <new>
#include <tuple>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>

namespace cue
{
namespace
{
constexpr std::string_view k_payloadMagic = "CUETBL01";
constexpr std::string_view k_extendedPayloadMagic = "CUETBL02";
constexpr std::string_view k_definitionMagic = "CUETDEF1";
constexpr std::uint32_t k_maxRows = 65536;
constexpr std::size_t k_maxIdentifier = 128;
constexpr std::size_t k_maxDefinitionBytes = k_maxDataTableBytes + 1024;
constexpr std::size_t k_maxCookedBytes = 64 * 1024 * 1024;

/// @brief 内部の検証失敗を最寄りの公開 Result 境界へ返す
[[noreturn]] void invalid(std::string a_operation)
{
    throw Error{ErrorCategory::InvalidArgument, std::move(a_operation)};
}

/// @brief 現在の Compiler 段階を保ったまま FileSystem の診断を伝える
template <typename T> T checked(Result<T> a_result)
{
    if (auto *error = a_result.try_error())
    {
        throw std::move(*error);
    }
    return a_result.take_value();
}

/// @brief CSV の行と列を再取り込みと Cook で同じ形式で示す
[[noreturn]] void csv_error(const Path &a_path, std::uint32_t a_line, std::string_view a_column,
                            std::string_view a_reason)
{
    invalid(a_path.utf8() + ':' + std::to_string(a_line) + ": " + std::string(a_column) + ": " +
            std::string(a_reason));
}

/// @brief 安定した行キーとして使える ASCII 識別子を検証する
bool is_row_id(std::string_view a_id) noexcept
{
    return !a_id.empty() && a_id.size() <= k_maxIdentifier && std::ranges::all_of(a_id, [](char a_ch)
    {
        return (a_ch >= 'a' && a_ch <= 'z') || (a_ch >= 'A' && a_ch <= 'Z') ||
               (a_ch >= '0' && a_ch <= '9') || a_ch == '_' || a_ch == '-' || a_ch == '.';
    });
}

/// @brief CSV の識別子と数値の前後の空白を除く
std::string_view trim(std::string_view a_value) noexcept
{
    constexpr std::string_view spaces = " \t";
    const auto first = a_value.find_first_not_of(spaces);
    return first == std::string_view::npos ? std::string_view{} :
        a_value.substr(first, a_value.find_last_not_of(spaces) - first + 1);
}

/// @brief BOM と UTF-8 を保ったまま借用できる文字列にする
std::string_view text_view(std::span<const std::byte> a_bytes) noexcept
{
    return a_bytes.empty() ? std::string_view{} :
        std::string_view(reinterpret_cast<const char *>(a_bytes.data()), a_bytes.size());
}

/// @brief 一度に一行だけ保持し、Excel の引用セルと CRLF を正しく読む
class CsvReader final
{
  public:
    /// @brief 読取中のバイト列と診断用 Path を借用する
    CsvReader(std::string_view a_text, const Path &a_source) : m_text(a_text), m_source(a_source) {}

    /// @brief 空行を飛ばして列を所有値で返す。0 は EOF
    std::size_t read(std::span<std::string> a_cells, std::uint32_t &a_line)
    {
        while (m_offset < m_text.size() && (m_text[m_offset] == '\n' || m_text[m_offset] == '\r'))
        {
            break_line();
        }
        if (m_offset == m_text.size())
        {
            return 0;
        }
        a_line = m_line;
        std::size_t count = 0;
        while (true)
        {
            if (count == a_cells.size())
            {
                csv_error(m_source, a_line, "CSV", "too many columns");
            }
            a_cells[count++] = read_cell();
            if (m_offset == m_text.size())
            {
                return count;
            }
            if (m_text[m_offset] != ',')
            {
                if (m_text[m_offset] != '\n' && m_text[m_offset] != '\r')
                {
                    csv_error(m_source, m_line, "CSV", "unexpected character after quoted cell");
                }
                break_line();
                return count;
            }
            ++m_offset;
        }
    }

  private:
    /// @brief CRLF を一つの改行として数える
    void break_line() noexcept
    {
        if (m_text[m_offset++] == '\r' && m_offset < m_text.size() && m_text[m_offset] == '\n')
        {
            ++m_offset;
        }
        ++m_line;
    }

    /// @brief 引用セル内のカンマ、改行、二重引用符を値として復元する
    std::string read_cell()
    {
        std::string cell;
        if (m_offset == m_text.size() || m_text[m_offset] != '"')
        {
            const auto begin = m_offset;
            while (m_offset < m_text.size() && std::string_view(",\r\n").find(m_text[m_offset]) == std::string_view::npos)
            {
                if (m_text[m_offset] == '"')
                {
                    csv_error(m_source, m_line, "CSV", "unexpected quote");
                }
                ++m_offset;
            }
            return std::string(m_text.substr(begin, m_offset - begin));
        }
        ++m_offset;
        while (m_offset < m_text.size())
        {
            const auto character = m_text[m_offset];
            if (character == '\r' || character == '\n')
            {
                break_line();
                cell += '\n';
                continue;
            }
            ++m_offset;
            if (character == '"')
            {
                if (m_offset == m_text.size() || m_text[m_offset] != '"')
                {
                    return cell;
                }
                ++m_offset;
            }
            cell += character;
        }
        csv_error(m_source, m_line, "CSV", "unterminated quoted cell");
    }

    std::string_view m_text;
    const Path &m_source;
    std::size_t m_offset = 0;
    std::uint32_t m_line = 1;
};

/// @brief 小数・負数・オーバーフローを整数列の入力として拒否する
std::int32_t read_number(std::string_view a_text, const Path &a_source, std::uint32_t a_line,
                         std::string_view a_column)
{
    a_text = trim(a_text);
    std::int32_t number = 0;
    if (!a_text.empty())
    {
        const auto end = a_text.data() + a_text.size();
        const auto parsed = std::from_chars(a_text.data(), end, number);
        if (parsed.ec == std::errc{} && parsed.ptr == end && number >= 0)
        {
            return number;
        }
    }
    csv_error(a_source, a_line, a_column, "expected a non-negative 32-bit integer");
}

/// @brief Link や通常 File 以外を CSV として開かない
void require_regular_file(IFileSystem &a_files, const Path &a_source)
{
    const auto info = checked(a_files.stat(a_source));
    if (!info || info->type != FileType::Regular)
    {
        invalid(a_source.utf8() + ": expected a regular file");
    }
}

/// @brief 列名でスキーマを特定し、CSV の順序に依存しない検索用の行へ変換する
DataTable read_csv(IFileSystem &a_files, const Path &a_source)
{
    require_regular_file(a_files, a_source);
    const auto owned = checked(a_files.read_all(a_source, k_maxDataTableBytes));
    auto input = text_view(owned);
    if (input.starts_with("\xef\xbb\xbf"))
    {
        input.remove_prefix(3);
    }
    if (!is_valid_utf8_text(input))
    {
        csv_error(a_source, 1, "CSV", "expected UTF-8");
    }
    CsvReader reader(input, a_source);
    constexpr std::array<std::string_view, 4> itemColumns{"id", "name_key", "attack", "price"};
    constexpr std::array<std::string_view, 3> localeColumns{"key", "ja", "en"};
    constexpr std::array<std::string_view, 5> enemyColumns{"id", "name_key", "hp", "attack", "attack_interval_ms"};
    std::array<std::string, enemyColumns.size()> cells;
    std::uint32_t line = 1;
    const auto count = reader.read(cells, line);
    DataTable table{DataTableKind::ItemNames, {}};
    std::span<const std::string_view> names;
    switch (count)
    {
    case 2:
    case 3:
        table.hasEnglish = count == 3;
        names = std::span(localeColumns).first(count);
        break;
    case 4:
        table.kind = DataTableKind::Items;
        names = itemColumns;
        break;
    case 5:
        table.kind = DataTableKind::Enemies;
        names = enemyColumns;
        break;
    default:
        csv_error(a_source, line, "header",
                  "expected id,name_key,attack,price; key,ja[,en]; or id,name_key,hp,attack,attack_interval_ms");
    }
    std::array<std::size_t, enemyColumns.size()> columns{};
    for (std::size_t column = 0; column < count; ++column)
    {
        const auto header = std::span(cells).first(count);
        const auto found = std::ranges::find_if(header, [&](const std::string &a_name)
        { return trim(a_name) == names[column]; });
        if (found == header.end())
        {
            csv_error(a_source, line, names[column], "missing column");
        }
        columns[column] = static_cast<std::size_t>(found - header.begin());
    }
    while (const auto read = reader.read(cells, line))
    {
        if (read != count || table.rows.size() == k_maxRows)
        {
            csv_error(a_source, line, "CSV", "wrong column count or too many rows");
        }
        const auto id = trim(cells[columns[0]]);
        const auto text = trim(cells[columns[1]]);
        if (!is_row_id(id))
        {
            csv_error(a_source, line, names[0], "invalid row ID");
        }
        if (text.empty() || text.size() > k_maxDataTableNameBytes ||
            (table.kind != DataTableKind::ItemNames && !is_row_id(text)))
        {
            csv_error(a_source, line, names[1], "invalid name or name key");
        }
        DataTableRow row{std::string(id), std::string(text), 0, 0, line};
        switch (table.kind)
        {
        case DataTableKind::Items:
            row.attack = read_number(cells[columns[2]], a_source, line, names[2]);
            row.price = read_number(cells[columns[3]], a_source, line, names[3]);
            break;
        case DataTableKind::Enemies:
            row.hp = read_number(cells[columns[2]], a_source, line, names[2]);
            row.attack = read_number(cells[columns[3]], a_source, line, names[3]);
            row.attackIntervalMs = read_number(cells[columns[4]], a_source, line, names[4]);
            if (row.hp == 0 || row.attackIntervalMs == 0)
            {
                csv_error(a_source, line, row.hp == 0 ? names[2] : names[4], "expected a positive 32-bit integer");
            }
            break;
        case DataTableKind::ItemNames:
            if (table.hasEnglish)
            {
                const auto english = trim(cells[columns[2]]);
                if (english.empty() || english.size() > k_maxDataTableNameBytes)
                {
                    csv_error(a_source, line, names[2], "invalid English name");
                }
                row.en = english;
            }
            break;
        }
        table.rows.push_back(std::move(row));
    }
    std::ranges::sort(table.rows, {}, &DataTableRow::id);
    const auto duplicate = std::ranges::adjacent_find(table.rows, {}, &DataTableRow::id);
    if (duplicate != table.rows.end())
    {
        csv_error(a_source, (duplicate + 1)->sourceLine, names[0], "duplicate row ID " + duplicate->id);
    }
    return table;
}

/// @brief Pack と Editor 定義の拡張可能な固定幅値を Little Endian で記録する
void append_u32(std::vector<std::byte> &a_bytes, std::uint32_t a_value)
{
    for (unsigned shift = 0; shift < 32; shift += 8)
    {
        a_bytes.push_back(std::byte((a_value >> shift) & 0xff));
    }
}

/// @brief 終端文字に依存せず、UTF-8 のバイト数を記録する
void append_text(std::vector<std::byte> &a_bytes, std::string_view a_value)
{
    append_u32(a_bytes, static_cast<std::uint32_t>(a_value.size()));
    const auto bytes = std::as_bytes(std::span(a_value));
    a_bytes.insert(a_bytes.end(), bytes.begin(), bytes.end());
}

/// @brief Source Path と行番号を含めず、順序を固定した Runtime 用 Payload を生成する
std::vector<std::byte> encode(const DataTable &a_table)
{
    const auto magic = std::as_bytes(std::span(a_table.hasEnglish || a_table.kind == DataTableKind::Enemies
                                                   ? k_extendedPayloadMagic : k_payloadMagic));
    std::vector<std::byte> bytes(magic.begin(), magic.end());
    append_u32(bytes, static_cast<std::uint32_t>(a_table.kind));
    append_u32(bytes, static_cast<std::uint32_t>(a_table.rows.size()));
    for (const auto &row : a_table.rows)
    {
        append_text(bytes, row.id);
        append_text(bytes, row.text);
        switch (a_table.kind)
        {
        case DataTableKind::Items:
            append_u32(bytes, static_cast<std::uint32_t>(row.attack));
            append_u32(bytes, static_cast<std::uint32_t>(row.price));
            break;
        case DataTableKind::Enemies:
            append_u32(bytes, static_cast<std::uint32_t>(row.hp));
            append_u32(bytes, static_cast<std::uint32_t>(row.attack));
            append_u32(bytes, static_cast<std::uint32_t>(row.attackIntervalMs));
            break;
        case DataTableKind::ItemNames:
            if (a_table.hasEnglish)
            {
                append_text(bytes, row.en);
            }
            break;
        }
        if (bytes.size() > k_maxDataTableBytes)
        {
            invalid("DataTable.payload_limit");
        }
    }
    return bytes;
}

/// @brief 信頼できない長さを確認してから Payload の一部を借用する
class BinaryReader final
{
  public:
    /// @brief 入力 Buffer の範囲だけを借用する
    explicit BinaryReader(std::span<const std::byte> a_bytes) : m_bytes(a_bytes) {}

    /// @brief 読み取り後の残り範囲を返す
    [[nodiscard]] std::span<const std::byte> rest() const noexcept { return m_bytes; }

    /// @brief 指定バイト数の範囲を読み取り位置から借用する
    std::span<const std::byte> read(std::size_t a_size)
    {
        if (a_size > m_bytes.size())
        {
            invalid("DataTable.truncated");
        }
        const auto value = m_bytes.first(a_size);
        m_bytes = m_bytes.subspan(a_size);
        return value;
    }

    /// @brief 固定幅の整数を Little Endian として復元する
    std::uint32_t number()
    {
        const auto bytes = read(sizeof(std::uint32_t));
        std::uint32_t result = 0;
        for (std::size_t index = 0; index < bytes.size(); ++index)
        {
            result |= std::to_integer<std::uint32_t>(bytes[index]) << (8 * index);
        }
        return result;
    }

    /// @brief 文字列の上限と UTF-8 を検証して参照する
    std::string_view text(std::size_t a_maximum)
    {
        const auto size = number();
        if (size > a_maximum)
        {
            invalid("DataTable.string_limit");
        }
        const auto value = text_view(read(size));
        if (!is_valid_utf8_text(value))
        {
            invalid("DataTable.invalid_utf8");
        }
        return value;
    }

  private:
    std::span<const std::byte> m_bytes;
};

/// @brief 他の Project や Link を越える CSV の登録を防ぐ
void validate_import_path(IFileSystem &a_files, const Path &a_root, const Path &a_source)
{
    const auto &root = a_root.utf8();
    const auto prefix = root.ends_with('/') ? root : root + '/';
    const auto extension = a_source.extension();
    if (!a_root.is_absolute() || !a_source.is_absolute() || !a_source.utf8().starts_with(prefix) ||
        !std::ranges::equal(extension, std::string_view(".csv"), [](char a_left, char a_right)
        { return (a_left >= 'A' && a_left <= 'Z' ? a_left - 'A' + 'a' : a_left) == a_right; }))
    {
        invalid("DataTable.source_must_be_csv_in_content");
    }
    for (auto path = a_source.parent();; path = path.parent())
    {
        const auto info = checked(a_files.stat(path));
        if (!info || info->type != FileType::Directory)
        {
            invalid(path.utf8() + ": expected a Content directory");
        }
        if (path.utf8() == root)
        {
            break;
        }
    }
}
} // namespace

const DataTableRow *DataTable::find(std::string_view a_id) const noexcept
{
    const auto row = std::ranges::lower_bound(rows, a_id, {}, &DataTableRow::id);
    return row != rows.end() && row->id == a_id ? &*row : nullptr;
}

Result<DataTable> decode_data_table(std::span<const std::byte> a_bytes)
{
    try
    {
        BinaryReader reader(a_bytes);
        const auto magic = text_view(reader.read(k_payloadMagic.size()));
        if (a_bytes.size() > k_maxDataTableBytes || (magic != k_payloadMagic && magic != k_extendedPayloadMagic))
        {
            invalid("DataTable.header");
        }
        const auto kind = static_cast<DataTableKind>(reader.number());
        const auto count = reader.number();
        const bool validKind = kind == DataTableKind::ItemNames ||
                               (magic == k_payloadMagic ? kind == DataTableKind::Items : kind == DataTableKind::Enemies);
        if (!validKind || count > k_maxRows ||
            count > reader.rest().size() / 10)
        {
            invalid("DataTable.schema_or_row_count");
        }
        const bool hasEnglish = magic == k_extendedPayloadMagic && kind == DataTableKind::ItemNames;
        DataTable table{kind, {}, hasEnglish};
        table.rows.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            const auto id = reader.text(k_maxIdentifier);
            const auto text = reader.text(k_maxDataTableNameBytes);
            if (!is_row_id(id) || text.empty() || (index != 0 && table.rows.back().id >= id))
            {
                invalid("DataTable.invalid_or_unsorted_row");
            }
            DataTableRow row{std::string(id), std::string(text)};
            constexpr auto maximum = static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)());
            switch (kind)
            {
            case DataTableKind::Items:
            {
                const auto attack = reader.number();
                const auto price = reader.number();
                if (!is_row_id(text) || attack > maximum || price > maximum)
                {
                    invalid("DataTable.item_values");
                }
                row.attack = static_cast<std::int32_t>(attack);
                row.price = static_cast<std::int32_t>(price);
                break;
            }
            case DataTableKind::Enemies:
            {
                const auto hp = reader.number();
                const auto attack = reader.number();
                const auto attackIntervalMs = reader.number();
                if (!is_row_id(text) || hp == 0 || hp > maximum || attack > maximum ||
                    attackIntervalMs == 0 || attackIntervalMs > maximum)
                {
                    invalid("DataTable.enemy_values");
                }
                row.hp = static_cast<std::int32_t>(hp);
                row.attack = static_cast<std::int32_t>(attack);
                row.attackIntervalMs = static_cast<std::int32_t>(attackIntervalMs);
                break;
            }
            case DataTableKind::ItemNames:
                if (hasEnglish)
                {
                    const auto english = reader.text(k_maxDataTableNameBytes);
                    if (english.empty())
                    {
                        invalid("DataTable.name_values");
                    }
                    row.en = english;
                }
                break;
            }
            table.rows.push_back(std::move(row));
        }
        if (!reader.rest().empty())
        {
            invalid("DataTable.trailing_payload");
        }
        return Result<DataTable>::success(std::move(table));
    }
    catch (Error &error)
    {
        return Result<DataTable>::failure(std::move(error));
    }
    catch (const std::bad_alloc &)
    {
        return Result<DataTable>::failure({ErrorCategory::PlatformFailure, "DataTable.decode.allocation"});
    }
}

Result<DataTableAsset> read_data_table_asset(IFileSystem &a_files, const Path &a_definition)
{
    try
    {
        require_regular_file(a_files, a_definition);
        const auto bytes = checked(a_files.read_all(a_definition, k_maxDefinitionBytes));
        BinaryReader reader(bytes);
        if (text_view(reader.read(k_definitionMagic.size())) != k_definitionMagic)
        {
            invalid("DataTable.definition_header");
        }
        const auto id = reader.text(36);
        const auto filename = reader.text(768);
        const auto namesId = reader.text(36);
        const auto source = checked(a_definition.parent().join(filename));
        if (!is_valid_asset_id(id) || (!namesId.empty() && !is_valid_asset_id(namesId)) ||
            filename.empty() || source.filename() != filename || source.parent().utf8() != a_definition.parent().utf8())
        {
            invalid("DataTable.definition_fields");
        }
        auto table = checked(decode_data_table(reader.rest()));
        if ((table.kind == DataTableKind::ItemNames) != namesId.empty())
        {
            invalid("DataTable.definition_names_reference");
        }
        return Result<DataTableAsset>::success({std::string(id), source, a_definition, std::move(table),
                                                std::string(namesId)});
    }
    catch (Error &error)
    {
        error.operation = a_definition.utf8() + ": " + error.operation;
        return Result<DataTableAsset>::failure(std::move(error));
    }
    catch (const std::bad_alloc &)
    {
        return Result<DataTableAsset>::failure({ErrorCategory::PlatformFailure, "DataTable.definition.allocation"});
    }
}

Result<void> validate_data_table_links(std::span<const DataTableAsset> a_tables)
{
    try
    {
        for (const auto &table : a_tables)
        {
            if (table.snapshot.kind == DataTableKind::ItemNames)
            {
                continue;
            }
            const auto names = std::ranges::find(a_tables, table.namesAssetId, &DataTableAsset::assetId);
            if (names == a_tables.end() || names->snapshot.kind != DataTableKind::ItemNames)
            {
                invalid(table.source.utf8() + ": name table is missing");
            }
            for (const auto &row : table.snapshot.rows)
            {
                if (!names->snapshot.find(row.text))
                {
                    csv_error(table.source, row.sourceLine, "name_key", "unknown key " + row.text + " (" + row.id + ")");
                }
            }
        }
        return Result<void>::success();
    }
    catch (Error &error)
    {
        return Result<void>::failure(std::move(error));
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "DataTable.links.allocation"});
    }
}

Result<DataTableAsset> import_data_table(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                        std::string_view a_newAssetId, std::string_view a_namesAssetId)
{
    try
    {
        validate_import_path(a_files, a_contentRoot, a_source);
        auto definition = checked(a_source.parent().join(a_source.stem() + ".cuetable"));
        const auto existingFile = checked(a_files.stat(definition));
        if (existingFile && existingFile->type != FileType::Regular)
        {
            invalid("DataTable.definition_not_regular");
        }
        const auto catalog = checked(AssetCatalog::load(a_files, a_contentRoot));
        auto tables = std::vector<DataTableAsset>(catalog.tables().begin(), catalog.tables().end());
        auto existing = std::ranges::find(tables, a_source.utf8(), [](const DataTableAsset &a_table)
        { return std::string_view(a_table.source.utf8()); });
        if (existingFile && (existing == tables.end() || existing->definition.utf8() != definition.utf8()))
        {
            invalid(definition.utf8() + ": already associated with another CSV");
        }
        auto table = read_csv(a_files, a_source);
        if (existing != tables.end() && existing->snapshot.kind != table.kind)
        {
            invalid(a_source.utf8() + ": cannot change the schema of a registered table");
        }
        const auto id = existing == tables.end() ? a_newAssetId : std::string_view(existing->assetId);
        const bool isDuplicate = existing == tables.end() &&
            (std::ranges::find(catalog.tables(), id, &DataTableAsset::assetId) != catalog.tables().end() ||
             std::ranges::find(catalog.textures(), id, &TextureAsset::assetId) != catalog.textures().end() ||
             std::ranges::find(catalog.materials(), id, &MaterialAsset::assetId) != catalog.materials().end() ||
             std::ranges::find(catalog.models(), id, &ModelAsset::assetId) != catalog.models().end());
        if (!is_valid_asset_id(id) || isDuplicate)
        {
            invalid("DataTable.invalid_or_duplicate_asset_id");
        }
        std::string names(a_namesAssetId);
        if (table.kind != DataTableKind::ItemNames && names.empty())
        {
            if (existing != tables.end())
            {
                names = existing->namesAssetId;
            }
            else
            {
                const auto isNames = [](const DataTableAsset &a_table)
                { return a_table.snapshot.kind == DataTableKind::ItemNames; };
                if (std::ranges::count_if(tables, isNames) != 1)
                {
                    invalid(a_source.utf8() + ": select a name table");
                }
                names = std::ranges::find_if(tables, isNames)->assetId;
            }
        }
        if (table.kind == DataTableKind::ItemNames && !names.empty())
        {
            invalid(a_source.utf8() + ": a name table cannot reference another table");
        }
        DataTableAsset candidate{std::string(id), a_source, definition, std::move(table), std::move(names)};
        if (existing != tables.end())
        {
            *existing = candidate;
        }
        else
        {
            tables.push_back(candidate);
        }
        auto valid = validate_data_table_links(tables);
        if (auto *error = valid.try_error())
        {
            return Result<DataTableAsset>::failure(std::move(*error));
        }
        const auto payload = encode(candidate.snapshot);
        const auto magic = std::as_bytes(std::span(k_definitionMagic));
        std::vector<std::byte> bytes(magic.begin(), magic.end());
        append_text(bytes, candidate.assetId);
        append_text(bytes, a_source.filename());
        append_text(bytes, candidate.namesAssetId);
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        (void)checked(a_files.replace_file(definition, bytes));
        return Result<DataTableAsset>::success(std::move(candidate));
    }
    catch (Error &error)
    {
        return Result<DataTableAsset>::failure(std::move(error));
    }
    catch (const std::bad_alloc &)
    {
        return Result<DataTableAsset>::failure({ErrorCategory::PlatformFailure, "DataTable.import.allocation"});
    }
}

Result<void> validate_data_table_sources(IFileSystem &a_files, const Path &a_contentRoot,
                                         std::span<const DataTableAsset> a_tables)
{
    // CSV の行番号は診断専用で、取り込み済みの表には保存されない
    const auto values = [](const DataTableRow &a_row)
    {
        return std::tie(a_row.id, a_row.text, a_row.attack, a_row.price, a_row.hp, a_row.attackIntervalMs, a_row.en);
    };
    for (const auto &table : a_tables)
    {
        try
        {
            validate_import_path(a_files, a_contentRoot, table.source);
            const auto current = read_csv(a_files, table.source);
            const auto &snapshot = table.snapshot;
            if (current.kind != snapshot.kind || current.hasEnglish != snapshot.hasEnglish ||
                !std::ranges::equal(current.rows, snapshot.rows, {}, values, values))
            {
                invalid("CSV changed since the last import");
            }
        }
        catch (Error &error)
        {
            if (!error.operation.starts_with(table.source.utf8()))
            {
                error.operation = table.source.utf8() + ": " + error.operation;
            }
            error.operation += ". In Assets, right-click the CSV and select Reimport Table (テーブルを再取り込み).";
            return Result<void>::failure(std::move(error));
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "DataTable.sources.allocation"});
        }
    }
    return Result<void>::success();
}

Result<std::vector<CookedDataTable>> cook_data_tables(IFileSystem &a_files, const Path &a_contentRoot)
{
    using CookResult = Result<std::vector<CookedDataTable>>;
    try
    {
        const auto catalog = checked(AssetCatalog::load(a_files, a_contentRoot));
        const auto tables = catalog.tables();
        auto valid = validate_data_table_sources(a_files, a_contentRoot, tables);
        if (auto *error = valid.try_error())
        {
            return CookResult::failure(std::move(*error));
        }
        std::vector<CookedDataTable> result;
        result.reserve(tables.size());
        std::size_t totalBytes = 0;
        for (const auto &table : tables)
        {
            auto payload = encode(table.snapshot);
            totalBytes += payload.size();
            if (totalBytes > k_maxCookedBytes)
            {
                invalid("DataTable.cooked_budget");
            }
            result.push_back({table.assetId, std::move(payload)});
        }
        return CookResult::success(std::move(result));
    }
    catch (Error &error)
    {
        return CookResult::failure(std::move(error));
    }
    catch (const std::bad_alloc &)
    {
        return CookResult::failure({ErrorCategory::PlatformFailure, "DataTable.cook.allocation"});
    }
}
} // namespace cue
