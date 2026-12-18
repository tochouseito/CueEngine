#include <SceneRender/SceneRenderer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string_view>
#include <utility>
#include <vector>

#include <d3d12sdklayers.h>

#include <Assets/BuiltinMesh.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12MainFrameGraph.h>
#include <DX12/DX12MeshPool.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12SwapChain.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Jobs/JobSystem.h>
#include <Math/Projection.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Project/Project.h>
#include <RenderData/EffectPlayback.h>
#include <RenderData/SkeletalAnimationData.h>
#include <Scene/Scene.h>
#include <WindowsHost/SceneAssets.h>

#include "DX12ClusteredLights.h"
#include "DX12SceneMaterials.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "DX12 Scene test line %d\n", __LINE__);                                               \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief GPU コピー先を Test が所有し、Graph Resize の完了境界でだけ再生成する
struct Capture final
{
    ID3D12Device *device = nullptr;
    std::unique_ptr<cue::dx12::DX12GpuResource> readback;
    std::unique_ptr<cue::dx12::DX12GpuResource> depthReadback;
    std::unique_ptr<cue::dx12::DX12GpuResource> countReadback;
    std::unique_ptr<cue::dx12::DX12GpuResource> gbufferReadback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT gbufferFootprint{};
    std::uint64_t byteSize = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool readsCommandCount = false;
    bool shouldCapture = true;
    bool readsGbuffer = false;

    /// @brief 現在の FinalColor に対応する RowPitch と Readback Buffer を用意する
    cue::Result<void> prepare(std::uint32_t a_width, std::uint32_t a_height, bool a_hasGbuffer)
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = a_width;
        desc.Height = a_height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &byteSize);
        auto buffer = cue::dx12::DX12GpuResource::create_buffer(*device, {byteSize, cue::GpuMemoryUsage::Readback},
                                                                L"CueEngine Scene Renderer Test Capture");
        if (!buffer.has_value())
            return cue::Result<void>::failure(*buffer.try_error());
        readback = buffer.take_value();
        desc.Format = DXGI_FORMAT_D32_FLOAT;
        UINT64 depthBytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &depthFootprint, nullptr, nullptr, &depthBytes);
        auto depthBuffer = cue::dx12::DX12GpuResource::create_buffer(
            *device, {depthBytes, cue::GpuMemoryUsage::Readback}, L"CueEngine Scene Renderer Test Depth Capture");
        if (!depthBuffer.has_value())
            return cue::Result<void>::failure(*depthBuffer.try_error());
        depthReadback = depthBuffer.take_value();
        auto countBuffer = cue::dx12::DX12GpuResource::create_buffer(
            *device, {sizeof(std::uint32_t), cue::GpuMemoryUsage::Readback}, L"CueEngine Scene Renderer Test Count");
        if (!countBuffer.has_value())
            return cue::Result<void>::failure(*countBuffer.try_error());
        countReadback = countBuffer.take_value();
        if (a_hasGbuffer)
        {
            // GBuffer の描画は Model 値だけで確認できるため、中心の 1 画素だけ用意する
            desc.Width = 1;
            desc.Height = 1;
            desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            UINT64 gbufferBytes = 0;
            device->GetCopyableFootprints(&desc, 0, 1, 0, &gbufferFootprint, nullptr, nullptr, &gbufferBytes);
            auto gbuffer = cue::dx12::DX12GpuResource::create_buffer(
                *device, {gbufferBytes, cue::GpuMemoryUsage::Readback}, L"CueEngine Scene Renderer Test GBuffer");
            if (!gbuffer.has_value())
            {
                return cue::Result<void>::failure(*gbuffer.try_error());
            }
            gbufferReadback = gbuffer.take_value();
        }
        width = a_width;
        height = a_height;
        return cue::Result<void>::success();
    }

    /// @brief 最後の提出を待った後、中心の RGBA8 画素を読み取る
    cue::Result<std::array<unsigned char, 4>> center() const
    {
        return pixel(width / 2, height / 2);
    }

    /// @brief GPU 完了後に指定画素だけを読み、Resize 後の投影範囲も検証できるようにする
    cue::Result<std::array<unsigned char, 4>> pixel(std::uint32_t a_x, std::uint32_t a_y) const
    {
        std::array<std::byte, 4> bytes{};
        const auto offset = static_cast<std::size_t>(a_y) * footprint.Footprint.RowPitch + a_x * 4;
        auto result = readback->read(offset, bytes);
        if (!result.has_value())
            return cue::Result<std::array<unsigned char, 4>>::failure(*result.try_error());
        return cue::Result<std::array<unsigned char, 4>>::success(
            {std::to_integer<unsigned char>(bytes[0]), std::to_integer<unsigned char>(bytes[1]),
             std::to_integer<unsigned char>(bytes[2]), std::to_integer<unsigned char>(bytes[3])});
    }

    /// @brief GPU の RowPitch に含まれる Padding を除き、全画素を比較できるようにする
    cue::Result<std::vector<std::byte>> color_pixels() const
    {
        using R = cue::Result<std::vector<std::byte>>;
        std::vector<std::byte> bytes(static_cast<std::size_t>(byteSize));
        auto read = readback->read(0, bytes);
        if (!read.has_value())
        {
            return R::failure(*read.try_error());
        }
        const auto rowBytes = static_cast<std::size_t>(width) * 4;
        std::vector<std::byte> pixels(rowBytes * height);
        for (std::size_t row = 0; row < height; ++row)
        {
            std::memcpy(pixels.data() + row * rowBytes, bytes.data() + row * footprint.Footprint.RowPitch, rowBytes);
        }
        return R::success(std::move(pixels));
    }

    /// @brief Readback の RowPitch を考慮し、指定色に一致する実画素を数える
    template <typename Predicate> cue::Result<std::size_t> count_pixels(Predicate a_matches) const
    {
        std::vector<std::byte> bytes(static_cast<std::size_t>(byteSize));
        auto read = readback->read(0, bytes);
        if (!read.has_value())
        {
            return cue::Result<std::size_t>::failure(*read.try_error());
        }
        std::size_t count = 0;
        for (std::uint32_t y = 0; y < height; ++y)
        {
            for (std::uint32_t x = 0; x < width; ++x)
            {
                const auto offset = static_cast<std::size_t>(y) * footprint.Footprint.RowPitch + x * 4;
                count += a_matches(std::to_integer<unsigned char>(bytes[offset]),
                                   std::to_integer<unsigned char>(bytes[offset + 1]),
                                   std::to_integer<unsigned char>(bytes[offset + 2]));
            }
        }
        return cue::Result<std::size_t>::success(count);
    }

    /// @brief Depth の中心値を読み、前面が描画されたかを Color と独立して調べる
    cue::Result<float> center_depth() const
    {
        std::array<std::byte, sizeof(float)> bytes{};
        const auto offset = static_cast<std::size_t>(height / 2) * depthFootprint.Footprint.RowPitch + (width / 2) * 4;
        auto result = depthReadback->read(offset, bytes);
        if (!result.has_value())
            return cue::Result<float>::failure(*result.try_error());
        float value = 0;
        std::memcpy(&value, bytes.data(), sizeof(value));
        return cue::Result<float>::success(value);
    }

    /// @brief GPU が最初の Page に生成した間接コマンド数を取得する
    cue::Result<std::uint32_t> command_count() const
    {
        std::uint32_t count = 0;
        auto result = countReadback->read(0, std::as_writable_bytes(std::span{&count, 1u}));
        return result.has_value() ? cue::Result<std::uint32_t>::success(count)
                                  : cue::Result<std::uint32_t>::failure(*result.try_error());
    }

    /// @brief GBuffer の Model 値を binary16 のまま読み、Deferred が面を記録したことを確認する
    cue::Result<std::uint16_t> gbuffer_model() const
    {
        std::uint16_t model = 0;
        auto result = gbufferReadback->read(3 * sizeof(model), std::as_writable_bytes(std::span{&model, 1u}));
        return result.has_value() ? cue::Result<std::uint16_t>::success(model)
                                  : cue::Result<std::uint16_t>::failure(*result.try_error());
    }
};

/// @brief GBuffer の丸め誤差を RGB だけに許し、許容差を超えた画素は座標と値を報告する
bool compare_deferred_image(const Capture &a_capture, const cue::Result<std::vector<std::byte>> &a_expected,
                            const char *a_view)
{
    const auto actual = a_capture.color_pixels();
    CHECK(a_expected.has_value() && actual.has_value());
    const auto &reference = *a_expected.try_value();
    const auto &image = *actual.try_value();
    CHECK(reference.size() == image.size());
    for (std::size_t index = 0; index < reference.size(); ++index)
    {
        const int expected = std::to_integer<int>(reference[index]);
        const int drawn = std::to_integer<int>(image[index]);
        const int tolerance = index % 4 == 3 ? 0 : 2;
        if (std::abs(expected - drawn) > tolerance)
        {
            const auto pixel = index / 4;
            std::fprintf(stderr, "Deferred %s pixel (%zu, %zu) channel %zu: expected %d, got %d\n", a_view,
                         pixel % a_capture.width, pixel / a_capture.width, index % 4, expected, drawn);
            return false;
        }
    }
    return true;
}

/// @brief MeshPass の後に FinalColor を読み戻す。Barrier は FrameGraph の宣言から生成する
class CapturePass final : public cue::FrameGraphPass
{
  public:
    /// @brief Test Owner が GPU 完了まで維持するコピー先を借用する
    explicit CapturePass(Capture &a_capture, bool a_isSecondary = false, bool a_hasGbuffer = false)
        : m_capture(a_capture), m_isSecondary(a_isSecondary), m_hasGbuffer(a_hasGbuffer)
    {
    }
    /// @brief PIX と Graph 計画に固定の名前を公開する
    const char *name() const noexcept override
    {
        return m_isSecondary ? "CaptureSecondaryColor" : "CaptureFinalColor";
    }
    /// @brief MeshPass と同じ Graphics Queue に Copy を記録する
    cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }
    /// @brief 新 Graph の FinalColor Handle と寸法を取得する
    cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture(m_isSecondary ? cue::k_secondaryViewColor : "FinalColorTexture");
        if (!color.has_value())
            return cue::Result<void>::failure(*color.try_error());
        m_color = color.take_value();
        auto depth = a_builder.get_texture(m_isSecondary ? "SecondaryViewDepth" : "SceneDepth");
        if (!depth.has_value())
            return cue::Result<void>::failure(*depth.try_error());
        m_depth = depth.take_value();
        auto counts = a_builder.get_buffer(m_isSecondary ? "Secondary.Scene.IndirectCounts" : "Scene.IndirectCounts");
        if (!counts.has_value())
            return cue::Result<void>::failure(*counts.try_error());
        m_counts = counts.take_value();
        auto descriptor = a_builder.texture_desc(m_color);
        if (!descriptor.has_value())
            return cue::Result<void>::failure(*descriptor.try_error());
        if (m_hasGbuffer)
        {
            auto gbuffer = a_builder.get_texture(m_isSecondary ? "Secondary.GBuffer.NormalRoughnessModel"
                                                               : "GBuffer.NormalRoughnessModel");
            if (!gbuffer.has_value())
            {
                return cue::Result<void>::failure(*gbuffer.try_error());
            }
            m_gbuffer = gbuffer.take_value();
        }
        return m_capture.prepare(descriptor.try_value()->width, descriptor.try_value()->height, m_hasGbuffer);
    }
    /// @brief CopySource への遷移を FrameGraph へ要求する
    cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.use(m_color, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
        if (!color.has_value())
            return color;
        auto depth = a_builder.use(m_depth, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
        if (!depth.has_value())
        {
            return depth;
        }
        auto counts = a_builder.use(m_counts, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
        return m_hasGbuffer && counts.has_value()
                   ? a_builder.use(m_gbuffer, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource)
                   : std::move(counts);
    }
    /// @brief 宣言済み FinalColor から Readback Buffer へ Native Copy を記録する
    cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        if (!m_capture.shouldCapture)
        {
            return cue::Result<void>::success();
        }
        auto *native = dynamic_cast<cue::dx12::DX12FrameGraphContext *>(&a_context);
        if (!native || !native->resource(m_color) || !native->resource(m_depth))
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "SceneTest.capture_context"});
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = native->resource(m_color);
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_capture.readback->resource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = m_capture.footprint;
        native->command_list().CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        source.pResource = native->resource(m_depth);
        destination.pResource = m_capture.depthReadback->resource();
        destination.PlacedFootprint = m_capture.depthFootprint;
        native->command_list().CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        if (m_hasGbuffer && m_capture.readsGbuffer)
        {
            source.pResource = native->resource(m_gbuffer);
            if (!source.pResource)
            {
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "SceneTest.capture_gbuffer"});
            }
            destination.pResource = m_capture.gbufferReadback->resource();
            destination.PlacedFootprint = m_capture.gbufferFootprint;
            const auto centerX = m_capture.width / 2;
            const auto centerY = m_capture.height / 2;
            const D3D12_BOX center{centerX, centerY, 0, centerX + 1, centerY + 1, 1};
            native->command_list().CopyTextureRegion(&destination, 0, 0, 0, &source, &center);
        }
        if (m_capture.readsCommandCount)
        {
            auto *counts = native->resource(m_counts);
            if (!counts)
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "SceneTest.capture_counts"});
            native->command_list().CopyBufferRegion(m_capture.countReadback->resource(), 0, counts, 0,
                                                    sizeof(std::uint32_t));
        }
        return cue::Result<void>::success();
    }

  private:
    Capture &m_capture;
    bool m_isSecondary;
    bool m_hasGbuffer;
    cue::FrameGraphResourceHandle m_color;
    cue::FrameGraphResourceHandle m_depth;
    cue::FrameGraphResourceHandle m_counts;
    cue::FrameGraphResourceHandle m_gbuffer;
};

/// @brief Scene/Game とは別の Effect Preview 出力を画素値として確認する
class EffectPreviewCapturePass final : public cue::FrameGraphPass
{
  public:
    /// @brief Readback 資源を Test が保持する間だけ借用する
    explicit EffectPreviewCapturePass(Capture &a_capture) : m_capture(a_capture) {}

    /// @brief Graph に Preview 用の Capture 名を公開する
    const char *name() const noexcept override { return "CaptureEffectPreview"; }

    /// @brief Preview 合成の後に Graphics Queue で Copy する
    cue::QueueType type() const noexcept override { return cue::QueueType::Graphics; }

    /// @brief 独立出力の Handle と Readback 領域を揃える
    cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture("EffectPreviewColor");
        if (!color.has_value())
        {
            return cue::Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        auto desc = a_builder.texture_desc(m_color);
        return desc.has_value() ? m_capture.prepare(desc.try_value()->width, desc.try_value()->height, false) :
                                  cue::Result<void>::failure(*desc.try_error());
    }

    /// @brief Preview が書いた Texture だけを CopySource に遷移する
    cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_color, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
    }

    /// @brief 表示色の全画素を読めるよう Readback Buffer へ Copy する
    cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        auto &native = static_cast<cue::dx12::DX12FrameGraphContext &>(a_context);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = native.resource(m_color);
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_capture.readback->resource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = m_capture.footprint;
        native.command_list().CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        return cue::Result<void>::success();
    }

  private:
    Capture &m_capture;
    cue::FrameGraphResourceHandle m_color;
};

/// @brief 非同期 Validation も提出 Fence 完了後に調べ、Error を見落とさない
bool verify_debug_messages(ID3D12Device &a_device)
{
    Microsoft::WRL::ComPtr<ID3D12InfoQueue> info;
    if (FAILED(a_device.QueryInterface(IID_PPV_ARGS(&info))))
        return true;
    for (UINT64 index = 0; index < info->GetNumStoredMessages(); ++index)
    {
        SIZE_T size = 0;
        CHECK(SUCCEEDED(info->GetMessage(index, nullptr, &size)));
        std::vector<std::byte> storage(size);
        auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
        CHECK(SUCCEEDED(info->GetMessage(index, message, &size)));
        if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR || message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)
        {
            std::fprintf(stderr, "%s\n", message->pDescription);
            return false;
        }
    }
    return true;
}

/// @brief Renderer の本番 API が Copy Queue へ提出した転送だけを数える
bool check_transfer_delta(const cue::ISceneRenderer &a_renderer, cue::dx12::SceneAssetTransferCounts a_before,
                          std::uint64_t a_textures, std::uint64_t a_materialBuffers)
{
    const auto after = cue::dx12::scene_asset_transfer_counts(a_renderer);
    const auto textures = after.textures - a_before.textures;
    const auto buffers = after.materialBuffers - a_before.materialBuffers;
    if (textures != a_textures || buffers != a_materialBuffers)
        std::fprintf(stderr, "Asset transfers: textures=%llu, material buffers=%llu\n",
                     static_cast<unsigned long long>(textures), static_cast<unsigned long long>(buffers));
    return textures == a_textures && buffers == a_materialBuffers;
}

/// @brief 検証対象 Project の保存済み Cube と Axis が同じ Texture を使うことを実データで確認する
bool verify_project_texture_refresh(cue::ISceneRenderer &a_renderer, const cue::Path &a_projectFile)
{
    auto opened = cue::create_windows_file_system();
    CHECK(opened.has_value());
    auto files = opened.take_value();
    auto project = cue::Project::load(*files, a_projectFile);
    CHECK(project.has_value() && project.try_value()->startup_scene_file());
    const auto &content = project.try_value()->content_directory();
    auto scene = cue::Scene::load(*files, *project.try_value()->startup_scene_file());
    CHECK(scene.has_value());
    const auto &objects = scene.try_value()->descriptor().objects;
    const auto cube = std::ranges::find(objects, "Cube", &cue::SceneObjectDescriptor::name);
    const auto axis = std::ranges::find(objects, "Axis", &cue::SceneObjectDescriptor::name);
    CHECK(cube != objects.end() && axis != objects.end() && cube->material && axis->material);

    std::shared_ptr<const cue::ProjectTextureCache> cache;
    auto first = cue::load_project_assets(*files, content, &cache);
    CHECK(first.has_value());
    const auto &assets = *first.try_value();
    const auto cubeMaterial = std::ranges::find(assets.materials, cube->material->assetId,
                                                &cue::SceneMaterialDesc::assetId);
    const auto axisMaterial = std::ranges::find(assets.materials, axis->material->assetId,
                                                &cue::SceneMaterialDesc::assetId);
    CHECK(cubeMaterial != assets.materials.end() && axisMaterial != assets.materials.end() &&
          cubeMaterial != axisMaterial && axisMaterial->texture && cubeMaterial->texture == axisMaterial->texture);
    std::set<std::string_view> textureIds;
    for (const auto &material : assets.materials)
        if (material.texture)
            textureIds.emplace(material.texture->assetId);
    auto before = cue::dx12::scene_asset_transfer_counts(a_renderer);
    CHECK(a_renderer.set_assets(assets.meshes, assets.materials).has_value());
    CHECK(check_transfer_delta(a_renderer, before, textureIds.size(), 1));

    auto reload = cue::load_project_assets(*files, content, &cache);
    CHECK(reload.has_value());
    const auto &refreshed = *reload.try_value();
    before = cue::dx12::scene_asset_transfer_counts(a_renderer);
    CHECK(a_renderer.set_assets(refreshed.meshes, refreshed.materials).has_value());
    CHECK(check_transfer_delta(a_renderer, before, 0, 0));
    auto changed = refreshed.materials;
    const auto repaint = std::ranges::find(changed, axis->material->assetId, &cue::SceneMaterialDesc::assetId);
    CHECK(repaint != changed.end() && repaint->texture == axisMaterial->texture);
    repaint->baseColor[0] = repaint->baseColor[0] == 0.25f ? 0.5f : 0.25f;
    CHECK(a_renderer.set_assets(refreshed.meshes, changed).has_value());
    CHECK(check_transfer_delta(a_renderer, before, 0, 1));
    std::printf("Project texture uploads: first %zu, refresh 0, Axis color 0. Axis material buffer uploads: 1.\n",
                textureIds.size());
    return true;
}

/// @brief テスト DDS の整数を Little Endian で組み立てる
void write_dds_u32(std::span<std::byte> a_bytes, std::size_t a_offset, std::uint32_t a_value)
{
    for (std::uint32_t index = 0; index < 4; ++index)
        a_bytes[a_offset + index] = static_cast<std::byte>((a_value >> (index * 8)) & 0xff);
}

/// @brief 上位 Mip は赤、残りは緑の BC1 DDS を作り、Draw で下位 Mip の転送を検証できるようにする
std::vector<std::byte> make_bc1_dds()
{
    constexpr std::uint32_t width = 256;
    constexpr std::uint32_t height = 128;
    constexpr std::uint32_t mipCount = 9;
    std::vector<std::byte> dds(cue::k_ddsHeaderSize);
    std::memcpy(dds.data(), "DDS ", 4);
    write_dds_u32(dds, 4, 124);
    write_dds_u32(dds, 8, 0x000a1007);
    write_dds_u32(dds, 12, height);
    write_dds_u32(dds, 16, width);
    write_dds_u32(dds, 20, width * height / 2);
    write_dds_u32(dds, 28, mipCount);
    write_dds_u32(dds, 76, 32);
    write_dds_u32(dds, 80, 4);
    std::memcpy(dds.data() + 84, "DX10", 4);
    write_dds_u32(dds, 108, 0x00401008);
    write_dds_u32(dds, 128, DXGI_FORMAT_BC1_UNORM_SRGB);
    write_dds_u32(dds, 132, 3);
    write_dds_u32(dds, 140, 1);

    for (std::uint32_t mip = 0; mip < mipCount; ++mip)
    {
        const auto layout = cue::texture_mip_layout(cue::TextureFormat::Bc1, width, height, mip);
        const std::uint16_t color = mip == 0 ? 0xf800 : 0x07e0;
        const std::array<std::byte, 8> block{static_cast<std::byte>(color & 0xff),
                                             static_cast<std::byte>(color >> 8)};
        const auto blockCount = layout.rowCount * layout.rowBytes / block.size();
        for (std::size_t index = 0; index < blockCount; ++index)
            dds.insert(dds.end(), block.begin(), block.end());
    }
    return dds;
}

