#include <array>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <Assets/ShaderData.h>
#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <RenderData/RenderScene.h>

namespace
{
using namespace cue;
using namespace cue::dx12;
using lifetimeTable = std::array<std::array<float, 5>, k_effectLutSize>;

/// @brief 前段の DXC が生成したバイトコードだけを製品 App と同じ Cook 済み経路に渡す
std::shared_ptr<const std::vector<CookedShader>> load_shader(const char *a_path)
{
    std::ifstream file(a_path, std::ios::binary | std::ios::ate);
    const auto length = std::streamoff(file.tellg());
    if (length <= 0 || length > 16 * 1024 * 1024)
    {
        return {};
    }
    auto shaders = std::make_shared<std::vector<CookedShader>>();
    auto &shader = shaders->emplace_back();
    shader.key = "EffectGraph.hlsl|main|cs_6_0|";
    shader.bytecode.resize(std::size_t(length));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(shader.bytecode.data()), length))
    {
        return {};
    }
    return shaders;
}

/// @brief Compute の結果を Fence 完了まで保持し、全ての寿命サンプルを実行時の CPU 評価と照合する
int verify(const char *a_dxil, const char *a_reference)
{
    lifetimeTable expected{};
    std::ifstream reference(a_reference, std::ios::binary);
    if (!reference.read(reinterpret_cast<char *>(expected.data()), sizeof(expected)) ||
        reference.peek() != std::char_traits<char>::eof())
    {
        return __LINE__;
    }
    auto shaders = load_shader(a_dxil);
    auto created = DX12RenderDevice::create(AdapterSelection::Warp);
    if (!shaders || !created.has_value())
    {
        return __LINE__;
    }
    auto device = created.take_value();
    auto managerResult = DX12PipelineManager::create(*device, nullptr, std::move(shaders));
    if (!managerResult.has_value())
    {
        return __LINE__;
    }
    auto manager = managerResult.take_value();
    RootSignatureDesc signature;
    signature.name = "EffectGraph.Root";
    signature.parameters.push_back({RootParameterType::UnorderedAccess});
    auto root = manager->create_root_signature(std::move(signature));
    auto shader = manager->create_shader_blob({"EffectGraph", "EffectGraph.hlsl", "main", ShaderStage::Compute});
    if (!root.has_value() || !shader.has_value())
    {
        return __LINE__;
    }
    auto pipeline = manager->create_compute_pipeline({"EffectGraph.CS", root.take_value(), shader.take_value()});
    auto outputResult = DX12GpuResource::create_buffer(
        *device->device(), {sizeof(expected), GpuMemoryUsage::Default, true}, L"EffectGraph.Lifetime");
    auto readbackResult = DX12GpuResource::create_buffer(
        *device->device(), {sizeof(expected), GpuMemoryUsage::Readback}, L"EffectGraph.Readback");
    auto poolResult = DX12CommandPool::create(*device);
    auto queueResult = DX12GpuCommandQueue::create(*device->device(), QueueType::Compute, 0);
    if (!pipeline.has_value() || !poolResult.has_value() || !queueResult.has_value() || !outputResult.has_value() ||
        !readbackResult.has_value())
    {
        return __LINE__;
    }
    auto output = outputResult.take_value();
    auto readback = readbackResult.take_value();
    auto pool = poolResult.take_value();
    auto queue = queueResult.take_value();
    auto commandResult = pool->acquire(QueueType::Compute);
    if (!commandResult.has_value())
    {
        return __LINE__;
    }
    auto command = commandResult.take_value();
    auto *context = dynamic_cast<DX12GpuCommandContext *>(command.get());
    if (!context || !manager->bind_compute(*context, *pipeline.try_value()).has_value())
    {
        return __LINE__;
    }
    // Root UAV へ書き込んだ後の遷移で同期してから Readback へコピーする
    auto *list = context->command_list();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {output->resource(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &barrier);
    list->SetComputeRootUnorderedAccessView(0, output->resource()->GetGPUVirtualAddress());
    list->Dispatch((k_effectLutSize + 63u) / 64u, 1, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback->resource(), 0, output->resource(), 0, sizeof(expected));
    if (!command->close().has_value())
    {
        return __LINE__;
    }
    auto submitted = pool->submit(*queue, *command);
    if (!submitted.has_value())
    {
        return __LINE__;
    }
    auto completion = submitted.take_value();
    command.reset();
    lifetimeTable actual{};
    if (!completion->wait().has_value() || !readback->read(0, std::as_writable_bytes(std::span(actual))).has_value() ||
        !pool->shutdown().has_value())
    {
        return __LINE__;
    }
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        for (std::size_t c = 0; c < expected[i].size(); ++c)
        {
            if (!(std::abs(actual[i][c] - expected[i][c]) <= 1.0e-5f))
            {
                std::cerr << "Sample " << i << " channel " << c << " expected " << expected[i][c] << " got "
                          << actual[i][c] << '\n';
                return __LINE__;
            }
        }
    }
    return 0;
}
} // namespace

/// @brief CTest の事前生成物が欠損した場合も失敗とする
int main(int a_argc, char **a_argv)
{
    const int error = a_argc == 3 ? verify(a_argv[1], a_argv[2]) : __LINE__;
    if (error)
    {
        std::cerr << "DX12EffectGraphTests failed at line " << error << '\n';
    }
    return error;
}
