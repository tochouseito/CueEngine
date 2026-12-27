#include <GameRuntime/GameStartup.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// Process 内 Module の検証だけに使い、製品の公開 API には依存させない
#include <psapi.h>

#include <Assets/AssetId.h>
#include <Assets/AssetPack.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/FileSystem.h>

#include "../Support/TemporaryFiles.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Game app process test line %d: %s\n", __LINE__, #__VA_ARGS__);                    \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Test が起動した Process の Timeout 回収を保証する
struct Process final
{
    HANDLE handle = nullptr;
    DWORD id = 0;
    /// @brief Test の異常終了でも専用子 Process を残さない
    ~Process()
    {
        if (handle)
        {
            if (WaitForSingleObject(handle, 0) == WAIT_TIMEOUT)
            {
                TerminateProcess(handle, 98);
                WaitForSingleObject(handle, 3000);
            }
            CloseHandle(handle);
        }
    }
};

struct PackageFiles final
{
    bool hasLooseScene = false;
    bool hasShaderInputs = false;
};

/// @brief 成功した Fixture Path を所有する
cue::Path path(cue::Result<cue::Path> a_value)
{
    return a_value.take_value();
}
/// @brief 所有 Fixture へ通常 File / Directory だけを複写し、Link を追わない
bool copy_tree(cue::IFileSystem &a_files, const cue::Path &a_source, const cue::Path &a_destination,
               PackageFiles &a_packageFiles)
{
    auto info = a_files.stat(a_source);
    if (!info.has_value() || !*info.try_value() || (**info.try_value()).type == cue::FileType::Link)
        return false;
    if ((**info.try_value()).type == cue::FileType::Regular)
    {
        const auto extension = a_source.extension();
        const auto name = a_source.filename();
        a_packageFiles.hasLooseScene = a_packageFiles.hasLooseScene || extension == ".cuescene";
        a_packageFiles.hasShaderInputs = a_packageFiles.hasShaderInputs || extension == ".hlsl" ||
                                        extension == ".hlsli" || name == "dxcompiler.dll" || name == "dxil.dll" ||
                                        name == "dxc.exe";
        return a_files.copy_file(a_source, a_destination, false).has_value();
    }
    if (!a_files.create_directories(a_destination).has_value())
        return false;
    auto entries = a_files.list_directory(a_source);
    if (!entries.has_value())
        return false;
    for (const auto &entry : *entries.try_value())
        if (!copy_tree(a_files, entry, path(a_destination.join(entry.filename())), a_packageFiles))
            return false;
    return true;
}
/// @brief 通常の Windows 引数規則で一つの所有 Path を引用する
std::wstring quote(std::wstring_view a_text)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (auto character : a_text)
    {
        if (character == L'\\')
        {
            ++slashes;
            continue;
        }
        result.append(character == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += character;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}
/// @brief 実行 File と CWD を別々に指定し、Editor / Play Host を経由せず起動する
bool launch(Process &a_process, const cue::Path &a_executable, const cue::Path &a_cwd, std::wstring a_arguments,
            const cue::Path *a_diagnostics = nullptr)
{
    auto executable = cue::utf8_to_utf16(a_executable.utf8());
    auto cwd = cue::utf8_to_utf16(a_cwd.utf8());
    if (!executable.has_value() || !cwd.has_value())
        return false;
    std::wstring command = quote(*executable.try_value()) + L" " + a_arguments;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    const auto close = [](HANDLE a_handle)
    {
        if (a_handle != INVALID_HANDLE_VALUE)
            CloseHandle(a_handle);
    };
    std::unique_ptr<void, decltype(close)> output(nullptr, close);
    std::unique_ptr<void, decltype(close)> input(nullptr, close);
    if (a_diagnostics)
    {
        // 診断は専用 File へ送る。Process の終了を待つ間に Pipe が詰まることを避ける
        auto diagnostics = cue::utf8_to_utf16(a_diagnostics->utf8());
        if (!diagnostics.has_value())
            return false;
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        output.reset(CreateFileW(diagnostics.try_value()->c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                 CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        input.reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr));
        if (output.get() == INVALID_HANDLE_VALUE || input.get() == INVALID_HANDLE_VALUE)
            return false;
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input.get();
        startup.hStdOutput = output.get();
        startup.hStdError = output.get();
    }
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.try_value()->c_str(), command.data(), nullptr, nullptr,
                        a_diagnostics ? TRUE : FALSE, 0, nullptr, cwd.try_value()->c_str(), &startup, &process))
        return false;
    CloseHandle(process.hThread);
    a_process.handle = process.hProcess;
    a_process.id = process.dwProcessId;
    return true;
}
struct WindowSearch final
{
    DWORD processId;
    HWND window = nullptr;
};
/// @brief 起動した子だけの可視 Window を見つける
BOOL CALLBACK find_window(HWND a_window, LPARAM a_context)
{
    auto &search = *reinterpret_cast<WindowSearch *>(a_context);
    DWORD processId = 0;
    GetWindowThreadProcessId(a_window, &processId);
    if (processId == search.processId && IsWindowVisible(a_window))
    {
        search.window = a_window;
        return FALSE;
    }
    return TRUE;
}
/// @brief 製品に不要な Module に加えて、Cook 済み App が HLSL Compiler を読み込まないことを確認する
/// 子 Process の Module 一覧が変化中で取得できない場合は、次の Window 確認まで判定を保留する
std::optional<bool> has_only_product_modules(Process &a_process, std::wstring_view a_gameModule,
                                              bool a_usesCookedShaders)
{
    std::array<HMODULE, 512> modules{};
    DWORD required = 0;
    if (!K32EnumProcessModules(a_process.handle, modules.data(), sizeof(modules), &required) ||
        required == 0 || required > sizeof(modules))
        return std::nullopt;
    for (std::size_t index = 0; index < required / sizeof(HMODULE); ++index)
    {
        std::array<wchar_t, 32768> name{};
        const auto length =
            K32GetModuleFileNameExW(a_process.handle, modules[index], name.data(), static_cast<DWORD>(name.size()));
        if (!length || length >= name.size())
            return std::nullopt;
        std::wstring_view file(name.data(), length);
        file.remove_prefix(file.find_last_of(L"/\\") == std::wstring_view::npos ? 0 : file.find_last_of(L"/\\") + 1);
        const auto matches = [&](std::wstring_view a_expected)
        {
            return CompareStringOrdinal(file.data(), static_cast<int>(file.size()), a_expected.data(),
                                        static_cast<int>(a_expected.size()), TRUE) == CSTR_EQUAL;
        };
        if (matches(a_gameModule) || matches(L"CueEditorHost.exe") || matches(L"CuePlayHost.exe") ||
            (a_usesCookedShaders && matches(L"dxcompiler.dll")))
        {
            std::fwprintf(stderr, L"Unexpected product module: %ls\n", name.data());
            return false;
        }
    }
    return true;
}
/// @brief 終了後の検証結果だけを読む。計測中の File 監視はしない
std::string read(cue::IFileSystem &a_files, const cue::Path &a_file)
{
    auto bytes = a_files.read_all(a_file, 65536);
    if (!bytes.has_value())
        return {};
    const auto &data = *bytes.try_value();
    return std::string(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size());
}
/// @brief 検証 Report の一行を所有値で返す
std::string value(std::string_view a_report, std::string_view a_key)
{
    const auto key = std::string(a_key) + '=';
    const auto position = a_report.find(key);
    if (position == std::string_view::npos || (position && a_report[position - 1] != '\n'))
        return {};
    const auto begin = position + key.size();
    const auto end = a_report.find('\n', begin);
    return std::string(a_report.substr(begin, end == std::string_view::npos ? end : end - begin));
}

