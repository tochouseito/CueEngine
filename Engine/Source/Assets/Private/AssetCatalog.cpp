#include <Assets/AssetCatalog.h>

#include <algorithm>
#include <charconv>
#include <functional>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

#include <Assets/AudioDecode.h>
#include <Foundation/Utf8.h>
#include <Platform/FileSystem.h>

#include "EffectDependencies.h"
#include "MaterialGraphFormat.h"
#include "ModelAssetFormat.h"

namespace cue
{
namespace
{
constexpr std::size_t k_maxDefinitionBytes = 4096;
constexpr std::string_view k_metaExtension = ".cuemeta";
constexpr std::array<std::string_view, 5> k_textureKeys{"version", "assetId", "type", "colorSpace",
                                                      "includeInPackage"};
constexpr std::array<std::string_view, 33> k_materialKeys{"version", "assetId", "type", "baseColor",
                                                        "baseColorTexture", "metallic", "roughness",
                                                        "metallicRoughnessTexture", "alphaMode", "alphaCutoff",
                                                        "alphaModeOverride", "alphaCutoffOverride",
                                                        "normalTexture", "emissiveTexture", "occlusionTexture",
                                                        "emissiveR", "emissiveG", "emissiveB", "normalScale",
                                                        "occlusionStrength", "anisotropy", "clearCoat",
                                                        "coatRoughness", "sheen", "anisotropyTexture",
                                                        "anisotropyRotationDegrees", "coatNormalTexture", "coatNormalScale",
                                                        "sheenR", "sheenG", "sheenB", "sheenRoughness", "graph"};
constexpr std::array<std::string_view, 1> k_legacyVersions{"1"};
constexpr std::array<std::string_view, 7> k_materialVersions{"1", "2", "3", "4", "5", "6", "7"};
constexpr std::array<std::string_view, 5> k_audioKeys{"formatVersion", "assetId", "source",
                                                    "loopStartFrame", "loopEndFrame"};
constexpr std::array<std::string_view, 4> k_effectKeys{"formatVersion", "assetId", "type", "emitterCount"};
constexpr std::array<std::string_view, 30> k_effectEmitterKeys{
    "name", "count", "lifetime", "speed", "size", "color", "textureAssetId",
    "startDelay", "emissionDuration", "emissionRate", "loop", "blend", "renderMode", "drag", "noise", "attractor",
    "node", "transform", "light", "assetId", "particles", "modules",
    "simulation", "atlas", "events", "shape", "surface", "budget", "modelAssetId", "materialAssetId"};
using effectEmitterFields = std::array<std::string_view, k_effectEmitterKeys.size()>;
constexpr std::array<std::string_view, 6> k_effectRenderModes{"sprite", "mesh", "trail", "ribbon", "beam", "ring"};
constexpr std::array<std::string_view, 6> k_effectNodeKinds{"group", "emitter", "pointLight", "spotLight", "audio", "effect"};

/// @brief UTF-8 の内容を保ったまま設定値の周囲にある ASCII 空白を除く
std::string_view trim(std::string_view a_value) noexcept
{
    constexpr std::string_view spacing = " \t\r";
    const auto first = a_value.find_first_not_of(spacing);
    return first == std::string_view::npos ? std::string_view{}
                                          : a_value.substr(first, a_value.find_last_not_of(spacing) - first + 1);
}

/// @brief 版ごとの項目対応表へ UTF-8 の値を一度だけ格納し、無効値や重複を拒否する
template <typename FindSlot>
Result<void> read_definition_fields(std::string_view a_text, std::size_t a_maxBytes, FindSlot a_findSlot)
{
    if (a_text.size() > a_maxBytes || !is_valid_utf8_text(a_text))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_text"});
    }
    if (a_text.starts_with("\xef\xbb\xbf"))
    {
        a_text.remove_prefix(3);
    }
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
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_line"});
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        auto *field = a_findSlot(key);
        if (!field || value.empty())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_field"});
        }
        if (!field->empty())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_field"});
        }
        *field = value;
    }
    return Result<void>::success();
}

/// @brief キーに対応する借用値の格納先を検索する
template <std::size_t Size>
std::string_view *find_field(std::string_view a_key, const std::array<std::string_view, Size> &a_keys,
                             std::array<std::string_view, Size> &a_fields)
{
    const auto found = std::ranges::find(a_keys, a_key);
    return found == a_keys.end() ? nullptr : &a_fields[static_cast<std::size_t>(found - a_keys.begin())];
}

/// @brief 許可した版の設定だけを読み、共通ヘッダを検証する
template <std::size_t Size>
Result<std::array<std::string_view, Size>> read_fields(std::string_view a_text,
                                                       const std::array<std::string_view, Size> &a_keys,
                                                       std::span<const std::string_view> a_versions = k_legacyVersions,
                                                       std::size_t a_maxBytes = k_maxDefinitionBytes)
{
    using FieldsResult = Result<std::array<std::string_view, Size>>;
    std::array<std::string_view, Size> fields{};
    const auto read = read_definition_fields(a_text, a_maxBytes, [&](std::string_view a_key)
    { return find_field(a_key, a_keys, fields); });
    if (!read.has_value())
    {
        return FieldsResult::failure(*read.try_error());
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

/// @brief Alpha のモードとしきい値を一組で検証する。旧形式は呼出側で既定値を使う
std::optional<MaterialAlpha> read_material_alpha(std::string_view a_mode, std::string_view a_cutoff) noexcept
{
    if ((a_mode != "opaque" && a_mode != "masked" && a_mode != "translucent") || a_cutoff.empty())
    {
        return std::nullopt;
    }
    MaterialAlpha alpha;
    if (a_mode == "masked")
    {
        alpha.mode = MaterialAlphaMode::Masked;
    }
    else if (a_mode == "translucent")
    {
        alpha.mode = MaterialAlphaMode::Translucent;
    }
    const auto *end = a_cutoff.data() + a_cutoff.size();
    const auto parsed = std::from_chars(a_cutoff.data(), end, alpha.cutoff, std::chars_format::general);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !is_valid_material_alpha(alpha))
    {
        return std::nullopt;
    }
    return alpha;
}

/// @brief Import 時の設定と手動設定で同じ数値表現を使う
void append_material_alpha(std::string &a_text, const MaterialAlpha &a_alpha, bool a_isOverride)
{
    a_text += a_isOverride ? "alphaModeOverride=" : "alphaMode=";
    switch (a_alpha.mode)
    {
    case MaterialAlphaMode::Masked:
        a_text += "masked\n";
        break;
    case MaterialAlphaMode::Translucent:
        a_text += "translucent\n";
        break;
    case MaterialAlphaMode::Opaque:
        a_text += "opaque\n";
        break;
    }
    a_text += a_isOverride ? "alphaCutoffOverride=" : "alphaCutoff=";
    append_float(a_text, a_alpha.cutoff);
    a_text += '\n';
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
    if (a_asset.encoding == AudioEncoding::WavPcm && size > k_maxWaveBytes)
    {
        return Result<AudioClip>::failure(
            {ErrorCategory::InvalidArgument, "Audio.wave.over_16_MiB.use_Ogg_Vorbis:" + a_asset.source.utf8()});
    }
    if (size < minimum || size > k_maxAudioStreamBytes)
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

/// @brief 実尺を含む診断を付け、音源の差替え後も Import・保存・Cook で同じ範囲を許可する
Result<void> validate_audio_range(IFileSystem &a_files, const AudioAsset &a_asset)
{
    const auto count = audio_frame_count(a_files, a_asset);
    if (!count.has_value())
    {
        auto error = *count.try_error();
        if (!error.operation.ends_with(a_asset.source.utf8()))
        {
            error.operation += ": " + a_asset.source.utf8();
        }
        return Result<void>::failure(std::move(error));
    }
    if (!is_valid_audio_loop(a_asset.loopStartFrame, a_asset.loopEndFrame, *count.try_value()))
    {
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument,
             "Audio.clip.loop_range: " + a_asset.definition.utf8() +
                 " start=" + std::to_string(a_asset.loopStartFrame) + " end=" + std::to_string(a_asset.loopEndFrame) +
                 " frames=" + std::to_string(*count.try_value())});
    }
    return Result<void>::success();
}

