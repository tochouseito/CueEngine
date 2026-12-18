#include "DeferredGBuffer.hlsli"
#include "ColorEncoding.hlsli"

// バッチのインスタンス範囲の先頭。Command Signature の先頭 DWORD と対応する
cbuffer DrawRecord : register(b0)
{
    uint instanceStart;
};

cbuffer LightingFrame : register(b1)
{
    float3 ambientLight;
    uint localLightCount;
    float3 viewPosition;
    uint lightingFlags;
    float2 clusterInverseSize;
    float clusterLogNear;
    float clusterLogDepthScale;
    uint3 clusterDimensions;
    uint directionalLightCount;
};

cbuffer SpecularIblFrame : register(b3)
{
    float2 environmentRotation;
    float environmentIntensity;
    float environmentMaxMip;
};

static const uint k_lightingEnabled = 1;
static const uint k_viewPositionValid = 2;
static const uint k_clusteredLighting = 4;
static const uint k_directionalShadowEnabled = 8;
static const uint k_spotShadowEnabled = 16;
static const uint k_pointShadowEnabled = 32;
static const uint k_halfLambertDiffuse = 64;
static const uint k_diffuseIblEnabled = 128;
static const uint k_directionalShadowIndexShift = 8;
static const uint k_directionalShadowIndexMask = 0xffu;
static const uint k_spotLightCountShift = 16;
static const uint k_shadowMatrixRecordCount = 2;
static const uint k_maxSpotShadowCount = 4;
static const uint k_maxShadowRecords = (1 + k_maxSpotShadowCount) * k_shadowMatrixRecordCount + 1;
static const int k_directionalShadowSize = 2048;
static const int k_pointShadowSize = 512;
static const int k_pointShadowAtlasY = 2048;
static const uint k_clusterOverflow = 0xffffffffu;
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
    uint alphaMode;
    float alphaCutoff;
};

StructuredBuffer<Candidate> candidates : register(t1);
StructuredBuffer<uint> instanceIndices : register(t2);
StructuredBuffer<MaterialRecord> materials : register(t3);
#ifndef CUE_SCENE_DIRECT_HEAP
// 既定 Variant は Tier 1 に合わせ、対応 GPU 向けの Variant は Table を拡張する
#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif
Texture2D<float4> materialTextures[CUE_SCENE_TEXTURE_COUNT - 1] : register(t0, space1);
#endif
TextureCube<float4> specularEnvironment : register(t0, space2);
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
// 点光源とスポットライトの Index をクラスタと共有し、平行光源、スポットの角度情報を続ける
// 有効な影の ViewProjection を平行光源、スポットライトの順に各 2 Record で格納し、点光源の投影係数を続ける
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

// Mesh Shader は面全体で同じ Material と色上書きを候補 ID 一つで渡す
struct MeshPixelInput
{
    float4 position : SV_Position;
    float3 color : COLOR0;
    float2 uv : TEXCOORD0;
    nointerpolation uint candidateIndex : TEXCOORD1;
    float3 worldPosition : TEXCOORD3;
    float3 worldNormal : TEXCOORD4;
};

// 補間が必要な値は Vertex Shader と同じ変換結果を使う
MeshPixelInput make_mesh_pixel_input(PixelInput a_input, uint a_candidateIndex)
{
    MeshPixelInput output;
    output.position = a_input.position;
    output.color = a_input.color;
    output.uv = a_input.uv;
    output.candidateIndex = a_candidateIndex;
    output.worldPosition = a_input.worldPosition;
    output.worldNormal = a_input.worldNormal;
    return output;
}

// Mesh Shader が面の向きに使った Clip 座標をそのまま Forward へ渡す
PixelInput transform_vertex_with_clip(VertexInput a_input, Candidate a_candidate, float4 a_clip)
{
    PixelInput output;
    output.position = a_clip;
    output.color = 0.15 + 0.75 * abs(a_input.normal);
    output.uv = a_input.uv;
    output.materialId = a_candidate.materialId;
    output.baseColorOverride = a_candidate.baseColorOverride;
    output.worldPosition = 0.0;
    output.worldNormal = 0.0;
    // ライトを指定しない既存 Scene では World / 法線用の追加バッファを読まない
    [branch]
    if ((lightingFlags & k_lightingEnabled) != 0)
    {
        const LightingTransform lighting = lightingTransforms[a_candidate.transformIndex];
        output.worldPosition = mul(float4(a_input.position, 1.0), lighting.world).xyz;
        output.worldNormal = a_input.normal.x * lighting.normalX.xyz +
                             a_input.normal.y * lighting.normalY.xyz +
                             a_input.normal.z * lighting.normalZ.xyz;
    }
    return output;
}

// Vertex Shader と Mesh Shader で Forward に渡す属性を揃える
PixelInput transform_vertex(VertexInput a_input, Candidate a_candidate)
{
    const float4 clip = mul(float4(a_input.position, 1.0), transforms[a_candidate.transformIndex].worldViewProjection);
    return transform_vertex_with_clip(a_input, a_candidate, clip);
}

