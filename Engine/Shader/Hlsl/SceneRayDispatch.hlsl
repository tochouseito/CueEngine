// DXR 1.0 用の検索。SceneRayQuery.hlsl と同じ距離・Mask・Instance ID の規約で処理する
struct SceneRay
{
    float3 origin;
    float minDistance;
    float3 direction;
    float maxDistance;
    uint mask;
};

struct RayPayload
{
    uint instanceId;
};

RaytracingAccelerationStructure g_scene : register(t0);
StructuredBuffer<SceneRay> g_rays : register(t1);
RWStructuredBuffer<uint> g_instanceIds : register(u0);
cbuffer QuerySettings : register(b0)
{
    uint g_rayCount;
};

/// @brief 三角形だけを含む加速構造に対して一件の最近接検索を行う
[shader("raygeneration")]
void RayGen()
{
    const uint index = DispatchRaysIndex().x;
    if (index >= g_rayCount)
    {
        return;
    }
    const SceneRay ray = g_rays[index];
    RayDesc desc;
    desc.Origin = ray.origin;
    desc.TMin = ray.minDistance;
    desc.Direction = ray.direction;
    desc.TMax = ray.maxDistance;
    RayPayload payload = {0xffffffffu};
    TraceRay(g_scene, RAY_FLAG_FORCE_OPAQUE, ray.mask, 0, 1, 0, desc, payload);
    g_instanceIds[index] = payload.instanceId;
}

/// @brief ヒットしなかった場合だけ 24 bit の ID と衝突しない無効値を返す
[shader("miss")]
void Miss(inout RayPayload a_payload)
{
    a_payload.instanceId = 0xffffffffu;
}

/// @brief 同じ BLAS の複数配置を区別するため TLAS が保持する ID を返す
[shader("closesthit")]
void ClosestHit(inout RayPayload a_payload, BuiltInTriangleIntersectionAttributes a_attributes)
{
    a_payload.instanceId = InstanceID();
}
