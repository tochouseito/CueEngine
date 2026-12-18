struct TransformRecord
{
    row_major float4x4 worldViewProjection;
};

struct LightingTransform
{
    row_major float4x4 world;
    float4 normalX;
    float4 normalY;
    float4 normalZ;
};

struct Candidate
{
    uint transformIndex;
    uint groupIndex;
    uint materialId;
    float4 baseColorOverride;
};

struct GpuSelectionRecord
{
    float4 objectBounds;
    float4 sectionBounds;
    uint4 lodGroups;
    float4 distances;
    float4 errors;
    uint flags;
    uint3 padding;
};

cbuffer SelectionFrame : register(b0)
{
    uint candidateCount;
    uint width;
    uint height;
    uint selectionFlags;
    float lodBias;
};

cbuffer TransformFrame : register(b1)
{
    row_major float4x4 view;
    row_major float4x4 projection;
    uint transformCount;
};

StructuredBuffer<TransformRecord> transforms : register(t0);
StructuredBuffer<Candidate> candidates : register(t1);
StructuredBuffer<GpuSelectionRecord> selection : register(t2);
StructuredBuffer<LightingTransform> worldTransforms : register(t3);
RWStructuredBuffer<uint> chosenGroups : register(u0);
RWStructuredBuffer<TransformRecord> viewTransforms : register(u1);

static const uint k_invalidGroup = 0xffffffffu;
static const uint k_cullObject = 1u;
static const uint k_cullSection = 2u;
static const uint k_distanceLod = 4u;
static const uint k_automaticLod = 8u;
static const uint k_screenEdgeLod = 1u;
static const uint k_lodLevels = 4u;
static const uint k_maxScreenEdgeLod = 2u;
static const float k_floatEpsilon = 1.192092896e-7f;

// View 固有の合成行列を Object ごとに一度作り、可視判定と描画で共有する
[numthreads(64, 1, 1)]
void build_scene_transforms(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint transformIndex = dispatchThreadId.x;
    if (transformIndex >= transformCount)
    {
        return;
    }

    // CPU 経路と行列積の順序と丸めをそろえて、同深度に近い面や LOD の境界を維持する
    precise float4x4 worldView = mul(worldTransforms[transformIndex].world, view);
    precise float4x4 worldViewProjection = mul(worldView, projection);
    TransformRecord transform;
    transform.worldViewProjection = worldViewProjection;
    viewTransforms[transformIndex] = transform;
}

float4 matrix_column(row_major float4x4 matrix, uint index)
{
    return float4(matrix[0][index], matrix[1][index], matrix[2][index], matrix[3][index]);
}

// 頂点 Shader の Float 演算と Bounds の格納丸めを見込み、平面から離れた球だけを除く
bool outside_plane(float4 center, float radius, float4 plane, float4 magnitude)
{
    const float4 extent = float4(abs(center.xyz) + radius, 1.0f);
    const float separation = -dot(plane, center) - (24.0f * k_floatEpsilon) * dot(magnitude, extent);
    return isfinite(separation) && separation > radius * length(plane.xyz);
}

bool outside_frustum(float4 sphere, float4 x, float4 y, float4 z, float4 w)
{
    if (!all(isfinite(sphere)) || sphere.w < 0.0f)
    {
        return false;
    }
    const float4 center = float4(sphere.xyz, 1.0f);
    const float4 magnitudeX = abs(w) + abs(x);
    const float4 magnitudeY = abs(w) + abs(y);
    return outside_plane(center, sphere.w, w + x, magnitudeX) ||
           outside_plane(center, sphere.w, w - x, magnitudeX) ||
           outside_plane(center, sphere.w, w + y, magnitudeY) ||
           outside_plane(center, sphere.w, w - y, magnitudeY) ||
           outside_plane(center, sphere.w, z, abs(z)) ||
           outside_plane(center, sphere.w, w - z, abs(w) + abs(z));
}