// バッチの各インスタンスに対応するワールド変換と Material を参照する
PixelInput vs_main(VertexInput a_input, uint a_instanceId : SV_InstanceID)
{
    const Candidate candidate = candidates[instanceIndices[instanceStart + a_instanceId]];
    return transform_vertex(a_input, candidate);
}

struct SkinInfluences
{
    uint2 packedJoints;
    float4 weights;
};

struct SkinnedObjectRecord
{
    row_major float4x4 worldViewProjection;
    LightingTransform world;
    float4 baseColorOverride;
};

cbuffer SkinDrawRecord : register(b2)
{
    uint skinMaterialId;
    uint translucentSkinEnabled;
};

StructuredBuffer<SkinInfluences> skinInfluences : register(t72);
StructuredBuffer<LightingTransform> skinPalette : register(t73);
StructuredBuffer<SkinnedObjectRecord> skinObjects : register(t74);

PixelInput vs_skinned(VertexInput a_input, uint a_vertex : SV_VertexID);

// 静的 Mesh と骨格 Mesh を同じ半透明 Pass で並べ替え、静的な場合は姿勢 Buffer を参照しない
PixelInput vs_translucent(VertexInput a_input, uint a_vertex : SV_VertexID)
{
    [branch]
    if (translucentSkinEnabled != 0)
    {
        return vs_skinned(a_input, a_vertex);
    }
    const SkinnedObjectRecord object = skinObjects[0];
    PixelInput output;
    output.position = mul(float4(a_input.position, 1.0), object.worldViewProjection);
    output.color = 0.15 + 0.75 * abs(a_input.normal);
    output.uv = a_input.uv;
    output.materialId = skinMaterialId;
    output.baseColorOverride = object.baseColorOverride;
    output.worldPosition = mul(float4(a_input.position, 1.0), object.world.world).xyz;
    output.worldNormal = a_input.normal.x * object.world.normalX.xyz +
                         a_input.normal.y * object.world.normalY.xyz + a_input.normal.z * object.world.normalZ.xyz;
    return output;
}

// 入力 VB の原点を Model の先頭に合わせ、同じ Vertex ID で重みを読む
PixelInput vs_skinned(VertexInput a_input, uint a_vertex : SV_VertexID)
{
    const SkinInfluences influences = skinInfluences[a_vertex];
    const uint4 joints = uint4(influences.packedJoints.x & 0xffff, influences.packedJoints.x >> 16,
                               influences.packedJoints.y & 0xffff, influences.packedJoints.y >> 16);
    float3 position = 0.0;
    float3 normal = 0.0;
    float totalWeight = 0.0;
    [unroll]
    for (uint index = 0; index < 4; ++index)
    {
        const float weight = influences.weights[index];
        if (weight > 0.0)
        {
            const LightingTransform bone = skinPalette[joints[index]];
            position += weight * mul(float4(a_input.position, 1.0), bone.world).xyz;
            const float3 transformed = a_input.normal.x * bone.normalX.xyz +
                                       a_input.normal.y * bone.normalY.xyz + a_input.normal.z * bone.normalZ.xyz;
            const float lengthSquared = dot(transformed, transformed);
            if (lengthSquared > 0.00000001)
            {
                normal += weight * transformed * rsqrt(lengthSquared);
            }
            totalWeight += weight;
        }
    }
    // 静止部分や法線が打ち消し合う場合は、基準頂点の値を保つ
    position = totalWeight > 0.0 ? position / totalWeight : a_input.position;
    const float normalLengthSquared = dot(normal, normal);
    normal = normalLengthSquared > 0.00000001 ? normal * rsqrt(normalLengthSquared) : a_input.normal;

    const SkinnedObjectRecord object = skinObjects[0];
    PixelInput output;
    output.position = mul(float4(position, 1.0), object.worldViewProjection);
    output.color = 0.15 + 0.75 * abs(normal);
    output.uv = a_input.uv;
    output.materialId = skinMaterialId;
    output.baseColorOverride = object.baseColorOverride;
    output.worldPosition = mul(float4(position, 1.0), object.world.world).xyz;
    output.worldNormal = normal.x * object.world.normalX.xyz +
                         normal.y * object.world.normalY.xyz + normal.z * object.world.normalZ.xyz;
    return output;
}

// 既定の面色は表示値で定義されているため、照明を掛ける場合だけ線形色へ戻す
float3 decode_srgb(float3 color)
{
    return lerp(color / 12.92, pow((color + 0.055) / 1.055, 2.4), step(0.04045, color));
}

