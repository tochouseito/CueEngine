struct TransformRecord
{
    row_major float4x4 worldViewProjection;
};

struct Candidate
{
    uint transformIndex;
    uint groupIndex;
    uint materialId;
    // StaticMesh と共有する描画候補のレコード幅を維持する
    float4 baseColorOverride;
};

struct MeshRange
{
    uint indexCount;
    uint firstIndex;
    int baseVertex;
    uint pageAndIndexFormat;
};

struct Page
{
    uint firstGroup;
    uint groupCount;
    uint firstCommand;
};

struct Batch
{
    uint count;
    uint instanceStart;
    uint written;
};

// Command Signature の Root Constant と DRAW_INDEXED に対応する 24 Byte のレコード
struct IndirectDraw
{
    uint instanceStart;
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int baseVertex;
    uint firstInstance;
};

// Root Constants 5 個と DISPATCH_MESH を連続して格納する
struct IndirectMeshDispatch
{
    uint instanceStart;
    uint firstMeshlet;
    uint meshletCount;
    int baseVertex;
    uint instanceCount;
    uint3 groups;
};

cbuffer FrameCounts : register(b0)
{
    uint candidateCount;
    uint groupCount;
    uint pageCount;
    uint cullsMeshletsOnGpu;
    uint usesHiZVisibility;
    uint usesGpuSelection;
    uint captureStatistics;
    uint reserved;
    float4 nearSplits;
    float4 farSplits;
};

StructuredBuffer<TransformRecord> transforms : register(t0);
StructuredBuffer<Candidate> candidates : register(t1);
StructuredBuffer<MeshRange> meshes : register(t2);
StructuredBuffer<Page> pages : register(t3);
StructuredBuffer<Batch> filledBatches : register(t4);
StructuredBuffer<uint2> meshletRanges : register(t5);
StructuredBuffer<uint> hiZVisibility : register(t6);
StructuredBuffer<uint> chosenGroups : register(t7);
RWStructuredBuffer<Batch> batches : register(u0);
RWStructuredBuffer<uint> instanceIndices : register(u1);
RWStructuredBuffer<IndirectDraw> commands : register(u2);
RWByteAddressBuffer commandCounts : register(u3);
RWStructuredBuffer<IndirectMeshDispatch> meshCommands : register(u4);
RWByteAddressBuffer meshCommandCounts : register(u5);

static const uint k_depthBinCount = 8;
static const uint k_invalidGroup = 0xffffffffu;

// 不透明描画の順序付けに使う。画面外やカメラ後方の候補もバッチへ入れる
uint batch_index(Candidate candidate, uint group)
{
    const float4 center = transforms[candidate.transformIndex].worldViewProjection[3];
    // W は透視投影前のカメラ奥行き。Page、LOD、Material の区画内だけを並べ替える
    if (nearSplits.x > 0.0f)
    {
        const uint4 nearBins = uint4(center.w >= nearSplits);
        const uint3 farBins = uint3(center.w >= farSplits.xyz);
        return group * k_depthBinCount + nearBins.x + nearBins.y + nearBins.z + nearBins.w +
               farBins.x + farBins.y + farBins.z;
    }
    const float depth = center.w > 0.0f ? saturate(center.z / center.w) : 0.0f;
    const uint depthBin = min((uint)(depth * k_depthBinCount), k_depthBinCount - 1);
    return group * k_depthBinCount + depthBin;
}

// 集計と散布で同じ可視性と LOD を使い、候補番号は描画コマンドから引けるよう維持する
uint visible_group(uint index, Candidate candidate)
{
    [branch]
    if (usesHiZVisibility != 0)
    {
        if (hiZVisibility[index] == 0)
        {
            return k_invalidGroup;
        }
    }
    [branch]
    if (usesGpuSelection != 0)
    {
        return chosenGroups[index];
    }
    return candidate.groupIndex;
}

// 直前の GPU 枠の結果が現在のバッチに残らないよう、使用範囲を初期化する
[numthreads(64, 1, 1)]
void reset_batches(uint3 threadId : SV_DispatchThreadID)
{
    if (threadId.x < groupCount * k_depthBinCount)
    {
        batches[threadId.x] = (Batch)0;
    }
}

// 同じ Mesh・Material・深度区分に属するインスタンス数を数える
[numthreads(64, 1, 1)]
void count_batches(uint3 threadId : SV_DispatchThreadID)
{
    if (threadId.x < candidateCount)
    {
        const Candidate candidate = candidates[threadId.x];
        const uint group = visible_group(threadId.x, candidate);
        if (group != k_invalidGroup)
        {
            InterlockedAdd(batches[batch_index(candidate, group)].count, 1);
        }
    }
}

