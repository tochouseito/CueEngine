#include "SkinDeform.hlsli"
#include "MaterialSampling.hlsli"

cbuffer DebugTransform : register(b0)
{
    row_major float4x4 transform;
};

cbuffer MaskAlpha : register(b1)
{
    float maskAlphaFactor;
    float maskAlphaCutoff;
    uint maskAlphaMode;
    uint maskTextureIndex;
    uint maskTextureFilter;
};

Texture2D<float4> maskMaterialTexture : register(t0, space1);

// CPU 側の SceneDebugLine と同じ順序で保持する
struct DebugLine
{
    float3 start;
    float3 end;
    float4 color;
};

StructuredBuffer<DebugLine> lines : register(t0);
Texture2D<float> selectionMask : register(t1);
Texture2D<float> shadowAtlas : register(t2);

cbuffer ShadowAtlasRect : register(b2)
{
    float2 shadowAtlasOrigin;
    float2 shadowAtlasSize;
};

struct LineVertex
{
    float4 position : SV_Position;
    float4 color : COLOR0;
};

LineVertex vs_lines(uint vertexId : SV_VertexID)
{
    const DebugLine segment = lines[vertexId / 2];
    const float3 endpoint = (vertexId & 1) != 0 ? segment.end : segment.start;
    LineVertex output;
    output.position = mul(float4(endpoint, 1.0), transform);
    output.color = segment.color;
    return output;
}

float4 ps_lines(LineVertex input) : SV_Target0
{
    return input.color;
}

struct MaskPixelInput
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// 通常の Mesh と同じ Clip 座標で描き、隠れた面を Depth Test で除く
MaskPixelInput vs_mask(float3 position : POSITION, float2 uv : TEXCOORD0)
{
    MaskPixelInput output;
    output.position = mul(float4(position, 1.0), transform);
    output.uv = uv;
    return output;
}

// 輪郭の Depth 判定と Masked 判定は通常の Mask と共有する
MaskPixelInput vs_skin_mask(float3 a_position : POSITION, float2 a_uv : TEXCOORD0, uint a_vertex : SV_VertexID)
{
    return vs_mask(deform_skin_position(a_position, a_vertex), a_uv);
}

float ps_mask(MaskPixelInput input) : SV_Target0
{
    if (maskAlphaMode == 1)
    {
        const float texelAlpha = maskTextureIndex == 0 ? 1.0 :
            sample_material(maskMaterialTexture, maskTextureFilter, input.uv, ddx(input.uv), ddy(input.uv)).a;
        clip(maskAlphaFactor * texelAlpha - maskAlphaCutoff);
    }
    return 1.0;
}

float4 vs_outline(uint vertexId : SV_VertexID) : SV_Position
{
    const float2 corner = float2((vertexId << 1) & 2, vertexId & 2);
    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

cbuffer DiagnosticOverlay : register(b3)
{
    uint4 rateRect;
    uint displayMode;
    uint appliedRate;
};

// 加算した面数を段階ごとに色分けする。0 は背景、16 枚以上は白
float3 coverage_color(float a_count)
{
    if (a_count < 1)
    {
        return 0.0;
    }
    if (a_count < 2)
    {
        return float3(0.08, 0.32, 0.94);
    }
    if (a_count < 3)
    {
        return float3(0.0, 0.85, 0.95);
    }
    if (a_count < 5)
    {
        return float3(0.15, 0.9, 0.32);
    }
    if (a_count < 9)
    {
        return float3(1.0, 0.72, 0.04);
    }
    if (a_count < 16)
    {
        return float3(1.0, 0.12, 0.04);
    }
    return 1.0;
}

float4 ps_outline(float4 position : SV_Position) : SV_Target0
{
    const int2 pixel = int2(position.xy);
    if (displayMode == 23)
    {
        return float4(coverage_color(selectionMask.Load(int3(pixel, 0))), 1);
    }
    if (displayMode == 24)
    {
        const uint2 at = uint2(pixel);
        const uint rate = all(at >= rateRect.xy) && all(at < rateRect.zw) ? appliedRate : 0;
        const float3 color = rate == 1 ? float3(1, 0.65, 0.05) : rate == 2 ? float3(0.7, 0.2, 1) :
                             rate == 3 ? float3(1, 0.08, 0.05) : float3(0.1, 0.8, 0.35);
        return float4(color, 0.48);
    }
    if (selectionMask.Load(int3(pixel, 0)) > 0.0)
    {
        discard;
    }

    // 選択 Mesh の可視 Mask の外周だけを 1 Pixel 幅で表示する
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (selectionMask.Load(int3(pixel + int2(x, y), 0)) > 0.0)
            {
                return float4(1.0, 0.65, 0.12, 1.0);
            }
        }
    }
    discard;
    return 0;
}

struct ShadowAtlasVertex
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

ShadowAtlasVertex vs_shadow_atlas(uint vertexId : SV_VertexID)
{
    ShadowAtlasVertex output;
    output.uv = float2((vertexId << 1) & 2, vertexId & 2);
    output.position = float4(shadowAtlasOrigin + output.uv * shadowAtlasSize * float2(1.0, -1.0), 0.0, 1.0);
    return output;
}

float4 ps_shadow_atlas(ShadowAtlasVertex input) : SV_Target0
{
    if (any(input.uv >= 1.0))
    {
        discard;
    }
    uint width, height;
    shadowAtlas.GetDimensions(width, height);
    const float depth = shadowAtlas.Load(int3(int2(input.uv * float2(width, height)), 0));
    // 透視投影の遠方でも深度変化が見えるよう、背景に近い値を広げる
    const float intensity = pow(saturate(1.0 - depth), 0.35);
    return float4(intensity, intensity, intensity, 1.0);
}
