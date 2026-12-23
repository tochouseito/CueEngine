RWByteAddressBuffer g_output : register(u0);

[numthreads(1, 1, 1)] void cs_main(uint3 a_id : SV_DispatchThreadID) { g_output.Store(0, 0x12345678); }

// 各 View の先頭をずらし、Descriptor が指定した部分範囲から読み書きする
cbuffer ViewConstants : register(b0)
{
    uint g_addend;
};
StructuredBuffer<uint2> g_inputs : register(t0);

[numthreads(1, 1, 1)]
void cs_views(uint3 a_id : SV_DispatchThreadID)
{
    g_output.Store(0, g_inputs[a_id.x].y + g_addend);
}

    // 抽象 Context の Dispatch 経路を Resource Binding なしで検証する
    [numthreads(1, 1, 1)] void cs_empty_main(uint3 a_id : SV_DispatchThreadID)
{
}

// Root 0 を通常描画では CPU、間接描画では引数 Buffer が設定する
float4 vs_mesh(float3 a_position : POSITION) : SV_Position
{
    a_position.x += g_addend == 0 ? -0.5f : 0.5f;
    return float4(a_position, 1.0f);
}

float4 ps_mesh() : SV_Target
{
    return float4(0.0f, 1.0f, 0.0f, 1.0f);
}