/// @brief 検証 Report の全行列要素を Locale 非依存で読み、不正値を回転として受け入れない
std::optional<std::array<float, 16>> read_world(std::string_view a_text)
{
    std::array<float, 16> matrix{};
    for (std::size_t index = 0; index != matrix.size(); ++index)
    {
        const auto end = a_text.find(',');
        if ((end == std::string_view::npos) != (index == matrix.size() - 1) || a_text.empty())
        {
            return std::nullopt;
        }
        const auto entry = a_text.substr(0, end);
        const auto parsed = std::from_chars(entry.data(), entry.data() + entry.size(), matrix[index]);
        if (parsed.ec != std::errc{} || parsed.ptr != entry.data() + entry.size() || !std::isfinite(matrix[index]))
        {
            return std::nullopt;
        }
        if (end != std::string_view::npos)
        {
            a_text.remove_prefix(end + 1);
        }
    }
    return matrix;
}
/// @brief 移動済み Package を別 CWD から実行し、可視描画・静的登録・回転・正常停止を検証する
int test_run(cue::IFileSystem &a_files, const cue::Path &a_package, const cue::Path &a_cwd, const cue::Path &a_report,
             const cue::GameStartupConfig &a_config, bool a_usesCookedShaders, std::optional<float> a_expectedX,
             bool a_expectBaseColor)
{
    const auto executable = path(a_package.join(a_config.applicationName + ".exe"));
    auto report = cue::utf8_to_utf16(a_report.utf8());
    auto gameModule = cue::utf8_to_utf16(a_config.gameTarget + ".dll");
    CHECK(report.has_value() && gameModule.has_value());
    Process process;
    CHECK(launch(process, executable, a_cwd, L"--warp --frames 90 --validation-report " + quote(*report.try_value())));
    bool sawWindow = false;
    bool checkedModules = false;
    const auto deadline = GetTickCount64() + 20000;
    while (WaitForSingleObject(process.handle, 0) == WAIT_TIMEOUT && GetTickCount64() < deadline)
    {
        WindowSearch search{process.id};
        EnumWindows(find_window, reinterpret_cast<LPARAM>(&search));
        sawWindow = sawWindow || search.window != nullptr;
        if (search.window && !checkedModules)
        {
            const auto modules = has_only_product_modules(process, *gameModule.try_value(), a_usesCookedShaders);
            if (modules)
            {
                CHECK(*modules);
                checkedModules = true;
            }
        }
        Sleep(10);
    }
    DWORD exitCode = STILL_ACTIVE;
    CHECK(GetExitCodeProcess(process.handle, &exitCode) && exitCode == 0);
    CHECK(sawWindow && checkedModules);
    const auto text = read(a_files, a_report);
    CHECK(value(text, "staticRegistration") == "true" && value(text, "normalShutdown") == "true");
    CHECK(std::stoull(value(text, "completedRenders")) >= 90 &&
          std::stoull(value(text, "completedSimulationTicks")) > 0);
    CHECK(std::stoull(value(text, "meshCount")) >= 1 && value(text, "hasCamera") == "true");
    if (a_expectBaseColor)
    {
        CHECK(value(text, "startupResidentTextureCount") == "1");
        std::printf("Product Base Color resident, renders=%s, ticks=%s\n", value(text, "completedRenders").c_str(),
                    value(text, "completedSimulationTicks").c_str());
    }
    const auto initial = read_world(value(text, "initialWorld"));
    const auto final = read_world(value(text, "finalWorld"));
    CHECK(initial && final);
    if (a_expectedX)
    {
        CHECK((*initial)[12] == *a_expectedX && (*final)[12] == *a_expectedX);
    }
    // 位置や Scale だけの変化では成功させず、正規化したローカル軸の向きを確認する
    bool rotated = false;
    for (std::size_t index = 0; index < 12; index += 4)
    {
        const auto &a = *initial;
        const auto &b = *final;
        const float initialLength = std::hypot(a[index], a[index + 1], a[index + 2]);
        const float finalLength = std::hypot(b[index], b[index + 1], b[index + 2]);
        CHECK(initialLength > 0 && finalLength > 0);
        const float dot = a[index] * b[index] + a[index + 1] * b[index + 1] + a[index + 2] * b[index + 2];
        rotated = rotated || dot / (initialLength * finalLength) < 0.99999f;
    }
    CHECK(rotated);
    return 0;
}

