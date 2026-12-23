#include "StaticMesh.hlsl"
#include "SceneHiZOcclusion.hlsli"

struct Meshlet
{
    uint vertexOffset;
    uint triangleOffset;
    uint vertexCount;
    uint triangleCount;
};

StructuredBuffer<Meshlet> meshlets : register(t4);
StructuredBuffer<uint> meshletIndices : register(t5);
RWByteAddressBuffer meshletOutput : register(u0);
ByteAddressBuffer pagePositions : register(t7);
ByteAddressBuffer pageNormals : register(t8);
ByteAddressBuffer pageUvs : register(t9);
StructuredBuffer<float4> meshletBounds : register(t10);
StructuredBuffer<float4> meshletCones : register(t11);
StructuredBuffer<float4> meshletLocalEyes : register(t12);
StructuredBuffer<float> meshletDepthPyramid : register(t13);
StructuredBuffer<float4> meshletOcclusionCandidates : register(t14);

// 同じ Page と描画区画のインスタンスを一度に起動し、個々の Meshlet 用の Command を省く
cbuffer MeshDispatch : register(b4)
{
    uint meshInstanceStart;
    uint meshletStart;
    uint meshletCount;
    uint baseVertex;
    uint meshInstanceCount;
};

cbuffer MeshletCull : register(b5)
{
    uint meshletDimensionsAndFlags;
    uint meshletDepthLayout;
};

// GPU の上限 16384 を含めて各辺を 14 bit で復元する
uint2 meshlet_viewport()
{
    return (uint2(meshletDimensionsAndFlags, meshletDimensionsAndFlags >> 14u) & 0x3fffu) + 1u;
}

// Asset 側の Meshlet 分割と出力上限を揃える
static const uint k_meshletVertices = 64;
static const uint k_meshletTriangles = 124;
#ifdef CUE_MESH_TRIANGLE_CULL
// 面カリングでは Group 内の各 Lane が頂点 1 つの射影座標を共有する
static const uint k_meshShaderThreads = k_meshletVertices;
#else
// 通常描画では出力上限を保ち、32 Thread が頂点と面を分担する
static const uint k_meshShaderThreads = 32;
#endif
static const uint k_meshDispatchWidth = 1024;
static const uint k_meshletCullThreads = 64;
static const uint k_meshletCullFrustum = 1u;
static const uint k_meshletCullNormalCone = 2u;
static const uint k_meshletCullOcclusion = 4u;
static const uint k_meshletCaptureOutput = 8u;

struct MeshletPayload
{
    uint workIndices[k_meshletCullThreads];
};

groupshared MeshletPayload g_meshletPayload;
groupshared uint g_visibleMasks[2];
groupshared uint g_retryMasks[2];
groupshared uint g_retryLanes[k_meshletCullThreads];

// 前回の深度の末尾には、その深度を生成した View の行列が行優先で入る
float4x4 previous_projection(uint a_offset)
{
    float4x4 projection;
    [unroll]
    for (uint index = 0; index < 16; ++index)
    {
        projection[index / 4u][index % 4u] = meshletDepthPyramid[a_offset * 2u - 16u + index];
    }
    return projection;
}

// 頂点の Clip 座標と同じ行列から平面を取り、Mesh の Local 空間で球の射影半径を求める
bool is_outside_clip_plane(float4 a_sphere, float4 a_firstColumn, float4 a_secondColumn)
{
    const float4 plane = a_firstColumn + a_secondColumn;
    const float4 center = float4(a_sphere.xyz, 1.0);
    const float distance = dot(plane, center);
    [branch]
    if (!(distance < 0.0) || all(abs(plane.xyz) < 1.0e-18))
    {
        // 球の中心が内側にある場合と、法線長が Float で過小評価される場合は残す
        return false;
    }
    const float extent = a_sphere.w * length(plane.xyz);
    // 平面の各項が相殺する場合も、元の列の大きさで丸め誤差の余裕を求める
    const float4 localExtent = float4(abs(a_sphere.xyz) + a_sphere.w, 1.0);
    const float magnitude = dot(abs(a_firstColumn) + abs(a_secondColumn), localExtent);
    const float tolerance = (32.0 * 1.1920928955078125e-7) * magnitude;
    const float limit = extent + tolerance;
    return all(isfinite(float2(distance, limit))) && distance < -limit;
}

