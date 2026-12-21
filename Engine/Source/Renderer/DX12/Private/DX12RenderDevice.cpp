#include <DX12/DX12RenderDevice.h>

#include <cstdint>
#include <new>
#include <optional>
#include <string_view>
#include <utility>

#include <d3d12sdklayers.h>
#include <d3dcommon.h>

#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
namespace
{
constexpr D3D_FEATURE_LEVEL k_featureLevels[] = {
    D3D_FEATURE_LEVEL_12_2,
    D3D_FEATURE_LEVEL_12_1,
    D3D_FEATURE_LEVEL_12_0,
    D3D_FEATURE_LEVEL_11_1,
    D3D_FEATURE_LEVEL_11_0,
};

/// @brief HRESULT を操作名とともに共通 Error へ変換する
Error gpu_error(const char* a_operation, HRESULT a_result)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_result)};
}

/// @brief RHI へ D3D12 の列挙値を出さず、バージョンの各部分を返す
GraphicsVersion feature_version(D3D_FEATURE_LEVEL a_level) noexcept
{
    const auto encoded = static_cast<std::uint32_t>(a_level);
    return {encoded >> 12, (encoded >> 8) & 0xfu};
}

/// @brief 新しい Shader Model を知らない Runtime でも、照会が通る上限まで下げて取得する
HRESULT query_shader_model(ID3D12Device &a_device, GraphicsVersion &a_version) noexcept
{
    for (auto model = static_cast<unsigned>(D3D_HIGHEST_SHADER_MODEL); model >= D3D_SHADER_MODEL_5_1;
         model = model == D3D_SHADER_MODEL_6_0 ? D3D_SHADER_MODEL_5_1 : model - 1)
    {
        D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{static_cast<D3D_SHADER_MODEL>(model)};
        const auto result =
            a_device.CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel));
        if (SUCCEEDED(result))
        {
            const auto encoded = static_cast<std::uint32_t>(shaderModel.HighestShaderModel);
            a_version = {encoded >> 4, encoded & 0xfu};
            return S_OK;
        }
        if (result != E_INVALIDARG)
        {
            return result;
        }
    }
    return DXGI_ERROR_UNSUPPORTED;
}

/// @brief 画面出力を持つ Basic Render Driver は Software Flag が付かない場合も実 GPU の候補から除く
constexpr bool is_software_adapter_desc(UINT a_flags, std::wstring_view a_description) noexcept
{
    return (a_flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || a_description == L"Microsoft Basic Render Driver";
}

static_assert(is_software_adapter_desc(0, L"Microsoft Basic Render Driver"));
static_assert(is_software_adapter_desc(DXGI_ADAPTER_FLAG_SOFTWARE, L"Software Adapter"));
static_assert(!is_software_adapter_desc(0, L"Hardware Adapter"));

/// @brief Device 喪失やメモリ不足を非対応として別 Adapter や WARP で隠さない
constexpr bool is_device_failure(HRESULT a_status) noexcept
{
    return a_status == E_OUTOFMEMORY || a_status == DXGI_ERROR_DEVICE_REMOVED ||
           a_status == DXGI_ERROR_DEVICE_RESET || a_status == DXGI_ERROR_DEVICE_HUNG ||
           a_status == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

/// @brief Device を作成できても基本の VS / PS / CS を実行できない候補を公開しない
Result<void> create_device(IDXGIAdapter1 *a_adapter, Microsoft::WRL::ComPtr<ID3D12Device> &a_device,
                           D3D_FEATURE_LEVEL &a_featureLevel, GraphicsVersion &a_shaderModel, bool a_isWarp)
{
    HRESULT result = E_FAIL;
    for (D3D_FEATURE_LEVEL level : k_featureLevels)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> candidate;
        result = D3D12CreateDevice(a_adapter, level, IID_PPV_ARGS(&candidate));
        if (FAILED(result))
        {
            if (is_device_failure(result))
            {
                break;
            }
            continue;
        }

        // Feature Level を下げても同じ Adapter の Shader Model は変わらない
        GraphicsVersion model;
        const auto queried = query_shader_model(*candidate.Get(), model);
        if (is_device_failure(queried))
        {
            return Result<void>::failure(gpu_error("DX12RenderDevice.query_shader_model", queried));
        }
        if (FAILED(queried) || model.major < 6)
        {
            const auto operation = a_isWarp ? "DX12RenderDevice.warp_requires_shader_model_6_0"
                                            : "DX12RenderDevice.hardware_requires_shader_model_6_0";
            return Result<void>::failure(gpu_error(operation, FAILED(queried) ? queried : DXGI_ERROR_UNSUPPORTED));
        }
        a_device = std::move(candidate);
        a_featureLevel = level;
        a_shaderModel = model;
        return Result<void>::success();
    }
    return Result<void>::failure(gpu_error("D3D12CreateDevice", result));
}
} // namespace

