#include <WindowsHost/SceneAssets.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <Assets/AssetCatalog.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/DataTable.h>
#include <Assets/ResourceManager.h>
#include <Foundation/CpuMemory.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/FileSystem.h>
#include <Scene/NestedPrefab.h>
#include <Scene/Prefab.h>

#include "PanoramaSource.h"
#include "SceneAssetValues.h"

namespace cue
{
/// @brief 参照されている元画像の入力バイトと検証済み Texture を、Project の再読込間で共有する
struct ProjectTextureCache final
{
    struct Entry final
    {
        std::vector<std::byte> bytes;
        std::shared_ptr<const TextureResource> texture;
    };

    std::map<std::string, std::shared_ptr<const Entry>, std::less<>> entries;
};

namespace
{
constexpr std::uint32_t k_maxTextureBytes = 64u * 1024u * 1024u;

/// @brief Editor の既存の COM Apartment を尊重し、この取得分だけ解放する
class ImageApartment final
{
  public:
    /// @brief 既存 Apartment がない場合に画像 Decoder 用に初期化する
    ImageApartment() noexcept : result(CoInitializeEx(nullptr, COINIT_MULTITHREADED))
    {
    }
    /// @brief 自身が取得した COM の初期化参照だけを解除する
    ~ImageApartment()
    {
        if (SUCCEEDED(result))
        {
            CoUninitialize();
        }
    }
    HRESULT result;
};

/// @brief OS の画像 Decoder に所有バイト列を渡し、指定形式を上から順に詰めた RGBA8 へ展開する
Result<TextureData> decode_wic_image(const TextureAsset &a_asset, std::span<std::byte> a_bytes,
                                   const GUID &a_expectedFormat)
{
    constexpr std::uint32_t maxDimension = 16384;
    const std::string_view diagnosticPrefix = a_expectedFormat == GUID_ContainerFormatPng ? "Texture.png."
                                                                                         : "Texture.jpeg.";
    if (a_bytes.empty())
    {
        return Result<TextureData>::failure(
            {ErrorCategory::InvalidArgument, std::string(diagnosticPrefix) + "empty:" + a_asset.source.utf8()});
    }
    const ImageApartment apartment;
    const auto failure = [&](const char *a_operation, HRESULT a_code)
    {
        return Result<TextureData>::failure(
            {ErrorCategory::PlatformFailure, std::string(diagnosticPrefix) + a_operation + ":" +
                 a_asset.source.utf8(), a_code});
    };
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)
    {
        return failure("apartment", apartment.result);
    }

    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    auto result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(result))
    {
        return failure("factory", result);
    }
    ComPtr<IWICStream> stream;
    result = factory->CreateStream(&stream);
    if (FAILED(result))
    {
        return failure("stream", result);
    }
    result = stream->InitializeFromMemory(reinterpret_cast<BYTE *>(a_bytes.data()), static_cast<DWORD>(a_bytes.size()));
    if (FAILED(result))
    {
        return failure("stream_data", result);
    }
    ComPtr<IWICBitmapDecoder> decoder;
    result = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(result))
    {
        return failure("decoder", result);
    }
    GUID format{};
    result = decoder->GetContainerFormat(&format);
    if (FAILED(result) || format != a_expectedFormat)
    {
        return failure("format", FAILED(result) ? result : WINCODEC_ERR_UNKNOWNIMAGEFORMAT);
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    result = decoder->GetFrame(0, &frame);
    if (FAILED(result))
    {
        return failure("frame", result);
    }
    UINT width = 0;
    UINT height = 0;
    result = frame->GetSize(&width, &height);
    const auto pixelBytes = std::uint64_t{width} * height * 4;
    if (FAILED(result) || width == 0 || height == 0 || width > maxDimension || height > maxDimension ||
        pixelBytes > k_maxTextureBytes)
    {
        return failure("dimensions", FAILED(result) ? result : WINCODEC_ERR_IMAGESIZEOUTOFRANGE);
    }
    ComPtr<IWICFormatConverter> converter;
    result = factory->CreateFormatConverter(&converter);
    if (FAILED(result))
    {
        return failure("converter", result);
    }
    result = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0f,
                                   WICBitmapPaletteTypeCustom);
    if (FAILED(result))
    {
        return failure("convert", result);
    }
    TextureData decoded{width, height, a_asset.colorSpace, {}};
    decoded.bytes.resize(static_cast<std::size_t>(pixelBytes));
    result = converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixelBytes),
                                   reinterpret_cast<BYTE *>(decoded.bytes.data()));
    if (FAILED(result))
    {
        return failure("pixels", result);
    }
    return Result<TextureData>::success(std::move(decoded));
}

