#include "ArtifactDigest.h"

namespace cue::detail
{
Result<std::string> artifact_digest(IFileSystem &, const Path &)
{
    return Result<std::string>::failure({ErrorCategory::InvalidState, "GameBuild.hash_platform_unsupported"});
}

Result<std::string> text_digest(std::string_view)
{
    return Result<std::string>::failure({ErrorCategory::InvalidState, "GameBuild.hash_platform_unsupported"});
}
} // namespace cue::detail
