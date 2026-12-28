#include "AppValidation.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Command Line の型は Win32 の型宣言後に Include する
#include <shellapi.h>

#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <Foundation/Windows/UtfConversion.h>
#include <FrameGraph/FrameGraph.h>
#include <Platform/FileSystem.h>
#include <RHI/RenderDevice.h>
#include <WindowsHost/WindowsHost.h>

namespace cue
{
namespace
{
/// @brief 行列は Locale 非依存・round-trip 精度で出力し、Math の値を再解釈しない
void append_matrix(std::string &a_text, const char *a_name, const std::optional<math::float4x4> &a_matrix)
{
    a_text += a_name;
    a_text += '=';
    if (a_matrix)
    {
        for (std::size_t row = 0; row < 4; ++row)
            for (std::size_t column = 0; column < 4; ++column)
            {
                if (row || column)
                    a_text += ',';
                std::array<char, 64> value{};
                const auto written =
                    std::to_chars(value.data(), value.data() + value.size(), a_matrix->values[row][column],
                                  std::chars_format::general, std::numeric_limits<float>::max_digits10);
                a_text.append(value.data(), written.ptr);
            }
    }
    a_text += '\n';
}

/// @brief 製品の UI 合成後の Color を明示された一枚だけ取得する
class AppValidationCapturePass final : public FrameGraphPass
{
public:
    /// @brief Host が GPU 完了まで保つ撮影状態を借用する
    AppValidationCapturePass(AppValidationImage &a_image, bool a_useOutput)
        : m_image(a_image), m_useOutput(a_useOutput)
    {
    }

    /// @brief 通常の描画 Pass と区別できる計測名を返す
    const char *name() const noexcept override
    {
        return "AppValidation.CaptureColor";
    }

    /// @brief FinalColor を描画した Graphics Queue 上で Copy を記録する
    QueueType type() const noexcept override
    {
        return QueueType::Graphics;
    }

    /// @brief 拡大後に UI を合成した場合は表示先から取得する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto color = a_builder.get_texture(m_useOutput ? "BackBuffer" : "FinalColorTexture");
        if (!color.has_value())
        {
            return Result<void>::failure(*color.try_error());
        }
        m_color = color.take_value();
        return Result<void>::success();
    }

    /// @brief 描画後に CopySource へ遷移し、後段の表示用状態への復帰は Graph に委ねる
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_color, FrameGraphAccess::Read, FrameGraphResourceState::CopySource);
    }

    /// @brief 撮影 Frame の実寸に合わせて、CPU が読める Buffer を割り当てる
    Result<void> execute(FrameGraphContext &a_context) override
    {
        if (!m_image.shouldCopy)
        {
            return Result<void>::success();
        }
        auto *native = dynamic_cast<dx12::DX12FrameGraphContext *>(&a_context);
        auto *color = native ? native->resource(m_color) : nullptr;
        if (!color)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameApp.capture.color"});
        }
        const auto description = color->GetDesc();
        if (description.Format != DXGI_FORMAT_R8G8B8A8_UNORM && description.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameApp.capture.format"});
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        const auto foundDevice = color->GetDevice(IID_PPV_ARGS(&device));
        if (FAILED(foundDevice))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GameApp.capture.device", foundDevice});
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 byteSize = 0;
        device->GetCopyableFootprints(&description, 0, 1, 0, &footprint, nullptr, nullptr, &byteSize);
        auto readback = dx12::DX12GpuResource::create_buffer(*device.Get(), {byteSize, GpuMemoryUsage::Readback},
                                                            L"CueEngine App Validation Color");
        if (!readback.has_value())
        {
            return Result<void>::failure(*readback.try_error());
        }

        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = color;
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = (*readback.try_value())->resource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = footprint;
        native->command_list().CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        m_image.readback = readback.take_value();
        m_image.byteSize = byteSize;
        m_image.width = footprint.Footprint.Width;
        m_image.height = footprint.Footprint.Height;
        m_image.rowPitch = footprint.Footprint.RowPitch;
        m_image.isBgra = description.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        return Result<void>::success();
    }

