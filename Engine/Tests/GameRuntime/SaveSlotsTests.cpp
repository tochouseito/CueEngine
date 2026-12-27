#include <GameRuntime/SaveSlots.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Windows/CommandLine.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Windows/WindowsFileSystem.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
constexpr std::string_view k_project = "11323344-2345-6789-9876-0123456789ab";
const std::vector k_original{std::byte{1}, std::byte{0}, std::byte{255}};

/// @brief 設定ファイルは進行データから分離し、未保存時は Project の既定入力を復元する
bool verify_profiles(cue::SaveSlots &a_slots, bool a_create)
{
    using namespace cue;
    InputActionMap defaults;
    if (!defaults.set_bindings("Jump", {{GameKey::Space}}).has_value())
    {
        return false;
    }
    auto current = defaults;
    auto operation = [&](InputProfileOperation a_mode, unsigned a_player)
    { return a_slots.input_profile(a_mode, a_player, defaults, current).has_value(); };
    const auto has = [&](GameKey a_key)
    { return current.bindings().at("Jump").front().control == inputActionControl(a_key); };
    if (a_create)
    {
        if (!current.rebind("Jump", 0, GameKey::D).has_value() || !operation(InputProfileOperation::Save, 1) ||
            !current.rebind("Jump", 0, GameKey::E).has_value() || !operation(InputProfileOperation::Save, 2))
        {
            return false;
        }
    }
    return operation(InputProfileOperation::Load, 1) && has(GameKey::D) &&
           operation(InputProfileOperation::Load, 2) && has(GameKey::E) &&
           operation(InputProfileOperation::Load, 3) && has(GameKey::Space);
}

/// @brief 別プロセスから元の版とバイナリを含むデータを復元する
int verify_restart(const wchar_t *a_root)
{
    auto files = cue::create_windows_file_system();
    auto utf8 = cue::utf16_to_utf8(a_root);
    if (!files.has_value() || !utf8.has_value())
    {
        return 1;
    }
    auto path = cue::Path::create(*utf8.try_value());
    if (!path.has_value())
    {
        return 2;
    }
    auto slots = cue::SaveSlots::create(**files.try_value(), k_project, *path.try_value());
    if (!slots.has_value())
    {
        return 3;
    }
    auto loaded = slots.try_value()->load(2);
    if (!verify_profiles(*slots.try_value(), false))
    {
        return 5;
    }
    return loaded.has_value() && *loaded.try_value() == k_original ? 0 : 4;
}

/// @brief Editor やゲーム本体と無関係な検証用ディレクトリだけを子へ渡す
bool check_restart(const cue::Path &a_root)
{
    std::wstring executable(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size())
    {
        return false;
    }
    executable.resize(length);
    const std::array<std::string, 2> arguments{"--verify", a_root.utf8()};
    auto line = cue::make_windows_command_line(executable, arguments);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!line.has_value() || !CreateProcessW(executable.c_str(), line.try_value()->data(), nullptr, nullptr, FALSE,
                                             CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
    {
        return false;
    }
    CloseHandle(child.hThread);
    DWORD code = 1;
    const bool hasExited = WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0;
    const bool hasCode = hasExited && GetExitCodeProcess(child.hProcess, &code);
    CloseHandle(child.hProcess);
    return hasCode && code == 0;
}
} // namespace

