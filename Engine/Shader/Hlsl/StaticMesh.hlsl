#include "DeferredGBuffer.hlsli"
#include "ColorEncoding.hlsli"
#include "MaterialSampling.hlsli"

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
    uint displayAndFilter;
};

// 通常表示では材質診断や直接光・間接光の個別表示を初回 JIT の対象から外す
uint scene_display()
{
#ifdef CUE_WARP_LIT
    return 0u;
#elif defined(CUE_WARP_LIGHT_VIEW)
    return (displayAndFilter & 31u) == 8u ? 8u : 9u;
#else
    return displayAndFilter & 31u;
#endif
}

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
static const uint k_softShadowFilter = 1u << 8;
static const uint k_decalsEnabled = 1u << 9;
static const uint k_screenBasis = 1u << 10;
static const uint k_spotLightCountShift = 16;
static const uint k_shadowMatrixRecordCount = 2;
static const uint k_diffuseIblRecords = 5;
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
    uint normalTexture;
    uint emissiveTexture;
    uint occlusionTexture;
    float3 emissive;
    float normalScale;
    float occlusionStrength;
    float anisotropy;
    float clearCoat;
    float coatRoughness;
    float sheen;
    float anisotropyRotationDegrees;
    float coatNormalScale;
    float3 sheenColor;
    float sheenRoughness;
    uint anisotropyTexture;
    uint coatNormalTexture;
    uint textureExtent;
    uint textureLevels;
};

StructuredBuffer<Candidate> candidates : register(t1);
StructuredBuffer<uint> instanceIndices : register(t2);
// 固定レコードの ABI は 128 B のまま。末尾の任意長プログラムも同じ Root SRV から読む
ByteAddressBuffer materialData : register(t3);

MaterialRecord load_material(uint a_index)
{
    return materialData.Load<MaterialRecord>(a_index * 128u);
}
#ifndef CUE_SCENE_DIRECT_HEAP
// 既定 Variant は Tier 1 に合わせ、対応 GPU 向けの Variant は Table を拡張する
#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif
Texture2D<float4> materialTextures[CUE_SCENE_TEXTURE_COUNT - 1] : register(t0, space1);
#endif
TextureCube<float4> specularEnvironment : register(t0, space2);
#ifdef CUE_RAY_LIGHTING
#include "RayScene.hlsli"
#endif

#include "SkinDeform.hlsli"

// SceneDisplay と同じ番号を使い、追加の Root 定数や頂点属性を使わない
static const uint k_showModel = 15;
static const uint k_showTangent = 16;
static const uint k_showAnisotropy = 17;
static const uint k_showClearCoat = 18;
static const uint k_showCoatRoughness = 19;
static const uint k_showSheen = 20;
static const uint k_showEntity = 21;
static const uint k_showMeshlet = 22;
static const uint k_showGBuffer = 25;

bool needs_world_basis()
{
    return (lightingFlags & (k_lightingEnabled | k_decalsEnabled | k_screenBasis)) != 0 || scene_display() == 2 ||
           scene_display() == k_showTangent || scene_display() == k_showGBuffer;
}

bool shows_geometry_color()
{
    return scene_display() == 6 || scene_display() == 10 ||
           scene_display() == k_showEntity || scene_display() == k_showMeshlet;
}

float3 entity_color(LightingTransform a_transform)
{
    return float3(a_transform.normalX.w, a_transform.normalY.w, a_transform.normalZ.w);
}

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
    float3 clipXyw : TEXCOORD5;
    float3 previousXyw : TEXCOORD6;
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
    float3 clipXyw : TEXCOORD5;
    float3 previousXyw : TEXCOORD6;
};

// 補間が必要な値は Vertex Shader と同じ変換結果を使う
MeshPixelInput make_mesh_pixel_input(PixelInput a_input, uint a_candidateIndex, uint a_meshletIndex)
{
    MeshPixelInput output;
    output.position = a_input.position;
    output.color = a_input.color;
    if (scene_display() == k_showMeshlet)
    {
        uint id = (a_meshletIndex + 1u) * 0x9e3779b9u;
        id = (id ^ (id >> 16)) * 0x7feb352du;
        output.color = (32u + (uint3(id, id >> 8, id >> 16) & 0xdfu)) / 255.0;
    }
    output.uv = a_input.uv;
    output.candidateIndex = a_candidateIndex;
    output.worldPosition = a_input.worldPosition;
    output.worldNormal = a_input.worldNormal;
    output.clipXyw = a_input.clipXyw;
    output.previousXyw = a_input.previousXyw;
    return output;
}

// 現在と前回の同じ面上の点を透視補間し、画素ごとに投影除算する
float4 motion_vector(float3 a_current, float3 a_previous)
{
    if (a_previous.z <= 1e-5 || a_previous.z > 65504 || a_current.z <= 1e-5)
    {
        return 0;
    }
    float2 delta = (a_current.xy / a_current.z - a_previous.xy / a_previous.z) * float2(0.5, -0.5);
    return all(abs(delta) <= 1) ? float4(delta, a_previous.z, 1) : 0;
}

float3 previous_clip(float3 a_position, uint a_transformIndex)
{
    uint first = displayAndFilter >> 8;
    if (first == 0)
    {
        return 0;
    }
    return mul(float4(a_position, 1), lightingTransforms[first + a_transformIndex].world).xyw;
}

