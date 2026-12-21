#include <DX12/DX12RayScene.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <utility>

#include <wrl/client.h>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12PipelineManager.h>

namespace cue::dx12
{
namespace
{
using Microsoft::WRL::ComPtr;

/// @brief 構築時だけ必要な資源。後続の RayQuery では BLAS と TLAS だけを保持すればよい
struct BuildResources final
{
    std::vector<ComPtr<ID3D12Resource>> sources;
    std::unique_ptr<DX12GpuResource> scratch;
    std::unique_ptr<DX12GpuResource> instances;
};

/// @brief 末尾の頂点に Stride の余白がない場合も、読み取り範囲だけで検証する
bool valid_range(ID3D12Device &a_device, ID3D12Resource *a_buffer, UINT64 a_offset, UINT a_stride, UINT a_size,
                 UINT a_count)
{
    ComPtr<ID3D12Device> device;
    if (!a_buffer || !a_count || a_stride < a_size || FAILED(a_buffer->GetDevice(IID_PPV_ARGS(&device))) ||
        device.Get() != &a_device)
    {
        return false;
    }
    const auto desc = a_buffer->GetDesc();
    const auto bytes = static_cast<UINT64>(a_count - 1) * a_stride + a_size;
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
           a_offset <= desc.Width && bytes <= desc.Width - a_offset;
}

/// @brief D3D12 の 3×4 Transform に変換可能な有限のアフィン行列だけを受け付ける
bool valid_instance(const DX12RayInstance &a_instance, std::size_t a_geometryCount)
{
    if (a_instance.geometry >= a_geometryCount || a_instance.id > 0xffffffu)
    {
        return false;
    }
    for (unsigned row = 0; row < 4; ++row)
    {
        const auto &values = a_instance.world[row];
        if (values[3] != (row == 3 ? 1.0f : 0.0f) || !std::isfinite(values[0]) || !std::isfinite(values[1]) ||
            !std::isfinite(values[2]))
        {
            return false;
        }
    }
    return true;
}
} // namespace

/// @brief 全資源を先に確保し、途中失敗によって部分的な構築コマンドが残るのを防ぐ
Result<std::shared_ptr<const DX12RayScene>> DX12RayScene::build(
    DX12GpuCommandContext &a_command, std::span<const DX12RayGeometry> a_geometries,
    std::span<const DX12RayInstance> a_instances)
{
    return build_internal(a_command, a_geometries, a_instances, nullptr);
}

/// @brief 元の TLAS を更新元として使い、記録を破棄した場合にも元の配置を維持する
Result<std::shared_ptr<const DX12RayScene>> DX12RayScene::refit(
    DX12GpuCommandContext &a_command, std::span<const DX12RayInstance> a_instances) const
{
    return build_internal(a_command, {}, a_instances, this);
}

/// @brief 更新時には Geometry の参照を引き継ぎ、TLAS のみを記録する
Result<std::shared_ptr<const DX12RayScene>> DX12RayScene::build_internal(
    DX12GpuCommandContext &a_command, std::span<const DX12RayGeometry> a_geometries,
    std::span<const DX12RayInstance> a_instances, const DX12RayScene *a_previous)
{
    using BuildResult = Result<std::shared_ptr<const DX12RayScene>>;
    if (a_command.state() != CommandState::Recording || a_command.type() == QueueType::Copy)
    {
        return BuildResult::failure({ErrorCategory::InvalidState, "DX12RayScene.command"});
    }
    constexpr auto k_maxInstances = D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE;
    const auto count = a_previous ? a_previous->m_structures.size() - 1 : a_geometries.size();
    if (!count || count > k_maxInstances || (a_previous && a_previous->m_instanceCount != a_instances.size()) ||
        a_instances.empty() ||
        a_instances.size() > k_maxInstances)
    {
        return BuildResult::failure({ErrorCategory::InvalidArgument, "DX12RayScene.count"});
    }
    for (const auto &instance : a_instances)
    {
        if (!valid_instance(instance, count))
        {
            return BuildResult::failure({ErrorCategory::InvalidArgument, "DX12RayScene.instance"});
        }
    }

    // 構築先と同じ Device で DXR 1.1 と Inline RayQuery を確認する
    ComPtr<ID3D12Device> owner;
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12GraphicsCommandList4> list;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_5};
    if (FAILED(a_command.command_list()->GetDevice(IID_PPV_ARGS(&owner))) || FAILED(owner.As(&device)) ||
        FAILED(a_command.command_list()->QueryInterface(IID_PPV_ARGS(&list))) ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
        options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) ||
        shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_5)
    {
        return BuildResult::failure({ErrorCategory::InvalidState, "DX12RayScene.inline_unsupported"});
    }
    try
    {
        auto scene = std::make_shared<DX12RayScene>(CreateToken{});
        scene->m_instanceCount = static_cast<UINT>(a_instances.size());
        if (a_previous)
        {
            ComPtr<ID3D12Device> previousDevice;
            if (FAILED(a_previous->top_level().resource()->GetDevice(IID_PPV_ARGS(&previousDevice))) ||
                owner.Get() != previousDevice.Get())
            {
                return BuildResult::failure({ErrorCategory::InvalidArgument, "DX12RayScene.refit.device"});
            }
            scene->m_structures.assign(a_previous->m_structures.begin(), a_previous->m_structures.end() - 1);
        }
        auto resources = std::make_shared<BuildResources>();
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometry(a_geometries.size());
        std::vector<D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC> builds(geometry.size() + 1);
        for (std::size_t index = 0; index < geometry.size(); ++index)
        {
            const auto &input = a_geometries[index];
            const auto indexSize = input.indexFormat == DXGI_FORMAT_R16_UINT ? 2u : 4u;
            if ((input.indexFormat != DXGI_FORMAT_R16_UINT && input.indexFormat != DXGI_FORMAT_R32_UINT) ||
                input.vertexStride % 4 || input.vertexOffset % 4 || input.indexOffset % indexSize ||
                input.indexCount % 3 || input.indexCount / 3 > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
                !valid_range(*owner.Get(), input.positions, input.vertexOffset, input.vertexStride, 12, input.vertexCount) ||
                !valid_range(*owner.Get(), input.indices, input.indexOffset, indexSize, indexSize, input.indexCount))
            {
                return BuildResult::failure({ErrorCategory::InvalidArgument, "DX12RayScene.geometry"});
            }
            resources->sources.emplace_back(input.positions);
            resources->sources.emplace_back(input.indices);
            auto &desc = geometry[index];
            desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            desc.Triangles.VertexCount = input.vertexCount;
            desc.Triangles.VertexBuffer = {input.positions->GetGPUVirtualAddress() + input.vertexOffset, input.vertexStride};
            desc.Triangles.IndexFormat = input.indexFormat;
            desc.Triangles.IndexCount = input.indexCount;
            desc.Triangles.IndexBuffer = input.indices->GetGPUVirtualAddress() + input.indexOffset;
            auto &inputs = builds[index].Inputs;
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            inputs.NumDescs = 1;
            inputs.pGeometryDescs = &desc;
        }

        // Prebuild では Instance の内容は参照されない。BLAS のアドレス確定後に転送元を埋める
        auto &top = builds.back().Inputs;
        top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        top.NumDescs = static_cast<UINT>(a_instances.size());
        UINT64 scratchSize = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
        for (auto &build : builds)
        {
            build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            if (&build == &builds.back())
            {
                build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
            }
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO size{};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &size);
            if (size.ResultDataMaxSizeInBytes == 0)
            {
                return BuildResult::failure({ErrorCategory::PlatformFailure, "DX12RayScene.prebuild"});
            }
            if (a_previous)
            {
                build.SourceAccelerationStructureData = a_previous->top_level().resource()->GetGPUVirtualAddress();
                build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
                scratchSize = (std::max)(scratchSize, size.UpdateScratchDataSizeInBytes);
            }
            else
            {
                scratchSize = (std::max)(scratchSize, size.ScratchDataSizeInBytes);
            }
            auto result = DX12GpuResource::create_acceleration_structure(
                *device.Get(), size.ResultDataMaxSizeInBytes, &build == &builds.back() ? L"CueEngine TLAS" : L"CueEngine BLAS");
            if (!result.has_value())
            {
                return BuildResult::failure(*result.try_error());
            }
            build.DestAccelerationStructureData = (*result.try_value())->resource()->GetGPUVirtualAddress();
            scene->m_structures.push_back(result.take_value());
        }

        // Engine の平行移動行を DXR では右端の列に入れる
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances(a_instances.size());
        for (std::size_t index = 0; index < instances.size(); ++index)
        {
            const auto &input = a_instances[index];
            auto &output = instances[index];
            output.InstanceID = input.id;
            output.InstanceMask = input.mask;
            output.Flags = input.masked ? D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE : D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
            output.AccelerationStructure = scene->m_structures[input.geometry]->resource()->GetGPUVirtualAddress();
            for (unsigned row = 0; row < 3; ++row)
            {
                for (unsigned col = 0; col < 4; ++col)
                {
                    output.Transform[row][col] = input.world[col][row];
                }
            }
        }
        const auto bytes = std::as_bytes(std::span{instances});
        auto upload = DX12GpuResource::create_buffer(*device.Get(), {bytes.size(), GpuMemoryUsage::Upload},
                                                      L"CueEngine DXR Instances");
        auto scratch = DX12GpuResource::create_buffer(*device.Get(), {scratchSize, GpuMemoryUsage::Default, true},
                                                       L"CueEngine DXR Scratch");
        if (!upload.has_value() || !scratch.has_value())
        {
            return BuildResult::failure(upload.has_value() ? *scratch.try_error() : *upload.try_error());
        }
        resources->instances = upload.take_value();
        resources->scratch = scratch.take_value();
        top.InstanceDescs = resources->instances->resource()->GetGPUVirtualAddress();
        auto status = resources->instances->write(0, bytes);
        if (status.has_value())
        {
            status = a_command.retain(resources);
        }
        if (status.has_value())
        {
            status = a_command.retain(scene);
        }
        if (status.has_value() && a_previous)
        {
            status = a_command.retain(a_previous->shared_from_this());
        }
        if (!status.has_value())
        {
            return BuildResult::failure(*status.try_error());
        }

        // 一つの Scratch を順次再利用する。各構築結果と Scratch の書き込み完了を後続へ伝える
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resources->scratch->resource(), 0, D3D12_RESOURCE_STATE_COMMON,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list->ResourceBarrier(1, &barrier);
        for (auto &build : builds)
        {
            build.ScratchAccelerationStructureData = resources->scratch->resource()->GetGPUVirtualAddress();
            list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            D3D12_RESOURCE_BARRIER completed{};
            completed.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            list->ResourceBarrier(1, &completed);
        }
        return BuildResult::success(std::move(scene));
    }
    catch (const std::bad_alloc &)
    {
        return BuildResult::failure({ErrorCategory::PlatformFailure, "DX12RayScene.allocation", E_OUTOFMEMORY});
    }
}

