#include "EditorAssetWorkspace.h"

#include <algorithm>
#include <ranges>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Editor/EditorApplication.h>
#include <Editor/SceneDocument.h>
#include <Foundation/Windows/Uuid.h>
#include <Platform/FileSystem.h>
#include <Project/Project.h>
#include <Scene/Prefab.h>

namespace cue
{
namespace
{
constexpr std::string_view k_trashDirectory = "Intermediate/Editor/AssetTrash";
constexpr std::string_view k_manifest = "OriginalPath.txt";
constexpr std::string_view k_payloadDirectory = "Files";
constexpr std::size_t k_maxRelativePathBytes = 32768;

/// @brief 入力が Windows の大小文字違いでも Content 外への書込みを拒否する
[[nodiscard]] std::string folded(std::string a_text)
{
    std::ranges::transform(a_text, a_text.begin(), [](char a_char)
    {
        return a_char >= 'A' && a_char <= 'Z' ? static_cast<char>(a_char + ('a' - 'A')) : a_char;
    });
    return a_text;
}

/// @brief 祖先を含む Path 関係を確認する。単なる文字列前方一致で隣接 Folder を含めない
[[nodiscard]] bool contains(const Path &a_parent, const Path &a_child)
{
    const auto parent = folded(a_parent.utf8());
    const auto child = folded(a_child.utf8());
    return child == parent || child.starts_with(parent + '/');
}

/// @brief Windows の予約名や Alternate Data Stream で別 File を操作しない
[[nodiscard]] bool valid_segment(std::string_view a_name)
{
    if (a_name.empty() || a_name == "." || a_name == ".." || a_name.ends_with('.') || a_name.ends_with(' ') ||
        a_name.find_first_of("<>:\"/\\|?*") != std::string_view::npos ||
        std::ranges::any_of(a_name, [](unsigned char a_char) { return a_char < 32; }))
    {
        return false;
    }
    const auto stem = folded(std::string(a_name.substr(0, a_name.find('.'))));
    return stem != "con" && stem != "prn" && stem != "aux" && stem != "nul" &&
           !(stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
             stem[3] >= '0' && stem[3] <= '9');
}

/// @brief UI 入力を Content からの相対 Path として格納し、字句的な逸脱を拒否する
[[nodiscard]] Result<Path> workspace_path(const Path &a_content, std::string_view a_relative)
{
    auto relative = Path::create(a_relative);
    if (!relative.has_value() || relative.try_value()->is_absolute())
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "EditorAssets.destination"});
    }
    for (auto text = a_relative;;)
    {
        const auto separator = text.find_first_of("/\\");
        if (!valid_segment(text.substr(0, separator)))
        {
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "EditorAssets.destination_name"});
        }
        if (separator == std::string_view::npos)
        {
            break;
        }
        text.remove_prefix(separator + 1);
    }
    return a_content.join(*relative.try_value());
}

/// @brief Link を辿らず File または Directory を調べる。途中の欠落は作成時にだけ許容する
[[nodiscard]] Result<std::optional<FileInfo>> safe_stat(IFileSystem &a_files, const Path &a_path, bool a_allowParents)
{
    using InfoResult = Result<std::optional<FileInfo>>;
    auto info = a_files.stat(a_path);
    if (!info.has_value())
    {
        return info;
    }
    if (*info.try_value() && (**info.try_value()).type == FileType::Link)
    {
        return InfoResult::failure({ErrorCategory::InvalidArgument, "EditorAssets.link"});
    }
    for (auto current = a_path.parent();; current = current.parent())
    {
        auto parent = a_files.stat(current);
        if (!parent.has_value())
        {
            return parent;
        }
        if ((!*parent.try_value() && !a_allowParents) ||
            (*parent.try_value() && (**parent.try_value()).type != FileType::Directory))
        {
            return InfoResult::failure({ErrorCategory::InvalidArgument, "EditorAssets.parent"});
        }
        if (current.utf8() == current.parent().utf8())
        {
            return info;
        }
    }
}

