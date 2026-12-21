// The instance and primitive offsets match RaySurface and RayTriangle.
// Shared by Forward, Deferred, the probe update and the reference tracer.
RaytracingAccelerationStructure rayScene : register(t75);
ByteAddressBuffer raySurfaces : register(t76);
StructuredBuffer<float4> rayWorld : register(t77);

struct ProbeLobe
{
    float4 irradiance;
    float2 moments;
    float2 padding;
};
StructuredBuffer<ProbeLobe> rayProbes : register(t78);
static const uint3 k_probeGrid = uint3(8, 4, 8);

struct SurfaceHit
{
    float distance;
    float3 normal;
    float3 base;
    float3 emission;
    float metallic;
    float roughness;
};

float2 ray_uv(uint face, float2 bary)
{
    float4 ab = asfloat(raySurfaces.Load4(face + 12));
    float2 c = asfloat(raySurfaces.Load2(face + 28));
    return ab.xy + (ab.zw - ab.xy) * bary.x + (c - ab.xy) * bary.y;
}

float4 ray_albedo(uint instance, uint primitive, float2 bary)
{
    uint head = instance * 56;
    uint2 data = raySurfaces.Load2(head);
    float4 color = asfloat(raySurfaces.Load4(head + 16));
    if (data.y != 0)
    {
        float2 coord = ray_uv(data.x + primitive * 36, bary);
        color *= materialTextures[NonUniformResourceIndex(data.y)].SampleLevel(materialSampler, coord, 0);
    }
    return color;
}

// Only masked instances enter the candidate loop. The same alpha test applies
// to visibility, nearest-hit and secondary rays, including off-screen objects.
SurfaceHit query_surface(float3 origin, float3 direction, float limit, bool anyHit)
{
    SurfaceHit result = (SurfaceHit)0;
    RayDesc ray = {origin, 0.0001, direction, max(0.0001, limit)};
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(rayScene, anyHit ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE, 0xff, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            uint instance = q.CandidateInstanceIndex();
            float alpha = ray_albedo(instance, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()).a;
            if (alpha >= asfloat(raySurfaces.Load(instance * 56 + 8)))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        result.distance = q.CommittedRayT();
        if (!anyHit)
        {
            uint instance = q.CommittedInstanceIndex();
            uint primitive = q.CommittedPrimitiveIndex();
            uint head = instance * 56;
            float3 local = asfloat(raySurfaces.Load3(raySurfaces.Load(head) + primitive * 36));
            float3 n = mul(local, (float3x3)q.CommittedWorldToObject3x4());
            n *= rsqrt(max(dot(n, n), 1e-30));
            result.normal = dot(direction, n) > 0 ? -n : n;
            result.base = ray_albedo(instance, primitive, q.CommittedTriangleBarycentrics()).rgb;
            result.metallic = asfloat(raySurfaces.Load(head + 12));
            float4 layer = asfloat(raySurfaces.Load4(head + 32));
            result.emission = layer.rgb;
            result.roughness = layer.w;
            uint2 maps = raySurfaces.Load2(head + 48);
            float2 coord = ray_uv(raySurfaces.Load(head) + primitive * 36, q.CommittedTriangleBarycentrics());
            if (maps.x != 0)
            {
                result.emission *= materialTextures[NonUniformResourceIndex(maps.x)].SampleLevel(materialSampler, coord, 0).rgb;
            }
            if (maps.y != 0)
            {
                float2 mr = materialTextures[NonUniformResourceIndex(maps.y)].SampleLevel(materialSampler, coord, 0).bg;
                result.metallic *= mr.x;
                result.roughness *= mr.y;
            }
        }
    }
    return result;
}

bool light_blocked(uint lightIndex, float3 pos, float3 normal, float3 toLight, float distance)
{
    if (rayWorld[8 + 4 * lightIndex].y == 0 || distance <= 0.001)
    {
        return false;
    }
    float3 bias = dot(normal, toLight) >= 0 ? normal : -normal;
    return query_surface(pos + bias * 0.0005, toLight, distance - 0.0005, true).distance > 0;
}