/// @brief 元画像の内容と色空間が等しければ、同じ Asset ID の検証済み Texture を再利用する
Result<std::shared_ptr<const TextureResource>>
read_project_texture(IFileSystem &a_files, const TextureAsset &a_asset, const ProjectTextureCache *a_previous,
                     ProjectTextureCache *a_next)
{
    using TextureResult = Result<std::shared_ptr<const TextureResource>>;
    const bool isDds = is_dds_texture_source(a_asset.source);
    auto bytes = a_files.read_all(a_asset.source, isDds ? k_maxDdsSize : k_maxTextureBytes);
    if (!bytes.has_value())
    {
        return TextureResult::failure(*bytes.try_error());
    }

    // ファイル時刻が同じまま差し替えられる場合もあるので、今回読んだ入力を直接比較する
    if (a_previous != nullptr && a_next != nullptr)
    {
        const auto found = a_previous->entries.find(a_asset.assetId);
        if (found != a_previous->entries.end() &&
            found->second->texture->data.colorSpace == a_asset.colorSpace &&
            found->second->bytes == *bytes.try_value())
        {
            a_next->entries.emplace(a_asset.assetId, found->second);
            return TextureResult::success(found->second->texture);
        }
    }

    auto source = isDds ? decode_source_texture_dds(*bytes.try_value(), a_asset.colorSpace)
                        : decode_wic_image(a_asset, *bytes.try_value(), GUID_ContainerFormatPng);
    if (isDds && !source.has_value())
    {
        auto error = std::move(*source.try_error());
        error.operation += ":" + a_asset.source.utf8();
        return TextureResult::failure(std::move(error));
    }
    auto decoded = detail::make_texture_resource(std::move(source), a_asset.assetId);
    if (a_next != nullptr && decoded.has_value())
    {
        auto entry = std::make_shared<const ProjectTextureCache::Entry>(
            ProjectTextureCache::Entry{bytes.take_value(), *decoded.try_value()});
        a_next->entries.emplace(a_asset.assetId, std::move(entry));
    }
    return decoded;
}

/// @brief 改行と設定欄で有効な前後空白だけを除く
std::string_view trim_definition_field(std::string_view a_text)
{
    constexpr std::string_view whitespace = " \t\r";
    const auto first = a_text.find_first_not_of(whitespace);
    return first == std::string_view::npos ? std::string_view{}
                                          : a_text.substr(first, a_text.find_last_not_of(whitespace) - first + 1);
}

/// @brief Object 部分に入る前に Asset ID を探し、他のファイルの解析失敗から要求元を隔離する
bool matches_definition(std::span<const std::byte> a_bytes, std::string_view a_key, std::string_view a_id)
{
    if (a_bytes.empty())
    {
        return false;
    }
    std::string_view text(reinterpret_cast<const char *>(a_bytes.data()), a_bytes.size());
    if (text.starts_with("\xef\xbb\xbf"))
    {
        text.remove_prefix(3);
    }
    while (!text.empty())
    {
        const auto end = text.find('\n');
        const auto line = trim_definition_field(text.substr(0, end));
        if (line.starts_with('['))
        {
            break;
        }
        const auto separator = line.find('=');
        if (separator != std::string_view::npos && trim_definition_field(line.substr(0, separator)) == a_key &&
            trim_definition_field(line.substr(separator + 1)) == a_id)
        {
            return true;
        }
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    }
    return false;
}