/// @brief 製品 App の起動を別 Process で繰り返し、同じ設定の永続 PSO の利用と復旧を検証する
int test_pipeline_cache(cue::IFileSystem &a_files, const cue::Path &a_package, const cue::Path &a_cwd,
                        const cue::Path &a_root, const cue::GameStartupConfig &a_config)
{
    const auto executable = path(a_package.join(a_config.applicationName + ".exe"));
    const auto cache = path(a_root.join("初回 PSO Cache"));
    const auto run = [&](std::string_view a_run, const cue::Path &a_cache) -> std::optional<std::string>
    {
        const auto report = path(a_root.join(std::string(a_run) + "-pso.txt"));
        auto reportName = cue::utf8_to_utf16(report.utf8());
        auto cacheName = cue::utf8_to_utf16(a_cache.utf8());
        if (!reportName.has_value() || !cacheName.has_value())
            return std::nullopt;
        Process process;
        DWORD exitCode = STILL_ACTIVE;
        const auto arguments = L"--warp --frames 2 --pso-cache-directory " + quote(*cacheName.try_value()) +
                               L" --validation-report " + quote(*reportName.try_value());
        if (!launch(process, executable, a_cwd, arguments) ||
            WaitForSingleObject(process.handle, 15000) != WAIT_OBJECT_0 ||
            !GetExitCodeProcess(process.handle, &exitCode) || exitCode != 0)
            return std::nullopt;
        auto text = read(a_files, report);
        if (value(text, "normalShutdown") != "true" || value(text, "completedRenders") != "2")
            return std::nullopt;
        return text;
    };

    const auto cold = run("cold", cache);
    CHECK(cold.has_value());
    const auto generated = std::stoull(value(*cold, "startupPsoCreations"));
    CHECK(generated > 1 && value(*cold, "startupPsoDiskHits") == "0" &&
          value(*cold, "startupPsoDiskMisses") == std::to_string(generated) &&
          value(*cold, "startupPsoDiskSaveFailures") == "0");
    const auto warm = run("warm", cache);
    CHECK(warm.has_value() && value(*warm, "startupPsoDiskHits") == std::to_string(generated) &&
          value(*warm, "startupPsoDiskMisses") == "0" && value(*warm, "startupPsoDiskRejected") == "0");
    std::printf("Startup PSO/WARP (%llu pipelines): cold %s ns, cached %s ns. Host: cold %s ns, cached %s ns.\n",
                generated, value(*cold, "startupPsoCreationNanoseconds").c_str(),
                value(*warm, "startupPsoCreationNanoseconds").c_str(),
                value(*cold, "hostInitializationNanoseconds").c_str(),
                value(*warm, "hostInitializationNanoseconds").c_str());

    // 別設定の有効な Cache Blob を同名へ置き、見た目が正常な File でも実際の PSO Key が違えば拒否する
    auto entries = a_files.list_directory(cache);
    CHECK(entries.has_value());
    std::vector<cue::Path> blobs;
    for (const auto &entry : *entries.try_value())
        if (entry.extension() == ".pso")
            blobs.push_back(entry);
    CHECK(blobs.size() >= 2);
    auto mismatched = a_files.read_all(blobs[1]);
    CHECK(mismatched.has_value() && a_files.write_all(blobs[0], *mismatched.try_value()).has_value());
    const auto recovered = run("recovered", cache);
    CHECK(recovered.has_value() && value(*recovered, "startupPsoDiskLoadFailures") == "1" &&
          value(*recovered, "startupPsoDiskMisses") == "1" &&
          value(*recovered, "startupPsoDiskHits") == std::to_string(generated - 1));
    const auto repaired = run("repaired", cache);
    CHECK(repaired.has_value() && value(*repaired, "startupPsoDiskHits") == std::to_string(generated));

    // キャッシュ先を File で塞いでも、製品の描画は同じ通常生成経路で継続する
    const auto unavailable = path(a_root.join("cache-used-as-file"));
    constexpr std::string_view content = "unavailable";
    CHECK(a_files.write_all(unavailable, std::as_bytes(std::span(content))).has_value());
    const auto noCache = run("unavailable", unavailable);
    CHECK(noCache.has_value() && value(*noCache, "startupPsoDiskHits") == "0" &&
          std::stoull(value(*noCache, "startupPsoDiskSaveFailures")) > 0);
    return 0;
}
/// @brief 完成 Marker の欠損を通常の起動失敗として返し、Editor 接続を要求しない
int test_incomplete(cue::IFileSystem &a_files, const cue::Path &a_package, const cue::Path &a_cwd,
                    const cue::GameStartupConfig &a_config)
{
    auto marker = path(a_package.join("GamePackage.cuepackage"));
    auto hidden = path(a_package.join("GamePackage.saved"));
    CHECK(a_files.rename(marker, hidden).has_value());
    Process process;
    CHECK(launch(process, path(a_package.join(a_config.applicationName + ".exe")), a_cwd, L"--validate-only"));
    CHECK(WaitForSingleObject(process.handle, 8000) == WAIT_OBJECT_0);
    DWORD exitCode = 0;
    CHECK(GetExitCodeProcess(process.handle, &exitCode) && exitCode != 0);
    CHECK(a_files.rename(hidden, marker).has_value());
    return 0;
}
/// @brief 有効な Pack に存在しない Scene ID を指定し、起動診断が ID を示すことを確認する
int test_missing_scene(cue::IFileSystem &a_files, const cue::Path &a_package, const cue::Path &a_cwd,
                       const cue::Path &a_diagnostics, const cue::GameStartupConfig &a_config)
{
    const auto configFile = path(a_package.join("GameStartup.cueapp"));
    const auto key = "startupSceneAssetId=" + a_config.startupSceneAssetId;
    auto text = read(a_files, configFile);
    const auto offset = text.find(key);
    CHECK(offset != std::string::npos);
    constexpr std::string_view missingId = "ac81743e-5fd6-4e3f-a60e-708990121dad";
    CHECK(a_config.startupSceneAssetId != missingId);
    auto invalid = text;
    invalid.replace(offset, key.size(), "startupSceneAssetId=" + std::string(missingId));
    CHECK(a_files.write_all(configFile, std::as_bytes(std::span(invalid))).has_value());
    // Window 付き起動でも、Worker のエラーが Backend 初期化へ進む前に返ることを確認する
    const auto windowDiagnostics = path(a_diagnostics.parent().join("scene-diagnostics-window.txt"));
    for (const bool withWindow : {false, true})
    {
        const auto &diagnosticsFile = withWindow ? windowDiagnostics : a_diagnostics;
        const auto *options = withWindow ? L"--warp --frames 1" : L"--validate-only";
        Process process;
        CHECK(launch(process, path(a_package.join(a_config.applicationName + ".exe")), a_cwd, options,
                     &diagnosticsFile));
        CHECK(WaitForSingleObject(process.handle, 8000) == WAIT_OBJECT_0);
        DWORD exitCode = 0;
        CHECK(GetExitCodeProcess(process.handle, &exitCode) && exitCode != 0);
        const auto diagnostics = read(a_files, diagnosticsFile);
        CHECK(diagnostics.find("AssetPack.scene_missing:" + std::string(missingId)) != std::string::npos);
    }
    CHECK(a_files.write_all(configFile, std::as_bytes(std::span(text))).has_value());
    return 0;
}