private:
    AppValidationImage &m_image;
    FrameGraphResourceHandle m_color;
    bool m_useOutput;
};
} // namespace

AppValidationImage::AppValidationImage() = default;
AppValidationImage::~AppValidationImage() = default;

Result<AppValidationOptions> read_app_validation_options()
{
    using OptionsResult = Result<AppValidationOptions>;
    try
    {
        int count = 0;
        auto **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!arguments)
            return OptionsResult::failure({ErrorCategory::PlatformFailure, "GameApp.arguments", GetLastError()});
        const auto release = [](wchar_t **a_values) { LocalFree(a_values); };
        std::unique_ptr<wchar_t *, decltype(release)> owned(arguments, release);
        AppValidationOptions options;
        options.isRequested = count > 1;
        for (int index = 1; index < count; ++index)
        {
            auto argument = utf16_to_utf8(arguments[index]);
            if (!argument.has_value())
                return OptionsResult::failure(*argument.try_error());
            const auto &key = *argument.try_value();
            if (key == "--warp" && !options.isWarp)
                options.isWarp = true;
            else if (key == "--validate-only" && !options.isValidateOnly)
                options.isValidateOnly = true;
            else if (key == "--validation-gpu" && !options.measuresGpu)
                options.measuresGpu = true;
            else if ((key == "--frames" || key == "--validation-report" || key == "--validation-image" ||
                      key == "--pso-cache-directory") &&
                     ++index < count)
            {
                auto value = utf16_to_utf8(arguments[index]);
                if (!value.has_value())
                    return OptionsResult::failure(*value.try_error());
                const auto &text = *value.try_value();
                if (key == "--frames" && options.maxFrames == 0)
                {
                    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), options.maxFrames);
                    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || options.maxFrames == 0 ||
                        options.maxFrames > 1'000'000)
                        return OptionsResult::failure({ErrorCategory::InvalidArgument, "GameApp.frames"});
                }
                else if (key != "--frames")
                {
                    auto &destination = key == "--validation-report" ? options.report :
                        (key == "--validation-image" ? options.image : options.pipelineCacheDirectory);
                    if (destination)
                        return OptionsResult::failure({ErrorCategory::InvalidArgument, "GameApp.duplicate_argument"});
                    auto file = Path::create(text);
                    if (!file.has_value() || !file.try_value()->is_absolute())
                        return OptionsResult::failure({ErrorCategory::InvalidArgument,
                                                       key == "--validation-report" ? "GameApp.report_path"
                                                       : key == "--validation-image" ? "GameApp.capture_path"
                                                                                     : "GameApp.pso_cache_path"});
                    destination = file.take_value();
                }
                else
                    return OptionsResult::failure({ErrorCategory::InvalidArgument, "GameApp.duplicate_argument"});
            }
            else
                return OptionsResult::failure({ErrorCategory::InvalidArgument, "GameApp.argument"});
        }
        // 描画計測は有限の実行から結果を回収できる場合に限定する
        if (((options.measuresGpu || options.image) && (options.maxFrames == 0 || options.isValidateOnly)) ||
            (options.measuresGpu && !options.report))
        {
            return OptionsResult::failure({ErrorCategory::InvalidArgument, "GameApp.validation_capture_arguments"});
        }
        return OptionsResult::success(std::move(options));
    }
    catch (...)
    {
        return OptionsResult::failure({ErrorCategory::Fatal, "GameApp.arguments.exception"});
    }
}

void observe_app_snapshot(AppValidationMetrics &a_metrics, const SceneRenderSnapshot &a_snapshot)
{
    a_metrics.meshCount = a_snapshot.objects.size();
    if (a_metrics.meshCount > a_metrics.peakMeshCount)
    {
        a_metrics.peakMeshCount = a_metrics.meshCount;
    }
    a_metrics.hasCamera = a_snapshot.camera.has_value();
    if (!a_snapshot.objects.empty())
    {
        if (!a_metrics.initialWorld)
            a_metrics.initialWorld = a_snapshot.objects.front().world;
        a_metrics.finalWorld = a_snapshot.objects.front().world;
    }
}