/// @brief Asset ID から Play 用の本文を見つける。親 Directory 外や Link はたどらない
Result<std::vector<std::byte>> read_project_definition(IFileSystem &a_files, const Path &a_root,
    const AssetId &a_id, std::stop_token a_stop)
{
    using bytesResult = Result<std::vector<std::byte>>;
    const auto extension = a_id.kind() == AssetKind::Scene ? ".cuescene" : ".cueprefab";
    const auto idField = a_id.kind() == AssetKind::Scene ? "sceneId" : "prefabId";
    std::vector<Path> pending{a_root};
    std::optional<std::vector<std::byte>> found;
    while (!pending.empty() && !a_stop.stop_requested())
    {
        auto directory = std::move(pending.back());
        pending.pop_back();
        auto entries = a_files.list_directory(directory);
        if (!entries.has_value())
        {
            return bytesResult::failure(*entries.try_error());
        }
        for (const auto &path : *entries.try_value())
        {
            if (a_stop.stop_requested())
            {
                return bytesResult::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
            }
            if (path.utf8() == directory.utf8() || path.parent().utf8() != directory.utf8())
            {
                return bytesResult::failure({ErrorCategory::InvalidArgument, "ProjectStreaming.outside_root"});
            }
            auto info = a_files.stat(path);
            if (!info.has_value())
            {
                return bytesResult::failure(*info.try_error());
            }
            if (!*info.try_value())
            {
                continue;
            }
            if ((*info.try_value())->type == FileType::Directory)
            {
                pending.push_back(path);
            }
            else if ((*info.try_value())->type == FileType::Regular && path.utf8().ends_with(extension))
            {
                auto bytes = a_files.read_all(path, Scene::k_maxFileBytes);
                if (!bytes.has_value())
                {
                    return bytes;
                }
                if (matches_definition(*bytes.try_value(), idField, a_id.text()))
                {
                    if (found)
                    {
                        return bytesResult::failure({ErrorCategory::InvalidArgument,
                                                     "ProjectStreaming.duplicate_id:" + a_id.text()});
                    }
                    found = bytes.take_value();
                }
            }
        }
    }
    if (a_stop.stop_requested())
    {
        return bytesResult::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
    }
    return found ? bytesResult::success(std::move(*found))
                 : bytesResult::failure({ErrorCategory::InvalidArgument, "ProjectStreaming.not_found:" + a_id.text()});
}

/// @brief Play 用 Prefab の本文から、製品索引と同じ直接依存の一覧を作る
Result<PrefabResource> read_project_prefab(IFileSystem &a_files, const Path &a_root, const AssetId &a_id,
                                           std::stop_token a_stop)
{
    auto bytes = read_project_definition(a_files, a_root, a_id, a_stop);
    if (!bytes.has_value())
    {
        return Result<PrefabResource>::failure(*bytes.try_error());
    }
    const auto &payload = *bytes.try_value();
    auto prefab = Prefab::parse({reinterpret_cast<const char *>(payload.data()), payload.size()});
    if (!prefab.has_value())
    {
        return Result<PrefabResource>::failure(*prefab.try_error());
    }
    // 入れ子は制作時の依存。実行時に参照する素材一覧も Cook と同じ展開済みの本文から作る
    if (prefab.try_value()->has_nested())
    {
        auto resolved = resolve_nested_prefab(a_files, a_root, prefab.take_value(), {}, a_stop);
        if (!resolved.has_value())
        {
            return Result<PrefabResource>::failure(*resolved.try_error());
        }
        auto revision = resolved.try_value()->capture_revision();
        if (!revision.has_value())
        {
            return Result<PrefabResource>::failure(*revision.try_error());
        }
        const auto &text = (*revision.try_value())->text();
        const auto flat = std::as_bytes(std::span{text});
        auto direct = resolved.try_value()->objects().direct_dependencies(SceneDependencyUsage::Pack);
        if (!direct.has_value())
        {
            return Result<PrefabResource>::failure(*direct.try_error());
        }
        return Result<PrefabResource>::success({a_id.text(), {flat.begin(), flat.end()}, direct.take_value()});
    }
    auto dependencies = prefab.try_value()->objects().direct_dependencies(SceneDependencyUsage::Pack);
    if (!dependencies.has_value())
    {
        return Result<PrefabResource>::failure(*dependencies.try_error());
    }
    return Result<PrefabResource>::success({a_id.text(), bytes.take_value(), dependencies.take_value()});
}

/// @brief 非同期要求の診断から参照元とは異なる欠落先を識別できるようにする
Error project_asset_error(Error a_error, const AssetId &a_id)
{
    a_error.operation += ":" + a_id.text();
    return a_error;
}
} // namespace

Result<TextureData> detail::decode_panorama_ldr(const TextureAsset &a_asset, std::span<std::byte> a_bytes,
                                               bool a_isJpeg)
{
    return decode_wic_image(a_asset, a_bytes, a_isJpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng);
}

Result<SceneAssets> load_project_assets(IFileSystem &a_files, const Path &a_contentRoot,
                                       std::shared_ptr<const ProjectTextureCache> *a_textureCache, std::stop_token a_stop)
{
    if (a_stop.stop_requested())
    {
        return Result<SceneAssets>::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
    }
    auto catalog = AssetCatalog::load(a_files, a_contentRoot);
    if (!catalog.has_value())
    {
        return Result<SceneAssets>::failure(*catalog.try_error());
    }
    return load_project_assets(a_files, *catalog.try_value(), a_textureCache, a_stop);
}

