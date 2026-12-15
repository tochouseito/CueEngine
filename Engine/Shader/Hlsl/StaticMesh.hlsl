// バッチのインスタンス範囲の先頭。Command Signature の先頭 DWORD と対応する
cbuffer DrawRecord : register(b0)
{
    uint instanceStart;
};

cbuffer LightingFrame : register(b1)
{
    float3 ambientLight;
    uint pointLightCount;
    float3 viewPosition;
    uint lightingFlags;
    float2 clusterInverseSize;
    float clusterLogNear;
    float clusterLogDepthScale;
    uint directionalLightCount;
};

static const uint k_lightingEnabled = 1;
static const uint k_viewPositionValid = 2;
static const uint k_clusteredLighting = 4;
static const uint k_clusterOverflow = 0xffffffffu;
// DX12ClusteredLights.h の Grid と一緒に変更する
static const uint3 k_clusterDimensions = uint3(16, 9, 16);
static const float k_maxFloat = 3.402823466e+38;

struct TransformRecord
{
    row_major float4x4 worldViewProjection;
};
StructuredBuffer<TransformRecord> transforms : register(t0);

struct Candidate
{
    uint transformIndex;
    uint groupIndex;
    uint materialId;
    float4 baseColorOverride;
};

struct MaterialRecord
{
    float4 baseColor;
    uint textureIndex;
    // 0 は従来の照明、1 は係数のみ、2 以上は Texture Slot + 1
    uint metallicRoughnessBinding;
    float metallic;
    float roughness;
};

StructuredBuffer<Candidate> candidates : register(t1);
StructuredBuffer<uint> instanceIndices : register(t2);
StructuredBuffer<MaterialRecord> materials : register(t3);
// 既定 Variant は Tier 1 に合わせ、対応 GPU 向けの Variant は Table を拡張する
#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif
Texture2D<float4> materialTextures[CUE_SCENE_TEXTURE_COUNT] : register(t0, space1);
SamplerState materialSampler : register(s0);

struct LightingTransform
{
    row_major float4x4 world;
    float4 normalX;
    float4 normalY;
    float4 normalZ;
};

struct LightRecord
{
    float3 positionOrDirection;
    float range;
    float3 color;
    float intensity;
};

StructuredBuffer<LightingTransform> lightingTransforms : register(t68);
// 点光源の Index はクラスタと共有し、平行光源は点光源の直後から参照する
StructuredBuffer<LightRecord> sceneLights : register(t69);
StructuredBuffer<uint2> clusterRanges : register(t70);
StructuredBuffer<uint> clusterLightIndices : register(t71);

struct VertexInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
};
struct PixelInput
{
    float4 position : SV_Position;
    float3 color : COLOR0;
    float2 uv : TEXCOORD0;
    nointerpolation uint materialId : TEXCOORD1;
    nointerpolation float4 baseColorOverride : TEXCOORD2;
    float3 worldPosition : TEXCOORD3;
    float3 worldNormal : TEXCOORD4;
};

// バッチの各インスタンスに対応するワールド変換と Material を参照する
PixelInput vs_main(VertexInput input, uint instanceId : SV_InstanceID)
{
    const Candidate candidate = candidates[instanceIndices[instanceStart + instanceId]];
    PixelInput output;
    output.position = mul(float4(input.position, 1.0), transforms[candidate.transformIndex].worldViewProjection);
    output.color = 0.15 + 0.75 * abs(input.normal);
    output.uv = input.uv;
    output.materialId = candidate.materialId;
    output.baseColorOverride = candidate.baseColorOverride;
    output.worldPosition = 0.0;
    output.worldNormal = 0.0;
    // ライトを指定しない既存 Scene では World / 法線用の追加バッファを読まない
    [branch]
    if ((lightingFlags & k_lightingEnabled) != 0)
    {
        const LightingTransform lighting = lightingTransforms[candidate.transformIndex];
        output.worldPosition = mul(float4(input.position, 1.0), lighting.world).xyz;
        output.worldNormal = input.normal.x * lighting.normalX.xyz +
                             input.normal.y * lighting.normalY.xyz +
                             input.normal.z * lighting.normalZ.xyz;
    }
    return output;
}

// 既定の面色は表示値で定義されているため、照明を掛ける場合だけ線形色へ戻す
float3 decode_srgb(float3 color)
{
    return lerp(color / 12.92, pow((color + 0.055) / 1.055, 2.4), step(0.04045, color));
}

// FinalColor は UNORM のため Base Color の線形計算後に sRGB で保存する
float3 encode_srgb(float3 color)
{
    color = saturate(color);
    return lerp(color * 12.92, 1.055 * pow(color, 1.0 / 2.4) - 0.055, step(0.0031308, color));
}