Result<void> sample_app_gpu(AppValidationMetrics &a_metrics, const WindowsHost &a_host, const IRenderDevice &a_device)
{
    auto performance = a_host.graph_performance();
    if (!performance.has_value())
    {
        return Result<void>::failure(*performance.try_error());
    }
    const auto &graph = *performance.try_value();
    if (graph.completedGpuFrames == 0 ||
        (!a_metrics.gpuSamples.empty() && a_metrics.gpuSamples.back().frame == graph.completedGpuFrames))
    {
        return Result<void>::success();
    }
    auto memory = a_device.query_memory_budget(VideoMemorySegment::Local);
    if (!memory.has_value())
    {
        return Result<void>::failure(*memory.try_error());
    }
    AppValidationGpuSample sample;
    sample.frame = graph.completedGpuFrames;
    sample.localVideoMemoryBytes = memory.try_value()->currentUsageBytes;
    for (const auto &pass : graph.gpuPasses)
    {
        if (!pass.isAvailable)
        {
            continue;
        }
        const auto nanoseconds = pass.duration.count();
        if (pass.queue == QueueType::Graphics)
        {
            sample.graphicsPassNanoseconds += nanoseconds;
        }
        if (pass.name == "MeshPass")
        {
            sample.meshNanoseconds = nanoseconds;
        }
        else if (pass.name == "Scene.ClusterLights")
        {
            sample.clusterLightsNanoseconds = nanoseconds;
        }
        else if (pass.name == "DeferredLighting")
        {
            sample.deferredLightingNanoseconds = nanoseconds;
        }
    }
    a_metrics.gpuSamples.push_back(sample);
    return Result<void>::success();
}

Result<void> add_app_validation_capture(FrameGraph &a_graph, AppValidationImage &a_image)
{
    return a_graph.add_pass(std::make_unique<AppValidationCapturePass>(a_image, a_graph.output_viewport().width != 0));
}

Result<void> write_app_validation_image(IFileSystem &a_files, const Path &a_path, AppValidationImage &a_image)
{
    // 読み込みや File 保存に失敗しても、Device 停止前に GPU 参照を回収する
    auto readback = std::move(a_image.readback);
    if (!readback)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameApp.capture.not_rendered"});
    }
    try
    {
        std::vector<std::byte> colors(static_cast<std::size_t>(a_image.byteSize));
        auto read = readback->read(0, colors);
        if (!read.has_value())
        {
            return read;
        }
        std::string pixels = "P6\n" + std::to_string(a_image.width) + ' ' + std::to_string(a_image.height) + "\n255\n";
        pixels.reserve(pixels.size() + std::size_t{a_image.width} * a_image.height * 3);
        const std::size_t red = a_image.isBgra ? 2 : 0;
        const std::size_t blue = a_image.isBgra ? 0 : 2;
        for (std::size_t y = 0; y < a_image.height; ++y)
        {
            const auto *row = colors.data() + y * a_image.rowPitch;
            for (std::size_t x = 0; x < a_image.width; ++x)
            {
                const auto *pixel = row + x * 4;
                pixels.push_back(std::to_integer<char>(pixel[red]));
                pixels.push_back(std::to_integer<char>(pixel[1]));
                pixels.push_back(std::to_integer<char>(pixel[blue]));
            }
        }
        auto written = a_files.replace_file(a_path, std::as_bytes(std::span(pixels.data(), pixels.size())));
        return written.has_value() ? Result<void>::success() : Result<void>::failure(*written.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "GameApp.capture.image_buffer"});
    }
}

