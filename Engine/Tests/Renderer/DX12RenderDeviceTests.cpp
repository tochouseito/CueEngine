#include <DX12/DX12RenderDevice.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string_view>
#include <utility>

#include <RHI/RenderDevice.h>

/// @brief 実 Adapter または WARP で Device と Factory の所有契約を検証する
int main()
{
    auto deviceResult = cue::dx12::DX12RenderDevice::create();
    if (!deviceResult.has_value())
    {
        return 1;
    }
    auto renderDevice = deviceResult.take_value();
    if (!renderDevice || !renderDevice->factory() || !renderDevice->adapter() || !renderDevice->device())
    {
        return 2;
    }

    // 選択した Adapter の種類と Device の LUID が同じ実体を指すことを確認する
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(renderDevice->adapter()->GetDesc1(&desc)) ||
        renderDevice->is_warp() != ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
                                    std::wstring_view(desc.Description) == L"Microsoft Basic Render Driver"))
    {
        return 3;
    }
    cue::IRenderDevice& abstractDevice = *renderDevice;
    if (abstractDevice.is_software_adapter() != renderDevice->is_warp())
    {
        return 9;
    }
    const LUID deviceLuid = renderDevice->device()->GetAdapterLuid();
    if (deviceLuid.HighPart != desc.AdapterLuid.HighPart || deviceLuid.LowPart != desc.AdapterLuid.LowPart)
    {
        return 4;
    }

    // 公開する Feature Level が試行候補に含まれ、実 Device が機能照会に応答することを確認する
    constexpr std::array levels = {
        D3D_FEATURE_LEVEL_12_2,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    if (std::find(levels.begin(), levels.end(), renderDevice->feature_level()) == levels.end())
    {
        return 5;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (FAILED(renderDevice->device()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
    {
        return 6;
    }

    // RHI の照会から同じ Adapter の容量・機能レベルが取得できることを確認する
    auto info = abstractDevice.query_info();
    const auto featureLevel = static_cast<unsigned>(renderDevice->feature_level());
    if (!info.has_value() || info.try_value()->adapterName.empty() ||
        info.try_value()->featureLevel.major != (featureLevel >> 12) ||
        info.try_value()->featureLevel.minor != ((featureLevel >> 8) & 0xfu) ||
        info.try_value()->nodeCount != renderDevice->device()->GetNodeCount() ||
        info.try_value()->sharedSystemMemoryBytes != desc.SharedSystemMemory ||
        info.try_value()->dedicatedVideoMemoryBytes != desc.DedicatedVideoMemory ||
        info.try_value()->resourceBindingTier != static_cast<unsigned>(options.ResourceBindingTier) ||
        !info.try_value()->shaderModel || info.try_value()->shaderModel->major < 6)
    {
        return 11;
    }

    // Hardware の有無に依存せず WARP 指定の Device 生成経路を検証する
    auto warpResult = cue::dx12::DX12RenderDevice::create(cue::dx12::AdapterSelection::Warp);
    if (!warpResult.has_value())
    {
        return 7;
    }
    auto warpDevice = warpResult.take_value();
    DXGI_ADAPTER_DESC1 warpDesc{};
    if (!warpDevice->is_warp() || !warpDevice->device() || !warpDevice->adapter() ||
        FAILED(warpDevice->adapter()->GetDesc1(&warpDesc)) ||
        (warpDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0)
    {
        return 8;
    }
    // RHI の所有者からも派生 Device を破棄できることを検証する
    std::unique_ptr<cue::IRenderDevice> ownedDevice = std::move(warpDevice);
    if (!ownedDevice->is_software_adapter())
    {
        return 10;
    }
    auto warpInfo = ownedDevice->query_info();
    if (!warpInfo.has_value() || !warpInfo.try_value()->shaderModel || warpInfo.try_value()->shaderModel->major < 6 ||
        warpInfo.try_value()->adapterName.empty() || warpInfo.try_value()->hasInlineRayTracing.value_or(false) ||
        warpInfo.try_value()->dedicatedVideoMemoryBytes != warpDesc.DedicatedVideoMemory)
    {
        return 12;
    }
    // Node の範囲外では Native 問い合わせを行わず、入力 Error を返す
    auto invalidNode = ownedDevice->query_memory_budget(cue::VideoMemorySegment::Local, warpInfo.try_value()->nodeCount);
    if (invalidNode.has_value() || invalidNode.try_error()->category != cue::ErrorCategory::InvalidArgument)
    {
        return 13;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    if (SUCCEEDED(renderDevice->adapter()->QueryInterface(IID_PPV_ARGS(&adapter))))
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO native{};
        for (const auto [segment, nativeSegment] :
             std::array{std::pair{cue::VideoMemorySegment::Local, DXGI_MEMORY_SEGMENT_GROUP_LOCAL},
                        std::pair{cue::VideoMemorySegment::NonLocal, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL}})
        {
            const auto nativeResult = adapter->QueryVideoMemoryInfo(0, nativeSegment, &native);
            auto memory = abstractDevice.query_memory_budget(segment);
            if (memory.has_value() != SUCCEEDED(nativeResult))
            {
                return 14;
            }
        }
    }
    // 通常選択が WARP になった環境で HardwareOnly が暗黙に WARP を採用しないことも確認する
    const bool hasHardware = !renderDevice->is_software_adapter();
    adapter.Reset();
    ownedDevice.reset();
    renderDevice.reset();
    auto hardware = cue::dx12::DX12RenderDevice::create(cue::dx12::AdapterSelection::HardwareOnly);
    if (hardware.has_value() != hasHardware ||
        (hardware.has_value() && (*hardware.try_value())->is_software_adapter()) ||
        (!hardware.has_value() && hardware.try_error()->operation.empty()))
    {
        return 15;
    }
    return 0;
}
