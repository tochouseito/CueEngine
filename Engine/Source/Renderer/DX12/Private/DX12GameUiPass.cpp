#include "DX12GameUiPass.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

#include <Windows.h>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <Foundation/Windows/UtfConversion.h>

#include "DX12SceneMaterials.h"
#include "GameUiCanvas.h"
#include "GameUiText.h"

namespace cue::dx12
{
GameUiCanvas game_ui_canvas(std::uint32_t a_width, std::uint32_t a_height, double a_viewAspect)
{
    if (!a_width || !a_height)
    {
        return {};
    }
    // 従来と同じ論理面積を維持する。横長や縦長でも文字と余白の占める割合を変えない
    constexpr double k_logicalArea = 960.0 * 540.0;
    const double aspect = a_viewAspect > 0.0 ? a_viewAspect : double(a_width) / a_height;
    const double scaleX = a_width / std::sqrt(k_logicalArea * aspect);
    const double scaleY = a_height / std::sqrt(k_logicalArea / aspect);
    const auto pixels = [](double a_value) { return (std::max)(1, static_cast<int>(std::round(a_value))); };
    return {a_width,
            a_height,
            pixels(20 * 64 * scaleX),
            pixels(20 * 64 * scaleY),
            pixels(23 * scaleY),
            pixels(8 * scaleX),
            scaleX / scaleY};
}

namespace
{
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

/// @brief game_pointer と同じ整数座標の正規化で、境界以上となる最初の画素を返す
LONG pixel_edge(float a_position, std::uint32_t a_size)
{
    const auto edge = static_cast<LONG>(double(a_position) * a_size);
    return float(edge) / a_size < a_position ? edge + 1 : edge;
}
} // namespace

Result<void> rasterize_game_ui(std::span<const GameUiWidget> a_widgets, std::vector<std::uint32_t> &a_pixels,
                               GameUiText &a_text, const GameUiCanvas &a_canvas, bool a_mask)
{
    const auto canvasWidth = a_canvas.width;
    const auto canvasHeight = a_canvas.height;
    if (!canvasWidth || !canvasHeight || canvasWidth > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        canvasHeight > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameUi.canvas_size"});
    }
    const bool hasFont = a_text.set_pixel_size(a_canvas.fontWidth64, a_canvas.fontHeight64);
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
    target.font = CreateFontW(-a_canvas.fallbackHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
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
    SetTextColor(target.dc, a_mask ? RGB(255, 255, 255) : RGB(245, 249, 252));
    // 先に登録したボタンを前面に描き、重なった時の押下優先順と一致させる
    for (auto item = a_widgets.rbegin(); item != a_widgets.rend(); ++item)
    {
        const auto &widget = *item;
        if (widget.kind == GameUiKind::Image || widget.style)
        {
            continue;
        }
        const auto &[x, y, width, height] = widget.rect;
        RECT rect{pixel_edge(x, canvasWidth), pixel_edge(y, canvasHeight), pixel_edge(x + width, canvasWidth),
                  pixel_edge(y + height, canvasHeight)};
        if (rect.left >= rect.right || rect.top >= rect.bottom)
        {
            continue;
        }
        if (!a_mask && !FillRect(target.dc, &rect, target.brushes[widget.isHovered ? 1 : 0]))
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
            const LONG boxHeight =
                (std::min)(rect.bottom - rect.top, std::lround((rect.right - rect.left) / a_canvas.pixelAspect));
            const LONG boxWidth = (std::min)(rect.right - rect.left, std::lround(boxHeight * a_canvas.pixelAspect));
            RECT box{rect.left, rect.top, rect.left + boxWidth, rect.top + boxHeight};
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
            rect.left += a_canvas.padding;
            rect.right -= a_canvas.padding;
            if (rect.right > rect.left)
            {
                // GDI の背景を確定してから CPU 側のグリフを重ねる。旧 SDK のフォント未配置時は従来の描画を維持する
                if (hasFont && GdiFlush() &&
                    a_text.draw({pixels, count}, canvasWidth, rect.left, rect.top, rect.right, rect.bottom, widget.text,
                                widget.kind == GameUiKind::Button, a_mask))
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

namespace
{
/// @brief GameUi.hlsl の UiShape と同じ順序。従来の RGB 画素と文字の被覆率は別の SRV で参照する
struct UiInstance final
{
    std::array<float, 4> geometry{}, background{}, border{}, ink{};
    std::array<float, 4> style{0, 0, -1, 1};
    std::array<std::uint32_t, 4> info{};
};
static_assert(sizeof(UiInstance) == 96);

/// @brief テキストは単一行周辺の被覆率だけを 4 画素ずつ詰める。色と透明度は Shader で適用する
Result<void> append_text_mask(const GameUiWidget &a_widget, GameUiText &a_text, GameUiCanvas a_canvas,
                              UiInstance &a_item, std::vector<std::uint32_t> &a_pixels)
{
    const auto width = static_cast<std::uint32_t>(a_item.geometry[2]);
    const auto height = static_cast<std::uint32_t>(a_item.geometry[3]);
    const float scale = a_canvas.fontWidth64 / 1280.0f;
    const auto padding = std::lround(a_widget.style->padding * scale);
    if (a_widget.text.empty() || padding * 2 >= width || !height)
    {
        return Result<void>::success();
    }
    // 上下を同じだけ省き、リサイズ後も中央の基準線を維持する
    const auto band = (std::min)(height, 3u * static_cast<unsigned>(a_canvas.fallbackHeight));
    const auto top = (height - band) / 2;
    a_canvas.width = width;
    a_canvas.height = height - 2 * top;
    a_canvas.padding = padding;
    const auto count = static_cast<std::size_t>(width) * a_canvas.height;
    std::vector<std::uint32_t> mask(count);
    if (!a_text.set_pixel_size(a_canvas.fontWidth64, a_canvas.fontHeight64) ||
        !a_text.draw(mask, width, padding, 0, width - padding, a_canvas.height, a_widget.text,
                     a_widget.kind == GameUiKind::Button, true))
    {
        // 代替フォントも黒地に白で描き、文字の明度だけを保存する
        GameUiWidget fallback{a_widget.kind, {0, 0, 1, 1}, a_widget.text};
        auto result = rasterize_game_ui({&fallback, 1}, mask, a_text, a_canvas, true);
        if (!result.has_value())
        {
            return result;
        }
    }
    const auto offset = a_pixels.size();
    a_item.info = {3, static_cast<std::uint32_t>(offset + 1), top, a_canvas.height};
    a_pixels.resize(offset + (count + 3) / 4);
    for (std::size_t i = 0; i < count; ++i)
    {
        a_pixels[offset + i / 4] |= (mask[i] & 255u) << ((i % 4) * 8);
    }
    return Result<void>::success();
}

/// @brief 色や進捗だけの更新では、別部品の画素や文字のマスクを再送しない
bool same_ui_bitmap(const GameUiWidget &a_left, const GameUiWidget &a_right)
{
    if (!a_left.style || !a_right.style)
    {
        return a_left == a_right;
    }
    return a_left.kind == a_right.kind && a_left.rect == a_right.rect && a_left.text == a_right.text &&
           a_left.style->padding == a_right.style->padding;
}

/// @brief 表示枠ごとに入力順に対応する描画データを作る。旧部品も前後関係を保って合成する
Result<void> prepare_ui_widgets(std::span<const GameUiWidget> a_widgets, const GameUiCanvas &a_canvas,
                                GameUiText &a_text, std::vector<std::uint32_t> &a_pixels,
                                std::vector<UiInstance> &a_items, const std::vector<UiInstance> *a_reuse)
{
    if (!a_reuse && std::ranges::any_of(a_widgets, [](const GameUiWidget &a_widget)
                                        { return !a_widget.style && a_widget.kind != GameUiKind::Image; }))
    {
        auto result = rasterize_game_ui(a_widgets, a_pixels, a_text, a_canvas);
        if (!result.has_value())
        {
            return result;
        }
    }
    for (auto it = a_widgets.rbegin(); it != a_widgets.rend(); ++it)
    {
        if (it->kind == GameUiKind::Image)
        {
            continue;
        }
        const auto &[x, y, w, h] = it->rect;
        const auto left = pixel_edge(x, a_canvas.width);
        const auto top = pixel_edge(y, a_canvas.height);
        const auto width = pixel_edge(x + w, a_canvas.width) - left;
        const auto height = pixel_edge(y + h, a_canvas.height) - top;
        if (width <= 0 || height <= 0)
        {
            continue;
        }
        auto &item = a_items.emplace_back();
        item.geometry = {float(left), float(top), float(width), float(height)};
        if (!it->style)
        {
            item.info[0] = 4;
            continue;
        }
        const auto &style = *it->style;
        item.info[0] = 3;
        item.background = it->isHovered ? style.fill : style.background;
        item.border = style.border;
        item.ink = it->kind == GameUiKind::Bar ? style.fill : style.text;
        item.style = {style.borderWidth, style.radius, it->kind == GameUiKind::Bar ? it->fraction : -1, style.opacity};
        if (a_reuse)
        {
            // 同じ Canvas・部品順・矩形のときだけ以前のマスク位置が有効
            item.info = (*a_reuse)[a_items.size() - 1].info;
        }
        else if (it->kind != GameUiKind::Bar)
        {
            auto mask = append_text_mask(*it, a_text, a_canvas, item, a_pixels);
            if (!mask.has_value())
            {
                return mask;
            }
        }
    }
    return Result<void>::success();
}

struct UiBatch final
{
    std::size_t first, count;
    bool images;
};

struct UiDrawList final
{
    std::vector<UiInstance> items;
    std::vector<std::array<float, 2>> points;
    std::vector<std::size_t> images;
    std::vector<UiBatch> batches;

    /// @brief 種類が連続する区間だけをまとめ、画像と図形が交互に重なる順序を保つ
    void append(bool a_images, std::size_t a_first, std::size_t a_count)
    {
        if (!a_count)
        {
            return;
        }
        if (batches.empty() || batches.back().images != a_images)
        {
            batches.push_back({a_first, a_count, a_images});
        }
        else
        {
            batches.back().count += a_count;
        }
    }
};

/// @brief 同じレイヤーでは提出順を保ち、部品より後ろに描く
UiDrawList make_ui_instances(std::span<const GameUiShape> a_shapes, const GameUiCanvas &a_canvas,
                             std::span<const UiInstance> a_widgets)
{
    UiDrawList list;
    list.items.reserve(a_shapes.size() + a_widgets.size());
    std::vector<std::size_t> ordered(a_shapes.size());
    std::iota(ordered.begin(), ordered.end(), std::size_t{0});
    std::ranges::stable_sort(ordered, {}, [&](std::size_t i) { return a_shapes[i].layer; });
    const float scaleX = a_canvas.fontWidth64 / 1280.0f, scaleY = a_canvas.fontHeight64 / 1280.0f;
    for (const auto index : ordered)
    {
        const auto &shape = a_shapes[index];
        const auto &[x, y, u, v] = shape.geometry;
        if (shape.color[3] == 0 || (shape.kind == GameUiShapeKind::Line && x == u && y == v))
        {
            continue;
        }
        if (shape.kind == GameUiShapeKind::Image)
        {
            if (!shape.textureAssetId.empty())
            {
                list.append(true, list.images.size(), 1);
                list.images.push_back(index);
            }
            continue;
        }
        list.append(false, list.items.size(), 1);
        auto &item = list.items.emplace_back();
        item.info[0] = static_cast<std::uint32_t>(shape.kind);
        item.geometry = {x * a_canvas.width, y * a_canvas.height, u * a_canvas.width, v * a_canvas.height};
        if (shape.kind == GameUiShapeKind::Outline)
        {
            item.border = shape.color;
        }
        else
        {
            item.background = shape.color;
        }
        item.style[0] = shape.thickness;
        if (shape.kind == GameUiShapeKind::Polygon)
        {
            // 3・4 はスタイル付きと従来の Widget が使う。辺の計算は境界矩形の内側だけで行う
            item.info = {5, static_cast<std::uint32_t>(list.points.size()),
                         static_cast<std::uint32_t>(shape.points.size()), 0};
            float left = float(a_canvas.width), top = float(a_canvas.height), right = 0, bottom = 0;
            for (const auto &[px, py] : shape.points)
            {
                const float sx = px * a_canvas.width, sy = py * a_canvas.height;
                list.points.push_back({sx / scaleX, sy / scaleY});
                left = (std::min)(left, sx);
                right = (std::max)(right, sx);
                top = (std::min)(top, sy);
                bottom = (std::max)(bottom, sy);
            }
            const float dx = shape.thickness * scaleX * 0.5f + 1, dy = shape.thickness * scaleY * 0.5f + 1;
            item.geometry = {left - dx, top - dy, right - left + 2 * dx, bottom - top + 2 * dy};
        }
    }
    list.append(false, list.items.size(), a_widgets.size());
    list.items.insert(list.items.end(), a_widgets.begin(), a_widgets.end());
    return list;
}

/// @brief 元画像と出力の双方で、対向する縁が重なる場合は中央を同じ境界に畳む
std::array<float, 4> slice_cuts(float a_width, float a_height, const std::array<float, 4> &a_slices)
{
    const auto axis = [](float a_size, float a_first, float a_last)
    {
        const float sum = a_first + a_last;
        if (sum >= a_size && sum > 0)
        {
            return std::array{a_first / sum, a_first / sum};
        }
        return std::array{a_first / a_size, 1.0f - a_last / a_size};
    };
    const auto x = axis(a_width, a_slices[0], a_slices[2]);
    const auto y = axis(a_height, a_slices[1], a_slices[3]);
    return {x[0], y[0], x[1], y[1]};
}

/// @brief GameUi.hlsl の UiImageLayout。元画像のピクセルと出力上の論理画素を別々に正規化する
struct UiImageLayout final
{
    std::array<float, 4> rect, tint, rotation, viewport, uvCuts{}, screenCuts{};
};
static_assert(sizeof(UiImageLayout) == 24 * sizeof(float));

/// @brief Game View に所有 UI スナップショットを合成する
class GameUiPass final : public FrameGraphPass
{
  public:
    /// @brief Scene の確定 Frame だけを読み、Device を Graph と同じ期間だけ借用する
    GameUiPass(ID3D12Device &a_device, const char *a_color, std::function<GameUiView()> a_snapshot,
               std::function<const SceneMaterialSet *()> a_materials, DisplayRect a_output)
        : m_device(a_device), m_colorName(a_color), m_snapshot(std::move(a_snapshot)),
          m_materials(std::move(a_materials)), m_output(a_output)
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
        auto shapes = setup_shape_pipeline(a_builder);
        if (!shapes.has_value())
        {
            return shapes;
        }
        return setup_image_pipeline(a_builder);
    }

    /// @brief 各図形の矩形と色は Instance に集約する。旧 Pack では使用要求まで失敗を遅延する
    Result<void> setup_shape_pipeline(FrameGraphBuilder &a_builder)
    {
        auto vertex =
            a_builder.create_shader_blob({"GameUi.Shape.VS", "Hlsl/GameUi.hlsl", "vs_shapes", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            const auto &error = *vertex.try_error();
            return error.operation.starts_with("DX12PipelineManager.cooked_shader_missing:")
                       ? Result<void>::success()
                       : Result<void>::failure(error);
        }
        auto pixel =
            a_builder.create_shader_blob({"GameUi.Shape.PS", "Hlsl/GameUi.hlsl", "ps_shapes", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        RootSignatureDesc root;
        root.name = "GameUi.Shape.Root";
        root.parameters = {{RootParameterType::ShaderResource, ShaderVisibility::All, 2},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 0},
                           {RootParameterType::Constants, ShaderVisibility::All, 2, 0, 4},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 3}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = "GameUi.Shape.Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = m_format;
        pipeline.cullMode = CullMode::None;
        pipeline.isPremultipliedAlphaBlendEnabled = true;
        auto created = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        m_shapePipeline = created.take_value();
        return Result<void>::success();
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
        root.parameters = {{RootParameterType::Constants, ShaderVisibility::Vertex, 1, 0, 24},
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
        const auto [widgets, aspect, shapes] = m_snapshot();
        if (widgets.empty() && shapes.empty())
        {
            return Result<void>::success();
        }
        const auto canvas = game_ui_canvas(m_output.width ? m_output.width : a_context.width(),
                                           m_output.height ? m_output.height : a_context.height(), aspect);
        auto images = draw_images(a_context, canvas, widgets, {});
        const bool hasWidgets = std::ranges::any_of(widgets, [](const GameUiWidget &a_widget)
                                                    { return a_widget.kind != GameUiKind::Image; });
        if (!images.has_value() || (!hasWidgets && shapes.empty()))
        {
            return images;
        }
        const bool instanced = !shapes.empty() || std::ranges::any_of(widgets, [](const GameUiWidget &a_widget)
                                                                      { return a_widget.style.has_value(); });
        if (instanced && !m_shapePipeline.is_valid())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameUi.shape_pipeline"});
        }
        // 3D の内部解像度や動的解像度に依存させず、出力先の画素と一対一で合成する
        if (canvas != m_canvas || !std::ranges::equal(widgets, m_widgets))
        {
            if (hasWidgets && !m_triedFont)
            {
                // 製品の作業ディレクトリは起動元に依存するので exe の配置を起点にする
                std::wstring path(32768, L'\0');
                const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
                if (length && length < path.size())
                {
                    path.resize(length);
                    const auto file = std::filesystem::path(path).parent_path() / "EngineResources" / "Fonts" /
                                      "NotoSansJP-VariableFont_wght.ttf";
                    if (!m_text.initialize(file))
                    {
                        OutputDebugStringW(L"GameUi: missing Noto Sans JP, falling back to GDI.\n");
                    }
                }
                m_triedFont = true;
            }
            // 構築失敗時は前回確定した組を残す。装飾の移動だけでは文字を作り直さない
            std::vector<UiInstance> items;
            std::vector<std::uint32_t> pixels;
            const bool reuse = canvas == m_canvas && std::ranges::equal(widgets, m_widgets, same_ui_bitmap);
            auto rendered =
                prepare_ui_widgets(widgets, canvas, m_text, pixels, items, reuse ? &m_widgetItems : nullptr);
            if (!rendered.has_value())
            {
                return rendered;
            }
            m_widgets.assign(widgets.begin(), widgets.end());
            if (!reuse)
            {
                m_pixels = std::move(pixels);
                ++m_generation;
            }
            m_widgetItems = std::move(items);
            m_canvas = canvas;
            m_itemsDirty = true;
        }
        if (instanced && (m_itemsDirty || !std::ranges::equal(shapes, m_shapes)))
        {
            auto items = make_ui_instances(shapes, canvas, m_widgetItems);
            m_shapes.assign(shapes.begin(), shapes.end());
            m_draws = std::move(items);
            m_itemsDirty = false;
            ++m_itemGeneration;
        }
        if (instanced && m_draws.batches.empty())
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<DX12FrameGraphContext *>(&a_context);
        const auto index = a_context.frame_index();
        if (!native || index >= m_frames.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameUi.frame_context"});
        }
        auto &frame = m_frames[index];
        // FrameGraph が Fence 完了を確認した現在枠だけを交換し、他枠の GPU 参照を維持する
        const auto bytes = std::as_bytes(std::span{m_pixels});
        if (!bytes.empty() && (!frame.upload || frame.upload->buffer_size() != bytes.size()))
        {
            auto created =
                DX12GpuResource::create_buffer(m_device, {bytes.size(), GpuMemoryUsage::Upload}, L"CueEngine Game UI");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            frame.upload = created.take_value();
            frame.generation = 0;
        }
        if (!bytes.empty() && frame.generation != m_generation)
        {
            auto written = frame.upload->write(0, bytes);
            if (!written.has_value())
            {
                return written;
            }
            frame.generation = m_generation;
        }
        const auto instances = std::as_bytes(std::span{m_draws.items});
        const auto points = std::as_bytes(std::span{m_draws.points});
        if (instanced && !instances.empty() && frame.itemGeneration != m_itemGeneration)
        {
            if (!frame.items || frame.items->buffer_size() < instances.size() + points.size())
            {
                // 敵の増減で毎回確保し直さない。現在の枠の Fence が完了した時点でのみ交換する
                const auto capacity = std::bit_ceil(instances.size() + points.size());
                auto created = DX12GpuResource::create_buffer(m_device, {capacity, GpuMemoryUsage::Upload},
                                                              L"CueEngine UI Instances");
                if (!created.has_value())
                {
                    return Result<void>::failure(*created.try_error());
                }
                frame.items = created.take_value();
                frame.itemGeneration = 0;
            }
            auto written = frame.items->write(0, instances);
            if (!written.has_value())
            {
                return written;
            }
            // 頂点は同じ Frame 枠の末尾に格納し、図形と同時に世代を確定する
            if (!points.empty())
            {
                auto copied = frame.items->write(instances.size(), points);
                if (!copied.has_value())
                {
                    return copied;
                }
            }
            frame.itemGeneration = m_itemGeneration;
        }
        const auto draw = [&](const UiBatch &a_batch) -> Result<void>
        {
            if (a_batch.images)
            {
                return draw_images(a_context, canvas, {},
                                   std::span{m_draws.images}.subspan(a_batch.first, a_batch.count));
            }
            auto pipeline = a_context.set_graphics_pipeline(instanced ? m_shapePipeline : m_pipeline);
            if (!pipeline.has_value())
            {
                return pipeline;
            }
            auto target = a_context.set_render_target(m_color);
            if (!target.has_value())
            {
                return target;
            }
            auto viewport = set_viewport(a_context);
            if (!viewport.has_value())
            {
                return viewport;
            }
            return native->record_external_graphics(
                m_format,
                [&](ID3D12GraphicsCommandList &a_list)
                {
                    if (instanced)
                    {
                        const auto address = frame.items->resource()->GetGPUVirtualAddress();
                        a_list.SetGraphicsRootShaderResourceView(0, address + a_batch.first * sizeof(UiInstance));
                        a_list.SetGraphicsRootShaderResourceView(3,
                                                                 points.empty() ? address : address + instances.size());
                        // 図形のみのとき t0 は参照しない。空の画面用バッファは確保しない
                        a_list.SetGraphicsRootShaderResourceView(
                            1, bytes.empty() ? address : frame.upload->resource()->GetGPUVirtualAddress());
                        const std::array layout{float(canvas.width), float(canvas.height), canvas.fontWidth64 / 1280.0f,
                                                canvas.fontHeight64 / 1280.0f};
                        a_list.SetGraphicsRoot32BitConstants(2, 4, layout.data(), 0);
                        a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        a_list.DrawInstanced(6, static_cast<UINT>(a_batch.count), 0, 0);
                        return Result<void>::success();
                    }
                    a_list.SetGraphicsRootShaderResourceView(0, frame.upload->resource()->GetGPUVirtualAddress());
                    const std::array size{canvas.width, canvas.height};
                    a_list.SetGraphicsRoot32BitConstants(1, static_cast<UINT>(size.size()), size.data(), 0);
                    a_list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    a_list.DrawInstanced(3, 1, 0, 0);
                    return Result<void>::success();
                });
        };
        if (!instanced)
        {
            return draw({0, 1, false});
        }
        for (const auto &batch : m_draws.batches)
        {
            if (auto recorded = draw(batch); !recorded.has_value())
            {
                return recorded;
            }
        }
        return Result<void>::success();
    }

  private:
    /// @brief 画像と文字を同じ領域に重ね、表示比率を保つための余白には描画しない
    Result<void> set_viewport(FrameGraphContext &a_context) const
    {
        if (m_output.width)
        {
            return a_context.set_output_viewport(m_color, m_output.x, m_output.y, m_output.width, m_output.height);
        }
        return a_context.set_viewport_scissor(a_context.width(), a_context.height());
    }

    /// @brief 背景画像と任意レイヤーの装飾に、描画中の Frame が保持する同じ Texture 世代を使う
    Result<void> draw_images(FrameGraphContext &a_context, const GameUiCanvas &a_canvas,
                             std::span<const GameUiWidget> a_widgets, std::span<const std::size_t> a_images)
    {
        const auto isImage = [](const GameUiWidget &a_widget)
        {
            return a_widget.kind == GameUiKind::Image && !a_widget.textureAssetId.empty();
        };
        if (a_images.empty() && std::ranges::none_of(a_widgets, isImage))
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
        // 3D Object のないタイトル画面でも Heap と各画像をこの Command の Fence 完了まで保持する
        auto retained = native->command_context().retain(materials->textures);
        if (!retained.has_value())
        {
            return retained;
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
        auto viewport = set_viewport(a_context);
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
            const auto drawImage = [&](const auto &a_textureId, const auto &a_rect, const GameUiShape *a_shape)
            {
                const auto id = materials->ids.find(a_textureId);
                if (id == materials->ids.end() || id->second >= materials->values.size())
                {
                    return;
                }
                const auto &material = materials->values[id->second];
                // 先頭の Null SRV と末尾の Cube SRV は 2D 画像として使わない
                if (!material.textureIndex || material.textureIndex >= materials->textures->slotCount - 1)
                {
                    return;
                }
                const auto &slot = materials->textures->slots[material.textureIndex];
                if (!slot || !slot->source || slot->source->assetId != a_textureId)
                {
                    return;
                }
                UiImageLayout layout{
                    a_rect, {1, 1, 1, 1}, {0, 0, 1, 0}, {float(a_canvas.width), float(a_canvas.height), 0, 0}};
                if (a_shape)
                {
                    const float radians =
                        std::remainder(a_shape->rotationDegrees, 360.0f) * (std::numbers::pi_v<float> / 180.0f);
                    layout.rotation = {a_shape->pivot[0], a_shape->pivot[1], std::cos(radians), std::sin(radians)};
                    layout.tint = a_shape->color;
                    if (a_shape->slices != std::array<float, 4>{})
                    {
                        const float width = float(material.textureExtent & 0xffffu);
                        const float height = float(material.textureExtent >> 16u);
                        if (width == 0 || height == 0)
                        {
                            return;
                        }
                        layout.viewport[2] = 0.5f / width;
                        layout.viewport[3] = 0.5f / height;
                        layout.uvCuts = slice_cuts(width, height, a_shape->slices);
                        layout.screenCuts =
                            slice_cuts(a_rect[2] * a_canvas.width * 1280 / a_canvas.fontWidth64,
                                       a_rect[3] * a_canvas.height * 1280 / a_canvas.fontHeight64, a_shape->slices);
                    }
                }
                auto texture = heap->GetGPUDescriptorHandleForHeapStart();
                texture.ptr += static_cast<UINT64>(material.textureIndex) * increment;
                a_list.SetGraphicsRoot32BitConstants(0, 24, &layout, 0);
                a_list.SetGraphicsRootDescriptorTable(1, texture);
                a_list.DrawInstanced(layout.viewport[2] ? 54 : 6, 1, 0, 0);
            };
            for (auto item = a_widgets.rbegin(); item != a_widgets.rend(); ++item)
            {
                if (isImage(*item))
                {
                    drawImage(item->textureAssetId, item->rect, nullptr);
                }
            }
            for (const auto index : a_images)
            {
                const auto &shape = m_shapes[index];
                drawImage(shape.textureAssetId, shape.geometry, &shape);
            }
            return Result<void>::success();
        });
    }

    /// @brief Graph の各 GPU 枠は自枠が空いた境界でだけ Upload を上書きする
    struct Frame final
    {
        std::unique_ptr<DX12GpuResource> upload;
        std::uint64_t generation = 0;
        std::unique_ptr<DX12GpuResource> items;
        std::uint64_t itemGeneration = 0;
    };

    ID3D12Device &m_device;
    const char *m_colorName;
    std::function<GameUiView()> m_snapshot;
    std::function<const SceneMaterialSet *()> m_materials;
    DisplayRect m_output;
    FrameGraphResourceHandle m_color;
    PipelineStateHandle m_pipeline;
    PipelineStateHandle m_imagePipeline;
    PipelineStateHandle m_shapePipeline;
    GpuTextureFormat m_format = GpuTextureFormat::Rgba8Unorm;
    GameUiCanvas m_canvas;
    GameUiText m_text;
    bool m_triedFont = false;
    std::vector<GameUiWidget> m_widgets;
    std::vector<GameUiShape> m_shapes;
    std::vector<UiInstance> m_widgetItems;
    UiDrawList m_draws;
    bool m_itemsDirty = true;
    std::uint64_t m_itemGeneration = 0;
    std::vector<std::uint32_t> m_pixels;
    std::array<Frame, k_gpuSlots> m_frames;
    std::uint64_t m_generation = 0;
};
} // namespace

std::unique_ptr<FrameGraphPass> make_game_ui_pass(ID3D12Device &a_device, const char *a_color,
                                                  std::function<GameUiView()> a_snapshot,
                                                  std::function<const SceneMaterialSet *()> a_materials,
                                                  DisplayRect a_output)
{
    return std::make_unique<GameUiPass>(a_device, a_color, std::move(a_snapshot), std::move(a_materials), a_output);
}
} // namespace cue::dx12
