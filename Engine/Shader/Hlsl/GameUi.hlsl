StructuredBuffer<uint> uiPixels : register(t0);
cbuffer UiLayout : register(b0)
{
    uint2 size;
};

struct UiVertex
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

UiVertex vs_main(uint vertex : SV_VertexID)
{
    UiVertex output;
    output.uv = float2((vertex << 1) & 2, vertex & 2);
    output.position = float4(output.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 ps_main(UiVertex input) : SV_Target0
{
    // UI の画面座標は DPI と描画先の画素数に関係なく、左上からの割合として共有する
    const uint2 pixel = min(uint2(saturate(input.uv) * size), size - 1);
    const uint rgb = uiPixels[pixel.y * size.x + pixel.x] & 0xffffffu;
    if (rgb == 0)
    {
        discard;
    }
    return float4(float3((rgb >> 16) & 255u, (rgb >> 8) & 255u, rgb & 255u) / 255.0, 1.0);
}

Texture2D<float4> uiImage : register(t1);
SamplerState uiSampler : register(s0);
cbuffer UiImageLayout : register(b1)
{
    float4 imageRect;
    float4 imageTint;
    float4 imageRotation; // Pivot XY、cos、sin
    float4 imageViewport; // 出力寸法、分割時の元画像の半テクセル
    float4 imageUvCuts;
    float4 imageScreenCuts;
};

struct ImageVertex
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation float4 tint : COLOR0;
    nointerpolation float4 uvLimits : TEXCOORD1;
};

// セル両側が同じ境界値を使う。小さいパネルでは中央の三角形だけが縮退する
float2 slice_coords(uint2 grid, float4 cuts)
{
    return float2(grid.x == 0 ? 0 : grid.x == 1 ? cuts.x : grid.x == 2 ? cuts.z : 1,
                  grid.y == 0 ? 0 : grid.y == 1 ? cuts.y : grid.y == 2 ? cuts.w : 1);
}

ImageVertex vs_image(uint vertex : SV_VertexID)
{
    const float2 corners[6] = {float2(0, 0), float2(1, 0), float2(0, 1),
                               float2(0, 1), float2(1, 0), float2(1, 1)};
    ImageVertex output;
    output.tint = imageTint;
    output.uvLimits = float4(0, 0, 1, 1);
    float2 pointUv = corners[vertex % 6];
    output.uv = pointUv;
    if (imageViewport.z != 0)
    {
        const uint cell = vertex / 6;
        const uint2 start = uint2(cell % 3, cell / 3);
        const uint2 grid = start + uint2(pointUv);
        pointUv = slice_coords(grid, imageScreenCuts);
        output.uv = slice_coords(grid, imageUvCuts);
        // 線形補間で角の色を長い辺へ引き延ばさない。1 テクセル未満なら区間の中央を使う
        const float2 lo = slice_coords(start, imageUvCuts);
        const float2 hi = slice_coords(start + 1, imageUvCuts);
        const float2 inset = min(imageViewport.zw, 0.5 * (hi - lo));
        output.uvLimits = float4(lo + inset, hi - inset);
    }
    // 非正方形の View でも画像が歪まないよう、一度出力画素に変換して回転する
    const float2 pivot = imageRotation.xy;
    const float2 offset = (pointUv - pivot) * imageRect.zw * imageViewport.xy;
    const float2 rotated = offset * imageRotation.z + float2(-offset.y, offset.x) * imageRotation.w;
    const float2 screenPosition = imageRect.xy + imageRect.zw * pivot + rotated / imageViewport.xy;
    output.position = float4(screenPosition * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 ps_image(ImageVertex input) : SV_Target0
{
    const float4 color = uiImage.Sample(uiSampler, clamp(input.uv, input.uvLimits.xy, input.uvLimits.zw));
    // Scene の表示用 Color は符号化済み。sRGB SRV で現行の画像デコード後と同じ RGB へ戻す
    const float3 rgb = lerp(color.rgb * 12.92, 1.055 * pow(saturate(color.rgb), 1.0 / 2.4) - 0.055,
                            step(0.0031308, color.rgb));
    return float4(rgb, color.a) * input.tint;
}

// 図形は 1 Instance につき 1 四角形。座標は出力画素、幅や角丸は論理画素で受け取る
struct UiShape
{
    float4 geometry;
    float4 background;
    float4 border;
    float4 ink;
    float4 style; // 太さ、角丸、進捗（文字なら負）、部品の不透明度
    uint4 info;   // 種類、文字マスク先頭 + 1、上端、高さ
};
StructuredBuffer<UiShape> uiShapes : register(t2);
StructuredBuffer<float2> uiPoints : register(t3);
StructuredBuffer<uint4> uiGlyphs : register(t4);
cbuffer UiShapeLayout : register(b2)
{
    float2 uiOutput;
    float2 uiScale;
};
struct ShapeVertex
{
    float4 position : SV_Position;
    float2 pixel : TEXCOORD0;
    nointerpolation uint instance : TEXCOORD1;
};

ShapeVertex vs_shapes(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    const float2 corners[6] = {float2(0, 0), float2(1, 0), float2(0, 1),
                               float2(0, 1), float2(1, 0), float2(1, 1)};
    const UiShape item = uiShapes[instance];
    const float2 uv = corners[vertex];
    float2 pixel = item.geometry.xy + uv * item.geometry.zw;
    if (item.info.x == 2)
    {
        // 斜線も細い帯で囲み、画面全域に及ぶ軸平行矩形を避ける
        const float2 axis = (item.geometry.zw - item.geometry.xy) / uiScale;
        const float2 dir = axis / max(length(axis), 1e-6);
        const float margin = item.style.x * 0.5 + 1.0 / min(uiScale.x, uiScale.y);
        pixel = lerp(item.geometry.xy, item.geometry.zw, uv.x)
              + (dir * (uv.x * 2 - 1) + float2(-dir.y, dir.x) * (uv.y * 2 - 1)) * margin * uiScale;
    }
    ShapeVertex output;
    output.position = float4(pixel / uiOutput * float2(2, -2) + float2(-1, 1), 0, 1);
    output.pixel = pixel;
    output.instance = instance;
    return output;
}

// 色は表示空間で受け取り、被覆率を含めた乗算済み Alpha で合成する
float4 ui_premultiply(float4 color)
{
    return float4(color.rgb * color.a, color.a);
}

// 列ごとの範囲から、その画素に重なる字形だけを元の組版順で合成する。
// 標準部品は RGB、スタイル付き部品は被覆率を、CPU と同じ 8 bit の丸めで更新する。
uint3 ui_text(uint4 info, uint2 pos, uint3 background)
{
    if (info.y == 0)
    {
        return background;
    }
    const uint4 tile = uiGlyphs[info.y - 1 + pos.x / 32];
    if (pos.y < tile.z || pos.y >= tile.w)
    {
        return background;
    }
    const uint3 ink = info.x == 6 ? uint3(245, 249, 252) : uint3(255, 255, 255);
    [loop]
    for (uint i = tile.x; i < tile.y; ++i)
    {
        const uint4 glyph = uiGlyphs[i];
        const uint2 delta = pos - uint2(glyph.x & 65535u, glyph.x >> 16);
        if (all(delta < uint2(glyph.y & 65535u, glyph.y >> 16)))
        {
            const uint index = glyph.z + delta.y * glyph.w + delta.x;
            const uint alpha = (uiPixels[index / 4] >> ((index % 4) * 8)) & 255u;
            background = (background * (255u - alpha) + ink * alpha + 127u) / 255u;
        }
    }
    return background;
}

float4 shade_shape(ShapeVertex input, bool useAtlas)
{
    const UiShape item = uiShapes[input.instance];
    const uint kind = item.info.x;
    const float2 p = input.pixel - item.geometry.xy;
    if (useAtlas && kind == 6)
    {
        const uint2 pos = min(uint2(max(p, 0)), uint2(item.geometry.zw) - 1);
        const uint3 rgb = uint3(all(pos < item.info.zw) ? item.ink.rgb : item.background.rgb);
        return float4(float3(ui_text(item.info, pos, rgb)) / 255.0, 1);
    }
    if (kind == 4)
    {
        // スタイル未指定の既存部品は同じ RGB 画素を提出順に重ねる
        const uint2 pos = min(uint2(input.pixel), uint2(uiOutput) - 1);
        const uint rgb = uiPixels[pos.y * uint(uiOutput.x) + pos.x] & 0xffffffu;
        return float4(float3(rgb >> 16, (rgb >> 8) & 255u, rgb & 255u) / 255.0, rgb != 0 ? 1 : 0);
    }
    const float width = item.style.x;
    if (kind == 5)
    {
        // 凹形も交差数の偶奇で解く。辺ごとに重ね描きせず、角の半透明を一度だけ合成する
        const float2 samplePoint = input.pixel / uiScale;
        float2 a = uiPoints[item.info.y + item.info.z - 1];
        float distanceSquared = 1e30;
        bool inside = false;
        [loop]
        for (uint i = 0; i < item.info.z; ++i)
        {
            const float2 b = uiPoints[item.info.y + i];
            const float2 edge = b - a;
            const float2 local = samplePoint - a;
            const float2 delta = local - edge * saturate(dot(local, edge) / max(dot(edge, edge), 1e-20));
            distanceSquared = min(distanceSquared, dot(delta, delta));
            if ((a.y > samplePoint.y) != (b.y > samplePoint.y) &&
                ((edge.x * local.y > edge.y * local.x) == (edge.y > 0)))
            {
                inside = !inside;
            }
            a = b;
        }
        const float distanceToEdge = sqrt(distanceSquared);
        const float d = width > 0 ? distanceToEdge - width * 0.5 : (inside ? -distanceToEdge : distanceToEdge);
        return ui_premultiply(item.background) * saturate(0.5 - d / max(fwidth(d), 1.0 / max(uiScale.x, uiScale.y)));
    }
    if (kind == 2)
    {
        const float2 axis = (item.geometry.zw - item.geometry.xy) / uiScale;
        const float2 local = p / uiScale;
        const float along = saturate(dot(local, axis) / max(dot(axis, axis), 1e-12));
        const float d = length(local - along * axis) - width * 0.5;
        return ui_premultiply(item.background) * saturate(0.5 - d / max(fwidth(d), 1e-5));
    }

    const float2 halfSize = item.geometry.zw * 0.5 / uiScale;
    const float radius = min(item.style.y, min(halfSize.x, halfSize.y));
    const float2 q = abs(p / uiScale - halfSize) - halfSize + radius;
    const float d = length(max(q, 0)) + min(max(q.x, q.y), 0) - radius;
    const float aa = max(fwidth(d), 1e-5);
    const float outer = saturate(0.5 - d / aa);
    const float inner = saturate(0.5 - (d + width) / aa);
    float4 color = ui_premultiply(item.background);
    if (item.style.z >= 0 && p.x < item.geometry.z * item.style.z)
    {
        const float4 fill = ui_premultiply(item.ink);
        color = fill + color * (1 - fill.a);
    }
    if (useAtlas && kind == 7)
    {
        const uint2 pos = min(uint2(max(p, 0)), uint2(item.geometry.zw) - 1);
        const float coverage = ui_text(item.info, pos, uint3(0, 0, 0)).x / 255.0;
        const float4 glyph = ui_premultiply(item.ink) * coverage;
        color = glyph + color * (1 - glyph.a);
    }
    else if (item.info.y != 0)
    {
        const uint2 pos = uint2(max(p, 0));
        if (pos.y >= item.info.z && pos.y - item.info.z < item.info.w && pos.x < uint(item.geometry.z))
        {
            const uint index = (pos.y - item.info.z) * uint(item.geometry.z) + pos.x;
            const uint packed = uiPixels[item.info.y - 1 + index / 4];
            const float coverage = ((packed >> ((index % 4) * 8)) & 255u) / 255.0;
            const float4 glyph = ui_premultiply(item.ink) * coverage;
            color = glyph + color * (1 - glyph.a);
        }
    }
    // 内外の被覆率の差で枠を一度だけ描き、半透明の角の二重合成を防ぐ
    return (color * inner + ui_premultiply(item.border) * (outer - inner)) * item.style.w;
}

float4 ps_shapes(ShapeVertex input) : SV_Target0
{
    return shade_shape(input, false);
}

float4 ps_shapes_atlas(ShapeVertex input) : SV_Target0
{
    return shade_shape(input, true);
}
