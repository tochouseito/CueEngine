#include <EditorHost/EditorHost.h>

#include <chrono>
#include <cstdio>
#include <thread>

#include <wrl/client.h>

#include <DX12/DX12Backend.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12SwapChain.h>
#include <RHI/Queue.h>

#include "../Scene/SceneFixtures.h"

/// @brief Window 前の Preview 生成・Backend 失敗回収・成功後の寿命と Thread 分離を確認する
int main()
{
    enum class Scenario
    {
        BackendFailure,
        DeviceLost,
        Normal
    };
    // 喪失した WARP Device の破棄後に新しい Host が初期化・描画できることも確認する
    for (const auto scenario : {Scenario::BackendFailure, Scenario::DeviceLost, Scenario::Normal})
    {
        const bool failBackend = scenario == Scenario::BackendFailure;
        // CTest でも障害注入・復旧のどちらで失敗したかと、元の HRESULT を追跡できるようにする
        const char *name = failBackend ? "BackendFailure" : scenario == Scenario::DeviceLost ? "DeviceLost" : "Normal";
        const auto fail = [name](int a_code, int a_line, const char *a_check, const cue::Error *a_error = nullptr)
        {
            std::fprintf(stderr, "EditorSceneTests.cpp(%d) %s: %s [code=%d, operation=%s, native=0x%08X]\n",
                         a_line, name, a_check, a_code, a_error ? a_error->operation.c_str() : "-",
                         a_error ? static_cast<unsigned>(a_error->nativeCode) : 0u);
            return a_code;
        };
        Microsoft::WRL::ComPtr<ID3D12Device5> control;
        // Host の初期化成功から shutdown 前までだけ借用し、障害を注入する境界で使用する
        cue::dx12::DX12Backend *warp = nullptr;
        auto scene = cue::Scene::parse(cue::tests::k_sceneText);
        if (!scene.has_value())
        {
            return fail(1, __LINE__, "parse", scene.try_error());
        }
        cue::EditorHost *owner = nullptr;
        bool sawPreparedWorld = false;
        cue::EditorHostConfig config;
        config.window.title = "CueEngine Scene Integration Test";
        config.window.clientSize = {320, 180};
        // Scene の寿命検証からユーザーの Editor レイアウト保存を外す
        config.imgui.settingsFile.clear();
        config.initialScene = scene.take_value();
        config.createBackend = [&](cue::IFileSystem *a_files,
                                   cue::Clock &a_clock) -> cue::Result<std::unique_ptr<cue::IBackend>>
        {
            if (!owner->has_preview() || !owner->preview_instance() || !owner->scene())
            {
                return cue::Result<std::unique_ptr<cue::IBackend>>::failure(
                    {cue::ErrorCategory::InvalidState, "Test.preview_missing"});
            }
            auto snapshot = owner->preview_snapshot();
            auto transform = owner->read_preview_transform(cue::tests::k_cubeId);
            sawPreparedWorld = snapshot.has_value() && transform.has_value() && transform.try_value()->position.x == 1;
            if (failBackend)
            {
                return cue::Result<std::unique_ptr<cue::IBackend>>::failure(
                    {cue::ErrorCategory::InvalidState, "Test.backend_failure"});
            }
            auto backend = cue::dx12::DX12Backend::create(cue::dx12::AdapterSelection::Warp, {}, a_files, &a_clock);
            if (!backend.has_value())
            {
                return cue::Result<std::unique_ptr<cue::IBackend>>::failure(*backend.try_error());
            }
            if (scenario == Scenario::DeviceLost)
            {
                warp = backend.try_value()->get();
                auto *device = dynamic_cast<cue::dx12::DX12RenderDevice *>(warp->get_render_device());
                if (!device || FAILED(device->device()->QueryInterface(IID_PPV_ARGS(&control))))
                {
                    return cue::Result<std::unique_ptr<cue::IBackend>>::failure(
                        {cue::ErrorCategory::PlatformFailure, "Test.device_control"});
                }
            }
            return cue::Result<std::unique_ptr<cue::IBackend>>::success(backend.take_value());
        };
        cue::EditorHost host(std::move(config));
        owner = &host;
        auto initialized = host.initialize();
        if (!sawPreparedWorld || initialized.has_value() == failBackend)
        {
            return fail(2, __LINE__, sawPreparedWorld ? "initialize" : "preview before backend", initialized.try_error());
        }
        if (failBackend)
        {
            if (host.has_preview() || host.preview_instance())
            {
                return fail(3, __LINE__, "preview retained after initialization failure");
            }
        }
        else
        {
            if (!host.has_preview() || !host.preview_instance() || host.initialize().has_value())
            {
                return fail(4, __LINE__, "preview unavailable or duplicate initialization accepted");
            }
            for (int index = 0; index < 3; ++index)
            {
                auto frame = host.step();
                if (!frame.has_value() || !*frame.try_value())
                {
                    return fail(5, __LINE__, "frame", frame.try_error());
                }
            }
        }
        if (scenario == Scenario::DeviceLost)
        {
            // step は Worker の描画終了を待たずに戻る。次の Frame を投入せず、受理済みの処理だけを完了させる
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            for (;;)
            {
                const auto progress = host.frame_progress();
                if (!progress.has_value())
                {
                    return fail(8, __LINE__, "frame progress", progress.try_error());
                }
                const auto &frames = *progress.try_value();
                if (frames.renderedFrames == frames.submittedFrames && frames.updatedFrames == frames.submittedFrames)
                {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    return fail(8, __LINE__, "render worker did not finish");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            // WARP 内の実行と RemoveDevice を競合させず、次の step が検出する喪失理由を検証する
            auto *swapChain = warp ? warp->get_swap_chain() : nullptr;
            auto *queue = swapChain ? swapChain->graphics_queue() : nullptr;
            if (!queue)
            {
                return fail(8, __LINE__, "missing presentation queue");
            }
            const auto submitted = queue->signal();
            if (!submitted.has_value())
            {
                return fail(8, __LINE__, "graphics fence signal", submitted.try_error());
            }
            const auto completed = queue->wait_for_fence(*submitted.try_value());
            if (!completed.has_value())
            {
                return fail(8, __LINE__, "graphics fence wait", completed.try_error());
            }
            // 実 GPU やドライバーには影響させず、この Host 専用の WARP Device だけを失わせる
            control->RemoveDevice();
            const HRESULT reason = control->GetDeviceRemovedReason();
            control.Reset();
            auto frame = host.step();
            if (SUCCEEDED(reason) || frame.has_value() || frame.try_error()->nativeCode != reason)
            {
                return fail(8, __LINE__, "missing or incorrect device removal HRESULT", frame.try_error());
            }
        }
        auto stopped = host.shutdown();
        if (host.has_preview() || host.preview_instance())
        {
            return fail(6, __LINE__, "preview retained after shutdown", stopped.try_error());
        }
        if (host.initialize().has_value())
        {
            return fail(6, __LINE__, "initialization after shutdown accepted", stopped.try_error());
        }
        if (scenario == Scenario::Normal && !stopped.has_value())
        {
            return fail(7, __LINE__, "shutdown", stopped.try_error());
        }
        if (scenario == Scenario::DeviceLost)
        {
            if (stopped.has_value())
            {
                return fail(9, __LINE__, "shutdown did not report device loss");
            }
            auto repeated = host.shutdown();
            if (!repeated.has_value())
            {
                return fail(9, __LINE__, "repeated shutdown", repeated.try_error());
            }
        }
    }
    return 0;
}
