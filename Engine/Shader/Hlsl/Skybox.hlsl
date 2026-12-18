#include "ColorEncoding.hlsli"

cbuffer SkyboxConstants : register(b0)
{
    float4 inverseViewX;
    float4 inverseViewY;
    float4 inverseViewZ;
    float2 inverseProjectionScale;
    float2 skyboxRotation;
    float skyboxIntensity;
    float hasPrefilteredMips;
};

TextureCube<float4> environmentMap : register(t0);
SamplerState environmentSampler : register(s0);

struct SkyboxVertex
{
    float4 position : SV_Position;
    float2 clipXY : TEXCOORD0;
};

SkyboxVertex vs_main(uint a_vertexId : SV_VertexID)
{
    const float2 uv = float2((a_vertexId << 1) & 2, a_vertexId & 2);
    SkyboxVertex output;
    output.clipXY = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    // Depth が Clear 値のままの Pixel だけに、画面全体を覆う三角形を描く
    output.position = float4(output.clipXY, 1.0, 1.0);
    return output;
}

float4 ps_main(SkyboxVertex a_input) : SV_Target0
{
    // 右手系の View 空間では Camera の前方が -Z。平行移動は方向に影響しない
    const float2 viewXY = a_input.clipXY * inverseProjectionScale;
    const float3 direction = viewXY.x * inverseViewX.xyz + viewXY.y * inverseViewY.xyz - inverseViewZ.xyz;
    const float3 sampleDirection = float3(
        skyboxRotation.x * direction.x - skyboxRotation.y * direction.z,
        direction.y,
        skyboxRotation.y * direction.x + skyboxRotation.x * direction.z);
    const float3 radiance = hasPrefilteredMips > 0.0
        ? environmentMap.SampleLevel(environmentSampler, sampleDirection, 0.0).rgb
        : environmentMap.Sample(environmentSampler, sampleDirection).rgb;
    return float4(encode_srgb(radiance * skyboxIntensity), 1.0);
}
