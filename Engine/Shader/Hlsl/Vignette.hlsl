// FullscreenTriangle の出力と同じ Register に TEXCOORD0 を配置する
float4 ps_main(float4 a_position : SV_Position, float2 a_uv : TEXCOORD0) : SV_Target0
{
    // 正規化した View 座標を使い、解像度に依存せず中央から四隅へ暗くする
    const float2 offset = a_uv * 2.0 - 1.0;
    const float opacity = 0.4 * smoothstep(0.2, 2.0, dot(offset, offset));
    return float4(0.0, 0.0, 0.0, opacity);
}
