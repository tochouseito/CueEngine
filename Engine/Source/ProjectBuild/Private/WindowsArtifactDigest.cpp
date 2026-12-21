#include "ArtifactDigest.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// CNG の型は Windows の宣言後に読み、公開 Header へ Native 型を漏らさない
#include <bcrypt.h>

#include <Platform/FileSystem.h>

namespace cue::detail
{
namespace
{
/// @brief Platform 内部の CNG 所有値。Hash と Provider を File より先に正しい順で回収する
struct HashOwner final
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> workspace;
    /// @brief 部分初期化でも Hash を先に破棄する
    ~HashOwner()
    {
        if (hash)
        {
            BCryptDestroyHash(hash);
        }
        if (algorithm)
        {
            BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    }
};

} // namespace

/// @brief 大容量の成果物を全量確保せず読み、CMake の SHA-256 と照合する
Result<std::string> artifact_digest(IFileSystem &a_files, const Path &a_file)
{
    using HashResult = Result<std::string>;
    auto opened = a_files.open(a_file);
    if (!opened.has_value())
    {
        return HashResult::failure(*opened.try_error());
    }
    auto file = opened.take_value();
    auto size = file->size();
    if (!size.has_value())
    {
        return HashResult::failure(*size.try_error());
    }
    if (*size.try_value() == 0 || *size.try_value() > 2ull * 1024 * 1024 * 1024)
    {
        return HashResult::failure(Error{ErrorCategory::InvalidArgument, "GameBuild.artifact_size:" + a_file.utf8()});
    }
    HashOwner owner;
    auto native = BCryptOpenAlgorithmProvider(&owner.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    ULONG workspaceBytes = 0;
    ULONG returned = 0;
    if (native >= 0)
        native = BCryptGetProperty(owner.algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&workspaceBytes),
                                   sizeof(workspaceBytes), &returned, 0);
    if (native >= 0)
    {
        owner.workspace.resize(workspaceBytes);
        native = BCryptCreateHash(owner.algorithm, &owner.hash, owner.workspace.data(), workspaceBytes, nullptr, 0, 0);
    }
    if (native < 0)
    {
        return HashResult::failure({ErrorCategory::PlatformFailure, "GameBuild.sha256_initialize", native});
    }
    std::array<std::byte, 64 * 1024> buffer{};
    std::uint64_t total = 0;
    while (true)
    {
        auto read = file->read(buffer);
        if (!read.has_value())
        {
            return HashResult::failure(*read.try_error());
        }
        if (*read.try_value() == 0)
        {
            break;
        }
        total += *read.try_value();
        if (total > *size.try_value())
        {
            return HashResult::failure(Error{ErrorCategory::InvalidArgument, "GameBuild.artifact_changed:" + a_file.utf8()});
        }
        native = BCryptHashData(owner.hash, reinterpret_cast<PUCHAR>(buffer.data()),
                                static_cast<ULONG>(*read.try_value()), 0);
        if (native < 0)
        {
            return HashResult::failure({ErrorCategory::PlatformFailure, "GameBuild.sha256_update", native});
        }
    }
    auto finalSize = file->size();
    if (!finalSize.has_value())
    {
        return HashResult::failure(*finalSize.try_error());
    }
    if (total != *size.try_value() || *finalSize.try_value() != *size.try_value())
    {
        return HashResult::failure(Error{ErrorCategory::InvalidArgument, "GameBuild.artifact_changed:" + a_file.utf8()});
    }
    std::array<unsigned char, 32> digest{};
    native = BCryptFinishHash(owner.hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    if (native < 0)
    {
        return HashResult::failure({ErrorCategory::PlatformFailure, "GameBuild.sha256_finish", native});
    }
    auto closed = file->close();
    if (!closed.has_value())
    {
        return HashResult::failure(*closed.try_error());
    }
    std::string value;
    value.reserve(digest.size() * 2);
    constexpr char digits[] = "0123456789abcdef";
    for (auto byte : digest)
    {
        value += digits[byte >> 4];
        value += digits[byte & 15];
    }
    return HashResult::success(std::move(value));
}
} // namespace cue::detail
