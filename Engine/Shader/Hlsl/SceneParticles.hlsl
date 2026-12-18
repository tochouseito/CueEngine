#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif

struct ParticleRecord
{
    float3 position;
    float size;
    float4 color;
    uint textureIndex;
    uint blendMode;
    uint renderMode;
    float padding;
    float4 trailMiddle;
    float4 trailEnd;
};

static const uint k_spriteMode = 0;
static const uint k_meshMode = 1;
static const uint k_trailMode = 2;
static const uint k_ribbonMode = 3;

cbuffer EmitterInput : register(b0)
{
    float3 emitterOrigin;
    float emitterAge;
    float3 emitterDirection;
    float emitterLifetime;
    float emitterSpeed;
    float emitterSize;
    uint emitterCount;
    uint emitterSeed;
    float4 emitterColor;
    uint firstParticle;
    uint emitterTextureIndex;
    uint emissionRate;
    uint birthsPerPattern;
    uint availableBirths;
    uint newestSequence;
    uint emitterBlendMode;
    uint emitterRenderMode;
    float4 emitterMotion;
};

RWStructuredBuffer<ParticleRecord> particleOutput : register(u0);
StructuredBuffer<ParticleRecord> particleInput : register(t0);

uint particle_hash(uint a_value)
{
    a_value ^= a_value >> 16;
    a_value *= 0x7feb352du;
    a_value ^= a_value >> 15;
    a_value *= 0x846ca68bu;
    return a_value ^ (a_value >> 16);
}

float particle_random(uint a_value)
{
    return (particle_hash(a_value) & 0x00ffffffu) / 16777215.0;
}

// 時刻と Seed だけで軌道を求め、シーク位置や巻き戻しで以前の Frame に依存しない
float3 particle_position(float3 a_direction, float a_speed, uint a_key, float a_age)
{
    if (all(emitterMotion.xyz == 0.0))
    {
        return emitterOrigin + a_direction * a_speed * a_age + float3(0, -2.0, 0) * a_age * a_age;
    }
    const float attenuation = emitterMotion.x * a_age;
    const float travelledTime = attenuation < 0.001 ? a_age * (1.0 - 0.5 * attenuation) :
        (1.0 - exp(-attenuation)) / emitterMotion.x;
    const float3 displacement = a_direction * a_speed * travelledTime + float3(0, -2.0, 0) * a_age * a_age;
    const float3 frequency = float3(3.1, 4.3, 5.7);
    const float3 phase =
        float3(particle_random(a_key + 5), particle_random(a_key + 6), particle_random(a_key + 7)) * 6.2831853;
    const float3 noise = emitterMotion.y * (sin(phase + frequency * a_age) - sin(phase));
    return emitterOrigin + (displacement + noise) * exp(-emitterMotion.z * a_age * a_age);
}

// 新しい粒子から Slot に詰め、タイムラインの境界を越えても同じ放出間隔でさかのぼる
float particle_age(uint a_index, out uint a_sequence)
{
    a_sequence = a_index;
    if (emitterAge < 0.0)
    {
        return emitterLifetime;
    }
    if (emissionRate == 0)
    {
        return min(emitterAge, emitterLifetime);
    }

    if (a_index >= availableBirths)
    {
        return emitterLifetime;
    }
    // 乱数は現在の Slot ではなく放出時の番号で固定し、継続中に粒子の軌道が変わらないようにする
    const uint indexInPattern = a_index % birthsPerPattern;
    a_sequence = indexInPattern <= newestSequence ? newestSequence - indexInPattern :
        newestSequence + birthsPerPattern - indexInPattern;
    return min(emitterAge + float(a_index) / float(emissionRate), emitterLifetime);
}

