#ifndef CUE_DEFERRED_GBUFFER_HLSLI
#define CUE_DEFERRED_GBUFFER_HLSLI

// Classic のラスタライズと将来の Modern の Visibility 解決で同じレイアウトを使う
struct GBufferOutput
{
    float4 baseMetallic : SV_Target0;
    float4 normalRoughnessModel : SV_Target1;
    float4 emissionOcclusion : SV_Target2;
    float4 surfaceLayers : SV_Target3;
    float4 tangentCoat : SV_Target4;
    float4 sheen : SV_Target5;
#ifdef CUE_SCENE_MOTION
    float4 motion : SV_Target6;
#endif
};

static const float k_gbufferEmpty = 0.0;
static const float k_gbufferDiffuse = 1.0;
static const float k_gbufferPbr = 2.0;

// 八面体エンコードで折り返す際、各軸の符号を +1 または -1 にする
float2 gbuffer_normal_sign(float2 a_value)
{
    return float2(a_value.x < 0.0 ? -1.0 : 1.0, a_value.y < 0.0 ? -1.0 : 1.0);
}

float2 encode_gbuffer_normal(float3 a_normal)
{
    const float normalLengthSquared = dot(a_normal, a_normal);
    if (normalLengthSquared <= 0.0 || !isfinite(normalLengthSquared))
    {
        // 変換後の法線が退化した面は、環境光だけを受ける値として保存する
        return float2(2.0, 2.0);
    }
    const float3 projected = a_normal / dot(abs(a_normal), float3(1.0, 1.0, 1.0));
    return projected.z < 0.0 ? (1.0 - abs(projected.yx)) * gbuffer_normal_sign(projected.xy) : projected.xy;
}

float3 decode_gbuffer_normal(float2 a_encoded)
{
    if (any(abs(a_encoded) > 1.0))
    {
        return 0.0;
    }
    float3 normal = float3(a_encoded, 1.0 - abs(a_encoded.x) - abs(a_encoded.y));
    if (normal.z < 0.0)
    {
        normal.xy = (1.0 - abs(normal.yx)) * gbuffer_normal_sign(normal.xy);
    }
    return normalize(normal);
}

// 線形の Material 値を保存する。Shading Model が 0 の Pixel は描画されていない
GBufferOutput pack_gbuffer(float3 a_baseColor, float2 a_metallicRoughness, float3 a_normal, bool a_usesPbr)
{
    GBufferOutput output = (GBufferOutput)0;
    output.emissionOcclusion.a = 1.0;
    output.baseMetallic = float4(a_baseColor, a_metallicRoughness.x);
    output.normalRoughnessModel = float4(encode_gbuffer_normal(a_normal), a_metallicRoughness.y,
                                        a_usesPbr ? k_gbufferPbr : k_gbufferDiffuse);
    return output;
}

#endif