Result<SceneAssets> load_project_assets(IFileSystem &a_files, const AssetCatalog &a_catalog,
                                       std::shared_ptr<const ProjectTextureCache> *a_textureCache, std::stop_token a_stop,
                                       std::optional<std::span<const RenderObjectData>> a_objects,
                                       const SceneEffectReferences &a_effects,
                                       std::span<const RenderDecalData> a_decals, const MaterialAsset *a_preview)
{
    using AssetResult = Result<SceneAssets>;
    try
    {
        // キャッシュは参照中の Texture だけで組み直し、失敗時は前回の内容を維持する
        const auto *previous = a_textureCache != nullptr ? a_textureCache->get() : nullptr;
        auto next = a_textureCache != nullptr ? std::make_shared<ProjectTextureCache>() : nullptr;
        std::mutex fileAccess;
        auto resources = ResourceManager::create({
            [&](const AssetId &a_id)
            {
                auto texture = a_catalog.texture(a_id.text());
                if (!texture.has_value())
                {
                    return Result<std::shared_ptr<const TextureResource>>::failure(*texture.try_error());
                }
                // 同じ FileSystem と次の Texture Cache への書き込みを直列化する
                const std::lock_guard lock(fileAccess);
                return read_project_texture(a_files, **texture.try_value(), previous, next.get());
            },
            [&](const AssetId &a_id)
            {
                // プレビュー中だけ読込結果を置き換え、保存済みの Catalog とファイルは変更しない
                if (a_preview && a_preview->assetId == a_id.text())
                {
                    return Result<MaterialAsset>::success(*a_preview);
                }
                auto material = a_catalog.material(a_id.text());
                return material.has_value() ? Result<MaterialAsset>::success(**material.try_value())
                                            : Result<MaterialAsset>::failure(*material.try_error());
            },
            [&](const AssetId &a_id)
            {
                auto model = a_catalog.model(a_id.text());
                if (!model.has_value())
                {
                    return Result<ModelData>::failure(*model.try_error());
                }
                const std::lock_guard lock(fileAccess);
                return read_model_asset(a_files, (*model.try_value())->source);
            },
        });
        if (!resources.has_value())
        {
            return AssetResult::failure(*resources.try_error());
        }
        auto models = a_catalog.models();
        auto materials = a_catalog.materials();
        std::vector<ModelAsset> selectedModels;
        std::vector<MaterialAsset> selectedMaterials;
        if (a_objects)
        {
            // Scene をまたいで同じ ID を持つ参照を一件にまとめ、別 Scene の描画資源は GPU に送らない
            std::set<std::string_view> modelIds;
            std::set<std::string_view> materialIds;
            collect_scene_render_ids(*a_objects, a_decals, a_effects, modelIds, materialIds);
            for (const auto &model : models)
            {
                if (!modelIds.contains(model.assetId))
                {
                    continue;
                }
                selectedModels.push_back(model);
                if (model.materialAssetId)
                {
                    materialIds.insert(*model.materialAssetId);
                }
                for (const auto &slot : model.materialSlots)
                {
                    if (slot.materialAssetId)
                    {
                        materialIds.insert(*slot.materialAssetId);
                    }
                }
            }
            for (const auto id : k_builtinMeshIds)
            {
                if (id != k_cubeMeshId && modelIds.contains(id))
                {
                    selectedModels.push_back({std::string(id), {}, std::nullopt});
                }
            }
            for (const auto &material : materials)
            {
                if (materialIds.contains(material.assetId))
                {
                    selectedMaterials.push_back(a_preview && a_preview->assetId == material.assetId ? *a_preview : material);
                }
            }
            models = selectedModels;
            materials = selectedMaterials;
        }
        else
        {
            // Play の全件準備では、動的に Scene を開いても固定 ID を解決できるようにする
            selectedModels.assign(models.begin(), models.end());
            for (const auto id : k_builtinMeshIds)
            {
                if (id != k_cubeMeshId)
                {
                    selectedModels.push_back({std::string(id), {}, std::nullopt});
                }
            }
            models = selectedModels;
        }
        auto assets = detail::load_scene_assets(**resources.try_value(), models, materials, a_stop);
        if (!assets.has_value())
        {
            return assets;
        }
        std::set<std::string_view> added;
        // 単独 Play は全 Model と Material を登録する。Material 経由でない画像もすべての Effect から収集する
        std::set<std::string_view> textureIds(a_effects.textures.begin(), a_effects.textures.end());
        if (!a_objects)
        {
            for (const auto &effect : a_catalog.effects())
            {
                const auto ids = effect_texture_asset_ids(effect);
                textureIds.insert(ids.begin(), ids.end());
            }
        }
        for (const auto text : textureIds)
        {
            if (!added.insert(text).second)
            {
                continue;
            }
            const auto id = AssetId::parse(text, AssetKind::Texture);
            if (!id.has_value())
            {
                return AssetResult::failure(*id.try_error());
            }
            auto texture = (*resources.try_value())->load_texture(*id.try_value(), a_stop);
            if (!texture.has_value())
            {
                return AssetResult::failure(*texture.try_error());
            }
            if ((*texture.try_value())->data.isCube)
            {
                return AssetResult::failure({ErrorCategory::InvalidArgument, "SceneAssets.sprite_texture_not_2d"});
            }
            assets.try_value()->materials.push_back({std::string(text), {1, 1, 1, 1}, texture.take_value()});
        }
        if (a_textureCache != nullptr)
        {
            *a_textureCache = std::move(next);
        }
        return assets;
    }
    catch (const std::bad_alloc &)
    {
        return AssetResult::failure({ErrorCategory::PlatformFailure, "SceneAssets.texture_cache_allocation"});
    }
}