// Mesh Shader が面の向きに使った Clip 座標をそのまま Forward へ渡す
PixelInput transform_vertex_with_clip(VertexInput a_input, Candidate a_candidate, float4 a_clip)
{
    PixelInput output;
    output.position = a_clip;
    output.clipXyw = a_clip.xyw;
    output.previousXyw = previous_clip(a_input.position, a_candidate.transformIndex);
    // Indexed 経路には実行された Meshlet がないので中立色を使う
    output.color = scene_display() == k_showMeshlet ? 0.25 : 0.15 + 0.75 * abs(a_input.normal);
    if (scene_display() == k_showEntity)
    {
        output.color = entity_color(lightingTransforms[a_candidate.transformIndex]);
    }
    output.uv = a_input.uv;
    output.materialId = a_candidate.materialId;
    output.baseColorOverride = a_candidate.baseColorOverride;
    output.worldPosition = 0.0;
    output.worldNormal = 0.0;
    // ライトを指定しない既存 Scene では World / 法線用の追加バッファを読まない
    [branch]
    if (needs_world_basis())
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
    if (scene_display() == k_showEntity || scene_display() == k_showMeshlet)
    {
        output.color = scene_display() == k_showEntity ? entity_color(object.world) : 0.25;
    }
    output.clipXyw = output.position.xyw;
    output.previousXyw = 0;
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
    float3 normal;
    const float3 position = deform_skin_vertex(a_input.position, a_input.normal, a_vertex, normal);

    const SkinnedObjectRecord object = skinObjects[0];
    PixelInput output;
    output.position = mul(float4(position, 1.0), object.worldViewProjection);
    output.color = 0.15 + 0.75 * abs(normal);
    output.uv = a_input.uv;
    if (scene_display() == k_showEntity || scene_display() == k_showMeshlet)
    {
        output.color = scene_display() == k_showEntity ? entity_color(object.world) : 0.25;
    }
    output.clipXyw = output.position.xyw;
    output.previousXyw = 0;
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

// 光源、スポットの方向と角度、任意の SH、投影データ、光源別の影情報、行列の順に格納する
uint light_record_count()
{
    return localLightCount + directionalLightCount + (lightingFlags >> k_spotLightCountShift);
}

uint decal_record_start()
{
    return light_record_count() + ((lightingFlags & k_diffuseIblEnabled) != 0 ? k_diffuseIblRecords : 0);
}

#ifndef CUE_SCENE_DIRECT_HEAP
uint shadow_record_start()
{
    const uint first = decal_record_start();
    if ((lightingFlags & k_decalsEnabled) != 0)
    {
        return first + 1 + 2 * uint(sceneLights[first].range);
    }
    return first;
}

#ifdef CUE_DEFERRED_LIGHTING
Texture2D<float> deferredShadowAtlas : register(t13);
#endif

// Deferred は GBuffer と同じ Heap、Forward は Material が予約した先頭の SRV を読む
float load_shadow_depth(int2 a_texel)
{
#ifdef CUE_DEFERRED_LIGHTING
    return deferredShadowAtlas.Load(int3(a_texel, 0));
#else
    return materialTextures[0].Load(int3(a_texel, 0)).r;
#endif
}

// 各深度と比較してから補間し、隣のライトのタイルを PCF が参照しないようにする
float sample_shadow_tile(int2 a_tileOrigin, int a_size, uint a_matrixStart, float3 a_worldPosition,
                         float a_depthBias, float3 a_contact)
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

    // 指定された Tile 内の Texel だけを読む
    const float2 texel = uv * a_size - 0.5;
    const float2 baseTexel = floor(texel);
    const int2 lastTexel = int2(a_size - 1, a_size - 1);
    const float receiverDepth = ndc.z - a_depthBias;
    // 直交投影の深度差を使い、通常の Bias で離れた接地部の影を補う。PCF の範囲とは独立させる
    float contact = 1.0;
    [branch]
    if (a_contact.x > 0.0 && a_contact.y > 0.0)
    {
        const int2 nearest = clamp(int2(round(texel)), int2(0, 0), lastTexel);
        const float separation = ndc.z - load_shadow_depth(a_tileOrigin + nearest);
        // 受光面の傾きと画素中心のずれに相当する深度差は、同じ面の自己遮蔽とみなす
        const float epsilon = max(2e-7, length(texel - float2(nearest)) * a_contact.z + 2e-7);
        if (separation > epsilon)
        {
            contact -= a_contact.y * (1.0 - smoothstep(a_contact.x * 0.5, a_contact.x, separation));
        }
    }
    // 広いフィルタでは固定の 4 Tap を省く。複数の投影先で同じ処理を展開しない
    [branch]
    if ((lightingFlags & k_softShadowFilter) != 0)
    {
        float sum = 0;
        [loop]
        for (int tap = 0; tap < 9; ++tap)
        {
            const int2 offset = int2(tap % 3, tap / 3) - 1;
            const int2 p = a_tileOrigin + clamp(int2(round(texel)) + offset, int2(0, 0), lastTexel);
            sum += step(receiverDepth, load_shadow_depth(p));
        }
        return min(contact, sum / 9.0);
    }

    const int2 lower = a_tileOrigin + clamp(int2(baseTexel), int2(0, 0), lastTexel);
    const int2 upper = a_tileOrigin + clamp(int2(baseTexel) + 1, int2(0, 0), lastTexel);
    const float4 depths = float4(
        load_shadow_depth(int2(lower.x, lower.y)),
        load_shadow_depth(int2(upper.x, lower.y)),
        load_shadow_depth(int2(lower.x, upper.y)),
        load_shadow_depth(int2(upper.x, upper.y)));

    const float4 visible = step(receiverDepth, depths);
    const float2 weight = texel - baseTexel;
    return min(contact, lerp(lerp(visible.x, visible.y, weight.x), lerp(visible.z, visible.w, weight.x), weight.y));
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
                              float3 a_normal, float a_planeOffset, int3 a_tile)
{
    const int tileSize = a_tile.z;
    PointShadowFace face = a_face;
    int2 texel = a_texel;
    [branch]
    if (any(texel < 0) || any(texel >= tileSize))
    {
        const float2 uv = (float2(texel) + 0.5) / tileSize;
        const float2 ndc = (uv - 0.5) * float2(2.0, -2.0);
        const float3 ray = a_face.forward + a_face.right * ndc.x + a_face.up * ndc.y;
        face = point_shadow_face(ray);
        texel = clamp(int2(point_shadow_uv(face, ray) * tileSize), 0, tileSize - 1);
    }
    const float2 ndc = ((float2(texel) + 0.5) / tileSize - 0.5) * float2(2.0, -2.0);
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
    const int2 tileOrigin = a_tile.xy + int2(int(face.index) * tileSize, 0);
    const float depth = load_shadow_depth(tileOrigin + texel);
    const float k_roundingBias = 1.0e-7;
    const float receiverDepth = saturate(a_depth.x + a_depth.y / viewDepth - k_roundingBias);
    return step(receiverDepth, depth);
}

// 光源ごとに 6 面の開始座標を読み、面をまたぐ 2×2 PCF を掛ける
float sample_point_shadow(uint a_lightIndex, float3 a_toLight, float a_distanceToLight, float a_range,
                          float3 a_normal, float a_cosine)
{
    const LightRecord projection = sceneLights[shadow_record_start() + a_lightIndex];
    const int3 tile = int3(projection.positionOrDirection);
    const int tileSize = tile.z;
    [branch]
    if (tileSize == 0)
    {
        return 1.0;
    }
    const float3 direction = -a_toLight;
    const PointShadowFace face = point_shadow_face(direction);
    const float2 texel = saturate(point_shadow_uv(face, direction)) * tileSize - 0.5;
    const int2 baseTexel = int2(floor(texel));
    const float2 weight = frac(texel);
    const float distanceToLight = a_distanceToLight -
        perspective_shadow_bias(a_range, saturate(a_cosine), a_distanceToLight);
    // 背面も受光する場合は接平面の法線をライト側へ向け、同じ平面との交点を使う
    const float3 planeNormal = a_cosine < 0.0 ? -a_normal : a_normal;
    const float planeOffset = distanceToLight * saturate(abs(a_cosine));
    const float3 depth = projection.color;
    // 面を選び直す処理を 4 組に展開せず、Debug の GPU 検証でも同じ処理を使い回す
    float4 visible = 0.0;
    [loop]
    for (int tap = 0; tap < 4; ++tap)
    {
        const int2 offset = int2(tap & 1, tap >> 1);
        visible[tap] = sample_point_shadow_tap(face, baseTexel + offset, depth, distanceToLight, planeNormal, planeOffset, tile);
    }
    return lerp(lerp(visible.x, visible.y, weight.x), lerp(visible.z, visible.w, weight.x), weight.y);
}
#endif

