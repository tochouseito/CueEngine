// Scene と Game で共有する静的な不透明／Masked 面を同じ交差規則で追跡する
#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif
Texture2D<float4> materialTextures[CUE_SCENE_TEXTURE_COUNT - 1] : register(t0, space1);
TextureCube<float4> sky : register(t0, space2);
SamplerState materialSampler : register(s0);
#include "RayScene.hlsli"

Texture2D<float> g_depth : register(t0);
cbuffer RayLighting : register(b0)
{
    row_major float4x4 g_inverseView;
    float4 g_projection;
    float4 g_settings;
    uint4 g_historyInfo;
};

cbuffer RayProbes : register(b1)
{
    uint g_probeFrame;
};
RWStructuredBuffer<ProbeLobe> probeOutput : register(u1);
groupshared float4 probeSamples[64];
groupshared float3 probeDirections[64];

/// @brief 環境の方向は Skybox とそろえる。未指定の場合は環境光を使う
float3 environment(float3 dir, float roughness)
{
    float4 p = rayWorld[4];
    if (p.z < 0)
    {
        return rayWorld[1].rgb;
    }
    float3 rotated = float3(p.x * dir.x - p.y * dir.z, dir.y, p.y * dir.x + p.x * dir.z);
    return sky.SampleLevel(materialSampler, rotated, roughness * 5).rgb * p.z;
}

/// @brief レイが当たった位置で光源の距離、照射角と遮蔽を個別に判定する
float3 direct_light(SurfaceHit hit, float3 pos, float3 view, uint seed)
{
    uint3 counts = uint3(rayWorld[2].xyz);
    uint count = counts.x + counts.y + counts.z;
    // 大量の光源では均等な確率で候補を抽出し、選択確率の逆数で補正する
    uint samples = min(count, 16u);
    float3 sum = 0;
    [loop]
    for (uint i = 0; i < samples; ++i)
    {
        uint index = count <= samples ? i : (seed + i * count / samples) % count;
        uint start = 5 + index * 4;
        float4 light = rayWorld[start];
        float4 color = rayWorld[start + 1];
        float3 toLight = -light.xyz;
        float distance = 1e6;
        float attenuation = 1;
        if (index < counts.x + counts.y)
        {
            toLight = light.xyz - pos;
            distance = length(toLight);
            if (distance <= 0.001 || distance >= light.w)
            {
                continue;
            }
            toLight /= distance;
            attenuation = 1 - distance / light.w;
            attenuation *= attenuation;
            if (index >= counts.x)
            {
                float4 cone = rayWorld[start + 2];
                attenuation *= smoothstep(cone.w, rayWorld[start + 3].x, dot(-toLight, cone.xyz));
            }
        }
        float noL = saturate(dot(hit.normal, toLight));
        if (noL > 0 && attenuation > 0 && color.w > 0 && !light_blocked(index, pos, hit.normal, toLight, distance))
        {
            float3 h = normalize(view + toLight);
            float noV = max(dot(hit.normal, view), 0.001);
            float noH = saturate(dot(hit.normal, h));
            float alpha = max(hit.roughness * hit.roughness, 0.01);
            float d = (noH * noH) * (alpha * alpha - 1) + 1;
            float distribution = alpha * alpha / (3.14159265 * d * d);
            float k = alpha * 0.5;
            float visibility = 0.25 / (lerp(noV, 1, k) * lerp(noL, 1, k));
            float3 f0 = lerp(0.04, hit.base, hit.metallic);
            float3 fresnel = f0 + (1 - f0) * pow(1 - saturate(dot(h, view)), 5);
            float3 brdf = hit.base * (1 - hit.metallic) + (hit.roughness < 0 ? 0 : fresnel * distribution * visibility);
            sum += brdf * color.rgb * (color.w * noL * attenuation);
        }
    }
    return hit.emission + sum * (float(count) / max(1u, samples));
}

