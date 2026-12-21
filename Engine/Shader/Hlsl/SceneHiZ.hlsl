#if defined(CUE_HIZ_OCCLUDER)

cbuffer OccluderTransform : register(b0)
{
    uint hasGpuSelection;
    uint candidateIndex;
    uint expectedGroup;
    uint transformIndex;
};

struct TransformRecord
{
    row_major float4x4 worldViewProjection;
};

StructuredBuffer<uint> selectedGroups : register(t0);
StructuredBuffer<TransformRecord> transforms : register(t1);

float4 vs_occluder(float3 position : POSITION) : SV_Position
{
    // GPU が別の LOD を選んだ候補を Depth に入れると、手前にない形状で遮蔽してしまう
    [branch]
    if (hasGpuSelection != 0)
    {
        if (selectedGroups[candidateIndex] != expectedGroup)
        {
            return float4(2.0f, 0.0f, 0.0f, 1.0f);
        }
    }
    // 本描画と同じ WVP を参照し、GPU と CPU の丸めの違いで Depth の被覆が変わらないようにする
    return mul(float4(position, 1.0f), transforms[transformIndex].worldViewProjection);
}

#elif defined(CUE_HIZ_CULL)

struct Candidate
{
    uint transformIndex;
    uint groupIndex;
    uint materialId;
    float4 baseColorOverride;
};

struct TransformRecord
{
    row_major float4x4 worldViewProjection;
};

cbuffer VisibilityFrame : register(b0)
{
    uint width;
    uint height;
    uint candidateCount;
    uint levelCount;
    uint cellCount;
    uint useHistory;
};

cbuffer CellCamera : register(b1)
{
    row_major float4x4 cellViewProjection;
};

StructuredBuffer<float4> bounds : register(t1);
StructuredBuffer<Candidate> candidates : register(t2);
StructuredBuffer<TransformRecord> transforms : register(t3);
StructuredBuffer<float> depthPyramid : register(t4);
StructuredBuffer<float4> cellBounds : register(t5);
StructuredBuffer<uint> candidateCells : register(t6);
StructuredBuffer<uint> cellVisibility : register(t7);
struct WorldTransform
{
    row_major float4x4 world;
    float4 normalX;
    float4 normalY;
    float4 normalZ;
};
StructuredBuffer<WorldTransform> worlds : register(t8);
RWStructuredBuffer<uint> visibility : register(u1);
RWStructuredBuffer<uint> outputCells : register(u2);

#include "SceneHiZOcclusion.hlsli"

// 各区画の包絡球を同じ Hi-Z で判定する。候補が一つだけの区画は CPU がここから除外する。
[numthreads(64, 1, 1)]
void test_cells(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint cellIndex = dispatchThreadId.x;
    if (cellIndex < candidateCount)
    {
        outputCells[cellIndex] =
            hiz_is_occluded(cellBounds[cellIndex], cellViewProjection, uint2(width, height), levelCount, depthPyramid)
            ? 0u : 1u;
    }
}

// 現在の Bounds を前回のカメラで投影する。古い遮蔽は再検査の印にだけ使う
[numthreads(64, 1, 1)]
void test_previous(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint index = dispatchThreadId.x;
    if (index >= candidateCount)
    {
        return;
    }
    const float4 sphere = bounds[index];
    uint visible = 1;
    if (sphere.w > 0.0f)
    {
        const row_major float4x4 wvp = mul(worlds[candidates[index].transformIndex].world, cellViewProjection);
        visible = hiz_is_occluded(sphere, wvp, uint2(width, height), levelCount, depthPyramid) ? 0u : 1u;
    }
    visibility[index] = visible;
}

[numthreads(64, 1, 1)]
void test_visibility(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint candidateIndex = dispatchThreadId.x;
    if (candidateIndex >= candidateCount)
    {
        return;
    }

    // 前回可視だった候補は安全側に残す。遮蔽確定は常に今回の階層とカメラだけで行う
    [branch]
    if (useHistory != 0u)
    {
        if (visibility[candidateIndex] != 0u)
        {
            return;
        }
    }
    // 遮蔽物そのもの、選択オブジェクト、未検証の Bounds の半径は負なので描画を残す
    const float4 sphere = bounds[candidateIndex];
    visibility[candidateIndex] = 1;
    [branch]
    if (sphere.w > 0.0f)
    {
        [branch]
        if (cellCount != 0u)
        {
            const uint cell = candidateCells[candidateIndex];
            [branch]
            if (cell < cellCount)
            {
                if (cellVisibility[cell] == 0u)
                {
                    visibility[candidateIndex] = 0u;
                    return;
                }
            }
        }
        const row_major float4x4 transform = transforms[candidates[candidateIndex].transformIndex].worldViewProjection;
        visibility[candidateIndex] =
            hiz_is_occluded(sphere, transform, uint2(width, height), levelCount, depthPyramid) ? 0u : 1u;
    }
}

