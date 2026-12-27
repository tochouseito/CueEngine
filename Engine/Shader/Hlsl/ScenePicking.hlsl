#include "StaticMesh.hlsl"

// 同じ間接描画の Instance 索引を、採用された Transform へ引き直す
struct PickVertex
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint transformIndex : TEXCOORD1;
    nointerpolation uint materialId : TEXCOORD2;
    nointerpolation float alphaOverride : TEXCOORD3;
};

PickVertex vs_pick(VertexInput a_input, uint a_instanceId : SV_InstanceID)
{
    const Candidate candidate = candidates[instanceIndices[instanceStart + a_instanceId]];
    PickVertex output;
    output.position = mul(float4(a_input.position, 1.0), transforms[candidate.transformIndex].worldViewProjection);
    output.uv = a_input.uv;
    output.transformIndex = candidate.transformIndex;
    output.materialId = candidate.materialId;
    output.alphaOverride = candidate.baseColorOverride.a;
    return output;
}

// 0 は背景。位置と法線はこの Pixel の深度と画面勾配から同じ Camera で復元する
float4 ps_pick(PickVertex a_input) : SV_Target0
{
    const float z = a_input.position.z;
    const float2 gradient = float2(ddx(z), ddy(z));
    const float2 uvDx = ddx(a_input.uv);
    const float2 uvDy = ddy(a_input.uv);
    if (a_input.materialId != 0)
    {
        const MaterialRecord material = load_material(a_input.materialId);
        if (material.alphaMode == 1)
        {
            const float alpha = a_input.alphaOverride >= 0 ? a_input.alphaOverride : material.baseColor.a;
            const float texel = material.textureIndex == 0 ? 1.0 :
                sample_surface_texture(material.textureIndex, a_input.uv, uvDx, uvDy).a;
            clip(alpha * texel - material.alphaCutoff);
        }
    }
    return float4(float(a_input.transformIndex + 1), z, gradient);
}