/// @brief 既存の直接光との合成と、Spot の角度・範囲・方向の変化を両 View の実画素で確認する
template <typename RecordFrame>
bool verify_forward_spot_lights(cue::ISceneRenderer &a_renderer, const Capture &a_primary, const Capture &a_secondary,
                                cue::SceneRenderSnapshot a_receiver, const cue::math::floatTransform &a_camera,
                                RecordFrame a_record)
{
    // 受光面を横長にし、同じ面から内角内・減衰域・外角外の 3 画素を読み取る
    a_receiver.objects[0].world = cue::math::scale_matrix(cue::math::float3{5.0f, 3.0f, 0.2f}) *
        cue::math::translation_matrix(cue::math::float3{0.0f, 0.0f, -1.0f});
    a_receiver.objects[0].baseColorOverride = std::array{1.0f, 1.0f, 1.0f, 1.0f};
    a_receiver.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.08f};
    a_receiver.pointLights = {{{0.0f, 0.0f, 2.0f}, 5.0f, {0.0f, 1.0f, 0.0f}, 0.5f}};
    constexpr float k_diagonal = 0.70710678f;
    a_receiver.directionalLights = {{{k_diagonal, 0.0f, -k_diagonal}, 0.55f, {0.0f, 0.0f, 1.0f}}};
    auto sceneCamera = a_camera;
    sceneCamera.position.x = 0.2f;
    auto view = cue::math::view_from_transform(sceneCamera);
    CHECK(view.has_value());
    cue::SceneRenderViews views{true, true, cue::RenderCameraData{view.take_value()}};
    views.lightingMode = cue::SceneLightingMode::Forward;
    views.meshMode = cue::SceneMeshMode::Classic;
    views.geometryMode = cue::SceneGeometryMode::VertexShader;
    views.frustumCulling = cue::SceneFrustumCulling::Cpu;
    views.useIncrementalUploads = true;
    const auto render = [&](std::uint64_t a_frame)
    {
        return a_renderer.publish_frame(a_frame, a_receiver, views).has_value() && a_record(a_frame);
    };
    const auto samples = [](const Capture &a_capture)
    {
        return std::array{a_capture.center(), a_capture.pixel(3 * a_capture.width / 4, a_capture.height / 2),
                          a_capture.pixel(15 * a_capture.width / 16, a_capture.height / 2)};
    };
    const auto read = [&] { return std::array{samples(a_primary), samples(a_secondary)}; };
    CHECK(render(0));
    const auto baseline = read();
    const cue::RenderSpotLight spot{{0.0f, 0.0f, 2.0f}, 5.0f, {1.0f, 0.0f, 0.0f}, 1.6f,
                                    {0.0f, 0.0f, -1.0f}, std::cos(cue::math::degrees_to_radians(30.0f)),
                                    std::cos(cue::math::degrees_to_radians(15.0f))};
    a_receiver.spotLights.push_back(spot);
    CHECK(render(1));
    const auto lit = read();
    for (std::size_t viewIndex = 0; viewIndex < lit.size(); ++viewIndex)
    {
        const auto &before = baseline[viewIndex];
        const auto &after = lit[viewIndex];
        for (std::size_t sample = 0; sample < after.size(); ++sample)
        {
            CHECK(before[sample].has_value() && after[sample].has_value());
            // Spot の赤のみを加算しても、点光源の緑と平行光源の青は同じ値を維持する
            CHECK((*before[sample].try_value())[1] == (*after[sample].try_value())[1] &&
                  (*before[sample].try_value())[2] == (*after[sample].try_value())[2]);
        }
        CHECK((*after[0].try_value())[0] > (*after[1].try_value())[0] + 5);
        CHECK((*after[1].try_value())[0] > (*before[1].try_value())[0] + 5);
        CHECK(*after[2].try_value() == *before[2].try_value());
    }

    const auto matches_baseline = [&](const auto &a_samples)
    {
        for (std::size_t viewIndex = 0; viewIndex < baseline.size(); ++viewIndex)
        {
            for (std::size_t sample = 0; sample < baseline[viewIndex].size(); ++sample)
            {
                const auto &actual = a_samples[viewIndex][sample];
                if (!actual.has_value() || *actual.try_value() != *baseline[viewIndex][sample].try_value())
                {
                    return false;
                }
            }
        }
        return true;
    };
    a_receiver.spotLights[0].direction = {1.0f, 0.0f, 0.0f};
    CHECK(render(2) && matches_baseline(read()));
    a_receiver.spotLights[0] = spot;
    a_receiver.spotLights[0].range = 2.0f;
    CHECK(render(3) && matches_baseline(read()));

    // 既存の画面外 Occluder と Spot を同時に配置し、青の影が赤の Spot を暗くしないことを確認する
    a_receiver.spotLights[0] = spot;
    a_receiver.directionalLights[0].castsShadow = 1;
    a_receiver.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.65f, 0.65f, 0.65f}) *
        cue::math::translation_matrix(cue::math::float3{-2.2f, 0.0f, 1.3f}), std::string(cue::k_cubeMeshId)});
    CHECK(render(4));
    const auto shadowed = read();
    for (std::size_t viewIndex = 0; viewIndex < shadowed.size(); ++viewIndex)
    {
        const auto &shadow = shadowed[viewIndex][0];
        const auto &before = lit[viewIndex][0];
        CHECK(shadow.has_value() && (*shadow.try_value())[2] + 30 < (*before.try_value())[2] &&
              (*shadow.try_value())[0] == (*before.try_value())[0] &&
              (*shadow.try_value())[1] == (*before.try_value())[1]);
    }

    // 画面の左外に Spot 用の遮蔽物を置き、平行光源の遮蔽物と別の位置を通る光線で同じ面を照らす
    a_receiver.directionalLights[0].castsShadow = 0;
    a_receiver.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.24f, 0.4f, 0.25f}) *
        cue::math::translation_matrix(cue::math::float3{-1.56f, 0.0f, 1.3f}), std::string(cue::k_cubeMeshId)});
    const cue::math::float3 spotPosition{-2.4f, 0.0f, 2.4f};
    const auto spotDirection = cue::math::normalize(cue::math::float3{0.0f, 0.0f, -0.9f} - spotPosition);
    const auto rotatedDirection = cue::math::normalize(cue::math::float3{1.25f, 0.0f, -0.9f} - spotPosition);
    CHECK(spotDirection.has_value() && rotatedDirection.has_value());
    auto fill = spot;
    fill.intensity = 0.35f;
    a_receiver.spotLights = {fill};
    CHECK(render(5));
    const auto fillOnly = read();
    a_receiver.spotLights.push_back({spotPosition, 8.0f, {1.0f, 0.0f, 0.0f}, 1.6f, *spotDirection.try_value(),
                                    std::cos(cue::math::degrees_to_radians(8.0f)),
                                    std::cos(cue::math::degrees_to_radians(4.0f))});
    CHECK(render(6));
    const auto unshadowed = read();
    const auto only_center_channel_reduced = [](const auto &a_before, const auto &a_after, std::size_t a_channel)
    {
        for (std::size_t viewIndex = 0; viewIndex < a_before.size(); ++viewIndex)
        {
            const auto &before = a_before[viewIndex][0];
            const auto &after = a_after[viewIndex][0];
            CHECK(before.has_value() && after.has_value());
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                if (channel == a_channel)
                {
                    CHECK((*after.try_value())[channel] + 30 < (*before.try_value())[channel]);
                }
                else
                {
                    CHECK((*after.try_value())[channel] == (*before.try_value())[channel]);
                }
            }
        }
        return true;
    };
    CHECK(only_center_channel_reduced(unshadowed, fillOnly, 0));

    // 2 灯目の Spot を遮っても、先頭の Spot の赤と環境光・点光源・平行光源は変化しない
    a_receiver.spotLights[1].castsShadow = 1;
    CHECK(render(7));
    const auto spotShadow = read();
    CHECK(only_center_channel_reduced(unshadowed, spotShadow, 0));
    for (std::size_t viewIndex = 0; viewIndex < fillOnly.size(); ++viewIndex)
    {
        CHECK(*spotShadow[viewIndex][0].try_value() == *fillOnly[viewIndex][0].try_value());
    }

    // 2 種類の影を同時に使い、一方を無効にしても他方の深度を引き続き参照する
    a_receiver.directionalLights[0].castsShadow = 1;
    CHECK(render(8));
    const auto bothShadows = read();
    CHECK(only_center_channel_reduced(spotShadow, bothShadows, 2));
    a_receiver.spotLights[1].castsShadow = 0;
    CHECK(render(9));
    CHECK(only_center_channel_reduced(read(), bothShadows, 0));

    // 光源をその場で回転し、前回の影があった中心から光を外す。新しい照射先に古い影が残らないことを調べる
    a_receiver.directionalLights[0].castsShadow = 0;
    a_receiver.spotLights[1].castsShadow = 1;
    a_receiver.spotLights[1].direction = *rotatedDirection.try_value();
    CHECK(render(10));
    const auto rotated = read();
    a_receiver.spotLights[1].castsShadow = 0;
    CHECK(render(11));
    const auto rotatedUnshadowed = read();
    for (std::size_t viewIndex = 0; viewIndex < rotated.size(); ++viewIndex)
    {
        CHECK(rotated[viewIndex][0].has_value() && rotated[viewIndex][1].has_value() &&
              rotatedUnshadowed[viewIndex][1].has_value() && fillOnly[viewIndex][1].has_value());
        CHECK(*rotated[viewIndex][0].try_value() == *fillOnly[viewIndex][0].try_value());
        CHECK(*rotated[viewIndex][1].try_value() == *rotatedUnshadowed[viewIndex][1].try_value());
        CHECK((*rotated[viewIndex][1].try_value())[0] > (*fillOnly[viewIndex][1].try_value())[0] + 20);
    }
    a_receiver.spotLights.clear();
    CHECK(render(12) && render(13) && matches_baseline(read()));

    // 左右から同じ中心を照らし、それぞれ異なる遮蔽物と影 Tile を使う
    const auto leftDirection = *spotDirection.try_value();
    const auto outer = std::cos(cue::math::degrees_to_radians(8.0f));
    const auto inner = std::cos(cue::math::degrees_to_radians(4.0f));
    a_receiver.directionalLights.clear();
    a_receiver.spotLights = {
        {spotPosition, 8.0f, {1.0f, 0.0f, 0.0f}, 1.6f, leftDirection, outer, inner},
        {{-spotPosition.x, spotPosition.y, spotPosition.z}, 8.0f, {0.0f, 0.0f, 1.0f}, 1.6f,
         {-leftDirection.x, leftDirection.y, leftDirection.z}, outer, inner}};
    a_receiver.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.24f, 0.4f, 0.25f}) *
        cue::math::translation_matrix(cue::math::float3{1.56f, 0.0f, 1.3f}), std::string(cue::k_cubeMeshId)});
    CHECK(render(14));
    const auto bothLit = read();
    a_receiver.spotLights[0].castsShadow = 1;
    CHECK(render(15));
    const auto leftShadowed = read();
    CHECK(only_center_channel_reduced(bothLit, leftShadowed, 0));
    a_receiver.spotLights[1].castsShadow = 1;
    CHECK(render(16));
    const auto twoSpotShadows = read();
    CHECK(only_center_channel_reduced(leftShadowed, twoSpotShadows, 2));
    a_receiver.spotLights[0].castsShadow = 0;
    CHECK(render(17) && only_center_channel_reduced(read(), twoSpotShadows, 0));
    const auto sceneWithoutAtlas = a_primary.color_pixels();
    const auto gameWithoutAtlas = a_secondary.color_pixels();
    views.showShadowAtlas = true;
    CHECK(render(18));
    const auto sceneWithAtlas = a_primary.color_pixels();
    const auto gameWithAtlas = a_secondary.color_pixels();
    CHECK(sceneWithoutAtlas.has_value() && sceneWithAtlas.has_value() &&
          *sceneWithoutAtlas.try_value() != *sceneWithAtlas.try_value());
    CHECK(gameWithoutAtlas.has_value() && gameWithAtlas.has_value() &&
          *gameWithoutAtlas.try_value() == *gameWithAtlas.try_value());
    return true;
}

/// @brief 点光源の面境界と移動、ほかの光源の影との共存を両 View の画素から確認する
template <typename RecordFrame>
bool verify_forward_point_shadows(cue::ISceneRenderer &a_renderer, const Capture &a_primary,
                                  const Capture &a_secondary, cue::SceneRenderSnapshot a_receiver,
                                  const cue::math::floatTransform &a_camera, RecordFrame a_record)
{
    a_receiver.objects[0].world = cue::math::scale_matrix(cue::math::float3{5.0f, 3.0f, 0.2f}) *
        cue::math::translation_matrix(cue::math::float3{0.0f, 0.0f, -1.0f});
    a_receiver.objects[0].baseColorOverride = std::array{1.0f, 1.0f, 1.0f, 1.0f};
    a_receiver.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.08f};
    a_receiver.pointLights = {{{0.0f, 0.0f, 2.0f}, 5.0f, {1.0f, 0.0f, 0.0f}, 0.35f}};
    constexpr float k_diagonal = 0.70710678f;
    a_receiver.directionalLights = {{{k_diagonal, 0.0f, -k_diagonal}, 0.55f, {0.0f, 0.0f, 1.0f}}};
    // 点光源の X を半画素ずらし、受光面の画素中心が +X / -Z の境界を通るようにする
    constexpr float k_receiverZ = -0.9f;
    const auto pixelWidth = 2.0f * (a_camera.position.z - k_receiverZ) *
                            std::tan(a_receiver.camera->verticalFovRadians * 0.5f) / 64.0f;
    const cue::math::float3 pointPosition{-3.2f + pixelWidth * 0.5f, 0.0f, 2.3f};
    const cue::math::float3 spotPosition{-2.4f, 0.0f, 2.4f};
    const auto spotDirection = cue::math::normalize(cue::math::float3{0.0f, 0.0f, -0.9f} - spotPosition);
    CHECK(spotDirection.has_value());
    a_receiver.spotLights = {{spotPosition, 8.0f, {0.0f, 1.0f, 0.0f}, 1.6f, *spotDirection.try_value(),
                              std::cos(cue::math::degrees_to_radians(8.0f)),
                              std::cos(cue::math::degrees_to_radians(4.0f))}};

    auto sceneCamera = a_camera;
    sceneCamera.position.x = 3.0f * pixelWidth;
    auto view = cue::math::view_from_transform(sceneCamera);
    CHECK(view.has_value());
    cue::SceneRenderViews views{true, true, cue::RenderCameraData{view.take_value()}};
    views.lightingMode = cue::SceneLightingMode::Forward;
    views.meshMode = cue::SceneMeshMode::Classic;
    views.geometryMode = cue::SceneGeometryMode::VertexShader;
    views.frustumCulling = cue::SceneFrustumCulling::Cpu;
    views.useIncrementalUploads = true;
    std::uint64_t nextFrame = 0;
    const auto render = [&]
    {
        const auto frame = nextFrame++;
        return a_renderer.publish_frame(frame, a_receiver, views).has_value() && a_record(frame);
    };
    CHECK(a_primary.width == 64 && a_secondary.width == 64);
    constexpr std::size_t k_seamSamples = 3;
    const auto read = [&]
    {
        // 境界の中心と両隣を読む。最後の画素は光源を移動した後の影の中心付近にある
        const auto samples = [](const Capture &a_capture, std::uint32_t a_seam, std::uint32_t a_movedShadow)
        {
            const auto y = a_capture.height / 2;
            return std::array{a_capture.pixel(a_seam - 1, y), a_capture.pixel(a_seam, y),
                              a_capture.pixel(a_seam + 1, y), a_capture.pixel(a_movedShadow, y)};
        };
        return std::array{samples(a_primary, 29, 47), samples(a_secondary, 32, 50)};
    };
    const auto check_sample = [](const auto &a_before, const auto &a_after, std::size_t a_sample,
                                 std::optional<std::size_t> a_shadowedChannel = {})
    {
        for (std::size_t viewIndex = 0; viewIndex < a_before.size(); ++viewIndex)
        {
            const auto &before = a_before[viewIndex][a_sample];
            const auto &after = a_after[viewIndex][a_sample];
            CHECK(before.has_value() && after.has_value());
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                const int baseline = (*before.try_value())[channel];
                const int actual = (*after.try_value())[channel];
                const bool isShadowed = a_shadowedChannel && channel == *a_shadowedChannel;
                const bool matches = isShadowed ? baseline > actual + 12 : baseline == actual;
                if (!matches)
                {
                    std::fprintf(stderr, "Point shadow view %zu sample %zu channel %zu: %d to %d\n",
                                 viewIndex, a_sample, channel, baseline, actual);
                }
                CHECK(matches);
            }
        }
        return true;
    };
    const auto check_seam = [&](const auto &a_before, const auto &a_after,
                                std::optional<std::size_t> a_shadowedChannel = {})
    {
        for (std::size_t sample = 0; sample < k_seamSamples; ++sample)
        {
            CHECK(check_sample(a_before, a_after, sample, a_shadowedChannel));
        }
        return true;
    };
    const auto receiver_is_drawn = [](const Capture &a_capture)
    {
        const auto center = a_capture.center();
        const auto depth = a_capture.center_depth();
        return center.has_value() && depth.has_value() && (*center.try_value())[0] > 70 &&
               *depth.try_value() > 0.0f && *depth.try_value() < 1.0f;
    };

    // 両 View の実画素で受光面を確認してから、初期化直後の Frame を比較の基準にする
    CHECK(render());
    for (int frame = 0; frame < 4 && (!receiver_is_drawn(a_primary) || !receiver_is_drawn(a_secondary)); ++frame)
    {
        CHECK(render());
    }
    CHECK(receiver_is_drawn(a_primary) && receiver_is_drawn(a_secondary));
    const auto fillOnly = read();
    // 2 灯目の点光源だけに影を設定し、先頭の点光源の赤が影の中でも保持されることを確認する
    a_receiver.pointLights.push_back({pointPosition, 10.0f, {1.0f, 0.0f, 0.0f}, 1.6f});
    CHECK(render());
    const auto lit = read();
    a_receiver.pointLights[1].castsShadow = 1;
    CHECK(render());
    const auto litAcrossSeam = read();
    CHECK(check_seam(lit, litAcrossSeam));

    // 両 Camera の画面左外に置いた遮蔽物が、点光源から見た面境界の両側を遮る
    a_receiver.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.30f, 0.48f, 0.26f}) *
        cue::math::translation_matrix(cue::math::float3{-1.6f, 0.0f, 0.7f}), std::string(cue::k_cubeMeshId)});
    CHECK(render());
    const auto acrossSeam = read();
    CHECK(check_seam(lit, acrossSeam, 0));
    CHECK(check_seam(fillOnly, acrossSeam));
    CHECK(check_sample(lit, acrossSeam, k_seamSamples));

    // 光源を左に動かすと、固定した遮蔽物が落とす影は x=0 から x=1.3 へ移動する
    a_receiver.pointLights[1].position.x = -4.5f;
    CHECK(render());
    const auto movedShadow = read();
    a_receiver.pointLights[1].castsShadow = 0;
    CHECK(render());
    const auto movedLit = read();
    CHECK(check_seam(movedLit, movedShadow));
    CHECK(check_sample(movedLit, movedShadow, k_seamSamples, 0));

    // 遮蔽物を追加して Spot の光線も遮り、3 種類の影で各光源の色だけが順に減ることを確認する
    a_receiver.pointLights[1].position = pointPosition;
    a_receiver.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.34f, 0.48f, 0.25f}) *
        cue::math::translation_matrix(cue::math::float3{-1.59f, 0.0f, 1.3f}), std::string(cue::k_cubeMeshId)});
    CHECK(render());
    const auto allLit = read();
    a_receiver.pointLights[1].castsShadow = 1;
    CHECK(render());
    const auto pointShadow = read();
    CHECK(check_seam(allLit, pointShadow, 0));
    a_receiver.directionalLights[0].castsShadow = 1;
    CHECK(render());
    const auto withDirectional = read();
    CHECK(check_seam(pointShadow, withDirectional, 2));
    a_receiver.spotLights[0].castsShadow = 1;
    CHECK(render());
    const auto allShadows = read();
    CHECK(check_seam(withDirectional, allShadows, 1));

    // 同じ Atlas を使った二つの Frame Slot を再利用し、無効化の後に古い影が残らないことを確かめる
    a_receiver.pointLights[1].castsShadow = 0;
    a_receiver.directionalLights[0].castsShadow = 0;
    a_receiver.spotLights[0].castsShadow = 0;
    for (int slot = 0; slot < 2; ++slot)
    {
        CHECK(render());
        const auto restored = read();
        CHECK(check_seam(allLit, restored) && check_sample(allLit, restored, k_seamSamples));
    }

    // 構図全体を回し、異なる上方向を持つ Y 面を含めて 6 面すべてのサンプルを読む
    // 行列の先頭 3 行は、それぞれ X / Y / Z 軸の回転先を表す
    constexpr cue::math::float4x4 k_upAndBack{{{{0, 1, 0, 0}, {1, 0, 0, 0}, {0, 0, -1, 0}, {0, 0, 0, 1}}}};
    constexpr cue::math::float4x4 k_downAndLeft{{{{0, -1, 0, 0}, {0, 0, -1, 0}, {1, 0, 0, 0}, {0, 0, 0, 1}}}};
    const auto originalView = a_receiver.camera->view;
    const auto originalPrimaryView = views.primaryCamera->view;
    const auto originalReceiver = a_receiver.objects[0];
    const auto originalCaster = a_receiver.objects[1];
    const auto originalFillPosition = a_receiver.pointLights[0].position;
    a_receiver.directionalLights.clear();
    a_receiver.spotLights.clear();
    for (const auto &turn : {k_upAndBack, k_downAndLeft})
    {
        const auto undoTurn = cue::math::transpose(turn);
        a_receiver.camera->view = undoTurn * originalView;
        views.primaryCamera->view = undoTurn * originalPrimaryView;
        auto fillPosition = cue::math::transform_point(originalFillPosition, turn);
        auto shadowPosition = cue::math::transform_point(pointPosition, turn);
        CHECK(fillPosition.has_value() && shadowPosition.has_value());
        a_receiver.pointLights[0].position = fillPosition.take_value();
        a_receiver.pointLights[1].position = shadowPosition.take_value();
        a_receiver.pointLights[1].castsShadow = 0;
        a_receiver.objects = {originalReceiver};
        a_receiver.objects[0].world = originalReceiver.world * turn;
        CHECK(render());
        const auto rotatedLit = read();
        a_receiver.pointLights[1].castsShadow = 1;
        CHECK(render());
        CHECK(check_seam(rotatedLit, read()));
        a_receiver.objects.push_back(originalCaster);
        a_receiver.objects[1].world = originalCaster.world * turn;
        CHECK(render());
        CHECK(check_seam(rotatedLit, read(), 0));
    }
    return true;
}

/// @brief 通常材質と PBR 材質で同じ Frame の両 View に拡散モデルの切り替えが反映されることを確認する
template <typename RecordFrame>
bool verify_forward_diffuse_models(cue::ISceneRenderer &a_renderer, const Capture &a_primary,
                                   const Capture &a_secondary, cue::SceneRenderSnapshot a_snapshot,
                                   RecordFrame a_record)
{
    const std::array materials = {
        cue::SceneMaterialDesc{"diffuse", {0.4f, 0.4f, 0.4f, 1.0f}},
        cue::SceneMaterialDesc{"pbr", {0.4f, 0.4f, 0.4f, 1.0f}, {}, cue::MetallicRoughness{0.0f, 0.75f}},
        cue::SceneMaterialDesc{"metal", {0.4f, 0.4f, 0.4f, 1.0f}, {}, cue::MetallicRoughness{1.0f, 0.75f}}};
    CHECK(a_renderer.set_materials(materials).has_value());
    a_snapshot.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.05f};
    // Cube 正面に対し、赤は接線方向、緑は斜め後方、青は正面から当てる
    constexpr float k_diagonal = 0.70710678f;
    a_snapshot.directionalLights = {
        {{1.0f, 0.0f, 0.0f}, 1.0f, {1.0f, 0.0f, 0.0f}},
        {{0.0f, k_diagonal, k_diagonal}, 1.0f, {0.0f, 1.0f, 0.0f}},
        {{0.0f, 0.0f, -1.0f}, 0.5f, {0.0f, 0.0f, 1.0f}}};
    cue::SceneRenderViews views;
    views.isSecondaryVisible = true;
    std::uint64_t frame = 0;
    for (std::size_t materialIndex = 0; materialIndex < materials.size(); ++materialIndex)
    {
        a_snapshot.objects.front().materialId = materials[materialIndex].assetId;
        views.diffuseModel = cue::SceneDiffuseModel::Lambert;
        CHECK(a_renderer.publish_frame(frame, a_snapshot, views).has_value() && a_record(frame));
        ++frame;
        const auto lambert = std::array{a_primary.center(), a_secondary.center()};
        views.diffuseModel = cue::SceneDiffuseModel::HalfLambert;
        CHECK(a_renderer.publish_frame(frame, a_snapshot, views).has_value() && a_record(frame));
        ++frame;
        const auto halfLambert = std::array{a_primary.center(), a_secondary.center()};
        for (std::size_t view = 0; view < lambert.size(); ++view)
        {
            CHECK(lambert[view].has_value() && halfLambert[view].has_value());
            const auto &before = *lambert[view].try_value();
            const auto &after = *halfLambert[view].try_value();
            if (materialIndex == materials.size() - 1)
            {
                // 拡散成分を持たない金属の鏡面反射は、拡散モデルを切り替えても同じ
                CHECK(after == before);
            }
            else
            {
                CHECK(after[0] > before[0] && after[1] > before[1] && after[2] == before[2]);
            }
        }
    }
    return true;
}

/// @brief Classic Forward の可視色・深度・Caster Shadow が同じ Alpha 判定を使うことを確認する
template <typename RecordFrame>
bool verify_forward_alpha_mask(cue::ISceneRenderer &a_renderer, const Capture &a_primary,
                               const Capture &a_secondary, cue::SceneRenderSnapshot a_snapshot,
                               RecordFrame a_record)
{
    const auto makeTexture = [](const char *a_id, std::array<unsigned char, 4> a_alpha)
    {
        auto texture = std::make_shared<cue::TextureResource>();
        texture->assetId = a_id;
        texture->data.width = 2;
        texture->data.height = 2;
        const std::array<unsigned char, 16> image{255, 255, 255, a_alpha[0], 255, 255, 255, a_alpha[1],
                                                  255, 255, 255, a_alpha[2], 255, 255, 255, a_alpha[3]};
        const auto bytes = std::as_bytes(std::span{image});
        texture->data.bytes.assign(bytes.begin(), bytes.end());
        return texture;
    };
    const auto checker = makeTexture("85d0df4d-4898-4bed-9b6a-e1e441d90247", {0, 255, 255, 0});
    const auto clear = makeTexture("f06b7a2d-b565-45c1-865c-fd2bf93e3683", {0, 0, 0, 0});
    const auto solid = makeTexture("dbb79dc7-a261-468f-847c-0c60bd71c35e", {255, 255, 255, 255});
    std::array materials{cue::SceneMaterialDesc{"mask-checker", {1, 0, 0, 1}, checker},
                         cue::SceneMaterialDesc{"mask-clear", {1, 0, 0, 1}, clear},
                         cue::SceneMaterialDesc{"mask-solid", {1, 0, 0, 1}, solid},
                         cue::SceneMaterialDesc{"mask-factor", {1, 0, 0, 0.25f}, solid},
                         cue::SceneMaterialDesc{"opaque-clear", {1, 0, 0, 0.25f}, clear},
                         cue::SceneMaterialDesc{"blend-red", {1, 0, 0, 0.5f}},
                         cue::SceneMaterialDesc{"blend-green", {0, 1, 0, 0.5f}}};
    for (auto &material : materials)
    {
        material.alpha = {cue::MaterialAlphaMode::Masked, 0.5f};
    }
    materials[4].alpha.mode = cue::MaterialAlphaMode::Opaque;
    materials[5].alpha.mode = cue::MaterialAlphaMode::Translucent;
    materials[6].alpha.mode = cue::MaterialAlphaMode::Translucent;
    CHECK(a_renderer.set_materials(materials).has_value());
    a_snapshot.objects[0].materialId = materials[0].assetId;
    a_snapshot.objects.push_back({cue::math::scale_matrix(cue::math::float3{3, 3, 0.1f}) *
        cue::math::translation_matrix(cue::math::float3{0, 0, -1}), std::string(cue::k_cubeMeshId)});
    a_snapshot.objects[1].baseColorOverride = std::array{0.0f, 0.0f, 1.0f, 1.0f};
    cue::SceneRenderViews views{true, true, *a_snapshot.camera};
    views.meshMode = cue::SceneMeshMode::Classic;
    views.geometryMode = cue::SceneGeometryMode::VertexShader;
    views.lightingMode = cue::SceneLightingMode::Forward;
    std::uint64_t frame = 0;
    const auto render = [&]
    {
        const auto current = frame++;
        return a_renderer.publish_frame(current, a_snapshot, views).has_value() && a_record(current);
    };
    CHECK(render());
    for (const Capture *capture : {&a_primary, &a_secondary})
    {
        const auto hole = capture->pixel(24, 24);
        const auto covered = capture->pixel(40, 24);
        CHECK(hole.has_value() && covered.has_value());
        CHECK((*hole.try_value())[2] > 180 && (*hole.try_value())[0] < 80);
        CHECK((*covered.try_value())[0] > 180 && (*covered.try_value())[2] < 80);
    }
    a_snapshot.objects[0].materialId = materials[1].assetId;
    CHECK(render());
    const auto clearDepth = a_primary.center_depth();
    const auto clearColor = a_primary.center();
    CHECK(clearDepth.has_value() && clearColor.has_value() && (*clearColor.try_value())[2] > 180);
    a_snapshot.objects[0].materialId = materials[3].assetId;
    CHECK(render());
    const auto factorDepth = a_primary.center_depth();
    CHECK(factorDepth.has_value() && cue::math::nearly_equal(*clearDepth.try_value(), *factorDepth.try_value(),
                                                             0.0001f, 0.0001f));
    a_snapshot.objects[0].materialId = materials[4].assetId;
    CHECK(render());
    const auto opaqueDepth = a_primary.center_depth();
    const auto opaqueColor = a_primary.center();
    CHECK(opaqueDepth.has_value() && opaqueColor.has_value() &&
          *opaqueDepth.try_value() < *clearDepth.try_value() && (*opaqueColor.try_value())[0] > 180);
    a_snapshot.objects[0].materialId = materials[2].assetId;
    CHECK(render());
    const auto solidDepth = a_primary.center_depth();
    const auto solidColor = a_primary.center();
    CHECK(solidDepth.has_value() && solidColor.has_value() &&
          *solidDepth.try_value() < *clearDepth.try_value() && (*solidColor.try_value())[0] > 180);

    // 既存の Directional Shadow テストと同じ配置で、画面外 Caster の影を中心画素で比較する
    a_snapshot.objects[0].world = cue::math::scale_matrix(cue::math::float3{0.65f, 0.65f, 0.65f}) *
        cue::math::translation_matrix(cue::math::float3{-2.2f, 0, 1.3f});
    a_snapshot.objects[1].world = cue::math::scale_matrix(cue::math::float3{5.0f, 3.0f, 0.2f}) *
        cue::math::translation_matrix(cue::math::float3{0, 0, -1});
    a_snapshot.objects[1].baseColorOverride = std::array{1.0f, 1.0f, 1.0f, 1.0f};
    a_snapshot.ambientLight = cue::RenderAmbientLight{{1, 1, 1}, 0.08f};
    constexpr float k_diagonal = 0.70710678f;
    a_snapshot.directionalLights = {{{k_diagonal, 0, -k_diagonal}, 0.55f, {0, 0, 1}}};
    CHECK(render());
    const auto unshadowed = a_primary.center();
    CHECK(unshadowed.has_value());
    a_snapshot.directionalLights[0].castsShadow = 1;
    CHECK(render());
    const auto shadowed = a_primary.center();
    CHECK(shadowed.has_value());
    a_snapshot.objects[0].materialId = materials[1].assetId;
    CHECK(render());
    const auto cutout = a_primary.center();
    CHECK(cutout.has_value());
    CHECK((*unshadowed.try_value())[2] > (*shadowed.try_value())[2] + 30);
    CHECK((*cutout.try_value())[2] > (*shadowed.try_value())[2] + 30);

    // 先頭の区画が手前にあっても遠方を先に合成し、Depth は不透明面だけが書く
    a_snapshot.ambientLight.reset();
    a_snapshot.directionalLights.clear();
    const auto planar = [](float a_z)
    {
        return cue::math::scale_matrix(cue::math::float3{3, 3, 0.1f}) *
            cue::math::translation_matrix(cue::math::float3{0, 0, a_z});
    };
    a_snapshot.objects[0].world = planar(0.2f);
    a_snapshot.objects[0].materialId = materials[5].assetId;
    a_snapshot.objects[1].world = planar(-1.0f);
    a_snapshot.objects[1].baseColorOverride = std::array{0.0f, 0.0f, 1.0f, 1.0f};
    a_snapshot.objects.push_back({planar(-0.4f), std::string(cue::k_cubeMeshId)});
    a_snapshot.objects[2].materialId = materials[6].assetId;
    CHECK(render());
    const auto translucentDepth = a_primary.center_depth();
    CHECK(translucentDepth.has_value() && cue::math::nearly_equal(
        *translucentDepth.try_value(), *clearDepth.try_value(), 0.0001f, 0.0001f));
    for (const Capture *capture : {&a_primary, &a_secondary})
    {
        const auto center = capture->center();
        CHECK(center.has_value());
        const auto &rgb = *center.try_value();
        CHECK(rgb[0] > 120 && rgb[0] < 136 && rgb[1] > 56 && rgb[1] < 72 && rgb[2] > 56 && rgb[2] < 72);
    }
    std::swap(a_snapshot.objects[0].world, a_snapshot.objects[2].world);
    CHECK(render());
    const auto flipped = a_primary.center();
    CHECK(flipped.has_value() && (*flipped.try_value())[1] > (*flipped.try_value())[0] + 40);
    a_snapshot.objects[1].world = planar(0.4f);
    CHECK(render());
    const auto hidden = a_primary.center();
    CHECK(hidden.has_value() && (*hidden.try_value())[0] == 0 && (*hidden.try_value())[1] == 0 &&
          (*hidden.try_value())[2] > 240);
    return true;
}

