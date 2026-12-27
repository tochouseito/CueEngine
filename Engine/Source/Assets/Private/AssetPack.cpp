#include <Assets/AssetPack.h>

#include <algorithm>
#include <array>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

#include <Assets/BuiltinMesh.h>
#include <Assets/SceneAssetFormat.h>
#include <Foundation/CpuMemory.h>
#include <Foundation/Utf8.h>
#include <Jobs/JobSystem.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/AsyncFile.h>
#include <Platform/FileSystem.h>

#include "ModelAssetFormat.h"

namespace cue
{
namespace
{
constexpr std::string_view k_legacyMagic = "CUEPACK1";
constexpr std::string_view k_indexedMagic = "CUEPACK2";
constexpr std::string_view k_sceneMagic = "CUEPACK3";
constexpr std::string_view k_shaderMagic = "CUEPACK4";
constexpr std::string_view k_tableMagic = "CUEPACK5";
constexpr std::string_view k_audioMagic = "CUEPACK6";
constexpr std::string_view k_effectMagic = "CUEPACK7";
constexpr std::string_view k_mediaMagic = "CUEPACK8";
constexpr std::size_t k_videoHeaderSize = 24;
constexpr std::size_t k_maxVideoBytes = 256 * 1024 * 1024;
constexpr std::size_t k_fontHeaderSize = 16;
constexpr std::size_t k_maxFontBytes = 64 * 1024 * 1024;
constexpr std::size_t k_headerSize = 16;
constexpr std::size_t k_assetIdSize = 36;
constexpr std::size_t k_legacyEntrySize = 56;
constexpr std::size_t k_entrySize = 72;
constexpr std::size_t k_dependencySize = 4;
constexpr std::uint32_t k_maxEntries = 65536;
// 起動 Scene の直接参照と Model／Material の下位参照を含め、索引の確保量を制限する
constexpr std::uint32_t k_maxDependencies = 2 * k_maxEntries;
constexpr std::uint64_t k_maxMaterialSize = k_maxMaterialAssetBytes;
// Shader は起動時に選択用 Table へまとめて読込するため、単体と全体の容量を制限する
constexpr std::size_t k_maxShaderKeySize = 4096;
constexpr std::size_t k_minDxbcSize = 32;
constexpr std::uint64_t k_maxShaderBytecodeSize = 16 * 1024 * 1024;
constexpr std::uint64_t k_maxTotalShaderSize = 64 * 1024 * 1024;
constexpr std::uint64_t k_maxPackedTableBytes = 64 * 1024 * 1024;
// Audio は固定の Metadata に続いて WAV/Ogg のストリームをそのまま格納する
constexpr std::size_t k_audioHeaderSize = 24;

/// @brief Pack Writer の型番号を読み、型ごとの読み込み容量を検証する
std::optional<AssetKind> read_asset_kind(std::uint32_t a_kind, std::uint64_t a_size, bool a_hasScene,
                                        bool a_hasShaders, bool a_hasTables, bool a_hasAudio, bool a_hasEffects,
                                        bool a_hasMedia) noexcept
{
    switch (a_kind)
    {
    case 1:
        if (a_size > k_ddsHeaderSize && a_size <= k_maxDdsSize)
        {
            return AssetKind::Texture;
        }
        break;
    case 2:
        if (a_size != 0 && a_size <= k_maxMaterialSize)
        {
            return AssetKind::Material;
        }
        break;
    case 3:
        if (a_size > detail::k_modelHeaderSize && a_size <= detail::k_maxModelSize)
        {
            return AssetKind::Model;
        }
        break;
    case 4:
        // 索引では合計を制限し、本文を解釈する Scene 側で Cook 専用の先頭行と制作本文を別々に検査する
        if (a_hasScene && a_size != 0 && a_size <= k_maxPackedSceneBytes)
        {
            return AssetKind::Scene;
        }
        break;
    case 5:
        if (a_hasShaders && a_size > sizeof(std::uint32_t) + k_minDxbcSize &&
            a_size <= sizeof(std::uint32_t) + k_maxShaderKeySize + k_maxShaderBytecodeSize)
            return AssetKind::Shader;
        break;
    case 6:
        if (a_hasScene && a_size != 0 && a_size <= k_maxSceneAssetBytes)
        {
            return AssetKind::Prefab;
        }
        break;
    case 7:
        if (a_hasTables && a_size != 0 && a_size <= k_maxDataTableBytes)
        {
            return AssetKind::Table;
        }
        break;
    case 8:
        if (a_hasAudio && a_size > k_audioHeaderSize && a_size <= k_audioHeaderSize + k_maxAudioStreamBytes)
        {
            return AssetKind::Audio;
        }
        break;
    case 9:
        if (a_hasEffects && a_size != 0 && a_size <= k_maxEffectAssetBytes)
        {
            return AssetKind::Effect;
        }
        break;
    case 10:
        if (a_hasMedia && a_size > k_fontHeaderSize && a_size <= k_fontHeaderSize + k_maxFontBytes)
        {
            return AssetKind::Font;
        }
        break;
    case 11:
        if (a_hasMedia && a_size > k_videoHeaderSize && a_size <= k_videoHeaderSize + k_maxVideoBytes)
        {
            return AssetKind::Video;
        }
        break;
    }
    return std::nullopt;
}

/// @brief ファイルの Little Endian 整数を Native のアラインメントに依存せず復元する
template <class T>
T read_number(std::span<const std::byte> a_bytes, std::size_t a_offset) noexcept
{
    T number = 0;
    for (std::size_t index = 0; index < sizeof(T); ++index)
    {
        number |= static_cast<T>(std::to_integer<unsigned char>(a_bytes[a_offset + index])) << (index * 8);
    }
    return number;
}

/// @brief Shader の照合に使う Key が欠損せず、診断にも安全に出力できることを確認する
bool is_valid_shader_key(std::string_view a_key) noexcept
{
    if (!is_valid_utf8_text(a_key) || std::ranges::any_of(a_key, [](unsigned char a_character)
        { return a_character < 0x20 || a_character == 0x7f; }))
        return false;
    // 最後の欄は空でもよい。Source・Entry Point・Profile の各欄は必須
    for (int field = 0; field < 3; ++field)
    {
        const auto separator = a_key.find('|');
        if (separator == 0 || separator == std::string_view::npos)
        {
            return false;
        }
        a_key.remove_prefix(separator + 1);
    }
    return true;
}

/// @brief DXBC の外枠を検証する。Shader Program 自体の検証は Renderer が行う
bool is_valid_dxil_container(std::span<const std::byte> a_data) noexcept
{
    if (a_data.size() < k_minDxbcSize ||
        std::string_view(reinterpret_cast<const char *>(a_data.data()), 4) != "DXBC" ||
        read_number<std::uint32_t>(a_data, 24) != a_data.size())
        return false;

    const auto partCount = read_number<std::uint32_t>(a_data, 28);
    if (partCount == 0 || partCount > (a_data.size() - k_minDxbcSize) / sizeof(std::uint32_t))
    {
        return false;
    }
    const auto partsBegin = k_minDxbcSize + partCount * sizeof(std::uint32_t);
    bool hasDxil = false;
    for (std::size_t index = 0; index < partCount; ++index)
    {
        const auto offset = read_number<std::uint32_t>(a_data, k_minDxbcSize + index * sizeof(std::uint32_t));
        constexpr std::size_t partHeaderSize = 8;
        if (offset < partsBegin || offset > a_data.size() - partHeaderSize)
        {
            return false;
        }
        const auto size = read_number<std::uint32_t>(a_data, offset + 4);
        if (size > a_data.size() - offset - partHeaderSize)
        {
            return false;
        }
        if (std::string_view(reinterpret_cast<const char *>(a_data.data() + offset), 4) == "DXIL")
        {
            if (hasDxil || size == 0)
            {
                return false;
            }
            hasDxil = true;
        }
    }
    return hasDxil;
}

/// @brief 部分読込を繰り返し、索引が指す全範囲の取得を確認する
Result<void> read_extent(IFile &a_file, std::uint64_t a_base, std::span<std::byte> a_target)
{
    const auto seek = a_file.seek(static_cast<std::int64_t>(a_base), SeekOrigin::Begin);
    if (!seek.has_value())
    {
        return Result<void>::failure(*seek.try_error());
    }
    if (*seek.try_value() != a_base)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPack.seek"});
    }
    while (!a_target.empty())
    {
        const auto progress = a_file.read(a_target);
        if (!progress.has_value())
        {
            return Result<void>::failure(*progress.try_error());
        }
        const auto count = *progress.try_value();
        if (count == 0 || count > a_target.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPack.truncated"});
        }
        a_target = a_target.subspan(count);
    }
    return Result<void>::success();
}

/// @brief 索引が省略・追加した Material を拒否し、旧 Pack では本文の依存を補完する
template <typename Find>
Result<void> verify_model_dependencies(const AssetPackEntry &a_entry, const ModelAsset &a_model,
                                      bool a_hasIndex, Find a_find, std::vector<AssetId> *a_legacyDeps = nullptr)
{
    using R = Result<void>;
    const auto version = model_asset_format_version(a_model);
    if (a_entry.formatVersion != version)
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetPack.model_version:" + a_entry.id.text()});
    }
    const auto references = detail::model_material_ids(a_model);
    for (const auto id : references)
    {
        const auto *entry = a_find(id);
        if (!entry)
        {
            return R::failure({ErrorCategory::InvalidArgument, "AssetPack.missing_dependency:" + std::string(id)});
        }
        if (entry->id.kind() != AssetKind::Material)
        {
            return R::failure({ErrorCategory::InvalidArgument, "AssetPack.dependency_type:" + std::string(id)});
        }
        if (a_legacyDeps)
        {
            a_legacyDeps->push_back(entry->id);
        }
    }
    if (a_hasIndex && !std::ranges::equal(a_entry.dependencies, references, {},
                                        [](const AssetId &a_id) { return std::string_view(a_id.text()); }))
        return R::failure({ErrorCategory::InvalidArgument, "AssetPack.dependency_mismatch:" + a_entry.id.text()});
    return R::success();
}