#else

cbuffer DepthReduction : register(b0)
{
    uint inputWidth;
    uint inputHeight;
    uint inputOffset;
    uint outputOffset;
};

Texture2D<float> sourceDepth : register(t0);
RWStructuredBuffer<float> depthPyramid : register(u0);
cbuffer PyramidCamera : register(b1)
{
    row_major float4x4 currentViewProjection;
};

// 8×8 の先頭段を同じグループ内でさらに 4×4、2×2、1×1 に縮約する
groupshared float groupDepth[8][8];

void store_levels(uint2 tile, uint2 size, float farthest)
{
    const uint2 local = tile % 8u;
    uint offset = outputOffset;
    groupDepth[local.y][local.x] = farthest;
    if (all(tile < size))
    {
        depthPyramid[offset + tile.y * size.x + tile.x] = farthest;
    }
    [unroll]
    for (uint stride = 1; stride <= 4; stride *= 2)
    {
        if (all(size == 1u))
        {
            break;
        }
        offset += size.x * size.y;
        size = (size + 1u) / 2u;
        tile /= 2u;
        // 各 2×2 の左上だけが読み書きする。無効領域の 1 も各段に伝播させる
        GroupMemoryBarrierWithGroupSync();
        if (all((local % (stride * 2u)) == 0u))
        {
            const float top = max(groupDepth[local.y][local.x], groupDepth[local.y][local.x + stride]);
            const float bottom = max(groupDepth[local.y + stride][local.x],
                                     groupDepth[local.y + stride][local.x + stride]);
            groupDepth[local.y][local.x] = max(top, bottom);
            if (all(tile < size))
            {
                depthPyramid[offset + tile.y * size.x + tile.x] = max(top, bottom);
            }
        }
    }
}

// 画素が欠ける端の Tile も保守的に扱い、Clear 深度の 1 を集約に含める
[numthreads(8, 8, 1)]
void build_tiles(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 inputSize = uint2(inputWidth, inputHeight);
    const uint2 outputSize = (inputSize + 3u) / 4u;
    const uint2 tile = dispatchThreadId.xy;
    // Build 時は入力が Texture なので inputOffset を履歴用の行列の書き出し位置に使う
    if (inputOffset != 0 && all(tile == 0u))
    {
        [unroll]
        for (uint index = 0; index < 16; ++index)
        {
            depthPyramid[inputOffset + index] = currentViewProjection[index / 4u][index % 4u];
        }
    }
    float farthest = 0.0f;
    [unroll]
    for (uint y = 0; y < 4; ++y)
    {
        [unroll]
        for (uint x = 0; x < 4; ++x)
        {
            const uint2 pixel = tile * 4u + uint2(x, y);
            const float depth = all(pixel < inputSize) ? sourceDepth.Load(int3(pixel, 0)) : 1.0f;
            farthest = max(farthest, isfinite(depth) ? depth : 1.0f);
        }
    }
    store_levels(tile, outputSize, farthest);
}

// 前グループが書いた段から最大 4 段を集約する。Dispatch 間の UAV Barrier は呼出側が記録する
[numthreads(8, 8, 1)]
void reduce_depth(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 inputSize = uint2(inputWidth, inputHeight);
    const uint2 outputSize = (inputSize + 1u) / 2u;
    const uint2 tile = dispatchThreadId.xy;
    float farthest = 0.0f;
    [unroll]
    for (uint y = 0; y < 2; ++y)
    {
        [unroll]
        for (uint x = 0; x < 2; ++x)
        {
            const uint2 input = tile * 2u + uint2(x, y);
            float depth = 1.0f;
            if (all(input < inputSize))
            {
                depth = depthPyramid[inputOffset + input.y * inputSize.x + input.x];
            }
            farthest = max(farthest, depth);
        }
    }
    store_levels(tile, outputSize, farthest);
}

#endif