/// @brief 一覧の型判定だけに必要な DDS Header を読み、画素データの転送を避ける
Result<bool> read_texture_shape(IFileSystem &a_files, const Path &a_source)
{
    if (!is_dds_texture_source(a_source))
    {
        return Result<bool>::success(false);
    }
    auto file = a_files.open(a_source);
    if (!file.has_value())
    {
        return Result<bool>::failure(*file.try_error());
    }
    std::array<std::byte, k_ddsHeaderSize> header{};
    std::size_t offset = 0;
    while (offset < header.size())
    {
        auto read = (*file.try_value())->read(std::span{header}.subspan(offset));
        if (!read.has_value())
        {
            return Result<bool>::failure(*read.try_error());
        }
        if (*read.try_value() == 0)
        {
            break;
        }
        offset += *read.try_value();
    }
    auto closed = (*file.try_value())->close();
    if (!closed.has_value())
    {
        return Result<bool>::failure(*closed.try_error());
    }
    return Result<bool>::success(is_cubemap_dds(std::span{header}.first(offset)));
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
    auto shape = read_texture_shape(a_files, *source.try_value());
    if (!shape.has_value())
    {
        return Result<TextureAsset>::failure(*shape.try_error());
    }
    return Result<TextureAsset>::success({std::string(id), source.take_value(),
                                          colorSpace == "sRGB" ? TextureColorSpace::Srgb : TextureColorSpace::Linear,
                                          includeInPackage == "true", *shape.try_value()});
}

struct CatalogEntries final
{
    std::vector<TextureAsset> textures;
    std::vector<MaterialAsset> materials;
    std::vector<ModelAsset> models;
    std::vector<DataTableAsset> tables;
    std::vector<AudioAsset> audio;
    std::vector<EffectAsset> effects;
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
            const bool isEffect = has_extension(path, ".cuefx");
            if (!isMeta && !isEffect && !has_extension(path, ".cuemat"))
            {
                continue;
            }
            const auto limit = isMeta ? k_maxDefinitionBytes : isEffect ? k_maxEffectAssetBytes : k_maxMaterialAssetBytes;
            auto bytes = a_files.read_all(path, limit);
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
            else if (isEffect)
            {
                auto effect = parse_effect_asset(content, path);
                if (!effect.has_value())
                {
                    auto error = *effect.try_error();
                    error.operation += ": " + path.utf8();
                    return Result<CatalogEntries>::failure(std::move(error));
                }
                values.effects.push_back(effect.take_value());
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
        !sort_unique_ids(values.tables) || !sort_unique_ids(values.audio) || !sort_unique_ids(values.effects) ||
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
        }) ||
        std::ranges::any_of(values.effects, [&](const EffectAsset &a_effect)
        {
            return find_asset(values.textures, a_effect.assetId) || find_asset(values.materials, a_effect.assetId) ||
                   find_asset(values.models, a_effect.assetId) || find_asset(values.tables, a_effect.assetId) ||
                   find_asset(values.audio, a_effect.assetId);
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

std::uint32_t effect_node_id(std::span<const EffectEmitterDesc> a_emitters, std::size_t a_index) noexcept
{
    if (a_index >= a_emitters.size() || a_emitters.size() > k_maxEffectEmittersPerAsset)
    {
        return 0;
    }
    if (const auto id = a_emitters[a_index].node.id; id != 0)
    {
        return id;
    }
    // 先頭から何番目の未採番ノードかを数え、後ろの行が既に使っている ID も飛ばす
    std::array<bool, k_maxEffectEmittersPerAsset + 1> used{};
    std::size_t ordinal = 0;
    for (std::size_t index = 0; index < a_emitters.size(); ++index)
    {
        const auto id = a_emitters[index].node.id;
        if (id == 0 && index <= a_index)
        {
            ++ordinal;
        }
        else if (id < used.size())
        {
            used[id] = true;
        }
    }
    for (std::uint32_t candidate = 1; candidate < used.size(); ++candidate)
    {
        if (!used[candidate] && --ordinal == 0)
        {
            return candidate;
        }
    }
    return 0;
}

Result<void> validate_effect_emitter(const EffectEmitterDesc &a_emitter)
{
    const auto &node = a_emitter.node;
    const auto inRange = [](float a_value) { return -1.0e6f <= a_value && a_value <= 1.0e6f; };
    const bool needsAsset = node.kind == EffectNodeKind::Audio || node.kind == EffectNodeKind::Effect;
    if (static_cast<std::size_t>(node.kind) >= k_effectNodeKinds.size() ||
        (node.id == 0 && node.parentId != 0) || (needsAsset ? !is_valid_asset_id(node.assetId) : !node.assetId.empty()) ||
        (node.kind != EffectNodeKind::Emitter &&
         (a_emitter.textureAssetId || a_emitter.modelAssetId || a_emitter.materialAssetId)) ||
        !std::ranges::all_of(node.position, inRange) || !std::ranges::all_of(node.rotation, inRange) ||
        !std::ranges::all_of(node.scale, [](float a_v) { return 0.001f <= a_v && a_v <= 1000.0f; }) ||
        !(node.intensity >= 0.0f && node.intensity <= 100'000.0f && node.range > 0.0f && node.range <= 100'000.0f &&
          node.coneAngle >= 1.0f && node.coneAngle <= 89.0f))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.node"});
    }
    if (!is_valid_effect_advanced_settings(a_emitter.advanced) ||
        (node.kind != EffectNodeKind::Emitter && a_emitter.advanced != EffectAdvancedSettings{}))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.advanced"});
    }
    if (!is_valid_effect_particle_settings(a_emitter.particles) || !is_valid_effect_modules(a_emitter.modules))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.module"});
    }
    if (a_emitter.count == 0 || a_emitter.count > k_maxEffectParticleCount ||
        !(0.0f < a_emitter.lifetime && a_emitter.lifetime <= k_maxEffectLifetime) ||
        !(0.0f <= a_emitter.speed && a_emitter.speed <= k_maxEffectSpeed) ||
        !(0.0f < a_emitter.size && a_emitter.size <= k_maxEffectSize) ||
        !is_valid_effect_playback(a_emitter.playback) || !is_valid_effect_blend_mode(a_emitter.blendMode) ||
        !is_valid_effect_motion(a_emitter.motion) || !is_valid_effect_render_mode(a_emitter.renderMode) ||
        !std::ranges::all_of(a_emitter.color, [](float a_value) { return 0.0f <= a_value && a_value <= 1.0f; }) ||
        (a_emitter.textureAssetId && !is_valid_asset_id(*a_emitter.textureAssetId)) ||
        (a_emitter.modelAssetId && !is_valid_asset_id(*a_emitter.modelAssetId)) ||
        (a_emitter.materialAssetId && !is_valid_asset_id(*a_emitter.materialAssetId)) ||
        a_emitter.name.empty() || a_emitter.name.size() > k_maxEffectEmitterNameBytes ||
        a_emitter.name != trim(a_emitter.name) || !is_valid_utf8_text(a_emitter.name) ||
        std::ranges::any_of(a_emitter.name, [](unsigned char a_byte) { return a_byte < 0x20 || a_byte == 0x7f; }))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.emitter"});
    }
    return Result<void>::success();
}