/// @brief 本文の Texture 参照を索引順に検証し、旧 Pack の場合は本文から依存を補う
template <typename Find>
Result<void> verify_material_dependencies(const AssetPackEntry &a_entry, const MaterialAsset &a_material,
                                         bool a_hasIndex, Find a_find, std::vector<AssetId> *a_legacyDeps = nullptr)
{
    using R = Result<void>;
    std::array<std::string_view, 7> ids{};
    std::size_t count = 0;
    if (a_material.baseColorTexture)
    {
        ids[count++] = *a_material.baseColorTexture;
    }
    if (a_material.metallicRoughnessTexture)
    {
        ids[count++] = *a_material.metallicRoughnessTexture;
    }
    const auto &surface = a_material.surface;
    for (const auto *id : {&surface.normalTexture, &surface.emissiveTexture, &surface.occlusionTexture,
                           &surface.anisotropyTexture, &surface.coatNormalTexture})
    {
        if (*id)
        {
            ids[count++] = **id;
        }
    }
    // 共有 ORM 画像や色と発光で兼用する画像は索引に一度だけ載る
    auto references = std::span(ids).first(count);
    std::ranges::sort(references);
    references = references.first(static_cast<std::size_t>(std::ranges::unique(references).begin() - references.begin()));
    for (const auto id : references)
    {
        const auto *entry = a_find(id);
        if (!entry)
        {
            return R::failure({ErrorCategory::InvalidArgument, "AssetPack.missing_dependency:" + std::string(id)});
        }
        if (entry->id.kind() != AssetKind::Texture)
        {
            return R::failure({ErrorCategory::InvalidArgument, "AssetPack.dependency_type:" + std::string(id)});
        }
        if (a_legacyDeps)
        {
            a_legacyDeps->push_back(entry->id);
        }
    }
    if (a_hasIndex && !std::ranges::equal(a_entry.dependencies, references, {},
                                        [](const AssetId &a_id) { return std::string_view(a_id.text()); }))
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetPack.dependency_mismatch:" + a_entry.id.text()});
    }
    return R::success();
}
} // namespace

/// @brief 旧来の同期 File だけが Cursor を持ち、位置指定 I/O と CPU Decode を待たせない
struct AssetPack::CursorFile final
{
    /// @brief 開いた File の一意所有権を受け取る
    explicit CursorFile(std::unique_ptr<IFile> a_file) noexcept : file(std::move(a_file))
    {
    }

    std::unique_ptr<IFile> file;
    std::mutex access;
};

/// @brief 同期・非同期 I/O が所有した範囲を、そのまま解析へ渡す
struct AssetPack::ReadBuffer final
{
    MemoryBuffer data;

    /// @brief Range の所有者が変わるまで格納済みの全バイトを借用する
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept
    {
        return data.bytes();
    }

    /// @brief I/O 完了済みの所有領域を CPU Job へ渡す。成功時は Decode 結果が必要な領域を引き継ぐ
    template <class Decode>
    [[nodiscard]] auto decode(Decode a_decode, std::stop_token a_stop, JobSystem *a_cpuJobs) &&
        -> decltype(a_decode(std::declval<ReadBuffer &&>()))
    {
        using decodeResult = decltype(a_decode(std::declval<ReadBuffer &&>()));
        const auto cancelled = []
        { return decodeResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"}); };
        if (a_stop.stop_requested())
        {
            return cancelled();
        }
        if (!a_cpuJobs)
        {
            auto result = a_decode(std::move(*this));
            if (a_stop.stop_requested())
            {
                return cancelled();
            }
            return result;
        }

        struct DecodeWork final
        {
            ReadBuffer payload;
            std::optional<decodeResult> result;
        };
        auto work = std::make_shared<DecodeWork>(DecodeWork{std::move(*this), std::nullopt});
        auto submitted = a_cpuJobs->submit([work, decode = std::move(a_decode), a_stop](std::stop_token a_jobStop)
        {
            if (a_stop.stop_requested() || a_jobStop.stop_requested())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
            }
            work->result.emplace(decode(std::move(work->payload)));
            return Result<void>::success();
        });
        if (!submitted.has_value())
        {
            return decodeResult::failure(*submitted.try_error());
        }

        // I/O Worker からのみ待つ。Job 完了確認後に Decode の成否を移す
        auto finished = a_cpuJobs->wait(*submitted.try_value());
        if (a_stop.stop_requested())
        {
            return cancelled();
        }
        if (!finished.has_value())
        {
            return decodeResult::failure(*finished.try_error());
        }
        return std::move(*work->result);
    }
};

AssetPack::AssetPack() = default;
AssetPack::AssetPack(AssetPack &&) noexcept = default;
AssetPack &AssetPack::operator=(AssetPack &&) noexcept = default;
AssetPack::~AssetPack() = default;

Result<AssetPack> AssetPack::open(IFileSystem &a_files, const Path &a_file)
{
    auto allocator = create_cpu_allocator(CpuMemoryUse::Asset);
    if (!allocator.has_value())
    {
        return Result<AssetPack>::failure(*allocator.try_error());
    }
    auto opened = open(a_files, a_file, **allocator.try_value());
    if (auto *pack = opened.try_value())
    {
        pack->m_ownedAllocator = allocator.take_value();
    }
    return opened;
}

