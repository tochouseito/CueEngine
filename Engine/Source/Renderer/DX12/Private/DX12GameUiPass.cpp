#include "DX12GameUiPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <Windows.h>

#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <Foundation/Windows/UtfConversion.h>

#include "DX12SceneMaterials.h"
#include "GameUiText.h"

namespace cue::dx12
{
namespace
{
constexpr std::size_t k_pixelCount = 960 * 540;

/// @brief 縦横比を描画先に合わせる。既存のフレーム別 Upload 容量内で UI の画素密度を揃える
std::array<std::uint32_t, 2> canvas_size(std::uint32_t a_width, std::uint32_t a_height)
{
    const double aspect = static_cast<double>((std::max)(1u, a_width)) / (std::max)(1u, a_height);
    const auto width = static_cast<std::uint32_t>(std::clamp(std::sqrt(k_pixelCount * aspect), 1.0, 16384.0));
    const auto height = (std::min)(k_pixelCount / width,
        static_cast<std::size_t>(std::clamp(std::round(width / aspect), 1.0, 16384.0)));
    return {width, static_cast<std::uint32_t>(height)};
}
constexpr std::size_t k_gpuSlots = 64;

/// @brief 生成した DC と描画資源を一度の Rasterize 内だけ所有する
struct Bitmap final
{
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = nullptr;
    HFONT font = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    HGDIOBJ oldFont = nullptr;
    std::array<HBRUSH, 3> brushes{};