[numthreads(64, 1, 1)]
void cs_particles(uint3 a_thread : SV_DispatchThreadID)
{
    const uint index = a_thread.x;
    if (index >= emitterCount)
    {
        return;
    }
    uint sequence;
    const float age = particle_age(index, sequence);
    if (age >= emitterLifetime)
    {
        // 巻き戻した Frame でも以前の粒子が残らないよう、未発生 Slot も無効値で上書きする
        ParticleRecord inactive = (ParticleRecord)0;
        particleOutput[firstParticle + index] = inactive;
        return;
    }
    const uint key = emitterSeed ^ (sequence * 0x9e3779b9u);
    const float3 spread = float3(particle_random(key), particle_random(key + 1),
                                 particle_random(key + 2)) * 2.0 - 1.0;
    const float3 direction = normalize(normalize(emitterDirection) + spread * 0.55);
    const float velocity = emitterSpeed * (0.65 + 0.7 * particle_random(key + 3));
    ParticleRecord particle = (ParticleRecord)0;
    particle.position = particle_position(direction, velocity, key, age);
    particle.size = emitterSize * (0.75 + 0.5 * particle_random(key + 4));
    particle.color = emitterColor;
    particle.color.a *= saturate(1.0 - age / emitterLifetime);
    particle.textureIndex = emitterTextureIndex;
    particle.blendMode = emitterBlendMode;
    particle.renderMode = emitterRenderMode;
    if (emitterRenderMode == k_trailMode || emitterRenderMode == k_ribbonMode)
    {
        // 軌跡は同じ計算式を過去時刻でサンプリングし、シークしても先行 Frame に依存しない
        const float history = min(age, 0.3);
        particle.trailEnd.xyz = particle_position(direction, velocity, key, age - history);
        if (emitterRenderMode == k_ribbonMode)
        {
            particle.trailMiddle.xyz = particle_position(direction, velocity, key, age - history * 0.5);
        }
    }
    particleOutput[firstParticle + index] = particle;
}

cbuffer ParticleOrderInput : register(b4)
{
    row_major float4x4 orderView;
    uint orderParticleCount;
    uint orderCount;
    uint orderWidth;
    uint orderStride;
};

static const uint k_particleOrderGroupSize = 256;
static const uint k_invalidParticle = 0xffffffffu;
static const uint k_alphaBlend = 1;
RWStructuredBuffer<uint2> particleOrderOutput : register(u1);
StructuredBuffer<uint2> particleOrder : register(t3);
groupshared uint2 orderTile[k_particleOrderGroupSize];

// 右手系の View 空間で奥の粒子を先にし、同じ深度では Slot 番号順を保つ
uint2 particle_order_key(uint a_index)
{
    if (a_index < orderParticleCount)
    {
        const ParticleRecord particle = particleInput[a_index];
        const float depth = -mul(float4(particle.position, 1.0), orderView).z;
        if (particle.color.a >= 0.00001 && isfinite(depth))
        {
            const uint bits = asuint(depth == 0.0 ? 0.0 : depth);
            const uint orderedDepth = bits ^ ((bits & 0x80000000u) == 0 ? 0x80000000u : 0xffffffffu);
            return uint2(~orderedDepth, a_index);
        }
    }
    return uint2(k_invalidParticle, k_invalidParticle);
}

bool should_swap_particle_order(uint2 a_first, uint2 a_second, bool a_isAscending)
{
    const uint2 front = a_isAscending ? a_first : a_second;
    const uint2 back = a_isAscending ? a_second : a_first;
    return front.x > back.x || (front.x == back.x && front.y > back.y);
}

