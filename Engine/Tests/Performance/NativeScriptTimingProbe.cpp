#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Windows.h>
#include <psapi.h>

#include <tracy/Tracy.hpp>

#include <Foundation/CpuMemory.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>
#include <SceneRuntime/SceneInstantiation.h>
#include <ScriptRuntime/ScriptSystem.h>
#include <ScriptRuntime/Windows/WindowsGameModule.h>

namespace
{
using namespace std::chrono_literals;
constexpr auto k_delta = 16666667ns;
constexpr unsigned k_warmupTicks = 120;
constexpr unsigned k_sampleTicks = 600;

#if defined(CUE_SCRIPT_CPU_PROBE)
/// @brief 失敗時に推測で計測を続けず、操作名を出して中止する
template <typename T> bool succeeded(const cue::Result<T> &a_result)
{
    if (const auto *error = a_result.try_error())
    {
        std::fprintf(stderr, "%s\n", error->operation.c_str());
        return false;
    }
    return true;
}

/// @brief 再実行と他の方式で同じ Object / Script Identity を再生成する
std::string cube_id(unsigned a_index, bool a_isScript = false)
{
    char id[37]{};
    std::snprintf(id, sizeof(id), "%s-2e7c-4a5c-889e-%012u", a_isScript ? "40940000" : "40930000", a_index);
    return id;
}

/// @brief 既存の RotateCube の設定を維持して Script 数だけを変え、比較に使う Scene を保存する
cue::Result<cue::Scene> make_scene(cue::IFileSystem &a_files, const cue::Path &a_source,
                                  const cue::Path &a_output, unsigned a_count, bool a_sparse)
{
    using SceneResult = cue::Result<cue::Scene>;
    auto original = cue::Scene::load(a_files, a_source);
    if (!original.has_value())
    {
        return original;
    }
    auto descriptor = original.try_value()->descriptor();
    const auto cube = std::ranges::find(descriptor.objects, "Cube", &cue::SceneObjectDescriptor::name);
    const auto camera = std::ranges::find(descriptor.objects, "Camera", &cue::SceneObjectDescriptor::name);
    if (cube == descriptor.objects.end() || !cube->transform || cube->scripts.size() != 1 ||
        cube->scripts.front().typeId != "sample.RotateCube" || camera == descriptor.objects.end() ||
        !camera->scripts.empty())
    {
        return SceneResult::failure({cue::ErrorCategory::InvalidArgument, "NativeScriptProbe.sample_scene"});
    }
    const auto prototype = *cube;
    const auto view = *camera;
    descriptor.name = "RotateCube CPU Baseline";
    descriptor.objects.clear();
    const unsigned population = a_sparse ? 1000u : a_count;
    descriptor.objects.reserve(population + 1);
    for (unsigned index = 1; index <= population; ++index)
    {
        auto object = prototype;
        object.objectId = cube_id(index);
        object.name = "Cube " + std::to_string(index);
        if (index <= a_count)
        {
            object.scripts.front().instanceId = cube_id(index, true);
        }
        else
        {
            object.scripts.clear();
        }
        descriptor.objects.push_back(std::move(object));
    }
    descriptor.objects.push_back(view);
    auto scene = cue::Scene::create(std::move(descriptor));
    if (!scene.has_value())
    {
        return scene;
    }
    const auto text = scene.try_value()->serialize();
    if (!text.has_value())
    {
        return SceneResult::failure(*text.try_error());
    }
    const auto saved = a_files.write_all(a_output, std::as_bytes(std::span(*text.try_value())), true);
    return saved.has_value() ? std::move(scene) : SceneResult::failure(*saved.try_error());
}

/// @brief World を実 Game DLL で更新し、TracyX 接続前の Warmup と採取区間を分ける
int measure(cue::World &a_world, cue::SceneInstanceHandle a_scene, unsigned a_count,
            cue::ScriptSystem &a_scripts, bool a_rebuild)
{
    if (!succeeded(a_world.initialize()))
    {
        return 1;
    }
    for (unsigned tick = 0; tick < k_warmupTicks; ++tick)
    {
        if (a_rebuild)
        {
            a_scripts.invalidate_schedule();
        }
        if (!succeeded(a_world.update(k_delta)))
        {
            return 1;
        }
    }
    const auto entity = a_world.find_by_id(a_scene, cube_id(a_count));
    if (!succeeded(entity))
    {
        return 1;
    }
    const auto before = a_world.get_component<cue::TransformComponent>(*entity.try_value());
    if (!succeeded(before))
    {
        return 1;
    }
    const auto initial = (*before.try_value())->local().rotation;
    std::puts("READY");
    std::fflush(stdout);
    const auto deadline = std::chrono::steady_clock::now() + 25s;
    while (!TracyIsConnected && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(5ms);
    }
    const auto memoryBefore = cue::cpu_memory_statistics(cue::CpuMemoryUse::Script);
    const auto buildsBefore = a_scripts.schedule_builds();
    for (unsigned tick = 0; tick < k_sampleTicks; ++tick)
    {
        if (!TracyIsConnected)
        {
            std::fputs("TracyX disconnected or capture did not start\n", stderr);
            return 1;
        }
        if (a_rebuild)
        {
            a_scripts.invalidate_schedule();
        }
        ZoneScopedN("ScriptProbe.WorldUpdate");
        if (!succeeded(a_world.update(k_delta)))
        {
            return 1;
        }
    }
    const auto memoryAfter = cue::cpu_memory_statistics(cue::CpuMemoryUse::Script);
    const auto builds = a_scripts.schedule_builds() - buildsBefore;
    std::printf("schedule_builds=%llu script_pmr_allocations=%zu script_pmr_live_bytes=%zu script_pmr_peak_bytes=%zu\n",
                static_cast<unsigned long long>(builds), memoryAfter.allocationCount - memoryBefore.allocationCount,
                memoryAfter.allocatedBytes, memoryAfter.peakAllocatedBytes);
    if (builds != (a_rebuild ? k_sampleTicks : 0u))
    {
        std::fputs("Script schedule rebuild count mismatch\n", stderr);
        return 1;
    }
    const auto after = a_world.get_component<cue::TransformComponent>(*entity.try_value());
    if (!succeeded(after))
    {
        return 1;
    }
    const auto final = (*after.try_value())->local().rotation;
    const float dot = initial.x * final.x + initial.y * final.y + initial.z * final.z + initial.w * final.w;
    // 採取した 10 秒で 900 度進むことを検証し、無効な Script を計測へ混ぜない
    if (std::abs(dot) > 0.001f || !succeeded(a_world.shutdown()))
    {
        std::fputs("RotateCube final rotation did not match the baseline\n", stderr);
        return 1;
    }
    // 計測区間を抜けてから、ホストや TracyX 自体も含むプロセス全体のピークを一度だけ記録する
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
    {
        return 1;
    }
    std::printf("peak_working_set_bytes=%zu\n", counters.PeakWorkingSetSize);
    std::printf("OK scripts=%u warmup=%u samples=%u dt_ns=%lld final_rotation_dot=%.7f\n", a_count, k_warmupTicks,
                k_sampleTicks, static_cast<long long>(k_delta.count()), static_cast<double>(dot));
    return 0;
}
#endif
} // namespace

