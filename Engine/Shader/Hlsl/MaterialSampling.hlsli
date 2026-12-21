#ifndef CUE_MATERIAL_SAMPLING
#define CUE_MATERIAL_SAMPLING

// Keep s0 linear for environment lookups with an explicit mip level.
SamplerState materialSampler : register(s0);
SamplerState materialPoint : register(s1);
SamplerState materialAnisotropic2 : register(s2);
SamplerState materialAnisotropic4 : register(s3);
SamplerState materialAnisotropic8 : register(s4);
SamplerState materialAnisotropic16 : register(s5);

// Static samplers have fixed bindings. Select one uniformly per draw, with
// gradients computed by the caller even for visibility-buffer reconstruction.
float4 sample_material(Texture2D<float4> source, uint filterIndex, float2 uv, float2 uvDx, float2 uvDy)
{
    [branch]
    switch (filterIndex)
    {
    case 1: return source.SampleGrad(materialPoint, uv, uvDx, uvDy);
    case 2: return source.SampleGrad(materialAnisotropic2, uv, uvDx, uvDy);
    case 3: return source.SampleGrad(materialAnisotropic4, uv, uvDx, uvDy);
    case 4: return source.SampleGrad(materialAnisotropic8, uv, uvDx, uvDy);
    case 5: return source.SampleGrad(materialAnisotropic16, uv, uvDx, uvDy);
    default: return source.SampleGrad(materialSampler, uv, uvDx, uvDy);
    }
}

#endif