/// @brief 同一粒子列の二 View 描画と独立 Preview、停止後の消滅を実画素で確認する
template <typename RecordFrame>
bool verify_forward_particles(cue::ISceneRenderer &a_renderer, const Capture &a_primary,
                              const Capture &a_secondary, const Capture &a_preview,
                              cue::SceneRenderSnapshot a_snapshot, RecordFrame a_record)
{
    a_snapshot.objects.clear();
    cue::RenderEffectEmitter scene;
    scene.ageSeconds = 0.1f;
    scene.speed = 0.0f;
    scene.size = 0.7f;
    scene.color = {1.0f, 0.0f, 0.0f, 0.5f};
    scene.count = 1;
    a_snapshot.effectEmitters = {scene};
    auto preview = scene;
    preview.color = {0.0f, 1.0f, 0.0f, 0.5f};
    cue::SceneRenderViews views{true, true, *a_snapshot.camera};
    views.meshMode = cue::SceneMeshMode::Classic;
    views.geometryMode = cue::SceneGeometryMode::VertexShader;
    views.lightingMode = cue::SceneLightingMode::Forward;
    views.effectPreviewCamera = *a_snapshot.camera;
    views.effectPreviewEmitters = {preview};
    std::uint64_t frame = 0;
    const auto render = [&]
    {
        const auto current = frame++;
        return a_renderer.publish_frame(current, a_snapshot, views).has_value() && a_record(current);
    };
    CHECK(render());
    const auto sceneColor = a_primary.center();
    const auto gameColor = a_secondary.center();
    const auto previewColor = a_preview.center();
    CHECK(sceneColor.has_value() && gameColor.has_value() && previewColor.has_value());
    CHECK((*sceneColor.try_value())[0] > (*sceneColor.try_value())[1] + 25);
    CHECK(*sceneColor.try_value() == *gameColor.try_value());
    CHECK((*previewColor.try_value())[1] > (*previewColor.try_value())[0] + 25);

    auto shifted = *views.effectPreviewCamera;
    shifted.view.values[3][0] -= 10.0f;
    views.effectPreviewCamera = shifted;
    CHECK(render());
    const auto outsidePreview = a_preview.center();
    const auto unchangedScene = a_primary.center();
    CHECK(outsidePreview.has_value() && unchangedScene.has_value());
    CHECK((*outsidePreview.try_value())[1] + 20 < (*previewColor.try_value())[1]);
    CHECK(*unchangedScene.try_value() == *sceneColor.try_value());

    views.effectPreviewCamera = *a_snapshot.camera;
    a_snapshot.effectEmitters[0].ageSeconds = 2.0f;
    views.effectPreviewEmitters[0].ageSeconds = 2.0f;
    CHECK(render());
    const auto endedScene = a_primary.center();
    const auto endedGame = a_secondary.center();
    const auto endedPreview = a_preview.center();
    CHECK(endedScene.has_value() && endedGame.has_value() && endedPreview.has_value());
    CHECK((*endedScene.try_value())[0] + 20 < (*sceneColor.try_value())[0]);
    CHECK(*endedScene.try_value() == *endedGame.try_value());
    CHECK((*endedPreview.try_value())[1] + 20 < (*previewColor.try_value())[1]);

    using channelPair = std::array<unsigned char, 2>;
    using capturedViews = std::array<std::array<unsigned char, 4>, 2>;
    const auto render_and_sample_views = [&](capturedViews &a_colors)
    {
        CHECK(render());
        const auto primary = a_primary.center();
        const auto secondary = a_secondary.center();
        const auto preview = a_preview.center();
        CHECK(primary.has_value() && secondary.has_value() && preview.has_value());
        CHECK(*primary.try_value() == *secondary.try_value());
        a_colors = {*primary.try_value(), *preview.try_value()};
        return true;
    };
    const auto view_channel = [](const capturedViews &a_colors, std::size_t a_channel) -> channelPair
    {
        return {a_colors[0][a_channel], a_colors[1][a_channel]};
    };
    // 加算色を使い、3 View が同じ時刻の放出数を描き、逆方向へのシークでも復元することを確認する
    const auto sample = [&](float a_age, cue::EffectPlayback a_playback, channelPair &a_channels)
    {
        for (auto *emitter : {&a_snapshot.effectEmitters[0], &views.effectPreviewEmitters[0]})
        {
            emitter->playback = a_playback;
            emitter->ageSeconds = a_age;
            emitter->lifetimeSeconds = 0.375f;
            emitter->count = 4;
            emitter->color[3] = 0.25f;
        }
        capturedViews colors;
        CHECK(render_and_sample_views(colors));
        a_channels = {colors[0][0], colors[1][1]};
        return true;
    };
    const auto brighter = [](const channelPair &a_lit, const channelPair &a_dark)
    {
        return a_lit[0] > a_dark[0] + 8 && a_lit[1] > a_dark[1] + 8;
    };
    const cue::EffectPlayback finite{0.25f, 0.5f, 4, false};
    channelPair before, firstBirth, beforeSecond, afterSecond, tail, expired;
    CHECK(sample(0.125f, finite, before));
    CHECK(sample(0.25f, finite, firstBirth) && brighter(firstBirth, before));
    CHECK(sample(0.4375f, finite, beforeSecond));
    CHECK(sample(0.5625f, finite, afterSecond) && brighter(afterSecond, beforeSecond));
    CHECK(sample(0.8125f, finite, tail) && brighter(tail, before));
    CHECK(sample(1.0f, finite, expired) && expired == before);

    // 短い周期を使い、一つ前の周期に限らず寿命内の履歴を重ねて描画する
    const cue::EffectPlayback looping{0.25f, 0.125f, 8, true};
    channelPair firstCycle, secondCycle, thirdCycle, laterCycle, rewound;
    CHECK(sample(0.25f, looping, firstCycle) && firstCycle == firstBirth);
    CHECK(sample(0.375f, looping, secondCycle) && brighter(secondCycle, firstCycle));
    CHECK(sample(0.5f, looping, thirdCycle) && brighter(thirdCycle, secondCycle));
    CHECK(sample(4096.5f, looping, laterCycle) && laterCycle == thirdCycle);
    CHECK(sample(0.125f, looping, rewound) && rewound == before);
    CHECK(sample(0.25f, looping, rewound) && rewound == firstCycle);

    // 一周期の放出数が整数にならない設定でも、0.75 秒の境界では新規放出が起きない
    const cue::EffectPlayback fractionalLoop{0.0f, 0.75f, 2, true};
    const cue::EffectPlayback fractionalFinite{0.0f, 0.75f, 2, false};
    channelPair atBoundary, finiteTail, beforeNext, nextBirth;
    CHECK(sample(0.75f, fractionalLoop, atBoundary) && brighter(atBoundary, before));
    CHECK(sample(0.75f, fractionalFinite, finiteTail) && atBoundary == finiteTail);
    CHECK(sample(0.875f, fractionalLoop, beforeNext) && beforeNext == before);
    CHECK(sample(1.0f, fractionalLoop, nextBirth) && nextBirth == firstBirth);
    CHECK(sample(4097.0f, fractionalLoop, laterCycle) && laterCycle == nextBirth);

    // 同じ位置に発光と火花を置き、二つの Emitter の出力と開始順を色の成分で区別する
    auto flash = scene;
    flash.lifetimeSeconds = 0.25f;
    flash.color = {0.0f, 1.0f, 0.0f, 0.5f};
    auto sparks = scene;
    sparks.lifetimeSeconds = 0.5f;
    sparks.playback.startDelay = 0.15f;
    a_snapshot.effectEmitters = {flash, sparks};
    const auto sample_effect = [&](float a_age, capturedViews &a_colors)
    {
        for (auto &emitter : a_snapshot.effectEmitters)
        {
            emitter.ageSeconds = a_age;
        }
        views.effectPreviewEmitters = a_snapshot.effectEmitters;
        return render_and_sample_views(a_colors);
    };
    capturedViews empty, start, beforeSparks, combined, onlySparks, rewoundViews;
    CHECK(sample_effect(0.75f, empty));
    CHECK(sample_effect(0.0f, start) && brighter(view_channel(start, 1), view_channel(empty, 1)));
    CHECK(view_channel(start, 0) == view_channel(empty, 0));
    CHECK(sample_effect(0.125f, beforeSparks) && view_channel(beforeSparks, 0) == view_channel(empty, 0));
    CHECK(sample_effect(0.15f, combined) && brighter(view_channel(combined, 0), view_channel(empty, 0)));
    CHECK(brighter(view_channel(combined, 1), view_channel(empty, 1)));
    CHECK(sample_effect(0.3125f, onlySparks) && brighter(view_channel(onlySparks, 0), view_channel(empty, 0)));
    CHECK(view_channel(onlySparks, 1) == view_channel(empty, 1));
    CHECK(sample_effect(0.125f, rewoundViews) && rewoundViews == beforeSparks);
    CHECK(sample_effect(0.0f, rewoundViews) && rewoundViews == start);

    // 画面中央で重なる発光・煙・火花を、描画順と異なる順番で提出する
    auto rearGlow = scene;
    rearGlow.origin.z = -0.75f;
    rearGlow.ageSeconds = 0.0f;
    rearGlow.color = {1.0f, 0.0f, 0.0f, 0.5f};
    auto frontSparks = rearGlow;
    frontSparks.origin.z = 0.75f;
    frontSparks.color = {0.0f, 0.0f, 1.0f, 0.5f};
    auto smoke = rearGlow;
    smoke.origin.z = 0.0f;
    smoke.color = {0.0f, 0.0f, 0.0f, 0.8f};
    smoke.blendMode = cue::EffectBlendMode::Alpha;
    // 生存粒子を複数の Sort Block に分け、2 のべき乗に満たない末尾も持たせる
    auto dormant = scene;
    dormant.ageSeconds = 2.0f;
    dormant.count = 1023;

    using blendPixels = std::array<std::array<unsigned char, 4>, 3>;
    const auto sample_blend = [&](bool a_hasSmoke, blendPixels &a_pixels)
    {
        a_snapshot.effectEmitters = {frontSparks, dormant, rearGlow};
        if (a_hasSmoke)
        {
            a_snapshot.effectEmitters.push_back(smoke);
        }
        views.effectPreviewEmitters = a_snapshot.effectEmitters;
        CHECK(render());
        const auto primary = a_primary.center();
        const auto secondary = a_secondary.center();
        const auto previewPixel = a_preview.center();
        CHECK(primary.has_value() && secondary.has_value() && previewPixel.has_value());
        a_pixels = {*primary.try_value(), *secondary.try_value(), *previewPixel.try_value()};
        return true;
    };
    const auto verify_blend = [](const auto &a_before, const auto &a_after, std::size_t a_behind, std::size_t a_front)
    {
        // 奥の加算色は弱まり、手前の加算色は背景色の減衰分だけ変化する
        CHECK(a_after[a_behind] > 40 && a_before[a_behind] > a_after[a_behind] + 30);
        CHECK(a_after[a_front] > 140 && std::abs(int{a_before[a_front]} - int{a_after[a_front]}) < 12);
        CHECK(a_after[1] < a_before[1]);
        return true;
    };
    blendPixels additiveOnly, mixed;
    CHECK(sample_blend(false, additiveOnly) && sample_blend(true, mixed));
    CHECK(mixed[0] == mixed[1]);
    for (std::size_t index = 0; index < mixed.size(); ++index)
    {
        CHECK(verify_blend(additiveOnly[index], mixed[index], 0, 2));
    }

    // Scene と Preview だけを裏側へ回すと、同じ Frame でも Game と逆の順で合成する
    cue::math::floatTransform reverseTransform;
    reverseTransform.position.z = -3.0f;
    auto rotation = cue::math::rotation_axis_angle(cue::math::float3{0, 1, 0}, cue::math::k_pi<float>);
    CHECK(rotation.has_value());
    reverseTransform.rotation = rotation.take_value();
    auto reverseView = cue::math::view_from_transform(reverseTransform);
    CHECK(reverseView.has_value());
    auto reverseCamera = *a_snapshot.camera;
    reverseCamera.view = reverseView.take_value();
    views.primaryCamera = reverseCamera;
    views.effectPreviewCamera = reverseCamera;
    blendPixels reverseAdditive, reverseMixed;
    CHECK(sample_blend(false, reverseAdditive) && sample_blend(true, reverseMixed));
    CHECK(verify_blend(reverseAdditive[0], reverseMixed[0], 2, 0));
    CHECK(reverseMixed[1] == mixed[1]);
    CHECK(verify_blend(reverseAdditive[2], reverseMixed[2], 2, 0));

    // Sprite と同じ GPU Frame で立体形状と軌跡を描き、各形状が Preview にも出ることを確認する
    views.primaryCamera = *a_snapshot.camera;
    views.effectPreviewCamera = *a_snapshot.camera;
    const auto red_pixels = [](const Capture &a_capture)
    {
        std::size_t count = 0;
        for (std::uint32_t y = a_capture.height / 4; y < a_capture.height * 3 / 4; y += 2)
        {
            for (std::uint32_t x = a_capture.width / 4; x < a_capture.width * 3 / 4; x += 2)
            {
                const auto pixel = a_capture.pixel(x, y);
                if (pixel.has_value() && (*pixel.try_value())[0] > (*pixel.try_value())[1] + 20)
                {
                    ++count;
                }
            }
        }
        return count;
    };
    const auto shapes = {cue::EffectRenderMode::Mesh, cue::EffectRenderMode::Trail, cue::EffectRenderMode::Ribbon};
    for (const auto shape : shapes)
    {
        auto emitter = scene;
        emitter.renderMode = shape;
        emitter.ageSeconds = 0.25f;
        emitter.speed = 2.0f;
        emitter.size = 0.5f;
        a_snapshot.effectEmitters = {emitter};
        views.effectPreviewEmitters = {emitter};
        CHECK(render());
        const auto visible = red_pixels(a_primary);
        CHECK(visible > 2 && visible == red_pixels(a_secondary) && red_pixels(a_preview) > 2);
    }
    return true;
}

/// @brief 同じセルに入る二つの Mesh が可視なときと隠れたときの画素を比較する
template <typename RecordFrame>
bool verify_gpu_occlusion_cells(cue::ISceneRenderer &a_renderer, const Capture &a_scene, const Capture &a_game,
                                cue::SceneRenderSnapshot a_snapshot, RecordFrame a_record)
{
    constexpr float k_casterSeparation = 1.15f;
    const auto slab = cue::math::scale_matrix(cue::math::float3{2.0f, 4.0f, 0.15f});
    a_snapshot.objects[0].world = slab *
        cue::math::translation_matrix(cue::math::float3{-k_casterSeparation, 0, 0});
    auto rightSlab = a_snapshot.objects[0];
    rightSlab.world = slab * cue::math::translation_matrix(cue::math::float3{k_casterSeparation, 0, 0});
    a_snapshot.objects.push_back(std::move(rightSlab));
    for (const auto x : {0.01f, 0.08f})
    {
        const auto position = cue::math::scale_matrix(cue::math::float3{0.11f, 0.11f, 0.11f}) *
            cue::math::translation_matrix(cue::math::float3{x, 0.0f, -1.0f});
        a_snapshot.objects.push_back({position, std::string(cue::k_cubeMeshId)});
        a_snapshot.objects.back().baseColorOverride = std::array{1.0f, 0.0f, 0.0f, 1.0f};
    }
    cue::SceneRenderViews views{true, true, *a_snapshot.camera};
    views.meshMode = cue::SceneMeshMode::Classic;
    views.indirectBuild = cue::SceneIndirectBuild::Gpu;
    views.useGpuOcclusionCulling = true;
    std::uint64_t frame = 0;
    const auto render = [&]
    {
        const auto current = frame++;
        return a_renderer.publish_frame(current, a_snapshot, views).has_value() && a_record(current);
    };
    const auto compare = [&](bool a_isRedVisible)
    {
        views.useGpuCellOcclusionCulling = false;
        CHECK(render());
        const auto sceneReference = a_scene.color_pixels();
        const auto gameReference = a_game.color_pixels();
        CHECK(sceneReference.has_value() && gameReference.has_value());
        const auto sample = a_scene.center();
        CHECK(sample.has_value() && ((*sample.try_value())[0] > 180) == a_isRedVisible);
        views.useGpuCellOcclusionCulling = true;
        CHECK(render());
        const auto sceneCells = a_scene.color_pixels();
        const auto gameCells = a_game.color_pixels();
        CHECK(sceneCells.has_value() && *sceneCells.try_value() == *sceneReference.try_value());
        CHECK(gameCells.has_value() && *gameCells.try_value() == *gameReference.try_value());
        return true;
    };
    CHECK(compare(true));
    a_snapshot.objects[0].world.values[3][0] += k_casterSeparation;
    CHECK(compare(false));
    a_snapshot.objects[0].world.values[3][0] -= k_casterSeparation;
    CHECK(compare(true));
    return true;
}

/// @brief 同じ Graph で OFF、ON、OFF と切り替え、周辺色と HUD の合成順を確認する
template <typename RecordFrame>
bool verify_vignette(cue::ISceneRenderer &a_renderer, const Capture &a_scene, const Capture &a_game,
                     cue::SceneRenderSnapshot a_snapshot, RecordFrame a_record)
{
    a_snapshot.objects.clear();
    a_snapshot.gameUi.push_back({cue::GameUiKind::Bar, {0.0f, 0.0f, 0.25f, 0.25f}, {}, 1.0f});
    cue::SceneRenderViews views{true, true, *a_snapshot.camera};
    using viewPixels = std::array<std::array<unsigned char, 4>, 6>;
    const auto sample = [&](std::uint64_t a_frame, bool a_enabled, viewPixels &a_pixels)
    {
        views.isVignetteEnabled = a_enabled;
        CHECK(a_renderer.publish_frame(a_frame, a_snapshot, views).has_value() && a_record(a_frame));
        const std::array colors{
            a_scene.center(), a_scene.pixel(2, 2), a_scene.pixel(a_scene.width - 3, a_scene.height - 3),
            a_game.center(), a_game.pixel(a_game.width - 3, a_game.height - 3), a_game.pixel(5, 5)};
        for (std::size_t index = 0; index < colors.size(); ++index)
        {
            CHECK(colors[index].has_value());
            a_pixels[index] = *colors[index].try_value();
        }
        return true;
    };
    viewPixels off, on, restored;
    CHECK(sample(0, false, off) && sample(1, true, on) && sample(2, false, restored));

    // 中央は元の色を保ち、両 View の同じ位置で周辺色だけが暗くなる
    CHECK(off == restored && off[0] == off[1] && off[1] == off[2] && off[3] == off[4]);
    CHECK(on[0] == off[0] && on[3] == off[3]);
    CHECK(on[1] == on[2] && on[2] == on[4]);
    for (std::size_t channel = 0; channel < 3; ++channel)
    {
        CHECK(on[1][channel] + 12 < off[1][channel]);
    }
    CHECK(on[1][3] == off[1][3]);
    // HUD 内の画素はヴィネットと重なる位置でも同じ色で描画される
    CHECK(off[5] != off[3] && on[5] == off[5]);
    return true;
}

/// @brief Skin の再生と、重なった同一 Model から選択した個体の骨格だけが描かれることを確認する
template <typename RecordFrame>
bool verify_skeletal_animation(cue::ISceneRenderer &a_renderer, const Capture &a_scene, const Capture &a_game,
                               cue::SceneRenderSnapshot a_snapshot, RecordFrame a_record)
{
    cue::MeshDescriptor geometry;
    geometry.positions = {{-0.95f, -0.4f, 0}, {-0.25f, -0.4f, 0}, {-0.25f, 0.4f, 0}, {-0.95f, 0.4f, 0}};
    geometry.normals.assign(geometry.positions.size(), {0, 0, 1});
    geometry.uv0.resize(geometry.positions.size());
    geometry.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 2, 3};
    auto skin = std::make_shared<cue::SkinnedMeshData>();
    const cue::math::floatTransform rootPose{{-0.75f, 0.0f, -0.2f}};
    auto inverseBind = cue::math::float4x4::identity();
    inverseBind.values[3][0] = 0.75f;
    inverseBind.values[3][2] = 0.2f;
    skin->joints.push_back({"Root", -1, rootPose, inverseBind});
    skin->joints.push_back({"Child", 0, {{0.30f, 0.25f, 0.0f}}, cue::math::float4x4::identity()});
    cue::AnimationTrackDesc track;
    const auto moved = rootPose.position + cue::math::float3{1.2f, 0.0f, 0.0f};
    track.translations = {{0.0f, rootPose.position}, {0.5f, moved}, {1.0f, moved}};
    skin->clips.push_back({"Move", 1.0f, {std::move(track), {}}});
    skin->vertices.assign(geometry.positions.size(), {{}, {1.0f, 0.0f, 0.0f, 0.0f}});
    geometry.skin = std::move(skin);
    auto mesh = cue::MeshData::create(std::move(geometry));
    CHECK(mesh.has_value());
    const std::array meshes{cue::SceneMeshDesc{
        "a4c0e60c-79b4-4db0-a98f-6eb3aef188b2", std::make_shared<const cue::MeshData>(mesh.take_value())}};
    const auto registered = a_renderer.set_meshes(meshes);
    if (!registered.has_value())
    {
        std::fprintf(stderr, "Skin mesh registration: %s\n", registered.try_error()->operation.c_str());
    }
    CHECK(registered.has_value());
    a_snapshot.objects[0].meshId = meshes[0].assetId;
    cue::SceneRenderViews views{true, true, *a_snapshot.camera};
    using ViewPixels = std::array<std::array<unsigned char, 4>, 3>;
    using FramePixels = std::array<ViewPixels, 2>;
    const auto sample = [&](std::uint64_t a_frame, double a_seconds, FramePixels &a_pixels)
    {
        views.animationTimeSeconds = a_seconds;
        CHECK(a_renderer.publish_frame(a_frame, a_snapshot, views).has_value() && a_record(a_frame));
        const auto colors = [](const Capture &a_view)
        {
            return std::array{a_view.pixel(21, 32), a_view.pixel(43, 32), a_view.pixel(2, 2)};
        };
        const auto primary = colors(a_scene);
        const auto secondary = colors(a_game);
        for (std::size_t index = 0; index < primary.size(); ++index)
        {
            CHECK(primary[index].has_value() && secondary[index].has_value());
            a_pixels[0][index] = *primary[index].try_value();
            a_pixels[1][index] = *secondary[index].try_value();
        }
        return true;
    };
    FramePixels initial, translated, looped;
    CHECK(sample(0, 0.0, initial) && sample(1, 0.5, translated) && sample(2, 1.0, looped));
    CHECK(initial == looped);
    for (std::size_t view = 0; view < initial.size(); ++view)
    {
        CHECK(initial[view][0] != initial[view][2] && initial[view][1] == initial[view][2]);
        CHECK(translated[view][0] == translated[view][2] && translated[view][1] == initial[view][0]);
    }

    auto second = a_snapshot.objects.front();
    second.world.values[3][1] = -0.85f;
    a_snapshot.objects.push_back(std::move(second));
    // Line AA の被覆率は Adapter ごとに異なる。無彩色に近い背景と Mesh の上で色成分の差を検出する
    constexpr unsigned int k_lineColorDifference = 24;
    const auto count_bones = [](const Capture &a_view, std::uint32_t a_x, std::uint32_t a_y)
    {
        std::uint32_t count = 0;
        for (std::uint32_t y = a_y; y < a_y + 18; ++y)
        {
            for (std::uint32_t x = a_x; x < a_x + 16; ++x)
            {
                const auto pixel = a_view.pixel(x, y);
                if (pixel.has_value())
                {
                    const auto &rgb = *pixel.try_value();
                    if (rgb[0] > rgb[2] + k_lineColorDifference && rgb[1] > rgb[2] + k_lineColorDifference)
                    {
                        ++count;
                    }
                }
            }
        }
        return count;
    };
    // 選択した二体目の線は Mesh の奥にあるが重ねて見え、Game View には出ない
    views.boneDebugObject = 1;
    FramePixels bones;
    CHECK(sample(3, 0.0, bones));
    CHECK(count_bones(a_scene, 14, 36) > 2 && count_bones(a_scene, 34, 36) == 0);
    CHECK(count_bones(a_scene, 14, 18) == 0 && count_bones(a_game, 14, 36) == 0);
    CHECK(sample(4, 0.5, bones));
    CHECK(count_bones(a_scene, 14, 36) == 0 && count_bones(a_scene, 34, 36) > 2);
    CHECK(count_bones(a_game, 34, 36) == 0);
    views.boneDebugObject.reset();
    CHECK(sample(5, 0.5, bones) && count_bones(a_scene, 34, 36) == 0);

    const auto count_world_line = [](const Capture &a_view)
    {
        std::uint32_t count = 0;
        for (std::uint32_t y = 0; y < 32; ++y)
        {
            for (std::uint32_t x = 12; x < 52; ++x)
            {
                const auto pixel = a_view.pixel(x, y);
                if (pixel.has_value())
                {
                    const auto &rgb = *pixel.try_value();
                    if (rgb[1] > rgb[0] + k_lineColorDifference && rgb[1] > rgb[2] + k_lineColorDifference)
                    {
                        ++count;
                    }
                }
            }
        }
        return count;
    };
    CHECK(count_world_line(a_scene) == 0 && count_world_line(a_game) == 0);

    // 一体目は旧時刻の姿勢、同じ Model の二体目は個別の停止位置を両方の View に使う
    a_snapshot.objects[1].animation = cue::AnimationPlaybackFrame{{0, 0.5f, 1.0f, false, false}};
    views.boneDebugObject = 1;
    a_snapshot.lines = {{{-0.5f, 0.8f, 0.4f}, {0.5f, 0.8f, 0.4f}, {0.0f, 1.0f, 0.0f, 1.0f}}};
    CHECK(sample(6, 0.0, bones) && bones[0][0] == initial[0][0] && bones[1][0] == initial[1][0]);
    CHECK(count_bones(a_scene, 14, 36) == 0 && count_bones(a_scene, 34, 36) > 2);
    CHECK(count_world_line(a_scene) >= 6 && count_world_line(a_game) >= 6);
    return true;
}