// 画面端補正では近面に交差する球と、すでに十分粗い LOD の選択を維持する
uint with_screen_edge_bias(GpuSelectionRecord record, uint baseLod, float4 clip, float4 norms)
{
    if ((selectionFlags & k_screenEdgeLod) == 0 || baseLod >= k_maxScreenEdgeLod || !(clip.w > 0.0f))
    {
        return baseLod;
    }
    const float ndcRadius = length(clip.xy) / clip.w;
    const float radius = record.sectionBounds.w;
    if (!(ndcRadius >= 0.6f) || !(clip.z > radius * norms.z) || !(clip.w > radius * norms.w))
    {
        return baseLod;
    }
    const float projectedRadius = radius * norms.y / clip.w;
    const uint bias = ndcRadius >= 0.9f && projectedRadius < 0.35f ? 2u : 1u;
    for (uint level = min(baseLod + bias, k_maxScreenEdgeLod); level > baseLod; --level)
    {
        if (record.lodGroups[level - 1] != k_invalidGroup)
        {
            return level;
        }
    }
    return baseLod;
}

// 距離を指定した段は Clip W、既定の自動 LOD は Bounds の最も近い位置での画素誤差を使う
uint select_lod(GpuSelectionRecord record, float4 clip, float4 norms)
{
    if ((record.flags & k_distanceLod) != 0)
    {
        for (uint level = k_lodLevels; level > 0; --level)
        {
            const uint index = level - 1;
            if (record.lodGroups[index] != k_invalidGroup && clip.w >= record.distances[index])
            {
                return with_screen_edge_bias(record, level, clip, norms);
            }
        }
        return with_screen_edge_bias(record, 0, clip, norms);
    }

    const float radius = record.sectionBounds.w;
    const float minW = clip.w - radius * norms.w;
    const float minZ = clip.z - radius * norms.z;
    if (!(minW > 0.0f) || !(minZ > 0.0f))
    {
        return 0;
    }
    const float limit = 1.25f * exp2(clamp(lodBias, -4.0f, 4.0f));
    const float2 maxNdc = (abs(clip.xy) + radius * norms.xy) / minW;
    for (uint level = k_lodLevels; level > 0; --level)
    {
        const uint index = level - 1;
        if (record.lodGroups[index] == k_invalidGroup)
        {
            continue;
        }
        const float error = record.errors[index];
        const float adjustedW = minW - error * norms.w;
        if (!(adjustedW > 0.0f) || !(minZ > error * norms.z))
        {
            continue;
        }
        const float2 pixels = error * (norms.xy + maxNdc * norms.w) / adjustedW * float2(width, height) * 0.5f;
        if (all(pixels <= limit))
        {
            return with_screen_edge_bias(record, level, clip, norms);
        }
    }
    return with_screen_edge_bias(record, 0, clip, norms);
}

// 候補番号は維持し、選択した描画 Group を間接描画の集計と散布で共有する
[numthreads(64, 1, 1)]
void select_scene_visibility(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint candidateIndex = dispatchThreadId.x;
    if (candidateIndex >= candidateCount)
    {
        return;
    }

    const Candidate candidate = candidates[candidateIndex];
    const GpuSelectionRecord record = selection[candidate.groupIndex];
    chosenGroups[candidateIndex] = candidate.groupIndex;
    if (record.flags == 0)
    {
        return;
    }

    const row_major float4x4 transform = transforms[candidate.transformIndex].worldViewProjection;
    const float4 x = matrix_column(transform, 0);
    const float4 y = matrix_column(transform, 1);
    const float4 z = matrix_column(transform, 2);
    const float4 w = matrix_column(transform, 3);
    if (((record.flags & k_cullObject) != 0 && outside_frustum(record.objectBounds, x, y, z, w)) ||
        ((record.flags & k_cullSection) != 0 &&
         ((record.flags & k_cullObject) == 0 || any(record.sectionBounds != record.objectBounds)) &&
         outside_frustum(record.sectionBounds, x, y, z, w)))
    {
        chosenGroups[candidateIndex] = k_invalidGroup;
        return;
    }
    if ((record.flags & (k_distanceLod | k_automaticLod)) == 0 || width == 0 || height == 0 ||
        !isfinite(lodBias) || !all(isfinite(record.sectionBounds)) || record.sectionBounds.w < 0.0f)
    {
        return;
    }

    const float4 clip = mul(float4(record.sectionBounds.xyz, 1.0f), transform);
    const float4 norms = float4(length(x.xyz), length(y.xyz), length(z.xyz), length(w.xyz));
    if (!all(isfinite(clip)) || !all(isfinite(norms)))
    {
        return;
    }
    const uint level = select_lod(record, clip, norms);
    if (level != 0)
    {
        chosenGroups[candidateIndex] = record.lodGroups[level - 1];
    }
}
