#include "ColorEncoding.hlsli"
#include "DeferredGBuffer.hlsli"

// 表示変換前の拡張 sRGB を読み、積分と露出は線形色で計算する
Texture2D<float4> sceneColor : register(t0);
Texture2D<float> sceneDepth : register(t1);
Texture2D<float4> sceneMotion : register(t3);
Texture2D<float4> bloomImage : register(t4);
Texture2D<float4> sceneBasis : register(t5);
Texture2D<float4> indirectShare : register(t6);
Texture2D<float4> bokehImage : register(t7);
cbuffer ExposureArea : register(b1)
{
    uint2 exposureSize;
};
StructuredBuffer<uint> exposureBins : register(t2);
RWStructuredBuffer<uint> measured : register(u0);
SamplerState clampSampler : register(s0);
groupshared uint histogram[64];

float3 decode_color(float3 value)
{
    value = max(0.0, value);
    return lerp(value / 12.92, pow((value + 0.055) / 1.055, 2.4), step(0.04045, value));
}

float luminance(float3 color)
{
    return dot(color, float3(0.2126, 0.7152, 0.0722));
}

// 64 x 64 の層化標本を一つの Group で集計し、暗点と極端な反射を上下 5% ずつ除外する
[numthreads(16, 16, 1)]
void measure_luminance(uint index : SV_GroupIndex)
{
    if (index < 64)
    {
        histogram[index] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint i = index; i < 4096; i += 256)
    {
        uint2 pixel = ((uint2(i % 64, i / 64) * 2 + 1) * exposureSize) / 128;
        float brightness = luminance(decode_color(sceneColor.Load(int3(pixel, 0)).rgb));
        uint bin = (uint)clamp((log2(max(brightness, 0.00024414)) + 12.0) * 4.0, 0.0, 63.0);
        InterlockedAdd(histogram[bin], 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (index < 64)
    {
        measured[index] = histogram[index];
    }
    if (index == 0)
    {
        float total = 0;
        int count = 0;
        for (uint j = 0; j < 64; ++j)
        {
            int end = count + (int)histogram[j];
            int accepted = max(0, min(end, 3891) - max(count, 205));
            total += accepted * ((j + 0.5) * 0.25 - 12.0);
            count = end;
        }
        measured[64] = asuint(clamp(0.18 * exp2(-total / 3686.0), 0.0625, 16.0));
    }
}

cbuffer PostFrame : register(b0)
{
    row_major float4x4 relativeFromClip;
    uint2 renderSize;
    uint2 outputSize;
    float2 jitterDeltaUv;
    float occlusionRadius, reflectionDistance;
    float3 eye;
    float seconds;
    float exposure, bloom, lensDirt, ao;
    float focus, aperture, motionBlur, sharpen;
    float distortion, aberration, grain, scanlines;
    float rain, reflections;
    uint flags, display;
    float vignette, radius;
    float historyWeight;
};

// 有効範囲の外にある前回の画素を、内部解像度変更後のフィルターに混ぜない
cbuffer BloomFrame : register(b2)
{
    uint2 inputSize;
    uint2 targetSize;
    uint bloomMode;
    float bloomThreshold;
    float spread;
};

float3 filtered_color(Texture2D<float4> a_image, float2 a_texel, uint2 a_extent)
{
    uint width, height;
    a_image.GetDimensions(width, height);
    const float2 limited = clamp(a_texel, 0.5, float2(a_extent) - 0.5);
    return a_image.SampleLevel(clampSampler, limited / float2(width, height), 0).rgb;
}

// HDR 原色は画素ごとに線形化する。縮小前に閾値を適用して小さな強い光を残す
float3 extract_light(uint2 a_pixel)
{
    const float3 color = min(decode_color(sceneColor.Load(int3(min(a_pixel, inputSize - 1), 0)).rgb), 65504.0);
    const float luma = luminance(color);
    const float knee = max(1e-5, 0.5 * bloomThreshold);
    const float soft = clamp(luma - bloomThreshold + knee, 0.0, 2.0 * knee);
    return color * saturate(max(luma - bloomThreshold, soft * soft / (4.0 * knee)) / max(1e-6, luma));
}

float4 ps_bloom(float4 a_position : SV_Position, float2 a_uv : TEXCOORD0) : SV_Target0
{
    if (bloomMode == 0)
    {
        const uint2 origin = uint2(a_position.xy) * 2;
        const float3 sum = extract_light(origin) + extract_light(origin + uint2(1, 0)) +
                           extract_light(origin + uint2(0, 1)) + extract_light(origin + uint2(1, 1));
        return float4(sum * 0.25, 1);
    }

    // 縮小時は 2 倍、復元時は半分の座標を使い、奇数幅でも左上の標本を固定する
    const bool up = bloomMode == 2;
    const float2 center = a_position.xy * (up ? 0.5 : 2.0);
    float3 blurred = 0;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            const float weight = (2 - abs(x)) * (2 - abs(y)) / 16.0;
            blurred += weight * filtered_color(sceneColor, center + float2(x, y), inputSize);
        }
    }
    if (up)
    {
        const float3 local = bloomImage.Load(int3(min(uint2(a_position.xy), targetSize - 1), 0)).rgb;
        blurred = lerp(local, blurred, spread);
    }
    return float4(blurred, 1);
}

