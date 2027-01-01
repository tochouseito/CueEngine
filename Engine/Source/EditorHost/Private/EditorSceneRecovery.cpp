#include "EditorSceneRecovery.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

#include <Editor/SceneDocument.h>
#include <Foundation/Uuid.h>
#include <Platform/FileSystem.h>
#include <Project/Project.h>
#include <Scene/Prefab.h>

namespace cue
{
namespace
{
constexpr std::string_view k_magic = "CueSceneRecovery 1";
constexpr std::size_t k_headerLimit = 128 * 1024;
using RecoveryResult = Result<std::pair<Scene, std::optional<Path>>>;

/// @brief 存在する祖先がすべて Directory の場合だけ復旧先を利用する
[[nodiscard]] Result<Path> recovery_file(IFileSystem &a_files, const Project &a_project, std::string_view a_slot)
{
    if (!a_slot.empty() && !is_valid_uuid_text(a_slot))
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "EditorRecovery.slot"});
    }
    // 空の ID は旧バージョンの単一ファイルだけに対応する
    auto file = a_project.root().join("Intermediate/Editor/Scene" + std::string(a_slot) + ".cuerecovery");
    if (!file.has_value())
    {
        return file;
    }
    for (auto path = *file.try_value();; path = path.parent())
    {
        auto info = a_files.stat(path);
        if (!info.has_value())
        {
            return Result<Path>::failure(*info.try_error());
        }
        const auto expected = path.utf8() == file.try_value()->utf8() ? FileType::Regular : FileType::Directory;
        if (*info.try_value() && (**info.try_value()).type != expected)
        {
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "EditorRecovery.file_kind"});
        }
        if (path.utf8() == path.parent().utf8())
        {
            return file;
        }
    }
}

/// @brief 上限付き UTF-8 Header を順に読む。Scene 本文は加工しない
[[nodiscard]] std::optional<std::string_view> take_line(std::string_view &a_input)
{
    const auto end = a_input.find('\n');
    if (end == std::string_view::npos || end >= k_headerLimit)
    {
        return std::nullopt;
    }
    const auto line = a_input.substr(0, end);
    a_input.remove_prefix(end + 1);
    return line;
}