// 光源ごとの基点から、単一投影または同じ平行光源のカスケードだけを参照する
float sample_directional_shadow(uint a_lightIndex, float3 a_worldPosition, float a_noL)
{
#ifndef CUE_SCENE_DIRECT_HEAP
    [branch]
    if ((lightingFlags & k_directionalShadowEnabled) != 0)
    {
        const uint base = shadow_record_start();
        const LightRecord entry = sceneLights[base + localLightCount + a_lightIndex];
        const int size = int(entry.positionOrDirection.z);
        if (size == 0)
        {
            return 1.0;
        }
        const int2 origin = int2(entry.positionOrDirection.xy);
        const uint first = base + uint(entry.range);
        const float k_constantDepthBias = 0.0002;
        const float k_grazingDepthBias = 0.0008;
        const float bias = k_constantDepthBias + k_grazingDepthBias * (1.0 - a_noL);
        // 単一投影でも Atlas の分割で解像度が下がるため、実際の Texel 幅から Bias を決める
        const uint count = uint(entry.intensity);
        float remaining = 1;
        float visibility = 0;
        [loop]
        for (uint index = 0; index < count; ++index)
        {
            const uint start = first + index * k_shadowMatrixRecordCount;
            const LightRecord a = sceneLights[start];
            const LightRecord b = sceneLights[start + 1];
            const float2 projected = a_worldPosition.x * a.positionOrDirection.xy + a_worldPosition.y * a.color.xy +
                                     a_worldPosition.z * b.positionOrDirection.xy + b.color.xy;
            const float edge = max(abs(projected.x), abs(projected.y));
            const float weight = index + 1 == count ? 1.0 : 1.0 - smoothstep(0.88, 1.0, edge);
            if (weight > 0)
            {
                const int2 tile = origin + int2(index % 2, index / 2) * size;
                // 直交射影の列の長さから 1 Texel 当たりの深度差を求め、粗い区間の自己遮蔽を抑える
                float sx = length(float3(a.positionOrDirection.x, a.color.x, b.positionOrDirection.x));
                float sz = length(float3(a.positionOrDirection.z, a.color.z, b.positionOrDirection.z));
                float slope = sqrt(saturate(1 - a_noL * a_noL)) / max(a_noL, 0.1);
                float kernel = (lightingFlags & k_softShadowFilter) != 0 ? 2.2 : 1.5;
                float padding = kernel * slope * 2.0 * sz / max(size * sx, 1e-6);
                visibility += remaining * weight *
                    sample_shadow_tile(tile, size, start, a_worldPosition, max(bias, padding),
                                       float3(entry.color.x * sz, entry.color.y, padding / kernel));
                remaining *= 1.0 - weight;
                if (remaining <= 0.0)
                {
                    break;
                }
            }
        }
        return visibility;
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
    if (a_receivesShadows && (lightingFlags & k_spotShadowEnabled) != 0 && angular > 0.0)
    {
        const uint first = shadow_record_start();
        const LightRecord entry = sceneLights[first + a_lightIndex];
        const int size = int(entry.positionOrDirection.z);
        if (size == 0)
        {
            return angular;
        }
        const int2 tileOrigin = int2(entry.positionOrDirection.xy);
        const uint matrixStart = first + uint(entry.range);
        const float bias = perspective_shadow_bias(a_range, saturate(a_cosine), a_distanceToLight);
        const float3 receiver = a_position + a_toLight * bias;
        const float k_roundingBias = 1.0e-7;
        return angular * sample_shadow_tile(tileOrigin, size, matrixStart, receiver, k_roundingBias, float3(0, 0, 0));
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
    const uint start = light_record_count();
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

struct SurfaceRecord
{
    float3 baseColor;
    float alpha;
    float2 metallicRoughness;
    bool usesPbr;
    bool masked;
    float alphaCutoff;
    float3 normal;
    float3 tangent;
    float3 emission;
    float occlusion;
    float anisotropy;
    float clearCoat;
    float coatRoughness;
    float sheen;
    float3 coatNormal;
    bool hasCoatNormal;
    float3 sheenColor;
    float sheenRoughness;
};

// 直接光の反射を GGX 分布、相関 Smith 可視性、Schlick Fresnel で求める
float3 evaluate_base_pbr(float3 normal, float3 toLight, float3 toEye, float noL, float3 f0, float3 diffuse,
                           float alphaSquared, float diffuseWeight, SurfaceRecord a_surface)
{
    const float noV = saturate(dot(normal, toEye));
    const float3 halfDirection = toLight + toEye;
    const float halfLengthSquared = dot(halfDirection, halfDirection);
    if (noV <= 0.0 || halfLengthSquared <= 0.0)
    {
        return (1.0 - f0) * diffuse * diffuseWeight;
    }
    const float3 halfway = halfDirection * rsqrt(halfLengthSquared);
    const float noH = saturate(dot(normal, halfway));
    const float voH = saturate(dot(toEye, halfway));
    const float noH2 = noH * noH;
    const float distributionTerm = (1.0 - noH2) + noH2 * alphaSquared;
    float distribution = (alphaSquared / 3.141592654) / (distributionTerm * distributionTerm);
    // 接線軸の幅を変え、異方性ゼロでは等方 GGX の経路を維持する
    if (a_surface.anisotropy != 0.0 && dot(a_surface.tangent, a_surface.tangent) > 0.0)
    {
        float3 tangent = a_surface.tangent - normal * dot(normal, a_surface.tangent);
        tangent *= rsqrt(max(dot(tangent, tangent), 1e-12));
        const float2 slopes = float2(dot(tangent, halfway), dot(cross(normal, tangent), halfway));
        const float stretch = exp2(2.0 * a_surface.anisotropy);
        const float2 scaled = slopes * float2(stretch, rcp(stretch));
        const float denominator = max(dot(scaled, scaled) + noH2 * alphaSquared, 1e-7);
        distribution = alphaSquared / (3.141592654 * denominator * denominator);
    }
    const float viewTerm = noL * sqrt(noV * noV * (1.0 - alphaSquared) + alphaSquared);
    const float lightTerm = noV * sqrt(noL * noL * (1.0 - alphaSquared) + alphaSquared);
    const float visibility = 0.5 / max(viewTerm + lightTerm, 1e-5);
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - voH, 5.0);
    // Half Lambert は拡散項だけに適用し、鏡面項には実際の入射角を使う
    float3 reflected = (1.0 - fresnel) * diffuse * diffuseWeight + (distribution * visibility) * fresnel * noL;
    // 布の縁の反射は Roughness で広がりを変え、下層と独立した色を使う
    if (a_surface.sheen > 0.0)
    {
        const float width = lerp(12.0, 1.0, a_surface.sheenRoughness);
        const float edge = pow(saturate(1.0 - noV), width);
        reflected = lerp(reflected, a_surface.sheenColor * (diffuseWeight / 3.141592654), edge * a_surface.sheen);
    }
    return reflected;
}

// 下層の法線が光源を向いていない場合でも、上層への入射は独立して評価する
float3 evaluate_direct_pbr(float3 normal, float3 toLight, float3 toEye, float noL, float3 f0, float3 diffuse,
                           float alphaSquared, float diffuseWeight, SurfaceRecord a_surface)
{
    float3 reflected = 0.0;
    if (diffuseWeight > 0.0)
    {
        reflected = evaluate_base_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared, diffuseWeight, a_surface);
    }
    // 透明膜の向きと粗さで GGX の分布・可視性を評価し、反射分だけ下層を減衰させる
    if (a_surface.clearCoat > 0.0)
    {
        const float3 halfDirection = toLight + toEye;
        const float3 halfway = halfDirection * rsqrt(max(dot(halfDirection, halfDirection), 1e-12));
        const float grazing = pow(1.0 - saturate(dot(toEye, halfway)), 5.0);
        const float coatH = saturate(dot(a_surface.coatNormal, halfway));
        const float coatL = saturate(dot(a_surface.coatNormal, toLight));
        const float coatV = saturate(dot(a_surface.coatNormal, toEye));
        const float coatAlpha = max(a_surface.coatRoughness * a_surface.coatRoughness, 0.0025);
        const float a2 = coatAlpha * coatAlpha;
        const float coatTerm = 1.0 - coatH * coatH + coatH * coatH * a2;
        const float coatDistribution = a2 / (3.141592654 * coatTerm * coatTerm);
        const float coatVisibility = 0.5 / max(coatL * sqrt(coatV * coatV * (1.0 - a2) + a2) +
                                               coatV * sqrt(coatL * coatL * (1.0 - a2) + a2), 1e-5);
        const float weight = a_surface.clearCoat * (0.04 + 0.96 * grazing);
        const float coat = coatV > 0.0 ? coatDistribution * coatVisibility * coatL : 0.0;
        reflected = lerp(reflected, coat, weight);
    }
    return reflected;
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

// 影の参照と光源の走査を共有し、反射モデルだけを切り替える。
// 非 PBR は入射光を合計してから Base Color を掛け、PBR は各光源の BRDF を積算する。
float3 evaluate_lighting(float3 a_position, float3 a_worldNormal, uint2 a_lights, bool a_receivesShadows,
                         bool a_samplesSpecularIbl, SurfaceRecord a_surface, out float3 a_indirect)
{
    a_indirect = 0;
    const float metallic = a_surface.metallicRoughness.x;
    const float roughness = a_surface.metallicRoughness.y;
    const float3 diffuseColor = a_surface.usesPbr ? a_surface.baseColor * (1.0 - metallic) : 1.0;
    const float3 tint = a_surface.usesPbr ? 1.0 : a_surface.baseColor;
    const float normalLengthSquared = dot(a_worldNormal, a_worldNormal);
    if (!(normalLengthSquared > 0.0 && normalLengthSquared <= k_maxFloat))
    {
        if (!a_surface.usesPbr && scene_display() == 8)
        {
            return 0.0;
        }
        a_indirect = tint * diffuseColor * ambientLight * a_surface.occlusion;
        return a_indirect;
    }
    const float3 normal = a_worldNormal * rsqrt(normalLengthSquared);
    float3 litColor = diffuseColor * evaluate_ambient_light(normal);
#ifdef CUE_RAY_LIGHTING
    if (rayWorld[3].z != 0)
    {
        litColor += diffuseColor * probe_lighting(a_position, normal);
    }
#endif
    const float3 eyeOffset = viewPosition - a_position;
    const float eyeLengthSquared = dot(eyeOffset, eyeOffset);
    const bool hasEye = (lightingFlags & k_viewPositionValid) != 0 && eyeLengthSquared > 0.0 &&
                        eyeLengthSquared <= k_maxFloat;
    const float3 toEye = hasEye ? eyeOffset * rsqrt(eyeLengthSquared) : 0.0;
    const float3 f0 = lerp(float3(0.04, 0.04, 0.04), a_surface.baseColor, metallic);
    if (a_surface.usesPbr && a_samplesSpecularIbl && hasEye)
    {
        litColor += evaluate_specular_ibl(normal, toEye, f0, roughness);
        if (a_surface.clearCoat > 0.0)
        {
            const float3 coat = evaluate_specular_ibl(a_surface.coatNormal, toEye, 0.04, a_surface.coatRoughness);
            const float grazing = pow(1.0 - saturate(dot(a_surface.coatNormal, toEye)), 5.0);
            litColor *= 1.0 - a_surface.clearCoat * (0.04 + 0.96 * grazing);
            litColor += coat * a_surface.clearCoat;
        }
    }
    litColor *= a_surface.occlusion;
#ifdef CUE_RAY_LIGHTING
    if (rayWorld[3].y != 0)
    {
        litColor *= ray_ambient_visibility(a_position, normal);
    }
#endif
    a_indirect = tint * litColor;
    if (scene_display() == 9)
    {
        return tint * litColor;
    }
    if (scene_display() == 8)
    {
        litColor = 0.0;
    }
    const float3 diffuse = diffuseColor / 3.141592654;
    // 画素より狭い鏡面ローブでも除算の分母を有限に保つため、評価時だけ粗さに下限を置く
    const float alpha = max(roughness * roughness, 0.0025);
    const float alphaSquared = alpha * alpha;
    for (uint index = 0; index < directionalLightCount; ++index)
    {
        const LightRecord light = sceneLights[localLightCount + index];
        const float3 toLight = -light.positionOrDirection;
        const float cosine = dot(normal, toLight);
        const float diffuseWeight = diffuse_weight(cosine);
        if (diffuseWeight > 0.0 || (a_surface.clearCoat > 0.0 && dot(a_surface.coatNormal, toLight) > 0.0))
        {
            // 点光源と同じ BRDF に対し、距離減衰なしで線形光の寄与を加える
            const float noL = saturate(cosine);
#ifdef CUE_RAY_LIGHTING
            const float visibility = rayWorld[3].x != 0 ?
                (light_blocked(localLightCount + index, a_position, normal, toLight, 1e6) ? 0 : 1) :
                (a_receivesShadows ? sample_directional_shadow(index, a_position, noL) : 1.0);
#else
            const float visibility = a_receivesShadows ? sample_directional_shadow(index, a_position, noL) : 1.0;
#endif
            float3 radiance = light.color * (light.intensity * visibility);
            [branch]
            if (a_surface.usesPbr)
            {
                radiance = min(radiance, k_maxFloat) *
                    evaluate_direct_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared, diffuseWeight, a_surface);
            }
            else
            {
                radiance *= diffuseWeight;
            }
            litColor += radiance;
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
            if (diffuseWeight > 0.0 || (a_surface.clearCoat > 0.0 && dot(a_surface.coatNormal, toLight) > 0.0))
            {
                const float noL = saturate(cosine);
                const float attenuation = 1.0 - distanceToLight / light.range;
#ifdef CUE_RAY_LIGHTING
                // スポットの角度減衰は維持し、影だけを光源別の Ray へ差し替える
                float visibility = local_light_visibility(lightIndex, a_position, toLight, distanceToLight,
                                                           light.range, normal, cosine, a_receivesShadows && rayWorld[3].x == 0);
                if (visibility > 0 && rayWorld[3].x != 0 && light_blocked(lightIndex, a_position, normal, toLight, distanceToLight))
                {
                    visibility = 0;
                }
#else
                const float visibility = local_light_visibility(lightIndex, a_position, toLight, distanceToLight,
                                                                light.range, normal, cosine, a_receivesShadows);
#endif
                float3 radiance = (light.color * light.intensity) *
                    (attenuation * attenuation * visibility);
                [branch]
                if (a_surface.usesPbr)
                {
                    radiance *= evaluate_direct_pbr(normal, toLight, toEye, noL, f0, diffuse, alphaSquared, diffuseWeight, a_surface);
                }
                else
                {
                    radiance *= diffuseWeight;
                }
                litColor += radiance;
            }
        }
    }
    // 有限な強度の加算が Overflow しても黒の Base Color と乗算して NaN にしない
    return tint * min(litColor, k_maxFloat);
}

#ifdef CUE_WARP_MATERIAL_SAMPLER
// 材質ごとに 6 種類の SampleGrad を展開せず、フレームで選択した 1 枠だけを参照する
SamplerState activeMaterialSampler : register(s6);
#endif

// Visibility Resolve では再構築した同一 Triangle の勾配を使い、境界の別 Triangle を参照しない
float4 sample_surface_texture(uint a_slot, float2 a_uv, float2 a_uvDx, float2 a_uvDy)
{
    const uint slot = NonUniformResourceIndex(a_slot);
#ifdef CUE_SCENE_DIRECT_HEAP
    Texture2D<float4> texture = ResourceDescriptorHeap[slot];
#else
    Texture2D<float4> texture = materialTextures[slot];
#endif
#ifdef CUE_WARP_MATERIAL_SAMPLER
    return texture.SampleGrad(activeMaterialSampler, a_uv, a_uvDx, a_uvDy);
#else
    return sample_material(texture, (displayAndFilter >> 5) & 7u, a_uv, a_uvDx, a_uvDy);
#endif
}

// 各層を同じ幾何法線の座標系で解決し、別の層の凹凸を重複して適用しない
float3 mapped_normal(float3 a_n, float3 a_t, float3 a_b, float2 a_sample, float a_scale)
{
    const float2 xy = a_sample * 2.0 - 1.0;
    const float3 mapped = (a_t * xy.x + a_b * xy.y) * a_scale + a_n * sqrt(saturate(1.0 - dot(xy, xy)));
    return dot(mapped, mapped) > 1e-12 ? normalize(mapped) : a_n;
}

// 既定材質でも同じ UV と位置の微分から接線を算出する
void apply_surface_basis(inout SurfaceRecord a_surface, float2 a_uvDx, float2 a_uvDy,
                         float3 a_positionDx, float3 a_positionDy, float2 a_normalSample, float a_normalScale,
                         float2 a_coatSample, float a_coatScale, float2 a_direction)
{
    // UV の鏡映時にも法線の向きを保つ。退化 UV は元の頂点法線へ戻す
    const float determinant = a_uvDx.x * a_uvDy.y - a_uvDx.y * a_uvDy.x;
    if (abs(determinant) > 1e-16 && dot(a_surface.normal, a_surface.normal) > 1e-12)
    {
        const float3 n = normalize(a_surface.normal);
        const float3 t = (a_positionDx * a_uvDy.y - a_positionDy * a_uvDx.y) * sign(determinant);
        const float3 orthogonal = t - dot(t, n) * n;
        if (dot(orthogonal, orthogonal) > 1e-24)
        {
            const float3 tangent = normalize(orthogonal);
            const float3 b = (a_positionDy * a_uvDx.x - a_positionDx * a_uvDy.x) * sign(determinant);
            const float3 bitangent = cross(n, tangent) * sign(dot(cross(n, tangent), b));
            a_surface.tangent = tangent * a_direction.x + bitangent * a_direction.y;
            if (a_normalScale > 0.0)
            {
                a_surface.normal = mapped_normal(n, tangent, bitangent, a_normalSample, a_normalScale);
            }
            a_surface.coatNormal = a_coatScale >= 0.0 ? mapped_normal(n, tangent, bitangent, a_coatSample, a_coatScale)
                                                      : normalize(a_surface.normal);
        }
    }
}

// Forward と両 GBuffer 経路が同じ Material 解決と色上書きを使う
// MaterialProgram.h と同じ命令順。先行する命令への参照と出力先は転送前に検証済み
void evaluate_material_program(MaterialRecord a_material, PixelInput a_input, float2 a_dx, float2 a_dy,
                               inout SurfaceRecord a_surface)
{
    const uint start = (a_material.textureLevels >> 8) * 16u;
    if (start == 0u)
    {
        return;
    }
    const uint count = min(materialData.Load(start), 16u);
    const uint4 outputs = materialData.Load4(start + 16u);
    const uint slots[7] = {a_material.textureIndex, max(a_material.metallicRoughnessBinding, 1u) - 1u,
        a_material.normalTexture, a_material.occlusionTexture, a_material.emissiveTexture,
        a_material.anisotropyTexture, a_material.coatNormalTexture};
    float4 values[16];
    const float3 n = a_input.worldNormal * rsqrt(max(dot(a_input.worldNormal, a_input.worldNormal), 1e-12));
    const float3 eye = viewPosition - a_input.worldPosition;
    const float3 v = eye * rsqrt(max(dot(eye, eye), 1e-12));
    [loop]
    for (uint i = 0u; i < count; ++i)
    {
        const uint address = start + (i + 1u) * 32u;
        const uint4 op = materialData.Load4(address);
        float4 result = 0;
        switch (op.x)
        {
        case 0u: result = asfloat(materialData.Load4(address + 16u)); break;
        case 1u:
        {
            const float2 uv = op.z == 0xffffffffu ? a_input.uv : values[op.z].xy;
            const uint slot = slots[op.y];
            result = slot == 0u ? 1.0 : sample_surface_texture(slot, uv, a_dx, a_dy);
            break;
        }
        case 2u: result = float4(a_input.uv, 0, 0); break;
        case 3u: result = sceneLights[decal_record_start()].intensity.xxxx; break;
        case 4u: result = float4(a_input.worldPosition, 0); break;
        case 5u: result = float4(n, 0); break;
        case 6u: result = values[op.y] + values[op.z]; break;
        case 7u: result = values[op.y] - values[op.z]; break;
        case 8u: result = values[op.y] * values[op.z]; break;
        case 9u: result = lerp(values[op.y], values[op.z], values[op.w]); break;
        case 10u: result = saturate(values[op.y]); break;
        case 11u: result = sin(values[op.y]); break;
        case 12u: result = 1.0 - values[op.y]; break;
        case 13u: result = abs(values[op.y]); break;
        case 14u: result = frac(values[op.y]); break;
        case 15u: result = dot(values[op.y].xyz, values[op.z].xyz).xxxx; break;
        case 16u: result = values[op.y][op.z].xxxx; break;
        case 17u: result = pow(1.0 - saturate(dot(n, v)), 5.0).xxxx; break;
        }
        values[i] = all(isfinite(result)) ? result : 0.0;
    }

    // Masked の輪郭は既存の Alpha と共有し、影と選択判定でも同じ境界を維持する
    if (outputs.x < count && a_input.baseColorOverride.a < 0.0)
    {
        a_surface.baseColor = saturate(values[outputs.x].rgb);
    }
    if (outputs.y < count)
    {
        a_surface.metallicRoughness.x = saturate(values[outputs.y].x);
    }
    if (outputs.z < count)
    {
        a_surface.metallicRoughness.y = saturate(values[outputs.z].x);
    }
    if (outputs.w < count)
    {
        a_surface.emission = max(0.0, values[outputs.w].rgb);
    }
}

SurfaceRecord evaluate_surface(PixelInput a_input, bool a_samplesMetallicRoughness,
                               float2 a_uvDx = 0.0, float2 a_uvDy = 0.0,
                               float3 a_positionDx = 0.0, float3 a_positionDy = 0.0)
{
#ifndef CUE_SCENE_DIRECT_HEAP
    a_uvDx = ddx(a_input.uv);
    a_uvDy = ddy(a_input.uv);
    a_positionDx = ddx(a_input.worldPosition);
    a_positionDy = ddy(a_input.worldPosition);
#endif
    const bool hasOverride = a_input.baseColorOverride.a >= 0.0;
    SurfaceRecord surface = (SurfaceRecord)0;
    surface.normal = a_input.worldNormal;
    surface.coatNormal = dot(surface.normal, surface.normal) > 1e-12 ? normalize(surface.normal) : 0.0;
    surface.occlusion = 1.0;
    surface.metallicRoughness = float2(0.0, 1.0);
    surface.usesPbr = false;
    surface.alpha = 1.0;
    surface.masked = false;
    surface.alphaCutoff = 0.5;
    if (a_input.materialId == 0)
    {
        surface.baseColor = hasOverride ? a_input.baseColorOverride.rgb : decode_srgb(a_input.color);
        if (scene_display() == k_showTangent || scene_display() == k_showGBuffer)
        {
            apply_surface_basis(surface, a_uvDx, a_uvDy, a_positionDx, a_positionDy, 0.5, 0.0, 0.5, -1.0, float2(1, 0));
        }
        return surface;
    }

    const MaterialRecord material = load_material(a_input.materialId);
    // 同種の Texture を一つのサンプル命令にまとめ、動的な SRV 選択を画素ごとに一箇所で扱う
    const uint roughnessSlot = a_samplesMetallicRoughness && material.metallicRoughnessBinding > 1 ?
        material.metallicRoughnessBinding - 1 : 0;
    float4 texel = 1.0;
    float2 normalSample = 0.5;
    float3 emissionSample = 1.0;
    float2 roughnessSample = 1.0;
    float occlusionSample = 1.0;
    float2 direction = float2(1, 0);
    float2 coatSample = 0.5;
    const uint channels[7] = {material.textureIndex, material.normalTexture, material.emissiveTexture,
                              material.occlusionTexture, roughnessSlot, material.anisotropyTexture,
                              material.coatNormalTexture};
    [loop]
    for (uint channel = 0; channel < 7; ++channel)
    {
        if (channels[channel] == 0)
        {
            continue;
        }
        const float4 value = sample_surface_texture(channels[channel], a_input.uv, a_uvDx, a_uvDy);
        switch (channel)
        {
            case 0: texel = value; break;
            case 1: normalSample = value.rg; break;
            case 2: emissionSample = value.rgb; break;
            case 3: occlusionSample = value.r; break;
            case 4: roughnessSample = value.bg; break;
            case 5: direction = value.rg * 2.0 - 1.0; break;
            case 6: coatSample = value.rg; break;
        }
    }
    const float4 factor = hasOverride ? a_input.baseColorOverride : material.baseColor;
    surface.baseColor = factor.rgb * texel.rgb;
    surface.alpha = factor.a * texel.a;
    surface.masked = material.alphaMode == 1;
    surface.alphaCutoff = material.alphaCutoff;
    surface.metallicRoughness = float2(material.metallic, material.roughness);
    surface.usesPbr = material.metallicRoughnessBinding != 0;
    surface.emission = material.emissive;
    surface.anisotropy = material.anisotropy;
    surface.clearCoat = material.clearCoat;
    surface.hasCoatNormal = material.coatNormalTexture != 0;
    surface.coatRoughness = material.coatRoughness;
    surface.sheen = material.sheen;
    surface.sheenColor = material.sheenColor;
    surface.sheenRoughness = material.sheenRoughness;
    surface.emission *= emissionSample;
    surface.occlusion = lerp(1.0, saturate(occlusionSample), material.occlusionStrength);
    surface.metallicRoughness *= roughnessSample;
    if (material.normalTexture != 0 || material.anisotropy != 0.0 || material.coatNormalTexture != 0 ||
        scene_display() == k_showTangent || scene_display() == k_showGBuffer)
    {
        // 中立の RG や UV 退化時も不定な方向を作らない
        direction = dot(direction, direction) > 1e-4 ? normalize(direction) : float2(1, 0);
        float angleSin, angleCos;
        sincos(radians(material.anisotropyRotationDegrees), angleSin, angleCos);
        direction = direction * angleCos + float2(-direction.y, direction.x) * angleSin;
        apply_surface_basis(surface, a_uvDx, a_uvDy, a_positionDx, a_positionDy, normalSample,
                            material.normalTexture != 0 ? material.normalScale : 0.0, coatSample,
                            material.coatNormalTexture != 0 ? material.coatNormalScale : -1.0, direction);
    }
    evaluate_material_program(material, a_input, a_uvDx, a_uvDy, surface);
    return surface;
}

// 投影箱のローカル -Z 方向へ貼る。受け側の深度・輪郭・Alpha Test は変更しない
void apply_decals(inout SurfaceRecord a_surface, float3 a_position, float3 a_normal,
                  float3 a_positionDx, float3 a_positionDy)
{
    if ((lightingFlags & k_decalsEnabled) == 0)
    {
        return;
    }
    const uint header = decal_record_start();
    const uint count = uint(sceneLights[header].range);
    [loop]
    for (uint i = 0; i < count; ++i)
    {
        const LightRecord xy = sceneLights[header + 1 + 2 * i];
        const LightRecord z = sceneLights[header + 2 + 2 * i];
        if (z.intensity == 0 || dot(z.positionOrDirection, a_normal) <= 0.0)
        {
            continue;
        }
        const float3 local = float3(dot(xy.positionOrDirection, a_position) + xy.range,
                                    dot(xy.color, a_position) + xy.intensity,
                                    dot(z.positionOrDirection, a_position) + z.range);
        if (any(abs(local) > 0.5))
        {
            continue;
        }

        // Y 軸を反転してテクスチャの左上を原点にし、箱の境界でも画素の勾配を保つ
        const MaterialRecord decal = load_material(uint(z.intensity));
        const float2 uv = local.xy * float2(1, -1) + 0.5;
        const float2 dx = float2(dot(xy.positionOrDirection, a_positionDx), -dot(xy.color, a_positionDx));
        const float2 dy = float2(dot(xy.positionOrDirection, a_positionDy), -dot(xy.color, a_positionDy));
        float4 color = decal.baseColor;
        if (decal.textureIndex != 0)
        {
            color *= sample_surface_texture(decal.textureIndex, uv, dx, dy);
        }
        if (color.a <= 0.0 || (decal.alphaMode == 1 && color.a < decal.alphaCutoff))
        {
            continue;
        }
        a_surface.baseColor = lerp(a_surface.baseColor, color.rgb, saturate(color.a));
        if (decal.normalTexture != 0 && decal.normalScale > 0.0 && dot(a_surface.normal, a_surface.normal) > 1e-12)
        {
            const float2 sampleXY = sample_surface_texture(decal.normalTexture, uv, dx, dy).rg;
            SurfaceRecord layer = (SurfaceRecord)0;
            layer.normal = normalize(a_surface.normal);
            apply_surface_basis(layer, dx, dy, a_positionDx, a_positionDy, sampleXY, decal.normalScale,
                                0.5, -1.0, float2(1, 0));
            a_surface.normal = normalize(lerp(normalize(a_surface.normal), layer.normal, saturate(color.a)));
            if (!a_surface.hasCoatNormal)
            {
                a_surface.coatNormal = a_surface.normal;
            }
        }
    }
}

// Classic と Modern で接線の向きと独立した発光・遮蔽を共有する
GBufferOutput pack_surface(SurfaceRecord a_surface)
{
    GBufferOutput output = pack_gbuffer(a_surface.baseColor, a_surface.metallicRoughness,
                                         a_surface.normal, a_surface.usesPbr);
    output.emissionOcclusion = float4(a_surface.emission, a_surface.occlusion);
    output.surfaceLayers = float4(a_surface.anisotropy, a_surface.clearCoat, a_surface.coatRoughness, a_surface.sheen);
    output.tangentCoat = float4(encode_gbuffer_normal(a_surface.tangent), encode_gbuffer_normal(a_surface.coatNormal));
    output.sheen = float4(a_surface.sheenColor, a_surface.sheenRoughness);
    return output;
}

// Visibility Resolve でも微分の境界をまたがず、実際の Texture 寸法から要求 Mip を求める
float3 debug_material(PixelInput a_input, float2 a_dx, float2 a_dy)
{
    if (scene_display() == k_showEntity || scene_display() == k_showMeshlet)
    {
        return a_input.color;
    }
    if (scene_display() == 6)
    {
        return frac(float3(0.618, 0.414, 0.732) * (a_input.materialId + 1));
    }
    if (a_input.materialId == 0 || load_material(a_input.materialId).textureIndex == 0)
    {
        return 0.0;
    }
    // 直接 Indexing の Heap への GetDimensions を避け、描画中の材質と同じ世代の寸法を使う
    const MaterialRecord material = load_material(a_input.materialId);
    const float2 extent = float2(material.textureExtent & 0xffffu, material.textureExtent >> 16u);
    const float footprint = max(length(a_dx * extent), length(a_dy * extent));
    const float lod = saturate(log2(max(footprint, 1.0)) / max(1.0, float(material.textureLevels & 255u) - 1.0));
    return float3(lod, 1.0 - lod, 0.3);
}

// RGB ごとに発光・直接光を除いた割合を保存し、色の異なる複数の光源を一括で暗くしない
struct PostSurface
{
    float4 basis;
    float4 share;
};

PostSurface post_surface(float3 a_normal, float2 a_metallicRoughness, bool a_pbr, float3 a_share)
{
    PostSurface result;
    const float2 oct = encode_gbuffer_normal(a_normal);
    result.basis = float4(oct * 0.5 + 0.5, a_pbr ? a_metallicRoughness.y : 0.25, all(abs(oct) <= 1) ? 1 : 0);
    result.share = float4(saturate(a_share), a_pbr ? a_metallicRoughness.x : 0);
    return result;
}

// 両経路で同じライト一覧と反射モデルを使い、表示色への変換は最終出力で一度だけ行う
float4 shade_surface(SurfaceRecord a_surface, float3 a_position, float3 a_normal, float2 a_pixel, float a_viewDepth,
                     bool a_receivesShadows, bool a_samplesSpecularIbl, out PostSurface a_post)
{
    a_post = (PostSurface)0;
    if (scene_display() == k_showModel)
    {
        return float4(a_surface.usesPbr ? float3(1, 0.55, 0.1) : float3(0.15, 0.6, 1), 1);
    }
    if (scene_display() == k_showTangent)
    {
        return float4(0.5 + 0.5 * a_surface.tangent, 1);
    }
    if (scene_display() >= k_showAnisotropy && scene_display() <= k_showSheen)
    {
        const float value = scene_display() == k_showAnisotropy ? 0.5 + 0.5 * a_surface.anisotropy :
                            scene_display() == k_showClearCoat ? a_surface.clearCoat :
                            scene_display() == k_showCoatRoughness ? a_surface.coatRoughness : a_surface.sheen;
        return float4(value.xxx, 1);
    }
    if (scene_display() == 13 || scene_display() == 14)
    {
        return float4(scene_display() == 13 ? encode_srgb(a_surface.emission) : a_surface.occlusion.xxx, 1.0);
    }
    if (scene_display() == 1)
    {
        return float4(encode_srgb(a_surface.baseColor), 1.0);
    }
    if (scene_display() == 2)
    {
        return float4(0.5 + 0.5 * a_normal * rsqrt(max(dot(a_normal, a_normal), 1e-12)), 1.0);
    }
    if (scene_display() == 4 || scene_display() == 5)
    {
        float channel = scene_display() == 4 ? a_surface.metallicRoughness.y : a_surface.metallicRoughness.x;
        return float4(channel.xxx, 1.0);
    }
    if (scene_display() == 7)
    {
        float density = saturate(log2(1.0 + pixel_lights(a_pixel, a_viewDepth).y) / 6.0);
        return float4(density, 4.0 * density * (1.0 - density), 1.0 - density, 1.0);
    }
#ifdef CUE_WARP_MATERIAL_VIEW
    // 深度、遮蔽、速度を表示する場合は照明を評価せず、後段が使う法線と粗さを残す
    a_post = post_surface(a_normal, a_surface.metallicRoughness, a_surface.usesPbr, 0.0);
    return float4(encode_srgb(a_surface.baseColor), 1.0);
#else
    if ((scene_display() == 8 || scene_display() == 9) && (lightingFlags & k_lightingEnabled) == 0)
    {
        return float4(0, 0, 0, 1);
    }
    float4 color = float4(a_surface.baseColor, 1.0);
    float3 indirect = 0;
    [branch]
    if ((lightingFlags & k_lightingEnabled) != 0)
    {
        const uint2 lights = pixel_lights(a_pixel, a_viewDepth);
        color.rgb = evaluate_lighting(a_position, a_normal, lights, a_receivesShadows,
                                      a_samplesSpecularIbl, a_surface, indirect);
    }
    if (scene_display() == 0)
    {
        color.rgb += a_surface.emission;
    }
    a_post = post_surface(a_normal, a_surface.metallicRoughness, a_surface.usesPbr,
                          indirect / max(color.rgb, 1e-6));
    // Editor の View 合成が不透明の描画結果として扱えるよう Alpha を 1 に固定する
    return float4(encode_srgb(color.rgb), color.a);
#endif
}

float4 shade_forward(PixelInput a_input, bool a_samplesSpecularIbl, bool a_allowMask, bool a_receivesShadows,
                     bool a_defaultOnly, out PostSurface a_post)
{
    // 既定材質だけの Lit 描画では Texture Table を参照する分岐をコンパイル時に除外する
    if (a_defaultOnly)
    {
        a_input.materialId = 0;
    }
    a_post = post_surface(a_input.worldNormal, 0, false, 0);
    const bool hasOverride = a_input.baseColorOverride.a >= 0.0;
    const bool hasLighting = (lightingFlags & k_lightingEnabled) != 0;
    if (a_input.materialId == 0 && !hasOverride && !hasLighting &&
        (lightingFlags & k_decalsEnabled) == 0 && scene_display() == 0)
    {
        // 照明のない既定色は従来通り表示値を直接使う
        return float4(a_input.color, 1.0);
    }
    // Direct3D の Pixel Shader に届く SV_Position.w は補間後の Clip.w で、右手系透視投影では -View.z
    const bool readRoughness = hasLighting || (lightingFlags & k_screenBasis) != 0 ||
                               scene_display() == 4 || scene_display() == 5;
    SurfaceRecord surface = evaluate_surface(a_input, readRoughness);
    if (!a_defaultOnly)
    {
        apply_decals(surface, a_input.worldPosition, a_input.worldNormal, ddx(a_input.worldPosition),
                     ddy(a_input.worldPosition));
    }
    if (a_allowMask && surface.masked)
    {
        clip(surface.alpha - surface.alphaCutoff);
    }
    if (shows_geometry_color())
    {
        return float4(debug_material(a_input, ddx(a_input.uv), ddy(a_input.uv)), 1.0);
    }
    return shade_surface(surface, a_input.worldPosition, surface.normal,
                         a_input.position.xy, a_input.position.w, a_receivesShadows, a_samplesSpecularIbl, a_post);
}

// ポストプロセスを持たない Graph は色だけを出力する
struct ForwardOutput
{
    float4 color : SV_Target0;
#ifdef CUE_SCENE_MOTION
    float4 motion : SV_Target1;
    float4 basis : SV_Target2;
    float4 share : SV_Target3;
#endif
};

ForwardOutput pack_forward(PixelInput a_input, bool a_specular, bool a_mask, bool a_shadows, bool a_defaultOnly = false)
{
    ForwardOutput output;
    PostSurface post;
    output.color = shade_forward(a_input, a_specular, a_mask, a_shadows, a_defaultOnly, post);
#ifdef CUE_SCENE_MOTION
    output.motion = motion_vector(a_input.clipXyw, a_input.previousXyw);
    output.basis = post.basis;
    output.share = post.share;
#endif
    return output;
}

ForwardOutput ps_main(PixelInput a_input)
{
    return pack_forward(a_input, true, true, true);
}

// 影のないフレームでは WARP に影の分岐と複数の深度参照をコンパイルさせない
ForwardOutput ps_without_shadows(PixelInput a_input)
{
    return pack_forward(a_input, true, true, false);
}

// 頂点色・色上書き・照明・モーション出力は通常の Forward と同じ計算を使う
ForwardOutput ps_default_material(PixelInput a_input)
{
    return pack_forward(a_input, true, false, true, true);
}

ForwardOutput ps_default_material_without_shadows(PixelInput a_input)
{
    return pack_forward(a_input, true, false, false, true);
}

// マスクを含まないことが確定した不透明バッチ専用。奥の面をシェーディング前に除外する
[earlydepthstencil]
ForwardOutput ps_opaque(PixelInput a_input)
{
    return pack_forward(a_input, true, false, true);
}

float4 ps_translucent(PixelInput a_input
#ifdef CUE_POST_SURFACES
                      , out float4 a_basis : SV_Target1, out float4 a_share : SV_Target2
#endif
                      ) : SV_Target0
{
#ifdef CUE_POST_SURFACES
    a_basis = 0;
    a_share = 0;
#endif
    const bool hasLighting = (lightingFlags & k_lightingEnabled) != 0;
    const bool readRoughness = hasLighting || (lightingFlags & k_screenBasis) != 0 ||
                               scene_display() == 4 || scene_display() == 5;
    SurfaceRecord surface = evaluate_surface(a_input, readRoughness);
    apply_decals(surface, a_input.worldPosition, a_input.worldNormal, ddx(a_input.worldPosition), ddy(a_input.worldPosition));
    const float alpha = saturate(surface.alpha);
    clip(alpha - 1.0e-6);
    if (shows_geometry_color())
    {
        return float4(debug_material(a_input, ddx(a_input.uv), ddy(a_input.uv)), 1);
    }
    PostSurface post;
    const float4 lit = shade_surface(surface, a_input.worldPosition, surface.normal,
                                     a_input.position.xy, a_input.position.w, true, true, post);
#ifdef CUE_POST_SURFACES
    // 色だけを Alpha 合成し、補助面の Alpha は 1 にして手前の面で上書きする
    // Z の負値は半透明の View 深度。不透明面の Z は粗さで常に 0 以上
    if (post.basis.w > 0)
    {
        a_basis = float4(post.basis.xy, -min(a_input.clipXyw.z, 65504.0), 1);
        a_share = float4(post.basis.z, post.share.w, alpha, 1);
    }
#endif
    return float4(lit.rgb, alpha);
}

// Mesh Shader の出力を小さく保ち、候補の値を取得して共通の Forward Shading に渡す
PixelInput unpack_mesh_input(MeshPixelInput a_input)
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
    input.clipXyw = a_input.clipXyw;
    input.previousXyw = a_input.previousXyw;
    return input;
}

