#include <DX12/DX12Backend.h>

#include <cstdio>

#include <DX12/DX12FrameGraphFrames.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PlacedResourceAllocator.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12ViewManager.h>
#include <FrameGraph/FrameGraphBuilder.h>

#define CHECK(a_condition)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(a_condition))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Depth test line %d\n", __LINE__);                                                    \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief Depth Texture の入力検証、Committed / Placed 生成、DSV と Frame ごとの分離を WARP で確認する
int main()
{
    auto backendResult = cue::dx12::DX12Backend::create(cue::dx12::AdapterSelection::Warp);
    CHECK(backendResult.has_value());
    auto backend = backendResult.take_value();
    {
        auto *device = dynamic_cast<cue::dx12::DX12RenderDevice *>(backend->get_render_device());
        CHECK(device);
        auto &views = backend->get_resource_context()->get_view_manager();
        cue::GpuTexture2DDesc depth{32, 32};
        depth.format = cue::GpuTextureFormat::D32Float;
        depth.isDepthStencil = true;
        auto invalid = depth;
        invalid.isRenderTarget = true;
        CHECK(!cue::dx12::DX12GpuResource::create_texture2d(*device->device(), invalid).has_value());
        invalid = depth;
        invalid.clearDepth = 2;
        CHECK(!cue::dx12::DX12GpuResource::create_texture2d(*device->device(), invalid).has_value());
        auto committedResult =
            cue::dx12::DX12GpuResource::create_texture2d(*device->device(), depth, L"CueEngine Depth Test Committed");
        CHECK(committedResult.has_value());
        auto committed = committedResult.take_value();
        CHECK(committed->resource()->GetDesc().Format == DXGI_FORMAT_D32_FLOAT);
        auto dsv = views.create_dsv(*committed->resource());
        CHECK(dsv.has_value() && !views.create_rtv(*committed->resource()).has_value() &&
              !views.create_srv(*committed->resource()).has_value());
        CHECK(views.release(dsv.take_value()).has_value());
        auto allocatorResult = cue::dx12::DX12PlacedResourceAllocator::create(*device);
        CHECK(allocatorResult.has_value());
        auto allocator = allocatorResult.take_value();
        auto placed = allocator->create_texture2d(depth);
        CHECK(placed.has_value() && placed.try_value()->get()->is_placed());
        auto builderResult = cue::FrameGraphBuilder::create();
        CHECK(builderResult.has_value());
        auto builder = builderResult.take_value();
        auto textureResult = builder->create_transient_texture2d("Depth", depth);
        auto passResult = builder->add_pass("DepthWrite", cue::QueueType::Graphics);
        CHECK(textureResult.has_value() && passResult.has_value());
        const auto texture = textureResult.take_value();
        CHECK(!builder
                   ->use(*passResult.try_value(), texture, cue::FrameGraphAccess::Write,
                         cue::FrameGraphResourceState::RenderTarget)
                   .has_value());
        CHECK(builder
                  ->use(passResult.take_value(), texture, cue::FrameGraphAccess::Write,
                        cue::FrameGraphResourceState::DepthWrite)
                  .has_value());
        // 同じ Depth を Geometry / Lighting / Debug 描画で使うときの View と遷移を確認する
        auto sampledDepth = depth;
        sampledDepth.isShaderReadable = true;
        auto sampledTexture = builder->create_transient_texture2d("SampledDepth", sampledDepth);
        auto geometry = builder->add_pass("Geometry", cue::QueueType::Graphics);
        auto lighting = builder->add_pass("Lighting", cue::QueueType::Graphics);
        auto debug = builder->add_pass("Debug", cue::QueueType::Graphics);
        CHECK(sampledTexture.has_value() && geometry.has_value() && lighting.has_value() && debug.has_value());
        const auto sampled = sampledTexture.take_value();
        CHECK(!builder->use(*lighting.try_value(), texture, cue::FrameGraphAccess::Read,
                            cue::FrameGraphResourceState::PixelShaderRead).has_value());
        CHECK(builder->use(geometry.take_value(), sampled, cue::FrameGraphAccess::Write,
                           cue::FrameGraphResourceState::DepthWrite).has_value());
        CHECK(builder->use(lighting.take_value(), sampled, cue::FrameGraphAccess::Read,
                           cue::FrameGraphResourceState::PixelShaderRead).has_value());
        CHECK(builder->use(debug.take_value(), sampled, cue::FrameGraphAccess::Write,
                           cue::FrameGraphResourceState::DepthWrite).has_value());
        auto planResult = builder->build();
        CHECK(planResult.has_value());
        auto plan = planResult.take_value();
        CHECK(plan.passes().size() == 4);
        const auto &lightingBarriers = plan.passes()[2].barriersBefore;
        CHECK(lightingBarriers.size() == 1 &&
              lightingBarriers.front().before == cue::FrameGraphResourceState::DepthWrite &&
              lightingBarriers.front().after == cue::FrameGraphResourceState::PixelShaderRead);
        const auto &debugBarriers = plan.passes()[3].barriersBefore;
        CHECK(debugBarriers.size() == 1 &&
              debugBarriers.front().before == cue::FrameGraphResourceState::PixelShaderRead &&
              debugBarriers.front().after == cue::FrameGraphResourceState::DepthWrite);
        auto framesResult = cue::dx12::DX12FrameGraphFrames::create(*backend->get_resource_context(), plan, {2});
        CHECK(framesResult.has_value());
        auto frames = framesResult.take_value();
        auto first = frames->dsv(0, texture);
        auto second = frames->dsv(1, texture);
        CHECK(first.has_value() && second.has_value() && first.try_value()->ptr != second.try_value()->ptr);
        CHECK(frames->resource(0, texture) != frames->resource(1, texture));
        const auto *sampledResource = frames->resource(0, sampled);
        CHECK(sampledResource && sampledResource->resource()->GetDesc().Format == DXGI_FORMAT_R32_TYPELESS);
        CHECK(frames->dsv(0, sampled).has_value() && frames->srv(0, sampled).has_value());
        CHECK(frames->dsv(1, sampled).has_value() && frames->srv(1, sampled).has_value());
        CHECK(frames->shutdown().has_value());
    }
    CHECK(backend->shutdown().has_value());
    return 0;
}
