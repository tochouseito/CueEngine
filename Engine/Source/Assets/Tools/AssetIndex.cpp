#include "AssetIndex.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>

#include <sqlite3.h>

namespace cue
{
namespace
{
using statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

/// @brief 値は必ずパラメーターで渡し、パスや識別子を SQL として解釈しない
statement prepare(sqlite3 *a_db, const char *a_sql)
{
    sqlite3_stmt *raw = nullptr;
    sqlite3_prepare_v2(a_db, a_sql, -1, &raw, nullptr);
    return {raw, sqlite3_finalize};
}

/// @brief テキストを含む作業行を一行ずつメモリ上の比較表へ追加する
template <std::size_t N> bool insert(sqlite3_stmt *a_statement, const std::array<std::string_view, N> &a_values)
{
    if (!a_statement || sqlite3_reset(a_statement) != SQLITE_OK)
    {
        return false;
    }
    int index = 0;
    for (const auto field : a_values)
    {
        if (sqlite3_bind_text(a_statement, ++index, field.data(), static_cast<int>(field.size()), SQLITE_TRANSIENT) !=
            SQLITE_OK)
        {
            return false;
        }
    }
    return sqlite3_step(a_statement) == SQLITE_DONE;
}
} // namespace

Result<std::string> index_assets(const std::string &a_input, const std::string &a_database, const std::string &a_pack)
{
    using result = Result<std::string>;
    std::ifstream source(std::filesystem::u8path(a_input), std::ios::binary);
    if (!source || !std::filesystem::u8path(a_database).is_absolute() ||
        (!a_pack.empty() && (a_pack.size() != 64 || a_pack.find_first_not_of("0123456789ABCDEF") != std::string::npos)))
    {
        return result::failure({ErrorCategory::InvalidArgument, "AssetIndex.arguments"});
    }
    sqlite3 *raw = nullptr;
    const auto code = sqlite3_open_v2(a_database.c_str(), &raw,
                                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db(raw, sqlite3_close_v2);
    if (code != SQLITE_OK)
    {
        return result::failure({ErrorCategory::PlatformFailure, "AssetIndex.open", code});
    }
    sqlite3_busy_timeout(raw, 5000);
    const auto exec = [&](const char *a_sql)
    { return sqlite3_exec(raw, a_sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
    const auto failed = [&]()
    { return result::failure({ErrorCategory::PlatformFailure, "AssetIndex.sqlite", sqlite3_extended_errcode(raw)}); };
    // 比較中は直近の成功した索引を変更しない。途中失敗は SQLite の切断時にロールバックされる
    if (!exec(R"sql(
        PRAGMA trusted_schema=OFF;
        BEGIN IMMEDIATE;
        CREATE TABLE IF NOT EXISTS assets(id TEXT PRIMARY KEY,kind INTEGER,path TEXT,source_hash TEXT,settings_hash TEXT,refs TEXT);
        CREATE TABLE IF NOT EXISTS edges(owner TEXT,target TEXT,PRIMARY KEY(owner,target));
        CREATE INDEX IF NOT EXISTS reverse_edge ON edges(target);
        CREATE TABLE IF NOT EXISTS result(hash TEXT NOT NULL);
        CREATE TEMP TABLE pending AS SELECT * FROM assets LIMIT 0;
        CREATE UNIQUE INDEX temp.by_id ON pending(id);
        CREATE TEMP TABLE links(owner TEXT,target TEXT,PRIMARY KEY(owner,target));
        CREATE INDEX temp.by_target ON links(target);
    )sql"))
    {
        return failed();
    }
    auto asset = prepare(raw, "INSERT INTO pending VALUES(?,?,?,?,?,?)");
    auto edge = prepare(raw, "INSERT OR IGNORE INTO links VALUES(?,?)");
    std::string line;
    while (std::getline(source, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        std::array<std::string_view, 6> parts;
        std::string_view row(line);
        for (std::size_t i = 0; i < parts.size(); ++i)
        {
            const auto end = row.find('\t');
            if ((end == row.npos) != (i + 1 == parts.size()))
            {
                return result::failure({ErrorCategory::InvalidArgument, "AssetIndex.row"});
            }
            parts[i] = row.substr(0, end);
            if (end != row.npos)
            {
                row.remove_prefix(end + 1);
            }
        }
        if (parts[0].size() != 36 || !insert(asset.get(), parts))
        {
            return failed();
        }
        auto refs = parts[5];
        while (!refs.empty())
        {
            const auto end = refs.find(',');
            const auto id = refs.substr(0, end);
            if (id.size() != 36 || !insert(edge.get(), std::array<std::string_view, 2>{parts[0], id}))
            {
                return failed();
            }
            if (end == refs.npos)
            {
                break;
            }
            refs.remove_prefix(end + 1);
        }
    }
    if (!source.eof())
    {
        return result::failure({ErrorCategory::PlatformFailure, "AssetIndex.read"});
    }
    auto missing = prepare(raw, "SELECT target FROM links LEFT JOIN pending ON id=target WHERE id IS NULL LIMIT 1");
    if (!missing || sqlite3_step(missing.get()) != SQLITE_DONE)
    {
        return result::failure({ErrorCategory::InvalidArgument, "AssetIndex.missing_dependency"});
    }
    // UNION による重複排除で循環参照があっても伝播を有限にする
    if (!exec(R"sql(
        CREATE TEMP TABLE changes(id TEXT PRIMARY KEY,reason TEXT);
        INSERT INTO changes
          SELECT p.id, CASE WHEN a.id IS NULL THEN 'added' WHEN a.kind != p.kind OR a.settings_hash != p.settings_hash THEN 'settings'
                          WHEN a.source_hash != p.source_hash THEN 'source' WHEN a.refs != p.refs THEN 'references' END
          FROM pending p LEFT JOIN assets a ON a.id=p.id
          WHERE a.id IS NULL OR a.kind!=p.kind OR a.settings_hash!=p.settings_hash OR a.source_hash!=p.source_hash OR a.refs!=p.refs;
        INSERT INTO changes SELECT id,'removed' FROM assets WHERE id NOT IN (SELECT id FROM pending);
        WITH RECURSIVE affected(id) AS
          (SELECT id FROM changes UNION SELECT links.owner FROM links JOIN affected ON affected.id=links.target)
        INSERT OR IGNORE INTO changes SELECT id,'dependency' FROM affected;
    )sql"))
    {
        return failed();
    }
    if (!a_pack.empty())
    {
        if (!exec("DELETE FROM edges; INSERT INTO edges SELECT * FROM links; DELETE FROM assets; INSERT INTO assets "
                  "SELECT * FROM pending; DELETE FROM result;"))
        {
            return failed();
        }
        auto save = prepare(raw, "INSERT INTO result VALUES(?)");
        if (!insert(save.get(), std::array<std::string_view, 1>{a_pack}))
        {
            return failed();
        }
    }
    else
    {
        auto rows = prepare(raw, "SELECT id,reason FROM changes ORDER BY id");
        if (!rows)
        {
            return failed();
        }
        int step = 0;
        while ((step = sqlite3_step(rows.get())) == SQLITE_ROW)
        {
            std::printf("%s\t%s\n", reinterpret_cast<const char *>(sqlite3_column_text(rows.get(), 0)),
                        reinterpret_cast<const char *>(sqlite3_column_text(rows.get(), 1)));
        }
        if (step != SQLITE_DONE)
        {
            return failed();
        }
        auto old = prepare(raw, "SELECT hash FROM result WHERE NOT EXISTS(SELECT 1 FROM changes)");
        if (!old)
        {
            return failed();
        }
        step = sqlite3_step(old.get());
        if (step == SQLITE_ROW)
        {
            std::printf("unchanged\t%s\n", reinterpret_cast<const char *>(sqlite3_column_text(old.get(), 0)));
        }
        else if (step != SQLITE_DONE)
        {
            return failed();
        }
    }
    if (!exec("COMMIT"))
    {
        return failed();
    }
    return result::success(std::string{});
}
} // namespace cue