/// @brief Face 順序、二つの View ごとの Camera、上マーカーと最遠 Depth への合成を確認する
template <typename RecordFrame>
bool verify_skybox(cue::ISceneRenderer &a_renderer, const Capture &a_scene, const Capture &a_game,
                   cue::SceneRenderSnapshot a_snapshot, RecordFrame a_record)
{
    using pixelColor = std::array<unsigned char, 4>;
    constexpr std::array<pixelColor, 6> faceColors{{
        {255, 0, 0, 255}, {0, 255, 255, 255}, {0, 255, 0, 255}, {255, 0, 255, 255},
        {0, 0, 255, 255}, {255, 255, 0, 255}}};
    constexpr pixelColor marker{255, 255, 255, 255};
    auto skybox = std::make_shared<cue::TextureResource>();
    auto &data = skybox->data;
    data.width = data.height = 8;
    data.colorSpace = cue::TextureColorSpace::Linear;
    data.mipCount = 2;
    data.isCube = true;
    for (std::size_t face = 0; face < faceColors.size(); ++face)
    {
        for (std::uint32_t mip = 0; mip < data.mipCount; ++mip)
        {
            const auto size = data.width >> mip;
            for (std::uint32_t y = 0; y < size; ++y)
            {
                const auto color = face == 5 && mip == 0 && y < 3 ? marker : faceColors[face];
                for (std::uint32_t x = 0; x < size; ++x)
                {
                    const auto bytes = std::as_bytes(std::span(color));
                    data.bytes.insert(data.bytes.end(), bytes.begin(), bytes.end());
                }
            }
        }
    }
    const auto originalObjects = std::move(a_snapshot.objects);
    cue::SceneRenderViews views{true, true};
    views.skybox = skybox;
    constexpr auto halfTurn = cue::math::k_pi<float>;
    constexpr auto quarterTurn = halfTurn * 0.5f;
    constexpr std::array<cue::math::float3, 6> axes{{{0, 1, 0}, {0, 1, 0}, {1, 0, 0}, {1, 0, 0},
                                                      {0, 1, 0}, {0, 1, 0}}};
    constexpr std::array angles{-quarterTurn, quarterTurn, quarterTurn, -quarterTurn, halfTurn, 0.0f};
    std::array<cue::RenderCameraData, 6> cameras;
    for (std::size_t face = 0; face < cameras.size(); ++face)
    {
        auto rotation = cue::math::rotation_axis_angle(axes[face], angles[face]);
        CHECK(rotation.has_value());
        cue::math::floatTransform transform;
        transform.rotation = rotation.take_value();
        transform.position = {123.0f, -42.0f, 56.0f};
        auto view = cue::math::view_from_transform(transform);
        CHECK(view.has_value());
        cameras[face].view = view.take_value();
    }
    const auto check_pixel = [](const auto &a_pixel, const pixelColor &a_expected)
    {
        CHECK(a_pixel.has_value());
        for (std::size_t channel = 0; channel < a_expected.size(); ++channel)
        {
            CHECK(std::abs(int{(*a_pixel.try_value())[channel]} - int{a_expected[channel]}) <= 2);
        }
        return true;
    };
    std::uint64_t frame = 0;
    const auto render = [&]()
    {
        const auto published = a_renderer.publish_frame(frame, a_snapshot, views);
        if (!published.has_value())
        {
            std::fprintf(stderr, "Skybox publish: %s\n", published.try_error()->operation.c_str());
        }
        CHECK(published.has_value() && a_record(frame++));
        return true;
    };
    for (std::size_t face = 0; face < faceColors.size(); ++face)
    {
        const auto other = (face + 3) % faceColors.size();
        views.primaryCamera = cameras[face];
        a_snapshot.camera = cameras[other];
        CHECK(render());
        CHECK(check_pixel(a_scene.center(), faceColors[face]));
        CHECK(check_pixel(a_game.center(), faceColors[other]));
    }
    views.primaryCamera = a_snapshot.camera = cameras[5];
    CHECK(render());
    CHECK(check_pixel(a_scene.pixel(a_scene.width / 2, a_scene.height / 8), marker));
    CHECK(check_pixel(a_scene.pixel(a_scene.width / 2, a_scene.height * 7 / 8), faceColors[5]));

    // 異なる Face のちょうど中間を向き、継ぎ目の両側に正しい色が現れることを確認する
    cue::math::floatTransform diagonal;
    auto rotation = cue::math::rotation_axis_angle(cue::math::float3{0, 1, 0}, -quarterTurn * 0.5f);
    CHECK(rotation.has_value());
    diagonal.rotation = rotation.take_value();
    auto diagonalView = cue::math::view_from_transform(diagonal);
    CHECK(diagonalView.has_value());
    views.primaryCamera->view = diagonalView.take_value();
    CHECK(render());
    CHECK(check_pixel(a_scene.pixel(a_scene.width / 4, a_scene.height / 2), faceColors[5]));
    CHECK(check_pixel(a_scene.pixel(a_scene.width * 3 / 4, a_scene.height / 2), faceColors[0]));

    // Cube に重なる画素は Skybox で上書きせず、隅の背景だけを更新する
    cue::math::floatTransform foreground;
    foreground.position.z = 3.0f;
    auto foregroundView = cue::math::view_from_transform(foreground);
    CHECK(foregroundView.has_value());
    a_snapshot.camera->view = foregroundView.take_value();
    views.primaryCamera = a_snapshot.camera;
    a_snapshot.objects = originalObjects;
    views.skybox.reset();
    CHECK(render());
    const auto opaque = a_game.center();
    CHECK(opaque.has_value());
    views.skybox = skybox;
    views.skyboxRotationRadians = quarterTurn;
    views.skyboxIntensity = 0.5f;
    CHECK(render());
    CHECK(check_pixel(a_game.center(), *opaque.try_value()));
    CHECK(check_pixel(a_game.pixel(1, a_game.height / 2), {188, 0, 0, 255}));

    // sRGB の元画像は SRV で線形に読み、最終出力で元の中間色に戻す
    auto midtone = std::make_shared<cue::TextureResource>(*skybox);
    midtone->data.colorSpace = cue::TextureColorSpace::Srgb;
    for (std::size_t index = 0; index < midtone->data.bytes.size(); index += 4)
    {
        midtone->data.bytes[index] = std::byte{128};
        midtone->data.bytes[index + 1] = std::byte{128};
        midtone->data.bytes[index + 2] = std::byte{128};
    }
    views.skybox = std::move(midtone);
    views.skyboxIntensity = 1.0f;
    CHECK(render());
    CHECK(check_pixel(a_game.pixel(1, a_game.height / 2), {128, 128, 128, 255}));

    // 同じ白い面に、+Z 側の赤と -Z 側の青の拡散照度を回転で入れ替える
    CHECK(a_snapshot.objects.size() == 1);
    a_snapshot.objects[0].baseColorOverride = std::array{1.0f, 1.0f, 1.0f, 1.0f};
    a_snapshot.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.08f};
    views.skyboxRotationRadians = 0.0f;
    CHECK(render());
    CHECK(check_pixel(a_scene.center(), {80, 80, 80, 255}));
    CHECK(check_pixel(a_game.center(), {80, 80, 80, 255}));

    auto &sh = views.diffuseIbl.emplace();
    sh[0] = {0.25f, 0.0625f, 0.25f};
    sh[2] = {0.20f, 0.0f, -0.20f};
    CHECK(render());
    CHECK(check_pixel(a_scene.center(), {179, 71, 63, 255}));
    CHECK(check_pixel(a_game.center(), {179, 71, 63, 255}));
    views.skyboxRotationRadians = halfTurn;
    views.diffuseIblIntensity = 0.5f;
    CHECK(render());
    CHECK(check_pixel(a_scene.center(), {44, 49, 130, 255}));
    CHECK(check_pixel(a_game.center(), {44, 49, 130, 255}));
    views.diffuseIbl.reset();
    CHECK(render());
    CHECK(check_pixel(a_scene.center(), {80, 80, 80, 255}));
    CHECK(check_pixel(a_game.center(), {80, 80, 80, 255}));
    return true;
}

enum class RendererTest
{
    Full,
    SpotLights,
    PointShadows,
    DiffuseModels,
    AlphaMask,
    Particles,
    GpuOcclusionCells,
    Vignette,
    SkeletalAnimation,
    Skybox,
};