/// @brief create の内部でのみ Device を持たない中間状態を作る
DX12RenderDevice::DX12RenderDevice(CreateToken)
{
}

/// @brief DXGI Factory、Adapter、D3D12 Device を順に構築する
Result<std::unique_ptr<DX12RenderDevice>> DX12RenderDevice::create(AdapterSelection a_selection)
{
    using DeviceResult = Result<std::unique_ptr<DX12RenderDevice>>;
    auto context = std::make_unique<DX12RenderDevice>(CreateToken{});
    bool hasDebugLayer = false;

#if defined(_DEBUG) && !defined(CUE_SHIPPING)
    // 利用可能な Debug Layer と GPU Validation を Device 生成前に有効化する
    Microsoft::WRL::ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
    {
        // Device 生成前に D3D12 Debug Layer を有効化する
        debug->EnableDebugLayer();
        hasDebugLayer = true;

        Microsoft::WRL::ComPtr<ID3D12Debug1> gpuValidation;
        if (SUCCEEDED(debug.As(&gpuValidation)))
        {
            // GPU 実行時の不正アクセスを検出する検証を有効化する
            gpuValidation->SetEnableGPUBasedValidation(true);
        }
    }

    // Device Removed 時の原因を追跡できるよう DRED を先に設定する
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings> deviceRemoved;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&deviceRemoved))))
    {
        // Device 喪失時に実行済み Command の追跡情報を残す
        deviceRemoved->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        // Device 喪失時の GPU Page Fault 情報を残す
        deviceRemoved->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }
#endif

    // DXGI Debug Component だけがない場合は通常 Factory で継続する
    const UINT factoryFlags = hasDebugLayer ? DXGI_CREATE_FACTORY_DEBUG : 0;
    HRESULT result = CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&context->m_factory));
    if (result == DXGI_ERROR_SDK_COMPONENT_MISSING && factoryFlags != 0)
    {
        // Adapter 列挙と SwapChain 生成に使う DXGI Factory を生成する
        result = CreateDXGIFactory2(0, IID_PPV_ARGS(&context->m_factory));
    }
    if (FAILED(result))
    {
        return DeviceResult::failure(gpu_error("CreateDXGIFactory2", result));
    }
    constexpr char k_factoryName[] = "CueEngine DXGI Factory";
    result = context->m_factory->SetPrivateData(WKPDID_D3DDebugObjectName, sizeof(k_factoryName) - 1, k_factoryName);
    if (FAILED(result))
    {
        report_log_error("DX12RenderDevice", gpu_error("IDXGIFactory.SetPrivateData", result),
                     LogLevel::Warning);
    }

    // すべての実 GPU が利用できなかった場合にも、最後の列挙終了ではなく失敗理由を返す
    std::optional<Error> hardwareFailure;
    if (a_selection != AdapterSelection::Warp)
    {
        // 省電力または高性能の要求に合わせて Adapter の列挙順を選ぶ
        const auto preference = a_selection == AdapterSelection::HardwareMinimumPower
                                    ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                                    : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
        // 利用可能な Hardware Adapter を列挙し、Device 生成を試す
        for (UINT index = 0;; ++index)
        {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> candidate;
            result = context->m_factory->EnumAdapterByGpuPreference(index, preference,
                                                                      IID_PPV_ARGS(&candidate));
            if (result == DXGI_ERROR_NOT_FOUND)
            {
                break;
            }
            if (FAILED(result))
            {
                return DeviceResult::failure(gpu_error("IDXGIFactory.EnumAdapterByGpuPreference", result));
            }
            DXGI_ADAPTER_DESC1 desc{};
            result = candidate->GetDesc1(&desc);
            if (FAILED(result))
            {
                return DeviceResult::failure(gpu_error("IDXGIAdapter.GetDesc1", result));
            }
            if (is_software_adapter_desc(desc.Flags, desc.Description))
            {
                continue;
            }
            auto created = create_device(candidate.Get(), context->m_device, context->m_featureLevel,
                                         context->m_shaderModel, false);
            if (created.has_value())
            {
                context->m_adapter = std::move(candidate);
                break;
            }
            const auto &failure = *created.try_error();
            if (is_device_failure(static_cast<HRESULT>(failure.nativeCode)))
            {
                return DeviceResult::failure(failure);
            }
            hardwareFailure = failure;
        }
    }

    if (!context->m_adapter)
    {
        if (a_selection == AdapterSelection::HardwareOnly || a_selection == AdapterSelection::HardwareMinimumPower)
        {
            if (hardwareFailure)
            {
                return DeviceResult::failure(std::move(*hardwareFailure));
            }
            const auto operation = a_selection == AdapterSelection::HardwareOnly
                                       ? "DX12RenderDevice.hardware_unavailable"
                                       : "DX12RenderDevice.minimum_power_hardware";
            return DeviceResult::failure(gpu_error(operation, DXGI_ERROR_NOT_FOUND));
        }
        if (hardwareFailure)
        {
            report_log_error("DX12RenderDevice", *hardwareFailure, LogLevel::Warning);
        }
        // Hardware が利用できない環境だけ WARP を試す
        result = context->m_factory->EnumWarpAdapter(IID_PPV_ARGS(&context->m_adapter));
        if (FAILED(result))
        {
            return DeviceResult::failure(gpu_error("IDXGIFactory.EnumWarpAdapter", result));
        }
        auto created = create_device(context->m_adapter.Get(), context->m_device, context->m_featureLevel,
                                     context->m_shaderModel, true);
        if (!created.has_value())
        {
            return DeviceResult::failure(*created.try_error());
        }
        context->m_isWarp = true;
    }

    // 選択結果を PIX と Debug Layer で識別できる名前にする
    constexpr std::string_view k_warpName = "CueEngine WARP Adapter";
    constexpr std::string_view k_hardwareName = "CueEngine Hardware Adapter";
    const std::string_view adapterName = context->m_isWarp ? k_warpName : k_hardwareName;
    result = context->m_adapter->SetPrivateData(WKPDID_D3DDebugObjectName,
                                                static_cast<UINT>(adapterName.size()), adapterName.data());
    if (FAILED(result))
    {
        report_log_error("DX12RenderDevice", gpu_error("IDXGIAdapter.SetPrivateData", result),
                     LogLevel::Warning);
    }
    result = context->m_device->SetName(L"CueEngine DX12 Device");
    if (FAILED(result))
    {
        report_log_error("DX12RenderDevice", gpu_error("ID3D12Device.SetName", result),
                     LogLevel::Warning);
    }