/// @brief 移動先 Fixture の Shader Key だけを置換し、壊れた Pack と Variant 欠損を区別する
int test_missing_shader(cue::IFileSystem &a_files, const cue::Path &a_package, const cue::Path &a_cwd,
                        const cue::Path &a_diagnostics, const cue::GameStartupConfig &a_config)
{
    // GameShaderVariants.json の FullscreenTriangle Vertex Shader を選ぶ
    constexpr std::string_view assetId = "2977f8fb-e389-4d00-9469-dfa5f2cde03e";
    constexpr std::string_view requiredKey = "Hlsl/FullscreenTriangle.hlsl|vs_main|vs_6_0|";
    constexpr std::string_view replacementKey = "Hlsl/FullscreenTriangle.hlsl|vs_test|vs_6_0|";
    static_assert(requiredKey.size() == replacementKey.size());
    const auto packFile = path(a_package.join(cue::k_gameAssetPack));
    std::uint64_t keyOffset = 0;
    {
        auto pack = cue::AssetPack::open(a_files, packFile);
        CHECK(pack.has_value() && pack.try_value()->uses_cooked_shaders());
        auto id = cue::AssetId::parse(assetId, cue::AssetKind::Shader);
        CHECK(id.has_value());
        auto shader = pack.try_value()->lookup(*id.try_value());
        CHECK(shader.has_value());
        const auto &entry = **shader.try_value();
        // Payload は Key の長さを表す u32、Key、DXIL の順で並ぶ
        CHECK(entry.size > sizeof(std::uint32_t) + requiredKey.size());
        keyOffset = entry.offset + sizeof(std::uint32_t);
    }
    auto opened = a_files.open(packFile, {cue::FileAccess::ReadWrite});
    CHECK(opened.has_value());
    auto &file = **opened.try_value();
    const auto offset = static_cast<std::int64_t>(keyOffset);
    CHECK(file.seek(offset, cue::SeekOrigin::Begin).has_value());
    std::array<char, requiredKey.size()> existing{};
    auto loaded = file.read(std::as_writable_bytes(std::span(existing)));
    CHECK(loaded.has_value() && *loaded.try_value() == existing.size() &&
          std::string_view(existing.data(), existing.size()) == requiredKey);
    CHECK(file.seek(offset, cue::SeekOrigin::Begin).has_value());
    auto written = file.write(std::as_bytes(std::span(replacementKey)));
    CHECK(written.has_value() && *written.try_value() == replacementKey.size() && file.close().has_value());

    Process process;
    CHECK(launch(process, path(a_package.join(a_config.applicationName + ".exe")), a_cwd, L"--warp --frames 1",
                 &a_diagnostics));
    CHECK(WaitForSingleObject(process.handle, 8000) == WAIT_OBJECT_0);
    DWORD exitCode = 0;
    CHECK(GetExitCodeProcess(process.handle, &exitCode) && exitCode != 0);
    const auto diagnostics = read(a_files, a_diagnostics);
    CHECK(diagnostics.find("DX12PipelineManager.cooked_shader_missing:" + std::string(requiredKey)) !=
          std::string::npos);
    return 0;
}
} // namespace