/// @brief 通常の File コピーと、永続 ID を新規発行する型を分ける
[[nodiscard]] Result<void> copy_asset(IFileSystem &a_files, const Path &a_source, const Path &a_target)
{
    const auto extension = folded(a_source.extension());
    if (extension == ".cuetable" || extension == ".cuenodes")
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.copy_reimport_required"});
    }
    const bool hasTextId = extension == ".cuemat" || extension == ".cuefx" || extension == ".cuemeta" ||
                           extension == ".cuesound";
    if (!hasTextId && extension != ".cuemodel" && extension != ".cuescene" && extension != ".cueprefab")
    {
        return a_files.copy_file(a_source, a_target, false);
    }
    auto id = create_windows_uuid();
    if (!id.has_value())
    {
        return Result<void>::failure(*id.try_error());
    }
    if (extension == ".cuemodel")
    {
        auto model = read_model_asset(a_files, a_source);
        if (!model.has_value())
        {
            return Result<void>::failure(*model.try_error());
        }
        model.try_value()->asset.assetId = id.take_value();
        auto bytes = encode_model_asset(model.try_value()->asset, model.try_value()->mesh);
        return bytes.has_value() ? a_files.write_all(a_target, *bytes.try_value())
                                 : Result<void>::failure(*bytes.try_error());
    }
    auto text = [&]() -> Result<std::string>
    {
        if (extension == ".cueprefab")
        {
            auto prefab = Prefab::load(a_files, a_source);
            if (!prefab.has_value())
            {
                return Result<std::string>::failure(*prefab.try_error());
            }
            auto descriptor = prefab.try_value()->objects().descriptor();
            descriptor.sceneId = *id.try_value();
            auto copy = Prefab::compose(std::move(descriptor));
            return copy.has_value() ? copy.try_value()->serialize() : Result<std::string>::failure(*copy.try_error());
        }
        if (extension == ".cuescene")
        {
            auto scene = Scene::load(a_files, a_source);
            if (!scene.has_value())
            {
                return Result<std::string>::failure(*scene.try_error());
            }
            auto descriptor = scene.try_value()->descriptor();
            descriptor.sceneId = *id.try_value();
            auto copy = Scene::create(std::move(descriptor));
            return copy.has_value() ? copy.try_value()->serialize() : Result<std::string>::failure(*copy.try_error());
        }
        auto bytes = a_files.read_all(a_source);
        if (!bytes.has_value())
        {
            return Result<std::string>::failure(*bytes.try_error());
        }
        std::string body(reinterpret_cast<const char *>(bytes.try_value()->data()), bytes.try_value()->size());
        const auto field = body.find("\nassetId=");
        const auto begin = field == std::string::npos ? field : field + std::string_view("\nassetId=").size();
        auto end = body.find('\n', begin);
        if (end != std::string::npos && end > begin && body[end - 1] == '\r')
        {
            --end;
        }
        if (begin == std::string::npos || end == std::string::npos ||
            !is_valid_asset_id(std::string_view(body).substr(begin, end - begin)))
        {
            return Result<std::string>::failure({ErrorCategory::InvalidArgument, "EditorAssets.copy_asset_id"});
        }
        body.replace(begin, end - begin, *id.try_value());
        return Result<std::string>::success(std::move(body));
    }();
    return text.has_value() ? a_files.write_all(a_target, std::as_bytes(std::span(*text.try_value())))
                            : Result<void>::failure(*text.try_error());
}

/// @brief Directory 内の全候補を検証し、検証済みの作成内容だけを Rollback に記録する
[[nodiscard]] Result<void> copy_tree(IFileSystem &a_files, const Path &a_source, const Path &a_target,
                                     std::vector<Path> &a_created, std::size_t a_depth)
{
    if (a_depth == 64)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.copy_depth"});
    }
    auto info = safe_stat(a_files, a_source, false);
    if (!info.has_value() || !*info.try_value())
    {
        return Result<void>::failure(info.has_value() ? Error{ErrorCategory::InvalidArgument, "EditorAssets.missing"}
                                                       : *info.try_error());
    }
    // a_target は一意に作成した Stage 内だけを指す
    a_created.push_back(a_target);
    if ((**info.try_value()).type == FileType::Regular)
    {
        return copy_asset(a_files, a_source, a_target);
    }
    auto directory = a_files.create_directories(a_target);
    if (!directory.has_value())
    {
        return directory;
    }
    auto entries = a_files.list_directory(a_source);
    if (!entries.has_value())
    {
        return Result<void>::failure(*entries.try_error());
    }
    for (const auto &entry : *entries.try_value())
    {
        auto target = a_target.join(entry.filename());
        if (!target.has_value() || !valid_segment(entry.filename()))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.copy_name"});
        }
        auto copied = copy_tree(a_files, entry, *target.try_value(), a_created, a_depth + 1);
        if (!copied.has_value())
        {
            return copied;
        }
    }
    return Result<void>::success();
}