void merge_particle_order_tile(uint a_width, uint a_stride, uint a_index, uint a_localIndex)
{
    const bool isAscending = (a_index & a_width) == 0;
    for (uint stride = a_stride; stride != 0; stride >>= 1)
    {
        const uint partner = a_localIndex ^ stride;
        if (a_localIndex < partner)
        {
            const uint2 first = orderTile[a_localIndex];
            const uint2 second = orderTile[partner];
            if (should_swap_particle_order(first, second, isAscending))
            {
                orderTile[a_localIndex] = second;
                orderTile[partner] = first;
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(k_particleOrderGroupSize, 1, 1)]
void cs_particle_order(uint3 a_thread : SV_DispatchThreadID, uint a_localIndex : SV_GroupIndex)
{
    const uint index = a_thread.x;
    // グループをまたぐ比較だけ UAV で処理し、残りは Group Shared でまとめる
    if (orderStride != 0)
    {
        const uint partner = index ^ orderStride;
        if (index < partner && partner < orderCount)
        {
            const uint2 first = particleOrderOutput[index];
            const uint2 second = particleOrderOutput[partner];
            if (should_swap_particle_order(first, second, (index & orderWidth) == 0))
            {
                particleOrderOutput[index] = second;
                particleOrderOutput[partner] = first;
            }
        }
        return;
    }

    if (orderWidth == 0)
    {
        orderTile[a_localIndex] = particle_order_key(index);
        GroupMemoryBarrierWithGroupSync();
        for (uint width = 2; width <= min(k_particleOrderGroupSize, orderCount); width <<= 1)
        {
            merge_particle_order_tile(width, width >> 1, index, a_localIndex);
        }
    }
    else
    {
        // グループ間の Merge 幅まで進む段階では各グループに 256 件ずつ入る
        orderTile[a_localIndex] = particleOrderOutput[index];
        GroupMemoryBarrierWithGroupSync();
        merge_particle_order_tile(orderWidth, k_particleOrderGroupSize >> 1, index, a_localIndex);
    }
    if (index < orderCount)
    {
        particleOrderOutput[index] = orderTile[a_localIndex];
    }
}

cbuffer ParticleCamera : register(b1)
{
    row_major float4x4 particleView;
    row_major float4x4 particleProjection;
    uint useParticleOrder;
};

Texture2D<float4> particleTextures[CUE_SCENE_TEXTURE_COUNT] : register(t0, space1);
SamplerState particleSampler : register(s0);

struct ParticlePixelInput
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
    nointerpolation uint textureIndex : TEXCOORD1;
    nointerpolation uint blendMode : TEXCOORD2;
    nointerpolation uint renderMode : TEXCOORD3;
};

// 歴史位置と Camera を共有し、中央の節点で 2 区画の幅が一致するよう軌跡に直交する軸を作る
float2 particle_trail_side(float4 a_start, float4 a_end)
{
    const float2 delta = a_end.xy - a_start.xy;
    const float squareLength = dot(delta, delta);
    return squareLength > 1.0e-7 ? float2(delta.y, -delta.x) * rsqrt(squareLength) : float2(1.0, 0.0);
}

ParticlePixelInput vs_particles(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID)
{
    static const float2 corners[6] = {
        float2(-1, -1), float2(-1, 1), float2(1, -1),
        float2(1, -1), float2(-1, 1), float2(1, 1)};
    const uint index = useParticleOrder != 0 ? particleOrder[a_instance].y : a_instance;
    ParticlePixelInput output = (ParticlePixelInput)0;
    if (index == k_invalidParticle)
    {
        // 未発生 Slot と端数埋めは描画対象から外し、Particle Buffer も参照しない
        output.position = float4(2.0, 0.0, 0.0, 1.0);
        return output;
    }
    const ParticleRecord particle = particleInput[index];
    float4 viewPosition = mul(float4(particle.position, 1.0), particleView);
    output.color = particle.color;
    output.renderMode = particle.renderMode;
    if (particle.renderMode == k_meshMode)
    {
        const float3 vertices[] = {float3(-0.8, -0.6, -0.5), float3(0.8, -0.6, -0.5),
                                   float3(0.0, 0.9, 0.0), float3(0.0, -0.5, 0.85)};
        const uint indices[] = {0, 2, 1, 0, 3, 2, 1, 2, 3, 0, 1, 3};
        const uint faceStart = a_vertex - a_vertex % 3;
        const float3 p0 = vertices[indices[faceStart]];
        const float3 p1 = vertices[indices[faceStart + 1]];
        const float3 p2 = vertices[indices[faceStart + 2]];
        const float3 vertex = vertices[indices[a_vertex]];
        const float3 faceCenter = (p0 + p1 + p2) / 3.0;
        const float3 normal = normalize(cross(p1 - p0, p2 - p0));
        const float3 outside = dot(faceCenter, normal) >= 0.0 ? normal : -normal;
        const float3 viewNormal = mul(float4(outside, 0.0), particleView).xyz;
        const float3 viewFaceCenter = viewPosition.xyz + mul(float4(faceCenter * particle.size, 0.0), particleView).xyz;
        if (dot(viewNormal, viewFaceCenter) >= 0.0)
        {
            output.position = float4(2.0, 0.0, 0.0, 1.0);
            return output;
        }
        viewPosition.xyz += mul(float4(vertex * particle.size, 0.0), particleView).xyz;
        const float2 uv[] = {float2(0.0, 1.0), float2(0.5, 0.0), float2(1.0, 1.0)};
        output.uv = uv[a_vertex % 3];
        output.color.rgb *= 0.55 + 0.45 * saturate(dot(outside, normalize(float3(0.4, 0.8, 0.3))));
    }
    else if (particle.renderMode == k_trailMode || particle.renderMode == k_ribbonMode)
    {
        const bool isRibbon = particle.renderMode == k_ribbonMode;
        if (!isRibbon && a_vertex >= 6)
        {
            output.position = float4(2.0, 0.0, 0.0, 1.0);
            return output;
        }
        const uint section = a_vertex / 6;
        const float2 corner = corners[a_vertex % 6];
        const bool isEnd = corner.y > 0.0;
        const float4 head = viewPosition;
        const float4 middle = mul(float4(particle.trailMiddle.xyz, 1.0), particleView);
        const float4 tail = mul(float4(particle.trailEnd.xyz, 1.0), particleView);
        const float progress = float(section + (isEnd ? 1u : 0u)) / (isRibbon ? 2.0 : 1.0);
        const float4 start = section == 0 ? head : middle;
        const float4 end = isRibbon && section == 0 ? middle : tail;
        float2 side = particle_trail_side(start, end);
        if (progress == 0.5)
        {
            side = particle_trail_side(head, tail);
        }
        viewPosition = isEnd ? end : start;
        viewPosition.xy += side * corner.x * particle.size * lerp(1.0, 0.12, progress);
        output.uv = float2(corner.x * 0.5 + 0.5, progress);
    }
    else
    {
        if (a_vertex >= 6)
        {
            output.position = float4(2.0, 0.0, 0.0, 1.0);
            return output;
        }
        const float2 corner = corners[a_vertex];
        viewPosition.xy += corner * particle.size;
        output.uv = corner * 0.5 + 0.5;
    }
    output.position = mul(viewPosition, particleProjection);
    output.textureIndex = particle.textureIndex;
    output.blendMode = particle.blendMode;
    return output;
}

float4 ps_particles(ParticlePixelInput a_input) : SV_Target0
{
    clip(a_input.color.a - 0.00001);
    const float2 centered = a_input.uv * 2.0 - 1.0;
    const float radius = saturate(1.0 - dot(centered, centered));
    const float4 texel = a_input.textureIndex == 0 ? float4(1, 1, 1, 1) :
        particleTextures[NonUniformResourceIndex(a_input.textureIndex)].Sample(particleSampler, a_input.uv);
    float falloff = 1.0;
    if (a_input.renderMode == k_spriteMode)
    {
        falloff = radius * radius;
    }
    else if (a_input.renderMode != k_meshMode)
    {
        falloff = saturate(1.0 - abs(centered.x)) * (1.0 - a_input.uv.y);
    }
    const float coverage = a_input.color.a * texel.a * falloff;
    // 加算は発光色だけを足し、アルファ合成だけが手前から後方の色を減衰する
    return float4(a_input.color.rgb * texel.rgb * coverage, a_input.blendMode == k_alphaBlend ? coverage : 0.0);
}

Texture2D<float4> sceneBaseColor : register(t1);
Texture2D<float4> particleAccumulation : register(t2);
cbuffer ParticleCompose : register(b2)
{
    uint hasBaseColor;
    float2 inverseViewport;
    uint composePadding;
};

cbuffer PreviewGrid : register(b3)
{
    row_major float4x4 inverseViewProjection;
};

float4 vs_particle_compose(uint a_vertex : SV_VertexID) : SV_Position
{
    const float2 corner = float2((a_vertex << 1) & 2, a_vertex & 2);
    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float3 decode_particle_srgb(float3 a_value)
{
    return lerp(a_value / 12.92, pow((a_value + 0.055) / 1.055, 2.4), step(0.04045, a_value));
}

float3 encode_particle_srgb(float3 a_value)
{
    return lerp(a_value * 12.92, 1.055 * pow(max(a_value, 0.0), 1.0 / 2.4) - 0.055,
                step(0.0031308, a_value));
}

float3 preview_floor_grid(float2 a_pixel)
{
    const float2 ndc = float2(a_pixel.x * inverseViewport.x * 2.0 - 1.0,
                               1.0 - a_pixel.y * inverseViewport.y * 2.0);
    const float4 nearH = mul(float4(ndc, 0.0, 1.0), inverseViewProjection);
    const float4 farH = mul(float4(ndc, 1.0, 1.0), inverseViewProjection);
    if (abs(nearH.w) < 0.00001 || abs(farH.w) < 0.00001)
    {
        return 0.0;
    }
    const float3 nearPosition = nearH.xyz / nearH.w;
    const float3 farPosition = farH.xyz / farH.w;
    const float3 ray = farPosition - nearPosition;
    if (abs(ray.y) < 0.00001)
    {
        return 0.0;
    }
    const float t = -nearPosition.y / ray.y;
    if (t < 0.0 || t > 1.0)
    {
        return 0.0;
    }
    const float2 world = (nearPosition + ray * t).xz;
    const float2 distanceToLine = abs(frac(world + 0.5) - 0.5);
    const float2 pixelWidth = max(fwidth(world), 0.0005);
    const float minor = 1.0 - saturate(min(distanceToLine.x / pixelWidth.x,
                                           distanceToLine.y / pixelWidth.y));
    const float2 majorDistance = abs(frac(world * 0.1 + 0.5) - 0.5);
    const float major = 1.0 - saturate(min(majorDistance.x / (pixelWidth.x * 0.1),
                                           majorDistance.y / (pixelWidth.y * 0.1)));
    const float fade = saturate(1.0 - length(world) / 40.0);
    float3 color = float3(0.055, 0.065, 0.075) * minor + float3(0.09, 0.10, 0.12) * major;
    const float xAxis = 1.0 - saturate(abs(world.y) / pixelWidth.y);
    const float zAxis = 1.0 - saturate(abs(world.x) / pixelWidth.x);
    color = lerp(color, float3(0.28, 0.055, 0.045), xAxis);
    color = lerp(color, float3(0.045, 0.11, 0.27), zAxis);
    return color * fade;
}

float4 ps_particle_compose(float4 a_position : SV_Position) : SV_Target0
{
    const int3 pixel = int3(int2(a_position.xy), 0);
    const float3 base = hasBaseColor == 0 ?
        float3(0.02, 0.03, 0.04) + preview_floor_grid(a_position.xy) :
        decode_particle_srgb(sceneBaseColor.Load(pixel).rgb);
    const float4 accumulation = particleAccumulation.Load(pixel);
    return float4(encode_particle_srgb(saturate(base * (1.0 - saturate(accumulation.a)) + accumulation.rgb)), 1.0);
}