/// @brief 実 Scene と DLL を使うヘッドレスの現行 C++ 計測を開始する
int wmain(int a_count, wchar_t **a_arguments)
{
#if defined(CUE_SCRIPT_CPU_PROBE)
    if (a_count < 5 || a_count > 7)
    {
        std::fputs("Usage: CueNativeScriptTimingProbe <dll> <RotateCube.cuescene> <scene-output> <count> "
                   "[--sparse] [--rebuild]\n", stderr);
        return 1;
    }
    bool sparse = false;
    bool rebuild = false;
    for (int index = 5; index < a_count; ++index)
    {
        const std::wstring_view option(a_arguments[index]);
        if (option == L"--sparse")
        {
            sparse = true;
        }
        else if (option == L"--rebuild")
        {
            rebuild = true;
        }
        else
        {
            return 1;
        }
    }
    auto modulePath = cue::utf16_to_utf8(a_arguments[1]);
    auto sourcePath = cue::utf16_to_utf8(a_arguments[2]);
    auto outputPath = cue::utf16_to_utf8(a_arguments[3]);
    auto countText = cue::utf16_to_utf8(a_arguments[4]);
    if (!succeeded(modulePath) || !succeeded(sourcePath) || !succeeded(outputPath) || !succeeded(countText))
    {
        return 1;
    }
    const auto &text = *countText.try_value();
    unsigned count = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || count < 1 || count > 1000)
    {
        std::fputs("Script count must be between 1 and 1000\n", stderr);
        return 1;
    }
    auto dll = cue::Path::create(*modulePath.try_value());
    auto source = cue::Path::create(*sourcePath.try_value());
    auto output = cue::Path::create(*outputPath.try_value());
    auto files = cue::create_windows_file_system();
    if (!succeeded(dll) || !succeeded(source) || !succeeded(output) || !succeeded(files))
    {
        return 1;
    }
    auto module = cue::load_windows_game_module(*dll.try_value());
    if (!succeeded(module))
    {
        return 1;
    }
    // 計測前に実際にロードした DLL の ABI を記録し、旧 SDK と現行 SDK の取り違えを検出する
    std::printf("script_abi=%u\n", (*module.try_value())->api().abiVersion);
    auto scene = make_scene(**files.try_value(), *source.try_value(), *output.try_value(), count, sparse);
    auto scripts = cue::ScriptSystem::create(module.take_value());
    auto world = cue::World::create();
    if (!succeeded(scene) || !succeeded(scripts) || !succeeded(world))
    {
        return 1;
    }
    auto &owner = **world.try_value();
    auto &system = **scripts.try_value();
    auto instance = cue::instantiate_scene(*scene.try_value(), owner);
    if (!succeeded(instance) || !succeeded(cue::attach_scene_scripts(*scene.try_value(), owner, *instance.try_value())) ||
        !succeeded(owner.add_system(scripts.take_value())))
    {
        return 1;
    }
    return measure(owner, *instance.try_value(), count, system, rebuild);
#else
    (void)a_count;
    (void)a_arguments;
    std::fputs("Script CPU profiling is available in Debug and Development\n", stderr);
    return 1;
#endif
}
