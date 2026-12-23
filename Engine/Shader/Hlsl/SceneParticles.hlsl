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
    float softness;
    // xyz は過去の位置、w は回転角と Ring 半径を共用する
    float4 trailMiddle;
    float4 trailEnd;
    uint settingsOffset;
    float age;
    uint seed;
    uint frameIndex;
    float4 eventPosition;
    uint4 events;
};

static const uint k_spriteMode = 0;
static const uint k_meshMode = 1;
static const uint k_trailMode = 2;
static const uint k_ribbonMode = 3;
static const uint k_beamMode = 4;
static const uint k_ringMode = 5;
static const uint k_floorCollision = 1u << 16;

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
    uint emitterModeFlags;
    float3 emitterMotion;
    float emitterGravity;
    float emitterSpread;
    float endSize;
    float endOpacity;
    float emissive;
    float beamLength;
    float ringRadius;
    float spin;
    float edgeSoftness;
    float3 endTint;
    float jitter;
    uint emitterOffset;
};

// View の行列を先頭に、発生器ごとの設定・寿命曲線と形状を可変長で並べる
ByteAddressBuffer effectData : register(t5);
ByteAddressBuffer effectGeometry : register(t8);
Texture2D<float> effectDepth : register(t7);

float4x4 particle_matrix(uint address)
{
    return float4x4(asfloat(effectData.Load4(address)), asfloat(effectData.Load4(address + 16)),
                    asfloat(effectData.Load4(address + 32)), asfloat(effectData.Load4(address + 48)));
}

float4x4 particle_vp() { return particle_matrix(0); }
float4x4 particle_inverse_vp() { return particle_matrix(64); }
uint2 particle_extent() { return effectData.Load2(128); }
bool particle_has_depth() { return effectData.Load(136) != 0; }
bool particle_depth_collision() { return (effectData.Load(emitterOffset + 8) & 1) != 0; }
bool particle_world_space() { return (effectData.Load(emitterOffset + 8) & 2) != 0; }
float particle_restitution() { return asfloat(effectData.Load(emitterOffset + 12)); }
uint2 particle_source_range() { return effectData.Load2(emitterOffset + 32); }
uint particle_trigger() { return effectData.Load(emitterOffset + 40); }
uint particle_child_count() { return effectData.Load(emitterOffset + 44); }
float particle_trail_seconds() { return asfloat(effectData.Load(emitterOffset + 64)); }

// 発生器ごとの照明係数で自発光と混合する。局所光は各粒子の位置で減衰させる
float3 particle_lighting(float3 world, float amount)
{
    if (amount <= 0)
    {
        return 1.0;
    }
    float3 result = asfloat(effectData.Load3(144));
    const uint count = effectData.Load(140);
    for (uint i = 0; i < count; ++i)
    {
        const uint address = 160 + i * 48;
        const float4 center = asfloat(effectData.Load4(address));
        const float3 delta = world - center.xyz;
        const float square = dot(delta, delta);
        if (square < center.w * center.w)
        {
            const float4 intensity = asfloat(effectData.Load4(address + 16));
            const float4 cone = asfloat(effectData.Load4(address + 32));
            const float distance = sqrt(square);
            float attenuation = 1.0 - distance / center.w;
            attenuation *= attenuation;
            if (cone.w > -1)
            {
                attenuation *= smoothstep(cone.w, intensity.w, dot(delta / max(distance, 1e-6), cone.xyz));
            }
            result += attenuation * intensity.xyz;
        }
    }
    return lerp(1.0, result, amount);
}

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

// 原点を加える前に変位を求め、移動中の Emitter と既に放出済みの粒子を分ける
float3 particle_displacement(float3 a_velocity, uint a_key, float a_age)
{
    const float3 gravity = float3(0.0, 0.5 * emitterGravity, 0.0) * a_age * a_age;
    float3 position = a_velocity * a_age + gravity;
    if (any(emitterMotion != 0.0))
    {
        const float attenuation = emitterMotion.x * a_age;
        const float travelledTime = attenuation < 0.001 ? a_age * (1.0 - 0.5 * attenuation) :
            (1.0 - exp(-attenuation)) / emitterMotion.x;
        const float3 displacement = a_velocity * travelledTime + gravity;
        const float3 frequency = float3(3.1, 4.3, 5.7);
        const float3 phase =
            float3(particle_random(a_key + 5), particle_random(a_key + 6), particle_random(a_key + 7)) * 6.2831853;
        const float3 noise = emitterMotion.y * (sin(phase + frequency * a_age) - sin(phase));
        position = (displacement + noise) * exp(-emitterMotion.z * a_age * a_age);
    }
    return position;
}

// 初回・シーク・旧 Asset は時刻と Seed から直接サンプリングする
float3 particle_position(float3 a_direction, float a_speed, uint a_key, float a_age)
{
    float3 position = emitterOrigin + particle_displacement(a_direction * a_speed, a_key, a_age);
    if ((emitterModeFlags & k_floorCollision) != 0)
    {
        position.y = max(0.0, position.y);
    }
    return position;
}

// 新しい粒子から Slot に詰め、タイムラインの境界を越えても同じ放出間隔でさかのぼる
float particle_age(uint a_index, out uint a_sequence)
{
    a_sequence = a_index;
    if (emitterAge < 0.0)
    {
        return -1.0;
    }
    if (emissionRate == 0)
    {
        return emitterAge;
    }

    if (a_index >= availableBirths)
    {
        return -1.0;
    }
    // 乱数は現在の Slot ではなく放出時の番号で固定し、継続中に粒子の軌道が変わらないようにする
    const uint indexInPattern = a_index % birthsPerPattern;
    a_sequence = indexInPattern <= newestSequence ? newestSequence - indexInPattern :
        newestSequence + birthsPerPattern - indexInPattern;
    return emitterAge + float(a_index) / float(emissionRate);
}