// Forward と Deferred が渡した正の View 空間奥行きで対数区画を選ぶ
uint2 pixel_lights(float2 a_pixel, float a_viewDepth)
{
    const uint2 allLights = uint2(k_clusterOverflow, localLightCount);
    [branch]
    if ((lightingFlags & k_clusteredLighting) == 0 || !(a_viewDepth > 0.0 && a_viewDepth <= k_maxFloat))
    {
        return allLights;
    }
    const float2 xy = a_pixel * clusterInverseSize * clusterDimensions.xy;
    const uint2 tile = uint2(clamp(xy, 0.0, float2(clusterDimensions.xy - 1u)));
    const float slice = (log2(a_viewDepth) - clusterLogNear) * clusterLogDepthScale;
    const uint depth = uint(clamp(slice, 0.0, float(clusterDimensions.z - 1u)));
    const uint index = (depth * clusterDimensions.y + tile.y) * clusterDimensions.x + tile.x;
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

// ライト一覧の後ろの固定位置に、平行光、スポット、点光源の影データを並べる
uint shadow_matrix_start()
{
    return localLightCount + directionalLightCount + (lightingFlags >> k_spotLightCountShift);
}

#ifndef CUE_SCENE_DIRECT_HEAP
// 各深度と比較してから補間し、隣のライトのタイルを PCF が参照しないようにする
float sample_shadow_tile(int2 a_tileOrigin, int a_size, uint a_matrixStart, float3 a_worldPosition, float a_depthBias)
{
    const LightRecord firstRows = sceneLights[a_matrixStart];
    const LightRecord lastRows = sceneLights[a_matrixStart + 1u];
    const float4x4 lightViewProjection = float4x4(
        float4(firstRows.positionOrDirection, firstRows.range), float4(firstRows.color, firstRows.intensity),
        float4(lastRows.positionOrDirection, lastRows.range), float4(lastRows.color, lastRows.intensity));
    const float4 clip = mul(float4(a_worldPosition, 1.0), lightViewProjection);
    if (!all(isfinite(clip)) || clip.w <= 0.0)
    {
        return 1.0;
    }
    const float3 ndc = clip.xyz / clip.w;
    const float2 uv = ndc.xy * float2(0.5, -0.5) + 0.5;
    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z < 0.0 || ndc.z > 1.0)
    {
        return 1.0;
    }

    // Material が利用しない Slot 0 から、指定された Tile 内の Texel だけを読む
    const float2 texel = uv * a_size - 0.5;
    const float2 baseTexel = floor(texel);
    const int2 lastTexel = int2(a_size - 1, a_size - 1);
    const int2 lower = a_tileOrigin + clamp(int2(baseTexel), int2(0, 0), lastTexel);
    const int2 upper = a_tileOrigin + clamp(int2(baseTexel) + 1, int2(0, 0), lastTexel);
    const float4 depths = float4(
        materialTextures[0].Load(int3(lower.x, lower.y, 0)).r,
        materialTextures[0].Load(int3(upper.x, lower.y, 0)).r,
        materialTextures[0].Load(int3(lower.x, upper.y, 0)).r,
        materialTextures[0].Load(int3(upper.x, upper.y, 0)).r);

    const float receiverDepth = ndc.z - a_depthBias;
    const float4 visible = step(receiverDepth, depths);
    const float2 weight = texel - baseTexel;
    return lerp(lerp(visible.x, visible.y, weight.x), lerp(visible.z, visible.w, weight.x), weight.y);
}

// 透視投影では深度の差が遠方ほど小さくなるため、Receiver Bias をライトまでの距離に適用する
float perspective_shadow_bias(float a_range, float a_noL, float a_distance)
{
    const float k_minDistanceBias = 0.001;
    const float k_maxDistanceBias = 0.01;
    const float k_rangeBiasFraction = 0.0002;
    const float baseBias = clamp(a_range * k_rangeBiasFraction, k_minDistanceBias, k_maxDistanceBias);
    return min(baseBias * (1.0 + 4.0 * (1.0 - a_noL)), a_distance * 0.05);
}

struct PointShadowFace
{
    float3 forward;
    float3 right;
    float3 up;
    uint index;
};

// CPU の -Z 前方 View と同じ順序で、光線が最初に交差する面とその正立基底を選ぶ
PointShadowFace point_shadow_face(float3 a_ray)
{
    const float3 magnitude = abs(a_ray);
    PointShadowFace face;
    if (magnitude.x >= magnitude.y && magnitude.x >= magnitude.z)
    {
        const bool positive = a_ray.x >= 0.0;
        face.forward = float3(positive ? 1.0 : -1.0, 0.0, 0.0);
        face.index = positive ? 0u : 1u;
    }
    else if (magnitude.y >= magnitude.z)
    {
        const bool positive = a_ray.y >= 0.0;
        face.forward = float3(0.0, positive ? 1.0 : -1.0, 0.0);
        face.index = positive ? 2u : 3u;
    }
    else
    {
        const bool positive = a_ray.z >= 0.0;
        face.forward = float3(0.0, 0.0, positive ? 1.0 : -1.0);
        face.index = positive ? 4u : 5u;
    }
    const float3 reference = face.index == 2u || face.index == 3u ? float3(0.0, 0.0, 1.0)
                                                                 : float3(0.0, 1.0, 0.0);
    face.right = cross(face.forward, reference);
    face.up = cross(face.right, face.forward);
    return face;
}

