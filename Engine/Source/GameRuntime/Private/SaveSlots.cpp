#include <GameRuntime/SaveSlots.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <utility>

#include <Foundation/Uuid.h>

namespace cue
{
namespace
{
constexpr std::string_view k_extension = ".cuesave";

/// @brief 一時 File、余分な接頭辞や先頭ゼロによる別名を一覧から除外する
[[nodiscard]] std::optional<std::uint32_t> slot_number(std::string_view a_filename)
{
    if (!a_filename.ends_with(k_extension))
    {
        return std::nullopt;
    }
    a_filename.remove_suffix(k_extension.size());
    if (a_filename.empty() || (a_filename.size() > 1 && a_filename.front() == '0'))
    {
        return std::nullopt;
    }
    std::uint32_t slot = 0;
    const auto end = a_filename.data() + a_filename.size();
    const auto parsed = std::from_chars(a_filename.data(), end, slot);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
    {
        return std::nullopt;
    }
    return slot;
}
} // namespace

/// @brief CWD に依存しない保存先を Project ごとに用意する
Result<SaveSlots> SaveSlots::create(IFileSystem &a_files, std::string_view a_projectId, const Path &a_dataRoot,
                                   std::size_t a_maxBytes, SaveDomain a_domain)
{
    using slotsResult = Result<SaveSlots>;
    if (!is_valid_uuid_text(a_projectId) || a_maxBytes == 0)
    {
        return slotsResult::failure({ErrorCategory::InvalidArgument, "SaveSlots.config"});
    }
    auto root = a_dataRoot.is_empty() ? a_files.local_data_directory() : Result<Path>::success(a_dataRoot);
    if (!root.has_value())
    {
        return slotsResult::failure(*root.try_error());
    }
    if (!root.try_value()->is_absolute())
    {
        return slotsResult::failure({ErrorCategory::InvalidArgument, "SaveSlots.root"});
    }
    auto path = root.take_value();
    std::string_view domain;
    switch (a_domain)
    {
    case SaveDomain::Product:
        domain = "CueSaves";
        break;
    case SaveDomain::Play:
        domain = "CuePlaySaves";
        break;
    case SaveDomain::Validation:
        domain = "CueValidationSaves";
        break;
    default:
        return slotsResult::failure({ErrorCategory::InvalidArgument, "SaveSlots.domain"});
    }
    for (const auto folder : {domain, a_projectId})
    {
        auto child = path.join(folder);
        if (!child.has_value())
        {
            return slotsResult::failure(*child.try_error());
        }
        path = child.take_value();
        auto created = a_files.create_directories(path);
        if (!created.has_value())
        {
            return slotsResult::failure(*created.try_error());
        }
        auto info = a_files.stat(path);
        if (!info.has_value())
        {
            return slotsResult::failure(*info.try_error());
        }
        if (!*info.try_value() || (**info.try_value()).type != FileType::Directory)
        {
            return slotsResult::failure({ErrorCategory::InvalidArgument, "SaveSlots.directory"});
        }
    }
    return slotsResult::success(SaveSlots(a_files, std::move(path), a_maxBytes));
}

/// @brief ファイル操作の上限は保存時と読込時で同じ値を使う
SaveSlots::SaveSlots(IFileSystem &a_files, Path a_root, std::size_t a_maxBytes)
    : m_files(a_files), m_root(std::move(a_root)), m_maxBytes(a_maxBytes)
{
}

/// @brief 使用中のスロットだけを番号順で返す
Result<std::vector<std::uint32_t>> SaveSlots::list() const
{
    using listResult = Result<std::vector<std::uint32_t>>;
    auto entries = m_files.list_directory(m_root);
    if (!entries.has_value())
    {
        return listResult::failure(*entries.try_error());
    }
    std::vector<std::uint32_t> slots;
    for (const auto &entry : *entries.try_value())
    {
        const auto number = slot_number(entry.filename());
        if (!number)
        {
            continue;
        }
        auto info = m_files.stat(entry);
        if (!info.has_value())
        {
            return listResult::failure(*info.try_error());
        }
        if (*info.try_value() && (**info.try_value()).type == FileType::Regular)
        {
            slots.push_back(*number);
        }
    }
    std::sort(slots.begin(), slots.end());
    return listResult::success(std::move(slots));
}

/// @brief スロット名は文字列入力を受け取らず番号から組み立てる
Result<Path> SaveSlots::resolve(std::uint32_t a_slot, bool *a_exists) const
{
    auto path = m_root.join(std::to_string(a_slot) + std::string(k_extension));
    if (!path.has_value())
    {
        return path;
    }
    auto info = m_files.stat(*path.try_value());
    if (!info.has_value())
    {
        return Result<Path>::failure(*info.try_error());
    }
    if (*info.try_value() && (**info.try_value()).type != FileType::Regular)
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "SaveSlots.file"});
    }
    if (a_exists)
    {
        *a_exists = info.try_value()->has_value();
    }
    return path;
}

Result<std::optional<std::vector<std::byte>>> SaveSlots::load_if_saved(std::uint32_t a_slot) const
{
    using loadResult = Result<std::optional<std::vector<std::byte>>>;
    bool exists = false;
    auto path = resolve(a_slot, &exists);
    if (!path.has_value())
    {
        return loadResult::failure(*path.try_error());
    }
    if (!exists)
    {
        return loadResult::success(std::nullopt);
    }
    // 存在確認後の削除・権限変更は読み込み失敗として返し、初回起動と誤判定しない
    auto bytes = m_files.read_all(*path.try_value(), m_maxBytes);
    return bytes.has_value() ? loadResult::success(bytes.take_value()) : loadResult::failure(*bytes.try_error());
}

/// @brief ゲーム固有のスキーマには介入せず Byte 列を返す
Result<std::vector<std::byte>> SaveSlots::load(std::uint32_t a_slot) const
{
    auto path = resolve(a_slot);
    return path.has_value() ? m_files.read_all(*path.try_value(), m_maxBytes)
                            : Result<std::vector<std::byte>>::failure(*path.try_error());
}

/// @brief 書き込みの公開と永続化確認は Platform の契約を引き継ぐ
Result<FileSaveOutcome> SaveSlots::save(std::uint32_t a_slot, std::span<const std::byte> a_data)
{
    if (a_data.size() > m_maxBytes)
    {
        return Result<FileSaveOutcome>::failure({ErrorCategory::InvalidArgument, "SaveSlots.limit"});
    }
    auto path = resolve(a_slot);
    return path.has_value() ? m_files.replace_file(*path.try_value(), a_data)
                            : Result<FileSaveOutcome>::failure(*path.try_error());
}

/// @brief 保存先以外の要素や再帰削除は扱わない
Result<bool> SaveSlots::remove(std::uint32_t a_slot)
{
    auto path = resolve(a_slot);
    return path.has_value() ? m_files.remove(*path.try_value()) : Result<bool>::failure(*path.try_error());
}
} // namespace cue