// Occlusion applies to indirect energy, never to emissive or direct light.
float ray_ambient_visibility(float3 position, float3 n)
{
    float3 axis = abs(n.y) > 0.95 ? float3(1, 0, 0) : float3(0, 1, 0);
    float3 x = normalize(cross(axis, n));
    float3 y = cross(n, x);
    float blocked = 0;
    // Filter the visibility in a small tangent disk. Farther occluders fade
    // before the ray limit instead of appearing at full strength in one step.
    bool filtered = rayWorld[3].w != 0;
    uint samples = filtered ? 8 : 4;
    [loop]
    for (uint i = 0; i < samples; ++i)
    {
        float angle = 6.283185307 * i / samples;
        float3 tangent = cos(angle) * x + sin(angle) * y;
        float3 dir = normalize(n + tangent);
        float3 origin = position + n * 0.0005 + (filtered ? 0.01 * tangent : 0);
        float distance = query_surface(origin, dir, 2, true).distance;
        if (distance > 0)
        {
            blocked += filtered ? 1 - smoothstep(0.5, 2.0, distance) : 1;
        }
    }
    return 1 - 0.6 * blocked / samples;
}

uint probe_index(uint3 cell)
{
    return (cell.z * k_probeGrid.y + cell.y) * k_probeGrid.x + cell.x;
}

float3 probe_position(uint index)
{
    uint3 cell = uint3(index % 8, (index / 8) % 4, index / 32);
    return rayWorld[0].xyz + (float3(cell) - 0.5 * (k_probeGrid - 1)) * rayWorld[0].w;
}

float3 probe_radiance(uint index, float3 normal)
{
    float3 color = 0;
    [unroll]
    for (uint axis = 0; axis < 3; ++axis)
    {
        uint face = axis * 2 + (normal[axis] < 0 ? 1 : 0);
        color += normal[axis] * normal[axis] * rayProbes[index * 6 + face].irradiance.rgb;
    }
    return color;
}

// Trilinear interpolation with directional distance moments. Reject probes
// behind walls before normalizing weights, then fade at the volume boundary.
float3 probe_lighting(float3 pos, float3 normal)
{
    float spacing = rayWorld[0].w;
    float3 grid = (pos - rayWorld[0].xyz) / spacing + 0.5 * (k_probeGrid - 1);
    float3 border = min(grid, k_probeGrid - 1 - grid);
    float fade = saturate(1 + min(border.x, min(border.y, border.z)));
    if (fade <= 0)
    {
        return 0;
    }
    grid = clamp(grid, 0, k_probeGrid - 1);
    uint3 base = min(uint3(grid), k_probeGrid - 2);
    float3 fraction = grid - base;
    float weightSum = 0;
    float3 total = 0;
    [loop]
    for (uint corner = 0; corner < 8; ++corner)
    {
        uint3 offset = uint3(corner, corner >> 1, corner >> 2) & 1;
        uint index = probe_index(base + offset);
        float3 delta = pos + normal * (spacing * 0.04) - probe_position(index);
        float dist = max(length(delta), 0.00001);
        float3 dir = delta / dist;
        float2 moments = 0;
        [unroll]
        for (uint axis = 0; axis < 3; ++axis)
        {
            uint face = axis * 2 + (dir[axis] < 0 ? 1 : 0);
            moments += dir[axis] * dir[axis] * rayProbes[index * 6 + face].moments;
        }
        float variance = max(moments.y - moments.x * moments.x, 0.0001 * spacing * spacing);
        float gap = max(dist - moments.x, 0);
        float visibility = variance / (variance + gap * gap);
        float3 w = lerp(1 - fraction, fraction, float3(offset));
        float weight = w.x * w.y * w.z * saturate(0.5 - 0.5 * dot(normal, dir));
        weight *= visibility * visibility * visibility;
        total += weight * probe_radiance(index, normal);
        weightSum += weight;
    }
    return total * (fade * rayWorld[1].w / max(weightSum, 0.01));
}