// 90° View の投影先を面内の Texture 座標に変換する
float2 point_shadow_uv(PointShadowFace a_face, float3 a_ray)
{
    const float2 ndc = float2(dot(a_ray, a_face.right), dot(a_ray, a_face.up)) / dot(a_ray, a_face.forward);
    return ndc * float2(0.5, -0.5) + 0.5;
}

// 面の外にある PCF Tap を隣の面へ投影し直し、比較は実際に読み出す Texel の光線上で行う
float sample_point_shadow_tap(PointShadowFace a_face, int2 a_texel, float3 a_depth, float a_distance,
                              float3 a_normal, float a_planeOffset)
{
    PointShadowFace face = a_face;
    int2 texel = a_texel;
    [branch]
    if (any(texel < 0) || any(texel >= k_pointShadowSize))
    {
        const float2 uv = (float2(texel) + 0.5) / k_pointShadowSize;
        const float2 ndc = (uv - 0.5) * float2(2.0, -2.0);
        const float3 ray = a_face.forward + a_face.right * ndc.x + a_face.up * ndc.y;
        face = point_shadow_face(ray);
        texel = clamp(int2(point_shadow_uv(face, ray) * k_pointShadowSize), 0, k_pointShadowSize - 1);
    }
    const float2 ndc = ((float2(texel) + 0.5) / k_pointShadowSize - 0.5) * float2(2.0, -2.0);
    const float3 ray = face.forward + face.right * ndc.x + face.up * ndc.y;
    const float radialDepth = a_distance * rsqrt(1.0 + dot(ndc, ndc));
    // Tap の光線と Receiver の接平面を交差させ、傾いた面を自己遮蔽しないようにする
    // 接平面とほぼ平行な光線で補正が発散しないよう、距離から求めた深度の近傍に制限する
    const float facing = -dot(a_normal, ray);
    const float k_planeDepthLimit = 0.05;
    const float viewDepth = a_planeOffset > 0.0 && facing > 0.0
        ? clamp(a_planeOffset / facing, radialDepth * (1.0 - k_planeDepthLimit), radialDepth * (1.0 + k_planeDepthLimit))
        : radialDepth;
    if (viewDepth < a_depth.z)
    {
        return 1.0;
    }
    const int2 tileOrigin = int2(int(face.index) * k_pointShadowSize, k_pointShadowAtlasY);
    const float depth = materialTextures[0].Load(int3(tileOrigin + texel, 0)).r;
    const float k_roundingBias = 1.0e-7;
    const float receiverDepth = saturate(a_depth.x + a_depth.y / viewDepth - k_roundingBias);
    return step(receiverDepth, depth);
}

// 選択中の点光源にだけ、面をまたぐ 2×2 PCF を掛ける
float sample_point_shadow(uint a_lightIndex, float3 a_toLight, float a_distanceToLight, float a_range,
                          float3 a_normal, float a_cosine)
{
    const uint pointRecordIndex = shadow_matrix_start() + k_maxShadowRecords - 1;
    const LightRecord projection = sceneLights[pointRecordIndex];
    [branch]
    if (a_lightIndex != uint(projection.range))
    {
        return 1.0;
    }
    const float3 direction = -a_toLight;
    const PointShadowFace face = point_shadow_face(direction);
    const float2 texel = saturate(point_shadow_uv(face, direction)) * k_pointShadowSize - 0.5;
    const int2 baseTexel = int2(floor(texel));
    const float2 weight = frac(texel);
    const float distanceToLight = a_distanceToLight -
        perspective_shadow_bias(a_range, saturate(a_cosine), a_distanceToLight);
    // 背面も受光する場合は接平面の法線をライト側へ向け、同じ平面との交点を使う
    const float3 planeNormal = a_cosine < 0.0 ? -a_normal : a_normal;
    const float planeOffset = distanceToLight * saturate(abs(a_cosine));
    const float3 depth = projection.positionOrDirection;
    // 面を選び直す処理を 4 組に展開せず、Debug の GPU 検証でも同じ処理を使い回す
    float4 visible = 0.0;
    [loop]
    for (int tap = 0; tap < 4; ++tap)
    {
        const int2 offset = int2(tap & 1, tap >> 1);
        visible[tap] = sample_point_shadow_tap(face, baseTexel + offset, depth, distanceToLight, planeNormal, planeOffset);
    }
    return lerp(lerp(visible.x, visible.y, weight.x), lerp(visible.z, visible.w, weight.x), weight.y);
}
#endif

// 有効な平行光源と一致したときだけ、左タイルを参照する
float sample_directional_shadow(uint a_lightIndex, float3 a_worldPosition, float a_noL)
{
#ifndef CUE_SCENE_DIRECT_HEAP
    [branch]
    if ((lightingFlags & k_directionalShadowEnabled) != 0 &&
        a_lightIndex == ((lightingFlags >> k_directionalShadowIndexShift) & k_directionalShadowIndexMask))
    {
        // 正射影は深度が線形なので、既存の深度 Bias をそのまま適用できる
        const float k_constantDepthBias = 0.0002;
        const float k_grazingDepthBias = 0.0008;
        const float bias = k_constantDepthBias + k_grazingDepthBias * (1.0 - a_noL);
        return sample_shadow_tile(int2(0, 0), k_directionalShadowSize, shadow_matrix_start(), a_worldPosition, bias);
    }
#endif
    return 1.0;
}

