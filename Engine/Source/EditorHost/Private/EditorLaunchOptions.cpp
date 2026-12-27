#include <EditorHost/EditorLaunchOptions.h>

#include <new>
#include <utility>

#include <Foundation/Uuid.h>

namespace cue
{
Result<EditorLaunchOptions> parse_editor_arguments(std::span<const std::string_view> a_arguments)
{
    try
    {
        // 指定のない項目は未選択・通信無効のままにする
        EditorLaunchOptions options;
        for (std::size_t index = 0; index < a_arguments.size(); index += 2)
        {
            if (index + 1 >= a_arguments.size() || a_arguments[index + 1].starts_with("--"))
            {
                return Result<EditorLaunchOptions>::failure({ErrorCategory::InvalidArgument, "Editor.arguments.value"});
            }
            const auto name = a_arguments[index];
            const auto value = a_arguments[index + 1];
            if (name == "--project" && options.projectFile.is_empty())
            {
                auto path = Path::create(value);
                if (!path.has_value() || path.try_value()->extension() != ".cueproj")
                {
                    return Result<EditorLaunchOptions>::failure(
                        {ErrorCategory::InvalidArgument, "Editor.arguments: invalid .cueproj path"});
                }
                options.projectFile = path.take_value();
                continue;
            }
            if ((name == "--mcp-session" || name == "--mcp-control") && options.mcpSession.empty() &&
                is_valid_uuid_text(value))
            {
                options.mcpSession = value;
                options.isMcpControlAllowed = name == "--mcp-control";
                continue;
            }
            return Result<EditorLaunchOptions>::failure(
                {ErrorCategory::InvalidArgument,
                 "Editor.arguments: expected --project <file.cueproj> or --mcp-session/--mcp-control <uuid>"});
        }
        return Result<EditorLaunchOptions>::success(std::move(options));
    }
    catch (const std::bad_alloc &)
    {
        return Result<EditorLaunchOptions>::failure({ErrorCategory::PlatformFailure, "Editor.arguments.allocation"});
    }
}
} // namespace cue