Result<void> validate_effect_emitters(std::span<const EffectEmitterDesc> a_emitters)
{
    if (a_emitters.empty() || a_emitters.size() > k_maxEffectEmittersPerAsset)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.emitter_count"});
    }
    std::uint32_t particles = 0;
    for (const auto &emitter : a_emitters)
    {
        auto valid = validate_effect_emitter(emitter);
        if (!valid.has_value())
        {
            return valid;
        }
        if (emitter.node.kind == EffectNodeKind::Emitter)
        {
            particles += emitter.count;
        }
        if (emitter.node.id != 0 &&
            std::ranges::count_if(a_emitters, [&](const auto &a_item) { return a_item.node.id == emitter.node.id; }) > 1)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.duplicate_node"});
        }
        // 表示順に依存せず ID で親を辿る。Root へ到達できない経路は公開しない
        auto parent = emitter.node.parentId;
        for (std::size_t depth = 0; parent != 0; ++depth)
        {
            const auto found = std::ranges::find_if(a_emitters, [parent](const auto &a_item)
            {
                return a_item.node.id == parent;
            });
            if (found == a_emitters.end() || depth >= a_emitters.size() || parent == emitter.node.id)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.parent"});
            }
            parent = found->node.parentId;
        }
        // 発生元は Transform の親とは別に選べるため、イベントの循環も独立して検査する
        auto source = emitter.advanced.eventSource;
        for (std::size_t depth = 0; source != 0; ++depth)
        {
            const auto found = std::ranges::find_if(a_emitters, [source](const auto &a_item)
            {
                return a_item.node.id == source;
            });
            if (found == a_emitters.end() || found->node.kind != EffectNodeKind::Emitter ||
                source == emitter.node.id || depth >= a_emitters.size())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.event_source"});
            }
            source = found->advanced.eventSource;
        }
    }
    return particles <= k_maxEffectParticlesPerAsset ? Result<void>::success()
        : Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.particle_limit"});
}

Result<void> validate_effect_asset(const EffectAsset &a_effect)
{
    for (const auto &entry : a_effect.emitters)
    {
        if (entry.node.kind == EffectNodeKind::Effect && entry.node.assetId == a_effect.assetId)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.circular_reference"});
        }
    }
    return is_valid_asset_id(a_effect.assetId) ? validate_effect_emitters(a_effect.emitters)
        : Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.asset_id"});
}

std::vector<std::string_view> effect_texture_asset_ids(const EffectAsset &a_effect)
{
    return effect_reference_asset_ids(a_effect, EffectNodeKind::Emitter);
}

std::vector<std::string_view> effect_reference_asset_ids(const EffectAsset &a_effect, EffectNodeKind a_kind)
{
    switch (a_kind)
    {
    case EffectNodeKind::Emitter:
        return effect_reference_asset_ids(a_effect, AssetKind::Texture);
    case EffectNodeKind::Effect:
        return effect_reference_asset_ids(a_effect, AssetKind::Effect);
    case EffectNodeKind::Audio:
        return effect_reference_asset_ids(a_effect, AssetKind::Audio);
    default:
        return {};
    }
}

std::vector<std::string_view> effect_reference_asset_ids(const EffectAsset &a_effect, AssetKind a_kind)
{
    std::vector<std::string_view> ids;
    for (const auto &emitter : a_effect.emitters)
    {
        if ((a_kind == AssetKind::Effect && emitter.node.kind == EffectNodeKind::Effect) ||
            (a_kind == AssetKind::Audio && emitter.node.kind == EffectNodeKind::Audio))
        {
            ids.push_back(emitter.node.assetId);
        }
        if (emitter.node.kind != EffectNodeKind::Emitter)
        {
            continue;
        }
        if (a_kind == AssetKind::Texture && emitter.textureAssetId)
        {
            ids.push_back(*emitter.textureAssetId);
        }
        if (a_kind == AssetKind::Model && emitter.modelAssetId)
        {
            ids.push_back(*emitter.modelAssetId);
        }
        if (a_kind == AssetKind::Material && emitter.materialAssetId)
        {
            ids.push_back(*emitter.materialAssetId);
        }
    }
    std::ranges::sort(ids);
    const auto duplicates = std::ranges::unique(ids);
    ids.erase(duplicates.begin(), duplicates.end());
    return ids;
}

namespace
{
/// @brief 項目末尾まで数値として解釈できる場合だけ受理する
template <typename T>
bool read_definition_number(std::string_view a_value, T &a_target)
{
    if (a_value.empty())
    {
        return false;
    }
    const auto *end = a_value.data() + a_value.size();
    const auto parsed = std::from_chars(a_value.data(), end, a_target);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief 数値列の各要素を出力先の型で復元し、余分な列と空列を拒否する
template <typename... Values>
bool read_effect_values(std::string_view a_text, Values &...a_values)
{
    std::size_t remaining = sizeof...(Values);
    const auto read = [&](auto &a_value)
    {
        const auto separator = a_text.find(',');
        if ((--remaining == 0) != (separator == std::string_view::npos))
        {
            return false;
        }
        const auto field = a_text.substr(0, separator);
        if (remaining)
        {
            a_text.remove_prefix(separator + 1);
        }
        using valueType = std::remove_reference_t<decltype(a_value)>;
        if constexpr (std::is_same_v<valueType, bool>)
        {
            a_value = field == "1";
            return a_value || field == "0";
        }
        else if constexpr (std::is_same_v<valueType, EffectNodeKind>)
        {
            const auto found = std::ranges::find(k_effectNodeKinds, field);
            a_value = static_cast<EffectNodeKind>(found - k_effectNodeKinds.begin());
            return found != k_effectNodeKinds.end();
        }
        else
        {
            return read_definition_number(field, a_value);
        }
    };
    return (read(a_values) && ...);
}

/// @brief 数値列を読み取り側と同じ型ごとの表現で出力する
template <typename... Values>
void append_effect_values(std::string &a_text, Values... a_values)
{
    const auto append = [&]<typename T>(T a_value)
    {
        if constexpr (std::is_same_v<T, float>)
        {
            append_float(a_text, a_value);
        }
        else if constexpr (std::is_same_v<T, EffectNodeKind>)
        {
            a_text += k_effectNodeKinds[static_cast<std::size_t>(a_value)];
        }
        else
        {
            a_text += std::to_string(a_value);
        }
        a_text += ',';
    };
    (append(a_values), ...);
    a_text.back() = '\n';
}

/// @brief 各版で有効な設定だけを読み取り、必須項目の欠落を拒否する
Result<void> read_effect_emitter(const effectEmitterFields &a_fields, EffectEmitterDesc &a_emitter, int a_version)
{
    const auto &[name, count, lifetime, speed, size, color, textureId, startDelay,
                 emissionDuration, emissionRate, loop, blend, renderMode, drag, noise, attractor,
                 node, transform, light, assetId, particles, modules,
                 simulation, atlas, events, shape, surface, budget, modelId, materialId] = a_fields;
    if (a_version < 7 && (!simulation.empty() || !atlas.empty() || !events.empty() || !shape.empty() ||
                          !surface.empty() || !budget.empty() || !modelId.empty() || !materialId.empty()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.advanced_version"});
    }
    const bool hasName = !name.empty();
    if (hasName != (a_version >= 3) || !read_definition_number(count, a_emitter.count) ||
        !read_definition_number(lifetime, a_emitter.lifetime) || !read_definition_number(speed, a_emitter.speed) ||
        !read_definition_number(size, a_emitter.size) || !read_base_color(color, a_emitter.color))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.fields"});
    }
    if (hasName)
    {
        a_emitter.name = name;
    }
    if (!textureId.empty())
    {
        a_emitter.textureAssetId.emplace(textureId);
    }
    if (a_version >= 2)
    {
        auto &playback = a_emitter.playback;
        if (!read_definition_number(startDelay, playback.startDelay) ||
            !read_definition_number(emissionDuration, playback.emissionDuration) ||
            !read_definition_number(emissionRate, playback.emissionRate) || (loop != "true" && loop != "false"))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.playback_fields"});
        }
        playback.isLooping = loop == "true";
    }
    else if (!startDelay.empty() || !emissionDuration.empty() || !emissionRate.empty() || !loop.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.playback_version"});
    }
    if (a_version >= 4 ? blend != "additive" && blend != "alpha" : !blend.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.blend_mode"});
    }
    a_emitter.blendMode = blend == "alpha" ? EffectBlendMode::Alpha : EffectBlendMode::Additive;
    if (a_version >= 5)
    {
        const auto mode = std::ranges::find(k_effectRenderModes, renderMode);
        if (mode == k_effectRenderModes.end() ||
            !read_definition_number(drag, a_emitter.motion.drag) || !read_definition_number(noise, a_emitter.motion.noise) ||
            !read_definition_number(attractor, a_emitter.motion.attractor))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.motion"});
        }
        a_emitter.renderMode = static_cast<EffectRenderMode>(mode - k_effectRenderModes.begin());
    }
    else if (!renderMode.empty() || !drag.empty() || !noise.empty() || !attractor.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.motion_version"});
    }
    if (a_version < 6)
    {
        if (!node.empty() || !transform.empty() || !light.empty() || !assetId.empty() || !particles.empty() ||
            !modules.empty() || a_emitter.renderMode == EffectRenderMode::Beam ||
            a_emitter.renderMode == EffectRenderMode::Ring)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.node_version"});
        }
        return Result<void>::success();
    }
    auto &n = a_emitter.node;
    auto &p = a_emitter.particles;
    if (!read_effect_values(node, n.id, n.parentId, n.kind, n.isEnabled, n.inheritPosition, n.inheritRotation,
                            n.inheritScale, n.castsShadow) ||
        !read_effect_values(transform, n.position[0], n.position[1], n.position[2], n.rotation[0], n.rotation[1],
                            n.rotation[2], n.scale[0], n.scale[1], n.scale[2]) ||
        !read_effect_values(light, n.intensity, n.range, n.coneAngle) ||
        !read_effect_values(particles, p.gravity, p.spread, p.endSize, p.endOpacity, p.emissive, p.beamLength,
                            p.ringRadius, p.spin, p.softness, p.jitter, p.collidesWithFloor, p.endTint[0],
                            p.endTint[1], p.endTint[2]) || modules.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.node_fields"});
    }
    n.assetId = assetId;
    auto stack = parse_effect_modules(modules);
    if (!stack.has_value())
    {
        return Result<void>::failure(*stack.try_error());
    }
    a_emitter.modules = stack.take_value();
    if (a_version >= 7)
    {
        auto &settings = a_emitter.advanced;
        std::uint32_t trigger = 0;
        if (!read_effect_values(simulation, settings.worldSpace, settings.depthCollision, settings.restitution) ||
            !read_effect_values(atlas, settings.columns, settings.rows, settings.fps, settings.loopAtlas) ||
            !read_effect_values(events, settings.eventSource, trigger, settings.childCount) ||
            !read_effect_values(shape, settings.trailSeconds, settings.segments, settings.beamNoise,
                                settings.beamFrequency, settings.endWidth) ||
            !read_effect_values(surface, settings.softDistance, settings.distortion, settings.lighting) ||
            !read_effect_values(budget, settings.lodStart, settings.lodEnd, settings.maxDistance,
                                settings.boundsRadius, settings.priority))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.advanced_fields"});
        }
        settings.trigger = static_cast<EffectTrigger>(trigger);
        if (!modelId.empty())
        {
            a_emitter.modelAssetId.emplace(modelId);
        }
        if (!materialId.empty())
        {
            a_emitter.materialAssetId.emplace(materialId);
        }
    }
    return Result<void>::success();
}

