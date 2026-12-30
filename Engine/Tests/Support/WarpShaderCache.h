#pragma once

#include <string>

#include <Windows.h>

#include <DX12/DX12RenderDevice.h>
#include <Foundation/Path.h>
#include <Foundation/Windows/UtfConversion.h>

namespace cue::tests
{
/// @brief WARP 試験の組に指定された DXIL 保存先を返す。空の Path は各試験の既定設定を維持する
[[nodiscard]] inline Result<Path> warp_shader_cache_directory(dx12::AdapterSelection a_adapter)
{
    // 実 GPU では試験用の環境変数を参照しない
    if (a_adapter != dx12::AdapterSelection::Warp)
    {
        return Result<Path>::success({});
    }

    constexpr auto k_variable = L"CUE_TEST_WARP_CACHE";
    const auto size = GetEnvironmentVariableW(k_variable, nullptr, 0);
    if (size <= 1)
    {
        return Result<Path>::success({});
    }
    std::wstring directory(size, L'\0');
    const auto length = GetEnvironmentVariableW(k_variable, directory.data(), size);
    if (length == 0 || length >= size)
    {
        return Result<Path>::failure({ErrorCategory::PlatformFailure, "WarpShaderCache.environment"});
    }
    directory.resize(length);
    auto text = utf16_to_utf8(directory);
    if (!text.has_value())
    {
        return Result<Path>::failure(*text.try_error());
    }

    // 作業ディレクトリや現在のドライブに依存する保存先を拒否する
    auto path = Path::create(*text.try_value());
    if (!path.has_value())
    {
        return path;
    }
    const auto &value = path.try_value()->utf8();
    const bool hasDrive = value.size() >= 3 && value[1] == ':';
    if (!path.try_value()->is_absolute() || (!hasDrive && !value.starts_with("//")))
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "WarpShaderCache.absolute"});
    }
    return path;
}
} // namespace cue::tests