/// @brief MeshPool の Cube を ExecuteIndirect で描き、位置・空 Frame・Depth・Resize の実画素を確認する
bool verify_scene_renderer(const cue::Path *a_projectFile, RendererTest a_test = RendererTest::Full,
                           cue::dx12::AdapterSelection a_adapter = cue::dx12::AdapterSelection::Warp)
{
    const bool isLightTest = a_test != RendererTest::Full;
    auto systemResult = cue::create_windows_window_system();
    CHECK(systemResult.has_value());
    auto system = systemResult.take_value();
    auto windowResult = system->create_window({"CueEngine Scene Renderer Test", {64, 64}});
    CHECK(windowResult.has_value());
    auto window = windowResult.take_value();
    CHECK(window->show().has_value());
    auto handle = cue::borrow_windows_window_handle(*window);
    auto backendResult = cue::dx12::DX12Backend::create(a_adapter);
    CHECK(handle.has_value() && backendResult.has_value());
    auto backend = backendResult.take_value();
    auto *device = dynamic_cast<cue::dx12::DX12RenderDevice *>(backend->get_render_device());
    CHECK(device);
    if (isLightTest || a_adapter == cue::dx12::AdapterSelection::HardwarePreferred)
    {
        auto info = device->query_info();
        CHECK(info.has_value());
        std::printf("Renderer test adapter: %s\n", info.try_value()->adapterName.c_str());
        // Hardware の確認では WARP への Fallback を成功として扱わない
        if (a_adapter == cue::dx12::AdapterSelection::HardwarePreferred)
        {
            CHECK(!device->is_warp());
        }
    }
    CHECK(backend->create_swap_chain(*handle.try_value(), {64, 64, 2, DXGI_FORMAT_R8G8B8A8_UNORM, false, false, false})
              .has_value());
    auto cube = cue::create_cube_mesh();
    auto *meshPool = dynamic_cast<cue::dx12::DX12MeshPool *>(backend->get_mesh_pool());
    CHECK(cube.has_value() && meshPool);
    auto rendererResult = cue::create_scene_renderer(*backend, cube.try_value(), cue::k_textureDataByteLimit);
    CHECK(rendererResult.has_value());
    auto renderer = rendererResult.take_value();
    Capture capture;
    capture.device = device->device();
    Capture secondary;
    secondary.device = device->device();
    Capture effectPreview;
    effectPreview.device = device->device();
    const auto createGraph = [&]
    {
        cue::dx12::DX12MainFrameGraphConfig config;
        config.clearColor = {0.02f, 0.03f, 0.04f, 1.0f};
        if (a_test == RendererTest::Vignette)
        {
            config.clearColor = {0.4f, 0.5f, 0.6f, 1.0f};
        }
        config.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle) -> cue::Result<void>
        {
            // ライトの個別検証では Classic / Forward の二つの View だけを使用する
            auto added = renderer->add_passes(a_graph, {.hasSecondaryView = isLightTest,
                .enablePrimaryDebug = a_test == RendererTest::SkeletalAnimation || a_test == RendererTest::SpotLights,
                .enableEffectPreview = a_test == RendererTest::Particles});
            if (!added.has_value())
            {
                return cue::Result<void>::failure(*added.try_error());
            }
            auto copied = a_graph.add_pass(std::make_unique<CapturePass>(capture));
            if (copied.has_value() && isLightTest)
            {
                copied = a_graph.add_pass(std::make_unique<CapturePass>(secondary, true));
            }
            if (copied.has_value() && a_test == RendererTest::Particles)
            {
                copied = a_graph.add_pass(std::make_unique<EffectPreviewCapturePass>(effectPreview));
            }
            return copied.has_value() ? cue::Result<void>::success()
                                      : cue::Result<void>::failure(*copied.try_error());
        };
        return cue::dx12::DX12MainFrameGraph::create(*backend->get_resource_context(),
                                                     *backend->get_swap_chain(), std::move(config));
    };
    auto graphResult = createGraph();
    CHECK(graphResult.has_value());
    auto graph = graphResult.take_value();
    auto record = [&](std::uint64_t a_frame) -> bool
    {
        auto result = renderer->render_frame(
            a_frame,
            [&]() -> cue::Result<void>
            {
                auto executed =
                    graph->execute(static_cast<std::uint32_t>(a_frame % 2), *backend->get_execution_context());
                if (!executed.has_value())
                    return cue::Result<void>::failure(*executed.try_error());
                return *executed.try_value() ? cue::Result<void>::success()
                                             : cue::Result<void>::failure(
                                                   {cue::ErrorCategory::InvalidState, "SceneTest.execute_cancelled"});
            });
        if (!result.has_value())
            std::fprintf(stderr, "Scene render error: %s\n", result.try_error()->operation.c_str());
        CHECK(result.has_value());
        auto completion = graph->submitted_completion();
        CHECK(completion && completion->wait().has_value());
        return true;
    };
    auto draw = [&](std::uint64_t a_frame, cue::SceneRenderSnapshot a_snapshot) -> bool
    {
        CHECK(renderer->publish_frame(a_frame, std::move(a_snapshot)).has_value());
        return record(a_frame);
    };
    cue::math::floatTransform cameraTransform;
    cameraTransform.position.z = 3;
    auto view = cue::math::view_from_transform(cameraTransform);
    CHECK(view.has_value());
    cue::SceneRenderSnapshot base;
    base.camera = cue::RenderCameraData{view.take_value()};
    base.objects.push_back({cue::math::float4x4::identity(), std::string(cue::k_cubeMeshId)});
    if (isLightTest)
    {
        if (a_test == RendererTest::SpotLights)
        {
            CHECK(verify_forward_spot_lights(*renderer, capture, secondary, std::move(base), cameraTransform, record));
        }
        else if (a_test == RendererTest::PointShadows)
        {
            CHECK(verify_forward_point_shadows(*renderer, capture, secondary, std::move(base), cameraTransform, record));
        }
        else if (a_test == RendererTest::AlphaMask)
        {
            CHECK(verify_forward_alpha_mask(*renderer, capture, secondary, std::move(base), record));
        }
        else if (a_test == RendererTest::Particles)
        {
            CHECK(verify_forward_particles(*renderer, capture, secondary, effectPreview, std::move(base), record));
        }
        else if (a_test == RendererTest::GpuOcclusionCells)
        {
            CHECK(verify_gpu_occlusion_cells(*renderer, capture, secondary, std::move(base), record));
        }
        else if (a_test == RendererTest::Vignette)
        {
            CHECK(verify_vignette(*renderer, capture, secondary, std::move(base), record));
        }
        else if (a_test == RendererTest::SkeletalAnimation)
        {
            CHECK(verify_skeletal_animation(*renderer, capture, secondary, std::move(base), record));
        }
        else if (a_test == RendererTest::Skybox)
        {
            CHECK(verify_skybox(*renderer, capture, secondary, std::move(base), record));
        }
        else
        {
            CHECK(verify_forward_diffuse_models(*renderer, capture, secondary, std::move(base), record));
        }
        CHECK(verify_debug_messages(*device->device()));
        CHECK(graph->shutdown().has_value());
        graph.reset();
        capture = {};
        secondary = {};
        effectPreview = {};
        CHECK(renderer->shutdown().has_value());
        renderer.reset();
        return backend->shutdown().has_value();
    }
    CHECK(draw(0, base));
    auto blue = capture.center();
    CHECK(blue.has_value() && (*blue.try_value())[2] > 180 && (*blue.try_value())[0] < 80);
    auto projection = cue::math::perspective_rh_zo(base.camera->verticalFovRadians, 1.0f, base.camera->nearClip,
                                                   base.camera->farClip);
    CHECK(projection.has_value());
    auto expectedFrontDepth = cue::math::transform_point(cue::math::float3{0, 0, -2.5f}, *projection.try_value());
    auto frontDepth = capture.center_depth();
    CHECK(expectedFrontDepth.has_value() && frontDepth.has_value() &&
          cue::math::nearly_equal(*frontDepth.try_value(), expectedFrontDepth.try_value()->z, 0.0001f, 0.0001f));
    auto moved = base;
    moved.objects[0].world = cue::math::translation_matrix(cue::math::float3{10, 0, 0});
    CHECK(draw(1, std::move(moved)));
    auto background = capture.center();
    CHECK(background.has_value() && (*background.try_value())[0] < 15 && (*background.try_value())[1] < 15 &&
          (*background.try_value())[2] < 15);
    CHECK(draw(2, {}));
    auto empty = capture.center();
    CHECK(empty.has_value() && *empty.try_value() == *background.try_value());

    // 近い赤面を先、遠い青面を後に提出し、描画順ではなく Depth が勝つことを確認する
    auto rotation = cue::math::rotation_axis_angle(cue::math::float3{0, 1, 0}, cue::math::k_pi<float> / 2);
    CHECK(rotation.has_value());
    auto nearRotation = cue::math::rotation_matrix(*rotation.try_value());
    CHECK(nearRotation.has_value());
    auto overlap = base;
    overlap.objects[0].world = *nearRotation.try_value() * cue::math::translation_matrix(cue::math::float3{0, 0, 0.5f});
    overlap.objects.push_back(
        {cue::math::translation_matrix(cue::math::float3{0, 0, -1}), std::string(cue::k_cubeMeshId)});
    CHECK(draw(3, std::move(overlap)));
    auto red = capture.center();
    CHECK(red.has_value() && (*red.try_value())[0] > 180 && (*red.try_value())[2] < 80);

    // 先頭を画面外へ置き、後続の Instance が自身の Transform を参照することを確認する
    auto secondVisible = base;
    secondVisible.objects[0].world = cue::math::translation_matrix(cue::math::float3{10, 0, 0});
    secondVisible.objects.push_back(base.objects[0]);
    CHECK(draw(4, std::move(secondVisible)));
    auto secondBlue = capture.center();
    CHECK(secondBlue.has_value() && (*secondBlue.try_value())[2] > 180);

    // 同じ Mesh・Material・深度区分を使う 2 個の Instance が、別々の Transform で描画されることを確認する
    auto batched = base;
    batched.objects[0].world = cue::math::translation_matrix(cue::math::float3{-1, 0, 0});
    batched.objects.push_back(
        {cue::math::translation_matrix(cue::math::float3{1, 0, 0}), std::string(cue::k_cubeMeshId)});
    capture.readsCommandCount = true;
    CHECK(draw(5, std::move(batched)));
    capture.readsCommandCount = false;
    const auto commandCount = capture.command_count();
    CHECK(commandCount.has_value() && *commandCount.try_value() == 1);
    const auto leftInstance = capture.pixel(12, 32);
    const auto rightInstance = capture.pixel(52, 32);
    const auto betweenInstances = capture.center();
    CHECK(leftInstance.has_value() && (*leftInstance.try_value())[2] > 180 && (*leftInstance.try_value())[0] < 80);
    CHECK(rightInstance.has_value() && (*rightInstance.try_value())[2] > 180 && (*rightInstance.try_value())[0] < 80);
    CHECK(betweenInstances.has_value() && *betweenInstances.try_value() == *background.try_value());

    // 同じ GPU 枠を空 Frame に再利用し、以前の間接引数が実行されないことを確認する
    CHECK(draw(6, base));
    CHECK(draw(7, {}));
    const auto emptyLeft = capture.pixel(12, 32);
    const auto emptyRight = capture.pixel(52, 32);
    CHECK(emptyLeft.has_value() && emptyRight.has_value() && *emptyLeft.try_value() == *background.try_value() &&
          *emptyRight.try_value() == *background.try_value());

    // オブジェクトの Material が異なると、同じ Mesh / Page でも別コマンドになる
    const std::array colorMaterials = {cue::SceneMaterialDesc{"material-red", {1, 0, 0, 1}},
                                       cue::SceneMaterialDesc{"material-green", {0, 1, 0, 1}}};
    CHECK(renderer->set_materials(colorMaterials).has_value());
    auto differentMaterials = base;
    differentMaterials.objects[0].materialId = colorMaterials[0].assetId;
    differentMaterials.objects[0].world = cue::math::translation_matrix(cue::math::float3{-1, 0, 0});
    differentMaterials.objects.push_back({cue::math::translation_matrix(cue::math::float3{1, 0, 0}),
                                          std::string(cue::k_cubeMeshId), colorMaterials[1].assetId});
    capture.readsCommandCount = true;
    CHECK(draw(8, std::move(differentMaterials)));
    capture.readsCommandCount = false;
    const auto separateCount = capture.command_count();
    const auto redMaterial = capture.pixel(12, 32);
    const auto greenMaterial = capture.pixel(52, 32);
    CHECK(separateCount.has_value() && *separateCount.try_value() == 2 && redMaterial.has_value() &&
          (*redMaterial.try_value())[0] > 250 && (*redMaterial.try_value())[1] == 0 && greenMaterial.has_value() &&
          (*greenMaterial.try_value())[0] == 0 && (*greenMaterial.try_value())[1] > 250);

    // 異なる四隅と中間の sRGB 値を使い、向きと SRV の色空間を実画素で確認する
    const std::array<unsigned char, 16> image{192, 0, 0, 255, 0, 128, 0, 255, 0, 0, 64, 255, 255, 255, 0, 255};
    auto texture = std::make_shared<cue::TextureResource>();
    texture->data.width = 2;
    texture->data.height = 2;
    texture->assetId = "d5a0fc88-713e-4b73-9198-9576c83565c7";
    const auto bytes = std::as_bytes(std::span{image});
    texture->data.bytes.assign(bytes.begin(), bytes.end());
    const std::array texturedMaterials = {cue::SceneMaterialDesc{"material-uv", {1, 1, 1, 1}, texture},
                                          cue::SceneMaterialDesc{"material-shared", {1, 1, 1, 1}, texture}};
    auto before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->set_materials(texturedMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 1, 1));
    auto reloaded = texturedMaterials;
    reloaded[0].texture = std::make_shared<const cue::TextureResource>(*texture);
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->set_materials(reloaded).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    auto textured = base;
    textured.objects[0].materialId = texturedMaterials[0].assetId;
    CHECK(renderer->publish_frame(9, textured).has_value());
    // 色更新は Buffer だけを転送し、公開済み Frame は旧い色を維持する
    reloaded[0].baseColor[0] = 0;
    CHECK(renderer->set_materials(reloaded).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 1));
    CHECK(renderer->publish_frame(10, textured).has_value());

    // UUID が同じ画像の差替えは一枚だけ転送し、旧い画像も既存 Frame から読み取れる
    auto replacement = std::make_shared<cue::TextureResource>(*texture);
    std::ranges::fill(replacement->data.bytes, std::byte{255});
    reloaded[0].texture = replacement;
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    // 同じ UUID に二種類の画素を登録する入力は、Copy を提出する前に拒否する
    CHECK(!renderer->set_materials(reloaded).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    reloaded[1].texture = replacement;
    CHECK(renderer->set_materials(reloaded).has_value());
    CHECK(check_transfer_delta(*renderer, before, 1, 0));
    CHECK(renderer->publish_frame(11, textured).has_value());

    // Project 切替後も公開済み Frame の旧 Material と Descriptor を維持する
    CHECK(renderer->set_materials({}).has_value());
    CHECK(!renderer->publish_frame(12, textured).has_value());
    CHECK(record(9));
    const auto matches = [&](std::uint32_t a_x, std::uint32_t a_y, std::size_t a_expected)
    {
        const auto pixel = capture.pixel(a_x, a_y);
        if (!pixel.has_value())
            return false;
        for (std::size_t index = 0; index < 4; ++index)
        {
            if (std::abs(int((*pixel.try_value())[index]) - image[a_expected * 4 + index]) > 2)
                return false;
        }
        return true;
    };
    CHECK(matches(24, 24, 0) && matches(40, 24, 1) && matches(24, 40, 2) && matches(40, 40, 3));
    CHECK(record(10));
    const auto tinted = capture.pixel(24, 24);
    CHECK(tinted.has_value() && (*tinted.try_value() == std::array<unsigned char, 4>{0, 0, 0, 255}));
    CHECK(record(11));
    const auto replaced = capture.pixel(24, 24);
    CHECK(replaced.has_value() && (*replaced.try_value() == std::array<unsigned char, 4>{0, 255, 255, 255}));

    // 登録済みの別画像への切替も Material の Index だけを転送する
    auto alternative = std::make_shared<cue::TextureResource>(*texture);
    alternative->assetId = "0b2d7707-99c6-4913-a571-56219bbac166";
    const std::array switchable = {reloaded[0], reloaded[1],
                                    cue::SceneMaterialDesc{"material-other", {1, 1, 1, 1}, alternative}};
    CHECK(renderer->set_materials(switchable).has_value());
    auto switched = switchable;
    switched[0].texture = alternative;
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->set_materials(switched).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 1));

    // 製品と同じ DDS Decoder から BC1/sRGB の全 Mip を転送する
    auto dds = make_bc1_dds();
    auto allocator = cue::MemoryAllocator::create();
    CHECK(allocator.has_value());
    auto buffer = (*allocator.try_value())->allocate(dds.size());
    CHECK(buffer.has_value());
    std::ranges::copy(dds, buffer.try_value()->bytes().begin());
    auto decoded = cue::decode_texture_dds(buffer.take_value());
    CHECK(decoded.has_value() && decoded.try_value()->format == cue::TextureFormat::Bc1 &&
          decoded.try_value()->colorSpace == cue::TextureColorSpace::Srgb && decoded.try_value()->mipCount == 9 &&
          decoded.try_value()->bytes.empty() && decoded.try_value()->ddsBytes &&
          std::ranges::equal(decoded.try_value()->mip_bytes(), std::span(dds).subspan(cue::k_ddsHeaderSize)));
    CHECK(cue::decode_texture_dds(dds).has_value());
    CHECK(!cue::decode_texture_dds(std::span{dds}.first(dds.size() - 1)).has_value());
    write_dds_u32(dds, 28, 10);
    CHECK(!cue::decode_texture_dds(dds).has_value());

    auto mipped = std::make_shared<const cue::TextureResource>(
        cue::TextureResource{decoded.take_value(), "a28f62cf-1729-4962-a9a3-820d15a1acac"});
    const std::array bcMaterials = {cue::SceneMaterialDesc{"material-bc-mips", {1, 1, 1, 1}, mipped}};
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->set_materials(bcMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 1, 1));
    auto mippedFrame = base;
    mippedFrame.objects[0].materialId = bcMaterials[0].assetId;
    CHECK(renderer->publish_frame(12, mippedFrame).has_value());
    auto invalidTexture = std::make_shared<cue::TextureResource>(*mipped);
    --invalidTexture->data.mipCount;
    const std::array invalidBcMaterials = {
        cue::SceneMaterialDesc{bcMaterials[0].assetId, bcMaterials[0].baseColor, invalidTexture}};
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(!renderer->set_materials(invalidBcMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    CHECK(renderer->set_materials({}).has_value());
    CHECK(record(12));
    const auto sampledMip = capture.center();
    CHECK(sampledMip.has_value() && (*sampledMip.try_value() == std::array<unsigned char, 4>{0, 255, 0, 255}));

    CHECK(graph->resize(*backend->get_resource_context(), 96, 48).has_value());
    CHECK(capture.width == 96 && capture.height == 48 && draw(13, base));
    auto resized = capture.center();
    CHECK(resized.has_value() && (*resized.try_value())[2] > 180 && (*resized.try_value())[0] < 80);
    auto outside = capture.pixel(60, 24);
    CHECK(outside.has_value() && (*outside.try_value())[0] < 15 && (*outside.try_value())[1] < 15 &&
          (*outside.try_value())[2] < 15);

    // Project UUID の Mesh を組み込みの描画経路で使う。失敗時に Mesh と Material を片方だけ交換しない
    auto geometry = cue::create_cube_mesh();
    CHECK(geometry.has_value());
    const std::array models = {cue::SceneMeshDesc{"d7fc8f3b-e293-4fc6-8659-84b1fa05efe7",
                                                std::make_shared<const cue::MeshData>(geometry.take_value())}};
    CHECK(renderer->set_assets(models, colorMaterials).has_value());
    const std::array invalidMaterials = {cue::SceneMaterialDesc{}};
    CHECK(!renderer->set_assets({}, invalidMaterials).has_value());
    auto imported = base;
    imported.objects[0].meshId = models[0].assetId;
    imported.objects[0].materialId = colorMaterials[0].assetId;
    CHECK(renderer->publish_frame(14, imported).has_value());
    const auto reclaimedBefore = meshPool->reclaimed_range_count();
    // 未記録 Frame は旧 Mesh を借用でき、新しい Frame は退役した ID を拒否する
    CHECK(renderer->set_assets({}, {}).has_value());
    CHECK(!renderer->publish_frame(15, imported).has_value());
    CHECK(record(14));
    CHECK(meshPool->reclaimed_range_count() == reclaimedBefore);
    const auto importedPixel = capture.center();
    CHECK(importedPixel.has_value() && (*importedPixel.try_value())[0] > 250 && (*importedPixel.try_value())[1] == 0);
    CHECK(draw(15, base));

    // Copy Queue を明示的に止め、完了前に Texture が描画側へ公開されないことを確認する
    struct CopyGate final
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;

        ~CopyGate()
        {
            // 検証の失敗時も Backend の終了待機へ進む前に Queue を解放する
            if (fence)
                fence->Signal(1);
        }
    } gate;
    CHECK(SUCCEEDED(device->device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))));
    {
        auto acquired = backend->get_queue_pool()->acquire(cue::QueueType::Copy);
        CHECK(acquired.has_value());
        auto &queue = static_cast<cue::dx12::DX12GpuCommandQueue &>(**acquired.try_value());
        CHECK(SUCCEEDED(queue.command_queue()->Wait(gate.fence.Get(), 1)));
    }
    const auto waitForTextureCopy = [&]() -> bool
    {
        // SwapChain が Graphics Queue を保持している間も、転送に使った Copy Queue の Fence は待てる
        auto acquired = backend->get_queue_pool()->acquire(cue::QueueType::Copy);
        CHECK(acquired.has_value());
        auto &queue = static_cast<cue::dx12::DX12GpuCommandQueue &>(**acquired.try_value());
        const auto completed = queue.wait_for_fence_for(queue.latest_fence_value(), std::chrono::seconds(5));
        return completed.has_value() && *completed.try_value();
    };

    std::weak_ptr<const cue::TextureResource> streamedLifetime;
    auto streamedFrame = base;
    {
        auto streamed = std::make_shared<cue::TextureResource>(*mipped);
        streamed->assetId = "03d64690-09dc-493c-a73a-f3640939b247";
        streamedLifetime = streamed;
        const std::array streamedMaterials = {cue::SceneMaterialDesc{"material-streamed", {1, 1, 1, 1}, streamed}};
        streamedFrame.objects[0].materialId = streamedMaterials[0].assetId;
        CHECK(renderer->begin_material_update(streamedMaterials).has_value());
    }
    CHECK(!streamedLifetime.expired());
    CHECK(!renderer->begin_material_update({}).has_value());
    CHECK(!renderer->set_materials({}).has_value());
    const auto pendingTexture = renderer->poll_material_update();
    CHECK(pendingTexture.has_value() && !*pendingTexture.try_value());
    CHECK(!renderer->publish_frame(16, streamedFrame).has_value());
    CHECK(renderer->publish_frame(16, base).has_value());

    CHECK(SUCCEEDED(gate.fence->Signal(1)));
    CHECK(waitForTextureCopy());
    gate.fence.Reset();
    const auto readyTexture = renderer->poll_material_update();
    CHECK(readyTexture.has_value() && *readyTexture.try_value());
    CHECK(record(16));
    CHECK(meshPool->reclaimed_range_count() == reclaimedBefore + 1);
    CHECK(renderer->publish_frame(17, streamedFrame).has_value());

    // 他の Material が残る製品 Scene の更新でも、未参照 Texture を新しい世代から外す
    CHECK(renderer->set_assets({}, colorMaterials).has_value());
    CHECK(renderer->texture_usage().residentCount == 0);
    // 先に公開した Frame は旧世代の実画素を参照できる
    CHECK(!renderer->publish_frame(18, streamedFrame).has_value());
    CHECK(!streamedLifetime.expired() && record(17));
    const auto streamedPixel = capture.center();
    CHECK(streamedPixel.has_value() && (*streamedPixel.try_value() == std::array<unsigned char, 4>{0, 255, 0, 255}));
    CHECK(!streamedLifetime.expired());
    CHECK(draw(18, base) && draw(19, base));
    CHECK(streamedLifetime.expired());

    if (a_projectFile)
        CHECK(verify_project_texture_refresh(*renderer, *a_projectFile));
    CHECK(verify_debug_messages(*device->device()));
    CHECK(graph->shutdown().has_value());
    graph.reset();

    // 1 Frame の Cube を二つの Camera から描き、別々の Color / Depth と間接引数を使うことを確認する
    cue::dx12::DX12MainFrameGraphConfig dualConfig;
    dualConfig.clearColor = {0.02f, 0.03f, 0.04f, 1.0f};
    dualConfig.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
    {
        auto added = renderer->add_passes(a_graph, {true, false, true, true, renderer->supports_modern()});
        if (!added.has_value())
        {
            return added;
        }
        added = a_graph.add_pass(std::make_unique<CapturePass>(capture, false, true));
        if (!added.has_value())
        {
            return added;
        }
        return a_graph.add_pass(std::make_unique<CapturePass>(secondary, true, true));
    };
    auto dual = cue::dx12::DX12MainFrameGraph::create(*backend->get_resource_context(), *backend->get_swap_chain(),
                                                     std::move(dualConfig));
    CHECK(dual.has_value());
    graph = dual.take_value();
    cue::math::floatTransform sideCamera;
    sideCamera.position.x = 3;
    sideCamera.rotation = *rotation.try_value();
    auto side = cue::math::view_from_transform(sideCamera);
    CHECK(side.has_value());
    const cue::RenderCameraData sideView{side.take_value()};
    CHECK(renderer->publish_frame(20, base, {true, true, sideView}).has_value() && record(20));
    const auto scenePixel = capture.center();
    const auto gamePixel = secondary.center();
    CHECK(scenePixel.has_value() && (*scenePixel.try_value())[0] > 180 && (*scenePixel.try_value())[2] < 80);
    CHECK(gamePixel.has_value() && (*gamePixel.try_value())[2] > 180 && (*gamePixel.try_value())[0] < 80);

    // 非表示 Camera の投影値が不正でも、表示中の描画や Graph 枠を汚染しない
    auto hiddenCamera = sideView;
    hiddenCamera.nearClip = 0.0f;
    capture.shouldCapture = false;
    CHECK(renderer->publish_frame(21, base, {false, true, hiddenCamera}).has_value() && record(21));
    const auto gameOnlyPixel = secondary.center();
    CHECK(gameOnlyPixel.has_value() && *gameOnlyPixel.try_value() == *gamePixel.try_value());
    auto sceneOnly = base;
    sceneOnly.camera = hiddenCamera;
    secondary.shouldCapture = false;
    capture.shouldCapture = true;
    CHECK(renderer->publish_frame(22, sceneOnly, {true, false, sideView}).has_value() && record(22));
    const auto sceneOnlyPixel = capture.center();
    CHECK(sceneOnlyPixel.has_value() && *sceneOnlyPixel.try_value() == *scenePixel.try_value());
    capture.shouldCapture = false;
    CHECK(renderer->publish_frame(23, sceneOnly, {false, false, hiddenCamera}).has_value() && record(23));

    capture.shouldCapture = true;
    secondary.shouldCapture = true;
    CHECK(graph->resize(*backend->get_resource_context(), 80, 72).has_value());
    CHECK(renderer->publish_frame(24, base, {true, true, sideView}).has_value() && record(24));
    const auto resizedScene = capture.center();
    const auto resizedGame = secondary.center();
    CHECK(resizedScene.has_value() && *resizedScene.try_value() == *scenePixel.try_value());
    CHECK(resizedGame.has_value() && *resizedGame.try_value() == *gamePixel.try_value());

    // 選択輪郭と線が主 View にだけ現れ、Mesh の手前以外の線や Depth を変えないことを実画素で検証する
    const auto matchesMesh = [](unsigned char a_r, unsigned char a_g, unsigned char a_b)
    { return a_r > 180 && a_g < 80 && a_b < 80; };
    const auto solidPixels = capture.count_pixels(matchesMesh);
    const auto solidDepth = capture.center_depth();
    cue::SceneRenderViews debugViews{true, true, sideView};
    debugViews.outlinedObject = 0;
    debugViews.debugLines = {{{0.0f, -1.0f, -1.0f}, {0.0f, -0.75f, 1.0f}, {0.05f, 1.0f, 0.1f, 1.0f}},
                             {{-1.0f, 0.0f, -0.15f}, {-1.0f, 0.0f, 0.15f}, {1.0f, 0.0f, 1.0f, 1.0f}}};
    CHECK(renderer->publish_frame(25, base, debugViews).has_value() && record(25));
    // 斜線の縁では、背景色と完全に覆われた緑の間になる。他の描画色は緑が優勢にならない
    const auto linePixels = capture.count_pixels([](unsigned char a_r, unsigned char a_g, unsigned char a_b)
    { return a_r < 20 && a_g > 24 && a_g < 248 && a_g > a_b + 12; });
    const auto hiddenPixels = capture.count_pixels([](unsigned char a_r, unsigned char a_g, unsigned char a_b)
    { return a_r > a_g + 18 && a_b > a_g + 18; });
    const auto outlinePixels = capture.count_pixels([](unsigned char a_r, unsigned char a_g, unsigned char a_b)
    { return a_r > 248 && a_g > 160 && a_g < 172 && a_b > 24 && a_b < 37; });
    const auto debugGamePixel = secondary.center();
    const auto debugDepth = capture.center_depth();
    CHECK(linePixels.has_value() && *linePixels.try_value() > 0);
    CHECK(hiddenPixels.has_value() && *hiddenPixels.try_value() == 0);
    CHECK(outlinePixels.has_value() && *outlinePixels.try_value() > 0);
    CHECK(debugGamePixel.has_value() && *debugGamePixel.try_value() == *gamePixel.try_value());
    CHECK(solidDepth.has_value() && debugDepth.has_value() && *solidDepth.try_value() == *debugDepth.try_value());

    debugViews.outlinedObject.reset();
    debugViews.debugLines.clear();
    debugViews.isWireframe = true;
    CHECK(renderer->publish_frame(26, base, std::move(debugViews)).has_value() && record(26));
    const auto wireframePixels = capture.count_pixels(matchesMesh);
    const auto wireframeGame = secondary.center();
    CHECK(solidPixels.has_value() && wireframePixels.has_value() && *wireframePixels.try_value() > 0 &&
          *wireframePixels.try_value() < *solidPixels.try_value() / 2);
    CHECK(wireframeGame.has_value() && *wireframeGame.try_value() == *gamePixel.try_value());

    // 個別の色変更は GPU Material の転送を伴わず、元の Texture を掛け合わせる
    CHECK(renderer->set_materials(bcMaterials).has_value());
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    auto colorOverride = mippedFrame;
    colorOverride.objects[0].baseColorOverride = std::array{1.0f, -1.0f, 0.0f, 1.0f};
    CHECK(!renderer->publish_frame(27, colorOverride).has_value());
    colorOverride.objects[0].baseColorOverride = std::array{1.0f, 0.25f, 0.0f, 1.0f};
    secondary.shouldCapture = false;
    CHECK(draw(27, colorOverride));
    const auto overridePixel = capture.center();
    CHECK(overridePixel.has_value() && (*overridePixel.try_value())[0] == 0 &&
          (*overridePixel.try_value())[1] >= 136 && (*overridePixel.try_value())[1] <= 138 &&
          (*overridePixel.try_value())[2] == 0);
    CHECK(check_transfer_delta(*renderer, before, 0, 0));

    // 明示選択した Camera がない Frame も公開でき、描画結果には背景だけが残る
    colorOverride.camera.reset();
    CHECK(draw(28, colorOverride));
    const auto noCameraCenter = capture.center();
    const auto noCameraEdge = capture.pixel(0, 0);
    CHECK(noCameraCenter.has_value() && noCameraEdge.has_value() &&
          *noCameraCenter.try_value() == *noCameraEdge.try_value());

    // Game UI を表示する Frame と表示をやめた Frame を交互の GPU 枠で検証する
    secondary.shouldCapture = true;
    auto hud = base;
    hud.gameUi.push_back({cue::GameUiKind::Bar, {0.25f, 0.25f, 0.5f, 0.5f}, {}, 1.0f});
    const auto hasBar = [](const std::array<unsigned char, 4> &a_pixel)
    {
        return a_pixel[1] > a_pixel[2] && a_pixel[2] > a_pixel[0] + 48;
    };
    CHECK(renderer->publish_frame(29, hud, {true, true, sideView}).has_value() && record(29));
    const auto sceneWithoutHud = capture.center();
    const auto gameWithHud = secondary.center();
    CHECK(sceneWithoutHud.has_value() && !hasBar(*sceneWithoutHud.try_value()));
    CHECK(gameWithHud.has_value() && hasBar(*gameWithHud.try_value()));
    capture.shouldCapture = false;
    CHECK(renderer->publish_frame(30, hud, {false, true, sideView}).has_value() && record(30));
    const auto otherFrameHud = secondary.center();
    CHECK(otherFrameHud.has_value() && *otherFrameHud.try_value() == *gameWithHud.try_value());
    CHECK(renderer->publish_frame(31, base, {false, true, sideView}).has_value() && record(31));
    const auto gameWithoutHud = secondary.center();
    CHECK(gameWithoutHud.has_value() && !hasBar(*gameWithoutHud.try_value()));

    // 両 View の同じライトを実画素で確認する。範囲外では環境光のみ、枠の再利用で以前の灯りを消す
    capture.shouldCapture = true;
    auto lit = base;
    lit.objects[0].baseColorOverride = std::array{1.0f, 1.0f, 1.0f, 1.0f};
    lit.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.125f};
    CHECK(renderer->publish_frame(32, lit, {true, true, sideView}).has_value() && record(32));
    const auto ambientPrimary = capture.center();
    const auto ambientSecondary = secondary.center();
    CHECK(ambientPrimary.has_value() && ambientSecondary.has_value() &&
          *ambientPrimary.try_value() == *ambientSecondary.try_value() &&
          (*ambientPrimary.try_value())[0] >= 98 && (*ambientPrimary.try_value())[0] <= 100);
    lit.pointLights.push_back({{1.3f, 0.0f, 1.3f}, 4.0f, {1.0f, 0.0f, 0.0f}, 1.5f});
    CHECK(renderer->publish_frame(33, lit, {true, true, sideView}).has_value() && record(33));
    const auto litPrimary = capture.center();
    const auto litSecondary = secondary.center();
    CHECK(litPrimary.has_value() && litSecondary.has_value() &&
          (*litPrimary.try_value())[0] > 150 && (*litSecondary.try_value())[0] > 150 &&
          (*litPrimary.try_value())[1] == (*ambientPrimary.try_value())[1] &&
          (*litSecondary.try_value())[1] == (*ambientSecondary.try_value())[1]);
    lit.pointLights[0].range = 0.25f;
    CHECK(renderer->publish_frame(34, lit, {true, true, sideView}).has_value() && record(34));
    const auto outOfRangePrimary = capture.center();
    const auto outOfRangeSecondary = secondary.center();
    CHECK(outOfRangePrimary.has_value() && outOfRangeSecondary.has_value() &&
          *outOfRangePrimary.try_value() == *ambientPrimary.try_value() &&
          *outOfRangeSecondary.try_value() == *ambientSecondary.try_value());
    lit.pointLights[0].range = 0.0f;
    CHECK(!renderer->publish_frame(35, lit, {true, true, sideView}).has_value());
    CHECK(renderer->publish_frame(35, base, {true, true, sideView}).has_value() && record(35));
    const auto legacyPrimary = capture.center();
    const auto legacySecondary = secondary.center();
    CHECK(legacyPrimary.has_value() && legacySecondary.has_value() &&
          *legacyPrimary.try_value() == *scenePixel.try_value() && *legacySecondary.try_value() == *gamePixel.try_value());

    // 一つの VB/IB から二つの範囲を描き、範囲と Material の差替えを公開済み Frame が保持する
    cue::MeshDescriptor splitGeometry;
    splitGeometry.positions = {{-1.0f, -0.4f, 0}, {-0.3f, -0.4f, 0}, {-0.3f, 0.4f, 0}, {-1.0f, 0.4f, 0},
                               {0.3f, -0.4f, 0}, {1.0f, -0.4f, 0}, {1.0f, 0.4f, 0}, {0.3f, 0.4f, 0}};
    splitGeometry.normals.assign(splitGeometry.positions.size(), {0, 0, 1});
    splitGeometry.uv0.resize(splitGeometry.positions.size());
    splitGeometry.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    auto splitMesh = cue::MeshData::create(std::move(splitGeometry));
    CHECK(splitMesh.has_value());
    constexpr auto rightSlot = "d1fd3bf4-66dc-4e8f-a260-1906d5ffea21";
    std::array splitModels = {cue::SceneMeshDesc{
        "4c364357-fefe-4298-bd41-536560e52b53", std::make_shared<const cue::MeshData>(splitMesh.take_value()),
        {{0, 6, "default", colorMaterials[0].assetId}, {6, 6, rightSlot, colorMaterials[1].assetId}}}};
    CHECK(renderer->set_assets(splitModels, colorMaterials).has_value());
    auto splitFrame = base;
    splitFrame.objects[0].meshId = splitModels[0].assetId;
    CHECK(renderer->publish_frame(36, splitFrame).has_value());
    auto &sections = splitModels[0].sections;
    std::swap(sections[0].materialAssetId, sections[1].materialAssetId);
    CHECK(renderer->set_meshes(splitModels).has_value());
    CHECK(renderer->publish_frame(37, splitFrame).has_value());
    sections[1].firstIndex = 3;
    CHECK(!renderer->set_meshes(splitModels).has_value());
    const auto checkColors = [&](bool a_leftRed, bool a_rightRed)
    {
        constexpr std::array<unsigned char, 4> red{255, 0, 0, 255};
        constexpr std::array<unsigned char, 4> green{0, 255, 0, 255};
        const auto left = capture.pixel(26, 36);
        const auto right = capture.pixel(54, 36);
        return left.has_value() && right.has_value() &&
               *left.try_value() == (a_leftRed ? red : green) && *right.try_value() == (a_rightRed ? red : green);
    };
    CHECK(record(36) && checkColors(true, false));
    CHECK(record(37) && checkColors(false, true));

    // 明示 Slot で旧 MaterialComponent を上書きし、同色でも Index 範囲ごとに一つずつ描く
    splitFrame.objects[0].materialId = colorMaterials[0].assetId;
    splitFrame.objects[0].materialSlotOverrides = {{"default", colorMaterials[1].assetId},
                                                  {rightSlot, colorMaterials[1].assetId}};
    capture.readsCommandCount = true;
    CHECK(draw(38, splitFrame) && checkColors(false, false));
    capture.readsCommandCount = false;
    const auto splitCommands = capture.command_count();
    CHECK(splitCommands.has_value() && *splitCommands.try_value() == 2);

    // 点光源と色を固定し、金属度・粗さを変更した Material の各世代を実画素で確認する
    std::array pbrMaterials = {cue::SceneMaterialDesc{"material-pbr", {0.65f, 0.22f, 0.08f, 1.0f}, replacement,
                                                     cue::MetallicRoughness{0.0f, 1.0f}}};
    CHECK(renderer->set_materials(pbrMaterials).has_value());
    auto pbr = base;
    pbr.objects[0].materialId = pbrMaterials[0].assetId;
    pbr.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.125f};
    pbr.pointLights.push_back({{0.0f, 0.0f, 2.0f}, 4.0f, {1.0f, 1.0f, 1.0f}, 1.5f});
    CHECK(renderer->publish_frame(39, pbr).has_value());

    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    pbrMaterials[0].metallicRoughness->metallic = 1.0f;
    CHECK(renderer->set_materials(pbrMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 1));
    CHECK(renderer->publish_frame(40, pbr).has_value());

    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    pbrMaterials[0].metallicRoughness->roughness = 1.1f;
    CHECK(!renderer->set_materials(pbrMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    pbrMaterials[0].metallicRoughness->roughness = 0.5f;
    CHECK(renderer->set_materials(pbrMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 1));

    // 同じ点光源を使いながら、主 View を横に動かすと中央の鏡面反射が減る
    cue::math::floatTransform obliqueCamera;
    obliqueCamera.position = {1.2f, 0.0f, 3.0f};
    const auto obliqueRotation = cue::math::rotation_axis_angle(cue::math::float3{0, 1, 0}, std::atan(0.4f));
    CHECK(obliqueRotation.has_value());
    obliqueCamera.rotation = *obliqueRotation.try_value();
    auto obliqueView = cue::math::view_from_transform(obliqueCamera);
    CHECK(obliqueView.has_value());
    CHECK(renderer->publish_frame(41, pbr, {true, true, cue::RenderCameraData{obliqueView.take_value()}}).has_value());
    CHECK(record(39));
    const auto dielectric = capture.center();
    CHECK(record(40));
    const auto roughMetal = capture.center();
    CHECK(record(41));
    const auto obliqueMetal = capture.center();
    const auto smoothMetal = secondary.center();
    CHECK(dielectric.has_value() && roughMetal.has_value() && obliqueMetal.has_value() && smoothMetal.has_value() &&
          (*dielectric.try_value())[0] > (*roughMetal.try_value())[0] + 30 &&
          (*smoothMetal.try_value())[0] > (*roughMetal.try_value())[0] + 60 &&
          (*smoothMetal.try_value())[0] > (*obliqueMetal.try_value())[0] + 15 && (*smoothMetal.try_value())[3] == 255);

    // 線形 G/B を係数に掛けた結果と、同じ有効値を直接指定した結果を実画素で比較する
    auto factorTexture = std::make_shared<cue::TextureResource>();
    factorTexture->assetId = "d6d5520e-4a7c-4446-bca2-3d71cdc9a4a2";
    factorTexture->data = {1, 1, cue::TextureColorSpace::Linear,
                           {std::byte{17}, std::byte{128}, std::byte{255}, std::byte{201}}};
    constexpr cue::MetallicRoughness factors{0.8f, 0.95f};
    pbrMaterials[0].metallicRoughness = factors;
    pbrMaterials[0].metallicRoughnessTexture = factorTexture;
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->set_materials(pbrMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 1, 1));

    // 同じ画素で読み直した場合は再転送せず、公開済み Frame が持つ SRV は後の差替えでも保持する
    pbrMaterials[0].metallicRoughnessTexture = std::make_shared<const cue::TextureResource>(*factorTexture);
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->set_materials(pbrMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    CHECK(renderer->publish_frame(42, pbr).has_value());

    auto blueChanged = std::make_shared<cue::TextureResource>(*factorTexture);
    blueChanged->data.bytes[2] = std::byte{64};
    pbrMaterials[0].metallicRoughnessTexture = blueChanged;
    CHECK(renderer->set_materials(pbrMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 1, 0));
    CHECK(renderer->publish_frame(43, pbr).has_value());

    // sRGB の登録と係数のない Map は、現行の描画世代を差し替える前に拒否する
    auto invalidFactorTexture = std::make_shared<cue::TextureResource>(*blueChanged);
    invalidFactorTexture->data.colorSpace = cue::TextureColorSpace::Srgb;
    auto invalidMapMaterials = pbrMaterials;
    invalidMapMaterials[0].metallicRoughnessTexture = invalidFactorTexture;
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(!renderer->set_materials(invalidMapMaterials).has_value());
    invalidMapMaterials = pbrMaterials;
    invalidMapMaterials[0].metallicRoughness.reset();
    CHECK(!renderer->set_materials(invalidMapMaterials).has_value());
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    CHECK(record(42));
    const auto mapPixel = capture.center();
    CHECK(record(43));
    const auto blueChangedPixel = capture.center();
    CHECK(mapPixel.has_value() && blueChangedPixel.has_value() &&
          (*mapPixel.try_value())[0] > (*blueChangedPixel.try_value())[0] + 16);

    const auto samePixel = [](const auto &a_left, const auto &a_right)
    {
        return std::ranges::equal(a_left, a_right, [](int a_leftChannel, int a_rightChannel)
        {
            return std::abs(a_leftChannel - a_rightChannel) <= 1;
        });
    };
    pbrMaterials[0].metallicRoughnessTexture.reset();
    pbrMaterials[0].metallicRoughness->roughness *= 128.0f / 255.0f;
    CHECK(renderer->set_materials(pbrMaterials).has_value() && draw(44, pbr));
    const auto roughnessReference = capture.center();
    CHECK(roughnessReference.has_value() && samePixel(*mapPixel.try_value(), *roughnessReference.try_value()));

    pbrMaterials[0].metallicRoughness->metallic *= 64.0f / 255.0f;
    CHECK(renderer->set_materials(pbrMaterials).has_value() && draw(45, pbr));
    const auto metallicReference = capture.center();
    CHECK(metallicReference.has_value() && samePixel(*blueChangedPixel.try_value(), *metallicReference.try_value()));

    // Null と環境 Cubemap の Slot を除いた上限まで格納し、最後の Texture を Shader で参照する
    CHECK(renderer->set_materials({}).has_value());
    constexpr std::size_t k_usableTextureSlots = cue::dx12::k_sceneTextureCount - 2;
    constexpr std::size_t k_editorTextureSlots = cue::dx12::k_extendedSceneTextureCount - 2;
    std::vector<cue::SceneMaterialDesc> manyMaterials;
    manyMaterials.reserve(k_editorTextureSlots + 1);
    const std::array<unsigned char, 4> markedTexel{255, 0, 255, 255};
    const std::array<unsigned char, 4> blackTexel{0, 0, 0, 255};
    for (std::size_t i = 0; i <= k_editorTextureSlots; ++i)
    {
        const auto suffix = std::to_string(1000 + i);
        auto slotTexture = std::make_shared<cue::TextureResource>();
        slotTexture->assetId = "b6964a26-93bd-4ea5-a8c0-05000000" + suffix;
        slotTexture->data.width = 1;
        slotTexture->data.height = 1;
        const bool isLastSlot = i == k_usableTextureSlots - 1 || i == k_editorTextureSlots - 1;
        const auto texel = std::as_bytes(std::span{isLastSlot ? markedTexel : blackTexel});
        slotTexture->data.bytes.assign(texel.begin(), texel.end());
        manyMaterials.push_back({"material-slot-" + suffix, {1, 1, 1, 1}, std::move(slotTexture)});
    }
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    const auto textureCapacity = renderer->set_materials(std::span{manyMaterials}.first(k_usableTextureSlots));
    if (!textureCapacity.has_value())
    {
        std::fprintf(stderr, "Scene texture slot fixture error: %s\n", textureCapacity.try_error()->operation.c_str());
    }
    CHECK(textureCapacity.has_value());
    CHECK(check_transfer_delta(*renderer, before, k_usableTextureSlots, 1));
    before = cue::dx12::scene_asset_transfer_counts(*renderer);
    const auto textureOverflow = renderer->set_materials(std::span{manyMaterials}.first(k_usableTextureSlots + 1));
    CHECK(!textureOverflow.has_value() && textureOverflow.try_error()->operation == "DX12TexturePool.capacity");
    CHECK(check_transfer_delta(*renderer, before, 0, 0));
    auto expandedTable = base;
    expandedTable.objects[0].materialId = manyMaterials[k_usableTextureSlots - 1].assetId;
    CHECK(draw(46, std::move(expandedTable)));
    const auto lastSlotPixel = capture.center();
    CHECK(lastSlotPixel.has_value() && *lastSlotPixel.try_value() == markedTexel);

    // 新旧 Mesh が同じ Layout でも、候補の Copy は現在描画中の Page と衝突しない
    CHECK(renderer->set_assets(models, colorMaterials).has_value());
    const std::array nextModels = {
        cue::SceneMeshDesc{"de048feb-1f7b-4ea3-84a5-fb0bdbdc6c38", models[0].mesh}};
    auto nextFrame = mippedFrame;
    nextFrame.objects[0].meshId = nextModels[0].assetId;
    const auto stopCopy = [&]() -> bool
    {
        auto acquired = backend->get_queue_pool()->acquire(cue::QueueType::Copy);
        if (!acquired.has_value() ||
            FAILED(device->device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))))
        {
            return false;
        }
        auto &queue = static_cast<cue::dx12::DX12GpuCommandQueue &>(**acquired.try_value());
        return SUCCEEDED(queue.command_queue()->Wait(gate.fence.Get(), 1));
    };
    const auto resumeCopy = [&]() -> bool
    {
        const bool resumed = SUCCEEDED(gate.fence->Signal(1));
        gate.fence.Reset();
        return resumed && waitForTextureCopy();
    };
    const auto pendingAssets = [&]() -> bool
    {
        const auto status = renderer->poll_asset_update();
        return status.has_value() && !*status.try_value();
    };
    CHECK(stopCopy());
    CHECK(renderer->begin_asset_update(nextModels, bcMaterials).has_value());
    CHECK(pendingAssets());
    CHECK(!renderer->commit_asset_update().has_value());
    CHECK(!renderer->publish_frame(47, nextFrame).has_value());
    CHECK(draw(47, imported));
    CHECK(resumeCopy());
    CHECK(stopCopy());
    CHECK(pendingAssets()); // Texture の完了後に Mesh を提出する
    CHECK(pendingAssets());
    CHECK(draw(48, imported));
    const auto oldPixel = capture.center();
    CHECK(oldPixel.has_value() && *oldPixel.try_value() == *importedPixel.try_value());
    renderer->cancel_asset_update();
    CHECK(pendingAssets());
    CHECK(resumeCopy());
    const auto dropped = renderer->poll_asset_update();
    CHECK(dropped.has_value() && *dropped.try_value());
    CHECK(!renderer->publish_frame(49, nextFrame).has_value());
    CHECK(draw(49, imported));

    CHECK(renderer->begin_asset_update(nextModels, bcMaterials).has_value());
    CHECK(waitForTextureCopy());
    CHECK(pendingAssets());
    CHECK(waitForTextureCopy());
    const auto readyAssets = renderer->poll_asset_update();
    CHECK(readyAssets.has_value() && *readyAssets.try_value());
    CHECK(!renderer->publish_frame(50, nextFrame).has_value());
    CHECK(renderer->commit_asset_update().has_value());
    CHECK(draw(50, nextFrame));
    const auto nextPixel = capture.center();
    CHECK(nextPixel.has_value() && *nextPixel.try_value() == *sampledMip.try_value());

    // 準備 Job を止めた状態でも旧世代を描画し、取消した候補が Copy Queue へ渡らないことを確認する
    std::mutex workerMutex;
    std::condition_variable_any workerGate;
    bool canPrepare = false;
    auto factory = cue::create_windows_thread_factory();
    auto waiter = cue::create_windows_waiter();
    CHECK(factory.has_value() && waiter.has_value());
    auto jobs = cue::JobSystem::create({.workerCount = 1, .maxOutstandingJobs = 4},
                                      **factory.try_value(), **waiter.try_value());
    CHECK(jobs.has_value());
    auto &worker = **jobs.try_value();
    const auto holdWorker = [&]()
    {
        {
            const std::lock_guard lock(workerMutex);
            canPrepare = false;
        }
        return worker.submit([&](std::stop_token a_stop)
        {
            std::unique_lock lock(workerMutex);
            workerGate.wait(lock, a_stop, [&]() { return canPrepare; });
            return cue::Result<void>::success();
        }).has_value();
    };
    const auto releaseWorker = [&]()
    {
        {
            const std::lock_guard lock(workerMutex);
            canPrepare = true;
        }
        workerGate.notify_all();
    };
    CHECK(holdWorker());
    CHECK(renderer->set_assets(models, colorMaterials).has_value());
    const auto beforeWorker = cue::dx12::scene_asset_transfer_counts(*renderer);
    CHECK(renderer->begin_asset_update(nextModels, bcMaterials, &worker).has_value());
    CHECK(pendingAssets());
    CHECK(!renderer->publish_frame(51, nextFrame).has_value() && draw(51, imported));
    renderer->cancel_asset_update();
    CHECK(pendingAssets());
    releaseWorker();
    // Worker は一つなので後続の Job の終了で、先に投入した準備 Job の終了も確認できる
    const auto drainWorker = [&]()
    {
        auto marker = worker.submit([](std::stop_token) { return cue::Result<void>::success(); });
        return marker.has_value() && worker.wait(*marker.try_value()).has_value();
    };
    CHECK(drainWorker());
    const auto cancelledPreparation = renderer->poll_asset_update();
    CHECK(cancelledPreparation.has_value() && *cancelledPreparation.try_value());
    CHECK(check_transfer_delta(*renderer, beforeWorker, 0, 0));
    CHECK(!renderer->publish_frame(52, nextFrame).has_value());

    // Copy と Worker を別々に止め、Fence 完了後も回収されるまで Upload 予算に残ることを確認する
    CHECK(renderer->begin_asset_update(nextModels, bcMaterials, &worker).has_value() && drainWorker() && holdWorker());
    CHECK(check_transfer_delta(*renderer, beforeWorker, 0, 0));
    CHECK(stopCopy() && pendingAssets());
    const auto inFlightUpload = cue::dx12::scene_asset_upload_usage(*renderer);
    CHECK(inFlightUpload.reservedBytes > 0 && inFlightUpload.peakReservedBytes >= inFlightUpload.reservedBytes);
    CHECK(pendingAssets() && cue::dx12::scene_asset_upload_usage(*renderer).reservedBytes == inFlightUpload.reservedBytes);
    CHECK(resumeCopy());
    std::array<cue::JobHandle, 3> queuedJobs;
    for (auto &job : queuedJobs)
    {
        auto submitted = worker.submit([](std::stop_token) { return cue::Result<void>::success(); });
        CHECK(submitted.has_value());
        job = submitted.take_value();
    }
    // Queue が満杯でも、完了済みの転送元を残したまま次の poll で再提出する
    CHECK(pendingAssets() && cue::dx12::scene_asset_upload_usage(*renderer).reservedBytes == inFlightUpload.reservedBytes);
    releaseWorker();
    CHECK(worker.wait(queuedJobs.back()).has_value() && holdWorker());
    CHECK(pendingAssets() && draw(52, imported));
    CHECK(cue::dx12::scene_asset_upload_usage(*renderer).reservedBytes == inFlightUpload.reservedBytes);
    CHECK(check_transfer_delta(*renderer, beforeWorker, 1, 1));
    const auto copyFenceValue = [&]() -> std::optional<std::uint64_t>
    {
        auto acquired = backend->get_queue_pool()->acquire(cue::QueueType::Copy);
        if (!acquired.has_value())
        {
            return std::nullopt;
        }
        auto &queue = static_cast<cue::dx12::DX12GpuCommandQueue &>(**acquired.try_value());
        return queue.latest_fence_value();
    };
    const auto beforeMeshCancel = copyFenceValue();
    CHECK(beforeMeshCancel.has_value());
    renderer->cancel_asset_update();
    CHECK(pendingAssets());
    releaseWorker();
    CHECK(drainWorker());
    CHECK(cue::dx12::scene_asset_upload_usage(*renderer).reservedBytes == 0);
    const auto cancelledMesh = renderer->poll_asset_update();
    CHECK(cancelledMesh.has_value() && *cancelledMesh.try_value());
    CHECK(copyFenceValue() == beforeMeshCancel && !renderer->publish_frame(53, nextFrame).has_value());

    CHECK(renderer->begin_asset_update(nextModels, bcMaterials, &worker).has_value() && drainWorker());
    CHECK(pendingAssets() && waitForTextureCopy());
    CHECK(pendingAssets() && drainWorker() && waitForTextureCopy());
    // Mesh Job の後に Copy が残る場合も、両方の Fence が揃うまで公開しない
    auto workerReady = renderer->poll_asset_update();
    if (workerReady.has_value() && !*workerReady.try_value())
    {
        CHECK(waitForTextureCopy());
        workerReady = renderer->poll_asset_update();
    }
    CHECK(workerReady.has_value() && *workerReady.try_value());
    CHECK(renderer->commit_asset_update().has_value() && draw(53, nextFrame));
    const auto workerPixel = capture.center();
    CHECK(workerPixel.has_value() && *workerPixel.try_value() == *nextPixel.try_value());

    const std::array prefetchedModels = {
        cue::SceneMeshDesc{"de048feb-1f7b-4ea3-84a5-fb0bdbdc6c39", models[0].mesh},
        cue::SceneMeshDesc{"de048feb-1f7b-4ea3-84a5-fb0bdbdc6c40", models[0].mesh}};
    // CPU 側で二件目を持てる一方、Copy Queue の提出は一件だけ進むことを Fence と予算で確認する
    const auto overlapMeshes = [&]() -> bool
    {
        CHECK(renderer->begin_asset_update(prefetchedModels, bcMaterials, &worker).has_value() && drainWorker());
        CHECK(pendingAssets() && drainWorker());
        const auto firstPrepared = cue::dx12::scene_asset_upload_usage(*renderer);
        CHECK(firstPrepared.reservedBytes > 0);
        const auto beforeCopy = copyFenceValue();
        CHECK(beforeCopy.has_value() && stopCopy() && pendingAssets() && drainWorker());
        const auto firstSubmitted = copyFenceValue();
        CHECK(firstSubmitted.has_value() && *firstSubmitted == *beforeCopy + 1);
        const auto overlapped = cue::dx12::scene_asset_upload_usage(*renderer);
        CHECK(overlapped.reservedBytes == firstPrepared.reservedBytes * 2);
        CHECK(overlapped.peakReservedBytes <= overlapped.limitBytes);
        CHECK(pendingAssets() && copyFenceValue() == firstSubmitted);
        CHECK(!renderer->commit_asset_update().has_value());
        return true;
    };
    CHECK(overlapMeshes());
    CHECK(draw(54, nextFrame));
    const auto copyBeforeCancel = copyFenceValue();
    renderer->cancel_asset_update();
    CHECK(pendingAssets() && resumeCopy());
    const auto cancelledPrefetch = renderer->poll_asset_update();
    CHECK(cancelledPrefetch.has_value() && *cancelledPrefetch.try_value());
    CHECK(copyFenceValue() == copyBeforeCancel);
    CHECK(cue::dx12::scene_asset_upload_usage(*renderer).reservedBytes == 0);

    CHECK(overlapMeshes());
    const auto copyBeforeSecond = copyFenceValue();
    CHECK(copyBeforeSecond.has_value() && resumeCopy() && pendingAssets());
    CHECK(copyFenceValue() == std::optional{*copyBeforeSecond + 1} && waitForTextureCopy());
    const auto prefetchedReady = renderer->poll_asset_update();
    CHECK(prefetchedReady.has_value() && *prefetchedReady.try_value());
    CHECK(renderer->commit_asset_update().has_value());
    CHECK(cue::dx12::scene_asset_upload_usage(*renderer).reservedBytes == 0);
    nextFrame.objects[0].meshId = prefetchedModels[1].assetId;
    CHECK(draw(55, nextFrame));
    const auto prefetchedPixel = capture.center();
    CHECK(prefetchedPixel.has_value() && *prefetchedPixel.try_value() == *workerPixel.try_value());
    CHECK(worker.shutdown().has_value());

    // 二つの Camera で違う Mesh が画面端に掛かり、近平面をまたぐ Mesh も描画される配置にする
    constexpr std::array<unsigned char, 4> sceneEdgeColor{255, 0, 0, 255};
    constexpr std::array<unsigned char, 4> gameEdgeColor{0, 255, 0, 255};
    const std::array frustumMaterials = {cue::SceneMaterialDesc{"frustum-scene-edge", {1, 0, 0, 1}},
                                         cue::SceneMaterialDesc{"frustum-game-edge", {0, 1, 0, 1}},
                                         cue::SceneMaterialDesc{"frustum-near", {0, 0, 1, 1}},
                                         cue::SceneMaterialDesc{"frustum-outside", {1, 1, 0, 1}}};
    CHECK(renderer->set_materials(frustumMaterials).has_value());
    auto frustumFrame = base;
    frustumFrame.objects.clear();
    frustumFrame.camera->verticalFovRadians = cue::math::k_pi<float> * 0.5f;
    auto shiftedCamera = cameraTransform;
    shiftedCamera.position.x = 10.0f;
    auto shiftedView = cue::math::view_from_transform(shiftedCamera);
    CHECK(shiftedView.has_value());
    auto sceneCamera = *frustumFrame.camera;
    frustumFrame.camera->view = shiftedView.take_value();
    const auto addCube = [&](cue::math::float3 a_position, std::size_t a_material,
                             cue::math::float3 a_scale = {1, 1, 1})
    {
        frustumFrame.objects.push_back({cue::math::scale_matrix(a_scale) * cue::math::translation_matrix(a_position),
                                        std::string(cue::k_cubeMeshId), frustumMaterials[a_material].assetId});
    };
    addCube({-3.45f, 0, 0}, 0);
    addCube({13.45f, 0, 0}, 1);
    addCube({0.12f, 0, 2.925f}, 2, {0.18f, 0.12f, 0.22f});
    addCube({9.88f, 0, 2.925f}, 2, {0.18f, 0.12f, 0.22f});
    addCube({200, 0, 0}, 3);

    // 旧設定の Frame が未実行でも、次の Frame は更新した設定を独立して保持する
    cue::SceneRenderViews frustumViews{true, true, sceneCamera};
    frustumViews.frustumCulling = cue::SceneFrustumCulling::Off;
    CHECK(renderer->publish_frame(56, frustumFrame, frustumViews).has_value());
    frustumViews.frustumCulling = cue::SceneFrustumCulling::Cpu;
    CHECK(renderer->publish_frame(57, frustumFrame, frustumViews).has_value());
    capture.readsCommandCount = true;
    secondary.readsCommandCount = true;
    CHECK(record(56));
    const auto offScene = capture.color_pixels();
    const auto offGame = secondary.color_pixels();
    const auto offSceneCount = capture.command_count();
    const auto offGameCount = secondary.command_count();
    const auto leftEdge = capture.pixel(0, capture.height / 2);
    const auto rightEdge = secondary.pixel(secondary.width - 1, secondary.height / 2);
    const auto isNearCube = [](unsigned char a_r, unsigned char a_g, unsigned char a_b)
    { return a_r == 0 && a_g == 0 && a_b == 255; };
    const auto sceneNearPixels = capture.count_pixels(isNearCube);
    const auto gameNearPixels = secondary.count_pixels(isNearCube);
    CHECK(leftEdge.has_value() && *leftEdge.try_value() == sceneEdgeColor);
    CHECK(rightEdge.has_value() && *rightEdge.try_value() == gameEdgeColor);
    CHECK(sceneNearPixels.has_value() && *sceneNearPixels.try_value() > 0);
    CHECK(gameNearPixels.has_value() && *gameNearPixels.try_value() > 0);
    CHECK(offSceneCount.has_value() && *offSceneCount.try_value() == 4);
    CHECK(offGameCount.has_value() && *offGameCount.try_value() == 4);

    CHECK(record(57));
    const auto cpuScene = capture.color_pixels();
    const auto cpuGame = secondary.color_pixels();
    const auto cpuSceneCount = capture.command_count();
    const auto cpuGameCount = secondary.command_count();
    CHECK(offScene.has_value() && cpuScene.has_value() && *offScene.try_value() == *cpuScene.try_value());
    CHECK(offGame.has_value() && cpuGame.has_value() && *offGame.try_value() == *cpuGame.try_value());
    CHECK(cpuSceneCount.has_value() && *cpuSceneCount.try_value() == 2);
    CHECK(cpuGameCount.has_value() && *cpuGameCount.try_value() == 2);
    capture.readsCommandCount = false;
    secondary.readsCommandCount = false;

    // 小さい Frame の GPU 枠を再利用し、旧 4096 件を超えても最後の描画対象を保持する
    auto largeFrame = frustumFrame;
    largeFrame.objects.insert(largeFrame.objects.begin(), 4096, frustumFrame.objects.back());
    frustumViews.frustumCulling = cue::SceneFrustumCulling::Off;
    CHECK(renderer->publish_frame(58, largeFrame, frustumViews).has_value() && record(58));
    const auto largeScene = capture.color_pixels();
    const auto largeGame = secondary.color_pixels();
    CHECK(largeScene.has_value() && *largeScene.try_value() == *offScene.try_value());
    CHECK(largeGame.has_value() && *largeGame.try_value() == *offGame.try_value());
    frustumViews.frustumCulling = cue::SceneFrustumCulling::Cpu;
    CHECK(renderer->publish_frame(59, std::move(largeFrame), frustumViews).has_value() && record(59));
    const auto culledLargeScene = capture.color_pixels();
    const auto culledLargeGame = secondary.color_pixels();
    CHECK(culledLargeScene.has_value() && *culledLargeScene.try_value() == *offScene.try_value());
    CHECK(culledLargeGame.has_value() && *culledLargeGame.try_value() == *offGame.try_value());
    CHECK(renderer->publish_frame(60, frustumFrame, frustumViews).has_value() && record(60));
    const auto smallScene = capture.color_pixels();
    const auto smallGame = secondary.color_pixels();
    CHECK(smallScene.has_value() && *smallScene.try_value() == *offScene.try_value());
    CHECK(smallGame.has_value() && *smallGame.try_value() == *offGame.try_value());

    // 4095 件を超えた Material Table でも末尾の Index を描画で参照できる
    std::vector<cue::SceneMaterialDesc> manyUntexturedMaterials;
    manyUntexturedMaterials.reserve(4096);
    for (std::size_t index = 0; index < 4096; ++index)
    {
        manyUntexturedMaterials.push_back({"material-capacity-" + std::to_string(index), {1.0f, 1.0f, 1.0f, 1.0f}});
    }
    manyUntexturedMaterials.back().baseColor = {1.0f, 0.0f, 0.0f, 1.0f};
    CHECK(renderer->set_materials(manyUntexturedMaterials).has_value());
    auto largeMaterialFrame = base;
    largeMaterialFrame.objects.front().materialId = manyUntexturedMaterials.back().assetId;
    CHECK(draw(61, std::move(largeMaterialFrame)));
    const auto lastMaterial = capture.center();
    CHECK(lastMaterial.has_value() && (*lastMaterial.try_value())[0] > 180 && (*lastMaterial.try_value())[2] < 80);

    // Part 全体が視錐台を横切っても、遠い Section だけを両 View の描画候補から落とす
    cue::MeshDescriptor sectionGeometry;
    sectionGeometry.positions = {{-0.4f, -0.4f, 0}, {0.4f, -0.4f, 0}, {0.4f, 0.4f, 0}, {-0.4f, 0.4f, 0},
                                 {16.0f, -0.4f, 0}, {17.0f, -0.4f, 0}, {17.0f, 0.4f, 0}, {16.0f, 0.4f, 0}};
    sectionGeometry.normals.assign(sectionGeometry.positions.size(), {0, 0, 1});
    sectionGeometry.uv0.resize(sectionGeometry.positions.size());
    sectionGeometry.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    auto sectionMesh = cue::MeshData::create(std::move(sectionGeometry));
    CHECK(sectionMesh.has_value());
    const std::array sectionAsset = {cue::SceneMeshDesc{
        "95dc5366-2cb0-4172-bbff-175c51fd717f", std::make_shared<const cue::MeshData>(sectionMesh.take_value()),
        {{0, 6, "default", {}}, {6, 6, "default", {}}}, {{0, 1, 0, 4}, {1, 1, 4, 4}}}};
    CHECK(renderer->set_meshes(sectionAsset).has_value());
    auto sectionFrame = base;
    sectionFrame.objects.front().meshId = sectionAsset.front().assetId;
    sectionFrame.objects.front().materialId = manyUntexturedMaterials.back().assetId;
    cue::SceneRenderViews sectionViews{true, true, sideView};
    sectionViews.frustumCulling = cue::SceneFrustumCulling::Cpu;
    capture.readsCommandCount = true;
    secondary.readsCommandCount = true;
    CHECK(renderer->publish_frame(62, sectionFrame, sectionViews).has_value() && record(62));
    const auto partPrimary = capture.color_pixels();
    const auto partSecondary = secondary.color_pixels();
    const auto partCount = capture.command_count();
    CHECK(partCount.has_value() && *partCount.try_value() == 2);

    sectionViews.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    sectionViews.indirectBuild = cue::SceneIndirectBuild::Cpu;
    sectionViews.useIncrementalUploads = true;
    for (std::uint64_t frame = 63; frame <= 65; ++frame)
    {
        CHECK(renderer->publish_frame(frame, sectionFrame, sectionViews).has_value() && record(frame));
        const auto color = capture.color_pixels();
        const auto otherColor = secondary.color_pixels();
        const auto count = capture.command_count();
        const auto otherCount = secondary.command_count();
        CHECK(partPrimary.has_value() && color.has_value() && *partPrimary.try_value() == *color.try_value());
        CHECK(partSecondary.has_value() && otherColor.has_value() &&
              *partSecondary.try_value() == *otherColor.try_value());
        CHECK(count.has_value() && *count.try_value() == 1 && otherCount.has_value() && *otherCount.try_value() == 1);
    }

    // 色の既知な Cube を使い、中心画素が移動前後で変わることを確認する
    auto uploadFrame = base;
    uploadFrame.objects.front().materialId = manyUntexturedMaterials.back().assetId;
    CHECK(renderer->publish_frame(66, uploadFrame, sectionViews).has_value() && record(66));
    const auto beforeUpload = capture.color_pixels();
    const auto beforeCenter = capture.center();
    CHECK(beforeUpload.has_value() && beforeCenter.has_value() && (*beforeCenter.try_value())[0] > 180);

    // GPU 枠への Copy を記録して取り消した後、同じ枠の旧内容を有効な差分基準にしない
    uploadFrame.objects.front().world = cue::math::translation_matrix(cue::math::float3{0.8f, 0, 0});
    CHECK(renderer->publish_frame(68, uploadFrame, sectionViews).has_value());
    bool didCancel = false;
    const auto cancelled = renderer->render_frame(68, [&]() -> cue::Result<void>
    {
        const auto cancelledGraph = graph->execute(0, *backend->get_execution_context(), [] { return true; });
        if (!cancelledGraph.has_value())
        {
            return cue::Result<void>::failure(*cancelledGraph.try_error());
        }
        didCancel = !*cancelledGraph.try_value();
        return cue::Result<void>::success();
    });
    CHECK(cancelled.has_value() && didCancel);
    CHECK(renderer->publish_frame(70, uploadFrame, sectionViews).has_value() && record(70));
    const auto changed = capture.color_pixels();
    sectionViews.indirectBuild = cue::SceneIndirectBuild::Gpu;
    sectionViews.useIncrementalUploads = false;
    CHECK(renderer->publish_frame(71, uploadFrame, sectionViews).has_value() && record(71));
    const auto full = capture.color_pixels();
    CHECK(full.has_value() && *full.try_value() != *beforeUpload.try_value());
    CHECK(changed.has_value() && *full.try_value() == *changed.try_value());

    // 同じ VB/IB の後半だけを選択し、Node の行列で動かしても前半の描画は追加されない
    auto nodeFrame = sectionFrame;
    auto &node = nodeFrame.objects.front();
    node.modelMeshIndex = 2;
    CHECK(!renderer->publish_frame(72, nodeFrame, sectionViews).has_value());
    node.modelMeshIndex = 1;
    node.world = cue::math::translation_matrix(cue::math::float3{-16.5f, 0, 0});
    sectionViews.frustumCulling = cue::SceneFrustumCulling::Off;
    CHECK(renderer->publish_frame(72, nodeFrame, sectionViews).has_value() && record(72));
    const auto nodeGpu = secondary.color_pixels();
    const auto nodeCenter = secondary.center();
    const auto nodeCount = secondary.command_count();
    CHECK(nodeGpu.has_value() && nodeCenter.has_value() && (*nodeCenter.try_value())[0] > 180);
    CHECK(nodeCount.has_value() && *nodeCount.try_value() == 1);
    sectionViews.indirectBuild = cue::SceneIndirectBuild::Cpu;
    sectionViews.frustumCulling = cue::SceneFrustumCulling::Cpu;
    CHECK(renderer->publish_frame(73, nodeFrame, sectionViews).has_value() && record(73));
    const auto nodeCpu = secondary.color_pixels();
    CHECK(nodeCpu.has_value() && *nodeCpu.try_value() == *nodeGpu.try_value());
    node.world = cue::math::translation_matrix(cue::math::float3{-15.5f, 0, 0});
    CHECK(renderer->publish_frame(74, nodeFrame, sectionViews).has_value() && record(74));
    const auto movedNode = secondary.color_pixels();
    CHECK(movedNode.has_value() && *movedNode.try_value() != *nodeCpu.try_value());

    // 両端に分かれた区画は球だけでは残る。複数 Meshlet が写る区画は一つの間接コマンドを使う
    cue::MeshDescriptor meshletGeometry;
    std::vector<std::uint32_t> meshletIndices;
    constexpr std::uint32_t k_clusterIndices = 63;
    const auto addCluster = [&](float a_x, float a_y)
    {
        for (std::uint32_t index = 0; index < k_clusterIndices / 3; ++index)
        {
            const auto first = static_cast<std::uint32_t>(meshletGeometry.positions.size());
            meshletGeometry.positions.insert(meshletGeometry.positions.end(),
                {{a_x - 0.20f, a_y - 0.38f, 0.20f}, {a_x + 0.20f, a_y - 0.38f, -0.20f},
                 {a_x, a_y + 0.38f, 0}});
            meshletIndices.insert(meshletIndices.end(), {first, first + 1, first + 2});
        }
    };
    addCluster(0, -18.0f);
    addCluster(0, 18.0f);
    addCluster(-0.28f, 0);
    addCluster(0.28f, 0);
    addCluster(0, 18.0f);
    meshletGeometry.normals.assign(meshletGeometry.positions.size(), {0, 0, 1});
    meshletGeometry.uv0.resize(meshletGeometry.positions.size());
    meshletGeometry.indices = std::move(meshletIndices);
    auto meshletMesh = cue::MeshData::create(std::move(meshletGeometry));
    CHECK(meshletMesh.has_value());
    const std::array meshletAsset = {cue::SceneMeshDesc{
        "beff4763-411b-4174-b3ca-0a6c71c3dd42", std::make_shared<const cue::MeshData>(meshletMesh.take_value()),
        {{0, 2 * k_clusterIndices, "default", {}}, {2 * k_clusterIndices, 3 * k_clusterIndices, "default", {}}}}};
    CHECK(renderer->set_meshes(meshletAsset).has_value());
    auto meshletFrame = sectionFrame;
    meshletFrame.objects.front().meshId = meshletAsset.front().assetId;
    sectionViews.indirectBuild = cue::SceneIndirectBuild::Gpu;
    sectionViews.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    CHECK(renderer->publish_frame(75, meshletFrame, sectionViews).has_value() && record(75));
    const auto meshletSourcePrimary = capture.color_pixels();
    const auto meshletSourceSecondary = secondary.color_pixels();
    const auto sourcePrimaryCommands = capture.command_count();
    const auto sourceSecondaryCommands = secondary.command_count();
    CHECK(sourcePrimaryCommands.has_value() && *sourcePrimaryCommands.try_value() == 2);
    CHECK(sourceSecondaryCommands.has_value() && *sourceSecondaryCommands.try_value() == 2);
    CHECK(meshletSourcePrimary.has_value() && meshletSourceSecondary.has_value());
    const auto isMeshletTestRed = [](auto a_red, auto a_green, auto a_blue)
    { return a_red > 180 && a_green < 80 && a_blue < 80; };
    const auto primaryRedPixels = capture.count_pixels(isMeshletTestRed);
    const auto secondaryRedPixels = secondary.count_pixels(isMeshletTestRed);
    CHECK(primaryRedPixels.has_value() && *primaryRedPixels.try_value() > 0);
    CHECK(secondaryRedPixels.has_value() && *secondaryRedPixels.try_value() > 0);
    sectionViews.frustumCulling = cue::SceneFrustumCulling::CpuMeshlet;
    for (std::uint64_t frame = 76; frame < 78; ++frame)
    {
        CHECK(renderer->publish_frame(frame, meshletFrame, sectionViews).has_value() && record(frame));
        const auto primaryCommands = capture.command_count();
        const auto secondaryCommands = secondary.command_count();
        const auto primaryPixels = capture.color_pixels();
        const auto secondaryPixels = secondary.color_pixels();
        CHECK(primaryCommands.has_value() && *primaryCommands.try_value() == 1);
        CHECK(secondaryCommands.has_value() && *secondaryCommands.try_value() == 1);
        CHECK(primaryPixels.has_value() && *primaryPixels.try_value() == *meshletSourcePrimary.try_value());
        CHECK(secondaryPixels.has_value() && *secondaryPixels.try_value() == *meshletSourceSecondary.try_value());
        sectionViews.indirectBuild = cue::SceneIndirectBuild::Cpu;
    }

    // 二つの区画を持つモデルを片方の View だけ遠くから見て、Quad への切替と実画素を確認する
    auto farCamera = *meshletFrame.camera;
    farCamera.farClip = 5'000.0f;
    auto farPose = cameraTransform;
    farPose.position.z = 3'500.0f;
    // WARP の中央画素を、元モデルの横幅から外れて Quad に収まる位置に合わせる
    const auto halfPixel = farPose.position.z * std::tan(farCamera.verticalFovRadians * 0.5f) /
                           static_cast<float>(capture.height);
    farPose.position.x = 4.0f - halfPixel;
    farPose.position.y = halfPixel;
    auto farView = cue::math::view_from_transform(farPose);
    CHECK(farView.has_value());
    farCamera.view = farView.take_value();
    cue::SceneRenderViews billboardViews{true, true, farCamera};
    billboardViews.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    const auto keepsSourceSections = [&]()
    {
        const auto farCount = capture.command_count();
        const auto nearCount = secondary.command_count();
        return farCount.has_value() && *farCount.try_value() == 2 &&
               nearCount.has_value() && *nearCount.try_value() == 2;
    };
    CHECK(!billboardViews.useBillboardLod);
    CHECK(renderer->publish_frame(78, meshletFrame, billboardViews).has_value() && record(78) &&
          keepsSourceSections());
    const auto originalFarCenter = capture.center();
    const auto originalNearColor = secondary.color_pixels();
    CHECK(originalFarCenter.has_value() && originalNearColor.has_value());

    billboardViews.useBillboardLod = true;
    CHECK(renderer->publish_frame(79, meshletFrame, billboardViews).has_value() && record(79));
    const auto billboardCenter = capture.center();
    const auto keptNearColor = secondary.color_pixels();
    CHECK(billboardCenter.has_value() && (*billboardCenter.try_value())[0] > 180 &&
          *billboardCenter.try_value() != *originalFarCenter.try_value());
    CHECK(keptNearColor.has_value() && *keptNearColor.try_value() == *originalNearColor.try_value());

    billboardViews.useBillboardLod = false;
    CHECK(renderer->publish_frame(80, meshletFrame, billboardViews).has_value() && record(80) &&
          keepsSourceSections());
    const auto recoveredFarCenter = capture.center();
    CHECK(recoveredFarCenter.has_value() && *recoveredFarCenter.try_value() == *originalFarCenter.try_value());

    capture.readsCommandCount = false;
    secondary.readsCommandCount = false;

    // GPU の視錐台判定でも、二つの View の画面端と近平面に掛かる Mesh を残す
    CHECK(renderer->set_materials(frustumMaterials).has_value());
    auto gpuFrustumViews = frustumViews;
    gpuFrustumViews.frustumCulling = cue::SceneFrustumCulling::GpuSection;
    capture.readsCommandCount = true;
    secondary.readsCommandCount = true;
    CHECK(renderer->publish_frame(81, frustumFrame, gpuFrustumViews).has_value() && record(81));
    const auto gpuFrustumScene = capture.color_pixels();
    const auto gpuFrustumGame = secondary.color_pixels();
    const auto gpuFrustumSceneCount = capture.command_count();
    const auto gpuFrustumGameCount = secondary.command_count();
    CHECK(gpuFrustumScene.has_value() && *gpuFrustumScene.try_value() == *offScene.try_value());
    CHECK(gpuFrustumGame.has_value() && *gpuFrustumGame.try_value() == *offGame.try_value());
    CHECK(gpuFrustumSceneCount.has_value() && *gpuFrustumSceneCount.try_value() == *cpuSceneCount.try_value());
    CHECK(gpuFrustumGameCount.has_value() && *gpuFrustumGameCount.try_value() == *cpuGameCount.try_value());

    // 手前にある 2 個の Instance は同じ深度区分を使う。距離 LOD により Near View だけ Batch が二つに分かれる
    cue::MeshDescriptor lodGeometry;
    constexpr std::uint16_t k_lodGridSize = 4;
    constexpr std::uint16_t k_lodGridStride = k_lodGridSize + 1;
    for (std::uint16_t y = 0; y <= k_lodGridSize; ++y)
    {
        for (std::uint16_t x = 0; x <= k_lodGridSize; ++x)
        {
            lodGeometry.positions.push_back({static_cast<float>(x) / k_lodGridSize - 0.5f,
                                             static_cast<float>(y) / k_lodGridSize - 0.5f, 0.0f});
        }
    }
    lodGeometry.normals.assign(lodGeometry.positions.size(), {0, 0, 1});
    lodGeometry.uv0.resize(lodGeometry.positions.size());
    std::vector<std::uint16_t> lodIndices;
    for (std::uint16_t y = 0; y < k_lodGridSize; ++y)
    {
        for (std::uint16_t x = 0; x < k_lodGridSize; ++x)
        {
            const auto lowerLeft = static_cast<std::uint16_t>(y * k_lodGridStride + x);
            const auto lowerRight = static_cast<std::uint16_t>(lowerLeft + 1);
            const auto upperLeft = static_cast<std::uint16_t>(lowerLeft + k_lodGridStride);
            const auto upperRight = static_cast<std::uint16_t>(upperLeft + 1);
            lodIndices.insert(lodIndices.end(), {lowerLeft, lowerRight, upperRight, lowerLeft, upperRight, upperLeft});
        }
    }
    lodGeometry.indices = std::move(lodIndices);
    auto lodMesh = cue::MeshData::create(std::move(lodGeometry));
    CHECK(lodMesh.has_value());
    const std::array lodAsset = {cue::SceneMeshDesc{
        "8198d3d1-6e39-4558-ad70-e66bfcef1a68", std::make_shared<const cue::MeshData>(lodMesh.take_value()),
        {}, {}, {{4.0f, 0.5f}}}};
    CHECK(renderer->set_meshes(lodAsset).has_value());
    auto lodFrame = frustumFrame;
    lodFrame.objects = {{cue::math::translation_matrix(cue::math::float3{-0.8f, 0, 0}),
                         lodAsset.front().assetId, frustumMaterials.front().assetId},
                        {cue::math::translation_matrix(cue::math::float3{0.8f, 0, -2.5f}),
                         lodAsset.front().assetId, frustumMaterials.front().assetId}};
    auto lodFarPose = cameraTransform;
    lodFarPose.position.z = 8.0f;
    auto lodFarView = cue::math::view_from_transform(lodFarPose);
    CHECK(lodFarView.has_value());
    lodFrame.camera->view = lodFarView.take_value();
    auto lodViews = frustumViews;
    lodViews.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    CHECK(renderer->publish_frame(82, lodFrame, lodViews).has_value() && record(82));
    const auto lodCpuScene = capture.color_pixels();
    const auto lodCpuGame = secondary.color_pixels();
    const auto lodCpuSceneCount = capture.command_count();
    const auto lodCpuGameCount = secondary.command_count();
    CHECK(lodCpuScene.has_value() && lodCpuGame.has_value());
    CHECK(lodCpuSceneCount.has_value() && *lodCpuSceneCount.try_value() == 2);
    CHECK(lodCpuGameCount.has_value() && *lodCpuGameCount.try_value() == 1);

    lodViews.frustumCulling = cue::SceneFrustumCulling::GpuSection;
    CHECK(renderer->publish_frame(83, lodFrame, lodViews).has_value() && record(83));
    const auto lodGpuScene = capture.color_pixels();
    const auto lodGpuGame = secondary.color_pixels();
    const auto lodGpuSceneCount = capture.command_count();
    const auto lodGpuGameCount = secondary.command_count();
    CHECK(lodGpuScene.has_value() && *lodGpuScene.try_value() == *lodCpuScene.try_value());
    CHECK(lodGpuGame.has_value() && *lodGpuGame.try_value() == *lodCpuGame.try_value());
    CHECK(lodGpuSceneCount.has_value() && *lodGpuSceneCount.try_value() == *lodCpuSceneCount.try_value());
    CHECK(lodGpuGameCount.has_value() && *lodGpuGameCount.try_value() == *lodCpuGameCount.try_value());

    // 二つの GPU 枠を巡回し、World と Camera の更新後も CPU 参照画と一致する
    auto lodCpuDelta = lodViews;
    lodCpuDelta.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    lodCpuDelta.useIncrementalUploads = true;
    CHECK(renderer->publish_frame(84, lodFrame, lodCpuDelta).has_value() && record(84));
    CHECK(renderer->publish_frame(85, lodFrame, lodViews).has_value() && record(85));

    auto movedLodFrame = lodFrame;
    movedLodFrame.objects.front().world.values[3][0] += 0.45f;
    movedLodFrame.camera->view.values[3][1] += 0.5f;
    CHECK(renderer->publish_frame(86, movedLodFrame, lodViews).has_value() && record(86));
    const auto movedLodGpuPrimary = capture.color_pixels();
    const auto movedLodGpuSecondary = secondary.color_pixels();
    CHECK(renderer->publish_frame(87, movedLodFrame, lodCpuDelta).has_value() && record(87));
    const auto movedLodCpuPrimary = capture.color_pixels();
    const auto movedLodCpuSecondary = secondary.color_pixels();
    CHECK(movedLodGpuPrimary.has_value() && movedLodCpuPrimary.has_value() &&
          *movedLodGpuPrimary.try_value() == *movedLodCpuPrimary.try_value() &&
          *movedLodGpuPrimary.try_value() != *lodCpuScene.try_value());
    CHECK(movedLodGpuSecondary.has_value() && movedLodCpuSecondary.has_value() &&
          *movedLodGpuSecondary.try_value() == *movedLodCpuSecondary.try_value() &&
          *movedLodGpuSecondary.try_value() != *lodCpuGame.try_value());
    // 84 と同じ枠に戻す。途中で GPU が WVP を更新したため、古い CPU 転送履歴は使えない
    CHECK(renderer->publish_frame(88, lodFrame, lodCpuDelta).has_value() && record(88));
    const auto restoredLodScene = capture.color_pixels();
    const auto restoredLodGame = secondary.color_pixels();
    CHECK(restoredLodScene.has_value() && *restoredLodScene.try_value() == *lodCpuScene.try_value());
    CHECK(restoredLodGame.has_value() && *restoredLodGame.try_value() == *lodCpuGame.try_value());

    // 遮蔽の Off / On と、遮蔽物が移動した直後でも、二つの View の実画素を保つ
    auto occlusionFrame = frustumFrame;
    occlusionFrame.objects.clear();
    occlusionFrame.objects.push_back({cue::math::scale_matrix(cue::math::float3{4, 4, 0.15f}),
                                      std::string(cue::k_cubeMeshId), frustumMaterials[0].assetId});
    occlusionFrame.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.07f, 0.07f, 0.07f}) *
                                      cue::math::translation_matrix(cue::math::float3{-0.9f, 0.25f, -1.0f}),
                                      std::string(cue::k_cubeMeshId), frustumMaterials[1].assetId});
    occlusionFrame.objects.push_back({cue::math::translation_matrix(cue::math::float3{10, 0, 0}),
                                      std::string(cue::k_cubeMeshId), frustumMaterials[2].assetId});
    auto occlusionViews = frustumViews;
    occlusionViews.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    capture.readsCommandCount = true;
    secondary.readsCommandCount = true;
    CHECK(renderer->publish_frame(90, occlusionFrame, occlusionViews).has_value());
    occlusionViews.useOcclusionCulling = true;
    CHECK(renderer->publish_frame(91, occlusionFrame, occlusionViews).has_value());
    CHECK(record(90));
    const auto occlusionOffPrimary = capture.color_pixels();
    const auto occlusionOffSecondary = secondary.color_pixels();
    const auto primaryCountBefore = capture.command_count();
    const auto secondaryCountBefore = secondary.command_count();
    CHECK(record(91));
    const auto occlusionOnPrimary = capture.color_pixels();
    const auto occlusionOnSecondary = secondary.color_pixels();
    const auto primaryCountAfter = capture.command_count();
    const auto secondaryCountAfter = secondary.command_count();
    CHECK(occlusionOffPrimary.has_value() && occlusionOnPrimary.has_value() &&
          *occlusionOffPrimary.try_value() == *occlusionOnPrimary.try_value());
    CHECK(occlusionOffSecondary.has_value() && occlusionOnSecondary.has_value() &&
          *occlusionOffSecondary.try_value() == *occlusionOnSecondary.try_value());
    CHECK(primaryCountBefore.has_value() && *primaryCountBefore.try_value() == 2 &&
          primaryCountAfter.has_value() && *primaryCountAfter.try_value() == 1);
    CHECK(secondaryCountBefore.has_value() && *secondaryCountBefore.try_value() == 1 &&
          secondaryCountAfter.has_value() && *secondaryCountAfter.try_value() == 1);

    occlusionFrame.objects.front().world.values[3][0] = -20.0f;
    CHECK(renderer->publish_frame(92, occlusionFrame, occlusionViews).has_value() && record(92));
    const auto movedPrimary = capture.color_pixels();
    const auto movedSecondary = secondary.color_pixels();
    occlusionViews.useOcclusionCulling = false;
    CHECK(renderer->publish_frame(93, occlusionFrame, occlusionViews).has_value() && record(93));
    const auto movedReferencePrimary = capture.color_pixels();
    const auto movedReferenceSecondary = secondary.color_pixels();
    CHECK(movedPrimary.has_value() && movedReferencePrimary.has_value() &&
          *movedPrimary.try_value() == *movedReferencePrimary.try_value());
    CHECK(movedSecondary.has_value() && movedReferenceSecondary.has_value() &&
          *movedSecondary.try_value() == *movedReferenceSecondary.try_value());
    CHECK(*movedPrimary.try_value() != *occlusionOnPrimary.try_value());

    // GPU の遮蔽も View ごとに判定し、遮蔽物を移した直後に以前の Depth が残らないことを確認する
    occlusionViews.useGpuOcclusionCulling = true;
    occlusionFrame.objects.front().world.values[3][0] = 0.0f;
    CHECK(renderer->publish_frame(94, occlusionFrame, occlusionViews).has_value() && record(94));
    const auto gpuOcclusionPrimary = capture.color_pixels();
    const auto gpuOcclusionSecondary = secondary.color_pixels();
    const auto gpuOcclusionPrimaryCount = capture.command_count();
    const auto gpuOcclusionSecondaryCount = secondary.command_count();
    CHECK(gpuOcclusionPrimary.has_value() && *gpuOcclusionPrimary.try_value() == *occlusionOffPrimary.try_value());
    CHECK(gpuOcclusionSecondary.has_value() &&
          *gpuOcclusionSecondary.try_value() == *occlusionOffSecondary.try_value());
    CHECK(gpuOcclusionPrimaryCount.has_value() && *gpuOcclusionPrimaryCount.try_value() == 1);
    CHECK(gpuOcclusionSecondaryCount.has_value() && *gpuOcclusionSecondaryCount.try_value() == 1);
    occlusionFrame.objects.front().world.values[3][0] = -20.0f;
    CHECK(renderer->publish_frame(95, occlusionFrame, occlusionViews).has_value() && record(95));
    const auto gpuMovedPrimary = capture.color_pixels();
    const auto gpuMovedSecondary = secondary.color_pixels();
    CHECK(gpuMovedPrimary.has_value() && *gpuMovedPrimary.try_value() == *movedReferencePrimary.try_value());
    CHECK(gpuMovedSecondary.has_value() && *gpuMovedSecondary.try_value() == *movedReferenceSecondary.try_value());

    // 遮蔽物の細い隙間を Tile 内に含めても、奥の Cube が見えるサンプルを残す
    const auto slab = cue::math::scale_matrix(cue::math::float3{2.0f, 4.0f, 0.15f});
    occlusionFrame.objects[0].world = slab * cue::math::translation_matrix(cue::math::float3{-1.15f, 0.0f, 0.0f});
    occlusionFrame.objects[1].world = cue::math::scale_matrix(cue::math::float3{0.2f, 0.2f, 0.2f}) *
        cue::math::translation_matrix(cue::math::float3{0.0f, 0.0f, -1.0f});
    auto rightSlab = occlusionFrame.objects[0];
    rightSlab.world = slab * cue::math::translation_matrix(cue::math::float3{1.15f, 0.0f, 0.0f});
    occlusionFrame.objects.push_back(std::move(rightSlab));
    CHECK(renderer->publish_frame(96, occlusionFrame, occlusionViews).has_value() && record(96));
    const auto gapGpu = capture.color_pixels();
    occlusionViews.useGpuOcclusionCulling = false;
    CHECK(renderer->publish_frame(97, occlusionFrame, occlusionViews).has_value() && record(97));
    const auto gapOff = capture.color_pixels();
    const auto gapCenter = capture.center();
    CHECK(gapCenter.has_value() && *gapCenter.try_value() == gameEdgeColor);
    CHECK(gapGpu.has_value() && gapOff.has_value() && *gapGpu.try_value() == *gapOff.try_value());

    // 細い隙間から二つの候補が見える同じセルを作り、粗い判定でも画素を落とさないことを調べる
    auto cellNeighbor = occlusionFrame.objects[1];
    cellNeighbor.world.values[3][0] += 0.04f;
    occlusionFrame.objects.push_back(std::move(cellNeighbor));
    occlusionViews.useGpuOcclusionCulling = true;
    CHECK(renderer->publish_frame(98, occlusionFrame, occlusionViews).has_value() && record(98));
    const auto sceneBeforeCells = capture.color_pixels();
    const auto gameBeforeCells = secondary.color_pixels();
    occlusionViews.useGpuCellOcclusionCulling = true;
    CHECK(renderer->publish_frame(99, occlusionFrame, occlusionViews).has_value() && record(99));
    const auto sceneAfterCells = capture.color_pixels();
    const auto gameAfterCells = secondary.color_pixels();
    CHECK(sceneBeforeCells.has_value() && sceneAfterCells.has_value() &&
          *sceneBeforeCells.try_value() == *sceneAfterCells.try_value());
    CHECK(gameBeforeCells.has_value() && gameAfterCells.has_value() &&
          *gameBeforeCells.try_value() == *gameAfterCells.try_value());
    capture.readsCommandCount = false;
    secondary.readsCommandCount = false;

    // 回収キューへ移動しても予約は維持し、資源を破棄した後だけ次の転送に使える
    const auto smallBudget = std::make_shared<cue::dx12::SceneUploadBudget>(128);
    auto pendingRelease = cue::dx12::SceneUploadReservation::create(smallBudget, 96);
    CHECK(pendingRelease.has_value());
    auto queuedReservation = pendingRelease.take_value();
    const auto blocked = cue::dx12::SceneUploadReservation::create(smallBudget, 64);
    CHECK(!blocked.has_value() && blocked.try_error()->operation == cue::dx12::k_sceneUploadBudgetBusy);
    queuedReservation.shrink(0);
    CHECK(cue::dx12::SceneUploadReservation::create(smallBudget, 64).has_value());

    // クラスタのリストは横方向だけでなく奥行きも選別する
    cue::RenderCameraData gridCamera{cue::math::float4x4{}, cue::math::degrees_to_radians(60.0f), 0.1f, 100.0f};
    cue::dx12::ClusterLightParameters gridParameters;
    constexpr cue::SceneClusterGrid k_defaultGrid;
    constexpr cue::SceneClusterGrid k_customGrid{20, 11, 24};
    CHECK(!cue::dx12::get_cluster_parameters(gridCamera, 1280, 720, {20, 0, 24}, gridParameters));
    CHECK(cue::dx12::get_cluster_parameters(gridCamera, 1280, 720, k_customGrid, gridParameters));
    const std::array gridLights = {
        cue::RenderPointLight{{0.0f, 0.0f, -3.0f}, 0.25f},
        cue::RenderPointLight{{0.0f, 0.0f, -50.0f}, 0.25f},
        cue::RenderPointLight{{3.0f, 0.0f, -3.0f}, 0.25f}};
    const auto grid = cue::dx12::build_cluster_light_grid(gridCamera, 1280.0f / 720.0f, gridParameters, gridLights);
    const auto depthIndex = static_cast<std::uint32_t>(
        (std::log2(3.0f) - gridParameters.logNear) * gridParameters.logDepthScale);
    const auto gridIndex = (depthIndex * k_customGrid.rows + k_customGrid.rows / 2) * k_customGrid.columns +
        k_customGrid.columns / 2;
    CHECK(grid.ranges.size() == k_customGrid.count());
    const auto &centerGrid = grid.ranges[gridIndex];
    CHECK(centerGrid.count == 1 && grid.indices[centerGrid.first] == 0);

    // 右上タイルの角をかすめるライトを比較する。各軸の範囲だけが重なるライトは候補から外す
    const cue::RenderCameraData tileCamera{cue::math::float4x4{}, cue::math::degrees_to_radians(90.0f), 1.0f, 2.0f};
    cue::dx12::ClusterLightParameters tileParameters;
    CHECK(cue::dx12::get_cluster_parameters(tileCamera, 1280, 1280, {2, 2, 1}, tileParameters));
    const std::array tileLights = {cue::RenderPointLight{{-0.4f, -0.4f, -1.5f}, 0.5f},
                                   cue::RenderPointLight{{-0.3f, -0.3f, -1.5f}, 0.5f},
                                   cue::RenderPointLight{{-0.5f, 0.3f, -1.5f}, 0.5f}};
    const auto tileGrid = cue::dx12::build_cluster_light_grid(tileCamera, 1.0f, tileParameters, tileLights);
    const auto &topRight = tileGrid.ranges[1];
    CHECK(topRight.count == 2 && tileGrid.indices[topRight.first] == 1 && tileGrid.indices[topRight.first + 1] == 2);

    // 有限精度で Far を外包できない投影は、境界付近でライトが欠落しないように最終 Slice だけ全件評価する
    auto longClipCamera = tileCamera;
    longClipCamera.nearClip = 0.01f;
    longClipCamera.farClip = 100'000.0f;
    CHECK(cue::dx12::get_cluster_parameters(longClipCamera, 1280, 1280, {2, 2, 24}, tileParameters));
    const auto longClipGrid = cue::dx12::build_cluster_light_grid(longClipCamera, 1.0f, tileParameters, tileLights);
    CHECK(longClipGrid.ranges.front().count == 0 && longClipGrid.ranges.back().count == cue::dx12::k_clusterOverflow);

    // 大きい一覧でも元の 32 bit Index を返し、密なクラスタは空のクラスタの容量を使える
    constexpr auto k_manyPointLights = 5'000u;
    std::vector<cue::RenderPointLight> manyPointLights(
        k_manyPointLights, {{10'000.0f, 0.0f, -3.0f}, 0.25f});
    manyPointLights.back() = gridLights.front();
    const auto sparseGrid =
        cue::dx12::build_cluster_light_grid(gridCamera, 1280.0f / 720.0f, gridParameters, manyPointLights);
    const auto &sparseCenter = sparseGrid.ranges[gridIndex];
    CHECK(sparseCenter.count == 1 && sparseGrid.indices[sparseCenter.first] == k_manyPointLights - 1);
    std::ranges::fill(manyPointLights, gridLights.front());
    const auto denseGrid =
        cue::dx12::build_cluster_light_grid(gridCamera, 1280.0f / 720.0f, gridParameters, manyPointLights);
    const auto &denseCenter = denseGrid.ranges[gridIndex];
    CHECK(denseCenter.count == k_manyPointLights);
    CHECK(denseGrid.indices[denseCenter.first] == 0);
    CHECK(denseGrid.indices[denseCenter.first + denseCenter.count - 1] == k_manyPointLights - 1);

    // 全体予算を超える場合だけ全件評価へ戻す。入る範囲では元の順序と件数を維持する
    std::ranges::fill(manyPointLights, cue::RenderPointLight{{0.0f, 0.0f, -3.0f}, 1000.0f});
    const auto overBudget =
        cue::dx12::build_cluster_light_grid(gridCamera, 1280.0f / 720.0f, gridParameters, manyPointLights);
    CHECK(overBudget.indices.size() <= cue::dx12::cluster_light_index_capacity(manyPointLights.size(), k_customGrid));
    CHECK(std::ranges::any_of(overBudget.ranges, [](const auto &a_range)
    {
        return a_range.count == cue::dx12::k_clusterOverflow;
    }));

    // 両 View の Material を変えて描画し、Forward と Clustered Forward の全画素を比較する
    std::array clusterMaterials = {
        cue::SceneMaterialDesc{"cluster-diffuse", {0.38f, 0.32f, 0.18f, 1.0f}},
        cue::SceneMaterialDesc{"cluster-pbr", {0.3f, 0.24f, 0.2f, 1.0f}, {}, cue::MetallicRoughness{0.3f, 0.75f}}};
    CHECK(renderer->set_materials(clusterMaterials).has_value());
    auto clusterFrame = base;
    clusterFrame.objects.front().materialId = clusterMaterials[0].assetId;
    auto another = clusterFrame.objects.front();
    another.world.values[3][0] += 0.7f;
    another.materialId = clusterMaterials[1].assetId;
    clusterFrame.objects.push_back(std::move(another));
    clusterFrame.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.1f};
    clusterFrame.pointLights = {{{0.0f, 0.15f, 2.0f}, 3.0f, {1.0f, 0.3f, 0.05f}, 0.6f},
                                {{0.6f, 0.3f, 2.2f}, 2.0f, {0.0f, 0.65f, 1.0f}, 0.5f},
                                {{-6.0f, 3.0f, -10.0f}, 0.5f, {1.0f, 1.0f, 1.0f}, 1.0f}};
    cue::SceneRenderViews clusterViews{true, true, sideView};
    clusterViews.clusterGrid.depthSlices = cue::k_maxSceneClusterDivisions + 1;
    const auto invalidGrid = renderer->publish_frame(120, clusterFrame, clusterViews);
    CHECK(!invalidGrid.has_value() && invalidGrid.try_error()->operation == "SceneRenderer.cluster_grid");
    clusterViews.clusterGrid = k_defaultGrid;
    CHECK(renderer->publish_frame(120, clusterFrame, clusterViews).has_value());
    clusterViews.lightingMode = cue::SceneLightingMode::ClusteredForward;
    CHECK(renderer->publish_frame(121, clusterFrame, clusterViews).has_value());
    CHECK(record(120));
    const auto forwardColor = capture.color_pixels();
    const auto forwardSecondary = secondary.color_pixels();
    CHECK(record(121));
    const auto clusteredColor = capture.color_pixels();
    const auto clusteredSecondary = secondary.color_pixels();
    CHECK(forwardColor.has_value() && clusteredColor.has_value() &&
          *forwardColor.try_value() == *clusteredColor.try_value());
    CHECK(forwardSecondary.has_value() && clusteredSecondary.has_value() &&
          *forwardSecondary.try_value() == *clusteredSecondary.try_value());

    // 異なる Camera で同じライトを照合し、常駐している同じ Graph で GBuffer に切り替える
    CHECK(*clusteredColor.try_value() != *clusteredSecondary.try_value());
    const auto clusteredSceneDepth = capture.center_depth();
    const auto clusteredGameDepth = secondary.center_depth();
    const auto deferredBackground = capture.pixel(0, 0);
    capture.readsGbuffer = true;
    secondary.readsGbuffer = true;
    clusterViews.lightingMode = cue::SceneLightingMode::Deferred;
    clusterViews.clusterGrid = k_customGrid;
    CHECK(renderer->publish_frame(122, clusterFrame, clusterViews).has_value() && record(122));
    CHECK(compare_deferred_image(capture, clusteredColor, "Scene View"));
    CHECK(compare_deferred_image(secondary, clusteredSecondary, "Game View"));
    const auto deferredSceneDepth = capture.center_depth();
    const auto deferredGameDepth = secondary.center_depth();
    CHECK(clusteredSceneDepth.has_value() && deferredSceneDepth.has_value() &&
          *clusteredSceneDepth.try_value() == *deferredSceneDepth.try_value());
    CHECK(clusteredGameDepth.has_value() && deferredGameDepth.has_value() &&
          *clusteredGameDepth.try_value() == *deferredGameDepth.try_value());
    constexpr std::uint16_t k_diffuseModel = 0x3c00;
    constexpr std::uint16_t k_pbrModel = 0x4000;
    const auto sceneModel = capture.gbuffer_model();
    const auto gameModel = secondary.gbuffer_model();
    CHECK(sceneModel.has_value() && gameModel.has_value());
    CHECK((*sceneModel.try_value() == k_diffuseModel || *sceneModel.try_value() == k_pbrModel) &&
          (*gameModel.try_value() == k_diffuseModel || *gameModel.try_value() == k_pbrModel));

    // 局所的にクラスタ容量を超えた場合もライトが欠落せず、同じ GPU 枠で切り替えられる
    clusterFrame.pointLights.insert(clusterFrame.pointLights.end(), 65,
                                    {{0.3f, 0.0f, 1.5f}, 4.0f, {0.25f, 0.65f, 0.4f}, 0.002f});
    CHECK(renderer->publish_frame(123, clusterFrame, clusterViews).has_value());
    clusterViews.lightingMode = cue::SceneLightingMode::ClusteredForward;
    clusterViews.clusterGrid = k_defaultGrid;
    CHECK(renderer->publish_frame(124, clusterFrame, clusterViews).has_value());
    clusterViews.lightingMode = cue::SceneLightingMode::Forward;
    CHECK(renderer->publish_frame(125, clusterFrame, clusterViews).has_value());
    CHECK(record(123));
    const auto overflowDeferred = capture.color_pixels();
    const auto overflowDeferredGame = secondary.color_pixels();
    capture.readsGbuffer = false;
    secondary.readsGbuffer = false;
    CHECK(record(124));
    const auto overflowClustered = capture.color_pixels();
    CHECK(record(125));
    const auto overflowForward = capture.color_pixels();
    CHECK(overflowClustered.has_value() && overflowForward.has_value() &&
          *overflowClustered.try_value() == *overflowForward.try_value());
    CHECK(compare_deferred_image(capture, overflowDeferred, "Scene View overflow"));
    CHECK(compare_deferred_image(secondary, overflowDeferredGame, "Game View overflow"));

    // Modern を Deferred のみに制限し、対応 Device では同じ Graph の両 View で画素を比較する
    clusterViews.meshMode = cue::SceneMeshMode::Modern;
    CHECK(!renderer->publish_frame(126, clusterFrame, clusterViews).has_value());
    clusterViews.lightingMode = cue::SceneLightingMode::Deferred;
    if (renderer->supports_modern())
    {
        CHECK(renderer->publish_frame(126, clusterFrame, clusterViews).has_value() && record(126));
        CHECK(compare_deferred_image(capture, overflowDeferred, "Modern Scene View"));
        CHECK(compare_deferred_image(secondary, overflowDeferredGame, "Modern Game View"));
        clusterViews.indirectBuild = cue::SceneIndirectBuild::Cpu;
        CHECK(renderer->publish_frame(127, clusterFrame, clusterViews).has_value() && record(127));
        CHECK(compare_deferred_image(capture, overflowDeferred, "Modern CPU indirect Scene View"));
        CHECK(compare_deferred_image(secondary, overflowDeferredGame, "Modern CPU indirect Game View"));
    }
    else
    {
        CHECK(!renderer->publish_frame(126, clusterFrame, clusterViews).has_value());
        clusterViews.meshMode = cue::SceneMeshMode::Classic;
    }

    // 以前に描画済みの枠を空の Deferred Frame に再利用し、前回の Model が背景に残らないことを確認する
    clusterFrame.objects.clear();
    clusterViews.lightingMode = cue::SceneLightingMode::Deferred;
    capture.readsGbuffer = true;
    secondary.readsGbuffer = true;
    CHECK(renderer->publish_frame(128, clusterFrame, clusterViews).has_value() && record(128));
    const auto emptyScene = capture.center();
    const auto emptyGame = secondary.center();
    const auto emptySceneModel = capture.gbuffer_model();
    const auto emptyGameModel = secondary.gbuffer_model();
    CHECK(deferredBackground.has_value() && emptyScene.has_value() && emptyGame.has_value() &&
          *emptyScene.try_value() == *deferredBackground.try_value() &&
          *emptyGame.try_value() == *deferredBackground.try_value());
    CHECK(emptySceneModel.has_value() && emptyGameModel.has_value() && *emptySceneModel.try_value() == 0 &&
          *emptyGameModel.try_value() == 0);

    {
        // 同じ面に届く複数種類のライトを合成し、順序の変更、追加、削除後の実画素を確認する
        auto mixed = lit;
        mixed.pointLights[0].range = 4.0f;
        const cue::RenderDirectionalLight green{{-0.6f, 0.0f, -0.8f}, 0.25f, {0.0f, 1.0f, 0.0f}};
        const cue::RenderDirectionalLight blue{{-0.8f, 0.0f, -0.6f}, 0.25f, {0.0f, 0.0f, 1.0f}};
        mixed.directionalLights = {green, blue};
        cue::SceneRenderViews mixedViews{true, true, sideView};
        mixedViews.useIncrementalUploads = true;
        capture.readsGbuffer = false;
        secondary.readsGbuffer = false;
        capture.shouldCapture = true;
        secondary.shouldCapture = true;
        auto nextLightFrame = std::uint64_t{129};
        const auto renderLightFrame = [&]
        {
            const auto frame = nextLightFrame++;
            return renderer->publish_frame(frame, mixed, mixedViews).has_value() && record(frame);
        };
        const auto verify_addition = [](const auto &a_mixed, const auto &a_pointOnly, const auto &a_ambient)
        {
            return a_mixed.has_value() && a_pointOnly.has_value() && a_ambient.has_value() &&
                (*a_mixed.try_value())[0] == (*a_pointOnly.try_value())[0] &&
                (*a_mixed.try_value())[1] > (*a_ambient.try_value())[1] + 12 &&
                (*a_mixed.try_value())[2] > (*a_ambient.try_value())[2] + 12;
        };
        CHECK(renderLightFrame());
        const auto combinedPrimary = capture.center();
        const auto combinedSecondary = secondary.center();
        CHECK(verify_addition(combinedPrimary, litPrimary, ambientPrimary));
        CHECK(verify_addition(combinedSecondary, litSecondary, ambientSecondary));
        std::ranges::reverse(mixed.directionalLights);
        CHECK(renderLightFrame());
        const auto reversedPrimary = capture.center();
        const auto reversedSecondary = secondary.center();
        CHECK(reversedPrimary.has_value() && *reversedPrimary.try_value() == *combinedPrimary.try_value());
        CHECK(reversedSecondary.has_value() && *reversedSecondary.try_value() == *combinedSecondary.try_value());

        mixed.directionalLights.push_back(green);
        CHECK(renderLightFrame());
        const auto repeatedGreen = capture.center();
        CHECK(repeatedGreen.has_value() && (*repeatedGreen.try_value())[1] > (*combinedPrimary.try_value())[1] + 12 &&
              (*repeatedGreen.try_value())[0] == (*combinedPrimary.try_value())[0] &&
              (*repeatedGreen.try_value())[2] == (*combinedPrimary.try_value())[2]);

        mixed.directionalLights[0].direction = {};
        CHECK(!renderer->publish_frame(nextLightFrame, mixed, mixedViews).has_value());
        mixed.directionalLights.assign(cue::k_maxRenderDirectionalLights + 1, blue);
        CHECK(!renderer->publish_frame(nextLightFrame, mixed, mixedViews).has_value());
        mixed.directionalLights.clear();
        CHECK(renderLightFrame());
        const auto pointRestored = capture.center();
        CHECK(pointRestored.has_value() && *pointRestored.try_value() == *litPrimary.try_value());

        // 旧上限より後ろにあるライトだけを当て、GPU Buffer の拡張とクラスタからの参照を確認する
        const auto point = mixed.pointLights.front();
        mixed.pointLights.assign(k_manyPointLights, {{10'000.0f, 0.0f, -3.0f}, 0.25f});
        mixed.pointLights.back() = point;
        mixedViews.lightingMode = cue::SceneLightingMode::ClusteredForward;
        CHECK(renderLightFrame());
        const auto manyPrimary = capture.center();
        const auto manySecondary = secondary.center();
        CHECK(manyPrimary.has_value() && *manyPrimary.try_value() == *litPrimary.try_value());
        CHECK(manySecondary.has_value() && *manySecondary.try_value() == *litSecondary.try_value());
        mixedViews.lightingMode = cue::SceneLightingMode::Forward;

        // 鏡面反射だけの Material でも、点光源が 0 件の時点で平行光源の視線依存の寄与を加える
        const std::array directionalPbr = {cue::SceneMaterialDesc{
            "directional-metal", {0.35f, 0.35f, 0.35f, 1.0f}, {}, cue::MetallicRoughness{1.0f, 0.65f}}};
        CHECK(renderer->set_materials(directionalPbr).has_value());
        mixed.objects[0].baseColorOverride.reset();
        mixed.objects[0].materialId = directionalPbr[0].assetId;
        mixed.pointLights.clear();
        CHECK(renderLightFrame());
        const auto unlitMetal = secondary.center();
        mixed.directionalLights = {{{0.0f, 0.0f, -1.0f}, 0.7f, {1.0f, 0.0f, 0.0f}}};
        CHECK(renderLightFrame());
        const auto litMetal = secondary.center();
        CHECK(unlitMetal.has_value() && litMetal.has_value() &&
              (*litMetal.try_value())[0] > (*unlitMetal.try_value())[0] + 20 &&
              (*litMetal.try_value())[1] == (*unlitMetal.try_value())[1]);
    }

    {
        // カメラ外の Cube を別の平行光源で照らし、中央の受光面にその影だけが残ることを調べる
        auto receiver = base;
        receiver.objects[0].world = cue::math::scale_matrix(cue::math::float3{5.0f, 3.0f, 0.2f}) *
            cue::math::translation_matrix(cue::math::float3{0.0f, 0.0f, -1.0f});
        receiver.objects[0].baseColorOverride = std::array{1.0f, 1.0f, 1.0f, 1.0f};
        receiver.ambientLight = cue::RenderAmbientLight{{1.0f, 1.0f, 1.0f}, 0.1f};
        receiver.pointLights = {{{0.0f, 0.0f, 2.0f}, 5.0f, {0.0f, 1.0f, 0.0f}, 0.5f}};
        constexpr float k_diagonal = 0.70710678f;
        receiver.directionalLights = {{{0.0f, 0.0f, -1.0f}, 0.25f, {0.0f, 0.0f, 1.0f}},
                                      {{k_diagonal, 0.0f, -k_diagonal}, 0.8f, {1.0f, 0.0f, 0.0f}}};
        cue::math::floatTransform offsetCamera = cameraTransform;
        offsetCamera.position.x = 0.2f;
        auto offsetView = cue::math::view_from_transform(offsetCamera);
        CHECK(offsetView.has_value());
        cue::SceneRenderViews shadowViews{true, true, cue::RenderCameraData{offsetView.take_value()}};
        shadowViews.frustumCulling = cue::SceneFrustumCulling::Cpu;
        shadowViews.useIncrementalUploads = true;
        const auto renderShadowFrame = [&](std::uint64_t a_frame, const cue::SceneRenderSnapshot &a_snapshot)
        {
            return renderer->publish_frame(a_frame, a_snapshot, shadowViews).has_value() && record(a_frame);
        };
        CHECK(renderShadowFrame(136, receiver));
        const auto receiverScene = capture.color_pixels();
        const auto receiverGame = secondary.color_pixels();

        auto shadow = receiver;
        shadow.objects.push_back({cue::math::scale_matrix(cue::math::float3{0.65f, 0.65f, 0.65f}) *
            cue::math::translation_matrix(cue::math::float3{-2.2f, 0.0f, 1.3f}), std::string(cue::k_cubeMeshId)});
        CHECK(renderShadowFrame(137, shadow));
        const auto unshadowedScene = capture.color_pixels();
        const auto unshadowedGame = secondary.color_pixels();
        CHECK(receiverScene.has_value() && unshadowedScene.has_value() &&
              *receiverScene.try_value() == *unshadowedScene.try_value());
        CHECK(receiverGame.has_value() && unshadowedGame.has_value() &&
              *receiverGame.try_value() == *unshadowedGame.try_value());
        const auto unshadowedSceneCenter = capture.center();
        const auto unshadowedGameCenter = secondary.center();
        const auto litSide = capture.pixel(3 * capture.width / 4, capture.height / 2);

        // 先頭以外の平行光源だけを遮り、環境光・点光源・別の平行光源の寄与を保つ
        shadow.directionalLights[1].castsShadow = 1;
        CHECK(renderShadowFrame(138, shadow));
        const auto onSceneCenter = capture.center();
        const auto onGameCenter = secondary.center();
        const auto shadowsRedOnly = [](const auto &a_off, const auto &a_on)
        {
            return a_off.has_value() && a_on.has_value() && (*a_off.try_value())[0] > (*a_on.try_value())[0] + 30 &&
                (*a_on.try_value())[0] > 0 && (*a_off.try_value())[1] == (*a_on.try_value())[1] &&
                (*a_off.try_value())[2] == (*a_on.try_value())[2];
        };
        CHECK(shadowsRedOnly(unshadowedSceneCenter, onSceneCenter) &&
              shadowsRedOnly(unshadowedGameCenter, onGameCenter));
        const auto shadowSide = capture.pixel(3 * capture.width / 4, capture.height / 2);
        CHECK(litSide.has_value() && shadowSide.has_value() && *litSide.try_value() == *shadowSide.try_value());

        // 同じ Graph で Clustered Forward に切り替え、光の方向を変えても旧い影を残さない
        shadowViews.lightingMode = cue::SceneLightingMode::ClusteredForward;
        CHECK(renderShadowFrame(139, shadow));
        const auto clusteredCenter = capture.center();
        CHECK(clusteredCenter.has_value() && *clusteredCenter.try_value() == *onSceneCenter.try_value());
        shadow.directionalLights[1].direction.x = -k_diagonal;
        CHECK(renderShadowFrame(140, shadow));
        const auto turnedCenter = capture.center();
        CHECK(turnedCenter.has_value() && *turnedCenter.try_value() == *unshadowedSceneCenter.try_value());

        // 影を記録した GPU 枠を再利用しても、無効化すると両 View が元の画素へ戻る
        shadow.directionalLights = receiver.directionalLights;
        CHECK(renderShadowFrame(141, shadow));
        const auto restoredScene = capture.color_pixels();
        const auto restoredGame = secondary.color_pixels();
        CHECK(restoredScene.has_value() && *restoredScene.try_value() == *unshadowedScene.try_value());
        CHECK(restoredGame.has_value() && *restoredGame.try_value() == *unshadowedGame.try_value());
    }

    CHECK(verify_debug_messages(*device->device()));
    CHECK(graph->shutdown().has_value());
    graph.reset();
    secondary.readback.reset();
    secondary.depthReadback.reset();
    secondary.countReadback.reset();
    secondary.gbufferReadback.reset();
    capture.readback.reset();
    capture.depthReadback.reset();
    capture.countReadback.reset();
    capture.gbufferReadback.reset();
    CHECK(renderer->shutdown().has_value());
    renderer.reset();
    {
        // Adapter の Tier に応じた Editor の上限を確認し、最後の Slot を実際に Sample する
        const auto info = device->query_info();
        CHECK(info.has_value());
        const auto capacity = info.try_value()->resourceBindingTier.value_or(0) >= 2
            ? k_editorTextureSlots : k_usableTextureSlots;
        auto editorRenderer = cue::create_scene_renderer(*backend, cue::k_textureDataByteLimit);
        CHECK(editorRenderer.has_value());
        renderer = editorRenderer.take_value();
        CHECK(renderer->set_materials(std::span{manyMaterials}.first(capacity)).has_value());
        const auto overflow = renderer->set_materials(std::span{manyMaterials}.first(capacity + 1));
        CHECK(!overflow.has_value() && overflow.try_error()->operation == "DX12TexturePool.capacity");

        graphResult = createGraph();
        CHECK(graphResult.has_value());
        graph = graphResult.take_value();
        auto preview = base;
        preview.objects[0].materialId = manyMaterials[capacity - 1].assetId;
        CHECK(draw(0, std::move(preview)));
        const auto pixel = capture.center();
        CHECK(pixel.has_value() && *pixel.try_value() == markedTexel);
        CHECK(verify_debug_messages(*device->device()));
        CHECK(graph->shutdown().has_value());
        graph.reset();
        capture.readback.reset();
        capture.depthReadback.reset();
        capture.countReadback.reset();
        CHECK(renderer->shutdown().has_value());
        renderer.reset();
    }
    {
        // 起動 Scene が Cube を要求しない場合は、Project Mesh だけを登録・公開できる
        auto withoutCube = cue::create_scene_renderer(*backend, nullptr);
        CHECK(withoutCube.has_value());
        auto &projectRenderer = **withoutCube.try_value();
        const auto rejected = projectRenderer.publish_frame(0, base);
        CHECK(!rejected.has_value() &&
              rejected.try_error()->operation == "SceneRenderer.mesh_id:" + std::string(cue::k_cubeMeshId));
        imported.objects[0].materialId.reset();
        CHECK(projectRenderer.set_meshes(models).has_value());
        CHECK(projectRenderer.publish_frame(0, imported).has_value());
        CHECK(projectRenderer.shutdown().has_value());
    }
    {
        // 起動 Scene 側が解決した Geometry を使う経路でも、同じ固定 ID として公開できる
        auto supplied = cue::create_scene_renderer(*backend, models[0].mesh.get());
        CHECK(supplied.has_value());
        CHECK((*supplied.try_value())->publish_frame(0, base).has_value());
        CHECK((*supplied.try_value())->shutdown().has_value());
    }
    {
        // Default Heap の予約サイズ一枚分だけを許し、超過時は旧 Material 世代を公開し続ける
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = texture->data.width;
        description.Height = texture->data.height;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        description.SampleDesc.Count = 1;
        const auto allocation = device->device()->GetResourceAllocationInfo(0, 1, &description);
        CHECK(allocation.SizeInBytes > 0);
        auto limited = cue::create_scene_renderer(*backend, models[0].mesh.get(), allocation.SizeInBytes);
        CHECK(limited.has_value());
        auto &budgeted = **limited.try_value();
        const std::array first = {cue::SceneMaterialDesc{"budget-first", {1, 1, 1, 1}, texture}};
        auto secondTexture = std::make_shared<cue::TextureResource>(*texture);
        secondTexture->assetId = "df4ba7dc-689d-48cd-8541-10174c14217e";
        const std::array second = {cue::SceneMaterialDesc{"budget-second", {1, 1, 1, 1}, secondTexture}};
        const std::array tooMany = {first[0], second[0]};
        CHECK(budgeted.set_materials(first).has_value());
        const auto beforeBudget = cue::dx12::scene_asset_transfer_counts(budgeted);
        const auto denied = budgeted.set_materials(tooMany);
        CHECK(!denied.has_value() && denied.try_error()->operation == cue::k_textureBudgetError);
        CHECK(check_transfer_delta(budgeted, beforeBudget, 0, 0));
        auto retainedFrame = base;
        retainedFrame.objects[0].materialId = first[0].assetId;
        CHECK(budgeted.publish_frame(0, retainedFrame).has_value());
        // 未参照 Cache は新世代から退避し、公開済み Frame の旧 Table は描画完了まで残す
        CHECK(budgeted.set_materials(second).has_value());
        CHECK(!budgeted.publish_frame(1, retainedFrame).has_value());
        const auto beforeReload = cue::dx12::scene_asset_transfer_counts(budgeted);
        CHECK(budgeted.set_materials(first).has_value());
        CHECK(check_transfer_delta(budgeted, beforeReload, 1, 1));
        CHECK(budgeted.discard_pending().has_value() && budgeted.shutdown().has_value());
    }
    {
        // 予算 0 の製品構成でも Texture を持たない Scene を生成・公開できる
        auto untextured = cue::create_scene_renderer(*backend, models[0].mesh.get(), 0);
        CHECK(untextured.has_value());
        CHECK((*untextured.try_value())->publish_frame(0, base).has_value());
        const std::array textured = {cue::SceneMaterialDesc{"budget-zero", {1, 1, 1, 1}, texture}};
        const auto denied = (*untextured.try_value())->set_materials(textured);
        CHECK(!denied.has_value() && denied.try_error()->operation == cue::k_textureBudgetError);
        CHECK((*untextured.try_value())->shutdown().has_value());
    }
    CHECK(backend->shutdown().has_value());
    return true;
}
} // namespace

/// @brief 本番 Backend / MeshPass / FrameGraph の接続を WARP の Readback で検証する
int wmain(int a_count, wchar_t **a_args)
{
    if (a_count == 1)
        return verify_scene_renderer(nullptr) ? 0 : 1;
    if (a_count != 2)
        return 2;
    if (std::wstring_view{a_args[1]} == L"--scene-renderer-hardware")
    {
        return verify_scene_renderer(nullptr, RendererTest::Full,
                                     cue::dx12::AdapterSelection::HardwarePreferred) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--spotlight")
    {
        return verify_scene_renderer(nullptr, RendererTest::SpotLights) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--spotlight-hardware")
    {
        return verify_scene_renderer(nullptr, RendererTest::SpotLights,
                                     cue::dx12::AdapterSelection::HardwarePreferred) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--point-shadow")
    {
        return verify_scene_renderer(nullptr, RendererTest::PointShadows) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--point-shadow-hardware")
    {
        return verify_scene_renderer(nullptr, RendererTest::PointShadows,
                                     cue::dx12::AdapterSelection::HardwarePreferred) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--diffuse-models")
    {
        return verify_scene_renderer(nullptr, RendererTest::DiffuseModels) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--alpha-mask" ||
        std::wstring_view{a_args[1]} == L"--alpha-mask-hardware")
    {
        const auto adapter = std::wstring_view{a_args[1]} == L"--alpha-mask" ?
            cue::dx12::AdapterSelection::Warp : cue::dx12::AdapterSelection::HardwarePreferred;
        return verify_scene_renderer(nullptr, RendererTest::AlphaMask, adapter) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--particles")
    {
        return verify_scene_renderer(nullptr, RendererTest::Particles) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--particles-hardware")
    {
        return verify_scene_renderer(nullptr, RendererTest::Particles,
                                     cue::dx12::AdapterSelection::HardwarePreferred) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--gpu-cells" || std::wstring_view{a_args[1]} == L"--gpu-cells-hardware")
    {
        const auto adapter = std::wstring_view{a_args[1]} == L"--gpu-cells" ?
            cue::dx12::AdapterSelection::Warp : cue::dx12::AdapterSelection::HardwarePreferred;
        return verify_scene_renderer(nullptr, RendererTest::GpuOcclusionCells, adapter) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--vignette")
    {
        return verify_scene_renderer(nullptr, RendererTest::Vignette) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--vignette-hardware")
    {
        return verify_scene_renderer(nullptr, RendererTest::Vignette,
                                     cue::dx12::AdapterSelection::HardwarePreferred) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--skeletal-animation" ||
        std::wstring_view{a_args[1]} == L"--skeletal-animation-hardware")
    {
        const auto adapter = std::wstring_view{a_args[1]} == L"--skeletal-animation" ?
            cue::dx12::AdapterSelection::Warp : cue::dx12::AdapterSelection::HardwarePreferred;
        return verify_scene_renderer(nullptr, RendererTest::SkeletalAnimation, adapter) ? 0 : 1;
    }
    if (std::wstring_view{a_args[1]} == L"--skybox" || std::wstring_view{a_args[1]} == L"--skybox-hardware")
    {
        const auto adapter = std::wstring_view{a_args[1]} == L"--skybox" ?
            cue::dx12::AdapterSelection::Warp : cue::dx12::AdapterSelection::HardwarePreferred;
        return verify_scene_renderer(nullptr, RendererTest::Skybox, adapter) ? 0 : 1;
    }
    auto path = cue::utf16_to_utf8(a_args[1]);
    if (!path.has_value())
        return 2;
    auto project = cue::Path::create(*path.try_value());
    if (!project.has_value())
        return 2;
    return verify_scene_renderer(project.try_value()) ? 0 : 1;
}