/// @brief Registry の Root SRV と入力 Device が一致したときだけ TLAS を設定する
Result<void> DX12RayScene::bind_compute(DX12GpuCommandContext &a_command, DX12PipelineManager &a_manager,
                                        PipelineStateHandle a_pipeline, std::uint32_t a_parameter) const
{
    if (a_command.state() != CommandState::Recording || a_command.type() == QueueType::Copy || m_structures.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12RayScene.bind_compute"});
    }
    auto parameter = a_manager.validate_root_parameter(a_pipeline, a_parameter, RootParameterType::ShaderResource);
    ComPtr<ID3D12Device> owner;
    ComPtr<ID3D12Device> commandDevice;
    auto *top = m_structures.back()->resource();
    if (!parameter.has_value() || *parameter.try_value() != ShaderVisibility::All ||
        FAILED(top->GetDevice(IID_PPV_ARGS(&owner))) || FAILED(a_command.command_list()->GetDevice(IID_PPV_ARGS(&commandDevice))) ||
        owner.Get() != commandDevice.Get() || owner.Get() != a_manager.device())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12RayScene.bind_compute.srv"});
    }
    auto retained = a_command.retain(shared_from_this());
    if (!retained.has_value())
    {
        return retained;
    }
    a_command.command_list()->SetComputeRootShaderResourceView(a_parameter, top->GetGPUVirtualAddress());
    return Result<void>::success();
}
} // namespace cue::dx12