Result<AssetPack> AssetPack::open(IFileSystem &a_files, const Path &a_file, const MemoryAllocator &a_allocator)
{
    using packResult = Result<AssetPack>;
    if (!a_file.is_absolute())
    {
        return packResult::failure({ErrorCategory::InvalidArgument, "AssetPack.absolute_path"});
    }
    try
    {
        auto opened = a_files.open(a_file);
        if (!opened.has_value())
        {
            return packResult::failure(*opened.try_error());
        }
        AssetPack pack;
        pack.m_cursorFile = std::make_unique<CursorFile>(opened.take_value());
        pack.m_allocator = &a_allocator;
        const auto length = pack.m_cursorFile->file->size();
        if (!length.has_value())
        {
            return packResult::failure(*length.try_error());
        }
        return initialize(std::move(pack), *length.try_value(), true);
    }
    catch (const std::bad_alloc &)
    {
        return packResult::failure({ErrorCategory::PlatformFailure, "AssetPack.allocation"});
    }
}

Result<AssetPack> AssetPack::open_async(IFileSystem &a_files, const Path &a_file,
                                       const MemoryAllocator &a_allocator, std::stop_token a_stop)
{
    return open_positioned(a_files, a_file, a_allocator, a_stop, true);
}

Result<AssetPack> AssetPack::open_index_async(IFileSystem &a_files, const Path &a_file,
                                             const MemoryAllocator &a_allocator, std::stop_token a_stop)
{
    return open_positioned(a_files, a_file, a_allocator, a_stop, false);
}