ForwardOutput ps_mesh_slim(MeshPixelInput a_input)
{
    return pack_forward(unpack_mesh_input(a_input), false, true, true);
}

// 影のないフレームでは、候補の復元は共通のまま影の参照と比較処理だけを省く
ForwardOutput ps_mesh_without_shadows(MeshPixelInput a_input)
{
    return pack_forward(unpack_mesh_input(a_input), false, true, false);
}

// 深度 Test 前の被覆回数。通常の Alpha 判定を通った面だけを浮動小数点の Mask に加算する
float4 ps_overdraw(PixelInput a_input) : SV_Target0
{
    const SurfaceRecord surface = evaluate_surface(a_input, false);
    if (surface.masked)
    {
        clip(surface.alpha - surface.alphaCutoff);
    }
    else if (a_input.materialId != 0 && load_material(a_input.materialId).alphaMode == 2)
    {
        clip(surface.alpha - 1.0e-6);
    }
    return 1.0;
}

float4 ps_mesh_overdraw(MeshPixelInput a_input) : SV_Target0
{
    return ps_overdraw(unpack_mesh_input(a_input));
}

cbuffer DeferredFrame : register(b2)
{
    row_major float4x4 inverseView;
    float4 deferredProjection;
};

Texture2D<float4> gbufferBaseMetallic : register(t4);
Texture2D<float4> gbufferNormalRoughnessModel : register(t5);
Texture2D<float> gbufferDepth : register(t6);
Texture2D<float4> gbufferEmissionOcclusion : register(t10);
Texture2D<float4> gbufferLayers : register(t11);
Texture2D<float4> gbufferTangentCoat : register(t12);
Texture2D<float4> gbufferSheen : register(t14);