/// @brief 各方向へ 1 本ずつ飛ばし、同じ Probe の 6 軸の照度と距離分布を更新する
[numthreads(64, 1, 1)]
void update_probes(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint index = group.x;
    float3 origin = probe_position(index);
    float z = 1 - (2 * lane + 1) / 64.0;
    float angle = 2.39996323 * lane + 6.28318531 * frac(g_probeFrame * 0.618034 + index * 0.754877);
    float3 dir = float3(sqrt(1 - z * z) * float2(cos(angle), sin(angle)), z);
    float limit = rayWorld[0].w * 4;
    SurfaceHit hit = query_surface(origin, dir, limit, false);
    float3 radiance = 0;
    if (hit.distance > 0)
    {
        float3 pos = origin + hit.distance * dir;
        radiance = direct_light(hit, pos, -dir, (lane + 64 * index + 16384 * g_probeFrame) * 2654435761u);
        radiance += hit.base * (1 - hit.metallic) * rayWorld[1].rgb;
    }
    // 未交差の環境光は通常の SH と重複加算しない
    probeSamples[lane] = float4(radiance, hit.distance > 0 ? hit.distance : limit);
    probeDirections[lane] = dir;
    GroupMemoryBarrierWithGroupSync();
    if (lane >= 6)
    {
        return;
    }
    float3 lighting = 0;
    float2 moments = 0;
    float2 weights = 0;
    [loop]
    for (uint i = 0; i < 64; ++i)
    {
        float w = saturate(probeDirections[i][lane / 2] * ((lane & 1) ? -1 : 1));
        float distance = probeSamples[i].w;
        float weight = w * w * w * w;
        lighting += probeSamples[i].rgb * w;
        moments += float2(distance, distance * distance) * weight;
        weights += float2(w, weight);
    }
    uint output = index * 6 + lane;
    ProbeLobe result = (ProbeLobe)0;
    result.irradiance = float4(lighting / weights.x, 1);
    result.moments = moments / weights.y;
    if (g_probeFrame > 0)
    {
        ProbeLobe previous = probeOutput[output];
        float history = min(rayWorld[2].w, float(g_probeFrame) / (g_probeFrame + 1));
        result.irradiance.rgb = lerp(result.irradiance.rgb, previous.irradiance.rgb, history);
        result.moments = lerp(result.moments, previous.moments, history);
    }
    probeOutput[output] = result;
}

/// @brief 画面の各 Ray に沿って格子のセルを順番に訪ね、最初に見える Probe を表示する
float4 show_probes(float3 eye, float3 dir, float limit)
{
    float spacing = rayWorld[0].w;
    float3 lo = rayWorld[0].xyz - 0.5 * k_probeGrid * spacing;
    float3 inv = rcp(float3(abs(dir.x) < 1e-7 ? 1e-7 : dir.x, abs(dir.y) < 1e-7 ? 1e-7 : dir.y,
                            abs(dir.z) < 1e-7 ? 1e-7 : dir.z));
    float3 a = (lo - eye) * inv;
    float3 b = (lo + k_probeGrid * spacing - eye) * inv;
    float3 start = min(a, b);
    float3 end = max(a, b);
    float t = max(0, max(start.x, max(start.y, start.z)));
    limit = min(limit, min(end.x, min(end.y, end.z)));
    [loop]
    for (uint i = 0; i < 20 && t < limit; ++i)
    {
        float3 p = (eye + dir * (t + spacing * 0.0001) - lo) / spacing;
        uint3 cell = uint3(clamp(floor(p), 0, k_probeGrid - 1));
        uint index = probe_index(cell);
        float3 offset = probe_position(index) - eye;
        float depth = dot(offset, dir);
        float3 relative = depth * dir - offset;
        float r = spacing * 0.09;
        float d = r * r - dot(relative, relative);
        if (d > 0 && depth > 0 && depth - sqrt(d) < limit)
        {
            float3 n = (relative - dir * sqrt(d)) / r;
            return float4(probe_radiance(index, n) + float3(0.015, 0.04, 0.06), 1);
        }
        float3 next = (lo + (cell + step(0, dir)) * spacing - eye) * inv;
        t = min(next.x, min(next.y, next.z));
    }
    return 0;
}

/// @brief D3D の 0～1 深度から視点空間に戻す
float3 view_position(int2 a_pixel)
{
    float2 uv = (float2(a_pixel) + 0.5) * g_settings.xy;
    float2 ndc = uv * float2(2, -2) + float2(-1, 1) + g_settings.zw;
    float distance = g_projection.w / (g_depth.Load(int3(a_pixel, 0)) + g_projection.z);
    return float3(ndc / g_projection.xy, -1) * distance;
}

// 1 画素の履歴は直前の法線・深度と、乗算済み色および透過率を同じ索引に保持する
struct RayHistory
{
    float4 value;
    float4 normalDepth;
};
RWStructuredBuffer<RayHistory> g_history : register(u0);
StructuredBuffer<RayHistory> g_filter : register(t3);