// 距離減衰は呼出側が扱い、ここでは角度減衰と選択された光源の影を求める
float local_light_visibility(uint a_lightIndex, float3 a_position, float3 a_toLight, float a_distanceToLight,
                             float a_range, float3 a_normal, float a_cosine, bool a_receivesShadows)
{
    const uint spotCount = lightingFlags >> k_spotLightCountShift;
    const uint firstSpot = localLightCount - spotCount;
    [branch]
    if (a_lightIndex < firstSpot)
    {
#ifndef CUE_SCENE_DIRECT_HEAP
        [branch]
        if (a_receivesShadows && (lightingFlags & k_pointShadowEnabled) != 0)
        {
            return sample_point_shadow(a_lightIndex, a_toLight, a_distanceToLight, a_range, a_normal, a_cosine);
        }
#endif
        return 1.0;
    }
    const LightRecord cone = sceneLights[localLightCount + directionalLightCount + (a_lightIndex - firstSpot)];
    const float cosAngle = dot(-a_toLight, cone.positionOrDirection);
    const float angular = smoothstep(cone.range, cone.color.x, cosAngle);
#ifndef CUE_SCENE_DIRECT_HEAP
    [branch]
    if (a_receivesShadows && (lightingFlags & k_spotShadowEnabled) != 0 && cone.intensity > 0.0 &&
        angular > 0.0)
    {
        const uint slot = uint(cone.intensity) - 1;
        const int size = int(cone.color.y);
        const int2 tileOrigin = int2(k_directionalShadowSize + int(slot % 2) * size, int(slot / 2) * size);
        const uint matrixStart = shadow_matrix_start() + (slot + 1) * k_shadowMatrixRecordCount;
        const float bias = perspective_shadow_bias(a_range, saturate(a_cosine), a_distanceToLight);
        const float3 receiver = a_position + a_toLight * bias;
        const float k_roundingBias = 1.0e-7;
        return angular * sample_shadow_tile(tileOrigin, size, matrixStart, receiver, k_roundingBias);
    }
#endif
    return angular;
}

// 拡散への寄与だけを変え、鏡面反射と Shadow Bias には幾何学上の角度を使う
float diffuse_weight(float a_cosine)
{
    if ((lightingFlags & k_halfLambertDiffuse) != 0)
    {
        const float wrapped = saturate(a_cosine * 0.5 + 0.5);
        return wrapped * wrapped;
    }
    return saturate(a_cosine);
}

// 背景と同じ Y 回転で World 法線を Cubemap 空間に移して、Cook 済みの拡散照度を評価する
float3 evaluate_ambient_light(float3 a_worldNormal)
{
    [branch]
    if ((lightingFlags & k_diffuseIblEnabled) == 0)
    {
        return ambientLight;
    }
    const uint start = shadow_matrix_start() + k_maxShadowRecords;
    const LightRecord sh01 = sceneLights[start];
    const LightRecord sh23 = sceneLights[start + 1];
    const LightRecord sh45 = sceneLights[start + 2];
    const LightRecord sh67 = sceneLights[start + 3];
    const LightRecord sh8 = sceneLights[start + 4];
    const float cosine = sh8.color.x;
    const float sine = sh8.color.y;
    const float x = cosine * a_worldNormal.x - sine * a_worldNormal.z;
    const float y = a_worldNormal.y;
    const float z = sine * a_worldNormal.x + cosine * a_worldNormal.z;
    const float3 irradiance = sh01.positionOrDirection + sh01.color * y +
                              sh23.positionOrDirection * z + sh23.color * x +
                              sh45.positionOrDirection * (x * y) + sh45.color * (y * z) +
                              sh67.positionOrDirection * (3.0 * z * z - 1.0) + sh67.color * (x * z) +
                              sh8.positionOrDirection * (x * x - y * y);
    // 低次の SH で鋭い光を近似すると、暗い方向に小さな負値が出る場合がある
    return min(max(irradiance, 0.0) * sh8.color.z, k_maxFloat);
}

