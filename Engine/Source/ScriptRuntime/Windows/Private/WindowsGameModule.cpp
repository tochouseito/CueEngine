#include <ScriptRuntime/Windows/WindowsGameModule.h>

#include <atomic>
#include <string>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <Foundation/Windows/UtfConversion.h>

namespace cue
{
namespace
{
/// @brief Play 子 Process の DLL ロード参照を一意に管理する
class WindowsGameModuleLibrary final : public IGameModuleLibrary
{
  public:
    /// @brief この Owner が取得した DLL の参照を解放する
    ~WindowsGameModuleLibrary() override
    {
        if (m_library)
            FreeLibrary(m_library);
        if (!m_copy.empty())
            DeleteFileW(m_copy.c_str());
    }

    /// @brief 明示 DLL の親と標準 Directory だけを検索し、CWD から依存 DLL を読み込まない
    [[nodiscard]] Result<void> load(const wchar_t *a_path, bool a_reloadable)
    {
        if (a_reloadable)
        {
            // 元の DLL を Linker が更新できるようにし、同名パスのロード参照の再利用も避ける
            static std::atomic_uint64_t generation{1};
            const auto prefix = std::wstring(a_path) + L".cue-play-" + std::to_wstring(GetCurrentProcessId()) + L"-";
            // 強制終了後に PID が再利用されると旧世代が残っている。既存 DLL を開いたり上書きしたりしない
            constexpr unsigned k_maxAttempts = 32;
            for (unsigned attempt = 0; attempt < k_maxAttempts; ++attempt)
            {
                auto path = prefix + std::to_wstring(generation.fetch_add(1)) + L".dll";
                if (CopyFileW(a_path, path.c_str(), TRUE))
                {
                    m_copy = std::move(path);
                    break;
                }
                const auto error = GetLastError();
                if ((error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) || attempt + 1 == k_maxAttempts)
                {
                    return Result<void>::failure({ErrorCategory::PlatformFailure, "GameModule.copy", error});
                }
            }
            a_path = m_copy.c_str();
        }
        m_library = LoadLibraryExW(a_path, nullptr,
                                   LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!m_library)
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GameModule.LoadLibraryExW", GetLastError()});
        return Result<void>::success();
    }

    /// @brief ロード参照の生存中だけ有効な C ABI 入口を取得する
    [[nodiscard]] CueScriptGetModuleFunction entry() const noexcept
    {
        return reinterpret_cast<CueScriptGetModuleFunction>(GetProcAddress(m_library, "CueScriptGetModule"));
    }

    /// @brief 未回収の Instance が持つ関数を無効化しないよう、OS の Process 回収まで参照を残す
    void retain_until_process_exit() noexcept override
    {
        m_library = nullptr;
    }

  private:
    HMODULE m_library = nullptr;
    std::wstring m_copy;
};
} // namespace

Result<std::unique_ptr<RuntimeGameModule>> load_windows_game_module(
    const Path &a_file, std::optional<ScriptConfiguration> a_configuration, bool a_reloadable)
{
    using ModuleResult = Result<std::unique_ptr<RuntimeGameModule>>;
    if (a_configuration && !is_valid_script_configuration(*a_configuration))
        return ModuleResult::failure({ErrorCategory::InvalidArgument, "GameModule.configuration"});
    try
    {
        if (!a_file.is_absolute())
            return ModuleResult::failure({ErrorCategory::InvalidArgument, "GameModule.absolute_path_required"});
        auto wide = utf8_to_utf16(a_file.utf8());
        if (!wide.has_value())
            return ModuleResult::failure(*wide.try_error());
        auto library = std::make_unique<WindowsGameModuleLibrary>();
        auto loaded = library->load(wide.try_value()->c_str(), a_reloadable);
        if (!loaded.has_value())
            return ModuleResult::failure(*loaded.try_error());
        const auto entry = library->entry();
        return RuntimeGameModule::from_dynamic(entry, std::move(library), a_configuration);
    }
    catch (...)
    {
        return ModuleResult::failure({ErrorCategory::Fatal, "GameModule.load_exception"});
    }
}
} // namespace cue
