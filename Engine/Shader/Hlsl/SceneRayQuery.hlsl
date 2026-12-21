// DXR 1.1 対応機で静的な不透明三角形に対し、最も近い交点を一括検索する
struct SceneRay
{
    float3 origin;
    float minDistance;
    float3 direction;
    float maxDistance;
    uint mask;
};

RaytracingAccelerationStructure g_scene : register(t0);
StructuredBuffer<SceneRay> g_rays : register(t1);
RWStructuredBuffer<uint> g_instanceIds : register(u0);
cbuffer QuerySettings : register(b0)
{
    uint g_rayCount;
};

/// @brief Instance ID は 24 bit。非交差だけを全 bit 有効の特別値で区別する
[numthreads(64, 1, 1)]
void cs_main(uint3 a_id : SV_DispatchThreadID)
{
    if (a_id.x >= g_rayCount)
    {
        return;
    }
    SceneRay ray = g_rays[a_id.x];
    RayDesc desc;
    desc.Origin = ray.origin;
    desc.TMin = ray.minDistance;
    desc.Direction = ray.direction;
    desc.TMax = ray.maxDistance;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(g_scene, RAY_FLAG_NONE, ray.mask, desc);
    query.Proceed();
    uint result = 0xffffffffu;
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        result = query.CommittedInstanceID();
    }
    g_instanceIds[a_id.x] = result;
}