float3 tex(float2 uv)
{
    // 最終有効画素の中心で止め、確保領域の未描画部分を補間に混ぜない
    float2 source = clamp(uv * renderSize, 0.5, float2(renderSize) - 0.5) / outputSize;
    return decode_color(sceneColor.SampleLevel(clampSampler, source, 0).rgb);
}

float depth_at(float2 uv, uint2 size)
{
    return sceneDepth.Load(int3(min((uint2)(saturate(uv) * size), size - 1), 0));
}

float3 reconstruct(float2 uv, float depth)
{
    float4 h = mul(float4(uv * float2(2, -2) + float2(-1, 1), depth, 1), relativeFromClip);
    return h.xyz / max(1e-7, h.w);
}

float noise(float3 p)
{
    uint3 v = asuint(int3(floor(p)));
    uint n = v.x * 17219333u + v.y * 31758383u + v.z * 51397819u;
    n = (n ^ (n >> 15)) * 2973926473u;
    return (n ^ (n >> 14)) * (1.0 / 4294967296.0);
}

float field(float3 p)
{
    float3 f = frac(p);
    f = f * f * (3 - 2 * f);
    float value = 0;
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        float3 c = float3(i & 1, (i >> 1) & 1, i >> 2);
        float3 w = lerp(1 - f, f, c);
        value += noise(floor(p) + c) * w.x * w.y * w.z;
    }
    return value;
}

float3 unit(float3 v)
{
    return v * rsqrt(max(dot(v, v), 1e-14));
}

// Depth と同じ入力画素の中心を逆射影する。拡大時に同じ深度から別の面を作らない
float2 pixel_center(float2 a_uv, uint2 a_size)
{
    return (min(uint2(saturate(a_uv) * a_size), a_size - 1) + 0.5) / a_size;
}

float view_depth(float a_depth)
{
    return rcp(max(1e-7, a_depth * relativeFromClip[2].w + relativeFromClip[3].w));
}

// 透視投影での 1 画素の実寸。解像度を変えても遮蔽半径・交差の厚みは実空間基準で扱う
float pixel_width(float a_depth)
{
    return max(1e-6, 2 * a_depth * length(relativeFromClip[1].xyz) / renderSize.y);
}

