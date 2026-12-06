cbuffer DebugTransform : register(b0)
{
    row_major float4x4 transform;
};

// CPU 側の SceneDebugLine と同じ順序で保持する
struct DebugLine
{
    float3 start;
    float3 end;
    float4 color;
};

StructuredBuffer<DebugLine> lines : register(t0);
Texture2D<float> selectionMask : register(t1);

struct LineVertex
{
    float4 position : SV_Position;
    float4 color : COLOR0;
};

LineVertex vs_lines(uint vertexId : SV_VertexID)
{
    const DebugLine segment = lines[vertexId / 2];
    const float3 endpoint = (vertexId & 1) != 0 ? segment.end : segment.start;
    LineVertex output;
    output.position = mul(float4(endpoint, 1.0), transform);
    output.color = segment.color;
    return output;
}

float4 ps_lines(LineVertex input) : SV_Target0
{
    return input.color;
}

// 通常の Mesh と同じ Clip 座標で描き、隠れた面を Depth Test で除く
float4 vs_mask(float3 position : POSITION) : SV_Position
{
    return mul(float4(position, 1.0), transform);
}

float ps_mask() : SV_Target0
{
    return 1.0;
}

float4 vs_outline(uint vertexId : SV_VertexID) : SV_Position
{
    const float2 corner = float2((vertexId << 1) & 2, vertexId & 2);
    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 ps_outline(float4 position : SV_Position) : SV_Target0
{
    const int2 pixel = int2(position.xy);
    if (selectionMask.Load(int3(pixel, 0)) > 0.0)
    {
        discard;
    }

    // 選択 Mesh の可視 Mask の外周だけを 1 Pixel 幅で表示する
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (selectionMask.Load(int3(pixel + int2(x, y), 0)) > 0.0)
            {
                return float4(1.0, 0.65, 0.12, 1.0);
            }
        }
    }
    discard;
    return 0;
}