// WVP の列を使うことで非一様 Scale や反転の球に別の World 半径を割り当てなくてよい
bool is_meshlet_visible(float4 a_sphere, float4x4 a_wvp)
{
    if (a_sphere.w < 0.0 || !all(isfinite(a_sphere)))
    {
        // 有限の球を格納できなかった場合は安全側で描画する
        return true;
    }
    const float4 clip = mul(float4(a_sphere.xyz, 1.0), a_wvp);
    [branch]
    if (!all(isfinite(clip)) || (all(abs(clip.xy) <= clip.w) && 0.0 <= clip.z && clip.z <= clip.w))
    {
        // 中心だけで可視と判断できる Meshlet では六つの平面に対する半径の計算を省く
        return true;
    }
    const float4 x = float4(a_wvp[0].x, a_wvp[1].x, a_wvp[2].x, a_wvp[3].x);
    const float4 y = float4(a_wvp[0].y, a_wvp[1].y, a_wvp[2].y, a_wvp[3].y);
    const float4 z = float4(a_wvp[0].z, a_wvp[1].z, a_wvp[2].z, a_wvp[3].z);
    const float4 w = float4(a_wvp[0].w, a_wvp[1].w, a_wvp[2].w, a_wvp[3].w);
    return !(is_outside_clip_plane(a_sphere, w, x) ||
             is_outside_clip_plane(a_sphere, w, -x) ||
             is_outside_clip_plane(a_sphere, w, y) ||
             is_outside_clip_plane(a_sphere, w, -y) ||
             is_outside_clip_plane(a_sphere, z, 0.0) ||
             is_outside_clip_plane(a_sphere, w, -z));
}

// Local 空間で球内の全 Triangle が裏向きと保証できる場合だけ、透視投影の描画を省く
bool is_meshlet_back_facing(float4 a_sphere, float4 a_cone, float4 a_eye)
{
    if (!all(isfinite(a_sphere)) || !all(isfinite(a_cone)) || !all(isfinite(a_eye)) ||
        a_sphere.w < 0.0 || a_eye.w < 0.0 || a_cone.w < 0.0 || a_cone.w >= 1.0)
    {
        // 有効な球・コーン・視点を用意できない場合は描画を残す
        return false;
    }

    const float3 eyeToCenter = a_sphere.xyz - a_eye.xyz;
    const float axisDistance = dot(a_cone.xyz, eyeToCenter);
    [branch]
    if (!(axisDistance > 0.0))
    {
        return false;
    }

    const float distance = length(eyeToCenter);
    const float radius = a_sphere.w + a_eye.w;
    // 視点の Local 変換誤差と、球中心との差分が Float で相殺する場合の誤差を含める
    const float magnitude = dot(abs(a_cone.xyz), abs(a_sphere.xyz) + abs(a_eye.xyz)) + distance + radius;
    const float tolerance = (32.0 * 1.1920928955078125e-7) * max(magnitude, 1.0e-30);
    const float limit = a_cone.w * distance + radius + tolerance;
    return all(isfinite(float2(axisDistance, limit))) && distance > radius && axisDistance > limit;
}