Result<AssetPack> AssetPack::open_positioned(IFileSystem &a_files, const Path &a_file,
                                             const MemoryAllocator &a_allocator, std::stop_token a_stop,
                                             bool a_loadMetadata)
{
    using packResult = Result<AssetPack>;
    if (a_stop.stop_requested())
    {
        return packResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    if (!a_file.is_absolute())
    {
        return packResult::failure({ErrorCategory::InvalidArgument, "AssetPack.absolute_path"});
    }
    try
    {
        auto opened = a_files.open_async(a_file);
        if (!opened.has_value())
        {
            return packResult::failure(*opened.try_error());
        }
        AssetPack pack;
        pack.m_asyncFile = opened.take_value();
        pack.m_allocator = &a_allocator;
        pack.m_stop = std::move(a_stop);
        const auto length = pack.m_asyncFile->size();
        if (!length.has_value())
        {
            return packResult::failure(*length.try_error());
        }
        return initialize(std::move(pack), *length.try_value(), a_loadMetadata);
    }
    catch (const std::bad_alloc &)
    {
        return packResult::failure({ErrorCategory::PlatformFailure, "AssetPack.allocation"});
    }
}

Result<AssetPack> AssetPack::initialize(AssetPack a_pack, std::uint64_t a_fileSize, bool a_loadMetadata)
{
    using packResult = Result<AssetPack>;
    const auto index = a_pack.load_index(a_fileSize);
    if (!index.has_value())
    {
        return packResult::failure(*index.try_error());
    }
    if (a_loadMetadata)
    {
        const auto metadata = a_pack.load_metadata();
        if (!metadata.has_value())
        {
            return packResult::failure(*metadata.try_error());
        }
    }
    if (a_pack.m_stop.stop_requested())
    {
        return packResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }

    // 組み込み Mesh は Payload のない仮想 Entry として登録する
    a_pack.m_builtinModels.reserve(k_builtinMeshIds.size());
    for (const auto id : k_builtinMeshIds)
    {
        auto model = AssetId::parse(id, AssetKind::Model);
        if (!model.has_value())
        {
            return packResult::failure(*model.try_error());
        }
        a_pack.m_builtinModels.push_back({model.take_value(), 1, 0, 0, {}});
    }
    return packResult::success(std::move(a_pack));
}

Result<void> AssetPack::load_index(std::uint64_t a_fileSize)
{
    using indexResult = Result<void>;
    if (a_fileSize < k_headerSize || a_fileSize > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()))
    {
        return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.size"});
    }

    const auto headerRead = read_range(0, k_headerSize, m_stop);
    if (!headerRead.has_value())
    {
        return indexResult::failure(*headerRead.try_error());
    }
    const auto header = headerRead.try_value()->bytes();
    const std::string_view magic(reinterpret_cast<const char *>(header.data()), k_tableMagic.size());
    const bool isLegacy = magic == k_legacyMagic;
    m_hasIndexedDependencies = !isLegacy;
    m_usesCookedShaders = magic == k_shaderMagic;
    const bool hasMedia = magic == k_mediaMagic;
    const bool hasEffects = magic == k_effectMagic || hasMedia;
    const bool hasAudio = magic == k_audioMagic || hasEffects;
    const bool hasTables = magic == k_tableMagic || hasAudio;
    const bool acceptsShaders = m_usesCookedShaders || hasTables;
    const bool hasScene = magic == k_sceneMagic || acceptsShaders;
    const auto count = read_number<std::uint32_t>(header, 8);
    const auto dependencyCount = read_number<std::uint32_t>(header, 12);
    // V1 の末尾は予約値。索引付き Pack は複数の参照を持つ Model・Scene を格納する
    if ((!isLegacy && magic != k_indexedMagic && !hasScene) || count > k_maxEntries ||
        dependencyCount > k_maxDependencies || (isLegacy && dependencyCount != 0))
        return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.header"});
    const auto entrySize = isLegacy ? k_legacyEntrySize : k_entrySize;
    const auto entriesSize = static_cast<std::size_t>(count) * entrySize;
    const auto indexSize = entriesSize + static_cast<std::size_t>(dependencyCount) * k_dependencySize;
    std::uint64_t nextOffset = k_headerSize + indexSize;
    if (nextOffset > a_fileSize)
    {
        return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.index_range"});
    }
    const auto indexRead = read_range(k_headerSize, indexSize, m_stop);
    if (!indexRead.has_value())
    {
        return indexResult::failure(*indexRead.try_error());
    }

    const auto rows = indexRead.try_value()->bytes();
    m_index.reserve(count);
    std::uint32_t nextDependency = 0;
    std::uint64_t totalShaderSize = 0;
    std::uint64_t totalTableSize = 0;
    for (std::uint32_t row = 0; row < count; ++row)
    {
        if (m_stop.stop_requested())
        {
            return indexResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
        }
        const auto record = rows.subspan(row * entrySize, entrySize);
        const std::string_view assetId(reinterpret_cast<const char *>(record.data()), k_assetIdSize);
        const auto offset = read_number<std::uint64_t>(record, 40);
        const auto size = read_number<std::uint64_t>(record, 48);
        const auto kind = read_asset_kind(read_number<std::uint32_t>(record, 36), size, hasScene, acceptsShaders,
                                          hasTables, hasAudio, hasEffects, hasMedia);
        // Pack Writer は ID 順に格納する。重複・範囲の重なり・未知の型・不正な容量を拒否する
        if (!is_valid_asset_id(assetId) || (!m_index.empty() && m_index.back().id.text() >= assetId) ||
            !kind || offset != nextOffset || size > a_fileSize - nextOffset)
            return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.entry"});
        const auto version = isLegacy ? 1u : read_number<std::uint32_t>(record, 56);
        const bool hasVersion2 = *kind == AssetKind::Material ||
                                 (*kind == AssetKind::Model && size > detail::k_modelV2HeaderSize);
        const bool hasExtendedVersion = !isLegacy && hasVersion2;
        const auto maxVersion = *kind == AssetKind::Material ? 7u : *kind == AssetKind::Model ? 6u : 4u;
        if (version == 0 || version > maxVersion || (version == 2 && !hasVersion2) ||
            (version >= 3 && !hasExtendedVersion))
        {
            return indexResult::failure(
                {ErrorCategory::InvalidArgument, "AssetPack.format_version:" + std::string(assetId)});
        }
        if (*kind == AssetKind::Shader)
        {
            m_usesCookedShaders = true;
            totalShaderSize += size;
            if (totalShaderSize > k_maxTotalShaderSize)
            {
                return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.shader_budget"});
            }
        }
        if (*kind == AssetKind::Table)
        {
            totalTableSize += size;
            if (totalTableSize > k_maxPackedTableBytes)
            {
                return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.table_budget"});
            }
        }
        if (!isLegacy)
        {
            const auto dependency = read_number<std::uint32_t>(record, 60);
            const auto number = read_number<std::uint32_t>(record, 64);
            const bool hasObjects = *kind == AssetKind::Scene || *kind == AssetKind::Prefab;
            const bool cannotHaveDependencies = *kind == AssetKind::Shader || *kind == AssetKind::Table ||
                                                *kind == AssetKind::Audio || *kind == AssetKind::Font ||
                                                *kind == AssetKind::Video;
            auto maxForEntry = hasObjects ? count : (cannotHaveDependencies ? 0u : 1u);
            if (*kind == AssetKind::Model && version >= 2)
            {
                maxForEntry = (std::min)(count, static_cast<std::uint32_t>(k_maxModelMaterialSlots));
            }
            if (*kind == AssetKind::Material && version >= 3)
            {
                maxForEntry = (std::min)(count, version >= 6u ? 7u : version >= 5u ? 5u : 2u);
            }
            if (*kind == AssetKind::Effect)
            {
                // 1 Emitter がそれぞれ Model・Material・Texture を個別に参照できる
                maxForEntry = (std::min)(count, static_cast<std::uint32_t>(3 * k_maxEffectEmittersPerAsset));
            }
            if (dependency != nextDependency || number > maxForEntry || number > dependencyCount - nextDependency ||
                read_number<std::uint32_t>(record, 68) != 0)
                return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.dependency_range"});
            nextDependency += number;
        }
        auto id = AssetId::parse(assetId, *kind);
        if (!id.has_value())
        {
            return indexResult::failure(*id.try_error());
        }
        m_index.push_back({id.take_value(), version, offset, size, {}});
        nextOffset += size;
    }
    if (nextOffset != a_fileSize || nextDependency != dependencyCount)
    {
        return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.trailing_data"});
    }

    if (!isLegacy)
    {
        for (std::uint32_t row = 0; row < count; ++row)
        {
            if (m_stop.stop_requested())
            {
                return indexResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
            }
            const auto record = rows.subspan(row * entrySize, entrySize);
            const auto dependency = read_number<std::uint32_t>(record, 60);
            const auto number = read_number<std::uint32_t>(record, 64);
            auto &entry = m_index[row];
            if (entry.id.kind() == AssetKind::Texture && number != 0)
                return indexResult::failure(
                    {ErrorCategory::InvalidArgument, "AssetPack.unexpected_dependency:" + entry.id.text()});
            entry.dependencies.reserve(number);
            std::uint32_t lastTarget = 0;
            for (std::uint32_t dependencyIndex = 0; dependencyIndex < number; ++dependencyIndex)
            {
                const auto target = read_number<std::uint32_t>(
                    rows, entriesSize + (dependency + dependencyIndex) * k_dependencySize);
                if (target >= count || (dependencyIndex != 0 && target <= lastTarget))
                {
                    return indexResult::failure({ErrorCategory::InvalidArgument, "AssetPack.dependency_index"});
                }
                const auto &id = m_index[target].id;
                const auto kind = entry.id.kind();
                if (kind == AssetKind::Model && entry.formatVersion >= 2 && id.kind() != AssetKind::Material)
                    return indexResult::failure(
                        {ErrorCategory::InvalidArgument, "AssetPack.dependency_mismatch:" + entry.id.text()});
                if (kind == AssetKind::Effect && id.kind() != AssetKind::Texture &&
                    id.kind() != AssetKind::Material && id.kind() != AssetKind::Model &&
                    id.kind() != AssetKind::Audio && id.kind() != AssetKind::Effect)
                {
                    return indexResult::failure(
                        {ErrorCategory::InvalidArgument, "AssetPack.dependency_mismatch:" + entry.id.text()});
                }
                if ((kind == AssetKind::Scene || kind == AssetKind::Prefab) && id.kind() != AssetKind::Model &&
                    id.kind() != AssetKind::Material && id.kind() != AssetKind::Audio && id.kind() != AssetKind::Effect &&
                    id.kind() != AssetKind::Texture)
                {
                    const char *operation = kind == AssetKind::Scene ? "AssetPack.scene_dependency_type:" :
                                                                      "AssetPack.prefab_dependency_type:";
                    return indexResult::failure(
                        {ErrorCategory::InvalidArgument, operation + id.text()});
                }
                entry.dependencies.push_back(id);
                lastTarget = target;
            }
        }
    }
    if (hasEffects)
    {
        // 本文を読まない索引経路でも循環と過剰な深さを拒否する。共有される枝の高さは再計算しない
        constexpr auto visiting = (std::numeric_limits<std::size_t>::max)();
        std::vector<std::size_t> heights(count);
        const auto measure = [&](const auto &a_measure, std::uint32_t a_index, std::size_t a_depth) -> bool
        {
            auto &height = heights[a_index];
            if (a_depth >= k_maxEffectNesting || height == visiting)
            {
                return false;
            }
            if (height != 0)
            {
                return a_depth + height <= k_maxEffectNesting;
            }
            height = visiting;
            std::size_t maximum = 1;
            const auto row = rows.subspan(a_index * entrySize, entrySize);
            const auto start = read_number<std::uint32_t>(row, 60);
            const auto number = read_number<std::uint32_t>(row, 64);
            for (std::uint32_t offset = 0; offset < number; ++offset)
            {
                const auto next = read_number<std::uint32_t>(rows, entriesSize + (start + offset) * k_dependencySize);
                if (m_index[next].id.kind() != AssetKind::Effect)
                {
                    continue;
                }
                if (!a_measure(a_measure, next, a_depth + 1))
                {
                    return false;
                }
                maximum = (std::max)(maximum, heights[next] + 1);
            }
            height = maximum;
            return true;
        };
        for (std::uint32_t row = 0; row < count; ++row)
        {
            if (m_index[row].id.kind() == AssetKind::Effect && !measure(measure, row, 0))
            {
                return indexResult::failure(
                    {ErrorCategory::InvalidArgument, "AssetPack.effect_tree:" + m_index[row].id.text()});
            }
        }
    }
    return indexResult::success();
}

