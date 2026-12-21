#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>

#include <DX12/DX12GpuResource.h>
#include <RHI/MeshPool.h>

#include "DX12SceneUploadBudget.h"

namespace cue::dx12
{
/// @brief Copy の転送元と、提出時に Page を選ぶための値を所有する
struct DX12PreparedMeshUpload final
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    SceneUploadReservation reservation;
    std::array<std::unique_ptr<DX12GpuResource>, 4> staging;
    MeshIndexFormat format = MeshIndexFormat::Uint16;
    std::uint32_t vertexCount = 0;
    std::uint32_t indexCount = 0;
    std::uint32_t baseIndexCount = 0;
    // 同じ Copy Fence で公開する描画用の追加データ
    SceneUploadReservation auxiliaryReservation;
    std::unique_ptr<DX12GpuResource> auxiliaryStaging;
    std::shared_ptr<DX12GpuResource> auxiliaryDestination;
};

/// @brief Geometry を転送形式に詰めて Upload Buffer に書く。Pool の Page と Queue は使わない
/// Device と MeshData の所有者は準備が終わるまで維持し、完成した Buffer の所有権を呼出側へ渡す
/// LOD を含む場合は先頭の LOD0 の Index 数を指定し、作業中の MeshData の容量も転送予算に含める
/// 元の頂点列を共有する LOD は、LOD0 の MeshData と追加 Index を渡す
[[nodiscard]] Result<DX12PreparedMeshUpload> prepare_mesh_upload(
    ID3D12Device &a_device, const MeshUploadView &a_mesh, std::stop_token a_stop = {},
    const std::shared_ptr<SceneUploadBudget> &a_budget = {}, std::uint32_t a_baseIndexCount = 0,
    std::span<const std::uint32_t> a_lodIndices = {});
} // namespace cue::dx12