using Transfers = std::vector<std::pair<Path, Path>>;

/// @brief 本体と Texture 等に隣接する File を一組として扱う
[[nodiscard]] Result<Transfers> transfers(IFileSystem &a_files, const Path &a_source, const Path &a_target,
                                          FileType a_type)
{
    Transfers result{{a_source, a_target}};
    if (a_type == FileType::Regular)
    {
        const auto sourceMeta = a_source.parent().join(a_source.filename() + ".cuemeta");
        const auto targetMeta = a_target.parent().join(a_target.filename() + ".cuemeta");
        if (!sourceMeta.has_value() || !targetMeta.has_value())
        {
            return Result<Transfers>::failure({ErrorCategory::InvalidArgument, "EditorAssets.metadata_path"});
        }
        auto meta = safe_stat(a_files, *sourceMeta.try_value(), false);
        if (!meta.has_value())
        {
            return Result<Transfers>::failure(*meta.try_error());
        }
        if (*meta.try_value())
        {
            if ((**meta.try_value()).type != FileType::Regular)
            {
                return Result<Transfers>::failure({ErrorCategory::InvalidArgument, "EditorAssets.metadata_kind"});
            }
            result.emplace_back(*sourceMeta.try_value(), *targetMeta.try_value());
        }
    }
    return Result<Transfers>::success(std::move(result));
}

/// @brief File を上書きせず公開し、終端で Catalog が読める場合だけ変更を確定する
[[nodiscard]] Result<void> relocate(IFileSystem &a_files, const Path &a_content, const Transfers &a_transfers)
{
    // 付属 File を含む全移動先を先に確認し、通常の衝突は FileSystem を変更せずに報告する
    for (const auto &transfer : a_transfers)
    {
        auto target = safe_stat(a_files, transfer.second, false);
        if (!target.has_value() || *target.try_value())
        {
            return Result<void>::failure(target.has_value()
                ? Error{ErrorCategory::InvalidArgument, "EditorAssets.destination_exists"} : *target.try_error());
        }
    }
    std::unordered_map<std::string, bool> previousTableSources;
    if (auto previous = AssetCatalog::load(a_files, a_content); previous.has_value())
    {
        for (const auto &table : previous.try_value()->tables())
        {
            const auto original = safe_stat(a_files, table.source, true);
            previousTableSources.emplace(table.assetId,
                original.has_value() && *original.try_value() && (**original.try_value()).type == FileType::Regular);
        }
    }
    std::size_t completed = 0;
    std::optional<Error> failure;
    try
    {
        for (const auto &[from, to] : a_transfers)
        {
            auto moved = a_files.rename(from, to);
            if (!moved.has_value())
            {
                failure = *moved.try_error();
                break;
            }
            ++completed;
        }
        if (!failure)
        {
            auto checked = AssetCatalog::load(a_files, a_content);
            if (!checked.has_value())
            {
                failure = *checked.try_error();
            }
            else
            {
                // Table 定義の本文は CSV がなくても読めるため、正常だった参照だけを個別に再検証する
                for (const auto &table : checked.try_value()->tables())
                {
                    const auto previous = previousTableSources.find(table.assetId);
                    if (previous != previousTableSources.end() && !previous->second)
                    {
                        continue;
                    }
                    const auto source = safe_stat(a_files, table.source, true);
                    if (!source.has_value() || !*source.try_value() || (**source.try_value()).type != FileType::Regular)
                    {
                        failure = Error{ErrorCategory::InvalidArgument, "EditorAssets.table_source:" + table.source.utf8()};
                        break;
                    }
                }
                if (!failure)
                {
                    return Result<void>::success();
                }
            }
        }
    }
    catch (...)
    {
        failure = Error{ErrorCategory::PlatformFailure, "EditorAssets.relocate"};
    }
    while (completed != 0)
    {
        const auto &[from, to] = a_transfers[--completed];
        auto reversed = a_files.rename(to, from);
        if (!reversed.has_value())
        {
            failure->operation += " (rollback: " + reversed.try_error()->operation + ')';
        }
    }
    return Result<void>::failure(std::move(*failure));
}