// Page ごとの連続領域を手前の深度区分から割り当て、散布先を確定する
[numthreads(64, 1, 1)]
void prefix_batches(uint3 threadId : SV_DispatchThreadID)
{
    if (threadId.x >= pageCount)
    {
        return;
    }
    const Page page = pages[threadId.x];
    uint nextInstance = page.firstCommand;
    for (uint depthBin = 0; depthBin < k_depthBinCount; ++depthBin)
    {
        const uint end = (page.firstGroup + page.groupCount) * k_depthBinCount;
        for (uint batch = page.firstGroup * k_depthBinCount + depthBin;
             batch < end; batch += k_depthBinCount)
        {
            batches[batch].instanceStart = nextInstance;
            nextInstance += batches[batch].count;
        }
    }
}

// 頂点 Shader が SV_InstanceID で引けるよう、候補番号をバッチの連続範囲へ置く
[numthreads(64, 1, 1)]
void fill_batches(uint3 threadId : SV_DispatchThreadID)
{
    if (threadId.x < candidateCount)
    {
        const Candidate candidate = candidates[threadId.x];
        const uint group = visible_group(threadId.x, candidate);
        if (group == k_invalidGroup)
        {
            return;
        }
        const uint batch = batch_index(candidate, group);
        uint offset;
        InterlockedAdd(batches[batch].written, 1, offset);
        instanceIndices[batches[batch].instanceStart + offset] = threadId.x;
    }
}

// 空でない Batch を二つの Command Signature のいずれかへ振り分ける
void emit_page_commands(uint a_pageIndex, bool a_usesMeshShader)
{
    if (a_pageIndex >= pageCount)
    {
        return;
    }
    const Page page = pages[a_pageIndex];
    uint count = 0;
    uint meshCount = 0;
    uint3 totals = 0;
    for (uint depthBin = 0; depthBin < k_depthBinCount; ++depthBin)
    {
        const uint end = (page.firstGroup + page.groupCount) * k_depthBinCount;
        for (uint index = page.firstGroup * k_depthBinCount + depthBin;
             index < end; index += k_depthBinCount)
        {
            const Batch batch = filledBatches[index];
            if (batch.count > 0)
            {
                const uint groupIndex = index / k_depthBinCount;
                const MeshRange mesh = meshes[groupIndex];
                if (captureStatistics != 0)
                {
                    totals.x += batch.count;
                    const uint faces = mesh.indexCount / 3u;
                    totals.z = faces > (0xffffffffu - totals.z) / batch.count
                        ? 0xffffffffu : totals.z + faces * batch.count;
                }
                if (a_usesMeshShader)
                {
                    const uint2 range = meshletRanges[groupIndex];
                    // Grid 上限を超える Batch は Indexed Draw に残す
                    if (range.y != 0 && batch.count <= (1024u * 4095u) / max(range.y, 1u))
                    {
                        const uint groups = batch.count * range.y;
                        if (captureStatistics != 0)
                        {
                            totals.y = groups > 0xffffffffu - totals.y ? 0xffffffffu : totals.y + groups;
                        }
                        IndirectMeshDispatch command;
                        command.instanceStart = batch.instanceStart;
                        command.firstMeshlet = range.x;
                        command.meshletCount = range.y;
                        command.baseVertex = mesh.baseVertex;
                        command.instanceCount = batch.count;
                        command.groups = groups <= 65535u ? uint3(groups, 1u, 1u)
                                                          : uint3(1024u, (groups + 1023u) / 1024u, 1u);
                        if (cullsMeshletsOnGpu != 0)
                        {
                            // 1 AS Group が 64 Meshlet を判定する
                            command.groups = uint3((groups + 63u) / 64u, 1u, 1u);
                        }
                        meshCommands[page.firstCommand + meshCount] = command;
                        ++meshCount;
                        continue;
                    }
                }
                IndirectDraw draw;
                draw.instanceStart = batch.instanceStart;
                draw.indexCount = mesh.indexCount;
                draw.instanceCount = batch.count;
                draw.firstIndex = mesh.firstIndex;
                draw.baseVertex = mesh.baseVertex;
                draw.firstInstance = 0;
                commands[page.firstCommand + count] = draw;
                ++count;
            }
        }
    }
    commandCounts.Store(a_pageIndex * 4, count);
    if (captureStatistics != 0)
    {
        // 先頭のページ別コマンド数は既存の ExecuteIndirect のまま、末尾に統計を並べる
        commandCounts.Store4((pageCount + 4u * a_pageIndex) * 4u, uint4(totals, count + meshCount));
    }
    if (a_usesMeshShader)
    {
        meshCommandCounts.Store(a_pageIndex * 4, meshCount);
    }
}

[numthreads(64, 1, 1)]
void emit_commands(uint3 threadId : SV_DispatchThreadID)
{
    emit_page_commands(threadId.x, false);
}

[numthreads(64, 1, 1)]
void emit_mesh_commands(uint3 threadId : SV_DispatchThreadID)
{
    emit_page_commands(threadId.x, true);
}
