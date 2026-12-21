#ifndef CUE_COLOR_ENCODING
#define CUE_COLOR_ENCODING

// Preserve extended sRGB highlights in FP16. Legacy UNORM targets clamp on store.
float3 encode_srgb(float3 a_color)
{
    const float3 color = clamp(a_color, 0.0, 65504.0);
    return lerp(color * 12.92, 1.055 * pow(color, 1.0 / 2.4) - 0.055, step(0.0031308, color));
}

#endif
