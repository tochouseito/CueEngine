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
