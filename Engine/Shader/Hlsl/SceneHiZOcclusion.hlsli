#ifndef CUE_SCENE_HIZ_OCCLUSION
#define CUE_SCENE_HIZ_OCCLUSION

static const float k_floatEpsilon = 1.192092896e-7f;
static const float k_depthMargin = 32.0f * k_floatEpsilon;

// Round Clip bounds outward and keep geometry that crosses the near or far plane.
bool project_corner(float3 position, row_major float4x4 transform, out float3 ndc, out float3 error)
{
    ndc = 0.0f;
    error = 0.0f;
    const float4 local = float4(position, 1.0f);
    const float4 clip = mul(local, transform);
    const float4 magnitude = mul(abs(local), abs(transform));
    const float4 clipError = (16.0f * k_floatEpsilon) * magnitude + (8.0f * 1.175494351e-38f);
    const float safeW = clip.w - clipError.w;
    if (!all(isfinite(clip)) || !all(isfinite(clipError)) || safeW <= 0.0f ||
        clip.z <= clipError.z || clip.z + clipError.z >= safeW)
    {
        return false;
    }
    ndc = clip.xyz / clip.w;
    error = (clipError.xyz + abs(ndc) * clipError.w) / safeW + (4.0f * k_floatEpsilon) * (1.0f + abs(ndc));
    return all(isfinite(ndc)) && all(isfinite(error));
}

// Return true only if every sample that can cover the sphere lies in front of it.
bool hiz_is_occluded(float4 sphere, row_major float4x4 transform, uint2 a_size, uint a_levelCount,
                     StructuredBuffer<float> a_depthPyramid, uint a_offset = 0u)
{
    if (!(sphere.w > 0.0f) || !all(isfinite(sphere)) || any(a_size == 0u) || a_levelCount == 0)
    {
        return false;
    }
    const float2 viewport = float2(a_size.x, a_size.y);
    // Include rounding error from expanding the stored sphere into corners.
    const float3 radius = sphere.w + (8.0f * k_floatEpsilon) * (abs(sphere.xyz) + sphere.w);
    float2 lower = viewport;
    float2 upper = 0.0f;
    float nearest = 1.0f;
    [unroll]
    for (uint corner = 0; corner < 8; ++corner)
    {
        const float3 cornerSigns = float3((corner & 1u) != 0 ? 1.0f : -1.0f,
                                          (corner & 2u) != 0 ? 1.0f : -1.0f,
                                          (corner & 4u) != 0 ? 1.0f : -1.0f);
        float3 ndc;
        float3 error;
        if (!project_corner(sphere.xyz + cornerSigns * radius, transform, ndc, error))
        {
            return false;
        }
        const float2 pixel = (0.5f + ndc.xy * float2(0.5f, -0.5f)) * viewport;
        const float2 pixelMargin = 1.0f + error.xy * (0.5f * viewport);
        lower = min(lower, pixel - pixelMargin);
        upper = max(upper, pixel + pixelMargin);
        nearest = min(nearest, ndc.z - error.z - k_depthMargin);
    }

    // Keep geometry at the viewport edge and avoid converting invalid coordinates to tile indices.
    if (any(!isfinite(lower)) || any(!isfinite(upper)) || any(lower < 0.0f) || any(upper >= viewport) ||
        any(lower >= upper) || nearest <= 0.0f)
    {
        return false;
    }

    uint2 levelSize = (uint2(a_size.x, a_size.y) + 3u) / 4u;
    uint2 first = uint2(lower / 4.0f);
    uint2 last = uint2(upper / 4.0f);
    uint offset = a_offset;
    for (uint level = 1; level < a_levelCount && any(last - first > 1u); ++level)
    {
        offset += levelSize.x * levelSize.y;
        levelSize = (levelSize + 1u) / 2u;
        first /= 2u;
        last /= 2u;
    }
    if (any(last >= levelSize) || any(last - first > 1u))
    {
        return false;
    }

    // Use the farthest depth across every tile overlapped by the rectangle.
    const float maximumDepth = max(
        max(a_depthPyramid[offset + first.y * levelSize.x + first.x],
            a_depthPyramid[offset + first.y * levelSize.x + last.x]),
        max(a_depthPyramid[offset + last.y * levelSize.x + first.x],
            a_depthPyramid[offset + last.y * levelSize.x + last.x]));
    return isfinite(maximumDepth) && nearest > maximumDepth;
}

#endif
