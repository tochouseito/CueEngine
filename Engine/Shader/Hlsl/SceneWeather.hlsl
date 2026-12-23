#include "ColorEncoding.hlsli"
#include "DeferredGBuffer.hlsli"
#include "WeatherLayout.hlsli"

// WeatherData の 16 バイト単位の配置。ライト数によらず Root の大きさを固定する
StructuredBuffer<float4> weather : register(t0);
StructuredBuffer<float4> atmosphere : register(t1);
StructuredBuffer<float4> waves : register(t2);
Texture2D<float4> scene : register(t3);
Texture2D<float> sceneDepth : register(t4);
Texture2D<float4> sceneBasis : register(t5);
Texture2D<float> roofMap : register(t6);
RWStructuredBuffer<float4> result : register(u0);
RWStructuredBuffer<float4> history : register(u1);

static const float k_pi = 3.14159265359;
// 履歴の2面と霧の開始位置は最大サイズで固定し、品質変更時は CPU が履歴を無効にする
static const uint k_skyCount = 6 * CUE_WEATHER_SKY_SIDE * CUE_WEATHER_SKY_SIDE;
static const uint k_historySize = k_skyCount + CUE_WEATHER_FOG_WIDTH * CUE_WEATHER_FOG_HEIGHT * CUE_WEATHER_FOG_DEPTH;
#define eyeTime weather[16]
#define extent weather[17]
#define sun weather[18]
#define sky weather[19]
#define cloud weather[20]
#define wind weather[21]
#define rainTile weather[22]
#define sea weather[23]
#define fog weather[24]
#define fogColor weather[25]
#define fogRange weather[26]
#define effects weather[27]
#define previousEye weather[28]
#define temporal weather[29]
#define localFog weather[30]

uint sky_side()
{
    return CUE_WEATHER_GRID(CUE_WEATHER_SKY_SIDE, extent.z);
}

uint2 fog_extent()
{
    return uint2(CUE_WEATHER_GRID(CUE_WEATHER_FOG_WIDTH, extent.z), CUE_WEATHER_GRID(CUE_WEATHER_FOG_HEIGHT, extent.z));
}

uint fog_slices()
{
    return CUE_WEATHER_GRID(CUE_WEATHER_FOG_DEPTH, extent.z);
}

float4 project(float4 v, uint start)
{
    return v.x * weather[start] + v.y * weather[start + 1] + v.z * weather[start + 2] + v.w * weather[start + 3];
}

float3 relative_position(float2 uv, float depth)
{
    float4 pos = project(float4(uv * float2(2, -2) + float2(-1, 1), depth, 1), 0);
    return pos.xyz / max(pos.w, 1e-7);
}

float3 linear_color(float3 value)
{
    value = max(0, value);
    return lerp(value / 12.92, pow((value + 0.055) / 1.055, 2.4), step(0.04045, value));
}

float random_value(uint n)
{
    n ^= n >> 16;
    n *= 2246822519u;
    n ^= n >> 13;
    n *= 3266489917u;
    return (n ^ (n >> 16)) * (1.0 / 4294967296.0);
}

float lattice(int3 p)
{
    return random_value(asuint(p.x) * 1217u + asuint(p.y) * 60251u + asuint(p.z) * 116743u);
}

float noise3(float3 p)
{
    float3 a = frac(p);
    a = a * a * (3 - 2 * a);
    float value = 0;
    [loop]
    for (uint i = 0; i < 8; ++i)
    {
        int3 corner = int3(i & 1, (i >> 1) & 1, i >> 2);
        float3 weight = lerp(1 - a, a, float3(corner));
        value += lattice(int3(floor(p)) + corner) * weight.x * weight.y * weight.z;
    }
    return value;
}