// SV_Position.w は投影時の w の逆数なので、View 空間の奥行き Log を除算せず復元できる
uint2 pixel_lights(float4 pixel)
{
    const uint2 allLights = uint2(k_clusterOverflow, pointLightCount);
    [branch]
    if ((lightingFlags & k_clusteredLighting) == 0 || !(pixel.w > 0.0 && pixel.w <= k_maxFloat))
    {
        return allLights;
    }
    const float2 xy = pixel.xy * clusterInverseSize * k_clusterDimensions.xy;
    const uint2 tile = uint2(clamp(xy, 0.0, float2(k_clusterDimensions.xy - 1u)));
    const float slice = (-log2(pixel.w) - clusterLogNear) * clusterLogDepthScale;
    const uint depth = uint(clamp(slice, 0.0, float(k_clusterDimensions.z - 1u)));
    const uint index = (depth * k_clusterDimensions.y + tile.y) * k_clusterDimensions.x + tile.x;
    const uint2 range = clusterRanges[index];
    return range.y == k_clusterOverflow ? allLights : range;
}

// Forward と Overflow は線形の順序を使い、通常クラスタだけ Index Buffer を読む
uint light_index(uint first, uint localIndex)
{
    [branch]
    if (first == k_clusterOverflow)
    {
        return localIndex;
    }
    return clusterLightIndices[first + localIndex];
}

// 線形空間で反射分を合計する。距離の減衰はライトの範囲境界で滑らかにゼロになる
float3 evaluate_lighting(float3 position, float3 worldNormal, uint2 lights)
{
    float3 irradiance = ambientLight;
    const float normalLengthSquared = dot(worldNormal, worldNormal);
    if (normalLengthSquared > 0.0)
    {
        const float3 normal = worldNormal * rsqrt(normalLengthSquared);
        for (uint index = 0; index < directionalLightCount; ++index)
        {
            const LightRecord light = sceneLights[pointLightCount + index];
            const float noL = saturate(dot(normal, -light.positionOrDirection));
            irradiance += light.color * (light.intensity * noL);
        }
        for (uint index = 0; index < lights.y; ++index)
        {
            const LightRecord light = sceneLights[light_index(lights.x, index)];
            const float3 offset = light.positionOrDirection - position;
            const float distanceToLight = length(offset);
            if (distanceToLight > 0.0 && distanceToLight < light.range)
            {
                const float diffuse = saturate(dot(normal, offset / distanceToLight));
                const float attenuation = 1.0 - distanceToLight / light.range;
                irradiance += (light.color * light.intensity) * (diffuse * attenuation * attenuation);
            }
        }
    }
    // 有限な強度の加算が Overflow しても、黒の Color と乗算して NaN にしない
    return min(irradiance, k_maxFloat);
}

// 点光源の反射を GGX 分布、相関 Smith 可視性、Schlick Fresnel で求める
float3 evaluate_direct_pbr(float3 normal, float3 toLight, float3 toEye, float noL, float3 f0, float3 diffuse,
                           float alphaSquared)
{
    const float noV = saturate(dot(normal, toEye));
    const float3 halfDirection = toLight + toEye;
    const float halfLengthSquared = dot(halfDirection, halfDirection);
    if (noV <= 0.0 || halfLengthSquared <= 0.0)
    {
        return (1.0 - f0) * diffuse;
    }
    const float3 halfway = halfDirection * rsqrt(halfLengthSquared);
    const float noH = saturate(dot(normal, halfway));
    const float voH = saturate(dot(toEye, halfway));
    const float noH2 = noH * noH;
    const float distributionTerm = (1.0 - noH2) + noH2 * alphaSquared;
    const float distribution = (alphaSquared / 3.141592654) / (distributionTerm * distributionTerm);
    const float viewTerm = noL * sqrt(noV * noV * (1.0 - alphaSquared) + alphaSquared);
    const float lightTerm = noV * sqrt(noL * noL * (1.0 - alphaSquared) + alphaSquared);
    const float visibility = 0.5 / max(viewTerm + lightTerm, 1e-5);
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - voH, 5.0);
    return (1.0 - fresnel) * diffuse + (distribution * visibility) * fresnel;
}