/// @brief リポジトリ外の日本語 / 空白 Path に配布物だけをコピーして製品起動を確認する
int wmain(int a_count, wchar_t **a_arguments)
{
    const bool isRotationOnly = a_count == 4 && std::wstring_view(a_arguments[2]) == L"--rotation-only";
    const bool checkCook = a_count == 4 && std::wstring_view(a_arguments[2]) == L"--check-cooked";
    const bool authoring = a_count == 3 && std::wstring_view(a_arguments[2]) == L"--check-authoring";
    CHECK(a_count == 2 || isRotationOnly || checkCook || authoring);
    std::optional<float> expectedX;
    if (isRotationOnly || checkCook)
    {
        auto value = cue::utf16_to_utf8(a_arguments[3]);
        CHECK(value.has_value());
        const auto &text = *value.try_value();
        float position = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), position);
        CHECK(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(position));
        expectedX = position;
    }
    auto packageText = cue::utf16_to_utf8(a_arguments[1]);
    CHECK(packageText.has_value());
    auto package = cue::Path::create(*packageText.try_value());
    CHECK(package.has_value());
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto moved = path(fixture.root.join("配布済み Cube"));
    const auto cwd = path(fixture.root.join("別の作業 Directory"));
    PackageFiles packageFiles;
    CHECK(files.create_directories(cwd).has_value() && copy_tree(files, *package.try_value(), moved, packageFiles));
    auto config = cue::load_game_startup(files, moved);
    CHECK(config.has_value());
    // 製品は Pack と DXIL のみで起動する。旧配布形式のままでも成功する試験にしない
    CHECK(!config.try_value()->startupSceneAssetId.empty() && !packageFiles.hasLooseScene &&
          !packageFiles.hasShaderInputs);
    {
        auto pack = cue::AssetPack::open(files, path(moved.join(cue::k_gameAssetPack)));
        CHECK(pack.has_value() && pack.try_value()->uses_cooked_shaders());
    }
    for (const auto &name :
         {config.try_value()->gameTarget + ".dll", std::string("CueEditorHost.exe"), std::string("CuePlayHost.exe")})
    {
        auto present = files.exists(path(moved.join(name)));
        CHECK(present.has_value() && !*present.try_value());
    }
    auto result = test_run(files, moved, cwd, path(fixture.root.join("validation.txt")), *config.try_value(),
                           true, authoring ? std::optional<float>(0.25f) : expectedX, authoring);
    if (!result && authoring)
    {
        // 先に起動した Play と別の領域に書かれたことを確認して、製品の次回起動で復元・削除する
        auto local = files.local_data_directory();
        CHECK(local.has_value());
        const auto relative = config.try_value()->projectId + "/7.cuesave";
        const auto slot = path(local.try_value()->join("CueSaves/" + relative));
        const auto playSlot = path(local.try_value()->join("CuePlaySaves/" + relative));
        auto saved = files.exists(slot);
        auto play = files.exists(playSlot);
        CHECK(saved.has_value() && *saved.try_value() && play.has_value() && !*play.try_value());
        result = test_run(files, moved, cwd, path(fixture.root.join("restart.txt")), *config.try_value(), true, 0.5f,
                          true);
        auto removed = files.exists(slot);
        CHECK(!result && removed.has_value() && !*removed.try_value());
        return 0;
    }
    if (isRotationOnly)
    {
        return result;
    }
    if (!result && !checkCook)
    {
        result = test_pipeline_cache(files, moved, cwd, fixture.root, *config.try_value());
    }
    if (!result)
    {
        result = test_incomplete(files, moved, cwd, *config.try_value());
    }
    if (!result)
    {
        result = test_missing_scene(files, moved, cwd, path(fixture.root.join("scene-diagnostics.txt")),
                                    *config.try_value());
    }
    if (!result)
    {
        result = test_missing_shader(files, moved, cwd, path(fixture.root.join("shader-diagnostics.txt")),
                                     *config.try_value());
    }
    if (!result)
    {
        std::puts("Product Cook: no loose Scene or Shader inputs, missing Scene and Shader diagnostics passed");
    }
    return result;
}
