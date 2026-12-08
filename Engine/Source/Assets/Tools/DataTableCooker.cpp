#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/DataTable.h>
#include <Foundation/Uuid.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>

namespace
{
/// @brief 専用の Cook 出力を新規作成し、別の処理が先に作成した File を上書きしない
cue::Result<void> write_table_payload(cue::IFileSystem &a_files, const cue::Path &a_path,
                                     std::span<const std::byte> a_payload)
{
    auto output = a_files.open(a_path, {cue::FileAccess::Write, cue::FileCreation::CreateNew, false});
    if (!output.has_value())
    {
        return cue::Result<void>::failure(*output.try_error());
    }
    auto file = output.take_value();
    while (!a_payload.empty())
    {
        const auto written = file->write(a_payload);
        if (!written.has_value())
        {
            return cue::Result<void>::failure(*written.try_error());
        }
        if (*written.try_value() == 0 || *written.try_value() > a_payload.size())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "DataTableCooker.write"});
        }
        a_payload = a_payload.subspan(*written.try_value());
    }
    auto flushed = file->flush();
    return flushed.has_value() ? file->close() : std::move(flushed);
}

/// @brief 呼出側が確保した空の作業 Directory へ検証済み Table Payload だけを書き出す
cue::Result<std::vector<std::string>> cook_tables(cue::IFileSystem &a_files, std::string_view a_content,
                                                std::string_view a_output)
{
    using CookResult = cue::Result<std::vector<std::string>>;
    auto root = cue::Path::create(a_content);
    auto destination = cue::Path::create(a_output);
    if (!root.has_value() || !root.try_value()->is_absolute() ||
        !destination.has_value() || !destination.try_value()->is_absolute())
    {
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "DataTableCooker.absolute_path"});
    }

    // 途中の Junction や Symlink も検出し、既存の作業結果・素材を上書きさせない
    for (auto directory = *destination.try_value();;)
    {
        const auto info = a_files.stat(directory);
        if (!info.has_value())
        {
            return CookResult::failure(*info.try_error());
        }
        if (!*info.try_value() || info.try_value()->value().type != cue::FileType::Directory)
        {
            return CookResult::failure({cue::ErrorCategory::InvalidArgument, "DataTableCooker.directory"});
        }
        auto parent = directory.parent();
        if (parent.utf8() == directory.utf8())
        {
            break;
        }
        directory = std::move(parent);
    }
    const auto existing = a_files.list_directory(*destination.try_value());
    if (!existing.has_value())
    {
        return CookResult::failure(*existing.try_error());
    }
    if (!existing.try_value()->empty())
    {
        return CookResult::failure({cue::ErrorCategory::InvalidArgument, "DataTableCooker.output_not_empty"});
    }

    auto tables = cue::cook_data_tables(a_files, *root.try_value());
    if (!tables.has_value())
    {
        return CookResult::failure(*tables.try_error());
    }
    std::vector<std::string> ids;
    ids.reserve(tables.try_value()->size());
    for (auto &table : *tables.try_value())
    {
        if (!cue::is_valid_uuid_text(table.assetId) || table.payload.empty())
        {
            return CookResult::failure({cue::ErrorCategory::InvalidArgument, "DataTableCooker.payload"});
        }
        const auto path = destination.try_value()->join(table.assetId + ".tablebin");
        if (!path.has_value())
        {
            return CookResult::failure(*path.try_error());
        }
        const auto written = write_table_payload(a_files, *path.try_value(), table.payload);
        if (!written.has_value())
        {
            return CookResult::failure(*written.try_error());
        }
        ids.push_back(std::move(table.assetId));
    }
    return CookResult::success(std::move(ids));
}

/// @brief 全 Payload の書き込み成功後、作業 Directory から読める ID を一度だけ stdout へ返す
void respond_tables(const std::vector<std::string> &a_ids)
{
    std::string json = "{\"schemaVersion\":1,\"success\":true,\"tables\":[";
    for (const auto &id : a_ids)
    {
        if (json.back() != '[')
        {
            json += ',';
        }
        json += '"' + id + '"';
    }
    json += "]}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
}

/// @brief 終了コードと同じ失敗を Package 処理が表示できる UTF-8 診断として返す
int report_failure(const cue::Error &a_error)
{
    std::fputs(a_error.operation.c_str(), stdout);
    std::fputc('\n', stdout);
    return 1;
}
} // namespace

/// @brief 受け取った Content と空の作業 Directory だけを使ってテーブルを Cook する
int wmain(int a_count, wchar_t **a_arguments)
{
    try
    {
        if (a_count != 6 || std::wstring_view(a_arguments[1]) != L"cook-tables")
        {
            return report_failure({cue::ErrorCategory::InvalidArgument, "DataTableCooker.arguments"});
        }
        const std::wstring_view firstFlag(a_arguments[2]);
        const std::wstring_view secondFlag(a_arguments[4]);
        const bool isContentFirst = firstFlag == L"--content" && secondFlag == L"--output";
        if (!isContentFirst && !(firstFlag == L"--output" && secondFlag == L"--content"))
        {
            return report_failure({cue::ErrorCategory::InvalidArgument, "DataTableCooker.arguments"});
        }

        auto content = cue::utf16_to_utf8(a_arguments[isContentFirst ? 3 : 5]);
        auto output = cue::utf16_to_utf8(a_arguments[isContentFirst ? 5 : 3]);
        if (const auto *error = content.try_error())
        {
            return report_failure(*error);
        }
        if (const auto *error = output.try_error())
        {
            return report_failure(*error);
        }
        auto files = cue::create_windows_file_system();
        if (const auto *error = files.try_error())
        {
            return report_failure(*error);
        }
        auto tables = cook_tables(**files.try_value(), *content.try_value(), *output.try_value());
        if (const auto *error = tables.try_error())
        {
            return report_failure(*error);
        }
        respond_tables(*tables.try_value());
        return 0;
    }
    catch (...)
    {
        std::fputs("DataTableCooker.exception\n", stdout);
        return 2;
    }
}