/// @brief Header の数値に未知の後続データを認めない
template <typename T>
[[nodiscard]] bool parse_number(std::string_view a_text, T &a_value)
{
    const auto *end = a_text.data() + a_text.size();
    const auto parsed = std::from_chars(a_text.data(), end, a_value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief 編集開始時の正本と復旧時の正本を比較するための安定した Fingerprint を返す
[[nodiscard]] std::uint64_t scene_fingerprint(std::string_view a_text) noexcept
{
    auto hash = std::uint64_t{14695981039346656037ull};
    for (const auto character : a_text)
    {
        hash ^= static_cast<unsigned char>(character);
        hash *= 1099511628211ull;
    }
    return hash;
}

/// @brief 変更されていない通常 File だけを保存先として引き継ぐ
[[nodiscard]] std::optional<Path> original_scene(IFileSystem &a_files, const Project &a_project,
                                                 std::string_view a_path, std::size_t a_size, std::uint64_t a_hash,
                                                 std::string *a_savedText, std::string_view a_basePlacement)
{
    auto path = Path::create(a_path);
    const auto &root = a_project.content_directory().utf8();
    if (!path.has_value() || !path.try_value()->is_absolute() || (path.try_value()->extension() != ".cuescene" && path.try_value()->extension() != ".cueprefab") ||
        !path.try_value()->utf8().starts_with(root + '/'))
    {
        return std::nullopt;
    }
    for (auto parent = path.try_value()->parent();; parent = parent.parent())
    {
        auto directory = a_files.stat(parent);
        if (!directory.has_value() || !*directory.try_value() || (**directory.try_value()).type != FileType::Directory)
        {
            return std::nullopt;
        }
        if (parent.utf8() == parent.parent().utf8())
        {
            break;
        }
    }
    const auto info = a_files.stat(*path.try_value());
    if (!info.has_value() || !*info.try_value() || (**info.try_value()).type != FileType::Regular)
    {
        return std::nullopt;
    }
    auto loadBaseline = [&]() -> Result<std::string>
    {
        if (path.try_value()->extension() == ".cueprefab")
        {
            const auto previous = Prefab::load(a_files, *path.try_value());
            if (previous.has_value() &&
                previous.try_value()->objects().descriptor().prefabBasePlacementId != a_basePlacement)
            {
                return Result<std::string>::failure({ErrorCategory::InvalidState, "EditorRecovery.base_changed"});
            }
            return previous.has_value() ? previous.try_value()->objects().serialize()
                                        : Result<std::string>::failure(*previous.try_error());
        }
        const auto previous = Scene::load(a_files, *path.try_value());
        return previous.has_value() ? previous.try_value()->serialize()
                                    : Result<std::string>::failure(*previous.try_error());
    };
    auto baseline = loadBaseline();
    if (!baseline.has_value() || baseline.try_value()->size() != a_size ||
        scene_fingerprint(*baseline.try_value()) != a_hash)
    {
        return std::nullopt;
    }
    if (a_savedText)
    {
        *a_savedText = baseline.take_value();
    }
    return path.take_value();
}
} // namespace

Result<std::vector<std::pair<std::string, std::string>>> list_scene_recoveries(
    IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead)
{
    using entries = std::vector<std::pair<std::string, std::string>>;
    using result = Result<entries>;
    auto legacy = recovery_file(a_files, a_project, {});
    if (!legacy.has_value())
    {
        return result::failure(*legacy.try_error());
    }
    const auto folder = legacy.try_value()->parent();
    const auto present = a_files.exists(folder);
    if (!present.has_value() || !*present.try_value())
    {
        return present.has_value() ? result::success({}) : result::failure(*present.try_error());
    }
    const auto files = a_files.list_directory(folder);
    if (!files.has_value())
    {
        return result::failure(*files.try_error());
    }
    entries found;
    for (const auto &path : *files.try_value())
    {
        const auto stem = path.stem();
        if (path.extension() != ".cuerecovery" || !stem.starts_with("Scene"))
        {
            continue;
        }
        auto slot = stem.substr(5);
        if (!slot.empty() && !is_valid_uuid_text(slot))
        {
            continue;
        }
        // 記録の本文をすべて展開せず、復旧候補のヘッダだけを読む
        auto match = has_scene_recovery(a_files, a_project, a_gitHead, slot);
        if (!match.has_value() || !*match.try_value())
        {
            continue;
        }
        auto opened = a_files.open(path);
        if (!opened.has_value())
        {
            continue;
        }
        std::string header(k_headerLimit, '\0');
        auto size = (*opened.try_value())->read(std::as_writable_bytes(std::span(header)));
        if (!size.has_value())
        {
            continue;
        }
        std::string_view text(header.data(), *size.try_value());
        for (unsigned i = 0; i < 3; ++i)
        {
            (void)take_line(text);
        }
        auto source = take_line(text);
        const auto name = source && !source->empty() ? source->substr(source->find_last_of('/') + 1) : "Untitled";
        found.emplace_back(slot, std::string(name) + (slot.empty() ? "" : " (" + slot.substr(0, 8) + ")"));
    }
    std::ranges::sort(found);
    return result::success(std::move(found));
}

Result<bool> has_scene_recovery(IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead, std::string_view a_slot)
{
    auto file = recovery_file(a_files, a_project, a_slot);
    if (!file.has_value())
    {
        return Result<bool>::failure(*file.try_error());
    }
    auto present = a_files.exists(*file.try_value());
    if (!present.has_value() || !*present.try_value())
    {
        return present;
    }
    // Branch 切替後の編集に以前の Branch の内容を混ぜない
    auto opened = a_files.open(*file.try_value());
    if (!opened.has_value())
    {
        return Result<bool>::failure(*opened.try_error());
    }
    const std::string prefix = std::string(k_magic) + '\n' + a_project.descriptor().projectId + '\n' +
                               std::string(a_gitHead) + '\n';
    std::string header(prefix.size(), '\0');
    auto read = (*opened.try_value())->read(std::as_writable_bytes(std::span(header)));
    return read.has_value() ? Result<bool>::success(*read.try_value() == header.size() && header == prefix)
                            : Result<bool>::failure(*read.try_error());
}

Result<void> write_scene_recovery(IFileSystem &a_files, const Project &a_project, const SceneDocument &a_document,
                                   std::string_view a_gitHead, std::string_view a_slot)
{
    auto file = recovery_file(a_files, a_project, a_slot);
    if (!file.has_value())
    {
        return Result<void>::failure(*file.try_error());
    }
    // Variant の継承元は通常の Scene 形式に含まれない。復旧本文だけに原本の形式を使う
    const auto capture = [&]() -> Result<std::string>
    {
        const auto &scene = a_document.scene();
        if (!a_document.is_prefab() || scene.descriptor().prefabBasePlacementId.empty())
        {
            return scene.serialize();
        }
        const auto prefab = Prefab::compose(scene.descriptor());
        return prefab.has_value() ? prefab.try_value()->serialize() : Result<std::string>::failure(*prefab.try_error());
    };
    auto scene = capture();
    if (!scene.has_value())
    {
        return Result<void>::failure(*scene.try_error());
    }
    std::string_view originalPath;
    if (const auto *path = a_document.file(); path && path->utf8().find_first_of("\r\n") == std::string::npos)
    {
        originalPath = path->utf8();
    }
    const auto baseline = a_document.saved_text();
    std::string bytes = std::string(k_magic) + '\n' + a_project.descriptor().projectId + '\n' +
                        std::string(a_gitHead) + '\n' + std::string(originalPath) + '\n' +
                        std::to_string(baseline.size()) + '\n' + std::to_string(scene_fingerprint(baseline)) + '\n';
    bytes += *scene.try_value();
    auto directory = a_files.create_directories(file.try_value()->parent());
    if (!directory.has_value())
    {
        return directory;
    }
    auto written = a_files.replace_file(*file.try_value(), std::as_bytes(std::span(bytes)));
    return written.has_value() ? Result<void>::success() : Result<void>::failure(*written.try_error());
}

RecoveryResult read_scene_recovery(IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead,
                                   std::string_view a_slot, std::string *a_savedText)
{
    auto file = recovery_file(a_files, a_project, a_slot);
    if (!file.has_value())
    {
        return RecoveryResult::failure(*file.try_error());
    }
    auto bytes = a_files.read_all(*file.try_value(), Scene::k_maxFileBytes + k_headerLimit);
    if (!bytes.has_value())
    {
        return RecoveryResult::failure(*bytes.try_error());
    }
    std::string_view text(reinterpret_cast<const char *>(bytes.try_value()->data()), bytes.try_value()->size());
    const auto magic = take_line(text);
    const auto project = take_line(text);
    const auto branch = take_line(text);
    const auto originalPath = take_line(text);
    const auto size = take_line(text);
    const auto hash = take_line(text);
    std::size_t baselineSize = 0;
    std::uint64_t baselineHash = 0;
    if (magic != k_magic || project != a_project.descriptor().projectId || branch != a_gitHead ||
        !originalPath || !size || !hash || !parse_number(*size, baselineSize) || !parse_number(*hash, baselineHash))
    {
        return RecoveryResult::failure({ErrorCategory::InvalidArgument, "EditorRecovery.header"});
    }
    if (originalPath->ends_with(".cueprefab") && text.starts_with("prefabVersion="))
    {
        auto prefab = Prefab::parse(text);
        if (!prefab.has_value())
        {
            return RecoveryResult::failure(*prefab.try_error());
        }
        auto descriptor = prefab.try_value()->objects().descriptor();
        auto path = original_scene(a_files, a_project, *originalPath, baselineSize, baselineHash, a_savedText,
                                   descriptor.prefabBasePlacementId);
        if (!path)
        {
            // 原本が差し替わった場合は既存の別 Scene への復旧を維持する。値と配置の対応は残す
            descriptor.prefabBasePlacementId.clear();
        }
        auto recovered = Scene::create(std::move(descriptor));
        if (!recovered.has_value())
        {
            return RecoveryResult::failure(*recovered.try_error());
        }
        return RecoveryResult::success({recovered.take_value(), std::move(path)});
    }
    auto scene = Scene::parse(text);
    if (!scene.has_value())
    {
        return RecoveryResult::failure(*scene.try_error());
    }
    return RecoveryResult::success({scene.take_value(), original_scene(a_files, a_project, *originalPath, baselineSize,
                                                                       baselineHash, a_savedText, {})});
}

Result<void> remove_scene_recovery(IFileSystem &a_files, const Project &a_project, std::string_view a_slot)
{
    auto file = recovery_file(a_files, a_project, a_slot);
    if (!file.has_value())
    {
        return Result<void>::failure(*file.try_error());
    }
    auto removed = a_files.remove(*file.try_value());
    return removed.has_value() ? Result<void>::success() : Result<void>::failure(*removed.try_error());
}
} // namespace cue