Result<std::unique_ptr<ResourceManager>> create_project_streaming_manager(
    IFileSystem &a_files, const Path &a_contentRoot, ThreadFactory &a_factory)
{
    using managerResult = Result<std::unique_ptr<ResourceManager>>;
    try
    {
        auto catalog = AssetCatalog::load(a_files, a_contentRoot);
        if (!catalog.has_value())
        {
            return managerResult::failure(*catalog.try_error());
        }
        auto valid = validate_data_table_sources(a_files, a_contentRoot, catalog.try_value()->tables());
        if (!valid.has_value())
        {
            return managerResult::failure(*valid.try_error());
        }
        auto allocator = create_cpu_allocator(CpuMemoryUse::Asset);
        if (!allocator.has_value())
        {
            return managerResult::failure(*allocator.try_error());
        }
        auto assets = std::make_shared<const AssetCatalog>(catalog.take_value());
        const std::shared_ptr<MemoryAllocator> memory(allocator.take_value());
        return ResourceManager::create_async({
            [&a_files, assets](const AssetId &a_id, std::stop_token)
            {
                using textureResult = Result<std::shared_ptr<const TextureResource>>;
                auto asset = assets->texture(a_id.text());
                return asset.has_value() ? read_project_texture(a_files, **asset.try_value(), nullptr, nullptr)
                                         : textureResult::failure(project_asset_error(*asset.try_error(), a_id));
            },
            [assets](const AssetId &a_id, std::stop_token)
            {
                using materialResult = Result<MaterialAsset>;
                auto asset = assets->material(a_id.text());
                return asset.has_value() ? materialResult::success(**asset.try_value())
                                         : materialResult::failure(project_asset_error(*asset.try_error(), a_id));
            },
            [&a_files, assets](const AssetId &a_id, std::stop_token)
            {
                auto asset = assets->model(a_id.text());
                return asset.has_value() ? read_model_asset(a_files, (*asset.try_value())->source)
                                         : Result<ModelData>::failure(project_asset_error(*asset.try_error(), a_id));
            },
            [&a_files, a_contentRoot, memory](const AssetId &a_id, std::stop_token a_stop)
            {
                auto bytes = read_project_definition(a_files, a_contentRoot, a_id, a_stop);
                if (!bytes.has_value())
                {
                    return Result<MemoryBuffer>::failure(*bytes.try_error());
                }
                // 追加ロードも起動時と同じ規則にする。リンクがなければ元のバイト列をそのまま渡す
                const auto &payload = *bytes.try_value();
                const std::string_view input(payload.empty() ? "" : reinterpret_cast<const char *>(payload.data()),
                                             payload.size());
                if (input.find("prefab.baseline") != std::string_view::npos)
                {
                    const auto scene = Scene::parse(input);
                    if (!scene.has_value())
                    {
                        return Result<MemoryBuffer>::failure(*scene.try_error());
                    }
                    const auto updated =
                        resolve_scene_prefabs(a_files, a_contentRoot, *scene.try_value(), false, a_stop);
                    if (!updated.has_value())
                    {
                        return Result<MemoryBuffer>::failure(*updated.try_error());
                    }
                    if (*updated.try_value())
                    {
                        const auto serialized = (**updated.try_value()).serialize();
                        if (!serialized.has_value())
                        {
                            return Result<MemoryBuffer>::failure(*serialized.try_error());
                        }
                        const auto data = std::as_bytes(std::span{*serialized.try_value()});
                        bytes.try_value()->assign(data.begin(), data.end());
                    }
                }
                auto allocated = memory->allocate(bytes.try_value()->size());
                if (allocated.has_value())
                {
                    std::ranges::copy(*bytes.try_value(), allocated.try_value()->bytes().begin());
                }
                return allocated;
            },
            [&a_files, a_contentRoot](const AssetId &a_id, std::stop_token a_stop)
            { return read_project_prefab(a_files, a_contentRoot, a_id, a_stop); },
            [assets](std::stop_token a_stop) -> Result<std::vector<std::pair<std::string, DataTable>>>
            {
                using tableResult = Result<std::vector<std::pair<std::string, DataTable>>>;
                std::vector<std::pair<std::string, DataTable>> tables;
                tables.reserve(assets->tables().size());
                for (const auto &asset : assets->tables())
                {
                    if (a_stop.stop_requested())
                    {
                        return tableResult::failure({ErrorCategory::InvalidState, "ProjectStreaming.cancelled"});
                    }
                    tables.emplace_back(asset.assetId, asset.snapshot);
                }
                return tableResult::success(std::move(tables));
            },
            [&a_files, assets](const AssetId &a_id, std::stop_token a_stop)
            { return assets->read_audio(a_files, a_id.text(), a_stop); },
            [assets](const AssetId &a_id, std::stop_token a_stop)
            {
                using effectResult = Result<EffectAsset>;
                if (a_stop.stop_requested())
                {
                    return effectResult::failure({ErrorCategory::InvalidState, "ProjectStreaming.cancelled"});
                }
                const auto effect = assets->effect(a_id.text());
                return effect.has_value() ? effectResult::success(**effect.try_value())
                                          : effectResult::failure(project_asset_error(*effect.try_error(), a_id));
            },
            assets,
        }, a_factory);
    }
    catch (const std::bad_alloc &)
    {
        return managerResult::failure({ErrorCategory::PlatformFailure, "ProjectStreaming.allocation"});
    }
}