// 前回の GPU 記録は CPU に戻さず、放出番号の差と各範囲の先頭だけを受け取る
cbuffer ParticleHistoryInput : register(b6)
{
    uint historyFirst;
    uint historyPriorFirst;
    uint historyPriorCount;
    uint historyBirths;
    float3 historyOriginDelta;
    float historyDelta;
    uint historyNewestSlot;
    uint historyHasChildren;
    float historyDelay;
};

struct ParticleHistoryRecord
{
    float3 position;
    float age;
    float3 velocity;
    uint reflected;
    float3 birth;
    float eventElapsed;
};

StructuredBuffer<ParticleHistoryRecord> previousParticleHistory : register(t6);
RWStructuredBuffer<ParticleHistoryRecord> particleHistoryOutput : register(u2);
static const uint k_noParticleHistory = 0xffffffffu;

// Depth が空の画素と画面外の近傍は接触面に含めない
float4 particle_depth_position(int2 a_pixel, uint2 a_extent, float4x4 a_inverse)
{
    if (any(a_pixel < 0) || any(a_pixel >= int2(a_extent)))
    {
        return 0;
    }
    const float depth = effectDepth.Load(int3(a_pixel, 0));
    if (depth >= 1.0)
    {
        return 0;
    }
    const float2 ndc = ((float2(a_pixel) + 0.5) / a_extent) * float2(2, -2) + float2(-1, 1);
    const float4 world = mul(float4(ndc, depth, 1), a_inverse);
    return abs(world.w) > 1.0e-7 ? float4(world.xyz / world.w, 1) : 0;
}

// 輪郭で奥の面が混入しないよう、左右・上下のうち中心に近い側から接線を復元する
float3 particle_depth_tangent(float3 a_center, float4 a_positive, float4 a_negative)
{
    const float3 forward = a_positive.xyz - a_center;
    const float3 backward = a_center - a_negative.xyz;
    if (a_positive.w > 0 && (a_negative.w == 0 || dot(forward, forward) <= dot(backward, backward)))
    {
        return forward;
    }
    return a_negative.w > 0 ? backward : 0;
}

// 深度を持つ View は画面内の最前面、独立 Preview は床平面を衝突対象にする
bool particle_collision_surface(float3 a_position, out float3 a_surface, out float3 a_normal)
{
    a_surface = 0;
    a_normal = float3(0, 1, 0);
    if (!particle_has_depth())
    {
        return true;
    }
    const float4 clip = mul(float4(a_position, 1), particle_vp());
    if (clip.w <= 0 || clip.z < 0 || clip.z >= clip.w || any(abs(clip.xy) > clip.w))
    {
        return false;
    }
    const uint2 extent = particle_extent();
    const float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
    const int2 pixel = int2(uv * extent);
    const float4x4 inverse = particle_inverse_vp();
    const float4 center = particle_depth_position(pixel, extent, inverse);
    if (center.w == 0)
    {
        return false;
    }
    const float3 dx = particle_depth_tangent(center.xyz,
        particle_depth_position(pixel + int2(1, 0), extent, inverse),
        particle_depth_position(pixel - int2(1, 0), extent, inverse));
    const float3 dy = particle_depth_tangent(center.xyz,
        particle_depth_position(pixel + int2(0, 1), extent, inverse),
        particle_depth_position(pixel - int2(0, 1), extent, inverse));
    // 画面の Y は下向きなので dy × dx が Camera 向き
    const float3 normal = cross(dy, dx);
    const float squareLength = dot(normal, normal);
    if (squareLength < 1.0e-20)
    {
        return false;
    }
    a_normal = normal * rsqrt(squareLength);
    a_surface = center.xyz;
    return true;
}

// 前回と今回の線分が表から裏に抜けたときだけ反射し、残り時間は反射後の速度で進める
bool reflect_particle(float3 a_previous, float a_step, inout ParticleHistoryRecord a_state, out float4 a_contact)
{
    a_contact = 0;
    float3 surface, normal;
    if (!particle_collision_surface(a_state.position, surface, normal))
    {
        return false;
    }
    const float before = dot(a_previous - surface, normal);
    const float after = dot(a_state.position - surface, normal);
    if (before < 0 || after > 0 || before <= after)
    {
        return false;
    }
    const float fraction = before / (before - after);
    a_contact.xyz = lerp(a_previous, a_state.position, fraction);
    const float3 gravity = float3(0, emitterGravity, 0);
    const float3 average = (a_state.position - a_previous) / a_step;
    const float3 incoming = average + gravity * ((fraction - 0.5) * a_step);
    const float3 outgoing = incoming - (1.0 + particle_restitution()) * min(0, dot(incoming, normal)) * normal;
    const float remaining = (1.0 - fraction) * a_step;
    a_contact.w = remaining;
    a_state.position = a_contact.xyz + (outgoing + gravity * (0.5 * remaining)) * remaining;
    a_state.velocity = outgoing + gravity * remaining;
    // 静止時のめり込みを防ぎ、離れてから再び接触するまでイベントを連発しない
    const float separation = dot(a_state.position - surface, normal);
    a_state.position += max(0.0, 0.0001 - separation) * normal;
    if (separation <= 0.0001)
    {
        a_state.velocity -= min(0.0, dot(a_state.velocity, normal)) * normal;
    }
    const bool wasResting = a_state.reflected == 2;
    a_state.reflected = separation <= 0.0001 ? 2 : 1;
    return !wasResting;
}