// 環境光は拡散成分だけに適用し、鏡面反射は View ごとの視線と既存の点光源から求める
float3 evaluate_pbr_lighting(float3 position, float3 worldNormal, float3 baseColor, float metallic, float roughness,
                              uint2 lights)
{
    const float3 diffuseColor = baseColor * (1.0 - metallic);
    float3 litColor = diffuseColor * ambientLight;
    const float normalLengthSquared = dot(worldNormal, worldNormal);
    if (!(normalLengthSquared > 0.0 && normalLengthSquared <= k_maxFloat))
    {
        return litColor;
    }
    const float3 normal = worldNormal * rsqrt(normalLengthSquared);
    const float3 eyeOffset = viewPosition - position;
    const float eyeLengthSquared = dot(eyeOffset, eyeOffset);
    const bool hasEye = (lightingFlags & k_viewPositionValid) != 0 && eyeLengthSquared > 0.0 &&
                        eyeLengthSquared <= k_maxFloat;
    const float3 toEye = hasEye ? eyeOffset * rsqrt(eyeLengthSquared) : 0.0;
    const float3 f0 = lerp(float3(0.04, 0.04, 0.04), baseColor, metallic);
    const float3 diffuse = diffuseColor / 3.141592654;
    // 画素より狭い鏡面ローブでも除算の分母を有限に保つため、評価時だけ粗さに下限を置く
    const float alpha = max(roughness * roughness, 0.0025);
    const float alphaSquared = alpha * alpha;
    for (uint index = 0; index < directionalLightCount; ++index)
    {
        const LightRecord light = sceneLights[pointLightCount + index];
        const float3 toLight = -light.positionOrDirection;
        const float noL = saturate(dot(normal, toLight));
        if (noL > 0.0)
        {
            // 点光源と同じ BRDF に対し、距離減衰なしで線形光の寄与を加える
            const float3 radiance = min(light.color * (light.intensity * noL), k_maxFloat);
            litColor += evaluate_direct_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared) * radiance;
        }
    }
    for (uint index = 0; index < lights.y; ++index)
    {
        const LightRecord light = sceneLights[light_index(lights.x, index)];
        const float3 offset = light.positionOrDirection - position;
        const float distanceToLight = length(offset);
        if (distanceToLight > 0.0 && distanceToLight < light.range)
        {
            const float3 toLight = offset / distanceToLight;
            const float noL = saturate(dot(normal, toLight));
            if (noL > 0.0)
            {
                const float attenuation = 1.0 - distanceToLight / light.range;
                const float3 radiance = (light.color * light.intensity) * (noL * attenuation * attenuation);
                litColor += evaluate_direct_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared) * radiance;
            }
        }
    }
    return min(litColor, k_maxFloat);
}

// 上書きは色だけを変更する。Material の Texture と既定の面色は必要に応じて引き続き使う
float4 ps_main(PixelInput input) : SV_Target0
{
    const bool hasOverride = input.baseColorOverride.a >= 0.0;
    const bool lightingEnabled = (lightingFlags & k_lightingEnabled) != 0;
    uint metallicRoughnessBinding = 0;
    float2 metallicRoughness = float2(0.0, 1.0);
    float4 color;
    if (input.materialId == 0)
    {
        if (!hasOverride && !lightingEnabled)
        {
            return float4(input.color, 1.0);
        }
        color = hasOverride ? input.baseColorOverride : float4(decode_srgb(input.color), 1.0);
    }
    else
    {
        const MaterialRecord material = materials[input.materialId];
        const float4 texel = material.textureIndex == 0
            ? float4(1, 1, 1, 1)
            : materialTextures[NonUniformResourceIndex(material.textureIndex)].Sample(materialSampler, input.uv);
        color = (hasOverride ? input.baseColorOverride : material.baseColor) * texel;
        metallicRoughnessBinding = material.metallicRoughnessBinding;
        metallicRoughness = float2(material.metallic, material.roughness);
    }

    [branch]
    if (lightingEnabled)
    {
        const uint2 lights = pixel_lights(input.position);
        [branch]
        if (metallicRoughnessBinding != 0)
        {
            [branch]
            if (metallicRoughnessBinding > 1)
            {
                // 線形の B は金属度、G は粗さ。Material 固有の係数でそれぞれを調整する
                const uint slot = NonUniformResourceIndex(metallicRoughnessBinding - 1);
                metallicRoughness *= materialTextures[slot].Sample(materialSampler, input.uv).bg;
            }
            color.rgb = evaluate_pbr_lighting(input.worldPosition, input.worldNormal, color.rgb,
                                              metallicRoughness.x, metallicRoughness.y, lights);
        }
        else
        {
            color.rgb *= evaluate_lighting(input.worldPosition, input.worldNormal, lights);
        }
    }
    // 不透明 Mesh の描画結果は Editor の View でも合成するため、出力 Alpha を 1 に固定する
    return float4(encode_srgb(color.rgb), 1.0f);
}