/// @brief Project 内だけから Trash の信頼できる復元先を読み出す
[[nodiscard]] Result<std::string> read_trash_manifest(IFileSystem &a_files, const Path &a_entry)
{
    const auto file = a_entry.join(k_manifest);
    if (!file.has_value())
    {
        return Result<std::string>::failure(*file.try_error());
    }
    auto info = safe_stat(a_files, *file.try_value(), false);
    if (!info.has_value() || !*info.try_value() || (**info.try_value()).type != FileType::Regular)
    {
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "EditorAssets.trash_manifest"});
    }
    auto bytes = a_files.read_all(*file.try_value(), k_maxRelativePathBytes);
    if (!bytes.has_value())
    {
        return Result<std::string>::failure(*bytes.try_error());
    }
    return Result<std::string>::success(
        std::string(reinterpret_cast<const char *>(bytes.try_value()->data()), bytes.try_value()->size()));
}
} // namespace

Result<void> edit_asset_workspace(IFileSystem &a_files, const Project &a_project, const SceneDocument &a_document,
                                  EditorAssetOperation a_operation, const Path &a_source,
                                  std::string_view a_destination, std::span<const EditorDocumentLocation> a_trail)
{
    try
    {
        const auto &content = a_project.content_directory();
        if (a_operation == EditorAssetOperation::CreateFolder)
        {
            if (!contains(content, a_source) || !valid_segment(a_destination))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.folder_name"});
            }
            const auto target = a_source.join(a_destination);
            if (!target.has_value())
            {
                return Result<void>::failure(*target.try_error());
            }
            auto info = safe_stat(a_files, *target.try_value(), false);
            if (!info.has_value() || *info.try_value())
            {
                return Result<void>::failure(info.has_value()
                    ? Error{ErrorCategory::InvalidArgument, "EditorAssets.destination_exists"} : *info.try_error());
            }
            return a_files.create_directories(*target.try_value());
        }
        auto trash = a_project.root().join(k_trashDirectory);
        if (!trash.has_value())
        {
            return Result<void>::failure(*trash.try_error());
        }
        if (a_operation == EditorAssetOperation::Restore)
        {
            if (!is_valid_asset_id(a_destination))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.trash_id"});
            }
            const auto entry = trash.try_value()->join(a_destination);
            auto original = read_trash_manifest(a_files, *entry.try_value());
            if (!original.has_value())
            {
                return Result<void>::failure(*original.try_error());
            }
            auto target = workspace_path(content, *original.try_value());
            if (!target.has_value())
            {
                return Result<void>::failure(*target.try_error());
            }
            const auto payload = entry.try_value()->join(k_payloadDirectory);
            const auto from = payload.try_value()->join(target.try_value()->filename());
            auto info = safe_stat(a_files, *from.try_value(), false);
            if (!info.has_value() || !*info.try_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.trash_missing"});
            }
            auto plan = transfers(a_files, *from.try_value(), *target.try_value(), (**info.try_value()).type);
            if (!plan.has_value())
            {
                return Result<void>::failure(*plan.try_error());
            }
            auto restored = relocate(a_files, content, *plan.try_value());
            if (restored.has_value())
            {
                // 本体の復元が確定した後に、小さな管理 File と空 Directory だけを片付ける
                const auto manifest = entry.try_value()->join(k_manifest);
                if (manifest.has_value())
                {
                    (void)a_files.remove(*manifest.try_value());
                }
                (void)a_files.remove(*payload.try_value());
                (void)a_files.remove(*entry.try_value());
            }
            return restored;
        }
        if (!contains(content, a_source) || contains(a_source, content) ||
            folded(a_source.extension()) == ".cuemeta" || folded(a_source.extension()) == ".cuenodes")
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.source"});
        }
        const bool isCopy = a_operation == EditorAssetOperation::Copy;
        const auto *startup = a_project.startup_scene_file();
        const auto *open = a_document.file();
        // 戻り先の原本とその親ディレクトリも、編集中の文書と同様に移動や削除から保護する
        if (!isCopy &&
            ((startup && contains(a_source, *startup)) || (open && contains(a_source, *open)) ||
             std::ranges::any_of(a_trail, [&](const auto &a_location) { return contains(a_source, a_location.file); })))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.scene_in_use"});
        }
        auto info = safe_stat(a_files, a_source, false);
        if (!info.has_value() || !*info.try_value())
        {
            return Result<void>::failure(info.has_value() ? Error{ErrorCategory::InvalidArgument, "EditorAssets.missing"}
                                                           : *info.try_error());
        }
        if (a_operation == EditorAssetOperation::Rename && !valid_segment(a_destination))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.destination_name"});
        }
        const auto type = (**info.try_value()).type;
        const bool isTrash = a_operation == EditorAssetOperation::Trash;
        Path entry;
        Path payload;
        std::vector<Path> created;
        if (isCopy || isTrash)
        {
            auto id = create_windows_uuid();
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            auto entryPath = trash.try_value()->join(*id.try_value());
            if (!entryPath.has_value())
            {
                return Result<void>::failure(*entryPath.try_error());
            }
            entry = entryPath.take_value();
            auto payloadPath = entry.join(k_payloadDirectory);
            if (!payloadPath.has_value())
            {
                return Result<void>::failure(*payloadPath.try_error());
            }
            payload = payloadPath.take_value();
            auto check = safe_stat(a_files, payload, true);
            if (!check.has_value() || *check.try_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "EditorAssets.trash_path"});
            }
            auto directory = a_files.create_directories(payload);
            if (!directory.has_value())
            {
                return directory;
            }
        }
        auto destination = isTrash ? payload.join(a_source.filename())
            : a_operation == EditorAssetOperation::Rename ? a_source.parent().join(a_destination)
                                                           : workspace_path(content, a_destination);
        if (!destination.has_value())
        {
            return Result<void>::failure(*destination.try_error());
        }
        const auto &target = *destination.try_value();
        if ((!isTrash && (!contains(content, target) || contains(a_source, target))) ||
            (type == FileType::Regular && folded(a_source.extension()) != folded(target.extension())))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorAssets.destination_kind"});
        }
        if (isTrash)
        {
            const auto relative = a_source.utf8().substr(content.utf8().size() + 1);
            const auto manifest = entry.join(k_manifest);
            auto written = a_files.write_all(*manifest.try_value(), std::as_bytes(std::span(relative)));
            if (!written.has_value())
            {
                return written;
            }
        }
        auto plan = transfers(a_files, a_source, target, type);
        if (!plan.has_value())
        {
            return Result<void>::failure(*plan.try_error());
        }
        if (!isCopy)
        {
            return relocate(a_files, content, *plan.try_value());
        }
        Transfers staged;
        Result<void> outcome = Result<void>::success();
        for (const auto &[from, to] : *plan.try_value())
        {
            auto stage = payload.join(to.filename());
            if (!stage.has_value())
            {
                return Result<void>::failure(*stage.try_error());
            }
            outcome = copy_tree(a_files, from, *stage.try_value(), created, 0);
            if (!outcome.has_value())
            {
                break;
            }
            staged.emplace_back(stage.take_value(), to);
        }
        if (outcome.has_value())
        {
            outcome = relocate(a_files, content, staged);
        }
        // この操作だけが確保した Stage を子から回収する。既存 Content には触れない
        for (const auto &path : std::views::reverse(created))
        {
            (void)a_files.remove(path);
        }
        (void)a_files.remove(payload);
        (void)a_files.remove(entry);
        return outcome;
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EditorAssets.workspace"});
    }
}

