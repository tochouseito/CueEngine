#ifndef CUE_MATERIAL_COVERAGE
#define CUE_MATERIAL_COVERAGE

#include "MaterialRecord.hlsli"
#include "MaterialSampling.hlsli"

// SceneDebug and shadow draws use the same frame-local table as the main pass.
cbuffer CoverageDraw : register(b1)
{
    float alphaFactor;
    uint materialId;
    uint textureFilter;
    float materialTime;
};

#ifndef CUE_SCENE_TEXTURE_COUNT
#define CUE_SCENE_TEXTURE_COUNT 128
#endif
Texture2D<float4> materialTextures[CUE_SCENE_TEXTURE_COUNT - 1] : register(t0, space1);

float4 sample_surface_texture(uint slot, float2 uv, float2 dx, float2 dy)
{
    return sample_material(materialTextures[NonUniformResourceIndex(slot)], textureFilter, uv, dx, dy);
}

float material_graph_time()
{
    return materialTime;
}

#include "MaterialGraph.hlsli"

void test_coverage(float2 uv)
{
    if (materialId != 0)
    {
        clip_material_coverage(load_material(materialId), alphaFactor, uv, ddx(uv), ddy(uv));
    }
}

#endif