// 空の各面はワールド軸に固定する。カメラの向きを変えても星と雲は同じ方向に残る
float3 face_direction(uint face, float2 uv)
{
    const float2 q = 2 * uv - 1;
    float3 d;
    if (face < 2)
    {
        d = face == 0 ? float3(1, -q.y, -q.x) : float3(-1, -q.y, q.x);
    }
    else if (face < 4)
    {
        d = face == 2 ? float3(q.x, 1, q.y) : float3(q.x, -1, -q.y);
    }
    else
    {
        d = face == 4 ? float3(q.x, -q.y, 1) : float3(-q.x, -q.y, -1);
    }
    return normalize(d);
}

float2 face_uv(float3 d, out uint face)
{
    float3 a = abs(d);
    float2 q;
    if (a.x >= a.y && a.x >= a.z)
    {
        face = d.x >= 0 ? 0 : 1;
        q = float2(d.x >= 0 ? -d.z : d.z, -d.y) / max(1e-6, a.x);
    }
    else if (a.y >= a.z)
    {
        face = d.y >= 0 ? 2 : 3;
        q = float2(d.x, d.y >= 0 ? d.z : -d.z) / a.y;
    }
    else
    {
        face = d.z >= 0 ? 4 : 5;
        q = float2(d.z >= 0 ? d.x : -d.x, -d.y) / a.z;
    }
    return saturate(0.5 + 0.5 * q);
}

uint face_index(float3 ray)
{
    const uint side = sky_side();
    uint face;
    uint2 xy = min(uint2(face_uv(ray, face) * side), side - 1);
    return face * side * side + xy.y * side + xy.x;
}

float4 sky_sample(float3 ray)
{
    const uint side = sky_side();
    uint face;
    float2 p = face_uv(ray, face) * side - 0.5;
    const float2 t = frac(p);
    float4 value = 0;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        float2 offset = float2(i & 1, i >> 1);
        float2 w = lerp(1 - t, t, offset);
        // 補間点が隣の面に出たときは方向から面番号を再計算する
        float2 xy = floor(p) + offset;
        uint index = face_index(face_direction(face, (xy + 0.5) / side));
        value += atmosphere[index] * w.x * w.y;
    }
    return value;
}

// 波長別の分子散乱と濁度に応じた前方散乱を単一散乱で近似する
float phase(float cosine, float g)
{
    float base = max(0.001, 1 + g * g - 2 * g * cosine);
    return (1 - g * g) / (base * sqrt(base));
}

float3 clear_sky(float3 ray)
{
    const float3 rayleigh = float3(0.0058, 0.0135, 0.0331);
    const float mie = sky.y * 0.002;
    const float3 extinction = rayleigh + mie;
    float distanceKm = 8.0 / sqrt(0.008 + pow(max(0.0, ray.y), 2.0));
    float opticalSun = 8.0 / sqrt(0.01 + pow(max(0.0, sun.y), 2.0));
    float3 transmission = exp(-extinction * distanceKm);
    float3 irradiance = exp(-extinction * opticalSun) * smoothstep(-0.14, 0.08, sun.y) * sun.w;
    float mu = dot(ray, sun.xyz);
    float3 scatter = (rayleigh * 0.75 * (1 + mu * mu) + mie * phase(mu, 0.76)) / extinction;
    float3 day = (1 - transmission) * scatter * irradiance * 1.7;
    float3 night = float3(0.003, 0.008, 0.023) * (1 + sky.x * phase(-mu, 0.45));
    float3 ground = sky.z * (0.01 + max(0, sun.y) * sun.w) * float3(0.62, 0.58, 0.52);
    return lerp(ground, night + day, smoothstep(-0.15, 0.01, ray.y));
}

float cloud_density(float3 p)
{
    float level = saturate((p.y - cloud.x) / cloud.y);
    p.xz -= wind.xy * eyeTime.w;
    float3 coord = p / max(2.0, cloud.y * 1.7);
    float shape = noise3(coord);
    float detail = noise3(coord * 4.1 + 7.6);
    return saturate(3 * (shape * 0.75 + detail * 0.25 + cloud.z - 1.05)) * 4 * level * (1 - level);
}

