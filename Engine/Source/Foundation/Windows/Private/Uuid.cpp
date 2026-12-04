#include <Foundation/Windows/Uuid.h>

#include <array>
#include <cstddef>
#include <new>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <objbase.h>

#include <Foundation/Uuid.h>

namespace cue
{
Result<std::string> create_windows_uuid()
{
    using uuidResult = Result<std::string>;
    GUID identifier{};
    const auto status = CoCreateGuid(&identifier);
    if (FAILED(status))
        return uuidResult::failure({ErrorCategory::PlatformFailure, "Uuid.CoCreateGuid", status});

    // Win32 の波括弧付き表記から、既存の Scene・Project と同じ小文字の 36 文字を作る
    std::array<wchar_t, 39> formatted{};
    const auto capacity = static_cast<int>(formatted.size());
    if (StringFromGUID2(identifier, formatted.data(), capacity) != capacity)
        return uuidResult::failure({ErrorCategory::PlatformFailure, "Uuid.StringFromGUID2"});
    std::array<char, 36> text{};
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        const auto character = formatted[index + 1];
        text[index] = static_cast<char>(character >= L'A' && character <= L'F' ? character + L'a' - L'A' : character);
    }
    if (!is_valid_uuid_text({text.data(), text.size()}))
        return uuidResult::failure({ErrorCategory::PlatformFailure, "Uuid.invalid_text"});

    try
    {
        return uuidResult::success(std::string(text.data(), text.size()));
    }
    catch (const std::bad_alloc &)
    {
        return uuidResult::failure({ErrorCategory::PlatformFailure, "Uuid.allocate_text"});
    }
}
} // namespace cue