// 線形空間で反射分を合計する。距離の減衰はライトの範囲境界で滑らかにゼロになる
float3 evaluate_lighting(float3 a_position, float3 a_worldNormal, uint2 a_lights, bool a_receivesShadows)
{
    float3 irradiance = ambientLight;
    const float normalLengthSquared = dot(a_worldNormal, a_worldNormal);
    if (normalLengthSquared > 0.0 && normalLengthSquared <= k_maxFloat)
    {
        const float3 normal = a_worldNormal * rsqrt(normalLengthSquared);
        irradiance = evaluate_ambient_light(normal);
        for (uint index = 0; index < directionalLightCount; ++index)
        {
            const LightRecord light = sceneLights[localLightCount + index];
            const float cosine = dot(normal, -light.positionOrDirection);
            const float diffuse = diffuse_weight(cosine);
            if (diffuse > 0.0)
            {
                const float visibility = a_receivesShadows ?
                    sample_directional_shadow(index, a_position, saturate(cosine)) : 1.0;
                irradiance += light.color * (light.intensity * (diffuse * visibility));
            }
        }
        for (uint index = 0; index < a_lights.y; ++index)
        {
            const uint lightIndex = light_index(a_lights.x, index);
            const LightRecord light = sceneLights[lightIndex];
            const float3 offset = light.positionOrDirection - a_position;
            const float distanceToLight = length(offset);
            if (distanceToLight > 0.0 && distanceToLight < light.range)
            {
                const float3 toLight = offset / distanceToLight;
                const float cosine = dot(normal, toLight);
                const float diffuse = diffuse_weight(cosine);
                if (diffuse > 0.0)
                {
                    const float attenuation = 1.0 - distanceToLight / light.range;
                    const float visibility = local_light_visibility(lightIndex, a_position, toLight, distanceToLight,
                                                                    light.range, normal, cosine, a_receivesShadows);
                    irradiance += (light.color * light.intensity) * (diffuse * attenuation * attenuation * visibility);
                }
            }
        }
    }
    // 有限な強度の加算が Overflow しても、黒の Color と乗算して NaN にしない
    return min(irradiance, k_maxFloat);
}

// 直接光の反射を GGX 分布、相関 Smith 可視性、Schlick Fresnel で求める
float3 evaluate_direct_pbr(float3 normal, float3 toLight, float3 toEye, float noL, float3 f0, float3 diffuse,
                           float alphaSquared, float diffuseWeight)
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
    // 呼出側の光量に拡散係数を掛けるため、鏡面項の重みを幾何学上の N·L に戻す
    const float specularScale = noL == diffuseWeight ? 1.0 : noL / diffuseWeight;
    return (1.0 - fresnel) * diffuse + (distribution * visibility) * fresnel * specularScale;
}

// Split Sum の BRDF 項を Lazarov／Karis の DFG 近似で求める
// https://www.unrealengine.com/blog/physically-based-shading-on-mobile
float3 evaluate_specular_ibl(float3 a_normal, float3 a_toEye, float3 a_f0, float a_roughness)
{
    [branch]
    if (environmentIntensity <= 0.0)
    {
        return 0.0;
    }
    const float noV = saturate(dot(a_normal, a_toEye));
    const float roughness = saturate(a_roughness);
    const float3 reflected = reflect(-a_toEye, a_normal);
    const float3 direction = float3(
        environmentRotation.x * reflected.x - environmentRotation.y * reflected.z,
        reflected.y,
        environmentRotation.y * reflected.x + environmentRotation.x * reflected.z);
    const float3 radiance = specularEnvironment.SampleLevel(materialSampler, direction,
                                                             roughness * environmentMaxMip).rgb;
    const float smoothness = 1.0 - roughness;
    const float fittedVisibility = smoothness * min(smoothness * smoothness, exp2(-9.28 * noV));
    const float fresnel = 1.04 * (fittedVisibility + 0.0425 - 0.0275 * roughness);
    const float scale = 1.04 - 0.572 * roughness - fresnel;
    const float bias = fresnel + 0.022 * roughness - 0.04;
    return min(radiance * saturate(a_f0 * scale + bias) * environmentIntensity, k_maxFloat);
}