Result<void> write_app_validation_report(IFileSystem &a_files, const AppValidationOptions &a_options,
                                            const AppValidationMetrics &a_metrics)
{
    if (!a_options.report)
        return Result<void>::success();
    try
    {
        std::string text = "formatVersion=1\n";
        text += "staticRegistration=" + std::string(a_metrics.isStaticRegistration ? "true\n" : "false\n");
        text += "completedSimulationTicks=" + std::to_string(a_metrics.completedSimulationTicks) + '\n';
        text += "completedRenders=" + std::to_string(a_metrics.completedRenders) + '\n';
        text += "textureOverrideFrames=" + std::to_string(a_metrics.textureOverrideFrames) + '\n';
        text += "textureBudgetRejections=" + std::to_string(a_metrics.textureBudgetRejections) + '\n';
        text += "startupTextureTableSlots=" + std::to_string(a_metrics.startupTextureTableSlots) + '\n';
        text += "startupResidentTextureCount=" + std::to_string(a_metrics.startupResidentTextureCount) + '\n';
        text += "startupResidentTextureBytes=" + std::to_string(a_metrics.startupResidentTextureBytes) + '\n';
        text += "peakResidentTextureCount=" + std::to_string(a_metrics.peakResidentTextureCount) + '\n';
        text += "peakResidentTextureBytes=" + std::to_string(a_metrics.peakResidentTextureBytes) + '\n';
        text += "finalResidentTextureCount=" + std::to_string(a_metrics.finalResidentTextureCount) + '\n';
        text += "reclaimedMeshRanges=" + std::to_string(a_metrics.reclaimedMeshRanges) + '\n';
        text += "meshCount=" + std::to_string(a_metrics.meshCount) + '\n';
        text += "peakMeshCount=" + std::to_string(a_metrics.peakMeshCount) + '\n';
        text += "startupPsoMemoryHits=" + std::to_string(a_metrics.startupPsoMemoryHits) + '\n';
        text += "startupPsoCreations=" + std::to_string(a_metrics.startupPsoCreations) + '\n';
        text += "startupPsoDiskHits=" + std::to_string(a_metrics.startupPsoDiskHits) + '\n';
        text += "startupPsoDiskMisses=" + std::to_string(a_metrics.startupPsoDiskMisses) + '\n';
        text += "startupPsoDiskRejected=" + std::to_string(a_metrics.startupPsoDiskRejected) + '\n';
        text += "startupPsoDiskLoadFailures=" + std::to_string(a_metrics.startupPsoDiskLoadFailures) + '\n';
        text += "startupPsoDiskSaveFailures=" + std::to_string(a_metrics.startupPsoDiskSaveFailures) + '\n';
        text += "startupPsoCreationNanoseconds=" + std::to_string(a_metrics.startupPsoCreationNanoseconds) + '\n';
        text += "hostInitializationNanoseconds=" + std::to_string(a_metrics.hostInitializationNanoseconds) + '\n';
        text += "hasCamera=" + std::string(a_metrics.hasCamera ? "true\n" : "false\n");
        text += "normalShutdown=" + std::string(a_metrics.hasNormalShutdown ? "true\n" : "false\n");
        append_matrix(text, "initialWorld", a_metrics.initialWorld);
        append_matrix(text, "finalWorld", a_metrics.finalWorld);
        if (a_options.measuresGpu)
        {
            text += "gpuAdapter=" + a_metrics.adapterName + '\n';
            text += "gpuFrameColumns=completedFrame,meshNs,clusterLightsNs,deferredLightingNs,graphicsPassNs,localVideoMemoryBytes\n";
            for (const auto &sample : a_metrics.gpuSamples)
            {
                text += "gpuFrame=" + std::to_string(sample.frame) + ',' + std::to_string(sample.meshNanoseconds) +
                        ',' + std::to_string(sample.clusterLightsNanoseconds) + ',' +
                        std::to_string(sample.deferredLightingNanoseconds) + ',' +
                        std::to_string(sample.graphicsPassNanoseconds) + ',' +
                        std::to_string(sample.localVideoMemoryBytes) + '\n';
            }
        }
        auto written = a_files.replace_file(*a_options.report, std::as_bytes(std::span(text.data(), text.size())));
        return written.has_value() ? Result<void>::success() : Result<void>::failure(*written.try_error());
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "GameApp.report.exception"});
    }
}
} // namespace cue
