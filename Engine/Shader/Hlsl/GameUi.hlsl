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
};

UiVertex vs_image(uint vertex : SV_VertexID)
{
    const float2 corners[6] = {float2(0, 0), float2(1, 0), float2(0, 1),
                               float2(0, 1), float2(1, 0), float2(1, 1)};
    UiVertex output;
    output.uv = corners[vertex];
    const float2 screenPosition = imageRect.xy + imageRect.zw * output.uv;
    output.position = float4(screenPosition * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 ps_image(UiVertex input) : SV_Target0
{
    const float4 color = uiImage.Sample(uiSampler, input.uv);
    // Scene の表示用 Color は符号化済み。sRGB SRV で現行の画像デコード後と同じ RGB へ戻す
    const float3 rgb = lerp(color.rgb * 12.92, 1.055 * pow(saturate(color.rgb), 1.0 / 2.4) - 0.055,
                            step(0.0031308, color.rgb));
    return float4(rgb, color.a);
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

float4 ps_shapes(ShapeVertex input) : SV_Target0
{
    const UiShape item = uiShapes[input.instance];
    const uint kind = item.info.x;
    const float2 p = input.pixel - item.geometry.xy;
    if (kind == 4)
    {
        // スタイル未指定の既存部品は同じ RGB 画素を提出順に重ねる
        const uint2 pos = min(uint2(input.pixel), uint2(uiOutput) - 1);
        const uint rgb = uiPixels[pos.y * uint(uiOutput.x) + pos.x] & 0xffffffu;
        return float4(float3(rgb >> 16, (rgb >> 8) & 255u, rgb & 255u) / 255.0, rgb != 0 ? 1 : 0);
    }
    const float width = item.style.x;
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
    if (item.info.y != 0)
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