// 拡散照度、粗さでぼけた環境反射、直接光を同じ線形色へ合成する
float3 evaluate_pbr_lighting(float3 a_position, float3 a_worldNormal, float3 a_baseColor, float a_metallic,
                             float a_roughness, uint2 a_lights, bool a_receivesShadows, bool a_samplesSpecularIbl)
{
    const float3 diffuseColor = a_baseColor * (1.0 - a_metallic);
    const float normalLengthSquared = dot(a_worldNormal, a_worldNormal);
    if (!(normalLengthSquared > 0.0 && normalLengthSquared <= k_maxFloat))
    {
        return diffuseColor * ambientLight;
    }
    const float3 normal = a_worldNormal * rsqrt(normalLengthSquared);
    float3 litColor = diffuseColor * evaluate_ambient_light(normal);
    const float3 eyeOffset = viewPosition - a_position;
    const float eyeLengthSquared = dot(eyeOffset, eyeOffset);
    const bool hasEye = (lightingFlags & k_viewPositionValid) != 0 && eyeLengthSquared > 0.0 &&
                        eyeLengthSquared <= k_maxFloat;
    const float3 toEye = hasEye ? eyeOffset * rsqrt(eyeLengthSquared) : 0.0;
    const float3 f0 = lerp(float3(0.04, 0.04, 0.04), a_baseColor, a_metallic);
    if (a_samplesSpecularIbl && hasEye)
    {
        litColor += evaluate_specular_ibl(normal, toEye, f0, a_roughness);
    }
    const float3 diffuse = diffuseColor / 3.141592654;
    // 画素より狭い鏡面ローブでも除算の分母を有限に保つため、評価時だけ粗さに下限を置く
    const float alpha = max(a_roughness * a_roughness, 0.0025);
    const float alphaSquared = alpha * alpha;
    for (uint index = 0; index < directionalLightCount; ++index)
    {
        const LightRecord light = sceneLights[localLightCount + index];
        const float3 toLight = -light.positionOrDirection;
        const float cosine = dot(normal, toLight);
        const float diffuseWeight = diffuse_weight(cosine);
        if (diffuseWeight > 0.0)
        {
            // 点光源と同じ BRDF に対し、距離減衰なしで線形光の寄与を加える
            const float noL = saturate(cosine);
            const float visibility = a_receivesShadows ? sample_directional_shadow(index, a_position, noL) : 1.0;
            const float3 radiance = min(light.color * (light.intensity * (diffuseWeight * visibility)), k_maxFloat);
            litColor += evaluate_direct_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared, diffuseWeight) *
                radiance;
        }
    }
    for (uint index = 0; index < a_lights.y; ++index)
    {
        const uint lightIndex = light_index(a_lights.x, index);
        const LightRecord light = sceneLights[lightIndex];
        const float3 offset = light.positionOrDirection - a_position;
        const float distanceToLight = length(offset);
        if (distanceToLight > 0.0 && distanceToLight < light.range)
        {
            const float3 toLight = offset / distanceToLight;
            const float cosine = dot(normal, toLight);
            const float diffuseWeight = diffuse_weight(cosine);
            if (diffuseWeight > 0.0)
            {
                const float noL = saturate(cosine);
                const float attenuation = 1.0 - distanceToLight / light.range;
                const float visibility = local_light_visibility(lightIndex, a_position, toLight, distanceToLight,
                                                                light.range, normal, cosine, a_receivesShadows);
                const float3 radiance = (light.color * light.intensity) *
                    (diffuseWeight * attenuation * attenuation * visibility);
                litColor += evaluate_direct_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared, diffuseWeight) *
                    radiance;
            }
        }
    }
    return min(litColor, k_maxFloat);
}

struct SurfaceRecord
{
    float3 baseColor;
    float alpha;
    float2 metallicRoughness;
    bool usesPbr;
    bool masked;
    float alphaCutoff;
};

// Visibility Resolve では再構築した同一 Triangle の勾配を使い、境界の別 Triangle を参照しない
float4 sample_surface_texture(uint a_slot, float2 a_uv, float2 a_uvDx, float2 a_uvDy)
{
    const uint slot = NonUniformResourceIndex(a_slot);
#ifdef CUE_SCENE_DIRECT_HEAP
    Texture2D<float4> texture = ResourceDescriptorHeap[slot];
    return texture.SampleGrad(materialSampler, a_uv, a_uvDx, a_uvDy);
#else
    return materialTextures[slot].Sample(materialSampler, a_uv);
#endif
}

// Forward と両 GBuffer 経路が同じ Material 解決と色上書きを使う
SurfaceRecord evaluate_surface(PixelInput a_input, bool a_samplesMetallicRoughness,
                               float2 a_uvDx = 0.0, float2 a_uvDy = 0.0)
{
    const bool hasOverride = a_input.baseColorOverride.a >= 0.0;
    SurfaceRecord surface;
    surface.metallicRoughness = float2(0.0, 1.0);
    surface.usesPbr = false;
    surface.alpha = 1.0;
    surface.masked = false;
    surface.alphaCutoff = 0.5;
    if (a_input.materialId == 0)
    {
        surface.baseColor = hasOverride ? a_input.baseColorOverride.rgb : decode_srgb(a_input.color);
        return surface;
    }

    const MaterialRecord material = materials[a_input.materialId];
    const float4 texel = material.textureIndex == 0
        ? float4(1.0, 1.0, 1.0, 1.0)
        : sample_surface_texture(material.textureIndex, a_input.uv, a_uvDx, a_uvDy);
    const float4 factor = hasOverride ? a_input.baseColorOverride : material.baseColor;
    surface.baseColor = factor.rgb * texel.rgb;
    surface.alpha = factor.a * texel.a;
    surface.masked = material.alphaMode == 1;
    surface.alphaCutoff = material.alphaCutoff;
    surface.metallicRoughness = float2(material.metallic, material.roughness);
    surface.usesPbr = material.metallicRoughnessBinding != 0;
    [branch]
    if (a_samplesMetallicRoughness && material.metallicRoughnessBinding > 1)
    {
        // G は粗さ、B は金属度として保持された線形 Texture に Material 係数を掛ける
        surface.metallicRoughness *=
            sample_surface_texture(material.metallicRoughnessBinding - 1, a_input.uv, a_uvDx, a_uvDy).bg;
    }
    return surface;
}