Result<std::shared_ptr<const TextureResource>> load_project_texture_override(
    IFileSystem &a_files, const AssetCatalog &a_catalog, std::string_view a_textureAssetId)
{
    using textureResult = Result<std::shared_ptr<const TextureResource>>;
    try
    {
        auto asset = a_catalog.texture(a_textureAssetId);
        if (!asset.has_value())
        {
            auto error = std::move(*asset.try_error());
            error.operation += ":" + std::string(a_textureAssetId);
            return textureResult::failure(std::move(error));
        }
        auto texture = read_project_texture(a_files, **asset.try_value(), nullptr, nullptr);
        if (texture.has_value() && (*texture.try_value())->data.isCube)
        {
            return textureResult::failure(
                {ErrorCategory::InvalidArgument, "Play.texture_not_2d:" + std::string(a_textureAssetId)});
        }
        return texture;
    }
    catch (const std::bad_alloc &)
    {
        return textureResult::failure({ErrorCategory::PlatformFailure, "Play.texture_allocation"});
    }
}

Result<std::shared_ptr<const TextureResource>> load_project_skybox(
    IFileSystem &a_files, const AssetCatalog &a_catalog, std::string_view a_textureAssetId)
{
    using skyboxResult = Result<std::shared_ptr<const TextureResource>>;
    try
    {
        auto asset = a_catalog.texture(a_textureAssetId);
        if (!asset.has_value())
        {
            return skyboxResult::failure(*asset.try_error());
        }
        if (!(**asset.try_value()).isCube)
        {
            return skyboxResult::failure({ErrorCategory::InvalidArgument, "Scene.skybox_not_cubemap"});
        }
        auto texture = read_project_texture(a_files, **asset.try_value(), nullptr, nullptr);
        if (texture.has_value() && !(*texture.try_value())->data.isCube)
        {
            return skyboxResult::failure({ErrorCategory::InvalidArgument, "Scene.skybox_not_cubemap"});
        }
        return texture;
    }
    catch (const std::bad_alloc &)
    {
        return skyboxResult::failure({ErrorCategory::PlatformFailure, "Scene.skybox_allocation"});
    }
}
} // namespace cue