// 未発生 Slot と放出待ち Slot は描画に使わない。Delay 中はイベントだけを保存する
void write_pending_history(uint a_index, float3 a_birth, float a_elapsed)
{
    if (historyFirst != k_noParticleHistory)
    {
        ParticleHistoryRecord inactive = (ParticleHistoryRecord)0;
        inactive.age = -1;
        inactive.birth = a_birth;
        inactive.eventElapsed = a_elapsed;
        particleHistoryOutput[historyFirst + a_index] = inactive;
    }
}

// 今回増加した粒子は参照せず、前回も有効だった個体にだけ履歴を返す
ParticleHistoryRecord read_particle_history(uint a_index)
{
    ParticleHistoryRecord prior = (ParticleHistoryRecord)0;
    prior.age = -1;
    prior.eventElapsed = -1;
    [branch]
    if (a_index >= historyBirths && a_index - historyBirths < historyPriorCount)
    {
        prior = previousParticleHistory[historyPriorFirst + (a_index - historyBirths)];
    }
    return prior;
}

static const uint k_triggerSpawn = 1;
static const uint k_triggerDeath = 2;
static const uint k_triggerCollision = 3;
static const uint k_hasBirth = 1;
static const uint k_hasDeath = 2;
static const uint k_hasCollision = 4;
static const uint k_eventBits = k_hasBirth | k_hasDeath | k_hasCollision;

// 親 Dispatch との間に UAV Barrier を置いた後、各子は担当する親の Slot だけを読む
float sample_particle_event(uint a_index, uint a_trigger, inout ParticleHistoryRecord a_prior,
                            out float3 a_birth)
{
    a_birth = emitterOrigin;
    const uint2 source = particle_source_range();
    const uint parentIndex = a_index / max(1u, particle_child_count());
    if (parentIndex >= source.y)
    {
        return -1.0;
    }
    const ParticleRecord parent = particleOutput[source.x + parentIndex];
    float elapsed = -1;
    if (a_trigger == k_triggerSpawn && (parent.events.x & k_hasBirth) != 0)
    {
        a_birth = parent.eventPosition.xyz;
        elapsed = parent.eventPosition.w;
    }
    else if (a_trigger == k_triggerDeath && (parent.events.x & k_hasDeath) != 0)
    {
        // 親の描画年齢は寿命で止め、実際の時刻との差を子の年齢にする
        a_birth = parent.position;
        elapsed = parent.eventPosition.w - parent.age;
    }
    else if (a_trigger == k_triggerCollision && (parent.events.x & k_hasCollision) != 0)
    {
        a_birth = asfloat(parent.events.yzw);
        // 当たり判定後の端数も放出時間に含める。シーク時に 1 Frame 分の発生として巻き戻さない
        elapsed = asfloat(parent.events.x & ~k_eventBits) + (parent.eventPosition.w - parent.age);
        a_prior.age = -1;
    }
    else if (a_prior.eventElapsed >= 0)
    {
        // 衝突は 1 Frame だけ通知される。次の Frame 以降も子自身の寿命までは進める
        a_birth = a_prior.birth;
        elapsed = a_prior.eventElapsed + historyDelta;
    }
    // 同じ Slot を使う次の親に入れ替わった場合、前の親の軌道と混ぜない
    if (elapsed + 0.00001 < a_prior.eventElapsed + historyDelta)
    {
        a_prior.age = -1;
    }
    return elapsed;
}

// 初回は解析軌道を採用し、次の Frame からは同一個体の位置と放出時の速度を引き継ぐ
void update_particle_history(inout ParticleRecord a_particle, uint a_index, float3 a_velocity, uint a_key,
                             float a_age, ParticleHistoryRecord a_prior, float3 a_birth, float a_eventElapsed)
{
    const bool anchored = a_particle.renderMode == k_beamMode || a_particle.renderMode == k_ringMode;
    const bool continued = a_prior.age >= 0 && a_age >= a_prior.age && !anchored;
    const bool followsEmitter = !particle_world_space() && particle_trigger() == 0;
    const float step = continued ? min(historyDelta, a_age - a_prior.age) : a_age;
    ParticleHistoryRecord current = (ParticleHistoryRecord)0;
    current.age = a_age;
    current.position = a_particle.position;
    // ローカル空間では方向・速さの編集も追従する。反射後の速度は次に接触するまで維持する
    current.velocity = continued && (!followsEmitter || a_prior.reflected != 0) ? a_prior.velocity : a_velocity;
    current.birth = a_prior.age >= 0 ? a_prior.birth : a_birth;
    current.eventElapsed = a_eventElapsed;
    const float3 gravity = float3(0, emitterGravity, 0);
    const float3 offset = particle_displacement(current.velocity, a_key, a_age);
    float3 start = current.position - offset;
    if (continued)
    {
        start = a_prior.position;
        if (a_prior.reflected != 0)
        {
            current.position = start + (a_prior.velocity + gravity * (0.5 * step)) * step;
            current.velocity += gravity * step;
            current.reflected = a_prior.reflected;
            if (followsEmitter && a_prior.age < emitterLifetime)
            {
                current.position += historyOriginDelta;
            }
        }
        else if (!followsEmitter || a_prior.age >= emitterLifetime)
        {
            current.position = start + (offset - particle_displacement(current.velocity, a_key, a_prior.age));
        }
    }
    a_particle.eventPosition.xyz = current.birth;
    if (!anchored && particle_depth_collision() && step > 1.0e-7)
    {
        float4 contact;
        if (reflect_particle(start, step, current, contact))
        {
            // 低位 3 bit は通知に使い、残りに衝突からの経過時間を収める
            a_particle.events.x |= k_hasCollision | (asuint(contact.w) & ~k_eventBits);
            a_particle.events.yzw = asuint(contact.xyz);
        }
    }
    if (!anchored && (emitterModeFlags & k_floorCollision) != 0)
    {
        current.position.y = max(0.0, current.position.y);
    }
    if (a_particle.renderMode == k_trailMode || a_particle.renderMode == k_ribbonMode)
    {
        // 発生後に Emitter が動いても軌跡が引きずられないよう、粒子自身の現在位置を基準にする
        const float seconds = min(a_age, particle_trail_seconds());
        const float halfTime = seconds * 0.5;
        if (current.reflected != 0)
        {
            a_particle.trailMiddle.xyz = current.position - (current.velocity - gravity * (0.5 * halfTime)) * halfTime;
            a_particle.trailEnd.xyz = current.position - (current.velocity - gravity * halfTime) * seconds;
        }
        else
        {
            const float3 origin = current.position - offset;
            a_particle.trailMiddle.xyz = origin + particle_displacement(current.velocity, a_key, a_age - halfTime);
            a_particle.trailEnd.xyz = origin + particle_displacement(current.velocity, a_key, a_age - seconds);
        }
    }
    a_particle.position = current.position;
    if (historyFirst != k_noParticleHistory)
    {
        particleHistoryOutput[historyFirst + a_index] = current;
    }
}

