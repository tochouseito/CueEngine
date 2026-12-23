#include "SkinDeform.hlsli"
#include "MaterialSampling.hlsli"

cbuffer DirectionalShadowTransform : register(b0)
{
    row_major float4x4 worldLightViewProjection;
};

cbuffer ShadowAlpha : register(b1)
{
    float alphaFactor;
    float alphaCutoff;
    uint alphaMode;
    uint textureIndex;
    uint textureFilter;
};

#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif
Texture2D<float4> materialTextures[CUE_SCENE_TEXTURE_COUNT] : register(t0, space1);

struct ShadowPixelInput
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// 深度に加えて UV を渡し、Masked Material の画素だけを除外する
ShadowPixelInput vs_directional_shadow(float3 a_position : POSITION, float2 a_uv : TEXCOORD0)
{
    ShadowPixelInput output;
    output.position = mul(float4(a_position, 1.0), worldLightViewProjection);
    output.uv = a_uv;
    return output;
}

// 元 Mesh の先頭を基準にした SV_VertexID で、通常描画と同じ姿勢を参照する
ShadowPixelInput vs_skin_shadow(float3 a_position : POSITION, float2 a_uv : TEXCOORD0, uint a_vertex : SV_VertexID)
{
    return vs_directional_shadow(deform_skin_position(a_position, a_vertex), a_uv);
}

void ps_directional_shadow(ShadowPixelInput a_input)
{
    if (alphaMode == 1)
    {
        const float texelAlpha = textureIndex == 0 ? 1.0 :
            sample_material(materialTextures[NonUniformResourceIndex(textureIndex)], textureFilter,
                            a_input.uv, ddx(a_input.uv), ddy(a_input.uv)).a;
        clip(alphaFactor * texelAlpha - alphaCutoff);
    }
}