// 画素周辺の各方向で最も高い遮蔽だけを数える。同じ壁が複数回寄与するのを防ぐ
float occlusion(float2 a_uv, float3 a_world, float3 a_normal, float a_pixelWidth)
{
    const float extent = min(occlusionRadius / a_pixelWidth, 96.0);
    if (extent < 1.0 || !any(a_normal))
    {
        return 1;
    }
    float sum = 0;
    [loop]
    for (uint i = 0; i < 8; ++i)
    {
        const float angle = i * 0.7853981634;
        const float2 axis = float2(cos(angle), sin(angle)) / renderSize;
        float horizon = 0;
        [loop]
        for (uint stepIndex = 0; stepIndex < 5; ++stepIndex)
        {
            const float t = stepIndex * 0.25;
            const float2 coord = a_uv + axis * lerp(1.0, extent, t * t);
            if (any(coord < 0) || any(coord >= 1))
            {
                break;
            }
            const float d = depth_at(coord, renderSize);
            if (d >= 1)
            {
                continue;
            }
            const float3 offset = reconstruct(pixel_center(coord, renderSize), d) - a_world;
            const float squared = dot(offset, offset);
            const float weight = saturate(1.0 - squared / (occlusionRadius * occlusionRadius));
            const float height = dot(a_normal, offset) - 0.04 * a_pixelWidth;
            horizon = max(horizon, saturate(height * rsqrt(max(squared, 1e-12)) - 0.03) * weight);
        }
        sum += horizon;
    }
    return saturate(1 - sum / 8);
}

// 逆射影の 3 軸から現在の投影を復元する。太陽と反射の向きは前フレームに依存させない
bool project_direction(float3 v, out float2 uv)
{
    const float3 x = relativeFromClip[0].xyz;
    const float3 y = relativeFromClip[1].xyz;
    const float3 z = relativeFromClip[3].xyz;
    const float3 right = cross(y, z);
    const float3 up = cross(z, x);
    const float3 front = cross(x, y);
    const float depth = dot(v, front);
    uv = 0;
    if (abs(depth) < 1e-7 || depth * dot(front, z) <= 0)
    {
        return false;
    }
    uv = float2(dot(v, right), dot(v, up)) / depth * float2(0.5, -0.5) + 0.5;
    return all(uv == saturate(uv));
}

// 反射では最後に合成した半透明の奥行きを優先する。背景に当たった Ray は交差として扱わない
float reflection_depth(float2 a_uv)
{
    const float z = sceneBasis.Load(int3(min(uint2(a_uv * renderSize), renderSize - 1), 0)).z;
    const float d = depth_at(a_uv, renderSize);
    return z < 0 ? -z : (d < 1 ? view_depth(d) : 1e20);
}

// 前後関係の符号が変化した区間のみを細分化し、飛び越した輪郭を反射先と誤認しない
float4 screen_reflection(float3 a_world, float3 a_direction, float3 a_normal, float2 a_origin,
                         float a_roughness, float a_metallic, float a_pixelWidth)
{
    if (a_roughness >= 0.95 || dot(a_normal, -a_direction) <= 0)
    {
        return 0;
    }
    const float3 ray = reflect(a_direction, a_normal);
    const float3 start = a_world + a_normal * max(0.001, a_pixelWidth * 0.6);
    const float3 plane = cross(relativeFromClip[0].xyz, relativeFromClip[1].xyz);
    const float3 forward = unit(plane) * sign(dot(plane, relativeFromClip[3].xyz));
    float last = 0;
    float stride = min(max(0.002, a_pixelWidth), reflectionDistance / 12);
    bool inFront = false;
    [loop]
    for (int i = 0; i < 48 && last < reflectionDistance; ++i)
    {
        const float t = min(reflectionDistance, last + stride);
        const float3 p = start + ray * t;
        float2 uv;
        if (!project_direction(p, uv))
        {
            break;
        }
        const bool front = dot(p, forward) < reflection_depth(uv);
        if (inFront && !front && length((uv - a_origin) * renderSize) > 1.5)
        {
            float lo = last;
            float hi = t;
            [loop]
            for (int j = 0; j < 6; ++j)
            {
                const float mid = 0.5 * (lo + hi);
                const float3 pointOnRay = start + ray * mid;
                float2 coord;
                if (!project_direction(pointOnRay, coord))
                {
                    return 0;
                }
                if (dot(pointOnRay, forward) < reflection_depth(coord))
                {
                    lo = mid;
                }
                else
                {
                    hi = mid;
                    uv = coord;
                }
            }
            const float hitDepth = reflection_depth(uv);
            const float error = abs(dot(start + ray * hi, forward) - hitDepth);
            const float thickness = max(0.01, 1.5 * pixel_width(hitDepth)) + (hi - lo);
            const float4 target = sceneBasis.Load(int3(min(uint2(uv * renderSize), renderSize - 1), 0));
            if (error > thickness || target.w == 0 ||
                dot(decode_gbuffer_normal(target.xy * 2 - 1), ray) >= 0)
            {
                return 0;
            }
            const float2 edge = min(uv, 1 - uv);
            const float fade = smoothstep(0, 0.08, min(edge.x, edge.y)) *
                               (1 - smoothstep(0.7, 1.0, hi / reflectionDistance)) *
                               (1 - smoothstep(0.5, 1.0, error / thickness));
            const float f0 = lerp(0.04, 1.0, a_metallic);
            const float fresnel = f0 + (1 - f0) * pow(1 - saturate(dot(a_normal, -a_direction)), 5.0);
            const float2 blur = min(5.0, a_roughness * a_roughness * length((uv - a_origin) * renderSize) * 0.15)
                                / renderSize;
            float3 reflected = tex(uv);
            if (blur.x * renderSize.x > 0.5)
            {
                reflected = (reflected * 4 + tex(uv + blur) + tex(uv - blur) +
                             tex(uv + float2(blur.x, -blur.y)) + tex(uv + float2(-blur.x, blur.y))) / 8;
            }
            return float4(reflected, fresnel * fade * (1 - smoothstep(0.05, 0.95, a_roughness)));
        }
        inFront = front;
        last = t;
        stride *= 1.14;
    }
    return 0;
}

