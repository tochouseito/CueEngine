#ifndef CUE_SKIN_DEFORM
#define CUE_SKIN_DEFORM

struct LightingTransform
{
    row_major float4x4 world;
    float4 normalX;
    float4 normalY;
    float4 normalZ;
};

struct SkinInfluences
{
    uint2 packedJoints;
    float4 weights;
};

StructuredBuffer<SkinInfluences> skinInfluences : register(t72);
StructuredBuffer<LightingTransform> skinPalette : register(t73);

// 同一 Frame の頂点番号と姿勢を Forward、影、選択輪郭で共有する
float3 deform_skin_vertex(float3 a_position, float3 a_normal, uint a_vertex, out float3 normal)
{
    const SkinInfluences influences = skinInfluences[a_vertex];
    const uint4 joints = uint4(influences.packedJoints.x & 0xffff, influences.packedJoints.x >> 16,
                               influences.packedJoints.y & 0xffff, influences.packedJoints.y >> 16);
    float3 position = 0.0;
    normal = 0.0;
    float totalWeight = 0.0;
    [unroll]
    for (uint index = 0; index < 4; ++index)
    {
        const float weight = influences.weights[index];
        if (weight > 0.0)
        {
            const LightingTransform bone = skinPalette[joints[index]];
            position += weight * mul(float4(a_position, 1.0), bone.world).xyz;
            const float3 transformed = a_normal.x * bone.normalX.xyz +
                                       a_normal.y * bone.normalY.xyz + a_normal.z * bone.normalZ.xyz;
            const float lengthSquared = dot(transformed, transformed);
            if (lengthSquared > 0.00000001)
            {
                normal += weight * transformed * rsqrt(lengthSquared);
            }
            totalWeight += weight;
        }
    }
    // 静止部分や法線が打ち消し合う場合は、基準頂点の値を保つ
    position = totalWeight > 0.0 ? position / totalWeight : a_position;
    const float normalLengthSquared = dot(normal, normal);
    normal = normalLengthSquared > 0.00000001 ? normal * rsqrt(normalLengthSquared) : a_normal;
    return position;
}

// 位置だけを必要とする Pass の法線計算は Shader Compiler が除去する
float3 deform_skin_position(float3 a_position, uint a_vertex)
{
    float3 normal;
    return deform_skin_vertex(a_position, 0.0, a_vertex, normal);
}
#endif