#if defined(_DEBUG) && !defined(CUE_SHIPPING)
    if (hasDebugLayer)
    {
        Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
        result = context->m_device.As(&infoQueue);
        if (result != E_NOINTERFACE && FAILED(result))
        {
            return DeviceResult::failure(gpu_error("ID3D12Device.QueryInterface.InfoQueue", result));
        }
        if (infoQueue)
        {
            // GPU 検証の Warning も見落とさず、発生箇所で停止する
            result = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, true);
            if (FAILED(result))
            {
                return DeviceResult::failure(gpu_error("ID3D12InfoQueue.SetBreakOnSeverity.Corruption", result));
            }
            result = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, true);
            if (FAILED(result))
            {
                return DeviceResult::failure(gpu_error("ID3D12InfoQueue.SetBreakOnSeverity.Error", result));
            }
            result = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, true);
            if (FAILED(result))
            {
                return DeviceResult::failure(gpu_error("ID3D12InfoQueue.SetBreakOnSeverity.Warning", result));
            }
            result = infoQueue->SetBreakOnID(D3D12_MESSAGE_ID_FENCE_ZERO_WAIT, true);
            if (FAILED(result))
            {
                return DeviceResult::failure(gpu_error("ID3D12InfoQueue.SetBreakOnID.FENCE_ZERO_WAIT", result));
            }
        }
    }
#endif

    return DeviceResult::success(std::move(context));
}

/// @brief 本体の生存中だけ Device を借用する
ID3D12Device* DX12RenderDevice::device() const noexcept
{
    return m_device.Get();
}

/// @brief 本体の生存中だけ Factory を借用する
IDXGIFactory6* DX12RenderDevice::factory() const noexcept
{
    return m_factory.Get();
}

/// @brief 本体の生存中だけ Adapter を借用する
IDXGIAdapter1* DX12RenderDevice::adapter() const noexcept
{
    return m_adapter.Get();
}

/// @brief 選択した Adapter が WARP か返す
bool DX12RenderDevice::is_warp() const noexcept
{
    return m_isWarp;
}

/// @brief 共通契約で Software Adapter の選択結果を返す
bool DX12RenderDevice::is_software_adapter() const noexcept
{
    return m_isWarp;
}