    /// @brief 選択を復元してから Bitmap と Font を破棄する
    ~Bitmap()
    {
        if (dc)
        {
            GdiFlush();
        }
        if (oldFont && oldFont != HGDI_ERROR)
        {
            SelectObject(dc, oldFont);
        }
        if (oldBitmap && oldBitmap != HGDI_ERROR)
        {
            SelectObject(dc, oldBitmap);
        }
        for (auto brush : brushes)
        {
            if (brush)
            {
                DeleteObject(brush);
            }
        }
        if (font)
        {
            DeleteObject(font);
        }
        if (bitmap)
        {
            DeleteObject(bitmap);
        }
        if (dc)
        {
            DeleteDC(dc);
        }
    }
};

/// @brief Windows の Unicode 文字描画で、透明な画素を 0 とする RGB Bitmap を組み立てる
Result<void> rasterize(std::span<const GameUiWidget> a_widgets, std::vector<std::uint32_t> &a_pixels, GameUiText &a_text,
                       const std::array<std::uint32_t, 2> &a_size)
{
    const auto [canvasWidth, canvasHeight] = a_size;
    const auto count = static_cast<std::size_t>(canvasWidth) * canvasHeight;
    Bitmap target;
    if (!target.dc)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.create_dc", GetLastError()});
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = canvasWidth;
    info.bmiHeader.biHeight = -static_cast<LONG>(canvasHeight);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    target.bitmap = CreateDIBSection(target.dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    target.font = CreateFontW(-23, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                              L"Segoe UI");
    target.brushes = {CreateSolidBrush(RGB(19, 34, 51)), CreateSolidBrush(RGB(37, 88, 115)),
                      CreateSolidBrush(RGB(70, 202, 167))};
    if (!target.bitmap || !bits || !target.font || !std::ranges::all_of(target.brushes, [](HBRUSH a_brush)
        { return a_brush != nullptr; }))
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.create_bitmap", GetLastError()});
    }
    target.oldBitmap = SelectObject(target.dc, target.bitmap);
    target.oldFont = SelectObject(target.dc, target.font);
    if (!target.oldBitmap || target.oldBitmap == HGDI_ERROR || !target.oldFont || target.oldFont == HGDI_ERROR)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.select_bitmap", GetLastError()});
    }
    auto *pixels = static_cast<std::uint32_t *>(bits);
    std::fill_n(pixels, count, 0u);
    SetBkMode(target.dc, TRANSPARENT);
    SetTextColor(target.dc, RGB(245, 249, 252));
    // 先に登録したボタンを前面に描き、重なった時の押下優先順と一致させる
    for (auto item = a_widgets.rbegin(); item != a_widgets.rend(); ++item)
    {
        const auto &widget = *item;
        if (widget.kind == GameUiKind::Image)
        {
            continue;
        }
        const auto &[x, y, width, height] = widget.rect;
        RECT rect{static_cast<LONG>(x * canvasWidth), static_cast<LONG>(y * canvasHeight),
                  static_cast<LONG>((x + width) * canvasWidth), static_cast<LONG>((y + height) * canvasHeight)};
        if (rect.left >= rect.right || rect.top >= rect.bottom)
        {
            continue;
        }
        if (!FillRect(target.dc, &rect, target.brushes[widget.isHovered ? 1 : 0]))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.background", GetLastError()});
        }
        if (widget.kind == GameUiKind::Bar || widget.kind == GameUiKind::Slider)
        {
            RECT fill = rect;
            fill.right = fill.left + static_cast<LONG>((fill.right - fill.left) * widget.fraction);
            if (fill.right > fill.left && !FillRect(target.dc, &fill, target.brushes[2]))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.bar", GetLastError()});
            }
        }
        if (widget.kind == GameUiKind::Checkbox)
        {
            const LONG size = (std::min)(rect.right - rect.left, rect.bottom - rect.top);
            RECT box{rect.left, rect.top, rect.left + size, rect.top + size};
            if (!FillRect(target.dc, &box, target.brushes[widget.fraction >= 0.5f ? 2 : 1]))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.checkbox", GetLastError()});
            }
            rect.left = box.right;
        }
        if (widget.kind != GameUiKind::Bar && !widget.text.empty())
        {
            auto converted = utf8_to_utf16(widget.text);
            if (!converted.has_value())
            {
                return Result<void>::failure(*converted.try_error());
            }
            rect.left += 8;
            rect.right -= 8;
            if (rect.right > rect.left)
            {
                // GDI の背景を確定してから CPU 側のグリフを重ねる。旧 SDK のフォント未配置時は従来の描画を維持する
                if (GdiFlush() && a_text.draw({pixels, count}, canvasWidth, rect.left, rect.top, rect.right,
                        rect.bottom, widget.text, widget.kind == GameUiKind::Button))
                {
                    continue;
                }
                const auto &label = *converted.try_value();
                const auto alignment = widget.kind == GameUiKind::Button ? DT_CENTER : DT_LEFT;
                if (!DrawTextW(target.dc, label.c_str(), static_cast<int>(label.size()), &rect,
                               DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX | alignment))
                {
                    return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.text", GetLastError()});
                }
            }
        }
    }
    // GDI のバッチが終了するまで共有 Bitmap の CPU 読み取りを始めない
    if (!GdiFlush())
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "GameUi.rasterize", GetLastError()});
    }
    a_pixels.assign(pixels, pixels + count);
    return Result<void>::success();
}

/// @brief Game View に所有 UI スナップショットを合成する
class GameUiPass final : public FrameGraphPass
{
  public:
    /// @brief Scene の確定 Frame だけを読み、Device を Graph と同じ期間だけ借用する
    GameUiPass(ID3D12Device &a_device, const char *a_color,
               std::function<std::span<const GameUiWidget>()> a_snapshot,
               std::function<const SceneMaterialSet *()> a_materials)
        : m_device(a_device), m_colorName(a_color), m_snapshot(std::move(a_snapshot)),
          m_materials(std::move(a_materials))
    {
    }

    /// @brief GPU 計測で Game UI のコストを個別に識別する
    const char *name() const noexcept override { return "GameUi"; }