Result<void> AssetPack::load_metadata()
{
    // 一括 Metadata を要求する互換経路では、V1 の本文だけにある依存も索引へ格納する
    const auto lookupDependency = [this](std::string_view a_id) { return find(a_id); };

    for (auto &entry : m_index)
    {
        if (m_stop.stop_requested())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
        }
        // Scene 本文と依存の照合は、Scene の Schema が分かる Loader に委ねる
        if (entry.id.kind() == AssetKind::Scene || entry.id.kind() == AssetKind::Shader ||
            entry.id.kind() == AssetKind::Prefab || entry.id.kind() == AssetKind::Table ||
            entry.id.kind() == AssetKind::Audio || entry.id.kind() == AssetKind::Effect ||
            entry.id.kind() == AssetKind::Font || entry.id.kind() == AssetKind::Video)
        {
            continue;
        }
        if (entry.id.kind() == AssetKind::Model)
        {
            const auto prefixSize = entry.formatVersion >= 2 ? detail::k_modelV2HeaderSize : detail::k_modelHeaderSize;
            auto read = read_range(entry.offset, prefixSize, m_stop);
            if (!read.has_value())
            {
                return Result<void>::failure(*read.try_error());
            }
            const auto headerSize = detail::model_header_size(read.try_value()->bytes(), entry.size);
            if (!headerSize.has_value())
            {
                return Result<void>::failure(*headerSize.try_error());
            }
            if (*headerSize.try_value() > prefixSize)
            {
                read = read_range(entry.offset, *headerSize.try_value(), m_stop);
                if (!read.has_value())
                {
                    return Result<void>::failure(*read.try_error());
                }
            }
            auto model = detail::decode_model_header(read.try_value()->bytes(), entry.size);
            if (!model.has_value())
            {
                return Result<void>::failure(*model.try_error());
            }
            if (model.try_value()->assetId != entry.id.text())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "AssetPack.model_id"});
            }
            const auto dependency = verify_model_dependencies(
                entry, *model.try_value(), m_hasIndexedDependencies, lookupDependency,
                m_hasIndexedDependencies ? nullptr : &entry.dependencies);
            if (!dependency.has_value())
            {
                return Result<void>::failure(*dependency.try_error());
            }
            m_models.push_back(model.take_value());
            continue;
        }
        if (entry.id.kind() == AssetKind::Texture)
        {
            continue;
        }
        auto material = read_material_entry(entry, m_stop);
        if (!material.has_value())
        {
            return Result<void>::failure(*material.try_error());
        }
        const auto dependency = verify_material_dependencies(
            entry, *material.try_value(), m_hasIndexedDependencies, lookupDependency,
            m_hasIndexedDependencies ? nullptr : &entry.dependencies);
        if (!dependency.has_value())
        {
            return Result<void>::failure(*dependency.try_error());
        }
        m_materials.push_back(material.take_value());
    }
    return Result<void>::success();
}

Result<AssetPack::ReadBuffer> AssetPack::read_range(std::uint64_t a_offset, std::size_t a_size,
                                                  std::stop_token a_stop) const
{
    using rangeResult = Result<ReadBuffer>;
    if (a_stop.stop_requested())
    {
        return rangeResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    if (m_cursorFile)
    {
        auto data = m_allocator->allocate(a_size);
        if (!data.has_value())
        {
            return rangeResult::failure(*data.try_error());
        }
        const auto read = read_cursor_range(a_offset, data.try_value()->bytes(), a_stop);
        return read.has_value() ? rangeResult::success({data.take_value()}) : rangeResult::failure(*read.try_error());
    }

    auto started = m_asyncFile->read(a_offset, a_size, *m_allocator);
    if (!started.has_value())
    {
        return rangeResult::failure(*started.try_error());
    }
    auto request = started.take_value();

    // Stop を通知する Thread は取消だけを要求し、完了確認と Buffer の回収は読込 Thread が行う
    const std::stop_callback cancel(a_stop, [&request]() noexcept
    {
        try
        {
            // 取消受付の有無にかかわらず、読込結果は wait() で確認する
            static_cast<void>(request->cancel());
        }
        catch (...)
        {
            // Stop の通知元へ例外を出さず、保留中の I/O の回収を続ける
        }
    });
    auto waited = request->wait();
    if (!waited.has_value())
    {
        return rangeResult::failure(*waited.try_error());
    }

    auto completion = waited.take_value();
    if (a_stop.stop_requested() || completion.status == AsyncReadStatus::Cancelled)
    {
        return rangeResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    if (completion.status != AsyncReadStatus::Completed || completion.bytesRead != a_size ||
        completion.buffer.size() != a_size)
        return rangeResult::failure({ErrorCategory::InvalidArgument, "AssetPack.truncated"});
    return rangeResult::success({std::move(completion.buffer)});
}

Result<void> AssetPack::read_cursor_range(std::uint64_t a_offset, std::span<std::byte> a_bytes,
                                         std::stop_token a_stop) const
{
    const std::lock_guard lock(m_cursorFile->access);
    if (a_stop.stop_requested())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    auto read = read_extent(*m_cursorFile->file, a_offset, a_bytes);
    if (a_stop.stop_requested())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    return read;
}

Result<std::vector<std::byte>> AssetPack::read_range_vector(std::uint64_t a_offset, std::size_t a_size,
                                                           std::stop_token a_stop) const
{
    using vectorResult = Result<std::vector<std::byte>>;
    if (a_stop.stop_requested())
    {
        return vectorResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    if (m_cursorFile)
    {
        std::vector<std::byte> bytes(a_size);
        const auto read = read_cursor_range(a_offset, bytes, a_stop);
        return read.has_value() ? vectorResult::success(std::move(bytes)) : vectorResult::failure(*read.try_error());
    }
    const auto read = read_range(a_offset, a_size, a_stop);
    if (!read.has_value())
    {
        return vectorResult::failure(*read.try_error());
    }
    const auto bytes = read.try_value()->bytes();
    return vectorResult::success({bytes.begin(), bytes.end()});
}

std::span<const MaterialAsset> AssetPack::materials() const noexcept
{
    return m_materials;
}

std::span<const ModelAsset> AssetPack::models() const noexcept
{
    return m_models;
}

Result<const AssetPackEntry *> AssetPack::lookup(const AssetId &a_id) const
{
    using R = Result<const AssetPackEntry *>;
    const auto *found = find(a_id.text());
    if (!found)
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetPack.missing_asset:" + a_id.text()});
    }
    if (found->id.kind() != a_id.kind())
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetPack.type_mismatch:" + a_id.text()});
    }
    return R::success(found);
}

const AssetPackEntry *AssetPack::find(std::string_view a_assetId) const noexcept
{
    if (const auto builtin = std::ranges::find_if(m_builtinModels,
            [a_assetId](const auto &a_entry) { return a_entry.id.text() == a_assetId; });
        builtin != m_builtinModels.end())
    {
        return &*builtin;
    }
    const auto found = std::ranges::lower_bound(m_index, a_assetId, {}, [](const AssetPackEntry &a_entry)
                                                { return std::string_view(a_entry.id.text()); });
    return found == m_index.end() || found->id.text() != a_assetId ? nullptr : &*found;
}

Result<TextureData> AssetPack::read_texture(std::string_view a_assetId) const
{
    return read_texture(a_assetId, m_stop);
}

Result<TextureData> AssetPack::read_texture(std::string_view a_assetId, std::stop_token a_stop,
                                            JobSystem *a_cpuJobs) const
{
    using R = Result<TextureData>;
    if (!m_cursorFile && !m_asyncFile)
    {
        return R::failure({ErrorCategory::InvalidState, "AssetPack.closed"});
    }
    const auto id = AssetId::parse(a_assetId, AssetKind::Texture);
    if (!id.has_value())
    {
        return R::failure(*id.try_error());
    }
    const auto entry = lookup(*id.try_value());
    if (!entry.has_value())
    {
        return R::failure(*entry.try_error());
    }
    const auto &range = **entry.try_value();
    try
    {
        auto read = read_range(range.offset, static_cast<std::size_t>(range.size), a_stop);
        if (!read.has_value())
        {
            return R::failure(*read.try_error());
        }
        auto texture = std::move(*read.try_value()).decode(
            [](ReadBuffer &&a_payload) { return decode_texture_dds(std::move(a_payload.data)); }, a_stop, a_cpuJobs);
        if (auto *error = texture.try_error(); error && error->operation.starts_with("TextureDds."))
        {
            // 製品 Pack では元ファイル名がないため、DDS の診断に特定可能な Asset ID を残す
            error->operation += ':';
            error->operation += range.id.text();
        }
        return texture;
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "AssetPack.texture_allocation"});
    }
}

