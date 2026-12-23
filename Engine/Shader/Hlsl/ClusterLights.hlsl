// 1 グループが 1 クラスタのリストを構築する。タイル分割は深度のある画素の区間だけを扱う
cbuffer LightGrid : register(b0)
{
    row_major float4x4 view;
    uint3 divisions;
    uint lightCount;
    float2 inverseSize;
    float logNear;
    float logStep;
    float2 projection;
    float radiusScale;
    float nearClip;
    float farClip;
    float depthScale;
    float depthOffset;
    uint capacity;
};

struct LightRecord
{
    float3 position;
    float range;
    float3 color;
    float intensity;
};

StructuredBuffer<LightRecord> lights : register(t0);
RWStructuredBuffer<uint2> ranges : register(u0);
RWStructuredBuffer<uint> indices : register(u1);
Texture2D<float> tileDepth : register(t1);
groupshared uint visible;
groupshared uint depthMin;
groupshared uint depthMax;

// 深度クリップの丸めとピクセル中心の誤差を含む View 空間の外接箱で判定する
void collect_lights(uint3 cell, uint lane, bool tiled)
{
    const uint index = (cell.z * divisions.y + cell.y) * divisions.x + cell.x;
    const uint first = index * capacity;
    const float epsilon = 4.768372e-7;
    const float farSlope = depthScale - 1.0 - epsilon * (depthScale + 1.0);
    const bool last = cell.z + 1 == divisions.z;
    if (last && farSlope <= 0.0)
    {
        // 有限な上限を保証できない最奥区画では全灯を使う
        if (lane == 0)
        {
            ranges[index] = uint2(0, 0xffffffffu);
        }
        return;
    }
    const float pad = 4e-6 * (1.0 + abs(logNear) + divisions.z * logStep);
    float nearZ = (cell.z == 0 ? min(nearClip, depthOffset * (1.0 - epsilon) / (depthScale * (1.0 + epsilon)))
                                     : exp2(logNear + cell.z * logStep)) * (1.0 - pad);
    float farZ = (last ? max(farClip, depthOffset * (1.0 + epsilon) / farSlope)
                             : exp2(logNear + (cell.z + 1) * logStep)) * (1.0 + pad);
    if (tiled)
    {
        if (lane == 0)
        {
            depthMin = asuint(1.0f);
            depthMax = 0;
        }
        GroupMemoryBarrierWithGroupSync();
        // 境界での丸めと分割しきれない端数を考慮し、隣接する1画素も含める
        uint2 size;
        tileDepth.GetDimensions(size.x, size.y);
        uint2 lo = (uint2)max(int2(0, 0), int2(cell.xy * size / divisions.xy) - 1);
        uint2 hi = min(size, ((cell.xy + 1) * size + divisions.xy - 1) / divisions.xy + 1);
        uint2 span = hi - lo;
        for (uint j = lane; j < span.x * span.y; j += 32)
        {
            float d = tileDepth.Load(int3(lo + uint2(j % span.x, j / span.x), 0));
            if (d >= 0 && d < 1)
            {
                InterlockedMin(depthMin, asuint(d));
                InterlockedMax(depthMax, asuint(d));
            }
        }
        GroupMemoryBarrierWithGroupSync();
        if (depthMin > depthMax)
        {
            if (lane == 0)
            {
                ranges[index] = uint2(first, 0);
            }
            return;
        }
        // D3D の正規化深度から正の視距離に戻す。遠方の量子化誤差を外側に広げる
        nearZ = max(nearZ, depthOffset * (1.0 - pad) / (depthScale - asfloat(depthMin) + epsilon));
        farZ = min(farZ, depthOffset * (1.0 + pad) / max(farSlope, depthScale - asfloat(depthMax) - epsilon));
    }
    const float2 margin = inverseSize * 2.0 + 4e-6;
    const float2 a = (float2(cell.xy) * 2.0 / divisions.xy - 1.0 - margin) / projection;
    const float2 b = ((float2(cell.xy) + 1.0) * 2.0 / divisions.xy - 1.0 + margin) / projection;
    const float3 lower = float3(min(min(a, b) * nearZ, min(a, b) * farZ), nearZ);
    const float3 upper = float3(max(max(a, b) * nearZ, max(a, b) * farZ), farZ);

    // グループ内のビット位置で元の光源順を維持し、加算順を Forward と一致させる
    uint count = 0;
    for (uint base = 0; base < lightCount; base += 32)
    {
        if (lane == 0)
        {
            visible = 0;
        }
        GroupMemoryBarrierWithGroupSync();
        const uint lightIndex = base + lane;
        if (lightIndex < lightCount)
        {
            const LightRecord light = lights[lightIndex];
            const float4 position = float4(light.position, 1.0);
            const float3 center = mul(position, view).xyz * float3(1, 1, -1);
            const float3 error = mul(abs(position), abs(view)).xyz;
            const float radius = light.range * radiusScale + 4e-6 * (error.x + error.y + error.z);
            const float3 delta = center - clamp(center, lower, upper);
            if (light.range > 0 && light.intensity != 0 && dot(delta, delta) <= radius * radius)
            {
                InterlockedOr(visible, 1u << lane);
            }
        }
        GroupMemoryBarrierWithGroupSync();
        const uint mask = visible;
        GroupMemoryBarrierWithGroupSync();
        const uint bit = 1u << lane;
        const uint offset = count + countbits(mask & (bit - 1u));
        if ((mask & bit) != 0 && offset < capacity)
        {
            indices[first + offset] = lightIndex;
        }
        count += countbits(mask);
    }
    if (lane == 0)
    {
        // 予算を超えたセルだけ既存 Pixel Shader の全灯走査に戻す
        ranges[index] = uint2(first, count > capacity ? 0xffffffffu : count);
    }
}

[numthreads(32, 1, 1)]
void build_light_lists(uint3 cell : SV_GroupID, uint lane : SV_GroupIndex)
{
    collect_lights(cell, lane, false);
}

[numthreads(32, 1, 1)]
void build_tile_lists(uint3 cell : SV_GroupID, uint lane : SV_GroupIndex)
{
    collect_lights(cell, lane, true);
}
