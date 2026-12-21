#define CUE_SCENE_DIRECT_HEAP
#include "StaticMesh.hlsl"

struct VisibilityVertex
{
    float4 position : SV_Position;
    nointerpolation uint candidateKey : TEXCOORD0;
};

// Candidate の添字を保存すると、Draw が並べ替えられても Material と Mesh Range を引ける
VisibilityVertex vs_visibility(float3 a_position : POSITION, uint a_instanceId : SV_InstanceID)
{
    const uint candidateIndex = instanceIndices[instanceStart + a_instanceId];
    const Candidate candidate = candidates[candidateIndex];
    VisibilityVertex output;
    output.position = mul(float4(a_position, 1.0), transforms[candidate.transformIndex].worldViewProjection);
    // 0 は Visibility Buffer の Clear 値として予約する
    output.candidateKey = candidateIndex + 1;
    return output;
}

uint2 ps_visibility(VisibilityVertex a_input, uint a_primitiveId : SV_PrimitiveID) : SV_Target0
{
    return uint2(a_input.candidateKey, a_primitiveId);
}

struct MeshRange
{
    uint indexCount;
    uint firstIndex;
    int baseVertex;
    uint pageAndIndexFormat;
};

StructuredBuffer<MeshRange> meshRanges : register(t8);

cbuffer ResolveViewport : register(b3)
{
    float2 inverseViewport;
    uint visibilityDescriptor;
    uint pageDescriptorBase;
};

// Uint16 の 2 要素を DWORD で読み、必要な方を取り出す。Page の末尾は DWORD 境界まで確保する
uint load_mesh_index(ByteAddressBuffer a_indices, uint a_index, bool a_isUint32)
{
    if (a_isUint32)
    {
        return a_indices.Load(a_index * 4);
    }
    const uint word = a_indices.Load((a_index & ~1u) * 2);
    return (word >> ((a_index & 1u) * 16)) & 0xffffu;
}

struct TriangleInterpolation
{
    float3 weights;
    float3 quadWeights;
    float3 quadRightWeights;
    float3 quadDownWeights;
};

// 退化した Helper Pixel では実際に描画する Pixel の属性を使い、非有限の勾配を引き継がない
float3 normalize_triangle_weights(float3 a_weights, float3 a_fallback)
{
    const float sum = a_weights.x + a_weights.y + a_weights.z;
    if (sum == 0.0 || !isfinite(sum))
    {
        return a_fallback;
    }
    const float3 normalized = a_weights / sum;
    return all(isfinite(normalized)) ? normalized : a_fallback;
}

// 元の Clip 座標で投影を解き、Near Plane で切断された Triangle も同じ属性で補間する
TriangleInterpolation interpolate_triangle(float4 a_first, float4 a_second, float4 a_third, float2 a_pixel)
{
    const float2 ndcStep = inverseViewport * float2(2.0, -2.0);
    const float2 ndc = a_pixel * ndcStep + float2(-1.0, 1.0);
    const float3 clipW = float3(a_first.w, a_second.w, a_third.w);
    const float3 x = float3(a_first.x, a_second.x, a_third.x) - ndc.x * clipW;
    const float3 y = float3(a_first.y, a_second.y, a_third.y) - ndc.y * clipW;
    // Σ weight (clip.xy - ndc * clip.w) = 0 を満たす重みを、各頂点の w で除算せず求める
    const float3 weights = cross(x, y);
    const float3 weightsDx = cross(-ndcStep.x * clipW, y);
    const float3 weightsDy = cross(x, -ndcStep.y * clipW);
    const uint2 quadOffset = uint2(a_pixel) & 1u;
    const float3 quadWeights = weights - quadOffset.x * weightsDx - quadOffset.y * weightsDy;
    TriangleInterpolation result;
    result.weights = normalize_triangle_weights(weights, float3(1.0, 0.0, 0.0));
    result.quadWeights = normalize_triangle_weights(quadWeights, result.weights);
    result.quadRightWeights = normalize_triangle_weights(quadWeights + weightsDx, result.weights);
    result.quadDownWeights = normalize_triangle_weights(quadWeights + weightsDy, result.weights);
    return result;
}