/// @brief 旧形式では空の Prefix を使い、複数 Emitter では同じ設定値を Index 付きで保存する
void append_effect_emitter(std::string &a_text, const EffectEmitterDesc &a_emitter, std::string_view a_prefix,
                           int a_version)
{
    const auto field = [&](std::string_view a_key)
    {
        a_text += a_prefix;
        a_text += a_key;
        a_text += '=';
    };
    if (!a_prefix.empty())
    {
        field("name");
        a_text += a_emitter.name + '\n';
    }
    field("count");
    a_text += std::to_string(a_emitter.count) + '\n';
    field("lifetime");
    append_float(a_text, a_emitter.lifetime);
    a_text += '\n';
    field("speed");
    append_float(a_text, a_emitter.speed);
    a_text += '\n';
    field("size");
    append_float(a_text, a_emitter.size);
    a_text += '\n';
    field("color");
    for (std::size_t index = 0; index < a_emitter.color.size(); ++index)
    {
        append_float(a_text, a_emitter.color[index]);
        a_text += index + 1 == a_emitter.color.size() ? '\n' : ',';
    }
    if (a_emitter.textureAssetId)
    {
        field("textureAssetId");
        a_text += *a_emitter.textureAssetId + '\n';
    }
    if (a_version >= 2)
    {
        const auto &playback = a_emitter.playback;
        field("startDelay");
        append_float(a_text, playback.startDelay);
        a_text += '\n';
        field("emissionDuration");
        append_float(a_text, playback.emissionDuration);
        a_text += '\n';
        field("emissionRate");
        a_text += std::to_string(playback.emissionRate) + '\n';
        field("loop");
        a_text += playback.isLooping ? "true\n" : "false\n";
    }
    if (a_version >= 4)
    {
        field("blend");
        a_text += a_emitter.blendMode == EffectBlendMode::Alpha ? "alpha\n" : "additive\n";
    }
    if (a_version >= 5)
    {
        field("renderMode");
        a_text += k_effectRenderModes[static_cast<std::size_t>(a_emitter.renderMode)];
        a_text += '\n';
        field("drag");
        append_float(a_text, a_emitter.motion.drag);
        a_text += '\n';
        field("noise");
        append_float(a_text, a_emitter.motion.noise);
        a_text += '\n';
        field("attractor");
        append_float(a_text, a_emitter.motion.attractor);
        a_text += '\n';
    }
    if (a_version >= 6)
    {
        const auto &n = a_emitter.node;
        const auto &p = a_emitter.particles;
        field("node");
        append_effect_values(a_text, n.id, n.parentId, n.kind, n.isEnabled, n.inheritPosition, n.inheritRotation,
                             n.inheritScale, n.castsShadow);
        field("transform");
        append_effect_values(a_text, n.position[0], n.position[1], n.position[2], n.rotation[0], n.rotation[1],
                             n.rotation[2], n.scale[0], n.scale[1], n.scale[2]);
        field("light");
        append_effect_values(a_text, n.intensity, n.range, n.coneAngle);
        if (!n.assetId.empty())
        {
            field("assetId");
            a_text += n.assetId + '\n';
        }
        field("particles");
        append_effect_values(a_text, p.gravity, p.spread, p.endSize, p.endOpacity, p.emissive, p.beamLength,
                             p.ringRadius, p.spin, p.softness, p.jitter, p.collidesWithFloor, p.endTint[0],
                             p.endTint[1], p.endTint[2]);
        field("modules");
        a_text += serialize_effect_modules(a_emitter.modules) + '\n';
    }
    if (a_version >= 7)
    {
        const auto &settings = a_emitter.advanced;
        field("simulation");
        append_effect_values(a_text, settings.worldSpace, settings.depthCollision, settings.restitution);
        field("atlas");
        append_effect_values(a_text, settings.columns, settings.rows, settings.fps, settings.loopAtlas);
        field("events");
        append_effect_values(a_text, settings.eventSource, static_cast<std::uint32_t>(settings.trigger),
                             settings.childCount);
        field("shape");
        append_effect_values(a_text, settings.trailSeconds, settings.segments, settings.beamNoise,
                             settings.beamFrequency, settings.endWidth);
        field("surface");
        append_effect_values(a_text, settings.softDistance, settings.distortion, settings.lighting);
        field("budget");
        append_effect_values(a_text, settings.lodStart, settings.lodEnd, settings.maxDistance,
                             settings.boundsRadius, settings.priority);
        if (a_emitter.modelAssetId)
        {
            field("modelAssetId");
            a_text += *a_emitter.modelAssetId + '\n';
        }
        if (a_emitter.materialAssetId)
        {
            field("materialAssetId");
            a_text += *a_emitter.materialAssetId + '\n';
        }
    }
}
} // namespace