float4 cloudy_sky(float3 ray, out uint previous)
{
    float3 background = clear_sky(ray);
    previous = face_index(ray);
    if (cloud.z <= 0 || abs(ray.y) < 0.002)
    {
        return float4(background, 1);
    }
    float2 t = (float2(cloud.x, cloud.x + cloud.y) - eyeTime.y) / ray.y;
    float start = max(0, min(t.x, t.y));
    float finish = min(max(t.x, t.y), cloud.y * 96);
    if (start >= finish)
    {
        return float4(background, 1);
    }
    // 風による移流と視点の平行移動を相殺した方向で前回の雲を探す
    float3 oldRay = eyeTime.xyz + ray * (0.5 * (start + finish)) - previousEye.xyz;
    oldRay.xz -= wind.xy * temporal.z;
    previous = face_index(oldRay);
    float3 light = sun.y >= 0 ? sun.xyz : -sun.xyz;
    float energy = sun.y >= 0 ? sun.w : sky.x;
    float forward = phase(dot(ray, light), 0.55);
    int steps = 8u << uint(extent.z);
    float stride = (finish - start) / steps;
    float3 color = 0;
    float transmittance = 1;
    [loop]
    for (int i = 0; i < steps && transmittance > 0.01; ++i)
    {
        float3 p = eyeTime.xyz + ray * (start + (i + 0.5) * stride);
        float density = cloud_density(p);
        if (density > 0.001)
        {
            float shade = exp(-2.5 * cloud_density(p + light * cloud.y * 0.2));
            float alpha = 1 - exp(-density * stride * 4.0 / cloud.y);
            color += transmittance * alpha * (background * 0.4 + energy * (0.16 + 0.32 * forward * shade));
            transmittance *= 1 - alpha;
        }
    }
    return float4(color + transmittance * background, transmittance);
}

float3 sky_color(float3 ray, float4 base)
{
    float alignment = dot(ray, sun.xyz);
    float star = lattice(int3(floor(ray * 400)));
    float stars = smoothstep(cloud.w, max(cloud.w + 0.00001, 1.0), star) * sky.w *
                  saturate(ray.y * 5) * (1 - smoothstep(-0.14, 0, sun.y));
    float width = max(0.00004, 0.55 / (extent.y * extent.y));
    float solar = smoothstep(1 - width * 2, 1 - width * 0.4, alignment) * sun.w * 12;
    float lunar = smoothstep(1 - width * 2, 1 - width * 0.4, -alignment) * sky.x * 8;
    return base.rgb + base.a * (stars + (solar * float3(1, 0.9, 0.75) + lunar * float3(0.65, 0.78, 1)) *
                                smoothstep(-0.02, 0.01, ray.y));
}

// 距離と高さから散乱係数を求め、点・スポット・平行光の寄与を加算する
float4 medium(float3 pos, float3 ray, bool lighting)
{
    float density = fog.x * exp(-max(0, pos.y - fog.z) * fog.y);
    // 高さ霧に球内の媒質だけを加算する。境界では密度を滑らかにゼロにする
    float r = distance(pos, localFog.xyz) / localFog.w;
    density += temporal.w * (1 - smoothstep(0.65, 1.0, r));
    float3 color = fogColor.rgb;
    if (lighting && density > 1e-6)
    {
        [loop]
        for (uint i = 0; i < uint(extent.w); ++i)
        {
            float4 source = weather[31 + 3 * i];
            float4 energy = weather[32 + 3 * i];
            float4 cone = weather[33 + 3 * i];
            float3 direction = source.xyz;
            float attenuation = energy.w;
            if (source.w > 0)
            {
                float3 delta = source.xyz - pos;
                float dist = length(delta);
                direction = delta / max(dist, 1e-5);
                attenuation = pow(saturate(1 - dist / source.w), 2);
                if (cone.w > -1)
                {
                    attenuation *= saturate((dot(-direction, cone.xyz) - cone.w) / max(0.0001, energy.w - cone.w));
                }
            }
            color += energy.rgb * (0.25 * fogColor.w * attenuation * phase(dot(ray, direction), 0.42));
        }
    }
    return float4(color, density);
}