[numthreads(64, 1, 1)]
void cs_particles(uint3 a_thread : SV_DispatchThreadID)
{
    const uint index = a_thread.x;
    if (index >= emitterCount)
    {
        return;
    }
    const uint trigger = particle_trigger();
    // 連続放出中の親は描画順の詰め直しで子の参照先がずれないよう、発生番号ごとの循環 Slot に書く
    const uint slot = historyHasChildren != 0 && emissionRate != 0 && trigger == 0 ?
        (historyNewestSlot + emitterCount - index) % emitterCount : index;
    ParticleHistoryRecord prior = read_particle_history(index);
    uint sequence = index;
    float3 birth = emitterOrigin;
    float elapsed;
    if (trigger != 0)
    {
        elapsed = sample_particle_event(index, trigger, prior, birth);
    }
    else
    {
        elapsed = particle_age(index, sequence);
    }
    const float timeline = trigger != 0 ? elapsed - historyDelay : elapsed;
    if (timeline < 0 || (timeline >= emitterLifetime && historyHasChildren == 0))
    {
        // 巻き戻した Frame でも以前の粒子が残らないよう、未発生 Slot も無効値で上書きする
        ParticleRecord inactive = (ParticleRecord)0;
        write_pending_history(index, birth, timeline < 0 ? elapsed : -1.0);
        particleOutput[firstParticle + slot] = inactive;
        return;
    }
    // 親の寿命が過ぎても最終位置を子の発生点として公開する
    const float age = min(timeline, emitterLifetime);
    const uint key = emitterSeed ^ (sequence * 0x9e3779b9u);
    const uint mode = emitterModeFlags & 0xffffu;
    const float3 spread = float3(particle_random(key), particle_random(key + 1),
                                 particle_random(key + 2)) * 2.0 - 1.0;
    const float3 axis = normalize(emitterDirection);
    const float3 scattered = axis + spread * emitterSpread;
    const float3 direction = dot(scattered, scattered) < 1.0e-8 ? axis : normalize(scattered);
    const float velocity = emitterSpeed * lerp(1.0, 0.65 + 0.7 * particle_random(key + 3), jitter);
    // 同一 Emitter でも粒子の放出時刻が異なるため、寿命に沿った係数はここで補間する
    const float life = saturate(age / emitterLifetime);
    const uint2 curve = effectData.Load2(emitterOffset);
    const float time = life * float(curve.y - 1);
    const uint segment = min((uint)time, curve.y - 2);
    const float weight = time - segment;
    const uint start = curve.x + segment * 20;
    const float sizeOverLife = lerp(asfloat(effectData.Load(start + 16)),
                                    asfloat(effectData.Load(start + 36)), weight);
    const float scale = lerp(1.0, endSize, life) * sizeOverLife;
    const float4 tint = lerp(asfloat(effectData.Load4(start)), asfloat(effectData.Load4(start + 20)), weight);
    ParticleRecord particle = (ParticleRecord)0;
    particle.settingsOffset = emitterOffset;
    particle.age = age;
    particle.seed = key;
    const uint4 atlas = effectData.Load4(emitterOffset + 16);
    const uint frames = atlas.x * atlas.y;
    const uint frame = uint(age * asfloat(atlas.z));
    particle.frameIndex = atlas.w != 0 ? frame % frames : min(frame, frames - 1);
    particle.size = emitterSize * scale;
    particle.color = emitterColor * tint;
    particle.color.rgb *= lerp(1.0, endTint, life) * emissive;
    particle.color.a *= lerp(1.0, endOpacity, life);
    particle.textureIndex = emitterTextureIndex;
    particle.blendMode = emitterBlendMode;
    particle.renderMode = mode;
    particle.softness = edgeSoftness;
    particle.trailMiddle.w = age * spin;
    if (mode == k_beamMode || mode == k_ringMode)
    {
        // Beam と Ring は発生点に固定し、放出方向や速度の乱数で照準をずらさない
        particle.position = emitterOrigin;
        particle.trailEnd = float4(emitterOrigin + axis * beamLength, ringRadius * scale);
    }
    else
    {
        particle.position = particle_position(direction, velocity, key, age);
        particle.size *= lerp(1.0, 0.75 + 0.5 * particle_random(key + 4), jitter);
    }
    if ((mode == k_trailMode || mode == k_ribbonMode) &&
        historyFirst == k_noParticleHistory && !particle_depth_collision())
    {
        // 軌跡は同じ計算式を過去時刻でサンプリングし、シークしても先行 Frame に依存しない
        const float history = min(age, particle_trail_seconds());
        particle.trailEnd.xyz = particle_position(direction, velocity, key, age - history);
        particle.trailMiddle.xyz = particle_position(direction, velocity, key, age - history * 0.5);
    }
    if (trigger != 0)
    {
        const float3 offset = birth - emitterOrigin;
        particle.position += offset;
        particle.trailMiddle.xyz += offset;
        particle.trailEnd.xyz += offset;
    }
    particle.events.x = k_hasBirth;
    particle.eventPosition = float4(birth, timeline);
    if (historyFirst != k_noParticleHistory || particle_depth_collision())
    {
        update_particle_history(particle, index, direction * velocity, key, age, prior, birth, elapsed);
    }
    if (timeline >= emitterLifetime)
    {
        particle.events.x |= k_hasDeath;
        particle.color = 0;
    }
    else
    {
        particle.color.rgb *= particle_lighting(particle.position, asfloat(effectData.Load(emitterOffset + 88)));
    }
    particleOutput[firstParticle + slot] = particle;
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
    uint particleDrawBase;
    uint clipAtPreviewFloor;
    uint2 drawExtent;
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
    nointerpolation float softness : TEXCOORD4;
    nointerpolation float ringWidth : TEXCOORD5;
    nointerpolation uint settingsOffset : TEXCOORD6;
    nointerpolation uint frameIndex : TEXCOORD7;
    float floorDistance : SV_ClipDistance0;
};

