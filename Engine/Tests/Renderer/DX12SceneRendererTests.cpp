#include <SceneRender/SceneRenderer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <d3d12sdklayers.h>

#include <Assets/BuiltinMesh.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12MainFrameGraph.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12SwapChain.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Math/Projection.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Project/Project.h>
#include <Scene/Scene.h>
#include <WindowsHost/SceneAssets.h>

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
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint{};
    std::uint64_t byteSize = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool readsCommandCount = false;
    bool shouldCapture = true;

    /// @brief 現在の FinalColor に対応する RowPitch と Readback Buffer を用意する
    cue::Result<void> prepare(std::uint32_t a_width, std::uint32_t a_height)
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
};

/// @brief MeshPass の後に FinalColor を読み戻す。Barrier は FrameGraph の宣言から生成する
class CapturePass final : public cue::FrameGraphPass
{
  public:
    /// @brief Test Owner が GPU 完了まで維持するコピー先を借用する
    explicit CapturePass(Capture &a_capture, bool a_isSecondary = false)
        : m_capture(a_capture), m_isSecondary(a_isSecondary)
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
        return m_capture.prepare(descriptor.try_value()->width, descriptor.try_value()->height);
    }
    /// @brief CopySource への遷移を FrameGraph へ要求する
    cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.use(m_color, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
        if (!color.has_value())
            return color;
        auto depth = a_builder.use(m_depth, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
        return depth.has_value()
                   ? a_builder.use(m_counts, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource)
                   : std::move(depth);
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
    cue::FrameGraphResourceHandle m_color;
    cue::FrameGraphResourceHandle m_depth;
    cue::FrameGraphResourceHandle m_counts;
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

/// @brief MeshPool の Cube を ExecuteIndirect で描き、位置・空 Frame・Depth・Resize の実画素を確認する
bool verify_scene_renderer(const cue::Path *a_projectFile)
{
    auto systemResult = cue::create_windows_window_system();
    CHECK(systemResult.has_value());
    auto system = systemResult.take_value();
    auto windowResult = system->create_window({"CueEngine Scene Renderer WARP Test", {64, 64}});
    CHECK(windowResult.has_value());
    auto window = windowResult.take_value();
    CHECK(window->show().has_value());
    auto handle = cue::borrow_windows_window_handle(*window);
    auto backendResult = cue::dx12::DX12Backend::create(cue::dx12::AdapterSelection::Warp);
    CHECK(handle.has_value() && backendResult.has_value());
    auto backend = backendResult.take_value();
    auto *device = dynamic_cast<cue::dx12::DX12RenderDevice *>(backend->get_render_device());
    CHECK(device);
    CHECK(backend->create_swap_chain(*handle.try_value(), {64, 64, 2, DXGI_FORMAT_R8G8B8A8_UNORM, false, false, false})
              .has_value());
    auto rendererResult = cue::create_scene_renderer(*backend);
    CHECK(rendererResult.has_value());
    auto renderer = rendererResult.take_value();
    Capture capture;
    capture.device = device->device();
    cue::dx12::DX12MainFrameGraphConfig config;
    config.clearColor = {0.02f, 0.03f, 0.04f, 1.0f};
    config.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle) -> cue::Result<void>
    {
        auto added = renderer->add_passes(a_graph);
        if (!added.has_value())
            return cue::Result<void>::failure(*added.try_error());
        auto copied = a_graph.add_pass(std::make_unique<CapturePass>(capture));
        return copied.has_value() ? cue::Result<void>::success() : cue::Result<void>::failure(*copied.try_error());
    };
    auto graphResult = cue::dx12::DX12MainFrameGraph::create(*backend->get_resource_context(),
                                                             *backend->get_swap_chain(), std::move(config));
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
    // 未記録 Frame は旧 Mesh を借用でき、新しい Frame は退役した ID を拒否する
    CHECK(renderer->set_assets({}, {}).has_value());
    CHECK(!renderer->publish_frame(15, imported).has_value());
    CHECK(record(14));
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
    CHECK(renderer->publish_frame(17, streamedFrame).has_value());

    // Texture を現行世代から外しても、公開済み Frame は旧世代の実画素を参照できる
    CHECK(renderer->begin_material_update({}).has_value());
    CHECK(waitForTextureCopy());
    const auto removedTexture = renderer->poll_material_update();
    CHECK(removedTexture.has_value() && *removedTexture.try_value());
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
    Capture secondary;
    secondary.device = device->device();
    cue::dx12::DX12MainFrameGraphConfig dualConfig;
    dualConfig.clearColor = {0.02f, 0.03f, 0.04f, 1.0f};
    dualConfig.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
    {
        auto added = renderer->add_passes(a_graph, {true, false, true});
        if (!added.has_value())
        {
            return added;
        }
        added = a_graph.add_pass(std::make_unique<CapturePass>(capture));
        if (!added.has_value())
        {
            return added;
        }
        return a_graph.add_pass(std::make_unique<CapturePass>(secondary, true));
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

    CHECK(verify_debug_messages(*device->device()));
    CHECK(graph->shutdown().has_value());
    graph.reset();
    secondary.readback.reset();
    secondary.depthReadback.reset();
    secondary.countReadback.reset();
    capture.readback.reset();
    capture.depthReadback.reset();
    capture.countReadback.reset();
    CHECK(renderer->shutdown().has_value());
    renderer.reset();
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
    auto path = cue::utf16_to_utf8(a_args[1]);
    if (!path.has_value())
        return 2;
    auto project = cue::Path::create(*path.try_value());
    if (!project.has_value())
        return 2;
    return verify_scene_renderer(project.try_value()) ? 0 : 1;
}