Result<RenderDeviceInfo> DX12RenderDevice::query_info() const
{
    using infoResult = Result<RenderDeviceInfo>;
    try
    {
        DXGI_ADAPTER_DESC1 desc{};
        const auto identity = m_adapter->GetDesc1(&desc);
        if (FAILED(identity))
        {
            return infoResult::failure(gpu_error("IDXGIAdapter.GetDesc1", identity));
        }
        auto name = utf16_to_utf8(desc.Description);
        if (!name.has_value())
        {
            return infoResult::failure(*name.try_error());
        }

        RenderDeviceInfo info;
        info.adapterName = name.take_value();
        info.featureLevel = feature_version(m_featureLevel);
        info.nodeCount = m_device->GetNodeCount();
        info.dedicatedVideoMemoryBytes = desc.DedicatedVideoMemory;
        info.sharedSystemMemoryBytes = desc.SharedSystemMemory;

        // Driver Package が同じバージョンを使うため、IDXGIDevice を指定して照会する
        LARGE_INTEGER driver{};
        if (SUCCEEDED(m_adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver)) && driver.QuadPart != 0)
        {
            const auto encoded = static_cast<std::uint64_t>(driver.QuadPart);
            info.driverVersion = GraphicsDriverVersion{static_cast<std::uint16_t>(encoded >> 48),
                                                        static_cast<std::uint16_t>(encoded >> 32),
                                                        static_cast<std::uint16_t>(encoded >> 16),
                                                        static_cast<std::uint16_t>(encoded)};
        }
        info.shaderModel = m_shaderModel;

        // 新しい照会への非対応と、対応した照会で機能なしと判明した場合を区別する
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
        {
            info.resourceBindingTier = static_cast<std::uint32_t>(options.ResourceBindingTier);
        }
        D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture, sizeof(architecture))))
        {
            info.isUnifiedMemory = architecture.UMA != FALSE;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
        {
            info.hasRayTracing = options5.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
            // WARP は Tier 1.1 を報告しても既知の交差を見落とす場合がある
            // 生の DXR 対応状況は維持し、Scene の Inline RayQuery は実 GPU に限定する
            info.hasInlineRayTracing = !m_isWarp && options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
                                       info.shaderModel &&
                                       (info.shaderModel->major > 6 ||
                                        (info.shaderModel->major == 6 && info.shaderModel->minor >= 5));
            info.renderPassTier = static_cast<std::uint32_t>(options5.RenderPassesTier);
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6{};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options6, sizeof(options6))))
        {
            info.shadingRateTier = static_cast<std::uint32_t>(options6.VariableShadingRateTier);
            if (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2)
            {
                info.shadingRateTileSize = options6.ShadingRateImageTileSize;
            }
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))))
        {
            info.hasEnhancedBarriers = options12.EnhancedBarriersSupported != FALSE;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
        if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7))))
        {
            info.hasMeshShaders = options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
        }
        return infoResult::success(std::move(info));
    }
    catch (const std::bad_alloc &)
    {
        return infoResult::failure({ErrorCategory::PlatformFailure, "DX12RenderDevice.query_info.allocation"});
    }
}

Result<VideoMemoryBudget> DX12RenderDevice::query_memory_budget(VideoMemorySegment a_segment,
                                                                std::uint32_t a_nodeIndex) const
{
    using budgetResult = Result<VideoMemoryBudget>;
    if (a_nodeIndex >= m_device->GetNodeCount() ||
        (a_segment != VideoMemorySegment::Local && a_segment != VideoMemorySegment::NonLocal))
    {
        return budgetResult::failure({ErrorCategory::InvalidArgument, "DX12RenderDevice.query_memory_budget"});
    }
    const auto removed = m_device->GetDeviceRemovedReason();
    if (FAILED(removed))
    {
        return budgetResult::failure(gpu_error("ID3D12Device.GetDeviceRemovedReason", removed));
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    const auto queried = m_adapter.As(&adapter);
    if (FAILED(queried))
    {
        return budgetResult::failure(gpu_error("IDXGIAdapter.QueryInterface.Adapter3", queried));
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    const auto segment = a_segment == VideoMemorySegment::Local ? DXGI_MEMORY_SEGMENT_GROUP_LOCAL
                                                                : DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL;
    const auto result = adapter->QueryVideoMemoryInfo(a_nodeIndex, segment, &memory);
    if (FAILED(result))
    {
        return budgetResult::failure(gpu_error("IDXGIAdapter3.QueryVideoMemoryInfo", result));
    }
    return budgetResult::success({memory.Budget, memory.CurrentUsage, memory.AvailableForReservation,
                                  memory.CurrentReservation});
}

/// @brief Device 生成時に採用した Feature Level を返す
D3D_FEATURE_LEVEL DX12RenderDevice::feature_level() const noexcept
{
    return m_featureLevel;
}
} // namespace cue::dx12
