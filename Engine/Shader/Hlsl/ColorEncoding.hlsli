#ifndef CUE_COLOR_ENCODING
#define CUE_COLOR_ENCODING

// Scene color is an SDR UNORM render target containing sRGB-encoded RGB.
float3 encode_srgb(float3 a_color)
{
    const float3 color = saturate(a_color);
    return lerp(color * 12.92, 1.055 * pow(color, 1.0 / 2.4) - 0.055, step(0.0031308, color));
}

#endif