// 両経路で同じライト一覧と反射モデルを使い、表示色への変換は最終出力で一度だけ行う
float4 shade_surface(SurfaceRecord a_surface, float3 a_position, float3 a_normal, float2 a_pixel, float a_viewDepth,
                     bool a_receivesShadows, bool a_samplesSpecularIbl)
{
    float4 color = float4(a_surface.baseColor, 1.0);
    [branch]
    if ((lightingFlags & k_lightingEnabled) != 0)
    {
        const uint2 lights = pixel_lights(a_pixel, a_viewDepth);
        [branch]
        if (a_surface.usesPbr)
        {
            color.rgb = evaluate_pbr_lighting(a_position, a_normal, color.rgb, a_surface.metallicRoughness.x,
                                              a_surface.metallicRoughness.y, lights, a_receivesShadows,
                                              a_samplesSpecularIbl);
        }
        else
        {
            color.rgb *= evaluate_lighting(a_position, a_normal, lights, a_receivesShadows);
        }
    }
    // Editor の View 合成が不透明の描画結果として扱えるよう Alpha を 1 に固定する
    return float4(encode_srgb(color.rgb), color.a);
}

float4 shade_forward(PixelInput a_input, bool a_samplesSpecularIbl)
{
    const bool hasOverride = a_input.baseColorOverride.a >= 0.0;
    const bool hasLighting = (lightingFlags & k_lightingEnabled) != 0;
    if (a_input.materialId == 0 && !hasOverride && !hasLighting)
    {
        // 照明のない既定色は従来通り表示値を直接使う
        return float4(a_input.color, 1.0);
    }
    // Direct3D の Pixel Shader に届く SV_Position.w は補間後の Clip.w で、右手系透視投影では -View.z
    const SurfaceRecord surface = evaluate_surface(a_input, hasLighting);
    if (surface.masked)
    {
        clip(surface.alpha - surface.alphaCutoff);
    }
    return shade_surface(surface, a_input.worldPosition, a_input.worldNormal,
                         a_input.position.xy, a_input.position.w, true, a_samplesSpecularIbl);
}

float4 ps_main(PixelInput a_input) : SV_Target0
{
    return shade_forward(a_input, true);
}

float4 ps_translucent(PixelInput a_input) : SV_Target0
{
    const bool hasLighting = (lightingFlags & k_lightingEnabled) != 0;
    const SurfaceRecord surface = evaluate_surface(a_input, hasLighting);
    const float alpha = saturate(surface.alpha);
    clip(alpha - 1.0e-6);
    const float4 lit = shade_surface(surface, a_input.worldPosition, a_input.worldNormal,
                                    a_input.position.xy, a_input.position.w, true, true);
    return float4(lit.rgb, alpha);
}

// Mesh Shader の出力を小さく保ち、候補の値を取得して共通の Forward Shading に渡す
float4 ps_mesh_slim(MeshPixelInput a_input) : SV_Target0
{
    const Candidate candidate = candidates[a_input.candidateIndex];
    PixelInput input;
    input.position = a_input.position;
    input.color = a_input.color;
    input.uv = a_input.uv;
    input.materialId = candidate.materialId;
    input.baseColorOverride = candidate.baseColorOverride;
    input.worldPosition = a_input.worldPosition;
    input.worldNormal = a_input.worldNormal;
    return shade_forward(input, false);
}

cbuffer DeferredFrame : register(b2)
{
    row_major float4x4 inverseView;
    float4 deferredProjection;
};

Texture2D<float4> gbufferBaseMetallic : register(t4);
Texture2D<float4> gbufferNormalRoughnessModel : register(t5);
Texture2D<float> gbufferDepth : register(t6);

GBufferOutput ps_gbuffer(PixelInput a_input)
{
    const SurfaceRecord surface = evaluate_surface(a_input, true);
    if (surface.masked)
    {
        clip(surface.alpha - surface.alphaCutoff);
    }
    return pack_gbuffer(surface.baseColor, surface.metallicRoughness, a_input.worldNormal, surface.usesPbr);
}

float4 ps_deferred(float4 a_pixel : SV_Position, float2 a_uv : TEXCOORD0) : SV_Target0
{
    const int3 address = int3(int2(a_pixel.xy), 0);
    const float4 normalRoughnessModel = gbufferNormalRoughnessModel.Load(address);
    if (normalRoughnessModel.w == k_gbufferEmpty)
    {
        // Clear した FinalColor を背景として残す
        discard;
    }
    const float4 baseMetallic = gbufferBaseMetallic.Load(address);
    const float depth = gbufferDepth.Load(address);
    const float2 ndc = a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    // depth = -DepthScale + DepthTranslation / Clip.w から、View の位置と Clip.w の逆数を戻す
    const float reciprocalW = (depth + deferredProjection.z) / deferredProjection.w;
    const float3 view = float3(ndc / deferredProjection.xy, -1.0) / reciprocalW;
    const float3 world = mul(float4(view, 1.0), inverseView).xyz;
    SurfaceRecord surface;
    surface.baseColor = baseMetallic.rgb;
    surface.metallicRoughness = float2(baseMetallic.a, normalRoughnessModel.z);
    surface.usesPbr = normalRoughnessModel.w == k_gbufferPbr;
    // Forward と同じ正の View 奥行きで Light Grid の区画を引く
    return shade_surface(surface, world, decode_gbuffer_normal(normalRoughnessModel.xy),
                         a_pixel.xy, -view.z, false, false);
}