// RGB は累積散乱光、A は残りの透過率
float4 integrate(float4 old, float4 value, float lengthMeters)
{
    float opacity = 1 - exp(-value.a * lengthMeters);
    return float4(old.rgb + value.rgb * (opacity * old.a), old.a * (1 - opacity));
}

uint froxel_address(uint2 xy, uint z)
{
    const uint2 grid = fog_extent();
    return k_skyCount + xy.x + xy.y * grid.x + z * (grid.x * grid.y);
}

float4 accumulate(uint index, uint last, float4 value, float weight)
{
    uint writeBase = uint(temporal.x) * k_historySize;
    if (temporal.y > 0 && weight > 0)
    {
        float4 prior = history[k_historySize - writeBase + last];
        float difference = abs(value.a - prior.a) + length(prior.rgb - value.rgb);
        value = lerp(value, prior, weight / (1 + 5 * difference));
    }
    history[writeBase + index] = value;
    return value;
}

[numthreads(CUE_WEATHER_GROUP_SIDE, CUE_WEATHER_GROUP_SIDE, 1)]
void cs_atmosphere(uint3 id : SV_DispatchThreadID)
{
    if (id.z < 6)
    {
        const uint side = sky_side();
        if (any(id.xy >= side))
        {
            return;
        }
        if (fogRange.w > 0 || effects.z > 0 || any(effects.xy > 0) || wind.z > 0)
        {
            uint index = id.x + id.y * side + id.z * side * side;
            float3 ray = face_direction(id.z, (id.xy + 0.5) / side);
            uint previous;
            float4 value = cloudy_sky(ray, previous);
            result[index] = accumulate(index, previous, value, cloud.z > 0 ? 0.72 : 0);
        }
        return;
    }
    const uint2 grid = fog_extent();
    const uint slices = fog_slices();
    if (any(id.xy >= grid) || fogRange.z != 2 || (fog.x == 0 && temporal.w == 0))
    {
        return;
    }
    float3 dir = normalize(relative_position((id.xy + 0.5) / float2(grid), 0.5));
    float4 sum = float4(0, 0, 0, 1);
    float stepSize = (fogRange.y - fogRange.x) / slices;
    [loop]
    for (uint z = 0; z < slices; ++z)
    {
        float3 pos = eyeTime.xyz + dir * (fogRange.x + stepSize * (z + 0.5));
        float4 sampleValue = medium(pos, dir, true);
        uint index = froxel_address(id.xy, z);
        float4 oldClip = project(float4(pos, 1), 8);
        float2 oldUv = oldClip.xy / max(oldClip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
        float depth = (distance(previousEye.xyz, pos) - fogRange.x) / stepSize;
        bool valid = oldClip.w > 0 && all(oldUv >= 0) && all(oldUv < 1) && depth >= 0 && depth < slices;
        uint previous = valid ? froxel_address(min(uint2(oldUv * float2(grid)), grid - 1), uint(depth)) : index;
        sampleValue = accumulate(index, previous, sampleValue, valid ? 0.65 : 0);
        sum = integrate(sum, sampleValue, stepSize);
        result[index] = sum;
    }
}

float4 sample_fog(float3 dir, float dist)
{
    float start = fogRange.x;
    float end = min(dist, fogRange.y);
    // 局所霧だけなら交差区間に積分を限定し、遠い背景でも小さな霧を飛ばさない
    if (temporal.w > 0 && fog.x == 0)
    {
        float3 delta = localFog.xyz - eyeTime.xyz;
        float t = dot(dir, delta);
        float h = sqrt(max(0, localFog.w * localFog.w - dot(delta - t * dir, delta - t * dir)));
        start = max(start, t - h);
        end = min(end, t + h);
    }
    float len = end - start;
    float4 value = float4(0, 0, 0, 1);
    if (len <= 0 || (fog.x <= 0 && temporal.w == 0))
    {
        return value;
    }
    int steps = fogRange.z == 0 && temporal.w == 0 ? 1 : (8u << uint(extent.z));
    float dt = len / steps;
    [loop]
    for (int i = 0; i < steps; ++i)
    {
        float3 pos = eyeTime.xyz + dir * (start + dt * (i + 0.5));
        value = integrate(value, medium(pos, dir, fogRange.z > 0), dt);
    }
    return value;
}

float4 volume_fog(float2 uv, float dist)
{
    const uint2 grid = fog_extent();
    const uint slices = fog_slices();
    float slice = slices * saturate((dist - fogRange.x) / (fogRange.y - fogRange.x));
    uint upper = min(uint(slice), slices - 1);
    float2 p = clamp(uv * float2(grid) - 0.5, 0, float2(grid - 1));
    float4 sum = 0;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        float2 offset = float2(i & 1, i >> 1);
        float2 w = lerp(1 - frac(p), frac(p), offset);
        uint2 xy = min(uint2(p) + uint2(offset), grid - 1);
        float4 a = upper == 0 ? float4(0, 0, 0, 1) : atmosphere[froxel_address(xy, upper - 1)];
        float4 b = atmosphere[froxel_address(xy, upper)];
        sum += lerp(a, b, slice - upper) * w.x * w.y;
    }
    return sum;
}

