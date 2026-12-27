#include <ProjectBuild/AssetPackage.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <span>
#include <unordered_set>
#include <utility>

#include <Foundation/Path.h>
#include <Foundation/TextParser.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Platform/FileSystem.h>

namespace cue
{
namespace
{
constexpr std::string_view k_manifest = "PackageAssets.cueinclude";
constexpr std::string_view k_version = "formatVersion=1";
constexpr std::string_view k_prefix = "asset.";
constexpr std::size_t k_maxManifestBytes = 4 * 1024 * 1024;
constexpr std::size_t k_maxExplicit = 65536;
using inclusions = std::map<std::string, std::uint32_t>;

/// @brief 末尾の空の列や余白を保存し、行区切りの LF と CRLF だけを除去する
std::string_view read_line(std::string_view &a_text)
{
    const auto end = a_text.find('\n');
    auto line = a_text.substr(0, end);
    if (end == std::string_view::npos)
    {
        a_text = {};
    }
    else
    {
        a_text.remove_prefix(end + 1);
        if (line.ends_with('\r'))
        {
            line.remove_suffix(1);
        }
    }
    return line;
}

/// @brief 自動収録と併用できる明示指定を、現在の収録可否とは別に検証する
bool valid_selection(const AssetPackageEntry &a_entry)
{
    if (!is_valid_uuid_text(a_entry.assetId) || (a_entry.isExplicit && !can_include_asset_kind(a_entry.kind)))
    {
        return false;
    }
    if (a_entry.reason == "missing" || a_entry.reason == "mismatch")
    {
        return a_entry.isExplicit && !a_entry.isIncluded;
    }
    if (a_entry.reason == "unused")
    {
        return !a_entry.isIncluded && !a_entry.isExplicit;
    }
    return a_entry.isIncluded &&
           (a_entry.reason == "automatic" || a_entry.reason == "legacy" || a_entry.reason == "dependency" ||
            (a_entry.reason == "explicit" && a_entry.isExplicit));
}

/// @brief 表示用の相対 Path を検証する。Content 外にある起動 Scene の親参照は許可する
bool valid_path(std::string_view a_path)
{
    return !a_path.empty() && !a_path.starts_with('/') && !a_path.starts_with('\\') &&
           a_path.find(':') == std::string_view::npos &&
           std::ranges::none_of(a_path, [](unsigned char a_value) { return a_value < 32 || a_value == 127; });
}

/// @brief 直接参照元の列を読み、空要素や同じ参照元の重複を拒否する
bool read_referrers(std::string_view a_text, std::vector<std::string> &a_referrers)
{
    if (a_text.empty())
    {
        return true;
    }
    std::unordered_set<std::string_view> ids;
    for (;;)
    {
        const auto end = a_text.find(',');
        const auto id = a_text.substr(0, end);
        if (!is_valid_uuid_text(id) || !ids.insert(id).second)
        {
            return false;
        }
        a_referrers.emplace_back(id);
        if (end == std::string_view::npos)
        {
            return true;
        }
        a_text.remove_prefix(end + 1);
    }
}

/// @brief TSV の列数と型を固定し、エラー行の空の Path も一列として読む
bool read_entry(std::string_view a_line, AssetPackageEntry &a_entry)
{
    std::array<std::string_view, 6> fields;
    for (auto &field : fields)
    {
        const auto end = a_line.find('\t');
        if (end == std::string_view::npos)
        {
            return false;
        }
        field = a_line.substr(0, end);
        a_line.remove_prefix(end + 1);
    }
    const auto &[id, kind, specified, included, reason, referrers] = fields;
    // Kind 5 は製品用の Shader で、プレビューの Asset 一覧には含まない
    if (kind.starts_with('0') || !text::parse_number(kind, a_entry.kind) || a_entry.kind == 5 || a_entry.kind > 11 ||
        (specified != "0" && specified != "1") || (included != "0" && included != "1"))
    {
        return false;
    }
    a_entry.assetId = id;
    a_entry.isExplicit = specified == "1";
    a_entry.isIncluded = included == "1";
    a_entry.reason = reason;
    a_entry.path = a_line;
    const bool hasError = reason == "missing" || reason == "mismatch";
    return valid_selection(a_entry) && ((hasError && a_line.empty()) || valid_path(a_line)) &&
           read_referrers(referrers, a_entry.referrers);
}

/// @brief Content とその親への Link を拒否し、移動や削除済みの Project を再作成しない
Result<void> validate_root(IFileSystem &a_files, const Path &a_root)
{
    if (!a_root.is_absolute())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPackage.content_root"});
    }
    for (auto directory = a_root;; directory = directory.parent())
    {
        const auto info = a_files.stat(directory);
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        if (!*info.try_value() || (*info.try_value())->type != FileType::Directory)
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "AssetPackage.directory:" + directory.utf8()});
        }
        if (directory.filename().empty())
        {
            return Result<void>::success();
        }
    }
}