GBufferOutput ps_gbuffer(PixelInput a_input)
{
    SurfaceRecord surface = evaluate_surface(a_input, true);
    apply_decals(surface, a_input.worldPosition, a_input.worldNormal, ddx(a_input.worldPosition), ddy(a_input.worldPosition));
    if (surface.masked)
    {
        clip(surface.alpha - surface.alphaCutoff);
    }
    if (shows_geometry_color())
    {
        return pack_gbuffer(debug_material(a_input, ddx(a_input.uv), ddy(a_input.uv)), 0.0, float3(0, 0, 1), false);
    }
    GBufferOutput output = pack_surface(surface);
#ifdef CUE_SCENE_MOTION
    output.motion = motion_vector(a_input.clipXyw, a_input.previousXyw);
#endif
    return output;
}

float4 ps_deferred(float4 a_pixel : SV_Position, float2 a_uv : TEXCOORD0
#ifdef CUE_POST_SURFACES
                   , out float4 a_basis : SV_Target1, out float4 a_share : SV_Target2
#endif
                   ) : SV_Target0
{
#ifdef CUE_POST_SURFACES
    a_basis = 0;
    a_share = 0;
#endif
    // GBuffer の主要 5 項目と深度を同一フレームから読み、各タイルに View 全体を縮小して表示する
    if (scene_display() == k_showGBuffer)
    {
        uint width, height;
        gbufferDepth.GetDimensions(width, height);
        const float2 cells = a_pixel.xy * float2(3, 2) / float2(width, height);
        const uint panel = (uint)cells.x + 3 * (uint)cells.y;
        const int3 sampleAt = int3(int2(frac(cells) * float2(width, height)), 0);
        const float4 basis = gbufferNormalRoughnessModel.Load(sampleAt);
        if (basis.w == k_gbufferEmpty)
        {
            return float4(0, 0, 0, 1);
        }
        const float3 layers = gbufferLayers.Load(sampleAt).rgb;
        const float3 value = panel == 0 ? encode_srgb(gbufferBaseMetallic.Load(sampleAt).rgb) :
            panel == 1 ? 0.5 + 0.5 * decode_gbuffer_normal(basis.xy) :
            panel == 2 ? encode_srgb(gbufferEmissionOcclusion.Load(sampleAt).rgb) :
            panel == 3 ? float3(0.5 + 0.5 * layers.x, layers.yz) :
            panel == 4 ? 0.5 + 0.5 * decode_gbuffer_normal(gbufferTangentCoat.Load(sampleAt).xy) :
            gbufferDepth.Load(sampleAt).xxx;
        return float4(value, 1);
    }
    const int3 address = int3(int2(a_pixel.xy), 0);
    const float4 normalRoughnessModel = gbufferNormalRoughnessModel.Load(address);
    if (normalRoughnessModel.w == k_gbufferEmpty)
    {
        // Clear した FinalColor を背景として残す
        discard;
    }
    const float4 baseMetallic = gbufferBaseMetallic.Load(address);
    if (shows_geometry_color())
    {
        return float4(baseMetallic.rgb, 1.0);
    }
    const float depth = gbufferDepth.Load(address);
    const float2 ndc = a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0) +
                       float2(inverseView[0].w, inverseView[1].w);
    // depth = -DepthScale + DepthTranslation / Clip.w から、View の位置と Clip.w の逆数を戻す
    const float reciprocalW = (depth + deferredProjection.z) / deferredProjection.w;
    const float3 view = float3(ndc / deferredProjection.xy, -1.0) / reciprocalW;
    const float3 world = mul(float4(view, 1.0), inverseView).xyz;
    SurfaceRecord surface = (SurfaceRecord)0;
    const float4 emissionOcclusion = gbufferEmissionOcclusion.Load(address);
    const float4 layers = gbufferLayers.Load(address);
    surface.emission = emissionOcclusion.rgb;
    surface.occlusion = emissionOcclusion.a;
    surface.anisotropy = layers.x;
    surface.clearCoat = layers.y;
    surface.coatRoughness = layers.z;
    surface.sheen = layers.w;
    const float4 tangentCoat = gbufferTangentCoat.Load(address);
    const float4 sheen = gbufferSheen.Load(address);
    surface.tangent = decode_gbuffer_normal(tangentCoat.xy);
    surface.coatNormal = decode_gbuffer_normal(tangentCoat.zw);
    surface.sheenColor = sheen.rgb;
    surface.sheenRoughness = sheen.a;
    surface.baseColor = baseMetallic.rgb;
    surface.metallicRoughness = float2(baseMetallic.a, normalRoughnessModel.z);
    surface.usesPbr = normalRoughnessModel.w == k_gbufferPbr;
    // Forward と同じ正の View 奥行きで Light Grid の区画を引く
    PostSurface post;
    const float4 color = shade_surface(surface, world, decode_gbuffer_normal(normalRoughnessModel.xy),
                                       a_pixel.xy, -view.z, true, false, post);
#ifdef CUE_POST_SURFACES
    a_basis = post.basis;
    a_share = post.share;
#endif
    return color;
}