Result<EffectAsset> parse_effect_asset(std::string_view a_text, Path a_source)
{
    using effectResult = Result<EffectAsset>;
    try
    {
        std::array<std::string_view, k_effectKeys.size()> fields{};
        effectEmitterFields legacy{};
        std::array<effectEmitterFields, k_maxEffectEmittersPerAsset> indexed{};
        std::size_t indexedCount = 0;
        const auto read = read_definition_fields(a_text, k_maxEffectAssetBytes,
            [&](std::string_view a_key) -> std::string_view *
            {
                constexpr std::string_view prefix = "emitter.";
                if (!a_key.starts_with(prefix))
                {
                    if (auto *field = find_field(a_key, k_effectKeys, fields))
                    {
                        return field;
                    }
                    return find_field(a_key, k_effectEmitterKeys, legacy);
                }
                a_key.remove_prefix(prefix.size());
                const auto separator = a_key.find('.');
                const auto number = a_key.substr(0, separator);
                std::size_t index = 0;
                if (separator == std::string_view::npos || (number.size() > 1 && number.front() == '0') ||
                    !read_definition_number(number, index) || index >= indexed.size())
                {
                    return nullptr;
                }
                indexedCount = (std::max)(indexedCount, index + 1);
                return find_field(a_key.substr(separator + 1), k_effectEmitterKeys, indexed[index]);
            });
        if (!read.has_value())
        {
            return effectResult::failure(*read.try_error());
        }
        const auto &[format, id, type, count] = fields;
        int version = 0;
        if (format.size() != 1 || !read_definition_number(format, version) || version < 1 || version > 7 ||
            !is_valid_asset_id(id) || type != "Effect")
        {
            return effectResult::failure({ErrorCategory::InvalidArgument, "EffectAsset.header"});
        }
        EffectAsset effect{std::string(id), std::move(a_source)};
        if (version >= 3)
        {
            std::size_t emitterCount = 0;
            if (!read_definition_number(count, emitterCount) || emitterCount == 0 || emitterCount != indexedCount ||
                std::ranges::any_of(legacy, [](std::string_view a_field) { return !a_field.empty(); }))
            {
                return effectResult::failure({ErrorCategory::InvalidArgument, "EffectAsset.emitter_fields"});
            }
            effect.emitters.resize(emitterCount);
            for (std::size_t index = 0; index < emitterCount; ++index)
            {
                const auto parsed = read_effect_emitter(indexed[index], effect.emitters[index], version);
                if (!parsed.has_value())
                {
                    return effectResult::failure(*parsed.try_error());
                }
            }
        }
        else
        {
            if (!count.empty() || indexedCount != 0 || a_text.size() > k_maxDefinitionBytes)
            {
                return effectResult::failure({ErrorCategory::InvalidArgument, "EffectAsset.emitter_version"});
            }
            const auto parsed = read_effect_emitter(legacy, effect.emitters.front(), version);
            if (!parsed.has_value())
            {
                return effectResult::failure(*parsed.try_error());
            }
        }
        const auto valid = validate_effect_asset(effect);
        return valid.has_value() ? effectResult::success(std::move(effect)) : effectResult::failure(*valid.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return effectResult::failure({ErrorCategory::PlatformFailure, "EffectAsset.allocation"});
    }
}

std::string serialize_effect_asset(const EffectAsset &a_effect)
{
    // 従来形式で表現できる定義は保存しても旧版との互換性を維持する
    const bool hasAdvanced = std::ranges::any_of(a_effect.emitters, [](const EffectEmitterDesc &a_emitter)
    {
        return a_emitter.advanced != EffectAdvancedSettings{} || a_emitter.modelAssetId || a_emitter.materialAssetId;
    });
    const bool hasNodes = hasAdvanced || std::ranges::any_of(a_effect.emitters, [](const EffectEmitterDesc &a_emitter)
    {
        return a_emitter.node != EffectNodeSettings{} || a_emitter.particles != EffectParticleSettings{} ||
               !a_emitter.modules.empty() || a_emitter.renderMode == EffectRenderMode::Beam ||
               a_emitter.renderMode == EffectRenderMode::Ring;
    });
    const bool hasMotion = hasNodes || std::ranges::any_of(a_effect.emitters, [](const EffectEmitterDesc &a_emitter)
    {
        return a_emitter.motion != EffectMotion{} || a_emitter.renderMode != EffectRenderMode::Sprite;
    });
    const bool hasBlend = hasMotion || std::ranges::any_of(a_effect.emitters, [](const EffectEmitterDesc &a_emitter)
    {
        return a_emitter.blendMode == EffectBlendMode::Alpha;
    });
    const bool hasIndexedEmitters =
        hasBlend || a_effect.emitters.size() != 1 || a_effect.emitters.front().name != k_defaultEffectEmitterName;
    const bool hasPlayback = hasIndexedEmitters || a_effect.emitters.front().playback != EffectPlayback{};
    const int version = hasAdvanced ? 7 : hasNodes ? 6 : hasMotion ? 5 : hasBlend ? 4 : hasIndexedEmitters ? 3 :
                        hasPlayback ? 2 : 1;
    std::string text = "formatVersion=" + std::to_string(version) + '\n';
    text += "assetId=" + a_effect.assetId + "\ntype=Effect\n";
    if (!hasIndexedEmitters)
    {
        append_effect_emitter(text, a_effect.emitters.front(), {}, version);
        return text;
    }
    text += "emitterCount=" + std::to_string(a_effect.emitters.size()) + '\n';
    for (std::size_t index = 0; index < a_effect.emitters.size(); ++index)
    {
        append_effect_emitter(text, a_effect.emitters[index], "emitter." + std::to_string(index) + '.', version);
    }
    return text;
}

namespace
{
/// @brief Editor と Pack 内の定義で同じ Texture スロットの未割当を拒否する
Result<void> verify_graph_maps(const MaterialAsset &a_material)
{
    const auto &surface = a_material.surface;
    return validate_material_graph_maps(
        surface.graph, {a_material.baseColorTexture.has_value(), a_material.metallicRoughnessTexture.has_value(),
                        surface.normalTexture.has_value(), surface.occlusionTexture.has_value(),
                        surface.emissiveTexture.has_value(), surface.anisotropyTexture.has_value(),
                        surface.coatNormalTexture.has_value()});
}
} // namespace

/// @brief UTF-8 定義から描画用の色・係数・型付き参照を所有する
Result<MaterialAsset> parse_material_asset(std::string_view a_text, Path a_source)
{
    try
    {
        auto fields = read_fields(a_text, k_materialKeys, k_materialVersions, k_maxMaterialAssetBytes);
        if (!fields.has_value())
        {
            return Result<MaterialAsset>::failure(*fields.try_error());
        }
        const auto &[version, id, type, baseColor, textureId, metallic, roughness, surfaceMapId,
                     alphaMode, alphaCutoff, overrideMode, overrideCutoff, normalMap, emissiveMap, occlusionMap,
                     red, green, blue, scale, strength, anisotropy, coat, coatRoughness, sheen,
                     directionMap, rotation, coatMap, coatScale, sheenR, sheenG, sheenB, sheenRoughness, graphText] =
            *fields.try_value();
        const bool hasLayers = version == "6" || version == "7";
        const bool hasAlpha = version == "4" || version == "5" || hasLayers;
        MaterialAsset material;
        if ((version == "7") != !graphText.empty() || (version != "7" && a_text.size() > k_maxDefinitionBytes))
        {
            return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_graph"});
        }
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
        if (version == "2" || version == "3" || (hasAlpha && (!metallic.empty() || !roughness.empty())))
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
        if (version == "3" || (hasAlpha && !surfaceMapId.empty()))
        {
            if (!material.metallicRoughness || !is_valid_asset_id(surfaceMapId) || surfaceMapId == textureId)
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
        if (hasAlpha)
        {
            const auto alpha = read_material_alpha(alphaMode, alphaCutoff);
            if (!alpha)
            {
                return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_alpha"});
            }
            material.alpha = *alpha;
            if (!overrideMode.empty() || !overrideCutoff.empty())
            {
                material.alphaOverride = read_material_alpha(overrideMode, overrideCutoff);
                if (!material.alphaOverride)
                {
                    return Result<MaterialAsset>::failure(
                        {ErrorCategory::InvalidArgument, "AssetCatalog.material_alpha_override"});
                }
            }
        }
        else if (!alphaMode.empty() || !alphaCutoff.empty() || !overrideMode.empty() || !overrideCutoff.empty())
        {
            return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_fields"});
        }
        if (version == "5" || hasLayers)
        {
            auto &surface = material.surface;
            auto &layers = surface.layers;
            const auto reference = [](std::string_view a_id, std::optional<std::string> &a_reference)
            {
                if (a_id.empty())
                {
                    return true;
                }
                if (!is_valid_asset_id(a_id))
                {
                    return false;
                }
                a_reference.emplace(a_id);
                return true;
            };
            if (hasLayers &&
                (!reference(directionMap, surface.anisotropyTexture) || !reference(coatMap, surface.coatNormalTexture) ||
                 !read_definition_number(rotation, layers.anisotropyRotationDegrees) ||
                 !read_definition_number(coatScale, layers.coatNormalScale) ||
                 !read_definition_number(sheenR, layers.sheenColor.x) ||
                 !read_definition_number(sheenG, layers.sheenColor.y) ||
                 !read_definition_number(sheenB, layers.sheenColor.z) ||
                 !read_definition_number(sheenRoughness, layers.sheenRoughness)))
            {
                return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_layers"});
            }
            if (!reference(normalMap, surface.normalTexture) || !reference(emissiveMap, surface.emissiveTexture) ||
                !reference(occlusionMap, surface.occlusionTexture) ||
                !read_definition_number(red, layers.emissive.x) || !read_definition_number(green, layers.emissive.y) ||
                !read_definition_number(blue, layers.emissive.z) || !read_definition_number(scale, layers.normalScale) ||
                !read_definition_number(strength, layers.occlusionStrength) ||
                !read_definition_number(anisotropy, layers.anisotropy) || !read_definition_number(coat, layers.clearCoat) ||
                !read_definition_number(coatRoughness, layers.coatRoughness) ||
                !read_definition_number(sheen, layers.sheen) || !is_valid_surface_layers(layers))
            {
                return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_surface"});
            }
        }
        if (!hasLayers &&
            std::ranges::any_of(std::span(*fields.try_value()).subspan(version == "5" ? 24 : 12), [](auto a_field)
                 { return !a_field.empty(); }))
        {
            return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_fields"});
        }
        if (version == "7")
        {
            auto graph = detail::parse_material_graph(graphText);
            if (!graph.has_value())
            {
                return Result<MaterialAsset>::failure(*graph.try_error());
            }
            material.surface.graph = graph.take_value();
            const auto verified = verify_graph_maps(material);
            if (!verified.has_value())
            {
                return Result<MaterialAsset>::failure(*verified.try_error());
            }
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
    const auto version = material_asset_format_version(a_material);
    std::string text = "version=" + std::to_string(version) + "\nassetId=";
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
    if (version >= 4u)
    {
        append_material_alpha(text, a_material.alpha, false);
        if (a_material.alphaOverride)
        {
            append_material_alpha(text, *a_material.alphaOverride, true);
        }
    }
    if (version >= 5u)
    {
        const auto &surface = a_material.surface;
        const auto &layers = surface.layers;
        const auto writeReference = [&](const char *a_key, const std::optional<std::string> &a_id)
        {
            if (a_id)
            {
                text += a_key + *a_id + '\n';
            }
        };
        writeReference("normalTexture=", surface.normalTexture);
        writeReference("emissiveTexture=", surface.emissiveTexture);
        writeReference("occlusionTexture=", surface.occlusionTexture);
        const auto writeNumber = [&](const char *a_key, float a_value)
        {
            text += a_key;
            append_float(text, a_value);
            text += '\n';
        };
        writeNumber("emissiveR=", layers.emissive.x);
        writeNumber("emissiveG=", layers.emissive.y);
        writeNumber("emissiveB=", layers.emissive.z);
        writeNumber("normalScale=", layers.normalScale);
        writeNumber("occlusionStrength=", layers.occlusionStrength);
        writeNumber("anisotropy=", layers.anisotropy);
        writeNumber("clearCoat=", layers.clearCoat);
        writeNumber("coatRoughness=", layers.coatRoughness);
        writeNumber("sheen=", layers.sheen);
        if (version >= 6u)
        {
            writeReference("anisotropyTexture=", surface.anisotropyTexture);
            writeReference("coatNormalTexture=", surface.coatNormalTexture);
            writeNumber("anisotropyRotationDegrees=", layers.anisotropyRotationDegrees);
            writeNumber("coatNormalScale=", layers.coatNormalScale);
            writeNumber("sheenR=", layers.sheenColor.x);
            writeNumber("sheenG=", layers.sheenColor.y);
            writeNumber("sheenB=", layers.sheenColor.z);
            writeNumber("sheenRoughness=", layers.sheenRoughness);
            if (version >= 7u)
            {
                text += "graph=" + detail::serialize_material_graph(surface.graph) + '\n';
            }
        }
    }
    return text;
}

namespace
{
/// @brief Material が使用する 2D Map の役割と要求色空間を定義する
struct MaterialMap final
{
    const char *field;
    const std::optional<std::string> &id;
    std::optional<TextureColorSpace> space;
};

/// @brief 呼出中だけ借用し、画像の再設定と Material 保存の両方で使う
std::array<MaterialMap, 7> material_maps(const MaterialAsset &a_material, bool a_checkBaseColorSpace = true)
{
    // 旧データでは Linear の Base Color も使われているため、色空間を制限するのは新規割り当てと色空間変更時のみ
    const auto baseSpace = a_checkBaseColorSpace ? std::optional{TextureColorSpace::Srgb} : std::nullopt;
    return {{{"baseColorTexture", a_material.baseColorTexture, baseSpace},
             {"metallicRoughnessTexture", a_material.metallicRoughnessTexture, TextureColorSpace::Linear},
             {"normalTexture", a_material.surface.normalTexture, TextureColorSpace::Linear},
             {"emissiveTexture", a_material.surface.emissiveTexture, TextureColorSpace::Srgb},
             {"occlusionTexture", a_material.surface.occlusionTexture, TextureColorSpace::Linear},
             {"anisotropyTexture", a_material.surface.anisotropyTexture, TextureColorSpace::Linear},
             {"coatNormalTexture", a_material.surface.coatNormalTexture, TextureColorSpace::Linear}}};
}

/// @brief 線形係数の範囲、Map の存在と種類、色空間を保存・読込時に照合する
Result<void> verify_material_surface(const AssetCatalog &a_catalog, const MaterialAsset &a_material,
                                     bool a_checkBaseColorSpace)
{
    if (!is_valid_surface_layers(a_material.surface.layers))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_surface"});
    }
    if (a_material.metallicRoughnessTexture &&
        (!a_material.metallicRoughness || a_material.baseColorTexture == a_material.metallicRoughnessTexture))
    {
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness_texture"});
    }
    for (const auto &map : material_maps(a_material, a_checkBaseColorSpace))
    {
        if (!map.id)
        {
            continue;
        }
        const auto texture = a_catalog.texture(*map.id);
        const auto reference = ": " + a_material.source.utf8() + " [" + map.field + "] -> " + *map.id;
        if (!texture.has_value())
        {
            auto error = *texture.try_error();
            error.operation += reference;
            return Result<void>::failure(std::move(error));
        }
        if ((*texture.try_value())->isCube || (map.space && (*texture.try_value())->colorSpace != *map.space))
        {
            const auto requirement = (*texture.try_value())->isCube ? ".requires_2d"
                : map.space == TextureColorSpace::Linear ? ".requires_linear" : ".requires_srgb";
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                std::string("AssetCatalog.") + map.field + requirement + reference});
        }
    }
    return Result<void>::success();
}
/// @brief 保存候補で差し替えた後の全経路を確認し、参照元で初めて上限を超える場合も保存前に拒否する
Result<void> validate_effect_links(const AssetCatalog &a_catalog, const EffectAsset *a_replacement = nullptr)
{
    const auto resolve = [&](const std::string &a_id)
    {
        return a_replacement && a_id == a_replacement->assetId
                   ? Result<const EffectAsset *>::success(a_replacement)
                   : a_catalog.effect(a_id);
    };
    for (const auto &entry : a_catalog.effects())
    {
        const auto &effect = a_replacement && entry.assetId == a_replacement->assetId ? *a_replacement : entry;
        for (const auto id : effect_texture_asset_ids(effect))
        {
            const auto texture = a_catalog.texture(id);
            if (!texture.has_value())
            {
                auto error = *texture.try_error();
                error.operation += ": " + effect.source.utf8() + " [textureAssetId] -> " + std::string(id);
                return Result<void>::failure(std::move(error));
            }
            if ((*texture.try_value())->isCube)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument,
                    "AssetCatalog.effect_texture.requires_2d: " + effect.source.utf8() + " -> " + std::string(id)});
            }
        }
        for (const auto id : effect_reference_asset_ids(effect, AssetKind::Model))
        {
            const auto model = a_catalog.model(id);
            if (!model.has_value())
            {
                auto error = *model.try_error();
                error.operation += ": " + effect.source.utf8() + " [modelAssetId] -> " + std::string(id);
                return Result<void>::failure(std::move(error));
            }
        }
        for (const auto id : effect_reference_asset_ids(effect, AssetKind::Material))
        {
            const auto material = a_catalog.material(id);
            if (!material.has_value())
            {
                auto error = *material.try_error();
                error.operation += ": " + effect.source.utf8() + " [materialAssetId] -> " + std::string(id);
                return Result<void>::failure(std::move(error));
            }
        }
        for (const auto id : effect_reference_asset_ids(effect, EffectNodeKind::Audio))
        {
            const auto audio = a_catalog.audio(id);
            if (!audio.has_value())
            {
                auto error = *audio.try_error();
                error.operation += ": " + effect.source.utf8() + " [audio] -> " + std::string(id);
                return Result<void>::failure(std::move(error));
            }
        }
        auto valid = detail::validate_effect_tree(effect, resolve);
        if (!valid.has_value())
        {
            auto error = *valid.try_error();
            error.operation += ": " + effect.source.utf8();
            return Result<void>::failure(std::move(error));
        }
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
        catalog.m_effects = std::move(entries.try_value()->effects);
        auto tablesValid = validate_data_table_links(catalog.m_tables);
        if (!tablesValid.has_value())
        {
            return Result<AssetCatalog>::failure(*tablesValid.try_error());
        }
        for (const auto &material : catalog.m_materials)
        {
            const auto map = verify_material_surface(catalog, material, false);
            if (!map.has_value())
            {
                return Result<AssetCatalog>::failure(*map.try_error());
            }
        }
        auto effectsValid = validate_effect_links(catalog);
        if (!effectsValid.has_value())
        {
            return Result<AssetCatalog>::failure(*effectsValid.try_error());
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
    {
        return Result<void>::success();
    }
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
    case AssetKind::Video:
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.video_requires_pack"});
    case AssetKind::Font:
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.font_requires_pack"});
    case AssetKind::Effect:
    {
        const auto found = effect(a_id.text());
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
                               find_asset(m_audio, a_assetId) || find_asset(m_effects, a_assetId);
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
                               find_asset(m_audio, a_assetId) || find_asset(m_effects, a_assetId);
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
                               find_asset(m_audio, a_assetId) || find_asset(m_effects, a_assetId);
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
                               find_asset(m_models, a_assetId) || find_asset(m_tables, a_assetId) ||
                               find_asset(m_effects, a_assetId);
    return assetResult::failure({ErrorCategory::InvalidArgument,
                                 hasOtherAsset ? "AssetCatalog.type_mismatch" : "AssetCatalog.missing_audio"});
}

Result<const EffectAsset *> AssetCatalog::effect(std::string_view a_assetId) const
{
    using effectResult = Result<const EffectAsset *>;
    if (!is_valid_asset_id(a_assetId))
    {
        return effectResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.invalid_id"});
    }
    if (const auto *asset = find_asset(m_effects, a_assetId))
    {
        return effectResult::success(asset);
    }
    const bool hasOtherAsset = find_asset(m_textures, a_assetId) || find_asset(m_materials, a_assetId) ||
                               find_asset(m_models, a_assetId) || find_asset(m_tables, a_assetId) ||
                               find_asset(m_audio, a_assetId);
    return effectResult::failure({ErrorCategory::InvalidArgument,
                                  hasOtherAsset ? "AssetCatalog.type_mismatch" : "AssetCatalog.missing_effect"});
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

std::span<const EffectAsset> AssetCatalog::effects() const noexcept
{
    return m_effects;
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
            find_asset(entries.try_value()->audio, a_assetId) || find_asset(entries.try_value()->effects, a_assetId))
        {
            return Result<TextureAsset>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_id"});
        }
        auto meta = a_source.parent().join(a_source.filename() + std::string(k_metaExtension));
        if (!meta.has_value())
        {
            return Result<TextureAsset>::failure(*meta.try_error());
        }
        auto shape = read_texture_shape(a_files, a_source);
        if (!shape.has_value())
        {
            return Result<TextureAsset>::failure(*shape.try_error());
        }
        const auto colorSpace = a_colorSpace == TextureColorSpace::Srgb ? "sRGB" : "Linear";
        TextureAsset asset{std::string(a_assetId), a_source, a_colorSpace, false, *shape.try_value()};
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
        for (const auto &material : materials)
        {
            const char *field = nullptr;
            for (const auto &map : material_maps(material))
            {
                if (map.space != a_colorSpace && map.id == texture->assetId)
                {
                    field = map.field;
                    break;
                }
            }
            if (field)
            {
                const auto requirement = a_colorSpace == TextureColorSpace::Linear ? ".requires_srgb: " : ".requires_linear: ";
                return Result<void>::failure({ErrorCategory::InvalidArgument, std::string("AssetCatalog.") + field +
                    requirement + material.source.utf8() + " [" + field + "] -> " + texture->source.utf8()});
            }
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
        // 既存の定義を置換する前に、未接続や不正な演算、Texture の割り当て解除を検出する
        const auto program = compile_material_graph(updated.surface.graph);
        if (!program.has_value())
        {
            return Result<void>::failure(*program.try_error());
        }
        auto verified = verify_graph_maps(updated);
        if (!verified.has_value())
        {
            return verified;
        }
        const bool hasNewBaseColor = updated.baseColorTexture != material->baseColorTexture;
        auto map = verify_material_surface(*catalog.try_value(), updated, hasNewBaseColor);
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
                                     std::optional<std::string> a_metallicRoughnessTexture,
                                     const std::optional<MaterialAlpha> *a_alphaOverride,
                                     const MaterialSurface *a_surface,
                                     const std::optional<std::string> *a_baseColorTexture)
{
    if (!is_valid_base_color(a_color))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_base_color"});
    }
    if (a_values && !is_valid_metallic_roughness(*a_values))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_metallic_roughness"});
    }
    if (a_alphaOverride && *a_alphaOverride && !is_valid_material_alpha(**a_alphaOverride))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetCatalog.material_alpha_override"});
    }
    return update_material(a_files, a_contentRoot, a_source, [&](MaterialAsset &a_material)
    {
        a_material.baseColor = a_color;
        a_material.metallicRoughness = a_values;
        a_material.metallicRoughnessTexture = std::move(a_metallicRoughnessTexture);
        if (a_baseColorTexture)
        {
            a_material.baseColorTexture = *a_baseColorTexture;
        }
        if (a_alphaOverride)
        {
            a_material.alphaOverride = *a_alphaOverride;
        }
        if (a_surface)
        {
            a_material.surface = *a_surface;
        }
    });
}