/// @brief 任意の設定ファイルが存在すれば全指定を再読込し、不正な行や重複を黙って消さない
Result<inclusions> load_manifest(IFileSystem &a_files, const Path &a_path)
{
    using loadResult = Result<inclusions>;
    const auto info = a_files.stat(a_path);
    if (!info.has_value())
    {
        return loadResult::failure(*info.try_error());
    }
    if (!*info.try_value())
    {
        return loadResult::success({});
    }
    if ((*info.try_value())->type != FileType::Regular)
    {
        return loadResult::failure({ErrorCategory::InvalidArgument, "AssetPackage.manifest_type"});
    }
    const auto bytes = a_files.read_all(a_path, k_maxManifestBytes);
    if (!bytes.has_value())
    {
        return loadResult::failure(*bytes.try_error());
    }
    const auto &data = *bytes.try_value();
    std::string_view input(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size());
    if (input.starts_with("\xef\xbb\xbf"))
    {
        input.remove_prefix(3);
    }
    if (!is_valid_utf8_text(input) || read_line(input) != k_version)
    {
        return loadResult::failure({ErrorCategory::InvalidArgument, "AssetPackage.manifest_header"});
    }
    inclusions result;
    for (std::int64_t row = 2; !input.empty(); ++row)
    {
        const auto line = read_line(input);
        const auto end = line.find('=');
        if (!line.starts_with(k_prefix) || end == std::string_view::npos)
        {
            return loadResult::failure({ErrorCategory::InvalidArgument, "AssetPackage.manifest_field", row});
        }
        const auto id = line.substr(k_prefix.size(), end - k_prefix.size());
        const auto value = line.substr(end + 1);
        std::uint32_t kind = 0;
        if (!is_valid_uuid_text(id) || value.size() != 1 || !text::parse_number(value, kind) ||
            !can_include_asset_kind(kind) || result.size() == k_maxExplicit || !result.emplace(id, kind).second)
        {
            return loadResult::failure({ErrorCategory::InvalidArgument, "AssetPackage.manifest_entry", row});
        }
    }
    return loadResult::success(std::move(result));
}
} // namespace

Result<AssetPackagePlan> parse_asset_package_plan(std::string_view a_text)
{
    using planResult = Result<AssetPackagePlan>;
    if (!is_valid_utf8_text(a_text) || read_line(a_text) != k_version)
    {
        return planResult::failure({ErrorCategory::InvalidArgument, "AssetPackage.plan_header"});
    }
    AssetPackagePlan plan;
    std::unordered_set<std::string_view> ids;
    for (std::int64_t row = 2; !a_text.empty(); ++row)
    {
        const auto line = read_line(a_text);
        if (!read_entry(line, plan.entries.emplace_back()) || !ids.insert(line.substr(0, line.find('\t'))).second)
        {
            return planResult::failure({ErrorCategory::InvalidArgument, "AssetPackage.plan_entry", row});
        }
    }
    // 参照元 ID からの表示名検索を二分探索できるよう、通常の Cook 出力と同じ順序を保証する
    if (!std::ranges::is_sorted(plan.entries, {}, &AssetPackageEntry::assetId))
    {
        std::ranges::sort(plan.entries, {}, &AssetPackageEntry::assetId);
    }
    return planResult::success(std::move(plan));
}

Result<void> set_package_inclusion(IFileSystem &a_files, const Path &a_contentRoot, const AssetPackagePlan &a_plan,
                                   std::string_view a_assetId, bool a_include)
{
    inclusions expected;
    const AssetPackageEntry *target = nullptr;
    for (const auto &entry : a_plan.entries)
    {
        if (entry.isExplicit && (!valid_selection(entry) || !expected.emplace(entry.assetId, entry.kind).second))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPackage.plan_selection"});
        }
        if (entry.assetId == a_assetId)
        {
            if (target || !can_include_asset_kind(entry.kind) || !valid_selection(entry) ||
                (a_include && (entry.reason == "missing" || entry.reason == "mismatch")))
            {
                return Result<void>::failure(
                    {ErrorCategory::InvalidArgument, "AssetPackage.selection:" + entry.assetId});
            }
            target = &entry;
        }
    }
    if (!target)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPackage.unknown_id"});
    }
    auto valid = validate_root(a_files, a_contentRoot);
    if (!valid.has_value())
    {
        return valid;
    }
    auto path = a_contentRoot.join(k_manifest);
    if (!path.has_value())
    {
        return Result<void>::failure(*path.try_error());
    }
    auto current = load_manifest(a_files, *path.try_value());
    if (!current.has_value())
    {
        return Result<void>::failure(*current.try_error());
    }
    // 自動収録や依存関係は保存対象外。外部で追加・削除・種類変更された指定は再確認を求める
    if (*current.try_value() != expected)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "AssetPackage.manifest_changed"});
    }
    if (target->isExplicit == a_include)
    {
        return Result<void>::success();
    }
    if (a_include)
    {
        if (expected.size() == k_maxExplicit)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPackage.manifest_limit"});
        }
        expected.emplace(target->assetId, target->kind);
    }
    else
    {
        expected.erase(target->assetId);
    }
    std::string text(k_version);
    text += '\n';
    for (const auto &[id, kind] : expected)
    {
        text.append(k_prefix).append(id).append("=").append(std::to_string(kind)).append("\n");
    }
    const auto saved = a_files.replace_file(*path.try_value(), std::as_bytes(std::span(text.data(), text.size())));
    return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
}
} // namespace cue