// ぼかし元と合成先で同じ錯乱円の半径を使う
float focus_radius(float a_distance)
{
    return aperture * saturate(abs(a_distance - focus) / max(0.01, a_distance));
}

// 近傍の合焦面をぼけた背景に混ぜない。透過面には本合成と同じ線形深度を使う
float4 focus_sample(int2 a_pixel)
{
    const int3 address = int3(a_pixel, 0);
    const float basisDepth = sceneBasis.Load(address).z;
    const float depth = basisDepth < 0 ? (rcp(-basisDepth) - relativeFromClip[3].w) / relativeFromClip[2].w
                                       : sceneDepth.Load(address);
    const float3 world = reconstruct((a_pixel + 0.5) / renderSize, depth);
    const float coverage = smoothstep(0.5, 1.5, focus_radius(length(world)));
    const float3 color = min(decode_color(sceneColor.Load(address).rgb), 65504.0);
    // 重みの最大値を 1 にして、強い発光でも加重平均が FP16 の範囲を超えないようにする
    const float weight = coverage * (1.0 + min(luminance(color), 8.0)) / 9.0;
    return float4(color * weight, weight);
}

// 縮小像の画素間隔は 4。区画境界をまたぐ発光面の重心が跳ばないよう、両隣まで線形に重みを配る
float4 ps_bokeh_prefilter(float4 a_position : SV_Position) : SV_Target0
{
    const int2 origin = int2(a_position.xy) * 4;
    float4 sum = 0;
    [loop]
    for (int y = -2; y < 6; ++y)
    {
        [loop]
        for (int x = -2; x < 6; ++x)
        {
            const int2 p = origin + int2(x, y);
            if (all(p >= 0) && all(p < int2(renderSize)))
            {
                const float2 w = 1.0 - abs(float2(x, y) - 1.5) * 0.25;
                sum += focus_sample(p) * (w.x * w.y);
            }
        }
    }
    // 各軸の重みの和は 4。画面外は RGB と重みの両方を 0 とし、合成時に正規化する
    return sum / 16.0;
}