float2 rotate_particle(float2 a_point, float a_angle)
{
    float sine, cosine;
    sincos(a_angle, sine, cosine);
    return float2(a_point.x * cosine - a_point.y * sine, a_point.x * sine + a_point.y * cosine);
}

// 各節点を共有する 2 区画が同じ位置と幅を得られるよう、粒子の Seed と節点の位置だけで形を決める
float3 particle_strand_position(ParticleRecord a_particle, float4 a_strand, float a_t)
{
    const float3 start = a_particle.position;
    const float3 end = a_particle.trailEnd.xyz;
    const float3 center = lerp(start, end, a_t);
    const float envelope = 4.0 * a_t * (1.0 - a_t);
    if (a_particle.renderMode == k_beamMode)
    {
        // 視点が変わってもビームの揺れは同じ World 位置で再現し、両端は固定する
        const float3 delta = end - start;
        if (a_strand.y == 0.0 || envelope <= 0.0 || dot(delta, delta) < 1.0e-12)
        {
            return center;
        }
        const float3 axis = normalize(delta);
        const float3 up = abs(axis.y) < 0.95 ? float3(0, 1, 0) : float3(1, 0, 0);
        const float3 u = normalize(cross(up, axis));
        const float3 v = cross(axis, u);
        const float phase = (particle_random(a_particle.seed) + a_particle.age * a_strand.z) * 6.2831853;
        const float2 wave = sin(phase + float2(13.0, 17.0) * a_t + float2(0.0, 1.57));
        return center + (u * wave.x + v * wave.y) * (a_strand.y * envelope * 0.70710678);
    }
    // Trail は中間サンプルを通る折れ線、Ribbon は同じ 3 点を通る滑らかな二次曲線
    const float weight = a_particle.renderMode == k_ribbonMode ? envelope : 1.0 - abs(2.0 * a_t - 1.0);
    return center + (a_particle.trailMiddle.xyz - (start + end) * 0.5) * weight;
}