/// @brief 各画素と蓄積回数で独立した乱数列を作る
float random_sample(inout uint a_state)
{
    a_state ^= a_state << 13;
    a_state ^= a_state >> 17;
    a_state ^= a_state << 5;
    return (a_state >> 8) / 16777216.0;
}

/// @brief 法線を中心に、余弦を重みとした半球方向を求める
float3 scatter(float3 a_normal, inout uint a_state)
{
    float3 axis = abs(a_normal.y) > 0.95 ? float3(1, 0, 0) : float3(0, 1, 0);
    float3 tangent = normalize(cross(axis, a_normal));
    float radius2 = random_sample(a_state);
    float angle = 6.283185307 * random_sample(a_state);
    return sqrt(1 - radius2) * a_normal + sqrt(radius2) *
        (cos(angle) * tangent + sin(angle) * cross(a_normal, tangent));
}

/// @brief GGX の法線分布から半角ベクトルを選び、粗い面ほど反射方向を広げる
float3 gloss(float3 n, float roughness, inout uint rng)
{
    float u = random_sample(rng);
    float angle = random_sample(rng) * 6.28318531;
    float alpha = max(roughness * roughness, 0.0001);
    float cosine = sqrt((1 - u) / (1 - u + alpha * alpha * u));
    float3 x = normalize(cross(abs(n.y) > 0.95 ? float3(1, 0, 0) : float3(0, 1, 0), n));
    return cosine * n + sqrt(saturate(1 - cosine * cosine)) * (cos(angle) * x + sin(angle) * cross(n, x));
}

/// @brief 画面の外も含めて各交差面の発光と直射光を計算し、拡散・鏡面の一方を確率的に追跡する
float4 trace_path(float3 dir, float depth, inout uint rng)
{
    float3 origin = g_inverseView[3].xyz;
    float3 throughput = 1;
    float3 radiance = 0;
    [loop]
    for (uint bounce = 0; bounce < g_historyInfo.y; ++bounce)
    {
        SurfaceHit hit = query_surface(origin, dir, 1e6, false);
        if (hit.distance == 0)
        {
            if (bounce == 0)
            {
                return 0;
            }
            radiance += throughput * environment(dir, 0);
            break;
        }
        // スキニングなどで TLAS の手前に別の面がある画素には、奥の壁を合成しない
        if (bounce == 0 && abs(hit.distance - depth) > max(0.01, depth * 0.01))
        {
            return 0;
        }
        float3 n = hit.normal;
        float3 pos = origin + dir * hit.distance;
        radiance += throughput * direct_light(hit, pos, -dir, rng);
        float3 f0 = lerp(0.04, hit.base, hit.metallic);
        float chance = clamp(max(f0.x, max(f0.y, f0.z)), 0.05, 0.95);
        if (hit.roughness < 0)
        {
            dir = scatter(n, rng);
            throughput *= hit.base;
        }
        else if (random_sample(rng) < chance)
        {
            float3 h = gloss(n, hit.roughness, rng);
            float voH = saturate(dot(-dir, h));
            float noV = max(dot(-dir, n), 0.001);
            dir = reflect(dir, h);
            float noL = dot(dir, n);
            if (noL <= 0 || voH <= 0)
            {
                break;
            }
            float k = hit.roughness * hit.roughness * 0.5;
            float g = noL / lerp(noL, 1, k) * noV / lerp(noV, 1, k);
            throughput *= (f0 + (1 - f0) * pow(1 - voH, 5)) * g * voH / (chance * noV * max(dot(n, h), 0.001));
        }
        else
        {
            dir = scatter(n, rng);
            throughput *= hit.base * (1 - hit.metallic) * (1 - f0) / (1 - chance);
        }
        origin = pos + n * 0.0005;
    }
    return float4(radiance, 1);
}