    /// @brief Scene と同じ Graph の Graphics Queue で記録する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Game View の既存 Color に対応する全画面の Pipeline を作る
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture(m_colorName);
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        auto desc = a_builder.texture_desc(m_color);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }
        m_format = desc.try_value()->format;
        RootSignatureDesc root;
        root.name = "GameUi.Root";
        root.parameters = {{RootParameterType::ShaderResource, ShaderVisibility::Pixel, 0},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 0, 0, 2}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({"GameUi.VS", "Hlsl/GameUi.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob({"GameUi.PS", "Hlsl/GameUi.hlsl", "ps_main", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = "GameUi.Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_pipeline = created.take_value();
        return setup_image_pipeline(a_builder);
    }

    /// @brief 画像を通常の Scene Texture Table から直接参照する。旧 Pack の UI は従来 Pipeline を使う
    Result<void> setup_image_pipeline(FrameGraphBuilder &a_builder)
    {
        auto vertex = a_builder.create_shader_blob({"GameUi.Image.VS", "Hlsl/GameUi.hlsl", "vs_image",
                                                    ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            const auto &error = *vertex.try_error();
            return error.operation.starts_with("DX12PipelineManager.cooked_shader_missing:")
                       ? Result<void>::success()
                       : Result<void>::failure(error);
        }
        auto pixel = a_builder.create_shader_blob({"GameUi.Image.PS", "Hlsl/GameUi.hlsl", "ps_image", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        RootSignatureDesc root;
        root.name = "GameUi.Image.Root";
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 1, 0, 4},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 1}};
        root.samplers = {StaticSamplerDesc{}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = "GameUi.Image.Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        pipeline.cullMode = CullMode::None;
        pipeline.isAlphaBlendEnabled = true;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_imagePipeline = created.take_value();
        return Result<void>::success();
    }

    /// @brief Mesh 描画後の Game View Color を描画先として使用する
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_color, FrameGraphAccess::Write, FrameGraphResourceState::RenderTarget);
    }

    /// @brief 表示値の変更時だけ CPU で合成し、現在の GPU 枠から読み取る
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto widgets = m_snapshot();
        if (widgets.empty())
        {
            return Result<void>::success();
        }
        auto images = draw_images(a_context, widgets);
        if (!images.has_value() || std::ranges::all_of(widgets,
                [](const GameUiWidget &a_widget) { return a_widget.kind == GameUiKind::Image; }))
        {
            return images;
        }
        const auto size = canvas_size(a_context.width(), a_context.height());
        if (size != m_size || !std::ranges::equal(widgets, m_widgets))
        {
            if (!m_triedFont)
            {
                // 製品の作業ディレクトリは起動元に依存するので exe の配置を起点にする
                std::wstring path(32768, L'\0');
                const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
                if (length && length < path.size())
                {
                    path.resize(length);
                    const auto file = std::filesystem::path(path).parent_path() / "EngineResources" / "Fonts" /
                                      "NotoSansJP-VariableFont_wght.ttf";
                    if (!m_text.initialize(file, 20))
                    {
                        OutputDebugStringW(L"GameUi: missing Noto Sans JP, falling back to GDI.\n");
                    }
                }
                m_triedFont = true;
            }
            auto rendered = rasterize(widgets, m_pixels, m_text, size);
            if (!rendered.has_value())
            {
                return rendered;
            }
            m_widgets.assign(widgets.begin(), widgets.end());
            m_size = size;
            ++m_generation;
        }
        auto *native = dynamic_cast<DX12FrameGraphContext *>(&a_context);
        const auto index = a_context.frame_index();
        if (!native || index >= m_frames.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameUi.frame_context"});
        }
        auto &frame = m_frames[index];
        if (!frame.upload)
        {
            auto created = DX12GpuResource::create_buffer(
                m_device, {k_pixelCount * sizeof(std::uint32_t), GpuMemoryUsage::Upload}, L"CueEngine Game UI");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            frame.upload = created.take_value();
        }
        if (frame.generation != m_generation)
        {
            auto written = frame.upload->write(0, std::as_bytes(std::span{m_pixels}));
            if (!written.has_value())
            {
                return written;
            }
            frame.generation = m_generation;
        }
        auto pipeline = a_context.set_graphics_pipeline(m_pipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_context.set_render_target(m_color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        return native->record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            a_list.SetGraphicsRootShaderResourceView(0, frame.upload->resource()->GetGPUVirtualAddress());
            a_list.SetGraphicsRoot32BitConstants(1, static_cast<UINT>(size.size()), size.data(), 0);
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            a_list.DrawInstanced(3, 1, 0, 0);
            return Result<void>::success();
        });
    }

  private:
    /// @brief 画像をウィジェットの背景レイヤーへ合成する。Texture 世代は Frame の終了まで既存の描画側で保持する
    Result<void> draw_images(FrameGraphContext &a_context, std::span<const GameUiWidget> a_widgets)
    {
        const auto isImage = [](const GameUiWidget &a_widget)
        {
            return a_widget.kind == GameUiKind::Image && !a_widget.textureAssetId.empty();
        };
        if (std::ranges::none_of(a_widgets, isImage))
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<DX12FrameGraphContext *>(&a_context);
        const auto *materials = m_materials();
        if (!native || !m_imagePipeline.is_valid())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameUi.image_pipeline"});
        }
        if (!materials || !materials->textures)
        {
            return Result<void>::success();
        }
        auto pipeline = a_context.set_graphics_pipeline(m_imagePipeline);
        if (!pipeline.has_value())
        {
            return pipeline;
        }
        auto target = a_context.set_render_target(m_color);
        if (!target.has_value())
        {
            return target;
        }
        auto viewport = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        if (!viewport.has_value())
        {
            return viewport;
        }
        return native->record_external_graphics(m_format, [&](ID3D12GraphicsCommandList &a_list)
        {
            auto *heap = materials->textures->heap.Get();
            ID3D12DescriptorHeap *heaps[]{heap};
            a_list.SetDescriptorHeaps(1, heaps);
            const auto increment = m_device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            for (auto item = a_widgets.rbegin(); item != a_widgets.rend(); ++item)
            {
                if (!isImage(*item))
                {
                    continue;
                }
                const auto id = materials->ids.find(item->textureAssetId);
                if (id == materials->ids.end())
                {
                    continue;
                }
                auto texture = heap->GetGPUDescriptorHandleForHeapStart();
                texture.ptr += static_cast<UINT64>(materials->values[id->second].textureIndex) * increment;
                a_list.SetGraphicsRoot32BitConstants(0, 4, item->rect.data(), 0);
                a_list.SetGraphicsRootDescriptorTable(1, texture);
                a_list.DrawInstanced(6, 1, 0, 0);
            }
            return Result<void>::success();
        });
    }

    /// @brief Graph の各 GPU 枠は自枠が空いた境界でだけ Upload を上書きする
    struct Frame final
    {
        std::unique_ptr<DX12GpuResource> upload;
        std::uint64_t generation = 0;
    };

    ID3D12Device &m_device;
    const char *m_colorName;
    std::function<std::span<const GameUiWidget>()> m_snapshot;
    std::function<const SceneMaterialSet *()> m_materials;
    FrameGraphResourceHandle m_color;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_imagePipeline;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
    std::array<std::uint32_t, 2> m_size{};
    GameUiText m_text;
    bool m_triedFont = false;
    std::vector<GameUiWidget> m_widgets;
    std::vector<std::uint32_t> m_pixels;
    std::array<Frame, k_gpuSlots> m_frames;
    std::uint64_t m_generation = 0;
};
} // namespace

std::unique_ptr<FrameGraphPass> make_game_ui_pass(ID3D12Device &a_device, const char *a_color,
                                               std::function<std::span<const GameUiWidget>()> a_snapshot,
                                               std::function<const SceneMaterialSet *()> a_materials)
{
    return std::make_unique<GameUiPass>(a_device, a_color, std::move(a_snapshot), std::move(a_materials));
}
} // namespace cue::dx12
