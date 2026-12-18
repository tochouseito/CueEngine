#include "EditorSceneRecovery.h"

#include <charconv>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

#include <Editor/SceneDocument.h>
#include <Platform/FileSystem.h>
#include <Project/Project.h>

namespace cue
{
namespace
{
constexpr std::string_view k_magic = "CueSceneRecovery 1";
constexpr std::size_t k_headerLimit = 128 * 1024;
using RecoveryResult = Result<std::pair<Scene, std::optional<Path>>>;

/// @brief 存在する祖先がすべて Directory の場合だけ復旧先を利用する
[[nodiscard]] Result<Path> recovery_file(IFileSystem &a_files, const Project &a_project)
{
    auto file = a_project.root().join("Intermediate/Editor/Scene.cuerecovery");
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
                                                  std::string_view a_path, std::size_t a_size, std::uint64_t a_hash)
{
    auto path = Path::create(a_path);
    const auto &root = a_project.content_directory().utf8();
    if (!path.has_value() || !path.try_value()->is_absolute() || path.try_value()->extension() != ".cuescene" ||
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
    auto previous = Scene::load(a_files, *path.try_value());
    if (!previous.has_value())
    {
        return std::nullopt;
    }
    auto baseline = previous.try_value()->serialize();
    if (!baseline.has_value() || baseline.try_value()->size() != a_size ||
        scene_fingerprint(*baseline.try_value()) != a_hash)
    {
        return std::nullopt;
    }
    return path.take_value();
}
} // namespace

Result<bool> has_scene_recovery(IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead)
{
    auto file = recovery_file(a_files, a_project);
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
                                   std::string_view a_gitHead)
{
    auto file = recovery_file(a_files, a_project);
    if (!file.has_value())
    {
        return Result<void>::failure(*file.try_error());
    }
    auto scene = a_document.scene().serialize();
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

RecoveryResult read_scene_recovery(IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead)
{
    auto file = recovery_file(a_files, a_project);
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
    auto scene = Scene::parse(text);
    if (!scene.has_value())
    {
        return RecoveryResult::failure(*scene.try_error());
    }
    return RecoveryResult::success(
        {scene.take_value(), original_scene(a_files, a_project, *originalPath, baselineSize, baselineHash)});
}

Result<void> remove_scene_recovery(IFileSystem &a_files, const Project &a_project)
{
    auto file = recovery_file(a_files, a_project);
    if (!file.has_value())
    {
        return Result<void>::failure(*file.try_error());
    }
    auto removed = a_files.remove(*file.try_value());
    return removed.has_value() ? Result<void>::success() : Result<void>::failure(*removed.try_error());
}
} // namespace cue