Result<ModelData> AssetPack::read_model(std::string_view a_assetId) const
{
    return read_model(a_assetId, m_stop);
}

Result<ModelData> AssetPack::read_model(std::string_view a_assetId, std::stop_token a_stop,
                                       JobSystem *a_cpuJobs) const
{
    using R = Result<ModelData>;
    if (!m_cursorFile && !m_asyncFile)
    {
        return R::failure({ErrorCategory::InvalidState, "AssetPack.closed"});
    }
    const auto id = AssetId::parse(a_assetId, AssetKind::Model);
    if (!id.has_value())
    {
        return R::failure(*id.try_error());
    }
    const auto entry = lookup(*id.try_value());
    if (!entry.has_value())
    {
        return R::failure(*entry.try_error());
    }
    const auto &range = **entry.try_value();
    if (range.id.is_builtin())
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetPack.builtin_requires_loader"});
    }
    try
    {
        auto read = read_range(range.offset, static_cast<std::size_t>(range.size), a_stop);
        if (!read.has_value())
        {
            return R::failure(*read.try_error());
        }
        auto model = std::move(*read.try_value()).decode(
            [](ReadBuffer &&a_payload) { return decode_model_asset(a_payload.bytes()); }, a_stop, a_cpuJobs);
        if (!model.has_value())
        {
            return model;
        }
        if (model.try_value()->asset.assetId != a_assetId)
        {
            return R::failure({ErrorCategory::InvalidArgument, "AssetPack.model_id"});
        }
        const auto dependency = verify_model_dependencies(
            range, model.try_value()->asset, m_hasIndexedDependencies, [this](std::string_view a_id) { return find(a_id); });
        if (!dependency.has_value())
        {
            return R::failure(*dependency.try_error());
        }
        return model;
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "AssetPack.model_allocation"});
    }
}

Result<MaterialAsset> AssetPack::read_material(std::string_view a_assetId, std::stop_token a_stop) const
{
    using materialResult = Result<MaterialAsset>;
    if (!m_cursorFile && !m_asyncFile)
    {
        return materialResult::failure({ErrorCategory::InvalidState, "AssetPack.closed"});
    }
    try
    {
        const auto id = AssetId::parse(a_assetId, AssetKind::Material);
        if (!id.has_value())
        {
            return materialResult::failure(*id.try_error());
        }
        const auto entry = lookup(*id.try_value());
        if (!entry.has_value())
        {
            return materialResult::failure(*entry.try_error());
        }
        const auto &range = **entry.try_value();
        auto material = read_material_entry(range, a_stop);
        if (!material.has_value())
        {
            return material;
        }
        const auto dependency = verify_material_dependencies(
            range, *material.try_value(), m_hasIndexedDependencies,
            [this](std::string_view a_id) { return find(a_id); });
        if (!dependency.has_value())
        {
            return materialResult::failure(*dependency.try_error());
        }
        return material;
    }
    catch (const std::bad_alloc &)
    {
        return materialResult::failure({ErrorCategory::PlatformFailure, "AssetPack.material_allocation"});
    }
}