// 中心を含む円盤内を連続して積分し、円周の画素は半径に合わせて滑らかに増減させる
float3 focus_blur(float2 a_uv, float a_coc, float3 a_original)
{
    const float2 center = a_uv * renderSize;
    const float coarse = smoothstep(4.0, 7.0, a_coc);
    float3 blurred = a_original;
    if (a_coc < 7.0)
    {
        float4 sum = 0;
        const int2 first = max(int2(floor(center - a_coc)), 0);
        const int2 last = min(int2(floor(center + a_coc)), int2(renderSize) - 1);
        [loop]
        for (int y = first.y; y <= last.y; ++y)
        {
            [loop]
            for (int x = first.x; x <= last.x; ++x)
            {
                const float edge = saturate(a_coc + 0.5 - length(float2(x, y) + 0.5 - center));
                if (edge > 0)
                {
                    sum += edge * focus_sample(int2(x, y));
                }
            }
        }
        blurred = sum.a > 0.00001 ? sum.rgb / sum.a : a_original;
    }
    // 半径 4 以下では縮小 Pass を省略する。元画像と縮小画像は重みを正規化してから補間する
    if (a_coc > 4.0)
    {
        float4 sum = 0;
        const int2 first = max(int2(floor((center - a_coc) * 0.25)), 0);
        // 右端・下端が 1 画素のとき、区画中心は通常の位置から最大 1.5 画素内側に寄る
        const int2 last = min(int2(floor((center + a_coc + 1.5) * 0.25)), int2((renderSize - 1) / 4));
        [loop]
        for (int y = first.y; y <= last.y; ++y)
        {
            [loop]
            for (int x = first.x; x <= last.x; ++x)
            {
                const float2 origin = float2(x, y) * 4.0;
                const float2 tileCenter = origin + 0.5 * min(4.0, float2(renderSize) - origin);
                const float edge = smoothstep(-2.0, 2.0, a_coc - length(tileCenter - center));
                sum += bokehImage.Load(int3(x, y, 0)) * edge;
            }
        }
        const float3 wide = sum.a > 0.00001 ? sum.rgb / sum.a : a_original;
        blurred = lerp(blurred, wide, coarse);
    }
    return lerp(a_original, blurred, smoothstep(0.5, 1.5, a_coc));
}

// RGB と正の View 奥行きを 2 個の uint に保持する。半精度範囲を超える面と背景は再利用しない
RWStructuredBuffer<uint2> history : register(u1);

// 輝度と色差の範囲を別に制限し、移動する境界で近傍にない色の混入を抑える
float3 to_ycocg(float3 a_color)
{
    return float3(dot(a_color, float3(0.25, 0.5, 0.25)),
                  (a_color.r - a_color.b) * 0.5, dot(a_color, float3(-0.25, 0.5, -0.25)));
}

float3 from_ycocg(float3 a_value)
{
    return float3(a_value.x + a_value.y - a_value.z, a_value.x + a_value.z, a_value.x - a_value.y - a_value.z);
}

float3 temporal_resolve(float3 color, uint2 pixel, float2 uv, float depth, float4 velocity, bool surface)
{
    // 履歴は出力画素の格子に蓄積する。近傍の色だけは入力の画素間隔で調べる
    const uint2 size = outputSize;
    uint area = size.x * size.y;
    uint writeOffset = (flags & 64) == 0 ? 0 : area;
    uint readOffset = area - writeOffset;
    float2 lastUv = uv - velocity.xy;
    if ((flags & 128) != 0 && surface && velocity.w > 0 && all(lastUv == saturate(lastUv)))
    {
        // 履歴の 4 点を個別に深度検査し、隣の物体や背景を足してから補間しない
        const float2 location = lastUv * size - 0.5;
        const int2 base = int2(floor(location));
        const float2 fraction = frac(location);
        const float tolerance = max(0.01, velocity.z * 0.015);
        float3 priorSum = 0;
        float valid = 0;
        [unroll]
        for (uint i = 0; i < 4; ++i)
        {
            const int2 tap = int2(i & 1, i >> 1);
            const int2 address = base + tap;
            if (all(address >= 0) && all(address < int2(size)))
            {
                const uint2 packed = history[readOffset + uint(address.x) + uint(address.y) * size.x];
                const float oldDepth = f16tof32(packed.y >> 16);
                const float2 blend = lerp(1 - fraction, fraction, float2(tap));
                const float weight = blend.x * blend.y *
                    (1 - smoothstep(0.5 * tolerance, tolerance, abs(velocity.z - oldDepth)));
                if (oldDepth > 0 && weight > 0)
                {
                    priorSum += f16tof32(uint3(packed.x, packed.x >> 16, packed.y) & 65535u) * weight;
                    valid += weight;
                }
            }
        }
        if (valid > 1e-5)
        {
            const float3 current = to_ycocg(color);
            float3 low = current;
            float3 high = current;
            float3 mean = 0;
            float3 squared = 0;
            [unroll]
            for (int y = -1; y <= 1; ++y)
            {
                [unroll]
                for (int x = -1; x <= 1; ++x)
                {
                    const float3 sampleColor = to_ycocg(tex(uv + float2(x, y) / renderSize));
                    low = min(low, sampleColor);
                    high = max(high, sampleColor);
                    mean += sampleColor / 9;
                    squared += sampleColor * sampleColor / 9;
                }
            }
            const float3 extent = 1.5 * sqrt(max(0, squared - mean * mean));
            const float3 prior = to_ycocg(priorSum / valid);
            const float3 clipped = clamp(prior, max(low, min(current, mean - extent)),
                                                min(high, max(current, mean + extent)));
            // ジッターだけの移動は静止画として蓄積する。動体・不連続な発光は現在色を優先する
            const float speed = length((velocity.xy - jitterDeltaUv) * size);
            const float change = abs(prior.x - current.x) / max(0.1, max(prior.x, current.x));
            const float weight = historyWeight * valid * saturate(1 - speed / 32) * (1 - 0.6 * saturate(change));
            color = lerp(color, max(0, from_ycocg(clipped)), weight);
        }
    }
    uint4 value = f32tof16(float4(clamp(color, 0.0, 65504.0), depth > 65504 ? 0 : max(0, depth)));
    history[writeOffset + pixel.x + pixel.y * size.x] = value.xz | (value.yw << 16);
    return color;
}

