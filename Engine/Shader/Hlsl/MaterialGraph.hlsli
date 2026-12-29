#ifndef CUE_MATERIAL_GRAPH
#define CUE_MATERIAL_GRAPH

// Keep the edge cases identical to the standalone Cook shader.
float4 graph_smooth(float4 lo, float4 hi, float4 x)
{
    float4 span = hi - lo;
    float4 t = saturate((x - lo) / select(span == 0, 1.0, span));
    return select(span == 0, step(lo, x), t * t * (3.0 - 2.0 * t));
}
float4 graph_power(float4 x, float4 exponent)
{
    return select(exponent == 0, 1.0, select(x <= 0, 0.0, pow(max(x, 1e-20), exponent)));
}
float4 graph_rotate(float2 uv, float2 pivot, float angle)
{
    float s, c;
    sincos(angle, s, c);
    float2 d = uv - pivot;
    return float4(pivot + float2(c * d.x - s * d.y, s * d.x + c * d.y), 0, 0);
}

// The opacity subgraph is emitted first. Auxiliary passes stop at its output.
struct MaterialGraphValues
{
    float3 color;
    float2 metalRoughness;
    float3 emission;
    float alpha;
};

void run_material_graph(MaterialRecord a_material, float2 a_uv, float2 a_dx, float2 a_dy,
                        float3 a_worldPosition, float3 a_normal, float3 a_view, bool a_coverageOnly,
                        inout MaterialGraphValues a_surface)
{
    const uint start = (a_material.textureLevels >> 8) * 16u;
    if (start == 0u)
    {
        return;
    }
    const uint2 header = materialData.Load2(start);
    const uint length = min(header.x, 32u);
    const uint opacity = header.y;
    if (a_coverageOnly && opacity >= length)
    {
        return;
    }
    const uint count = a_coverageOnly ? opacity + 1u : length;
    const uint slots[7] = {a_material.textureIndex, max(a_material.metallicRoughnessBinding, 1u) - 1u,
        a_material.normalTexture, a_material.occlusionTexture, a_material.emissiveTexture,
        a_material.anisotropyTexture, a_material.coatNormalTexture};
    float4 values[32];
    [loop]
    for (uint i = 0u; i < count; ++i)
    {
        const uint address = start + (i + 1u) * 32u;
        const uint4 op = materialData.Load4(address);
        float4 result = 0;
        switch (op.x)
        {
        case 0u: result = asfloat(materialData.Load4(address + 16u)); break;
        case 1u:
        {
            const float2 uv = op.z == 0xffffffffu ? a_uv : values[op.z].xy;
            const uint slot = slots[op.y];
            float2 dx = a_dx;
            float2 dy = a_dy;
#ifndef CUE_SCENE_DIRECT_HEAP
            // Pixel passes can recover the footprint after UV scaling and rotation.
            if (op.z != 0xffffffffu)
            {
                dx = ddx(uv);
                dy = ddy(uv);
            }
#endif
            result = slot == 0u ? 1.0 : sample_surface_texture(slot, uv, dx, dy);
            break;
        }
        case 2u: result = float4(a_uv, 0, 0); break;
        case 3u: result = material_graph_time().xxxx; break;
        case 4u: result = float4(a_worldPosition, 0); break;
        case 5u: result = float4(a_normal, 0); break;
        case 6u: result = values[op.y] + values[op.z]; break;
        case 7u: result = values[op.y] - values[op.z]; break;
        case 8u: result = values[op.y] * values[op.z]; break;
        case 9u: result = lerp(values[op.y], values[op.z], values[op.w]); break;
        case 10u: result = saturate(values[op.y]); break;
        case 11u: result = sin(values[op.y]); break;
        case 12u: result = 1.0 - values[op.y]; break;
        case 13u: result = abs(values[op.y]); break;
        case 14u: result = frac(values[op.y]); break;
        case 15u: result = dot(values[op.y].xyz, values[op.z].xyz).xxxx; break;
        case 16u: result = values[op.y][op.z].xxxx; break;
        case 17u: result = pow(1.0 - saturate(dot(a_normal, a_view)), 5.0).xxxx; break;
        // IDs 18..20 are authoring-only. Keep asset opcodes stable.
        case 21u: result = graph_smooth(values[op.y], values[op.z], values[op.w]); break;
        case 22u: result = graph_power(values[op.y], values[op.z]); break;
        case 23u: result = float4(values[op.y].xy + values[op.z].xy * values[op.w].x, 0, 0); break;
        case 24u: result = graph_rotate(values[op.y].xy, values[op.z].xy, values[op.w].x); break;
        case 25u: result = float4(values[op.y].xy * values[op.z].xy + values[op.w].xy, 0, 0); break;
        }
        values[i] = all(isfinite(result)) ? result : 0.0;
    }

    if (opacity < count)
    {
        a_surface.alpha = saturate(values[opacity].x);
    }
    if (a_coverageOnly)
    {
        return;
    }
    const uint4 outputs = materialData.Load4(start + 16u);
    if (outputs.x < count)
    {
        a_surface.color = saturate(values[outputs.x].rgb);
    }
    if (outputs.y < count)
    {
        a_surface.metalRoughness.x = saturate(values[outputs.y].x);
    }
    if (outputs.z < count)
    {
        a_surface.metalRoughness.y = saturate(values[outputs.z].x);
    }
    if (outputs.w < count)
    {
        a_surface.emission = max(0.0, values[outputs.w].rgb);
    }
}

// A connected opacity replaces the sampled alpha. The object tint remains a multiplier.
void clip_material_coverage(MaterialRecord a_material, float a_factor, float2 a_uv, float2 a_dx, float2 a_dy)
{
    if (a_material.alphaMode == 0)
    {
        return;
    }
    MaterialGraphValues surface = (MaterialGraphValues)0;
    surface.alpha = a_material.textureIndex == 0 ? 1.0 :
        sample_surface_texture(a_material.textureIndex, a_uv, a_dx, a_dy).a;
    run_material_graph(a_material, a_uv, a_dx, a_dy, 0.0, 0.0, 0.0, true, surface);
    clip(a_factor * surface.alpha - (a_material.alphaMode == 1 ? a_material.alphaCutoff : 1.0e-6));
}

#endif