Result<void> set_model_lod_levels(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                 std::span<const ModelLodLevel> a_levels)
{
    using R = Result<void>;
    if (!is_valid_model_lod_levels(a_levels))
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.lod_levels"});
    }
    try
    {
        const auto catalog = AssetCatalog::load(a_files, a_contentRoot);
        if (!catalog.has_value())
        {
            return R::failure(*catalog.try_error());
        }
        const auto models = catalog.try_value()->models();
        const auto found = std::ranges::find(models, a_source.utf8(),
            [](const ModelAsset &a_model) { return a_model.source.utf8(); });
        if (found == models.end())
        {
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.lod_model_not_registered"});
        }
        auto model = read_model_asset(a_files, found->source);
        if (!model.has_value())
        {
            return R::failure(*model.try_error());
        }
        auto &value = *model.try_value();
        if (value.asset.assetId != found->assetId)
        {
            return R::failure({ErrorCategory::InvalidState, "ModelAsset.lod_model_changed"});
        }
        if (std::ranges::equal(value.asset.lodLevels, a_levels))
        {
            return R::success();
        }
        if (value.asset.meshes.empty())
        {
            // 旧 Model は全 Geometry に一つの既定 Material を持つ。区分を一つだけ作り元の描画を保つ
            value.asset.materialSlots.push_back({"default", "Default", std::move(value.asset.materialAssetId)});
            value.asset.materialAssetId.reset();
            value.asset.meshes.push_back({"Default", 0, static_cast<std::uint32_t>(value.mesh.positions().size()),
                                          {{0, value.mesh.index_count(), "default"}}});
        }
        value.asset.lodLevels.assign(a_levels.begin(), a_levels.end());
        const auto encoded = encode_model_asset(value.asset, value.mesh);
        if (!encoded.has_value())
        {
            return R::failure(*encoded.try_error());
        }
        const auto saved = a_files.replace_file(value.asset.source, *encoded.try_value());
        return saved.has_value() ? R::success() : R::failure(*saved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}

Result<std::uint64_t> audio_frame_count(IFileSystem &a_files, const AudioAsset &a_asset)
{
    try
    {
        auto clip = open_audio_file(a_files, a_asset, {});
        return clip.has_value() ? audio::frame_count(clip.take_value())
                                : Result<std::uint64_t>::failure(*clip.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::uint64_t>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}

Result<void> validate_audio_definition(IFileSystem &a_files, const Path &a_definition)
{
    try
    {
        const auto regular = verify_audio_path(a_files, a_definition, FileType::Regular);
        if (!regular.has_value())
        {
            return Result<void>::failure(*regular.try_error());
        }
        const auto asset = read_audio_asset(a_files, a_definition);
        return asset.has_value() ? validate_audio_range(a_files, *asset.try_value())
                                 : Result<void>::failure(*asset.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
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
            const auto valid = validate_audio_range(a_files, *existing);
            return valid.has_value() ? Result<AudioAsset>::success(*existing)
                                     : Result<AudioAsset>::failure(*valid.try_error());
        }
        if (find_asset(catalog.audio, a_assetId) || find_asset(catalog.textures, a_assetId) ||
            find_asset(catalog.materials, a_assetId) || find_asset(catalog.models, a_assetId) ||
            find_asset(catalog.tables, a_assetId) || find_asset(catalog.effects, a_assetId))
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
        const auto valid = validate_audio_range(a_files, *parsed.try_value());
        if (!valid.has_value())
        {
            return Result<AudioAsset>::failure(*valid.try_error());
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
        const auto valid = validate_audio_range(a_files, asset);
        if (!valid.has_value())
        {
            return Result<AudioAsset>::failure(*valid.try_error());
        }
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

namespace
{
/// @brief Material・Effect の新規作成時に配置先と ID を共通検証し、既定値を上書きなしで公開する
template <typename Asset>
Result<Asset> create_definition(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_file,
                                std::string_view a_assetId, std::string_view a_extension,
                                std::string (*a_serialize)(const Asset &))
{
    using assetResult = Result<Asset>;
    try
    {
        if (!a_contentRoot.is_absolute() || !a_file.is_absolute() || !has_extension(a_file, a_extension) ||
            !is_valid_asset_id(a_assetId))
        {
            return assetResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.create_arguments"});
        }
        const auto &root = a_contentRoot.utf8();
        const auto prefix = root.ends_with('/') ? root : root + '/';
        if (!a_file.utf8().starts_with(prefix) || a_file.utf8().size() <= prefix.size())
        {
            return assetResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.outside_root"});
        }
        // 選んだフォルダが Link へ差し替わっていれば、Asset を Content の外へ書き出さない
        for (auto parent = a_file.parent();; parent = parent.parent())
        {
            auto info = a_files.stat(parent);
            if (!info.has_value())
            {
                return assetResult::failure(*info.try_error());
            }
            if (!*info.try_value() || (*info.try_value())->type != FileType::Directory)
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.parent:" + parent.utf8()});
            }
            if (parent.utf8() == root)
            {
                break;
            }
        }
        const auto entries = scan_catalog(a_files, a_contentRoot);
        if (!entries.has_value())
        {
            return assetResult::failure(*entries.try_error());
        }
        const auto &catalog = *entries.try_value();
        if (find_asset(catalog.effects, a_assetId) || find_asset(catalog.textures, a_assetId) ||
            find_asset(catalog.materials, a_assetId) || find_asset(catalog.models, a_assetId) ||
            find_asset(catalog.tables, a_assetId) || find_asset(catalog.audio, a_assetId))
        {
            return assetResult::failure({ErrorCategory::InvalidArgument, "AssetCatalog.duplicate_id"});
        }
        Asset asset{std::string(a_assetId), a_file};
        const auto text = a_serialize(asset);
        const auto published = publish_metadata(a_files, a_file, a_assetId, text);
        return published.has_value() ? assetResult::success(std::move(asset))
                                     : assetResult::failure(*published.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return assetResult::failure({ErrorCategory::PlatformFailure, "AssetCatalog.allocation"});
    }
}
} // namespace

Result<MaterialAsset> create_material_asset(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_file,
                                           std::string_view a_assetId)
{
    return create_definition(a_files, a_contentRoot, a_file, a_assetId, ".cuemat", serialize_material_asset);
}

Result<EffectAsset> create_effect_asset(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_file,
                                       std::string_view a_assetId)
{
    return create_definition(a_files, a_contentRoot, a_file, a_assetId, ".cuefx", serialize_effect_asset);
}

Result<void> save_effect_module_library(IFileSystem &a_files, const Path &a_path,
                                        std::span<const EffectModule> a_modules)
{
    try
    {
        if (!a_path.is_absolute() || !has_extension(a_path, ".cuefxmodule") || a_modules.empty() ||
            !is_valid_effect_modules(a_modules))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectModule.library_arguments"});
        }
        // 既存のライブラリを上書きせず、全モジュールを書き終えたファイルだけを公開する
        const auto text = "cuefxmodule=1\n" + serialize_effect_modules(a_modules) + '\n';
        return publish_metadata(a_files, a_path, "modules", text);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EffectModule.library_allocation"});
    }
}

Result<void> save_effect_asset(IFileSystem &a_files, const Path &a_contentRoot, const EffectAsset &a_effect)
{
    try
    {
        const auto valid = validate_effect_asset(a_effect);
        if (!valid.has_value())
        {
            return Result<void>::failure(*valid.try_error());
        }
        const auto catalog = AssetCatalog::load(a_files, a_contentRoot);
        if (!catalog.has_value())
        {
            return Result<void>::failure(*catalog.try_error());
        }
        const auto current = catalog.try_value()->effect(a_effect.assetId);
        if (!current.has_value())
        {
            return Result<void>::failure(*current.try_error());
        }
        if ((*current.try_value())->source.utf8() != a_effect.source.utf8())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "EffectAsset.definition_changed"});
        }
        auto links = validate_effect_links(*catalog.try_value(), &a_effect);
        if (!links.has_value())
        {
            return links;
        }
        const auto text = serialize_effect_asset(a_effect);
        if (text.size() > k_maxEffectAssetBytes)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.size_limit"});
        }
        const auto saved = a_files.replace_file(a_effect.source, std::as_bytes(std::span(text)));
        return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "EffectAsset.allocation"});
    }
}
} // namespace cue