Result<std::vector<EditorAssetTrashEntry>> scan_asset_trash(IFileSystem &a_files, const Project &a_project)
{
    using TrashResult = Result<std::vector<EditorAssetTrashEntry>>;
    const auto root = a_project.root().join(k_trashDirectory);
    if (!root.has_value())
    {
        return TrashResult::failure(*root.try_error());
    }
    auto info = safe_stat(a_files, *root.try_value(), true);
    if (!info.has_value())
    {
        return TrashResult::failure(*info.try_error());
    }
    if (!*info.try_value())
    {
        return TrashResult::success({});
    }
    auto entries = a_files.list_directory(*root.try_value());
    if (!entries.has_value())
    {
        return TrashResult::failure(*entries.try_error());
    }
    std::vector<EditorAssetTrashEntry> result;
    for (const auto &entry : *entries.try_value())
    {
        const auto id = entry.filename();
        if (!is_valid_asset_id(id))
        {
            continue;
        }
        auto original = read_trash_manifest(a_files, entry);
        if (!original.has_value())
        {
            continue;
        }
        const auto target = workspace_path(a_project.content_directory(), *original.try_value());
        if (!target.has_value())
        {
            continue;
        }
        const auto payload = entry.join(k_payloadDirectory);
        const auto from = payload.try_value()->join(target.try_value()->filename());
        const auto file = from.has_value() ? safe_stat(a_files, *from.try_value(), false)
                                           : Result<std::optional<FileInfo>>::failure(*from.try_error());
        if (file.has_value() && *file.try_value())
        {
            result.push_back({id, original.take_value()});
        }
    }
    std::ranges::sort(result, {}, &EditorAssetTrashEntry::original);
    return TrashResult::success(std::move(result));
}
} // namespace cue