// 風が作る波を 64 m 周期の周波数領域で合成し、負周波数との共役対で実数の変位に戻す
float2 complex_mul(float2 a, float2 b)
{
    return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

float2 initial_wave(int2 k)
{
    float2 frequency = float2(k) * (2 * k_pi / 64);
    float k2 = dot(frequency, frequency);
    float speed2 = dot(wind.xy, wind.xy);
    if (k2 < 1e-6 || speed2 < 0.0001 || any(abs(k) == 32))
    {
        return 0;
    }
    float lengthScale = speed2 / 9.81;
    float projection = dot(frequency, wind.xy) * rsqrt(k2 * speed2);
    float energy = exp(-1 / (k2 * lengthScale * lengthScale) - k2 * 0.035) *
                   (0.04 + projection * projection) / (k2 * k2);
    energy *= projection < 0 ? 0.08 : 1;
    uint seed = uint(k.y + 32) * 64 + uint(k.x + 32);
    float angle = random_value(seed + 6000) * (2 * k_pi);
    float amplitude = sqrt(-log(max(random_value(seed + 1), 1e-6)) * energy);
    return float2(cos(angle), sin(angle)) * amplitude;
}

groupshared float2 sharedWave[CUE_WEATHER_WAVE_SIDE];

// 全レーンの読み取り完了後に上書きする。同期前に一部のスレッドだけ終了してはならない
void inverse_fft(uint lane, float2 value)
{
    sharedWave[reversebits(lane) >> 26] = value;
    GroupMemoryBarrierWithGroupSync();
    [unroll]
    for (uint n = 2; n <= 64; n <<= 1)
    {
        uint first = lane & ~(n >> 1);
        float angle = 2 * k_pi * (lane % n) / n;
        float2 a = sharedWave[first];
        float2 b = complex_mul(sharedWave[first + (n >> 1)], float2(cos(angle), sin(angle)));
        GroupMemoryBarrierWithGroupSync();
        sharedWave[lane] = a + b;
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(CUE_WEATHER_WAVE_SIDE, 1, 1)]
void cs_rows(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    int2 k = int2(lane, group.x);
    k -= int2(k.x >= 32 ? 64 : 0, k.y >= 32 ? 64 : 0);
    float angle = -sqrt(9.81 * length(float2(k)) * (2 * k_pi / 64)) * eyeTime.w;
    float2 a = complex_mul(initial_wave(k), float2(cos(angle), sin(angle)));
    float2 b = complex_mul(initial_wave(-k), float2(cos(angle), sin(angle)));
    inverse_fft(lane, a + b * float2(1, -1));
    result[group.x * 64 + lane] = float4(sharedWave[lane] / 64, 0, 0);
}

[numthreads(CUE_WEATHER_WAVE_SIDE, 1, 1)]
void cs_columns(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    inverse_fft(lane, waves[lane * 64 + group.x].xy);
    float amplitude = 0.85 * sea.y / (1 + 0.04 * dot(wind.xy, wind.xy));
    result[lane * 64 + group.x] = float4(amplitude * sharedWave[lane].x, 0, 0, 0);
}

float wave_at(int2 xy)
{
    uint2 ij = uint2(xy & 63);
    return waves[ij.y * 64 + ij.x].x;
}

float water_height(float2 xz)
{
    int2 p = int2(floor(xz));
    float2 t = frac(xz);
    return lerp(lerp(wave_at(p), wave_at(p + int2(1, 0)), t.x),
                lerp(wave_at(p + int2(0, 1)), wave_at(p + 1), t.x), t.y);
}

struct OceanOutput
{
    float4 color : SV_Target0;
    float4 motion : SV_Target1;
    float4 basis : SV_Target2;
    float4 share : SV_Target3;
    float depth : SV_Depth;
};

// 投影面との交点を波高で補正する。実深度を書き込み、手前のメッシュを覆わない
OceanOutput ps_ocean(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    float3 ray = normalize(relative_position(uv, 0.5));
    float dist = (sea.x - eyeTime.y) / min(ray.y, -0.0001);
    // 64 m に 64 点の波高場。1 画素が複数セルを覆う遠方では変位と白波を平面に収束させる
    float2 footprint = fwidth(ray.xz * dist);
    float detail = 1 - smoothstep(1, 4, max(footprint.x, footprint.y));
    clip(-ray.y - 0.0001);
    clip(eyeTime.y - sea.x);
    [branch]
    if (detail > 0)
    {
        [unroll]
        for (int i = 0; i < 3; ++i)
        {
            float h = water_height(eyeTime.xz + ray.xz * dist) * detail;
            dist = (sea.x + h - eyeTime.y) / min(ray.y, -0.0001);
        }
    }
    clip(dist);
    float3 relative = ray * dist;
    float4 projected = project(float4(relative, 1), 4);
    float depth = projected.z / max(projected.w, 1e-6);
    clip(min(depth, 1 - depth));
    float2 p = eyeTime.xz + relative.xz;
    float3 normal = float3(0, 1, 0);
    float foam = 0;
    [branch]
    if (detail > 0)
    {
        float left = water_height(p - float2(0.5, 0));
        float right = water_height(p + float2(0.5, 0));
        float back = water_height(p - float2(0, 0.5));
        float front = water_height(p + float2(0, 0.5));
        normal = normalize(float3((left - right) * detail, 1, (back - front) * detail));
        float curvature = 4 * water_height(p) - left - right - back - front;
        foam = smoothstep(0.025, 0.15, curvature) * sea.z * detail;
    }
    float3 reflection = reflect(ray, normal);
    float3 reflected = sky_color(reflection, sky_sample(reflection));
    float fresnel = 0.02 + 0.98 * pow(1 - saturate(dot(-ray, normal)), 5);
    float3 color = lerp(float3(0.008, 0.086, 0.103) * (0.1 + sun.w * saturate(sun.y)), reflected, fresnel);
    OceanOutput output;
    output.color = float4(encode_srgb(lerp(color, float3(0.7, 0.83, 0.88), foam)), 1);
    output.motion = 0;
    output.basis = float4(encode_gbuffer_normal(normal) * 0.5 + 0.5, 0.12, 1);
    output.share = 0;
    output.depth = depth;
    return output;
}

// 雨の落下方向へ投影した最初の遮蔽物より奥なら水滴を消す
float exposed(float3 pos)
{
    if (rainTile.z == 0)
    {
        return 1;
    }
    float3 projected = project(float4(pos, 1), 12).xyz;
    float2 uv = projected.xy * float2(0.5, -0.5) + 0.5;
    if (any(uv < 0) || any(uv >= 1))
    {
        return 0;
    }
    int2 pixel = int2(rainTile.xy + floor(uv * rainTile.z));
    float roof = roofMap.Load(int3(pixel, 0));
    return roof >= 1.0 || projected.z <= roof + 0.00015 ? 1 : 0;
}

float3 damp_surface(float3 color, float3 pos, float3 normal, float3 ray, float roughness)
{
    float hit = wind.z * saturate(dot(normal, normalize(float3(-wind.x, wind.w, -wind.y))));
    hit *= exposed(pos) * (1 - smoothstep(30, 40, distance(pos, eyeTime.xyz)));
    if (hit <= 0)
    {
        return color;
    }
    // 薄い水膜が粗さを下げるほど、鏡面方向に反射を集中させる
    float wetRoughness = lerp(saturate(roughness), 0.045, hit * sea.w);
    float3 reflection = reflect(ray, normal);
    float3 reflected = lerp(sky_sample(reflection).rgb, sky_sample(normal).rgb, wetRoughness * wetRoughness);
    float fresnel = 0.1 + 0.9 * pow(1 - saturate(dot(normal, -ray)), 4);
    color = lerp(color, lerp(color * 0.58, reflected, fresnel), hit * sea.w);
    // ワールド上の濡れた面に、落下周期をずらした小さな輪を発生させる
    float2 cell = pos.xz * 3;
    float seed = lattice(int3(floor(cell), 0));
    float age = frac(eyeTime.w * 2.5 + seed);
    float radius = length(frac(cell) - 0.5);
    float ring = 1 - smoothstep(0.015, 0.08, abs(radius - age * 0.45));
    float splash = ring * (1 - age) * rainTile.w * hit * saturate(normal.y);
    return color + splash * float3(0.55, 0.68, 0.75);
}

// 影のある画素と雲の透過率を使い、天体が見える領域だけで光芒を作る
float3 light_shafts(float2 uv, float3 ray)
{
    float3 source = sun.y >= 0 ? sun.xyz : -sun.xyz;
    float4 clipPos = project(float4(source, 0), 4);
    float2 target = clipPos.xy / max(clipPos.w, 1e-6) * float2(0.5, -0.5) + 0.5;
    if (clipPos.w <= 0 || any(target < 0) || any(target >= 1))
    {
        return 0;
    }
    // 太陽中心の一点で全光量を切り替えず、遮蔽境界と画面端で連続的に減衰させる
    float2 edge = min(target, 1 - target);
    float visible = 0;
    [unroll]
    for (int y = -2; y <= 2; ++y)
    {
        [unroll]
        for (int x = -2; x <= 2; ++x)
        {
            float2 offset = float2(x, y) * max(1.0, extent.y * 0.003);
            float2 samplePos = target * extent.xy + offset - 0.5;
            int2 p = int2(floor(samplePos));
            float2 f = frac(samplePos);
            float a = step(1, sceneDepth.Load(int3(p, 0)));
            float b = step(1, sceneDepth.Load(int3(p + int2(1, 0), 0)));
            float c = step(1, sceneDepth.Load(int3(p + int2(0, 1), 0)));
            float d = step(1, sceneDepth.Load(int3(p + 1, 0)));
            visible += lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
        }
    }
    visible *= smoothstep(0, 0.08, min(edge.x, edge.y)) / 25.0;
    float transmission = sky_sample(source).a * visible * (sun.y >= 0 ? sun.w : sky.x);
    float shafts = 0;
    [loop]
    for (int i = 1; i <= 16; ++i)
    {
        float2 sampleUv = lerp(uv, target, i / 16.0);
        shafts += step(1, sceneDepth.Load(int3(uint2(sampleUv * extent.xy), 0))) / 16.0;
    }
    float mu = saturate(dot(ray, source));
    float ring = exp(-abs(distance(uv, 1 - target) - 0.08) * 90);
    return transmission * (effects.x * (pow(mu, 60) + 0.1 * ring) +
                           float3(1, 0.81, 0.52) * effects.y * shafts * pow(mu, 6));
}

float4 ps_weather(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int3 address = int3(position.xy, 0);
    float depth = sceneDepth.Load(address);
    float3 relative = relative_position(uv, depth);
    float3 ray = normalize(relative);
    float dist = depth < 1 ? length(relative) : effects.w;
    float3 color = linear_color(scene.Load(address).rgb);
    if (depth >= 1 && fogRange.w > 0)
    {
        color = sky_color(ray, sky_sample(ray));
    }
    if (wind.z > 0 && depth < 1)
    {
        float4 basis = sceneBasis.Load(address);
        if (basis.w > 0)
        {
            color = damp_surface(color, relative + eyeTime.xyz, decode_gbuffer_normal(basis.xy * 2 - 1), ray, basis.z);
        }
    }
    if ((fog.x > 0 || temporal.w > 0) && dist > fogRange.x)
    {
        float4 layer = fogRange.z == 2 ? volume_fog(uv, dist) : sample_fog(ray, dist);
        color = color * layer.a + layer.rgb;
        float minimum = fog.w * saturate((dist - fogRange.x) / (fogRange.y - fogRange.x));
        color = lerp(color, fogColor.rgb, saturate((minimum + layer.a - 1) / max(1e-5, layer.a)));
    }
    if (any(effects.xy > 0))
    {
        color += light_shafts(uv, ray);
    }
    return float4(encode_srgb(color), 1);
}

struct RainVertex
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    float2 uv : TEXCOORD1;
    float opacity : TEXCOORD2;
};

// 同じ ID と絶対時刻から軌道を復元し、カメラが移動しても範囲内の軌道を動かさない
RainVertex vs_rain(uint vertexId : SV_VertexID, uint id : SV_InstanceID)
{
    float3 velocity = float3(wind.x, -wind.w, wind.y);
    float3 initial = float3(random_value(id * 3), random_value(id * 3 + 1), random_value(id * 3 + 2));
    float3 relative = frac(initial + (velocity * eyeTime.w - eyeTime.xyz) / 32 + 0.5) * 32 - 16;
    float2 uv = float2(vertexId == 1 || vertexId == 3 || vertexId == 4, vertexId == 2 || vertexId >= 4);
    // 雨方向の深度が最初の衝突面。落下線を通過した粒子を短命な放物線のしぶきに変える
    float opacity = 1;
    if (rainTile.z > 0 && rainTile.w > 0)
    {
        float3 p = project(float4(relative + eyeTime.xyz, 1), 12).xyz;
        float2 tile = p.xy * float2(0.5, -0.5) + 0.5;
        if (all(tile >= 0) && all(tile < 1))
        {
            float surface = roofMap.Load(int3(int2(rainTile.xy + floor(tile * rainTile.z)), 0));
            float speed = project(float4(velocity, 0), 12).z;
            float age = (p.z - surface) / max(1e-6, speed);
            if (surface < 1 && age >= 0 && age < 0.24)
            {
                float angle = random_value(id + 735u) * 2 * k_pi;
                float3 ejection = float3(cos(angle), 1.2, sin(angle));
                relative += (ejection - velocity) * age;
                relative.y -= 4.905 * age * age;
                velocity = float3(0, 1, 0);
                opacity = rainTile.w * (1 - age / 0.24);
            }
        }
    }
    float3 tangent = cross(relative, velocity);
    float3 side = tangent * rsqrt(max(1e-8, dot(tangent, tangent)));
    float dist = length(relative);
    relative += side * (uv.x - 0.5) * max(0.017, 1.25 * dist / extent.y);
    relative += velocity * (uv.y - 0.5) * 0.025;
    RainVertex output;
    output.position = project(float4(relative, 1), 4);
    output.world = relative + eyeTime.xyz;
    output.uv = uv;
    output.opacity = opacity * smoothstep(0.35, 1, dist) * (1 - smoothstep(11, 16, dist));
    return output;
}

float4 ps_rain(RainVertex input) : SV_Target0
{
    clip(exposed(input.world) - 0.5);
    float alpha = input.opacity * (1 - abs(input.uv.x * 2 - 1)) * (1 - abs(input.uv.y * 2 - 1));
    return float4(0.75, 0.86, 1, 0.6 * alpha);
}