float4 ps_main(float4 position : SV_Position, float2 original : TEXCOORD0, out float outputDepth : SV_Depth) : SV_Target0
{
    const uint2 size = renderSize;
    outputDepth = 1.0;
    float2 pixel = 1.0 / float2(size);
    float2 centered = original * 2.0 - 1.0;
    float r2 = dot(centered, centered);
    float2 uv = original;
    if (display == 0)
    {
        uv += centered * (r2 * distortion * 0.25);
        if (rain > 0)
        {
            float2 tile = uv * float2(26, 16);
            tile.y -= seconds * 0.85;
            float2 drop = frac(tile) - 0.5;
            float seed = noise(float3(floor(tile), 13));
            uv += drop * float2(0.02, 0.03) * (1 - smoothstep(0, 0.09, dot(drop, drop))) * step(seed, rain);
        }
    }
    if (any(uv != saturate(uv)))
    {
        if ((flags & 32) != 0)
        {
            uint offset = (flags & 64) == 0 ? 0 : outputSize.x * outputSize.y;
            history[offset + uint(position.x) + uint(position.y) * outputSize.x] = 0;
        }
        return float4(0, 0, 0, 1);
    }
    float depth = depth_at(uv, size);
    outputDepth = depth;
    const float2 centerUv = pixel_center(uv, size);
    float3 world = reconstruct(centerUv, depth);
    float distanceToEye = length(world);
    float3 direction = unit(world);
    bool camera = (flags & 16) != 0;
    bool surface = camera && depth < 1.0;
    // 再投影にはジッター込みの差を使い、表示とブラーからはサンプル位置の変化を除く
    float4 velocity = sceneMotion.Load(int3(min(uint2(uv * size), size - 1), 0));
    float2 motion = surface && velocity.w > 0 ? velocity.xy - jitterDeltaUv : 0;
    float visibility = 1;
    float3 normal = 0;
    const int3 address = int3(uint2(centerUv * size), 0);
    const float4 basis = camera ? sceneBasis.Load(address) : 0;
    float4 share = 0;
    const bool translucent = basis.z < 0;
    if (translucent)
    {
        // 透過物に背後の不透明面の速度を適用しない
        velocity = 0;
        motion = 0;
    }
    if ((surface || translucent) && (display == 11 || ao > 0 || reflections > 0))
    {
        share = indirectShare.Load(address);
        normal = basis.w > 0 ? decode_gbuffer_normal(basis.xy * 2 - 1) : 0;
        if (!translucent && (display == 11 || ao > 0))
        {
            visibility = occlusion(centerUv, world, normal, pixel_width(view_depth(depth)));
        }
    }
    if (display == 3)
    {
        return float4((surface ? rcp(1 + 0.05 * distanceToEye) : 0).xxx, 1);
    }
    if (display == 11)
    {
        return float4(visibility.xxx, 1);
    }
    if (display == 12)
    {
        return float4(saturate(0.5 + motion * 8.0), 0.5, 1);
    }
    if (display != 0)
    {
        return sceneColor.Load(int3(position.xy, 0));
    }
    float3 color = tex(uv);
    if ((flags & 32) != 0)
    {
        color = temporal_resolve(color, uint2(position.xy), uv, surface && !translucent ? view_depth(depth) : 0,
                                 velocity, surface && !translucent);
    }
    if (aberration > 0)
    {
        color.r = tex(uv + centered * aberration).r;
        color.b = tex(uv - centered * aberration).b;
    }
    if ((flags & 4) != 0 || sharpen > 0)
    {
        float3 xPair = tex(uv - float2(pixel.x, 0)) + tex(uv + float2(pixel.x, 0));
        float3 yPair = tex(uv - float2(0, pixel.y)) + tex(uv + float2(0, pixel.y));
        float3 average = (xPair + yPair) * 0.25;
        float contrast = abs(luminance(color) - luminance(average));
        float3 detail = color - average;
        if ((flags & 4) != 0)
        {
            color = lerp(color, average, 0.45 * smoothstep(0.025, 0.18, contrast));
        }
        color = max(color + sharpen * detail, 0.0);
    }
    if (surface || translucent)
    {
        if (translucent)
        {
            // 透明な投影元の位置を画面上の視線と線形深度から復元する
            const float z = (rcp(-basis.z) - relativeFromClip[3].w) / relativeFromClip[2].w;
            world = reconstruct(centerUv, z);
            distanceToEye = length(world);
            direction = unit(world);
        }
        float coc = focus_radius(distanceToEye);
        if (coc > 0.5)
        {
            color = focus_blur(uv, coc, color);
        }
        if (motionBlur > 0 && length(motion * outputSize) > 0.5)
        {
            float2 span = clamp(motion * motionBlur, -0.08, 0.08);
            for (int i = 1; i < 8; ++i)
            {
                color += tex(uv - span * (i / 7.0));
            }
            color *= 0.125;
        }
        // 合成済みの RGB に含まれる間接光だけを遮蔽し、直接光と自己発光を保つ
        if (!translucent)
        {
            color *= 1 - share.rgb * ((1 - visibility) * ao);
        }
        if (reflections > 0 && any(normal != 0))
        {
            const float roughness = translucent ? share.x : basis.z;
            const float metallic = translucent ? share.y : share.w;
            const float opacity = translucent ? share.z : 1;
            float4 hit = screen_reflection(world, direction, normal, centerUv, roughness, metallic,
                                           pixel_width(translucent ? -basis.z : view_depth(depth)));
            color = lerp(color, hit.rgb, hit.a * reflections * opacity);
        }
    }
    if (bloom > 0)
    {
        const float3 glow = filtered_color(bloomImage, uv * size * 0.5, (size + 1) / 2);
        float dirt = 0;
        if (lensDirt > 0)
        {
            // レンズ上の模様は出力面に固定する。暗部や光のない場所には加算しない
            const float2 p = centered * float2(float(outputSize.x) / outputSize.y, 1);
            const float smudge = field(float3(p * 6, 19)) * 0.7 + field(float3(p * 36, 31)) * 0.3;
            dirt = smoothstep(0.38, 0.78, smudge) * lensDirt;
        }
        color += glow * (bloom * (1 + dirt));
    }
    color *= exposure;
    if ((flags & 2) != 0)
    {
        color *= asfloat(exposureBins[64]);
    }
    if ((flags & 1) != 0)
    {
        color = color / (1.0 + color);
    }
    color = encode_srgb(color);
    color *= 1 - scanlines * 0.5 * (1 - cos(position.y * 3.14159265 - 1.57079633));
    if (grain > 0)
    {
        color += (noise(float3(position.xy, seconds * 60.0)) - 0.5) * grain;
    }
    color *= 1 - vignette * smoothstep(radius, 2.0, r2);
    return float4(saturate(color), 1.0);
}