[numthreads(k_meshletCullThreads, 1, 1)]
void as_frustum(uint3 a_group : SV_GroupID, uint a_lane : SV_GroupIndex)
{
    const uint2 viewport = meshlet_viewport();
    const uint meshletCullFlags = meshletDimensionsAndFlags >> 28u;
    const uint levelCount = meshletDepthLayout & 31u;
    const uint historyOffset = meshletDepthLayout >> 5u;
    if (a_lane < 2)
    {
        g_visibleMasks[a_lane] = 0;
        g_retryMasks[a_lane] = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint work = a_group.x * k_meshletCullThreads + a_lane;
    const uint workCount = meshletCount * meshInstanceCount;
    const uint word = a_lane / 32;
    const uint bit = 1u << (a_lane % 32);
    [branch]
    if (work < workCount)
    {
        const uint instance = work / meshletCount;
        const uint candidateIndex = instanceIndices[meshInstanceStart + instance];
        const Candidate candidate = candidates[candidateIndex];
        const uint meshletIndex = meshletStart + work % meshletCount;
        const float4 sphere = meshletBounds[meshletIndex];
        bool isVisible = true;
        [branch]
        if ((meshletCullFlags & k_meshletCullFrustum) != 0)
        {
            isVisible = is_meshlet_visible(sphere, transforms[candidate.transformIndex].worldViewProjection);
        }
        [branch]
        if (isVisible && (meshletCullFlags & k_meshletCullNormalCone) != 0)
        {
            isVisible = !is_meshlet_back_facing(sphere, meshletCones[meshletIndex],
                                               meshletLocalEyes[candidate.transformIndex]);
        }
        [branch]
        if (isVisible && (meshletCullFlags & k_meshletCullOcclusion) != 0)
        {
            [branch]
            if (meshletOcclusionCandidates[candidateIndex].w > 0.0f)
            {
                // 選択中と Depth 作成に参加した候補を残し、他の Meshlet だけを同じ View の階層で判定する
                if (historyOffset == 0u)
                {
                    isVisible = !hiz_is_occluded(sphere, transforms[candidate.transformIndex].worldViewProjection,
                        viewport, levelCount, meshletDepthPyramid);
                }
                else
                {
                    const float4x4 previousWvp = mul(lightingTransforms[candidate.transformIndex].world,
                                                     previous_projection(historyOffset));
                    if (hiz_is_occluded(sphere, previousWvp, viewport, levelCount, meshletDepthPyramid, historyOffset))
                    {
                        // 履歴で遮蔽されたものを、直接描画するものとは排他的に再判定へ回す
                        isVisible = false;
                        InterlockedOr(g_retryMasks[word], bit);
                    }
                }
            }
        }
        if (isVisible)
        {
            InterlockedOr(g_visibleMasks[word], bit);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    [branch]
    if (historyOffset != 0u)
    {
        const uint retryMask = g_retryMasks[word];
        if ((retryMask & bit) != 0u)
        {
            const uint prefix = (word == 0 ? 0 : countbits(g_retryMasks[0])) + countbits(retryMask & (bit - 1u));
            g_retryLanes[prefix] = a_lane;
        }
        GroupMemoryBarrierWithGroupSync();
        // 圧縮した候補を先頭 Lane から投入し、可視に戻った ID を元の順序へ戻す
        if (a_lane < countbits(g_retryMasks[0]) + countbits(g_retryMasks[1]))
        {
            const uint lane = g_retryLanes[a_lane];
            const uint retryWork = a_group.x * k_meshletCullThreads + lane;
            const uint candidateIndex = instanceIndices[meshInstanceStart + retryWork / meshletCount];
            const uint transformIndex = candidates[candidateIndex].transformIndex;
            const float4 sphere = meshletBounds[meshletStart + retryWork % meshletCount];
            if (!hiz_is_occluded(sphere, transforms[transformIndex].worldViewProjection, viewport,
                                 levelCount, meshletDepthPyramid))
            {
                InterlockedOr(g_visibleMasks[lane / 32u], 1u << (lane % 32u));
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    const uint mask = g_visibleMasks[word];
    if ((mask & bit) != 0)
    {
        // Atomic の実行順に関係なく、可視 ID を Lane 順に詰める
        const uint prefix = (word == 0 ? 0 : countbits(g_visibleMasks[0])) + countbits(mask & (bit - 1u));
        g_meshletPayload.workIndices[prefix] = work;
    }
    // Hi-Z の再判定を含む最終結果を Group ごとに一度だけ加算する
    const uint visibleCount = countbits(g_visibleMasks[0]) + countbits(g_visibleMasks[1]);
    if ((meshletCullFlags & k_meshletCaptureOutput) != 0 && a_lane == 0 && visibleCount != 0)
    {
        // SM 6.5 でも 64 bit の件数を保持できるよう、下位の桁上がりだけを上位へ反映する
        uint previous;
        meshletOutput.InterlockedAdd(0, visibleCount, previous);
        if (previous > 0xffffffffu - visibleCount)
        {
            meshletOutput.InterlockedAdd(4, 1u);
        }
    }
    // DispatchMesh の同期で Payload を公開する。可視数が 0 の Group も全 Lane が到達する
    DispatchMesh(visibleCount, 1, 1, g_meshletPayload);
}

#ifdef CUE_MESH_TRIANGLE_CULL
// Viewport の射影範囲外の値を使い、Clip 面にかかる頂点を判定から外す
static const float k_unprojectedPosition = 65536.0;
groupshared float2 g_screenPositions[k_meshletVertices];
groupshared uint g_keptTriangles[4];
groupshared uint g_usedVertices[2];

float2 project_for_facing(float4 a_clip, float2 a_viewportHalf)
{
    const float clipMargin = a_clip.w * (1.0 / 65536.0);
    if (all(a_viewportHalf > 0.0) && all(isfinite(a_clip)) && a_clip.w > 1.0e-12 &&
        all(abs(a_clip.xy) < a_clip.w - clipMargin) && a_clip.z > clipMargin && a_clip.z < a_clip.w - clipMargin)
    {
        return (a_clip.xy / a_clip.w) * a_viewportHalf;
    }
    return k_unprojectedPosition;
}

bool is_triangle_back_facing(uint3 a_indices)
{
    const float2 p0 = g_screenPositions[a_indices.x];
    const float2 p1 = g_screenPositions[a_indices.y];
    const float2 p2 = g_screenPositions[a_indices.z];
    if (p0.x == k_unprojectedPosition || p1.x == k_unprojectedPosition || p2.x == k_unprojectedPosition)
    {
        // Clip 後に Rasterizer が作る頂点の向きはここでは判定しない
        return false;
    }

    // NDC と同じ Y 向きで計算するため、反時計回りの表面は正の符号になる
    const float2 e0 = p1 - p0;
    const float2 e1 = p2 - p0;
    const float2 terms = float2(e0.x * e1.y, e0.y * e1.x);
    const float area = terms.x - terms.y;
    // 二頂点間の差分に対し、Viewport 変換と D3D の 8-bit Subpixel 丸めより広い誤差を見込む
    const float edgeTolerance = 0.125;
    const float2 edgeMagnitude = abs(e0) + abs(e1);
    const float areaTolerance = edgeTolerance * (edgeMagnitude.x + edgeMagnitude.y + 2.0 * edgeTolerance) +
        (8.0 * 1.1920928955078125e-7) * (abs(terms.x) + abs(terms.y));
    return area < -areaTolerance;
}

uint compact_vertex_index(uint a_vertex, uint2 a_mask)
{
    const uint bit = 1u << (a_vertex % 32);
    return a_vertex < 32 ? countbits(a_mask.x & (bit - 1u)) :
        countbits(a_mask.x) + countbits(a_mask.y & (bit - 1u));
}
#endif

// 直接起動と可視 Meshlet の起動で頂点属性と Triangle の復元方法を共通にする
void emit_meshlet(uint a_work, uint a_lane, out MeshPixelInput a_vertices[k_meshletVertices],
                  out uint3 a_triangles[k_meshletTriangles])
{
    // 大きな Grid の最終行は、範囲内の Meshlet を参照して明示的に出力を 0 にする
    const uint meshletStride = max(meshletCount, 1u);
    const uint workCount = meshletCount * meshInstanceCount;
    const uint safeGroup = min(a_work, max(workCount, 1u) - 1u);
    const uint instance = safeGroup / meshletStride;
    const bool isActive = a_work < workCount;
    // AS による圧縮後も Dispatch 番号ではなく、モデル内の元の Meshlet を色分けする
    const uint meshletIndex = meshletStart + safeGroup % meshletStride;
    const Meshlet meshlet = meshlets[meshletIndex];
#ifdef CUE_MESH_TRIANGLE_CULL
    Candidate candidate = (Candidate)0;
    uint candidateIndex = 0;
    uint vertex = 0;
    float3 position = 0.0;
    float4 clip = 0.0;
    if (isActive && a_lane < meshlet.vertexCount)
    {
        candidateIndex = instanceIndices[meshInstanceStart + instance];
        candidate = candidates[candidateIndex];
        vertex = baseVertex + meshletIndices[meshlet.vertexOffset + a_lane];
        position = asfloat(pagePositions.Load3(vertex * 12));
        clip = mul(float4(position, 1.0), transforms[candidate.transformIndex].worldViewProjection);
        const float2 viewportHalf = float2(meshlet_viewport()) * 0.5;
        g_screenPositions[a_lane] = project_for_facing(clip, viewportHalf);
    }
    if (a_lane < 4)
    {
        g_keptTriangles[a_lane] = 0;
    }
    if (a_lane < 2)
    {
        g_usedVertices[a_lane] = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    uint3 localIndices[2];
#ifndef CUE_MESH_TRIANGLE_SHARED_MASKS
    uint2 usedVertices = 0;
    uint4 keptTriangles = 0;
#endif
    const uint word = a_lane / 32;
    const uint bit = 1u << (a_lane % 32);
    [unroll]
    for (uint slot = 0; slot < 2; ++slot)
    {
        localIndices[slot] = 0;
        const uint index = a_lane + slot * k_meshletVertices;
        if (isActive && index < meshlet.triangleCount)
        {
            const uint packed = meshletIndices[meshlet.triangleOffset + index];
            const uint3 indices = uint3(packed, packed >> 8, packed >> 16) & 0xffu;
            localIndices[slot] = indices;
            if (!is_triangle_back_facing(indices))
            {
#ifdef CUE_MESH_TRIANGLE_SHARED_MASKS
                // Wave Intrinsic が無い GPU では Group の Mask へ直接反映する
                InterlockedOr(g_keptTriangles[word + slot * 2], bit);
#else
                keptTriangles[word + slot * 2] = bit;
#endif
                [unroll]
                for (uint corner = 0; corner < 3; ++corner)
                {
                    const uint localVertex = indices[corner];
#ifdef CUE_MESH_TRIANGLE_SHARED_MASKS
                    InterlockedOr(g_usedVertices[localVertex / 32], 1u << (localVertex % 32));
#else
                    usedVertices[localVertex / 32] |= 1u << (localVertex % 32);
#endif
                }
            }
        }
    }

#ifndef CUE_MESH_TRIANGLE_SHARED_MASKS
    // Wave 内で重複する頂点参照をまとめ、Group 共有メモリへの Atomic を減らす
    const uint4 waveTriangles = WaveActiveBitOr(keptTriangles);
    const uint2 waveVertices = WaveActiveBitOr(usedVertices);
    if (WaveIsFirstLane())
    {
        [unroll]
        for (uint triangleWord = 0; triangleWord < 4; ++triangleWord)
        {
            InterlockedOr(g_keptTriangles[triangleWord], waveTriangles[triangleWord]);
        }
        InterlockedOr(g_usedVertices[0], waveVertices.x);
        InterlockedOr(g_usedVertices[1], waveVertices.y);
    }
#endif
    GroupMemoryBarrierWithGroupSync();

    const uint2 vertexMask = uint2(g_usedVertices[0], g_usedVertices[1]);
    const uint4 triangleMask = uint4(g_keptTriangles[0], g_keptTriangles[1], g_keptTriangles[2], g_keptTriangles[3]);
    const uint4 triangleCounts = countbits(triangleMask);
    const uint vertexCount = countbits(vertexMask.x) + countbits(vertexMask.y);
    const uint triangleCount = triangleCounts.x + triangleCounts.y + triangleCounts.z + triangleCounts.w;
    SetMeshOutputCounts(vertexCount, triangleCount);

    // 採用した面の頂点に対してだけ法線・UV の読み込みと World 属性の計算を行う
    if ((vertexMask[word] & bit) != 0)
    {
        VertexInput input;
        input.position = position;
        input.normal = asfloat(pageNormals.Load3(vertex * 12));
        input.uv = asfloat(pageUvs.Load2(vertex * 8));
        a_vertices[compact_vertex_index(a_lane, vertexMask)] =
            make_mesh_pixel_input(transform_vertex_with_clip(input, candidate, clip), candidateIndex, meshletIndex);
    }

    // 元の面の順序と各面の頂点順を保ち、出力頂点の詰め直しに合わせて Index を引き直す
    const uint4 triangleBases = uint4(0, triangleCounts.x, triangleCounts.x + triangleCounts.y,
                                      triangleCounts.x + triangleCounts.y + triangleCounts.z);
    [unroll]
    for (uint slot = 0; slot < 2; ++slot)
    {
        const uint triangleWord = word + slot * 2;
        const uint mask = triangleMask[triangleWord];
        if ((mask & bit) != 0)
        {
            const uint index = triangleBases[triangleWord] + countbits(mask & (bit - 1u));
            const uint3 indices = localIndices[slot];
            a_triangles[index] = uint3(compact_vertex_index(indices.x, vertexMask),
                                       compact_vertex_index(indices.y, vertexMask),
                                       compact_vertex_index(indices.z, vertexMask));
        }
    }
#else
    SetMeshOutputCounts(isActive ? meshlet.vertexCount : 0u, isActive ? meshlet.triangleCount : 0u);
    if (!isActive)
    {
        return;
    }
    for (uint index = a_lane; index < meshlet.vertexCount; index += k_meshShaderThreads)
    {
        const uint candidateIndex = instanceIndices[meshInstanceStart + instance];
        const Candidate candidate = candidates[candidateIndex];
        const uint vertex = baseVertex + meshletIndices[meshlet.vertexOffset + index];
        VertexInput input;
        input.position = asfloat(pagePositions.Load3(vertex * 12));
        input.normal = asfloat(pageNormals.Load3(vertex * 12));
        input.uv = asfloat(pageUvs.Load2(vertex * 8));
        a_vertices[index] = make_mesh_pixel_input(transform_vertex(input, candidate), candidateIndex, meshletIndex);
    }
    for (uint index = a_lane; index < meshlet.triangleCount; index += k_meshShaderThreads)
    {
        // 元の Index 順と面の向きを保つため、下位 8 bit から順に復元する
        const uint packed = meshletIndices[meshlet.triangleOffset + index];
        a_triangles[index] = uint3(packed, packed >> 8, packed >> 16) & 0xffu;
    }
#endif
}

[numthreads(k_meshShaderThreads, 1, 1)]
[outputtopology("triangle")]
void ms_main(uint3 a_group : SV_GroupID, uint a_lane : SV_GroupIndex,
             out vertices MeshPixelInput a_vertices[k_meshletVertices],
             out indices uint3 a_triangles[k_meshletTriangles])
{
    emit_meshlet(a_group.x + a_group.y * k_meshDispatchWidth, a_lane, a_vertices, a_triangles);
}

[numthreads(k_meshShaderThreads, 1, 1)]
[outputtopology("triangle")]
void ms_culled(uint3 a_group : SV_GroupID, uint a_lane : SV_GroupIndex, in payload MeshletPayload a_payload,
               out vertices MeshPixelInput a_vertices[k_meshletVertices],
               out indices uint3 a_triangles[k_meshletTriangles])
{
    emit_meshlet(a_payload.workIndices[a_group.x], a_lane, a_vertices, a_triangles);
}