GBufferOutput ps_resolve(float4 a_position : SV_Position)
{
    Texture2D<uint2> visibility = ResourceDescriptorHeap[visibilityDescriptor];
    const uint2 hit = visibility.Load(int3(int2(a_position.xy), 0));
    [branch]
    if (hit.x == 0)
    {
        // 背景では出力だけでなく後続の Root SRV アクセスも止める
        discard;
        return (GBufferOutput)0;
    }
    const Candidate candidate = candidates[max(hit.x, 1u) - 1u];
    const MeshRange mesh = meshRanges[candidate.groupIndex];
    [branch]
    if (hit.y >= mesh.indexCount / 3u)
    {
        discard;
        return (GBufferOutput)0;
    }

    // IA と同じ Page Buffer を参照する。Pixel ごとに別の Page を選ぶことがある
    const uint page = pageDescriptorBase + (mesh.pageAndIndexFormat >> 1) * 4;
    ByteAddressBuffer positions = ResourceDescriptorHeap[NonUniformResourceIndex(page)];
    ByteAddressBuffer normals = ResourceDescriptorHeap[NonUniformResourceIndex(page + 1)];
    ByteAddressBuffer texcoords = ResourceDescriptorHeap[NonUniformResourceIndex(page + 2)];
    ByteAddressBuffer indices = ResourceDescriptorHeap[NonUniformResourceIndex(page + 3)];
    const uint firstIndex = mesh.firstIndex + hit.y * 3;
    const bool isUint32 = (mesh.pageAndIndexFormat & 1u) != 0;
    const uint first = mesh.baseVertex + load_mesh_index(indices, firstIndex, isUint32);
    const uint second = mesh.baseVertex + load_mesh_index(indices, firstIndex + 1, isUint32);
    const uint third = mesh.baseVertex + load_mesh_index(indices, firstIndex + 2, isUint32);

    const TransformRecord transform = transforms[candidate.transformIndex];
    const float4 firstClip = mul(float4(asfloat(positions.Load3(first * 12)), 1.0), transform.worldViewProjection);
    const float4 secondClip = mul(float4(asfloat(positions.Load3(second * 12)), 1.0), transform.worldViewProjection);
    const float4 thirdClip = mul(float4(asfloat(positions.Load3(third * 12)), 1.0), transform.worldViewProjection);
    const TriangleInterpolation interpolation = interpolate_triangle(firstClip, secondClip, thirdClip, a_position.xy);

    const float2 uv0 = asfloat(texcoords.Load2(first * 8));
    const float2 uv1 = asfloat(texcoords.Load2(second * 8));
    const float2 uv2 = asfloat(texcoords.Load2(third * 8));
    const float3x2 triangleUv = float3x2(uv0, uv1, uv2);
    const float3 normal0 = asfloat(normals.Load3(first * 12));
    const float3 normal1 = asfloat(normals.Load3(second * 12));
    const float3 normal2 = asfloat(normals.Load3(third * 12));

    PixelInput input = (PixelInput)0;
    input.uv = mul(interpolation.weights, triangleUv);
    input.color = 0.15 + 0.75 * mul(interpolation.weights, float3x3(abs(normal0), abs(normal1), abs(normal2)));
    input.materialId = candidate.materialId;
    input.baseColorOverride = candidate.baseColorOverride;
    if (needs_world_basis())
    {
        const float3 normal = mul(interpolation.weights, float3x3(normal0, normal1, normal2));
        const LightingTransform lighting = lightingTransforms[candidate.transformIndex];
        input.worldNormal = normal.x * lighting.normalX.xyz + normal.y * lighting.normalY.xyz +
                            normal.z * lighting.normalZ.xyz;
    }

    // 同じ Triangle 上で外挿した Quad の左右・上下から、Classic と同じ単位の Texture 勾配を渡す
    const float2 uvDx = mul(interpolation.quadRightWeights - interpolation.quadWeights, triangleUv);
    const float2 uvDy = mul(interpolation.quadDownWeights - interpolation.quadWeights, triangleUv);
    float3 positionDx = 0.0;
    float3 positionDy = 0.0;
    if (needs_world_basis())
    {
        const float3x3 positionsLocal = float3x3(asfloat(positions.Load3(first * 12)), asfloat(positions.Load3(second * 12)),
                                            asfloat(positions.Load3(third * 12)));
        const float3 local = mul(interpolation.weights, positionsLocal);
        input.worldPosition = mul(float4(local, 1.0), lightingTransforms[candidate.transformIndex].world).xyz;
        const float3x3 basis = (float3x3)lightingTransforms[candidate.transformIndex].world;
        positionDx = mul(mul(interpolation.quadRightWeights - interpolation.quadWeights, positionsLocal), basis);
        positionDy = mul(mul(interpolation.quadDownWeights - interpolation.quadWeights, positionsLocal), basis);
    }
    SurfaceRecord surface = evaluate_surface(input, true, uvDx, uvDy, positionDx, positionDy);
    apply_decals(surface, input.worldPosition, input.worldNormal, positionDx, positionDy);
    if (scene_display() == k_showEntity)
    {
        input.color = entity_color(lightingTransforms[candidate.transformIndex]);
    }
    else if (scene_display() == k_showMeshlet)
    {
        input.color = 0.25;
    }
    if (shows_geometry_color())
    {
        return pack_gbuffer(debug_material(input, uvDx, uvDy), 0.0, float3(0, 0, 1), false);
    }
    GBufferOutput result = pack_surface(surface);
#ifdef CUE_SCENE_MOTION
    // Visibility の面と同じ透視補正済みの重心座標で前回位置を復元する
    if ((displayAndFilter >> 8) != 0)
    {
        const float3 local = mul(interpolation.weights, float3x3(asfloat(positions.Load3(first * 12)),
            asfloat(positions.Load3(second * 12)), asfloat(positions.Load3(third * 12))));
        const float3 clip = mul(interpolation.weights, float3x3(firstClip.xyw, secondClip.xyw, thirdClip.xyw));
        result.motion = motion_vector(clip, previous_clip(local, candidate.transformIndex));
    }
#endif
    return result;
}
