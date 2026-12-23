#include <DX12/DX12RayScene.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>

namespace
{
/// @brief SceneRayQuery.hlsl の StructuredBuffer と一致する 36 Byte の入力
struct Ray final
{
    float origin[3];
    float minDistance = 0.0f;
    float direction[3]{0.0f, 0.0f, 1.0f};
    float maxDistance = 8.0f;
    std::uint32_t mask = 0xff;
};
static_assert(sizeof(Ray) == 36);

/// @brief CTest の非対応コード 77 と失敗した行番号を区別する
[[nodiscard]] int failure(int a_line)
{
    std::fprintf(stderr, "RayScene failed at line %d\n", a_line);
    return 1;
}
} // namespace

/// @brief 二つの BLAS と三つの Instance で距離、マスク、変換、入力資源の引継ぎを検証する
int main(int a_count, char **a_args)
{
    using namespace cue;
    using namespace cue::dx12;
    const bool useWarp = a_count == 2 && std::string_view(a_args[1]) == "--warp";
    if (a_count != 1 && !useWarp)
    {
        return failure(__LINE__);
    }
    std::fprintf(stderr, "RayScene: creating device (%s)\n", useWarp ? "WARP" : "hardware preferred");
    auto deviceResult = DX12RenderDevice::create(useWarp ? AdapterSelection::Warp : AdapterSelection::HardwarePreferred);
    if (!deviceResult.has_value())
    {
        return failure(__LINE__);
    }
    auto device = deviceResult.take_value();
    auto details = device->query_info();
    if (!details.has_value())
    {
        return failure(__LINE__);
    }
    std::fprintf(stderr, "Adapter: %s, software=%d, inline=%d\n", details.try_value()->adapterName.c_str(),
                 device->is_warp(), details.try_value()->hasInlineRayTracing.value_or(false));
    // DXR 1.0 のみの環境、既知の Software Adapter、未対応機の分岐も実機の Tier と独立に検証する
    RenderDeviceInfo simulated{};
    if (DX12RayQueryPipeline::select_path(simulated, false) != DX12RayQueryPath::Disabled)
    {
        return failure(__LINE__);
    }
    simulated.hasRayTracing = true;
    simulated.shaderModel = GraphicsVersion{6, 3};
    if (DX12RayQueryPipeline::select_path(simulated, false) != DX12RayQueryPath::DispatchRays ||
        DX12RayQueryPipeline::select_path(simulated, false, DX12RayQueryPath::Inline) != DX12RayQueryPath::Disabled ||
        DX12RayQueryPipeline::select_path(simulated, true) != DX12RayQueryPath::Disabled)
    {
        return failure(__LINE__);
    }
    const auto preferred = DX12RayQueryPipeline::select_path(*details.try_value(), device->is_warp());
    if (preferred == DX12RayQueryPath::Disabled)
    {
        auto fallback = DX12PipelineManager::create(*device);
        if (!fallback.has_value())
        {
            return failure(__LINE__);
        }
        auto disabled = DX12RayQueryPipeline::create(*device, **fallback.try_value());
        if (!disabled.has_value() || (*disabled.try_value())->path() != DX12RayQueryPath::Disabled)
        {
            return failure(__LINE__);
        }
        std::fprintf(stderr, "RayScene: disabled, standard raster path retained.\n");
        return useWarp ? 0 : 77;
    }
    auto &native = *device->device();
    auto queues = DX12QueuePool::create(*device);
    auto commands = DX12CommandPool::create(*device);
    auto manager = DX12PipelineManager::create(*device);
    if (!queues.has_value() || !commands.has_value() || !manager.has_value())
    {
        return failure(__LINE__);
    }
    auto queue = (*queues.try_value())->acquire(QueueType::Graphics);
    auto command = (*commands.try_value())->acquire(QueueType::Graphics);
    if (!queue.has_value() || !command.has_value())
    {
        return failure(__LINE__);
    }
    auto *context = dynamic_cast<DX12GpuCommandContext *>(command.try_value()->get());
    if (!context)
    {
        return failure(__LINE__);
    }

    // 先頭に未使用要素を置いた VB／IB。二つの区画で 16／32 bit Index を使い分ける
    constexpr float k_vertices[]{0, 0, 0, -1, -1, 0, 1, -1, 0, 0, 1, 0};
    constexpr std::uint16_t k_indices[]{0, 0, 1, 2, 0, 0, 1, 0, 2, 0};
    auto vb = DX12GpuResource::create_buffer(native, {sizeof(k_vertices), GpuMemoryUsage::Upload});
    auto ib = DX12GpuResource::create_buffer(native, {sizeof(k_indices), GpuMemoryUsage::Upload});
    if (!vb.has_value() || !ib.has_value() ||
        !(*vb.try_value())->write(0, std::as_bytes(std::span{k_vertices})).has_value() ||
        !(*ib.try_value())->write(0, std::as_bytes(std::span{k_indices})).has_value())
    {
        return failure(__LINE__);
    }
    DX12RayGeometry triangle{(*vb.try_value())->resource(), (*ib.try_value())->resource(), 12, 2, 3, 3};
    std::array geometries{triangle, triangle};
    geometries[1].indexFormat = DXGI_FORMAT_R32_UINT;
    geometries[1].indexOffset = 8;
    std::array instances{DX12RayInstance{0, 7, 1}, DX12RayInstance{0, 12, 2}, DX12RayInstance{1, 23, 4}};
    instances[1].world[3][0] = 3;
    instances[2].world[3][2] = 2;

    // 不正な参照や範囲を拒否した後でも同じ List に正常な構築を記録できる
    auto bad = geometries;
    bad[0].vertexOffset = UINT64_MAX - 3;
    auto invalid = instances;
    invalid[1].geometry = 2;
    if (DX12RayScene::build(*context, bad, instances).has_value() ||
        DX12RayScene::build(*context, geometries, invalid).has_value())
    {
        return failure(__LINE__);
    }
    std::fprintf(stderr, "RayScene: building acceleration structures\n");
    auto sceneResult = DX12RayScene::build(*context, geometries, instances);
    if (!sceneResult.has_value())
    {
        std::printf("%s\n", sceneResult.try_error()->operation.c_str());
        return failure(__LINE__);
    }
    vb.try_value()->reset();
    ib.try_value()->reset();
    auto scene = sceneResult.take_value();
    // 元の VB／IB を返した後、個数を変える更新は拒否し、同じ BLAS を参照する配置だけを動かす
    instances[1].world[3][0] = 5;
    if (scene->refit(*context, std::span{instances}.first(2)).has_value() ||
        scene->refit(*context, invalid).has_value())
    {
        return failure(__LINE__);
    }
    std::fprintf(stderr, "RayScene: refitting TLAS\n");
    auto updated = scene->refit(*context, instances);
    if (!updated.has_value() || (*updated.try_value())->top_level().resource() == scene->top_level().resource())
    {
        return failure(__LINE__);
    }
    scene = updated.take_value();


    // 手前の個体、右の個体、空振り、奥だけを許可、距離不足の順で問い合わせる
    std::array<Ray, 5> rays{};
    for (auto &ray : rays)
    {
        ray.origin[2] = -2;
    }
    rays[1].origin[0] = 5;
    rays[2].origin[0] = 3;
    rays[3].mask = 4;
    rays[4].maxDistance = 1;
    constexpr std::array<std::uint32_t, 5> expected{7u, 12u, UINT32_MAX, 23u, UINT32_MAX};
    auto input = DX12GpuResource::create_buffer(native, {sizeof(rays), GpuMemoryUsage::Upload});
    auto output = DX12GpuResource::create_buffer(native, {sizeof(expected), GpuMemoryUsage::Default, true});
    auto readback = DX12GpuResource::create_buffer(native, {2 * sizeof(expected), GpuMemoryUsage::Readback});
    if (!input.has_value() || !output.has_value() || !readback.has_value() ||
        !(*input.try_value())->write(0, std::as_bytes(std::span{rays})).has_value())
    {
        return failure(__LINE__);
    }
    auto pipelines = manager.take_value();
    auto *list = context->command_list();
    auto *result = (*output.try_value())->resource();
    D3D12_RESOURCE_BARRIER transition{};
    transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    transition.Transition = {result, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    // 同じ TLAS、入力、出力を用い、同一 Command List で自動選択と明示指定の両方を照合する
    std::size_t offset = 0;
    for (const auto path : {DX12RayQueryPath::Auto, DX12RayQueryPath::DispatchRays})
    {
        auto created = DX12RayQueryPipeline::create(*device, *pipelines, path);
        if (!created.has_value())
        {
            std::fprintf(stderr, "%s error=%lld\n", created.try_error()->operation.c_str(),
                         static_cast<long long>(created.try_error()->nativeCode));
            return failure(__LINE__);
        }
        auto pipeline = created.take_value();
        if (pipeline->path() != (path == DX12RayQueryPath::Auto ? preferred : DX12RayQueryPath::DispatchRays) ||
            pipeline->dispatch(*context, *scene, **input.try_value(), **output.try_value(), 0).has_value() ||
            pipeline->dispatch(*context, *scene, **input.try_value(), **output.try_value(), 6).has_value())
        {
            return failure(__LINE__);
        }
        list->ResourceBarrier(1, &transition);
        if (!pipeline->dispatch(*context, *scene, **input.try_value(), **output.try_value(),
                                static_cast<UINT>(rays.size())).has_value())
        {
            return failure(__LINE__);
        }
        transition.Transition = {result, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &transition);
        list->CopyBufferRegion((*readback.try_value())->resource(), offset, result, 0, sizeof(expected));
        offset += sizeof(expected);
        transition.Transition = {result, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    }
    scene.reset();
    input.try_value()->reset();
    output.try_value()->reset();
    if (!context->close().has_value())
    {
        return failure(__LINE__);
    }
    std::fprintf(stderr, "RayScene: submitting queries\n");
    auto fence = (*commands.try_value())->submit(**queue.try_value(), *context);
    std::fprintf(stderr, "RayScene: reading back results\n");
    std::array<std::array<std::uint32_t, 5>, 2> actual{};
    if (!fence.has_value() || !(*fence.try_value())->wait().has_value() ||
        !(*readback.try_value())->read(0, std::as_writable_bytes(std::span{actual})).has_value())
    {
        return failure(__LINE__);
    }
    for (std::size_t index = 0; index < actual.size(); ++index)
    {
        const auto &ids = actual[index];
        std::printf("DXR %s IDs: %u %u %u %u %u\n",
                    index == 0 && preferred == DX12RayQueryPath::Inline ? "Inline" : "DispatchRays",
                    ids[0], ids[1], ids[2], ids[3], ids[4]);
    }
    return actual[0] == expected && actual[1] == expected ? 0 : failure(__LINE__);
}
