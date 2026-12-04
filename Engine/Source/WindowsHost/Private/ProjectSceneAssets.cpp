#include <WindowsHost/SceneAssets.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <Assets/AssetCatalog.h>
#include <Assets/ResourceManager.h>
#include <Platform/FileSystem.h>

#include "SceneAssetValues.h"

namespace cue
{
/// @brief 現在参照されている PNG の入力バイトと展開済み Texture を、Project の再読込間で共有する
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
            CoUninitialize();
    }
    HRESULT result;
};

/// @brief OS の PNG Decoder に所有バイト列を渡し、上から順に詰めた RGBA8 を返す
Result<TextureData> decode_png(const TextureAsset &a_asset, std::span<std::byte> a_bytes)
{
    constexpr std::uint32_t maxDimension = 16384;
    if (a_bytes.empty())
        return Result<TextureData>::failure(
            {ErrorCategory::InvalidArgument, "Texture.png.empty:" + a_asset.source.utf8()});
    const ImageApartment apartment;
    const auto failure = [&](const char *a_operation, HRESULT a_code)
    {
        return Result<TextureData>::failure(
            {ErrorCategory::PlatformFailure, std::string(a_operation) + ":" + a_asset.source.utf8(), a_code});
    };
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)
        return failure("Texture.png.apartment", apartment.result);

    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    auto result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(result))
        return failure("Texture.png.factory", result);
    ComPtr<IWICStream> stream;
    result = factory->CreateStream(&stream);
    if (FAILED(result))
        return failure("Texture.png.stream", result);
    result = stream->InitializeFromMemory(reinterpret_cast<BYTE *>(a_bytes.data()), static_cast<DWORD>(a_bytes.size()));
    if (FAILED(result))
        return failure("Texture.png.stream_data", result);
    ComPtr<IWICBitmapDecoder> decoder;
    result = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(result))
        return failure("Texture.png.decoder", result);
    GUID format{};
    result = decoder->GetContainerFormat(&format);
    if (FAILED(result) || format != GUID_ContainerFormatPng)
        return failure("Texture.png.format", FAILED(result) ? result : WINCODEC_ERR_UNKNOWNIMAGEFORMAT);
    ComPtr<IWICBitmapFrameDecode> frame;
    result = decoder->GetFrame(0, &frame);
    if (FAILED(result))
        return failure("Texture.png.frame", result);
    UINT width = 0;
    UINT height = 0;
    result = frame->GetSize(&width, &height);
    const auto pixelBytes = std::uint64_t{width} * height * 4;
    if (FAILED(result) || width == 0 || height == 0 || width > maxDimension || height > maxDimension ||
        pixelBytes > k_maxTextureBytes)
        return failure("Texture.png.dimensions", FAILED(result) ? result : WINCODEC_ERR_IMAGESIZEOUTOFRANGE);
    ComPtr<IWICFormatConverter> converter;
    result = factory->CreateFormatConverter(&converter);
    if (FAILED(result))
        return failure("Texture.png.converter", result);
    result = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0f,
                                   WICBitmapPaletteTypeCustom);
    if (FAILED(result))
        return failure("Texture.png.convert", result);
    TextureData decoded{width, height, a_asset.colorSpace, {}};
    decoded.bytes.resize(static_cast<std::size_t>(pixelBytes));
    result = converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixelBytes),
                                   reinterpret_cast<BYTE *>(decoded.bytes.data()));
    if (FAILED(result))
        return failure("Texture.png.pixels", result);
    return Result<TextureData>::success(std::move(decoded));
}

/// @brief PNG の内容と色空間が等しければ、同じ Asset ID の展開済み Texture を再利用する
Result<std::shared_ptr<const TextureResource>>
read_project_texture(IFileSystem &a_files, const TextureAsset &a_asset, const ProjectTextureCache *a_previous,
                     ProjectTextureCache *a_next)
{
    using TextureResult = Result<std::shared_ptr<const TextureResource>>;
    auto bytes = a_files.read_all(a_asset.source, k_maxTextureBytes);
    if (!bytes.has_value())
        return TextureResult::failure(*bytes.try_error());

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

    auto decoded = detail::make_texture_resource(decode_png(a_asset, *bytes.try_value()), a_asset.assetId);
    if (a_next != nullptr && decoded.has_value())
    {
        auto entry = std::make_shared<const ProjectTextureCache::Entry>(
            ProjectTextureCache::Entry{bytes.take_value(), *decoded.try_value()});
        a_next->entries.emplace(a_asset.assetId, std::move(entry));
    }
    return decoded;
}
} // namespace

Result<SceneAssets> load_project_assets(IFileSystem &a_files, const Path &a_contentRoot,
                                       std::shared_ptr<const ProjectTextureCache> *a_textureCache, std::stop_token a_stop)
{
    if (a_stop.stop_requested())
        return Result<SceneAssets>::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
    auto catalog = AssetCatalog::load(a_files, a_contentRoot);
    if (!catalog.has_value())
        return Result<SceneAssets>::failure(*catalog.try_error());
    return load_project_assets(a_files, *catalog.try_value(), a_textureCache, a_stop);
}

Result<SceneAssets> load_project_assets(IFileSystem &a_files, const AssetCatalog &a_catalog,
                                       std::shared_ptr<const ProjectTextureCache> *a_textureCache, std::stop_token a_stop)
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
                    return Result<std::shared_ptr<const TextureResource>>::failure(*texture.try_error());
                // 同じ FileSystem と次の PNG キャッシュへの書き込みを直列化する
                const std::lock_guard lock(fileAccess);
                return read_project_texture(a_files, **texture.try_value(), previous, next.get());
            },
            [&](const AssetId &a_id)
            {
                auto material = a_catalog.material(a_id.text());
                return material.has_value() ? Result<MaterialAsset>::success(**material.try_value())
                                            : Result<MaterialAsset>::failure(*material.try_error());
            },
            [&](const AssetId &a_id)
            {
                auto model = a_catalog.model(a_id.text());
                if (!model.has_value())
                    return Result<ModelData>::failure(*model.try_error());
                const std::lock_guard lock(fileAccess);
                return read_model_asset(a_files, (*model.try_value())->source);
            },
        });
        if (!resources.has_value())
            return AssetResult::failure(*resources.try_error());
        auto assets = detail::load_scene_assets(**resources.try_value(), a_catalog.models(), a_catalog.materials(), a_stop);
        if (assets.has_value() && a_textureCache != nullptr)
            *a_textureCache = std::move(next);
        return assets;
    }
    catch (const std::bad_alloc &)
    {
        return AssetResult::failure({ErrorCategory::PlatformFailure, "SceneAssets.texture_cache_allocation"});
    }
}
} // namespace cue