/// @brief 主光線で受け側の粗さを求め、反射先の材質と照明を再評価する
float4 trace_reflection(float3 dir, float depth, inout uint rng)
{
    float3 eye = g_inverseView[3].xyz;
    SurfaceHit receiver = query_surface(eye, dir, depth * 1.01, false);
    if (receiver.distance == 0 || abs(receiver.distance - depth) > max(0.01, depth * 0.01))
    {
        return 0;
    }
    float3 n = receiver.normal;
    float roughness = max(receiver.roughness, 0);
    float3 reflected = reflect(dir, gloss(n, roughness, rng));
    if (dot(reflected, n) <= 0)
    {
        return 0;
    }
    float3 origin = eye + receiver.distance * dir + n * 0.0005;
    SurfaceHit hit = query_surface(origin, reflected, 1e6, false);
    float facing = saturate(dot(-dir, n));
    float fresnel = 0.04 + 0.96 * pow(1 - facing, 5);
    float strength = (1 - roughness * 0.85) * lerp(fresnel, 1, receiver.metallic);
    if (hit.distance <= 0)
    {
        if (rayWorld[4].z < 0)
        {
            return 0;
        }
        return float4(environment(reflected, roughness) * strength, strength);
    }
    float3 pos = origin + reflected * hit.distance;
    float3 radiance = direct_light(hit, pos, -reflected, rng);
    radiance += hit.base * (1 - hit.metallic) * rayWorld[1].rgb;
    return float4(radiance * strength, strength);
}

/// @brief 深度不連続や別面の履歴・隣接画素を混ぜない
bool compatible(float4 a, float4 b)
{
    return abs(a.w - b.w) <= max(0.001, a.w * 0.02) && dot(a.xyz, b.xyz) > 0.95;
}

/// @brief 全画素が自身の過去値にだけ依存する。空間フィルタはこの Dispatch の完了後に実行する
[numthreads(8, 8, 1)]
void accumulate(uint3 a_id : SV_DispatchThreadID)
{
    uint2 size = uint2(round(1.0 / g_settings.xy));
    if (any(a_id.xy >= size))
    {
        return;
    }
    int2 pixel = int2(a_id.xy);
    uint index = a_id.y * size.x + a_id.x;
    RayHistory result = (RayHistory)0;
    float3 view = view_position(pixel);
    float3 direction = normalize(mul(view, (float3x3)g_inverseView));
    bool covered = g_depth.Load(int3(pixel, 0)) < 1;
    if (covered)
    {
        // 隣接画素を画面の内側に制限し、輪郭では奥行き差の小さい側を使う
        float3 right = view_position(min(pixel + int2(1, 0), int2(size) - 1)) - view;
        float3 left = view - view_position(max(pixel - int2(1, 0), 0));
        float3 down = view_position(min(pixel + int2(0, 1), int2(size) - 1)) - view;
        float3 up = view - view_position(max(pixel - int2(0, 1), 0));
        float3 n = cross(abs(down.z) < abs(up.z) ? down : up, abs(right.z) < abs(left.z) ? right : left);
        n = dot(n, n) > 1e-20 ? normalize(mul(n, (float3x3)g_inverseView)) : -direction;
        result.normalDepth = float4(n, -view.z);
        uint rng = (index + 1) * 747796405u + (g_historyInfo.x + 1) * 2891336453u;
        if (g_historyInfo.y != 0)
        {
            result.value = trace_path(direction, length(view), rng);
        }
        else if (g_historyInfo.w & 2)
        {
            result.value = trace_reflection(direction, length(view), rng);
        }
        if (g_historyInfo.x > 0)
        {
            RayHistory previous = g_history[index];
            if (compatible(result.normalDepth, previous.normalDepth))
            {
                result.value = lerp(previous.value, result.value, 1.0 / (1 + min(255u, g_historyInfo.x)));
            }
        }
    }
    if (g_historyInfo.w & 1)
    {
        float4 probe = show_probes(g_inverseView[3].xyz, direction, covered ? length(view) : 1e6);
        if (probe.a > 0)
        {
            result.value = probe;
            result.normalDepth = 0;
        }
    }
    g_history[index] = result;
}

/// @brief 3×3 の同じ面だけを使う。背景と輪郭の向こうは平均に含めない
float4 resolve_history(float4 a_position : SV_Position) : SV_Target
{
    int2 size = int2(round(1.0 / g_settings.xy));
    int2 pixel = int2(a_position.xy);
    RayHistory center = g_filter[pixel.y * size.x + pixel.x];
    if (g_historyInfo.z == 0 || center.normalDepth.w == 0)
    {
        return center.value;
    }
    float4 sum = center.value * 4;
    float weight = 4;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            int2 location = pixel + int2(x, y);
            if ((x != 0 || y != 0) && all(location >= 0) && all(location < size))
            {
                RayHistory neighbor = g_filter[location.y * size.x + location.x];
                if (compatible(center.normalDepth, neighbor.normalDepth))
                {
                    float factor = x == 0 || y == 0 ? 2 : 1;
                    sum += factor * neighbor.value;
                    weight += factor;
                }
            }
        }
    }
    return sum / weight;
}