ParticlePixelInput vs_particles(uint a_vertex : SV_VertexID, uint a_instance : SV_InstanceID)
{
    static const float2 corners[6] = {
        float2(-1, -1), float2(-1, 1), float2(1, -1),
        float2(1, -1), float2(-1, 1), float2(1, 1)};
    const uint index = particleDrawBase == k_invalidParticle ? particleOrder[a_instance].y : particleDrawBase + a_instance;
    ParticlePixelInput output = (ParticlePixelInput)0;
    if (index == k_invalidParticle)
    {
        // 未発生 Slot と端数埋めは描画対象から外し、Particle Buffer も参照しない
        output.position = float4(2.0, 0.0, 0.0, 1.0);
        return output;
    }
    const ParticleRecord particle = particleInput[index];
    if (particle.color.a <= 0.0 || particle.size <= 0.0)
    {
        output.position = float4(2.0, 0.0, 0.0, 1.0);
        return output;
    }
    // 形状の異なる粒子を同じ Draw で描く。余剰頂点は Index や頂点列を読む前に除外する
    const uint4 shape = effectData.Load4(particle.settingsOffset + 48);
    const bool isStrand = particle.renderMode == k_trailMode || particle.renderMode == k_ribbonMode ||
                          particle.renderMode == k_beamMode;
    const uint vertexCount = particle.renderMode == k_meshMode ? (shape.z == 0 ? 12u : shape.z) :
                             (isStrand ? shape.w * 6u : 6u);
    if (a_vertex >= vertexCount)
    {
        output.position = float4(2.0, 0.0, 0.0, 1.0);
        return output;
    }
    float4 viewPosition = mul(float4(particle.position, 1.0), particleView);
    output.color = particle.color;
    output.renderMode = particle.renderMode;
    output.softness = particle.softness;
    output.settingsOffset = particle.settingsOffset;
    output.frameIndex = particle.frameIndex;
    if (particle.renderMode == k_meshMode && shape.z != 0)
    {
        // EffectParticleVertex と同じ順序・幅。透過面の表裏を保持するため手続き四面体の面判定は行わない
        const uint vertexIndex = effectGeometry.Load(shape.x + a_vertex * 4);
        const uint offset = shape.y + vertexIndex * 32;
        float3 vertex = asfloat(effectGeometry.Load3(offset));
        float3 normal = asfloat(effectGeometry.Load3(offset + 12));
        output.uv = asfloat(effectGeometry.Load2(offset + 24));
        vertex.xz = rotate_particle(vertex.xz, particle.trailMiddle.w);
        normal.xz = rotate_particle(normal.xz, particle.trailMiddle.w);
        viewPosition.xyz += mul(float4(vertex * particle.size, 0.0), particleView).xyz;
        output.color.rgb *= 0.55 + 0.45 * saturate(dot(normal, normalize(float3(0.4, 0.8, 0.3))));
    }
    else if (particle.renderMode == k_meshMode)
    {
        const float3 vertices[] = {float3(-0.8, -0.6, -0.5), float3(0.8, -0.6, -0.5),
                                   float3(0.0, 0.9, 0.0), float3(0.0, -0.5, 0.85)};
        const uint indices[] = {0, 2, 1, 0, 3, 2, 1, 2, 3, 0, 1, 3};
        const uint faceStart = a_vertex - a_vertex % 3;
        const float3 p0 = vertices[indices[faceStart]];
        const float3 p1 = vertices[indices[faceStart + 1]];
        const float3 p2 = vertices[indices[faceStart + 2]];
        float3 vertex = vertices[indices[a_vertex]];
        float3 faceCenter = (p0 + p1 + p2) / 3.0;
        const float3 normal = normalize(cross(p1 - p0, p2 - p0));
        float3 outside = dot(faceCenter, normal) >= 0.0 ? normal : -normal;
        vertex.xz = rotate_particle(vertex.xz, particle.trailMiddle.w);
        faceCenter.xz = rotate_particle(faceCenter.xz, particle.trailMiddle.w);
        outside.xz = rotate_particle(outside.xz, particle.trailMiddle.w);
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
    else if (isStrand)
    {
        const float4 strand = asfloat(effectData.Load4(particle.settingsOffset + 64));
        const bool isBeam = particle.renderMode == k_beamMode;
        const float2 corner = corners[a_vertex % 6];
        const uint node = a_vertex / 6 + (corner.y > 0.0 ? 1u : 0u);
        const float progress = float(node) / shape.w;
        const float before = float(max(node, 1u) - 1u) / shape.w;
        const float after = float(min(node + 1u, shape.w)) / shape.w;
        const float4 p0 = mul(float4(particle_strand_position(particle, strand, before), 1.0), particleView);
        const float4 p1 = mul(float4(particle_strand_position(particle, strand, after), 1.0), particleView);
        // 透視投影後の前後節点の軸に直交する方向を使う。同じ節点では前後の区画が同じ断面を使う
        const float2 delta = p0.xy * p1.z - p1.xy * p0.z;
        const float squareLength = dot(delta, delta);
        const float2 side = squareLength > 1.0e-10 ?
            float2(delta.y, -delta.x) * rsqrt(squareLength) : float2(1.0, 0.0);
        viewPosition = mul(float4(particle_strand_position(particle, strand, progress), 1.0), particleView);
        const float halfWidth = particle.size * (isBeam ? 0.5 : 1.0) * lerp(1.0, strand.w, progress);
        viewPosition.xy += side * corner.x * halfWidth;
        output.uv = float2(corner.x * 0.5 + 0.5, progress);
        if (isBeam && strand.y == 0.0)
        {
            // 正面から見た直線ビームは端面を一度だけ表示し、分割数による加算の重複を防ぐ
            const float4 head = mul(float4(particle.position, 1.0), particleView);
            const float4 tail = mul(float4(particle.trailEnd.xyz, 1.0), particleView);
            const float2 axis = head.xy * tail.z - tail.xy * head.z;
            if (dot(axis, axis) <= 1.0e-10)
            {
                if (a_vertex >= 6)
                {
                    output.position = float4(2.0, 0.0, 0.0, 1.0);
                    return output;
                }
                const bool useTail = tail.z > head.z && tail.z < 0.0;
                viewPosition = useTail ? tail : head;
                viewPosition.xy += corner * particle.size * 0.5 * (useTail ? strand.w : 1.0);
                output.uv = corner * 0.5 + 0.5;
                output.renderMode = k_spriteMode;
            }
        }
    }
    else if (particle.renderMode == k_ringMode)
    {
        const float2 corner = corners[a_vertex];
        output.uv = corner * 0.5 + 0.5;
        const float outer = particle.trailEnd.w + particle.size * 0.5;
        const float2 offset = rotate_particle(corner, particle.trailMiddle.w) * outer;
        viewPosition.xyz += mul(float4(offset.x, 0.0, offset.y, 0.0), particleView).xyz;
        output.ringWidth = saturate(particle.size / max(outer, 1.0e-6));
    }
    else
    {
        const float2 corner = corners[a_vertex];
        viewPosition.xy += rotate_particle(corner, particle.trailMiddle.w) * particle.size;
        output.uv = corner * 0.5 + 0.5;
    }
    output.position = mul(viewPosition, particleProjection);
    // 片面の解析平面で上から見た床下だけを切る。カメラが水平面上・裏側なら粒子を隠さない
    const float eyeHeight = -dot(particleView[3].xyz, particleView[1].xyz);
    output.floorDistance = clipAtPreviewFloor != 0 && eyeHeight > 0.00001 ?
        dot(viewPosition.xyz, particleView[1].xyz) + eyeHeight : 1.0;
    output.textureIndex = particle.textureIndex;
    output.blendMode = particle.blendMode;
    return output;
}

Texture2D<float4> sceneBaseColor : register(t1);
float3 decode_particle_srgb(float3 a_value);

float4 ps_particles(ParticlePixelInput a_input) : SV_Target0
{
    clip(a_input.color.a - 0.00001);
    const float2 surface = asfloat(effectData.Load2(a_input.settingsOffset + 80));
    const int2 pixel = int2(a_input.position.xy);
    float fade = 1;
    if (particle_has_depth())
    {
        const float depth = effectDepth.Load(int3(pixel, 0));
        clip(depth - a_input.position.z);
        if (surface.x > 0 && depth < 1)
        {
            // RH/ZO で非線形深度を View 空間の距離に戻す。カメラの近平面によらず同じ幅で消す
            const float2 viewDistances = particleProjection[3][2] /
                (float2(depth, a_input.position.z) + particleProjection[2][2]);
            fade = saturate((viewDistances.x - viewDistances.y) / surface.x);
        }
    }
    else if (surface.x > 0 && clipAtPreviewFloor != 0)
    {
        fade = saturate(a_input.floorDistance / surface.x);
    }
    const float2 centered = a_input.uv * 2.0 - 1.0;
    const float radius = saturate(1.0 - dot(centered, centered));
    const uint2 grid = effectData.Load2(a_input.settingsOffset + 16);
    const uint2 cell = uint2(a_input.frameIndex % grid.x, a_input.frameIndex / grid.x);
    float2 uv = (cell + saturate(a_input.uv)) / grid;
    if (a_input.textureIndex != 0 && any(grid > 1))
    {
        uint w, h;
        particleTextures[NonUniformResourceIndex(a_input.textureIndex)].GetDimensions(w, h);
        const float2 inset = min(0.5 / grid, 0.5 / float2(w, h));
        uv = clamp(uv, float2(cell) / grid + inset, float2(cell + 1) / grid - inset);
    }
    const float4 texel = a_input.textureIndex == 0 ? float4(1, 1, 1, 1) :
        particleTextures[NonUniformResourceIndex(a_input.textureIndex)].Sample(particleSampler, uv);
    float falloff = 1.0;
    if (a_input.renderMode == k_spriteMode)
    {
        falloff = lerp(radius * radius, radius * radius * radius, a_input.softness);
    }
    else if (a_input.renderMode == k_beamMode)
    {
        const float2 distance = 1.0 - abs(centered);
        const float2 width = max(fwidth(centered), 0.0001);
        falloff = smoothstep(0.0, max(a_input.softness, width.x), distance.x) *
                  smoothstep(0.0, width.y, distance.y);
    }
    else if (a_input.renderMode == k_ringMode)
    {
        const float radial = length(centered);
        const float halfWidth = 0.5 * a_input.ringWidth;
        const float distance = halfWidth - abs(radial - (1.0 - halfWidth));
        const float aa = max(0.0001, 0.5 * fwidth(radial));
        falloff = smoothstep(-aa, aa + halfWidth * a_input.softness, distance);
    }
    else if (a_input.renderMode != k_meshMode)
    {
        falloff = saturate(1.0 - abs(centered.x)) * (1.0 - a_input.uv.y);
    }
    const float coverage = a_input.color.a * texel.a * falloff * fade;
    float3 color = a_input.color.rgb * texel.rgb;
    if (surface.y > 0 && particle_has_depth())
    {
        // 読み書きの循環を避け、粒子を描く前の Scene 色だけを屈折させる
        const float2 normal = a_input.textureIndex == 0 ? centered : texel.rg * 2 - 1;
        const float2 offset = normal * surface.y * float(drawExtent.y) * 0.05;
        const int2 samplePixel = clamp(pixel + int2(round(offset)), 0, int2(drawExtent) - 1);
        const float3 refracted = decode_particle_srgb(sceneBaseColor.Load(int3(samplePixel, 0)).rgb);
        const float3 original = decode_particle_srgb(sceneBaseColor.Load(int3(pixel, 0)).rgb);
        color += refracted - original;
    }
    // 加算は発光色だけを足し、アルファ合成だけが手前から後方の色を減衰する
    return float4(color * coverage, a_input.blendMode == k_alphaBlend ? coverage : 0.0);
}

Texture2D<float4> particleAccumulation : register(t2);
cbuffer ParticleCompose : register(b2)
{
    uint hasBaseColor;
    float2 inverseViewport;
    uint composePadding;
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

#ifdef CUE_EFFECT_PREVIEW
cbuffer PreviewGrid : register(b3)
{
    row_major float4x4 inverseViewProjection;
    float3 backgroundColor;
    uint floorMode;
    float3 floorColor;
    float gridSpacing;
    float previewBloom;
    float ambient;
    uint pointLightCount;
    uint spotLightCount;
};

struct PreviewLight
{
    float3 positionOrDirection;
    float range;
    float3 color;
    float intensity;
};

StructuredBuffer<PreviewLight> previewLights : register(t4);

// 床の法線を +Y とし、Scene の局所光と同じ距離・角度の減衰を使う
float3 preview_floor_lighting(float3 a_world)
{
    float3 result = ambient;
    const uint count = pointLightCount + spotLightCount;
    for (uint index = 0; index < count; ++index)
    {
        const PreviewLight light = previewLights[index];
        const float3 offset = light.positionOrDirection - a_world;
        const float distance = length(offset);
        if (offset.y > 0.0 && distance > 0.0 && distance < light.range)
        {
            const float3 toLight = offset / distance;
            const float attenuation = 1.0 - distance / light.range;
            float factor = toLight.y * attenuation * attenuation;
            if (index >= pointLightCount)
            {
                const PreviewLight cone = previewLights[count + index - pointLightCount];
                factor *= smoothstep(cone.range, cone.color.x, dot(-toLight, cone.positionOrDirection));
            }
            result += light.color * (light.intensity * factor);
        }
    }
    return floorColor * result;
}

float3 preview_environment(float2 a_pixel)
{
    if (floorMode == 3)
    {
        return backgroundColor;
    }
    const float2 ndc = float2(a_pixel.x * inverseViewport.x * 2.0 - 1.0,
                               1.0 - a_pixel.y * inverseViewport.y * 2.0);
    const float4 nearH = mul(float4(ndc, 0.0, 1.0), inverseViewProjection);
    const float4 farH = mul(float4(ndc, 1.0, 1.0), inverseViewProjection);
    if (abs(nearH.w) < 0.00001 || abs(farH.w) < 0.00001)
    {
        return backgroundColor;
    }
    const float3 nearPosition = nearH.xyz / nearH.w;
    const float3 farPosition = farH.xyz / farH.w;
    const float3 ray = farPosition - nearPosition;
    if (abs(ray.y) < 0.00001 || (floorMode <= 1 && ray.y > 0.0))
    {
        return backgroundColor;
    }
    const float t = -nearPosition.y / ray.y;
    if (t < 0.0 || t > 1.0)
    {
        return backgroundColor;
    }
    const float3 world = nearPosition + ray * t;
    const float3 base = floorMode == 2 ? backgroundColor : preview_floor_lighting(world);
    // カメラを回しても地平線上に色の境界が残らないよう、浅い視線だけ背景へなじませる
    const float floorVisibility = smoothstep(0.0, 0.2, abs(ray.y) / max(length(ray), 0.0001));
    if (floorMode == 1)
    {
        return lerp(backgroundColor, base, floorVisibility);
    }
    const float2 grid = world.xz / gridSpacing;
    const float2 distanceToLine = abs(frac(grid + 0.5) - 0.5);
    const float2 pixelWidth = max(fwidth(grid), 0.0005);
    const float minor = 1.0 - saturate(min(distanceToLine.x / pixelWidth.x,
                                           distanceToLine.y / pixelWidth.y));
    // 5 マス単位で太くし、水平線付近では線を消してモアレを抑える
    const float2 majorDistance = abs(frac(grid * 0.2 + 0.5) - 0.5);
    const float major = 1.0 - saturate(min(majorDistance.x / (pixelWidth.x * 0.3),
                                           majorDistance.y / (pixelWidth.y * 0.3)));
    const float fade = saturate(1.0 - length(grid) / 40.0) * saturate(1.0 - max(pixelWidth.x, pixelWidth.y));
    float3 color = float3(0.055, 0.065, 0.075) * minor + float3(0.09, 0.10, 0.12) * major;
    const float xAxis = 1.0 - saturate(abs(grid.y) / pixelWidth.y);
    const float zAxis = 1.0 - saturate(abs(grid.x) / pixelWidth.x);
    color = lerp(color, float3(0.28, 0.055, 0.045), xAxis);
    color = lerp(color, float3(0.045, 0.11, 0.27), zAxis);
    return lerp(backgroundColor, base + color * fade, floorVisibility);
}

// Preview の線形蓄積から発光だけを拾う。床の軸やグリッドはにじませない
float3 preview_glow(int2 a_pixel)
{
    if (previewBloom == 0.0)
    {
        return 0.0;
    }
    const int2 lastPixel = int2(round(1.0 / inverseViewport)) - 1;
    const int pitch = max(1, int(round(lastPixel.y / 540.0)));
    float3 glow = 0.0;
    [unroll]
    for (int y = -2; y <= 2; ++y)
    {
        [unroll]
        for (int x = -2; x <= 2; ++x)
        {
            const int2 texel = clamp(a_pixel + int2(x, y) * pitch, 0, lastPixel);
            const float3 color = particleAccumulation.Load(int3(texel, 0)).rgb;
            const float weight = exp(-0.5 * float(x * x + y * y));
            glow += color * saturate(max(color.r, max(color.g, color.b)) - 0.75) * weight;
        }
    }
    return glow * (previewBloom / 6.17);
}
#endif

float4 ps_particle_compose(float4 a_position : SV_Position) : SV_Target0
{
    const int3 pixel = int3(int2(a_position.xy), 0);
    float4 accumulation = particleAccumulation.Load(pixel);
#ifdef CUE_EFFECT_PREVIEW
    const float3 base = preview_environment(a_position.xy);
    accumulation.rgb += preview_glow(pixel.xy);
#else
    const float3 base = decode_particle_srgb(sceneBaseColor.Load(pixel).rgb);
#endif
    return float4(encode_particle_srgb(base * (1.0 - saturate(accumulation.a)) + accumulation.rgb), 1.0);
}
