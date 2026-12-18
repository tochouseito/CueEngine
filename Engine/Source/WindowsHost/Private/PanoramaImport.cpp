#include <WindowsHost/PanoramaImport.h>

#include <algorithm>
#include <new>
#include <string>
#include <utility>

#include <Assets/PanoramaCubemap.h>
#include <Platform/FileSystem.h>

#include "PanoramaSource.h"

namespace cue
{
namespace
{
constexpr std::size_t k_maxSourceBytes = 64u * 1024u * 1024u;

/// @brief OS の Locale に関係なくファイル拡張子を比較する
std::string panorama_extension(const Path &a_source)
{
    auto extension = a_source.extension();
    std::ranges::transform(extension, extension.begin(), [](char a_value)
    {
        return a_value >= 'A' && a_value <= 'Z' ? static_cast<char>(a_value + ('a' - 'A')) : a_value;
    });
    return extension;
}

/// @brief Source と同じ Directory に出力する前に、全ての親と元画像の種類を確認する
Result<void> validate_import_source(IFileSystem &a_files, const Path &a_root, const Path &a_source)
{
    const auto &root = a_root.utf8();
    const auto prefix = root.ends_with('/') ? root : root + '/';
    if (!a_root.is_absolute() || !a_source.is_absolute() || !a_source.utf8().starts_with(prefix) ||
        a_source.utf8() == root)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Cubemap.outside_content"});
    }
    for (auto path = a_source.parent();; path = path.parent())
    {
        const auto stat = a_files.stat(path);
        if (!stat.has_value())
        {
            return Result<void>::failure(*stat.try_error());
        }
        if (!*stat.try_value() || (*stat.try_value())->type != FileType::Directory)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Cubemap.source_directory"});
        }
        if (path.utf8() == root)
        {
            break;
        }
    }
    const auto stat = a_files.stat(a_source);
    if (!stat.has_value())
    {
        return Result<void>::failure(*stat.try_error());
    }
    if (!*stat.try_value() || (*stat.try_value())->type != FileType::Regular)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Cubemap.source_file"});
    }
    return Result<void>::success();
}

/// @brief 今回生成した一時 File または DDS を取り除き、失敗時も元の診断を保つ
Result<TextureAsset> rollback_import(IFileSystem &a_files, const Path &a_file, Error a_error)
{
    const auto removed = a_files.remove(a_file);
    if (!removed.has_value())
    {
        a_error.operation += " / " + removed.try_error()->operation;
    }
    return Result<TextureAsset>::failure(std::move(a_error));
}

/// @brief 変換済み DDS を原子的に公開し、通常の Texture と共通の永続 ID を設定する
Result<TextureAsset> register_cubemap(IFileSystem &a_files, const Path &a_root, const Path &a_destination,
                                      std::string_view a_assetId, const TextureData &a_cube)
{
    using importResult = Result<TextureAsset>;
    const auto exists = a_files.exists(a_destination);
    if (!exists.has_value())
    {
        return importResult::failure(*exists.try_error());
    }
    if (*exists.try_value())
    {
        return importResult::failure({ErrorCategory::InvalidState, "Cubemap.destination_exists"});
    }
    auto temporary = a_destination.parent().join(a_destination.filename() + '.' + std::string(a_assetId) + ".tmp");
    if (!temporary.has_value())
    {
        return importResult::failure(*temporary.try_error());
    }
    const auto bytes = encode_texture_dds(a_cube);
    if (!bytes.has_value())
    {
        return importResult::failure(*bytes.try_error());
    }
    const auto saved = a_files.replace_file(*temporary.try_value(), *bytes.try_value());
    if (!saved.has_value())
    {
        return importResult::failure(*saved.try_error());
    }
    const auto moved = a_files.rename(*temporary.try_value(), a_destination);
    if (!moved.has_value())
    {
        return rollback_import(a_files, *temporary.try_value(), *moved.try_error());
    }
    auto registered = import_texture(a_files, a_root, a_destination, a_assetId, a_cube.colorSpace);
    if (!registered.has_value())
    {
        return rollback_import(a_files, a_destination, *registered.try_error());
    }
    return registered;
}
} // namespace

bool is_panorama_source(const Path &a_source)
{
    const auto extension = panorama_extension(a_source);
    return extension == ".hdr" || extension == ".png" || extension == ".jpg" || extension == ".jpeg";
}

Result<TextureAsset> import_panorama_cubemap(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                           std::string_view a_assetId)
{
    using importResult = Result<TextureAsset>;
    try
    {
        if (!is_valid_asset_id(a_assetId) || !is_panorama_source(a_source))
        {
            return importResult::failure({ErrorCategory::InvalidArgument, "Cubemap.import_arguments"});
        }
        const auto valid = validate_import_source(a_files, a_contentRoot, a_source);
        if (!valid.has_value())
        {
            return importResult::failure(*valid.try_error());
        }
        auto destination = a_source.parent().join(a_source.stem() + ".cubemap.dds");
        if (!destination.has_value())
        {
            return importResult::failure(*destination.try_error());
        }
        auto bytes = a_files.read_all(a_source, k_maxSourceBytes);
        if (!bytes.has_value())
        {
            return importResult::failure(*bytes.try_error());
        }

        const auto extension = panorama_extension(a_source);
        if (extension == ".hdr")
        {
            auto cube = make_panorama_cubemap(*bytes.try_value());
            return cube.has_value()
                ? register_cubemap(a_files, a_contentRoot, *destination.try_value(), a_assetId, *cube.try_value())
                : importResult::failure(*cube.try_error());
        }
        auto panorama = detail::decode_panorama_ldr({{}, a_source, TextureColorSpace::Srgb}, *bytes.try_value(),
                                                   extension != ".png");
        if (!panorama.has_value())
        {
            return importResult::failure(*panorama.try_error());
        }
        auto cube = make_panorama_cubemap(*panorama.try_value());
        return cube.has_value()
            ? register_cubemap(a_files, a_contentRoot, *destination.try_value(), a_assetId, *cube.try_value())
            : importResult::failure(*cube.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return importResult::failure({ErrorCategory::PlatformFailure, "Cubemap.import_allocation"});
    }
}
} // namespace cue
