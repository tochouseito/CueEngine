#include <Assets/AssetCatalog.h>

#include <algorithm>
#include <charconv>
#include <functional>
#include <mutex>
#include <new>
#include <utility>

#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>

#include "ModelAssetFormat.h"

namespace cue
{
namespace
{
constexpr std::size_t k_maxDefinitionBytes = 4096;
constexpr std::string_view k_metaExtension = ".cuemeta";
constexpr std::array<std::string_view, 5> k_textureKeys{"version", "assetId", "type", "colorSpace",
                                                      "includeInPackage"};
constexpr std::array<std::string_view, 8> k_materialKeys{"version", "assetId", "type", "baseColor",
                                                       "baseColorTexture", "metallic", "roughness",
                                                       "metallicRoughnessTexture"};
constexpr std::array<std::string_view, 1> k_legacyVersions{"1"};
constexpr std::array<std::string_view, 3> k_materialVersions{"1", "2", "3"};
constexpr std::array<std::string_view, 5> k_audioKeys{"formatVersion", "assetId", "source",
                                                    "loopStartFrame", "loopEndFrame"};
constexpr std::uint64_t k_maxAudioSize = 1024ull * 1024 * 1024;

/// @brief UTF-8 の内容を保ったまま設定値の周囲にある ASCII 空白を除く
std::string_view trim(std::string_view a_value) noexcept
{
    constexpr std::string_view spacing = " \t\r";
    const auto first = a_value.find_first_not_of(spacing);
    return first == std::string_view::npos ? std::string_view{}
                                          : a_value.substr(first, a_value.find_last_not_of(spacing) - first + 1);
}

/// @brief 許可した版の設定だけを読み、項目不足・未知項目・重複を上書きで隠さない
template <std::size_t Size>
Result<std::array<std::string_view, Size>> read_fields(std::string_view a_text,
                                                       const std::array<std::string_view, Size> &a_keys,
                                                       std::span<const std::string_view> a_versions = k_legacyVersions)
{
    using FieldsResult = Result<std::array<std::string_view, Size>>;
    if (a_text.size() > k_maxDefinitionBytes || !is_valid_utf8_text(a_text))
    {
        return FieldsResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_text"});
    }
    if (a_text.starts_with("\xef\xbb\xbf"))
    {
        a_text.remove_prefix(3);
    }
    std::array<std::string_view, Size> fields{};
    while (!a_text.empty())
    {
        const auto end = a_text.find('\n');
        const auto line = trim(a_text.substr(0, end));
        a_text = end == std::string_view::npos ? std::string_view{} : a_text.substr(end + 1);
        if (line.empty())
        {
            continue;
        }
        const auto separator = line.find('=');
        if (separator == std::string_view::npos)
        {
            return FieldsResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_line"});
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        const auto found = std::find(a_keys.begin(), a_keys.end(), key);
        if (found == a_keys.end() || value.empty())
        {
            return FieldsResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_field"});
        }
        auto &field = fields[static_cast<std::size_t>(found - a_keys.begin())];
        if (!field.empty())
        {
            return FieldsResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_field"});
        }
        field = value;
    }
    if (std::ranges::find(a_versions, fields[0]) == a_versions.end() || !is_valid_asset_id(fields[1]))
    {
        return FieldsResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.version_or_id"});
    }
    return FieldsResult::success(fields);
}

/// @brief 途中まで有効な文字列や非有限値を係数として受理しない
bool read_unit_float(std::string_view a_text, float &a_value) noexcept
{
    if (a_text.empty())
    {
        return false;
    }
    const auto *end = a_text.data() + a_text.size();
    const auto parsed = std::from_chars(a_text.data(), end, a_value, std::chars_format::general);
    return parsed.ec == std::errc{} && parsed.ptr == end && 0.0f <= a_value && a_value <= 1.0f;
}

/// @brief UI と Cook で共通に扱う線形 RGBA を有限の 0–1 値として読む
bool read_base_color(std::string_view a_list, std::array<float, 4> &a_color) noexcept
{
    for (std::size_t index = 0; index < a_color.size(); ++index)
    {
        const auto comma = a_list.find(',');
        if ((comma == std::string_view::npos) != (index + 1 == a_color.size()))
        {
            return false;
        }
        if (!read_unit_float(trim(a_list.substr(0, comma)), a_color[index]))
        {
            return false;
        }
        if (comma != std::string_view::npos)
        {
            a_list.remove_prefix(comma + 1);
        }
    }
    return true;
}

/// @brief ロケールの小数点に依存せず係数を同じ float に復元できる形で保存する
void append_float(std::string &a_text, float a_value)
{
    std::array<char, 32> number{};
    const auto converted = std::to_chars(number.data(), number.data() + number.size(), a_value);
    a_text.append(number.data(), converted.ptr);
}

/// @brief ファイル拡張子だけは大文字小文字に依存せず分類する
bool has_extension(const Path &a_path, std::string_view a_extension)
{
    const auto extension = a_path.extension();
    return std::ranges::equal(extension, a_extension, [](char a_left, char a_right)
    {
        return (a_left >= 'A' && a_left <= 'Z' ? a_left - 'A' + 'a' : a_left) == a_right;
    });
}

/// @brief FileSystem API が返す生バイトを設定 Parser が借用できる文字列にする
std::string_view bytes_as_text(std::span<const std::byte> a_bytes) noexcept
{
    return a_bytes.empty() ? std::string_view{}
                           : std::string_view(reinterpret_cast<const char *>(a_bytes.data()), a_bytes.size());
}

/// @brief 対応 Codec を拡張子から決める。Decoder の生成時に音源自身の形式も検証する
std::optional<AudioEncoding> audio_encoding(const Path &a_path)
{
    if (has_extension(a_path, ".wav"))
    {
        return AudioEncoding::WavPcm;
    }
    if (has_extension(a_path, ".ogg"))
    {
        return AudioEncoding::OggVorbis;
    }
    return std::nullopt;
}

/// @brief 任意のループ位置を十進の PCM Frame 番号として読む
bool read_loop_frame(std::string_view a_text, std::uint64_t &a_frame) noexcept
{
    if (a_text.empty())
    {
        a_frame = 0;
        return true;
    }
    const auto *end = a_text.data() + a_text.size();
    const auto parsed = std::from_chars(a_text.data(), end, a_frame);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief .cuesound の Source が解決先 Directory の内側を表す正規相対 Path か確認する
bool is_audio_source_path(const Path &a_path, std::string_view a_text) noexcept
{
    if (a_path.is_absolute() || a_path.utf8() != a_text || a_text.find_first_of("\\:") != std::string_view::npos)
    {
        return false;
    }
    while (!a_text.empty())
    {
        const auto separator = a_text.find('/');
        const auto component = a_text.substr(0, separator);
        // Windows の末尾空白や Dot の別表記で Directory の制約を迂回させない
        if (component.empty() || component.ends_with(' ') || component.ends_with('.'))
        {
            return false;
        }
        if (separator == std::string_view::npos)
        {
            break;
        }
        a_text.remove_prefix(separator + 1);
    }
    return true;
}

/// @brief Path が期待した File または Directory か検査し、OS の診断を伝える
Result<void> verify_audio_path(IFileSystem &a_files, const Path &a_path, FileType a_type)
{
    const auto info = a_files.stat(a_path);
    if (!info.has_value())
    {
        return Result<void>::failure(*info.try_error());
    }
    if (!*info.try_value() || (*info.try_value())->type != a_type)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_path:" + a_path.utf8()});
    }
    return Result<void>::success();
}

/// @brief 定義を Source と照合し、Source 内の Link と範囲外 Path を拒否する
Result<AudioAsset> parse_audio_asset(IFileSystem &a_files, const Path &a_definition,
                                    std::string_view a_text)
{
    auto fields = read_fields(a_text, k_audioKeys);
    if (!fields.has_value())
    {
        return Result<AudioAsset>::failure(*fields.try_error());
    }
    const auto &[version, id, sourceText, startText, endText] = *fields.try_value();
    const auto relative = Path::create(sourceText);
    if (!relative.has_value() || !is_audio_source_path(*relative.try_value(), sourceText))
    {
        return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_source"});
    }
    const auto encoding = audio_encoding(*relative.try_value());
    const auto base = a_definition.parent();
    auto source = base.join(*relative.try_value());
    if (!encoding || !source.has_value())
    {
        return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_source"});
    }
    AudioAsset asset{std::string(id), a_definition, source.take_value(), *encoding};
    if (!read_loop_frame(startText, asset.loopStartFrame) || !read_loop_frame(endText, asset.loopEndFrame) ||
        (asset.loopEndFrame != 0 && asset.loopStartFrame >= asset.loopEndFrame))
    {
        return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_loop"});
    }
    for (auto parent = asset.source.parent(); parent.utf8() != base.utf8(); parent = parent.parent())
    {
        const auto directory = verify_audio_path(a_files, parent, FileType::Directory);
        if (!directory.has_value())
        {
            return Result<AudioAsset>::failure(*directory.try_error());
        }
    }
    const auto valid = verify_audio_path(a_files, asset.source, FileType::Regular);
    return valid.has_value() ? Result<AudioAsset>::success(std::move(asset))
                             : Result<AudioAsset>::failure(*valid.try_error());
}

/// @brief 小さな定義だけを読み、音源を走査時に全読込しない
Result<AudioAsset> read_audio_asset(IFileSystem &a_files, const Path &a_definition)
{
    auto bytes = a_files.read_all(a_definition, k_maxDefinitionBytes);
    return bytes.has_value()
        ? parse_audio_asset(a_files, a_definition, bytes_as_text(*bytes.try_value()))
        : Result<AudioAsset>::failure(*bytes.try_error());
}

/// @brief Import と編集でループ位置を同じ定義 Schema に保存する
std::string audio_definition(const AudioAsset &a_asset, std::string_view a_source)
{
    return "formatVersion=1\nassetId=" + a_asset.assetId + "\nsource=" + std::string(a_source) +
           "\nloopStartFrame=" + std::to_string(a_asset.loopStartFrame) +
           "\nloopEndFrame=" + std::to_string(a_asset.loopEndFrame) + '\n';
}

/// @brief 開いた同期 File の Cursor と寿命を複製可能な Reader 内で管理する
struct AudioFile final
{
    std::unique_ptr<IFile> file;
    std::mutex access;
};

/// @brief 位置指定の読込を完全転送か Error として返し、取消後は結果を破棄する
Result<std::vector<std::byte>> read_audio_file(AudioFile &a_file, std::uint64_t a_size, std::uint64_t a_offset,
                                               std::size_t a_count, std::stop_token a_stop)
{
    using readResult = Result<std::vector<std::byte>>;
    if (a_offset > a_size || a_count > a_size - a_offset)
    {
        return readResult::failure({ErrorCategory::InvalidArgument, "AudioClip.range"});
    }
    try
    {
        const std::lock_guard lock(a_file.access);
        if (a_stop.stop_requested())
        {
            return readResult::failure({ErrorCategory::InvalidState, "AudioClip.cancelled"});
        }
        std::vector<std::byte> bytes(a_count);
        if (bytes.empty())
        {
            return readResult::success(std::move(bytes));
        }
        const auto seek = a_file.file->seek(static_cast<std::int64_t>(a_offset), SeekOrigin::Begin);
        if (!seek.has_value())
        {
            return readResult::failure(*seek.try_error());
        }
        if (*seek.try_value() != a_offset)
        {
            return readResult::failure({ErrorCategory::PlatformFailure, "AudioClip.seek"});
        }
        std::span remaining(bytes);
        while (!remaining.empty() && !a_stop.stop_requested())
        {
            const auto read = a_file.file->read(remaining);
            if (!read.has_value())
            {
                return readResult::failure(*read.try_error());
            }
            const auto completed = *read.try_value();
            if (completed == 0 || completed > remaining.size())
            {
                return readResult::failure({ErrorCategory::InvalidArgument, "AudioClip.truncated"});
            }
            remaining = remaining.subspan(completed);
        }
        return a_stop.stop_requested() ? readResult::failure({ErrorCategory::InvalidState, "AudioClip.cancelled"})
                                       : readResult::success(std::move(bytes));
    }
    catch (const std::bad_alloc &)
    {
        return readResult::failure({ErrorCategory::PlatformFailure, "AudioClip.allocation"});
    }
}

/// @brief Clip が参照する元データを開き、短いシグネチャのみ確認して Reader を渡す
Result<AudioClip> open_audio_file(IFileSystem &a_files, const AudioAsset &a_asset, std::stop_token a_stop)
{
    if (a_stop.stop_requested())
    {
        return Result<AudioClip>::failure({ErrorCategory::InvalidState, "AudioClip.cancelled"});
    }
    const auto regular = verify_audio_path(a_files, a_asset.source, FileType::Regular);
    if (!regular.has_value())
    {
        return Result<AudioClip>::failure(*regular.try_error());
    }
    // 読込中は同じ File を維持しつつ、Editor での別世代へのファイル置換を許可する
    auto file = a_files.open(a_asset.source, {.isDeleteShared = true});
    if (!file.has_value())
    {
        return Result<AudioClip>::failure(*file.try_error());
    }
    const auto extent = (*file.try_value())->size();
    if (!extent.has_value())
    {
        return Result<AudioClip>::failure(*extent.try_error());
    }
    const auto size = *extent.try_value();
    const auto minimum = a_asset.encoding == AudioEncoding::WavPcm ? 44u : 27u;
    if (size < minimum || size > k_maxAudioSize)
    {
        return Result<AudioClip>::failure({ErrorCategory::InvalidArgument, "AudioClip.size"});
    }
    auto source = std::make_shared<AudioFile>();
    source->file = file.take_value();
    const auto header = read_audio_file(*source, size, 0, 12, a_stop);
    if (!header.has_value())
    {
        return Result<AudioClip>::failure(*header.try_error());
    }
    const auto signature = bytes_as_text(*header.try_value());
    if (a_asset.encoding == AudioEncoding::WavPcm
            ? !signature.starts_with("RIFF") || signature.substr(8) != "WAVE"
            : !signature.starts_with("OggS"))
    {
        return Result<AudioClip>::failure({ErrorCategory::InvalidArgument, "AudioClip.signature"});
    }
    return Result<AudioClip>::success({
        a_asset.encoding, size, a_asset.loopStartFrame, a_asset.loopEndFrame,
        [source = std::move(source), size](std::uint64_t a_offset, std::size_t a_count, std::stop_token a_token)
        {
            return read_audio_file(*source, size, a_offset, a_count, a_token);
        },
    });
}

/// @brief サイドカー名から隣接する元画像を求め、型・色空間・任意の製品収録指定を照合する
Result<TextureAsset> read_texture(IFileSystem &a_files, const Path &a_meta, std::string_view a_text)
{
    auto fields = read_fields(a_text, k_textureKeys);
    if (!fields.has_value())
    {
        return Result<TextureAsset>::failure(*fields.try_error());
    }
    const auto &[version, id, type, colorSpace, includeInPackage] = *fields.try_value();
    if (type != "Texture" || (colorSpace != "sRGB" && colorSpace != "Linear") ||
        (!includeInPackage.empty() && includeInPackage != "true" && includeInPackage != "false"))
    {
        return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.texture_fields"});
    }
    auto source = a_meta.parent().join(a_meta.stem());
    if (!source.has_value() ||
        (!has_extension(*source.try_value(), ".png") && !is_dds_texture_source(*source.try_value())))
    {
        return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.texture_source_type"});
    }
    auto info = a_files.stat(*source.try_value());
    if (!info.has_value())
    {
        return Result<TextureAsset>::failure(*info.try_error());
    }
    if (!*info.try_value() || (*info.try_value())->type != FileType::Regular)
    {
        return Result<TextureAsset>::failure(
            {ErrorCategory::InvalidArgument, "AssetCatalog.texture_source_missing: " + source.try_value()->utf8()});
    }
    return Result<TextureAsset>::success({std::string(id), source.take_value(),
                                          colorSpace == "sRGB" ? TextureColorSpace::Srgb : TextureColorSpace::Linear,
                                          includeInPackage == "true"});
}

struct CatalogEntries final
{
    std::vector<TextureAsset> textures;
    std::vector<MaterialAsset> materials;
    std::vector<ModelAsset> models;
    std::vector<DataTableAsset> tables;
    std::vector<AudioAsset> audio;
};

/// @brief ID 順の索引を参照し、一時文字列を確保せず検索する
template <typename Asset>
const Asset *find_asset(const std::vector<Asset> &a_assets, std::string_view a_id) noexcept
{
    const auto found = std::ranges::lower_bound(a_assets, a_id, std::less<>{}, &Asset::assetId);
    return found != a_assets.end() && found->assetId == a_id ? &*found : nullptr;
}

/// @brief 同じ種別の ID を一意に保ち、読み取り専用検索向けに順序を確定する
template <typename Asset>
bool sort_unique_ids(std::vector<Asset> &a_assets)
{
    std::ranges::sort(a_assets, std::less<>{}, &Asset::assetId);
    return std::ranges::adjacent_find(a_assets, std::equal_to<>{}, &Asset::assetId) == a_assets.end();
}

/// @brief Content Tree の直下だけを FileSystem 越しに読む。Link はたどらない
Result<CatalogEntries> scan_catalog(IFileSystem &a_files, const Path &a_root)
{
    if (!a_root.is_absolute())
    {
        return Result<CatalogEntries>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.relative_root"});
    }
    auto rootInfo = a_files.stat(a_root);
    if (!rootInfo.has_value())
    {
        return Result<CatalogEntries>::failure(*rootInfo.try_error());
    }
    CatalogEntries values;
    // Asset を置く前の Project からも空の索引を取得できる
    if (!*rootInfo.try_value())
    {
        return Result<CatalogEntries>::success(std::move(values));
    }
    if ((*rootInfo.try_value())->type != FileType::Directory)
    {
        return Result<CatalogEntries>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_root"});
    }
    std::vector<Path> pending{a_root};
    while (!pending.empty())
    {
        auto directory = std::move(pending.back());
        pending.pop_back();
        auto entries = a_files.list_directory(directory);
        if (!entries.has_value())
        {
            return Result<CatalogEntries>::failure(*entries.try_error());
        }
        for (const auto &path : *entries.try_value())
        {
            if (path.utf8() == directory.utf8() || path.parent().utf8() != directory.utf8())
            {
                return Result<CatalogEntries>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.outside_root"});
            }
            auto stat = a_files.stat(path);
            if (!stat.has_value())
            {
                return Result<CatalogEntries>::failure(*stat.try_error());
            }
            if (!*stat.try_value() || (*stat.try_value())->type == FileType::Link)
            {
                continue;
            }
            if ((*stat.try_value())->type == FileType::Directory)
            {
                pending.push_back(path);
                continue;
            }
            if (has_extension(path, ".cuemodel"))
            {
                auto model = detail::read_model_header(a_files, path);
                if (!model.has_value())
                {
                    return Result<CatalogEntries>::failure(*model.try_error());
                }
                values.models.push_back(model.take_value());
                continue;
            }
            if (has_extension(path, ".cuetable"))
            {
                auto table = read_data_table_asset(a_files, path);
                if (!table.has_value())
                {
                    return Result<CatalogEntries>::failure(*table.try_error());
                }
                values.tables.push_back(table.take_value());
                continue;
            }
            if (has_extension(path, ".cuesound"))
            {
                auto audio = read_audio_asset(a_files, path);
                if (!audio.has_value())
                {
                    return Result<CatalogEntries>::failure(*audio.try_error());
                }
                values.audio.push_back(audio.take_value());
                continue;
            }
            const bool isMeta = has_extension(path, k_metaExtension);
            if (!isMeta && !has_extension(path, ".cuemat"))
            {
                continue;
            }
            auto bytes = a_files.read_all(path, k_maxDefinitionBytes);
            if (!bytes.has_value())
            {
                return Result<CatalogEntries>::failure(*bytes.try_error());
            }
            const auto content = bytes_as_text(*bytes.try_value());
            if (isMeta)
            {
                auto texture = read_texture(a_files, path, content);
                if (!texture.has_value())
                {
                    return Result<CatalogEntries>::failure(*texture.try_error());
                }
                values.textures.push_back(texture.take_value());
            }
            else
            {
                auto material = parse_material_asset(content, path);
                if (!material.has_value())
                {
                    return Result<CatalogEntries>::failure(*material.try_error());
                }
                values.materials.push_back(material.take_value());
            }
        }
    }
    if (!sort_unique_ids(values.textures) || !sort_unique_ids(values.materials) || !sort_unique_ids(values.models) ||
        !sort_unique_ids(values.tables) || !sort_unique_ids(values.audio) ||
        std::ranges::any_of(values.materials, [&](const MaterialAsset &a_material)
        { return find_asset(values.textures, a_material.assetId) != nullptr; }) ||
        std::ranges::any_of(values.models, [&](const ModelAsset &a_model)
        { return find_asset(values.textures, a_model.assetId) || find_asset(values.materials, a_model.assetId); }) ||
        std::ranges::any_of(values.tables, [&](const DataTableAsset &a_table)
        {
            return find_asset(values.textures, a_table.assetId) || find_asset(values.materials, a_table.assetId) ||
                   find_asset(values.models, a_table.assetId);
        }) ||
        std::ranges::any_of(values.audio, [&](const AudioAsset &a_audio)
        {
            return find_asset(values.textures, a_audio.assetId) || find_asset(values.materials, a_audio.assetId) ||
                   find_asset(values.models, a_audio.assetId) || find_asset(values.tables, a_audio.assetId);
        }))
    {
        return Result<CatalogEntries>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_id"});
    }
    return Result<CatalogEntries>::success(std::move(values));
}

/// @brief 新規サイドカーを同じ Directory に書き切り、上書きなしで公開する
Result<void> publish_metadata(IFileSystem &a_files, const Path &a_meta, std::string_view a_id,
                               std::string_view a_text)
{
    auto temp = a_meta.parent().join(a_meta.filename() + '.' + std::string(a_id) + ".tmp");
    if (!temp.has_value())
    {
        return Result<void>::failure(*temp.try_error());
    }
    const auto &path = *temp.try_value();
    auto opened = a_files.open(path, {FileAccess::Write, FileCreation::CreateNew, false, false, false});
    if (!opened.has_value())
    {
        return Result<void>::failure(*opened.try_error());
    }
    auto file = opened.take_value();
    const auto fail = [&](Error a_error)
    {
        file.reset();
        auto removed = a_files.remove(path);
        if (!removed.has_value())
        {
            a_error.operation += " / " + removed.try_error()->operation;
        }
        return Result<void>::failure(std::move(a_error));
    };
    auto bytes = std::as_bytes(std::span(a_text.data(), a_text.size()));
    while (!bytes.empty())
    {
        auto written = file->write(bytes);
        if (!written.has_value())
        {
            return fail(*written.try_error());
        }
        const auto size = *written.try_value();
        if (size == 0 || size > bytes.size())
        {
            return fail({ErrorCategory::PlatformFailure, "AssetCatalog.incomplete_write"});
        }
        bytes = bytes.subspan(size);
    }
    auto flushed = file->flush();
    if (!flushed.has_value())
    {
        return fail(*flushed.try_error());
    }
    auto closed = file->close();
    if (!closed.has_value())
    {
        return fail(*closed.try_error());
    }
    auto moved = a_files.rename(path, a_meta);
    return moved.has_value() ? Result<void>::success() : fail(*moved.try_error());
}
} // namespace

/// @brief UTF-8 定義から描画用の色・係数・型付き参照を所有する
Result<MaterialAsset> parse_material_asset(std::string_view a_text, Path a_source)
{
    try
    {
        auto fields = read_fields(a_text, k_materialKeys, k_materialVersions);
        if (!fields.has_value())
        {
            return Result<MaterialAsset>::failure(*fields.try_error());
        }
        const auto &[version, id, type, baseColor, textureId, metallic, roughness, surfaceMapId] = *fields.try_value();
        MaterialAsset material;
        if (type != "Material" || !read_base_color(baseColor, material.baseColor) ||
            (!textureId.empty() && !is_valid_asset_id(textureId)))
        {
            return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_fields"});
        }
        material.assetId = id;
        material.source = std::move(a_source);
        if (!textureId.empty())
        {
            material.baseColorTexture.emplace(textureId);
        }
        if (version != "1")
        {
            MetallicRoughness values;
            if (!read_unit_float(metallic, values.metallic) || !read_unit_float(roughness, values.roughness))
            {
                return Result<MaterialAsset>::failure(
                    {ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness"});
            }
            material.metallicRoughness = values;
        }
        else if (!metallic.empty() || !roughness.empty())
        {
            return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_fields"});
        }
        if (version == "3")
        {
            if (!is_valid_asset_id(surfaceMapId) || surfaceMapId == textureId)
            {
                return Result<MaterialAsset>::failure(
                    {ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness_texture"});
            }
            material.metallicRoughnessTexture.emplace(surfaceMapId);
        }
        else if (!surfaceMapId.empty())
        {
            return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_fields"});
        }
        return Result<MaterialAsset>::success(std::move(material));
    }
    catch (const std::bad_alloc &)
    {
        return Result<MaterialAsset>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

std::string serialize_material_asset(const MaterialAsset &a_material)
{
    std::string text = "version=" + std::to_string(material_asset_format_version(a_material)) + "\nassetId=";
    text += a_material.assetId + "\ntype=Material\nbaseColor=";
    for (std::size_t index = 0; index < a_material.baseColor.size(); ++index)
    {
        if (index != 0)
        {
            text += ',';
        }
        append_float(text, a_material.baseColor[index]);
    }
    text += '\n';
    if (a_material.baseColorTexture)
    {
        text += "baseColorTexture=" + *a_material.baseColorTexture + '\n';
    }
    if (const auto &values = a_material.metallicRoughness)
    {
        text += "metallic=";
        append_float(text, values->metallic);
        text += "\nroughness=";
        append_float(text, values->roughness);
        text += '\n';
    }
    if (a_material.metallicRoughnessTexture)
    {
        text += "metallicRoughnessTexture=" + *a_material.metallicRoughnessTexture + '\n';
    }
    return text;
}

namespace
{
/// @brief パックされた粗さと金属度の値をリニアで扱い、ベースカラーとの共有を防ぐ
Result<void> verify_metallic_roughness_texture(const AssetCatalog &a_catalog, const MaterialAsset &a_material)
{
    const auto &map = a_material.metallicRoughnessTexture;
    if (!map)
    {
        return Result<void>::success();
    }
    if (!a_material.metallicRoughness || a_material.baseColorTexture == map)
    {
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness_texture"});
    }
    const auto texture = a_catalog.texture(*map);
    const auto reference = ": " + a_material.source.utf8() + " [metallicRoughnessTexture] -> " + *map;
    if (!texture.has_value())
    {
        auto error = *texture.try_error();
        error.operation += reference;
        return Result<void>::failure(std::move(error));
    }
    if ((*texture.try_value())->colorSpace != TextureColorSpace::Linear)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument,
                                      "AssetCatalog.metallicRoughnessTexture.requires_linear" + reference});
    }
    return Result<void>::success();
}
} // namespace

/// @brief 定義と依存を検証し、完成した索引だけを呼出元へ渡す
Result<AssetCatalog> AssetCatalog::load(IFileSystem &a_files, const Path &a_contentRoot)
{
    try
    {
        auto entries = scan_catalog(a_files, a_contentRoot);
        if (!entries.has_value())
        {
            return Result<AssetCatalog>::failure(*entries.try_error());
        }
        AssetCatalog catalog;
        catalog.m_textures = std::move(entries.try_value()->textures);
        catalog.m_materials = std::move(entries.try_value()->materials);
        catalog.m_models = std::move(entries.try_value()->models);
        catalog.m_tables = std::move(entries.try_value()->tables);
        catalog.m_audio = std::move(entries.try_value()->audio);
        auto tablesValid = validate_data_table_links(catalog.m_tables);
        if (!tablesValid.has_value())
        {
            return Result<AssetCatalog>::failure(*tablesValid.try_error());
        }
        for (const auto &material : catalog.m_materials)
        {
            if (material.baseColorTexture)
            {
                const auto texture = catalog.texture(*material.baseColorTexture);
                if (!texture.has_value())
                {
                    auto error = *texture.try_error();
                    error.operation += ": " + material.source.utf8() + " [baseColorTexture] -> " +
                                       *material.baseColorTexture;
                    return Result<AssetCatalog>::failure(std::move(error));
                }
            }
            const auto map = verify_metallic_roughness_texture(catalog, material);
            if (!map.has_value())
            {
                return Result<AssetCatalog>::failure(*map.try_error());
            }
        }
        for (const auto &model : catalog.m_models)
        {
            for (const auto id : detail::model_material_ids(model))
            {
                const auto material = catalog.material(id);
                if (!material.has_value())
                {
                    auto error = *material.try_error();
                    error.operation += ": " + model.source.utf8() + " [materialAssetId] -> " + std::string(id);
                    return Result<AssetCatalog>::failure(std::move(error));
                }
            }
        }
        return Result<AssetCatalog>::success(std::move(catalog));
    }
    catch (const std::bad_alloc &)
    {
        return Result<AssetCatalog>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

Result<void> AssetCatalog::lookup(const AssetId &a_id) const
{
    if (a_id.is_builtin())
        return Result<void>::success();
    switch (a_id.kind())
    {
    case AssetKind::Texture:
    {
        const auto found = texture(a_id.text());
        return found.has_value() ? Result<void>::success() : Result<void>::failure(*found.try_error());
    }
    case AssetKind::Material:
    {
        const auto found = material(a_id.text());
        return found.has_value() ? Result<void>::success() : Result<void>::failure(*found.try_error());
    }
    case AssetKind::Model:
    {
        const auto found = model(a_id.text());
        return found.has_value() ? Result<void>::success() : Result<void>::failure(*found.try_error());
    }
    case AssetKind::Scene:
        // 編集用 Scene の情報は Project が所有し、Cook 後に Pack の索引へ載せる
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.scene_requires_project"});
    case AssetKind::Shader:
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.shader_requires_pack"});
    case AssetKind::Prefab:
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.prefab_requires_pack"});
    case AssetKind::Table:
        return find_asset(m_tables, a_id.text()) ? Result<void>::success() :
            Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.missing_table"});
    case AssetKind::Audio:
    {
        const auto found = audio(a_id.text());
        return found.has_value() ? Result<void>::success() : Result<void>::failure(*found.try_error());
    }
    }
    return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.asset_kind"});
}

/// @brief Texture の ID を照会し、関連する別型の登録があれば型不一致とする
Result<const TextureAsset *> AssetCatalog::texture(std::string_view a_assetId) const
{
    if (!is_valid_asset_id(a_assetId))
    {
        return Result<const TextureAsset *>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_id"});
    }
    if (const auto *asset = find_asset(m_textures, a_assetId))
    {
        return Result<const TextureAsset *>::success(asset);
    }
    const bool hasOtherAsset = find_asset(m_materials, a_assetId) || find_asset(m_models, a_assetId) ||
                               find_asset(m_audio, a_assetId);
    return Result<const TextureAsset *>::failure(
        {ErrorCategory::InvalidArgument, hasOtherAsset ? "AssetCatalog.type_mismatch" : "AssetCatalog.missing_texture"});
}

/// @brief Material の ID を照会し、関連する別型の登録があれば型不一致とする
Result<const MaterialAsset *> AssetCatalog::material(std::string_view a_assetId) const
{
    if (!is_valid_asset_id(a_assetId))
    {
        return Result<const MaterialAsset *>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_id"});
    }
    if (const auto *asset = find_asset(m_materials, a_assetId))
    {
        return Result<const MaterialAsset *>::success(asset);
    }
    const bool hasOtherAsset = find_asset(m_textures, a_assetId) || find_asset(m_models, a_assetId) ||
                               find_asset(m_audio, a_assetId);
    return Result<const MaterialAsset *>::failure(
        {ErrorCategory::InvalidArgument, hasOtherAsset ? "AssetCatalog.type_mismatch" : "AssetCatalog.missing_material"});
}

/// @brief Model の ID を照会し、関連する別型の登録があれば型不一致とする
Result<const ModelAsset *> AssetCatalog::model(std::string_view a_assetId) const
{
    if (!is_valid_asset_id(a_assetId))
    {
        return Result<const ModelAsset *>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_id"});
    }
    if (const auto *asset = find_asset(m_models, a_assetId))
    {
        return Result<const ModelAsset *>::success(asset);
    }
    const bool hasOtherAsset = find_asset(m_textures, a_assetId) || find_asset(m_materials, a_assetId) ||
                               find_asset(m_audio, a_assetId);
    return Result<const ModelAsset *>::failure(
        {ErrorCategory::InvalidArgument, hasOtherAsset ? "AssetCatalog.type_mismatch" : "AssetCatalog.missing_model"});
}

Result<const AudioAsset *> AssetCatalog::audio(std::string_view a_assetId) const
{
    using assetResult = Result<const AudioAsset *>;
    if (!is_valid_asset_id(a_assetId))
    {
        return assetResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_id"});
    }
    if (const auto *asset = find_asset(m_audio, a_assetId))
    {
        return assetResult::success(asset);
    }
    const bool hasOtherAsset = find_asset(m_textures, a_assetId) || find_asset(m_materials, a_assetId) ||
                               find_asset(m_models, a_assetId) || find_asset(m_tables, a_assetId);
    return assetResult::failure({ErrorCategory::InvalidArgument,
                                 hasOtherAsset ? "AssetCatalog.type_mismatch" : "AssetCatalog.missing_audio"});
}

Result<AudioClip> AssetCatalog::read_audio(IFileSystem &a_files, std::string_view a_assetId, std::stop_token a_stop) const
{
    try
    {
        const auto found = audio(a_assetId);
        if (!found.has_value())
        {
            return Result<AudioClip>::failure(*found.try_error());
        }
        return open_audio_file(a_files, **found.try_value(), a_stop);
    }
    catch (const std::bad_alloc &)
    {
        return Result<AudioClip>::failure({ErrorCategory::PlatformFailure, "AudioClip.allocation"});
    }
}

/// @brief 索引で検証済みの Texture を ID 順に公開する
std::span<const TextureAsset> AssetCatalog::textures() const noexcept
{
    return m_textures;
}

/// @brief 索引で検証済みの Material を ID 順に公開する
std::span<const MaterialAsset> AssetCatalog::materials() const noexcept
{
    return m_materials;
}

/// @brief 索引で検証済みの Model を ID 順に公開する
std::span<const ModelAsset> AssetCatalog::models() const noexcept
{
    return m_models;
}

std::span<const DataTableAsset> AssetCatalog::tables() const noexcept
{
    return m_tables;
}

std::span<const AudioAsset> AssetCatalog::audio_clips() const noexcept
{
    return m_audio;
}

bool is_dds_texture_source(const Path &a_source)
{
    return has_extension(a_source, ".dds");
}

/// @brief Source の境界と重複 ID を検証してから新規サイドカーを公開する
Result<TextureAsset> import_texture(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                    std::string_view a_assetId, TextureColorSpace a_colorSpace)
{
    try
    {
        if (!a_contentRoot.is_absolute() || !a_source.is_absolute() ||
            (!has_extension(a_source, ".png") && !is_dds_texture_source(a_source)) ||
            !is_valid_asset_id(a_assetId) ||
            (a_colorSpace != TextureColorSpace::Srgb && a_colorSpace != TextureColorSpace::Linear))
        {
            return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.import_arguments"});
        }
        const auto &root = a_contentRoot.utf8();
        const auto prefix = root.ends_with('/') ? root : root + '/';
        if (!a_source.utf8().starts_with(prefix) || a_source.utf8().size() <= prefix.size())
        {
            return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.outside_root"});
        }
        // ネストした Link も拒否し、明示 Import を既存の Project Content 内に収める
        for (auto path = a_source.parent();; path = path.parent())
        {
            auto info = a_files.stat(path);
            if (!info.has_value())
            {
                return Result<TextureAsset>::failure(*info.try_error());
            }
            if (!*info.try_value() || (*info.try_value())->type != FileType::Directory)
            {
                return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.import_directory"});
            }
            if (path.utf8() == root)
            {
                break;
            }
        }
        auto sourceInfo = a_files.stat(a_source);
        if (!sourceInfo.has_value())
        {
            return Result<TextureAsset>::failure(*sourceInfo.try_error());
        }
        if (!*sourceInfo.try_value() || (*sourceInfo.try_value())->type != FileType::Regular)
        {
            return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.texture_source_missing"});
        }

        auto entries = scan_catalog(a_files, a_contentRoot);
        if (!entries.has_value())
        {
            return Result<TextureAsset>::failure(*entries.try_error());
        }
        const auto &textures = entries.try_value()->textures;
        const auto existing = std::ranges::find_if(textures, [&](const TextureAsset &a_texture)
        { return a_texture.source.utf8() == a_source.utf8(); });
        if (existing != textures.end())
        {
            return Result<TextureAsset>::success(*existing);
        }
        if (find_asset(textures, a_assetId) || find_asset(entries.try_value()->materials, a_assetId) ||
            find_asset(entries.try_value()->models, a_assetId) || find_asset(entries.try_value()->tables, a_assetId) ||
            find_asset(entries.try_value()->audio, a_assetId))
        {
            return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_id"});
        }
        auto meta = a_source.parent().join(a_source.filename() + std::string(k_metaExtension));
        if (!meta.has_value())
        {
            return Result<TextureAsset>::failure(*meta.try_error());
        }
        const auto colorSpace = a_colorSpace == TextureColorSpace::Srgb ? "sRGB" : "Linear";
        TextureAsset asset{std::string(a_assetId), a_source, a_colorSpace};
        const auto contents = "version=1\nassetId=" + asset.assetId + "\ntype=Texture\ncolorSpace=" + colorSpace + '\n';
        auto published = publish_metadata(a_files, *meta.try_value(), a_assetId, contents);
        return published.has_value() ? Result<TextureAsset>::success(std::move(asset))
                                     : Result<TextureAsset>::failure(*published.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<TextureAsset>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

Result<void> set_texture_color_space(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                     TextureColorSpace a_colorSpace)
{
    try
    {
        if (a_colorSpace != TextureColorSpace::Srgb && a_colorSpace != TextureColorSpace::Linear)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.texture_color_space"});
        }
        const auto catalog = AssetCatalog::load(a_files, a_contentRoot);
        if (!catalog.has_value())
        {
            return Result<void>::failure(*catalog.try_error());
        }
        const auto textures = catalog.try_value()->textures();
        const auto texture = std::ranges::find(textures, a_source.utf8(),
                                               [](const TextureAsset &a_value) { return a_value.source.utf8(); });
        if (texture == textures.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.texture_not_registered"});
        }
        if (texture->colorSpace == a_colorSpace)
        {
            return Result<void>::success();
        }
        const auto materials = catalog.try_value()->materials();
        const auto material = std::ranges::find_if(materials, [&](const MaterialAsset &a_material)
        {
            return a_colorSpace == TextureColorSpace::Linear ? a_material.baseColorTexture == texture->assetId
                                                             : a_material.metallicRoughnessTexture == texture->assetId;
        });
        if (material != materials.end())
        {
            const auto field = a_colorSpace == TextureColorSpace::Linear ? "baseColorTexture" : "metallicRoughnessTexture";
            const auto requirement = a_colorSpace == TextureColorSpace::Linear ? ".requires_srgb: " : ".requires_linear: ";
            return Result<void>::failure({ErrorCategory::InvalidArgument, std::string("AssetCatalog.") + field +
                requirement + material->source.utf8() + " [" + field + "] -> " + texture->source.utf8()});
        }
        const auto meta = texture->source.parent().join(texture->source.filename() + std::string(k_metaExtension));
        if (!meta.has_value())
        {
            return Result<void>::failure(*meta.try_error());
        }
        const auto color = a_colorSpace == TextureColorSpace::Srgb ? "sRGB" : "Linear";
        auto contents = "version=1\nassetId=" + texture->assetId + "\ntype=Texture\ncolorSpace=" + color + '\n';
        if (texture->isPackageRequested)
        {
            contents += "includeInPackage=true\n";
        }
        const auto saved = a_files.replace_file(*meta.try_value(), std::as_bytes(std::span(contents)));
        return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

namespace
{
/// @brief Catalog が検証した定義を複製して編集し、他の項目を保持して一回の置換で公開する
template <typename Update>
Result<void> update_material(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source, Update a_update)
{
    try
    {
        const auto catalog = AssetCatalog::load(a_files, a_contentRoot);
        if (!catalog.has_value())
        {
            return Result<void>::failure(*catalog.try_error());
        }
        const auto materials = catalog.try_value()->materials();
        const auto material = std::ranges::find(materials, a_source.utf8(),
                                                [](const MaterialAsset &a_value) { return a_value.source.utf8(); });
        if (material == materials.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_not_registered"});
        }
        auto updated = *material;
        a_update(updated);
        auto map = verify_metallic_roughness_texture(*catalog.try_value(), updated);
        if (!map.has_value())
        {
            return map;
        }
        const auto contents = serialize_material_asset(updated);
        const auto saved = a_files.replace_file(updated.source, std::as_bytes(std::span(contents)));
        return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

/// @brief 色の変更で未定義域の値を保存しない
bool is_valid_base_color(const std::array<float, 4> &a_color) noexcept
{
    return std::ranges::all_of(a_color, [](float a_value) { return 0.0f <= a_value && a_value <= 1.0f; });
}

/// @brief 旧 API で PBR を解除したときは、PBR 専用のマップも解除する
void assign_metallic_roughness(MaterialAsset &a_material, std::optional<MetallicRoughness> a_values) noexcept
{
    a_material.metallicRoughness = a_values;
    if (!a_values)
    {
        a_material.metallicRoughnessTexture.reset();
    }
}
} // namespace

Result<void> set_material_base_color(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                     const std::array<float, 4> &a_color)
{
    if (!is_valid_base_color(a_color))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_base_color"});
    }
    return update_material(a_files, a_contentRoot, a_source,
                           [&](MaterialAsset &a_material) { a_material.baseColor = a_color; });
}

Result<void> set_material_metallic_roughness(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                            std::optional<MetallicRoughness> a_values)
{
    if (a_values && !is_valid_metallic_roughness(*a_values))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness"});
    }
    return update_material(a_files, a_contentRoot, a_source,
                           [&](MaterialAsset &a_material) { assign_metallic_roughness(a_material, a_values); });
}

Result<void> set_material_properties(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                     const std::array<float, 4> &a_color, std::optional<MetallicRoughness> a_values)
{
    if (!is_valid_base_color(a_color))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_base_color"});
    }
    if (a_values && !is_valid_metallic_roughness(*a_values))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness"});
    }
    return update_material(a_files, a_contentRoot, a_source, [&](MaterialAsset &a_material)
    {
        a_material.baseColor = a_color;
        assign_metallic_roughness(a_material, a_values);
    });
}

Result<void> set_material_properties(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                     const std::array<float, 4> &a_color, std::optional<MetallicRoughness> a_values,
                                     std::optional<std::string> a_metallicRoughnessTexture)
{
    if (!is_valid_base_color(a_color))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_base_color"});
    }
    if (a_values && !is_valid_metallic_roughness(*a_values))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness"});
    }
    return update_material(a_files, a_contentRoot, a_source, [&](MaterialAsset &a_material)
    {
        a_material.baseColor = a_color;
        a_material.metallicRoughness = a_values;
        a_material.metallicRoughnessTexture = std::move(a_metallicRoughnessTexture);
    });
}

Result<AudioAsset> import_audio(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                std::string_view a_assetId, std::uint64_t a_loopStartFrame,
                                std::uint64_t a_loopEndFrame)
{
    try
    {
        const auto encoding = audio_encoding(a_source);
        if (!a_contentRoot.is_absolute() || !a_source.is_absolute() || !encoding || !is_valid_asset_id(a_assetId))
        {
            return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_import_arguments"});
        }
        const auto &root = a_contentRoot.utf8();
        const auto prefix = root.ends_with('/') ? root : root + '/';
        if (!a_source.utf8().starts_with(prefix) || a_source.utf8().size() <= prefix.size())
        {
            return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.outside_root"});
        }
        // Source の親をすべて検査し、Content 内の Junction や Symlink から外へ出ないようにする
        for (auto parent = a_source.parent();; parent = parent.parent())
        {
            const auto directory = verify_audio_path(a_files, parent, FileType::Directory);
            if (!directory.has_value())
            {
                return Result<AudioAsset>::failure(*directory.try_error());
            }
            if (parent.utf8() == root)
            {
                break;
            }
        }
        auto entries = scan_catalog(a_files, a_contentRoot);
        if (!entries.has_value())
        {
            return Result<AudioAsset>::failure(*entries.try_error());
        }
        const auto &catalog = *entries.try_value();
        const auto existing = std::ranges::find_if(catalog.audio, [&](const AudioAsset &a_asset)
        { return a_asset.source.utf8() == a_source.utf8(); });
        if (existing != catalog.audio.end())
        {
            return Result<AudioAsset>::success(*existing);
        }
        if (find_asset(catalog.audio, a_assetId) || find_asset(catalog.textures, a_assetId) ||
            find_asset(catalog.materials, a_assetId) || find_asset(catalog.models, a_assetId) ||
            find_asset(catalog.tables, a_assetId))
        {
            return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_id"});
        }
        const auto definition = a_source.parent().join(a_source.stem() + ".cuesound");
        if (!definition.has_value())
        {
            return Result<AudioAsset>::failure(*definition.try_error());
        }
        const auto contents = audio_definition({std::string(a_assetId), *definition.try_value(), a_source,
                                                 *encoding, a_loopStartFrame, a_loopEndFrame}, a_source.filename());
        auto parsed = parse_audio_asset(a_files, *definition.try_value(), contents);
        if (!parsed.has_value())
        {
            return parsed;
        }
        if (parsed.try_value()->source.utf8() != a_source.utf8())
        {
            return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_source"});
        }
        const auto clip = open_audio_file(a_files, *parsed.try_value(), {});
        if (!clip.has_value())
        {
            return Result<AudioAsset>::failure(*clip.try_error());
        }
        const auto published = publish_metadata(a_files, *definition.try_value(), a_assetId, contents);
        return published.has_value() ? std::move(parsed) : Result<AudioAsset>::failure(*published.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<AudioAsset>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

Result<AudioAsset> set_audio_loop(IFileSystem &a_files, const AudioAsset &a_asset, std::uint64_t a_loopStartFrame,
                                  std::uint64_t a_loopEndFrame)
{
    try
    {
        if (!a_asset.definition.is_absolute() || !has_extension(a_asset.definition, ".cuesound") ||
            (a_loopEndFrame != 0 && a_loopStartFrame >= a_loopEndFrame))
        {
            return Result<AudioAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.audio_loop"});
        }
        const auto regular = verify_audio_path(a_files, a_asset.definition, FileType::Regular);
        if (!regular.has_value())
        {
            return Result<AudioAsset>::failure(*regular.try_error());
        }
        auto loaded = read_audio_asset(a_files, a_asset.definition);
        if (!loaded.has_value())
        {
            return loaded;
        }
        auto asset = loaded.take_value();
        if (asset.assetId != a_asset.assetId || asset.source.utf8() != a_asset.source.utf8())
        {
            return Result<AudioAsset>::failure({ErrorCategory::InvalidState, "AssetCatalog.audio_definition_changed"});
        }
        asset.loopStartFrame = a_loopStartFrame;
        asset.loopEndFrame = a_loopEndFrame;
        const auto base = asset.definition.parent();
        const auto relative = std::string_view(asset.source.utf8()).substr(
            base.utf8().size() + (base.utf8().ends_with('/') ? 0u : 1u));
        const auto text = audio_definition(asset, relative);
        const auto saved = a_files.replace_file(asset.definition, std::as_bytes(std::span(text.data(), text.size())));
        return saved.has_value() ? Result<AudioAsset>::success(std::move(asset))
                                 : Result<AudioAsset>::failure(*saved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<AudioAsset>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}
} // namespace cue