/// @brief 保存失敗時の元データ、別プロセスでの復元、一覧順、入力拒否と削除を検証する
int wmain(int a_count, wchar_t **a_args)
{
    if (a_count == 3 && std::wstring_view{a_args[1]} == L"--verify")
    {
        return verify_restart(a_args[2]);
    }
    cue::tests::TemporaryFiles fixture;
    if (!fixture.isCreated)
    {
        return 1;
    }
    cue::tests::FileSystemProbe files(*fixture.files);
    files.failDirectory = true;
    if (cue::SaveSlots::create(files, k_project).has_value() ||
        cue::SaveSlots::create(files, "../Other", fixture.root).has_value() ||
        cue::SaveSlots::create(files, k_project, fixture.root, 0).has_value())
    {
        return 2;
    }
    files.failDirectory = false;
    auto created = cue::SaveSlots::create(files, k_project, fixture.root, 3);
    if (!created.has_value())
    {
        return 3;
    }
    auto slots = created.take_value();
    if (!verify_profiles(slots, true))
    {
        return 24;
    }
    if (slots.load(0).has_value() || !slots.save(10, k_original).has_value() || !slots.save(2, k_original).has_value())
    {
        return 4;
    }
    // 同一 Project ID でも Play、製品、検証専用起動でデータを共有しない
    for (const auto domain : {cue::SaveDomain::Play, cue::SaveDomain::Validation})
    {
        auto other = cue::SaveSlots::create(files, k_project, fixture.root, 3, domain);
        if (!other.has_value())
        {
            return 20;
        }
        auto absent = other.try_value()->load_if_saved(2);
        if (!absent.has_value() || *absent.try_value() || !other.try_value()->save(2, {}).has_value())
        {
            return 21;
        }
        auto empty = other.try_value()->load_if_saved(2);
        if (!empty.has_value() || !*empty.try_value() || !(**empty.try_value()).empty())
        {
            return 22;
        }
    }
    auto numbers = slots.list();
    if (!numbers.has_value() || *numbers.try_value() != std::vector<std::uint32_t>{2, 10})
    {
        return 5;
    }
    // 既存 File が読めないときに未保存として扱い、新規データで上書きすることを防ぐ
    files.failRead = true;
    auto failedRead = slots.load_if_saved(2);
    files.failRead = false;
    if (failedRead.has_value() || failedRead.try_error()->operation != "Probe.open")
    {
        return 23;
    }
    const std::array replacement{std::byte{4}, std::byte{5}};
    files.failSave = true;
    if (slots.save(2, replacement).has_value())
    {
        return 6;
    }
    files.failSave = false;
    if (slots.save(2, std::array<std::byte, 4>{}).has_value() || !check_restart(fixture.root))
    {
        return 7;
    }
    auto second = cue::SaveSlots::create(files, "22323344-2345-6789-9876-0123456789ab", fixture.root);
    // 片方をリセットしても他の利用者が変わらず、壊れた内容で現在の割当を失わない
    cue::InputActionMap defaults;
    if (!defaults.set_bindings("Jump", {{cue::GameKey::Space}}).has_value())
    {
        return 25;
    }
    auto current = defaults;
    const auto profile = [&](cue::InputProfileOperation a_mode, unsigned a_player)
    { return slots.input_profile(a_mode, a_player, defaults, current).has_value(); };
    if (!profile(cue::InputProfileOperation::Reset, 1) || !profile(cue::InputProfileOperation::Load, 1) ||
        current.bindings().at("Jump")[0].control != cue::inputActionControl(cue::GameKey::Space) ||
        !profile(cue::InputProfileOperation::Load, 2) ||
        current.bindings().at("Jump")[0].control != cue::inputActionControl(cue::GameKey::E))
    {
        return 26;
    }
    auto invalid = fixture.root.join("CueSaves/" + std::string(k_project) + "/Player1.cueinput");
    if (!invalid.has_value() || !files.replace_file(*invalid.try_value(), k_original).has_value() ||
        profile(cue::InputProfileOperation::Load, 1) ||
        current.bindings().at("Jump")[0].control != cue::inputActionControl(cue::GameKey::E))
    {
        return 27;
    }
    if (!second.has_value() || second.try_value()->load(2).has_value() || !slots.save(2, replacement).has_value())
    {
        return 8;
    }
    auto loaded = slots.load(2);
    auto erased = slots.remove(2);
    auto again = slots.remove(2);
    if (!loaded.has_value() || *loaded.try_value() != std::vector<std::byte>(replacement.begin(), replacement.end()) ||
        !erased.has_value() || !erased.take_value() || !again.has_value() || again.take_value() ||
        slots.load(2).has_value() || !slots.load(10).has_value())
    {
        return 9;
    }
    return 0;
}