Result<MaterialAsset> AssetPack::read_material_entry(const AssetPackEntry &a_entry, std::stop_token a_stop) const
{
    using materialResult = Result<MaterialAsset>;
    const auto read = read_range(a_entry.offset, static_cast<std::size_t>(a_entry.size), a_stop);
    if (!read.has_value())
    {
        return materialResult::failure(*read.try_error());
    }
    const auto bytes = read.try_value()->bytes();
    auto material = parse_material_asset({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
    if (const auto *definition = material.try_value())
    {
        if (definition->assetId != a_entry.id.text())
        {
            return materialResult::failure({ErrorCategory::InvalidArgument, "AssetPack.material_id"});
        }
        if (a_entry.formatVersion != material_asset_format_version(*definition))
        {
            return materialResult::failure({ErrorCategory::InvalidArgument, "AssetPack.material_version"});
        }
    }
    return material;
}

Result<std::vector<std::byte>> AssetPack::read_scene(const AssetId &a_id) const
{
    return read_scene(a_id, m_stop);
}

Result<std::vector<std::byte>> AssetPack::read_scene(const AssetId &a_id, std::stop_token a_stop) const
{
    using sceneResult = Result<std::vector<std::byte>>;
    try
    {
        const auto entry = lookup_scene(a_id);
        if (!entry.has_value())
        {
            return sceneResult::failure(*entry.try_error());
        }
        const auto &value = **entry.try_value();
        return read_range_vector(value.offset, static_cast<std::size_t>(value.size), a_stop);
    }
    catch (const std::bad_alloc &)
    {
        return sceneResult::failure({ErrorCategory::PlatformFailure, "AssetPack.scene_allocation"});
    }
}

Result<const AssetPackEntry *> AssetPack::lookup_scene(const AssetId &a_id) const
{
    using lookupResult = Result<const AssetPackEntry *>;
    if (!m_cursorFile && !m_asyncFile)
    {
        return lookupResult::failure({ErrorCategory::InvalidState, "AssetPack.closed"});
    }
    if (a_id.kind() != AssetKind::Scene)
    {
        return lookupResult::failure({ErrorCategory::InvalidArgument, "AssetPack.scene_kind:" + a_id.text()});
    }
    const auto *entry = find(a_id.text());
    if (!entry)
    {
        return lookupResult::failure({ErrorCategory::InvalidArgument, "AssetPack.scene_missing:" + a_id.text()});
    }
    if (entry->id.kind() != AssetKind::Scene)
    {
        return lookupResult::failure({ErrorCategory::InvalidArgument, "AssetPack.type_mismatch:" + a_id.text()});
    }
    return lookupResult::success(entry);
}

Result<MemoryBuffer> AssetPack::read_scene_buffer(const AssetId &a_id) const
{
    return read_scene_buffer(a_id, m_stop);
}

Result<MemoryBuffer> AssetPack::read_scene_buffer(const AssetId &a_id, std::stop_token a_stop) const
{
    using sceneResult = Result<MemoryBuffer>;
    try
    {
        const auto entry = lookup_scene(a_id);
        if (!entry.has_value())
        {
            return sceneResult::failure(*entry.try_error());
        }
        const auto &value = **entry.try_value();
        auto read = read_range(value.offset, static_cast<std::size_t>(value.size), a_stop);
        return read.has_value() ? sceneResult::success(std::move(read.try_value()->data))
                                : sceneResult::failure(*read.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return sceneResult::failure({ErrorCategory::PlatformFailure, "AssetPack.scene_allocation"});
    }
}

bool AssetPack::uses_cooked_shaders() const noexcept
{
    return m_usesCookedShaders;
}

Result<PrefabResource> AssetPack::read_prefab(const AssetId &a_id, std::stop_token a_stop) const
{
    using prefabResult = Result<PrefabResource>;
    if (a_id.kind() != AssetKind::Prefab)
    {
        return prefabResult::failure({ErrorCategory::InvalidArgument, "AssetPack.prefab_kind:" + a_id.text()});
    }
    try
    {
        auto entry = lookup(a_id);
        if (!entry.has_value())
        {
            return prefabResult::failure(*entry.try_error());
        }
        const auto &value = **entry.try_value();
        auto read = read_range_vector(value.offset, static_cast<std::size_t>(value.size), a_stop);
        if (!read.has_value())
        {
            return prefabResult::failure(*read.try_error());
        }
        return prefabResult::success({value.id.text(), read.take_value(), value.dependencies});
    }
    catch (const std::bad_alloc &)
    {
        return prefabResult::failure({ErrorCategory::PlatformFailure, "AssetPack.prefab_allocation"});
    }
}

Result<std::shared_ptr<const VideoClip>> AssetPack::read_video(const AssetId &a_id, std::stop_token a_stop) const
{
    using clipResult = Result<std::shared_ptr<const VideoClip>>;
    if (a_id.kind() != AssetKind::Video)
    {
        return clipResult::failure({ErrorCategory::InvalidArgument, "AssetPack.video_kind"});
    }
    const auto entry = lookup(a_id);
    if (!entry.has_value())
    {
        return clipResult::failure(*entry.try_error());
    }
    const auto &value = **entry.try_value();
    const auto header = read_range(value.offset, k_videoHeaderSize, a_stop);
    if (!header.has_value())
    {
        return clipResult::failure(*header.try_error());
    }
    const auto bytes = header.try_value()->bytes();
    const VideoFormat format{read_number<std::uint32_t>(bytes, 0), read_number<std::uint32_t>(bytes, 4),
                             read_number<std::uint32_t>(bytes, 8), read_number<std::uint32_t>(bytes, 12),
                             read_number<std::uint32_t>(bytes, 16), read_number<std::uint32_t>(bytes, 20)};
    if (format.width == 0 || format.width > 8192 || format.height == 0 || format.height > 8192 ||
        format.frameCount == 0 || format.frameCount > k_maxVideoBytes ||
        format.fps == 0 || format.fps > 240 || format.sampleRate < 8000 || format.sampleRate > 192000 ||
        format.sampleRate % format.fps != 0 || (format.channels != 1 && format.channels != 2))
    {
        return clipResult::failure({ErrorCategory::InvalidArgument, "AssetPack.video_format"});
    }
    // 映像と音声をそれぞれ連続配置し、どちらかが欠けたデータは読み込む前に拒否する
    const std::uint64_t picture = format.width * format.height * 3;
    const std::uint64_t pcm = (format.sampleRate / format.fps) * format.channels * 2;
    const auto size = value.size - k_videoHeaderSize;
    if (format.frameCount * (picture + pcm) != size)
    {
        return clipResult::failure({ErrorCategory::InvalidArgument, "AssetPack.video_length"});
    }
    try
    {
        auto data = read_range_vector(value.offset + k_videoHeaderSize, static_cast<std::size_t>(size), a_stop);
        if (!data.has_value())
        {
            return clipResult::failure(*data.try_error());
        }
        return clipResult::success(
            std::make_shared<const VideoClip>(VideoClip(format, data.take_value())));
    }
    catch (const std::bad_alloc &)
    {
        return clipResult::failure({ErrorCategory::PlatformFailure, "AssetPack.video_allocation"});
    }
}

std::span<const std::byte> BitmapFont::glyph(char32_t a_character) const noexcept
{
    const auto size = static_cast<std::uint64_t>(width) * height;
    if (a_character < first || size == 0 || a_character - first >= coverage.size() / size)
    {
        return {};
    }
    return std::span<const std::byte>(coverage).subspan((a_character - first) * size, size);
}

Result<std::shared_ptr<const BitmapFont>> AssetPack::read_font(const AssetId &a_id, std::stop_token a_stop) const
{
    using fontResult = Result<std::shared_ptr<const BitmapFont>>;
    if (a_id.kind() != AssetKind::Font)
    {
        return fontResult::failure({ErrorCategory::InvalidArgument, "AssetPack.font_kind"});
    }
    const auto entry = lookup(a_id);
    if (!entry.has_value())
    {
        return fontResult::failure(*entry.try_error());
    }
    const auto &value = **entry.try_value();
    const auto read = read_range(value.offset, static_cast<std::size_t>(value.size), a_stop);
    if (!read.has_value())
    {
        return fontResult::failure(*read.try_error());
    }
    const auto bytes = read.try_value()->bytes();
    const auto first = read_number<std::uint32_t>(bytes, 0);
    const auto count = read_number<std::uint32_t>(bytes, 4);
    const auto width = read_number<std::uint32_t>(bytes, 8);
    const auto height = read_number<std::uint32_t>(bytes, 12);
    // サロゲートを含む範囲、過大な字形、本文の不足や余分なデータは受け付けない
    if (first > 0x10ffff || count == 0 || count > 0x110000 - first ||
        (first < 0xe000 && first + count > 0xd800) || width == 0 || height == 0 ||
        width > 4096 || height > 4096 || static_cast<std::uint64_t>(count) * width * height != bytes.size() - k_fontHeaderSize)
    {
        return fontResult::failure({ErrorCategory::InvalidArgument, "AssetPack.font_header"});
    }
    try
    {
        auto font = std::make_shared<BitmapFont>();
        font->first = first;
        font->width = width;
        font->height = height;
        font->coverage.assign(bytes.begin() + k_fontHeaderSize, bytes.end());
        return fontResult::success(std::move(font));
    }
    catch (const std::bad_alloc &)
    {
        return fontResult::failure({ErrorCategory::PlatformFailure, "AssetPack.font_allocation"});
    }
}

Result<std::shared_ptr<const SkinnedMeshData>> AssetPack::read_skeleton(const AssetId &a_id,
                                                                       std::stop_token a_stop) const
{
    using skeletonResult = Result<std::shared_ptr<const SkinnedMeshData>>;
    if (a_id.kind() != AssetKind::Model)
    {
        return skeletonResult::failure({ErrorCategory::InvalidArgument, "AssetPack.skeleton_kind"});
    }
    const auto model = read_model(a_id.text(), a_stop);
    if (!model.has_value())
    {
        return skeletonResult::failure(*model.try_error());
    }
    const auto &skin = model.try_value()->mesh.skin();
    if (!skin)
    {
        return skeletonResult::failure({ErrorCategory::InvalidArgument, "AssetPack.skeleton_missing"});
    }
    return skeletonResult::success(skin);
}

Result<std::shared_ptr<const AnimationClipDesc>> AssetPack::read_clip(
    const AssetId &a_id, std::string_view a_name, std::stop_token a_stop) const
{
    using clipResult = Result<std::shared_ptr<const AnimationClipDesc>>;
    const auto skeleton = read_skeleton(a_id, a_stop);
    if (!skeleton.has_value())
    {
        return clipResult::failure(*skeleton.try_error());
    }
    const auto &owner = *skeleton.try_value();
    for (const auto &clip : owner->clips)
    {
        if (clip.name == a_name)
        {
            return clipResult::success(std::shared_ptr<const AnimationClipDesc>(owner, &clip));
        }
    }
    return clipResult::failure({ErrorCategory::InvalidArgument, "AssetPack.clip_missing"});
}

Result<EffectAsset> AssetPack::read_effect(const AssetId &a_id, std::stop_token a_stop) const
{
    using effectResult = Result<EffectAsset>;
    if (a_id.kind() != AssetKind::Effect)
    {
        return effectResult::failure({ErrorCategory::InvalidArgument, "AssetPack.effect_kind:" + a_id.text()});
    }
    try
    {
        const auto entry = lookup(a_id);
        if (!entry.has_value())
        {
            return effectResult::failure(*entry.try_error());
        }
        const auto &value = **entry.try_value();
        const auto read = read_range(value.offset, static_cast<std::size_t>(value.size), a_stop);
        if (!read.has_value())
        {
            return effectResult::failure(*read.try_error());
        }
        const auto bytes = read.try_value()->bytes();
        auto effect = parse_effect_asset({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
        if (!effect.has_value())
        {
            return effect;
        }
        if (effect.try_value()->assetId != a_id.text())
        {
            return effectResult::failure({ErrorCategory::InvalidArgument, "AssetPack.effect_id"});
        }
        // 索引と本文の ID が同じでも Audio を子 Effect として読み替えることは許可しない
        const auto matches = [&](AssetKind a_type)
        {
            const auto ids = effect_reference_asset_ids(*effect.try_value(), a_type);
            std::size_t index = 0;
            for (const auto &dependency : value.dependencies)
            {
                if (dependency.kind() == a_type && (index == ids.size() || dependency.text() != ids[index++]))
                {
                    return false;
                }
            }
            return index == ids.size();
        };
        if (!matches(AssetKind::Texture) || !matches(AssetKind::Material) || !matches(AssetKind::Model) ||
            !matches(AssetKind::Audio) || !matches(AssetKind::Effect))
        {
            return effectResult::failure(
                {ErrorCategory::InvalidArgument, "AssetPack.dependency_mismatch:" + a_id.text()});
        }
        return effect;
    }
    catch (const std::bad_alloc &)
    {
        return effectResult::failure({ErrorCategory::PlatformFailure, "AssetPack.effect_allocation"});
    }
}

Result<AudioClip> AssetPack::read_audio(const AssetId &a_id, std::stop_token a_stop) const
{
    if (a_id.kind() != AssetKind::Audio)
    {
        return Result<AudioClip>::failure({ErrorCategory::InvalidArgument, "AssetPack.audio_kind:" + a_id.text()});
    }
    try
    {
        const auto entry = lookup(a_id);
        if (!entry.has_value())
        {
            return Result<AudioClip>::failure(*entry.try_error());
        }
        const auto &value = **entry.try_value();
        const auto header = read_range(value.offset, k_audioHeaderSize, a_stop);
        if (!header.has_value())
        {
            return Result<AudioClip>::failure(*header.try_error());
        }
        const auto bytes = header.try_value()->bytes();
        const auto encoding = read_number<std::uint32_t>(bytes, 0);
        const auto reserved = read_number<std::uint32_t>(bytes, 4);
        const auto loopStart = read_number<std::uint64_t>(bytes, 8);
        const auto loopEnd = read_number<std::uint64_t>(bytes, 16);
        const auto base = value.offset + k_audioHeaderSize;
        const auto size = value.size - k_audioHeaderSize;
        if (encoding == 1 && size > k_maxWaveBytes)
        {
            return Result<AudioClip>::failure(
                {ErrorCategory::InvalidArgument, "Audio.wave.over_16_MiB.use_Ogg_Vorbis:" + a_id.text()});
        }
        if ((encoding != 1 && encoding != 2) || reserved != 0 || size < (encoding == 1 ? 44u : 27u) ||
            (loopEnd != 0 && loopStart >= loopEnd))
        {
            return Result<AudioClip>::failure({ErrorCategory::InvalidArgument, "AssetPack.audio_header:" + a_id.text()});
        }
        return Result<AudioClip>::success({
            encoding == 1 ? AudioEncoding::WavPcm : AudioEncoding::OggVorbis, size, loopStart, loopEnd,
            [this, base, size](std::uint64_t a_offset, std::size_t a_count, std::stop_token a_token)
                -> Result<std::vector<std::byte>>
            {
                if (a_token.stop_requested())
                {
                    return Result<std::vector<std::byte>>::failure({ErrorCategory::InvalidState, "AudioClip.cancelled"});
                }
                if (a_offset > size || a_count > size - a_offset)
                {
                    return Result<std::vector<std::byte>>::failure({ErrorCategory::InvalidArgument, "AudioClip.range"});
                }
                if (a_count == 0)
                {
                    return Result<std::vector<std::byte>>::success({});
                }
                try
                {
                    return read_range_vector(base + a_offset, a_count, a_token);
                }
                catch (const std::bad_alloc &)
                {
                    return Result<std::vector<std::byte>>::failure(
                        {ErrorCategory::PlatformFailure, "AudioClip.allocation"});
                }
            },
        });
    }
    catch (const std::bad_alloc &)
    {
        return Result<AudioClip>::failure({ErrorCategory::PlatformFailure, "AudioClip.allocation"});
    }
}

Result<std::vector<std::pair<std::string, DataTable>>> AssetPack::read_tables(std::stop_token a_stop) const
{
    using tableResult = Result<std::vector<std::pair<std::string, DataTable>>>;
    if (!m_cursorFile && !m_asyncFile)
    {
        return tableResult::failure({ErrorCategory::InvalidState, "AssetPack.closed"});
    }
    try
    {
        std::vector<std::pair<std::string, DataTable>> tables;
        for (const auto &entry : m_index)
        {
            if (a_stop.stop_requested())
            {
                return tableResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
            }
            if (entry.id.kind() != AssetKind::Table)
            {
                continue;
            }
            const auto read = read_range(entry.offset, static_cast<std::size_t>(entry.size), a_stop);
            if (!read.has_value())
            {
                return tableResult::failure(*read.try_error());
            }
            auto table = decode_data_table(read.try_value()->bytes());
            if (!table.has_value())
            {
                auto error = std::move(*table.try_error());
                error.operation += ":" + entry.id.text();
                return tableResult::failure(std::move(error));
            }
            tables.emplace_back(entry.id.text(), table.take_value());
        }
        return tableResult::success(std::move(tables));
    }
    catch (const std::bad_alloc &)
    {
        return tableResult::failure({ErrorCategory::PlatformFailure, "AssetPack.table_allocation"});
    }
}

Result<std::vector<CookedShader>> AssetPack::read_shaders() const
{
    using shaderResult = Result<std::vector<CookedShader>>;
    if (!m_cursorFile && !m_asyncFile)
    {
        return shaderResult::failure({ErrorCategory::InvalidState, "AssetPack.closed"});
    }
    try
    {
        std::vector<CookedShader> shaders;
        for (const auto &entry : m_index)
        {
            if (m_stop.stop_requested())
            {
                return shaderResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
            }
            if (entry.id.kind() != AssetKind::Shader)
            {
                continue;
            }

            // Payload は Key の Byte 数、UTF-8 Key、DXBC Container の順に連結する
            const auto read = read_range(entry.offset, static_cast<std::size_t>(entry.size), m_stop);
            if (!read.has_value())
            {
                return shaderResult::failure(*read.try_error());
            }
            const auto bytes = read.try_value()->bytes();
            const auto keySize = read_number<std::uint32_t>(bytes, 0);
            const auto content = bytes.subspan(sizeof(std::uint32_t));
            const auto contentSize = content.size();
            if (keySize == 0 || keySize > k_maxShaderKeySize || keySize >= contentSize ||
                contentSize - keySize > k_maxShaderBytecodeSize)
                return shaderResult::failure({ErrorCategory::InvalidArgument, "AssetPack.shader_size:" + entry.id.text()});
            const std::string_view key(reinterpret_cast<const char *>(content.data()), keySize);
            if (!is_valid_shader_key(key))
            {
                return shaderResult::failure({ErrorCategory::InvalidArgument, "AssetPack.shader_key:" + entry.id.text()});
            }
            const auto bytecode = content.subspan(keySize);
            if (!is_valid_dxil_container(bytecode))
                return shaderResult::failure(
                    {ErrorCategory::InvalidArgument, "AssetPack.shader_bytecode:" + std::string(key)});
            shaders.push_back({std::string(key), {bytecode.begin(), bytecode.end()}});
        }

        std::ranges::sort(shaders, {}, &CookedShader::key);
        const auto duplicate = std::ranges::adjacent_find(shaders, {}, &CookedShader::key);
        if (duplicate != shaders.end())
            return shaderResult::failure(
                {ErrorCategory::InvalidArgument, "AssetPack.duplicate_shader_key:" + duplicate->key});
        return shaderResult::success(std::move(shaders));
    }
    catch (const std::bad_alloc &)
    {
        return shaderResult::failure({ErrorCategory::PlatformFailure, "AssetPack.shader_allocation"});
    }
}
} // namespace cue
